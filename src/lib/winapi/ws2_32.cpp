#include <winapi/ws2_32.h>
#include <winapi/support.h>
#include "crt.h"
#include <lib/memmap.h>
#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <vector>

namespace win32 { namespace ws2_32
{

namespace
{

const int      SOCKET_ERROR       = -1;
const SOCKET   INVALID_SOCKET     = 0xffffffff;
const int      AF_INET_VAL        = 2;
const int      SOCK_STREAM_VAL    = 1;
const int      SOCK_DGRAM_VAL     = 2;
const int      MSG_PEEK_VAL       = 0x2;
const int      SOL_SOCKET_VAL     = 0xffff;
const int      SO_REUSEADDR_VAL   = 0x0004;
const int      SO_BROADCAST_VAL   = 0x0020;
const int      SO_SNDBUF_VAL      = 0x1001;
const int      SO_RCVBUF_VAL      = 0x1002;
const int      SO_ERROR_VAL       = 0x1007;
const int      SO_TYPE_VAL        = 0x1008;
const uint32_t FIONBIO_VAL        = 0x8004667eu;
const uint32_t FIONREAD_VAL       = 0x4004667fu;

const int      WSAEFAULT          = 10014;
const int      WSAEINVAL          = 10022;
const int      WSAEMFILE          = 10024;
const int      WSAEWOULDBLOCK     = 10035;
const int      WSAENOTSOCK        = 10038;
const int      WSAEAFNOSUPPORT    = 10047;
const int      WSAECONNRESET      = 10054;
const int      WSAENOTCONN        = 10057;
const int      WSAECONNREFUSED    = 10061;
const int      WSASYSNOTREADY     = 10091;
const int      WSANOTINITIALISED  = 10093;
const int      WSAHOST_NOT_FOUND  = 11001;

const uint32_t LOOPBACK_NET       = 0x0100007fu; // 127.0.0.1 in network byte order
const int      MAX_SOCKETS        = 64;
const SOCKET   SOCKET_HANDLE_BASE = 100;

struct VirtualSocket
{
    bool                         used = false;
    int                          type = SOCK_STREAM_VAL;
    bool                         nonBlocking = false;
    bool                         bound = false;
    bool                         listening = false;
    bool                         connected = false;
    bool                         connectPending = false;
    bool                         remoteClosed = false;
    bool                         shutdownRecv = false;
    bool                         shutdownSend = false;
    int                          lastSockError = 0;
    uint32_t                     localIpNet = LOOPBACK_NET;
    uint16_t                     localPort = 0; // host byte order
    uint32_t                     peerIpNet = 0;
    uint16_t                     peerPort = 0;  // host byte order
    uint32_t                     sessionId = 0;
    std::deque<uint8_t>          rxBytes;
    std::deque<VirtualUdpPacket> rxUdp;
};

VirtualNet*         s_net = nullptr;
pf::LwMutex         s_mutex("ws2_32");
int                 s_startupCount = 0;
uint16_t            s_nextEphemeralPort = 40000;
VirtualSocket       s_sockets[MAX_SOCKETS];
std::atomic<uint32_t> s_hostentSlot{0};

int notInitialised(WinApplication* app, x86::CPU& cpu, const char* api)
{
    offline(app, cpu, api);
    setLastError(app, cpu, WSANOTINITIALISED);
    return SOCKET_ERROR;
}

ULONG swap32(ULONG value)
{
    return __builtin_bswap32(value);
}

WORD swap16(WORD value)
{
    return WORD((value >> 8) | (value << 8));
}

VirtualSocket* findSocketLocked(SOCKET s)
{
    if (s < SOCKET_HANDLE_BASE || s >= SOCKET_HANDLE_BASE + MAX_SOCKETS)
        return nullptr;
    VirtualSocket& vs = s_sockets[s - SOCKET_HANDLE_BASE];
    return vs.used ? &vs : nullptr;
}

uint16_t allocEphemeralPortLocked()
{
    uint16_t p = s_nextEphemeralPort++;
    if (s_nextEphemeralPort >= 60000)
        s_nextEphemeralPort = 40000;
    return p;
}

void writeSockAddrIn(WinApplication* app, x86::reg32 addr, x86::reg32 addrlenPtr, uint32_t ipNet, uint16_t hostPort)
{
    if (!addr || !addrlenPtr)
        return;
    int len = int(app->getMemory<x86::reg32>(addrlenPtr));
    if (len < 16)
        return;
    uint8_t sa[16] = {};
    sa[0] = AF_INET_VAL;
    sa[1] = 0;
    const uint16_t portNet = swap16(hostPort);
    memcpy(sa + 2, &portNet, 2);
    memcpy(sa + 4, &ipNet, 4);
    memcpy(crt::ptr<uint8_t>(addr), sa, 16);
    app->getMemory<x86::reg32>(addrlenPtr) = 16;
}

bool readSockAddrIn(WinApplication* app, x86::reg32 addr, int addrlen, uint32_t* outIpNet, uint16_t* outHostPort)
{
    RC_USE(app);
    if (!addr || addrlen < 16)
        return false;
    const uint8_t* sa = crt::ptr<uint8_t>(addr);
    uint16_t family = 0, portNet = 0;
    uint32_t ipNet = 0;
    memcpy(&family, sa + 0, 2);
    memcpy(&portNet, sa + 2, 2);
    memcpy(&ipNet, sa + 4, 4);
    if (family != AF_INET_VAL)
        return false;
    *outIpNet = ipNet;
    *outHostPort = swap16(portNet);
    return true;
}

void pollTcpSocketLocked(VirtualSocket& vs)
{
    if (!s_net || vs.type != SOCK_STREAM_VAL || !vs.sessionId || vs.remoteClosed)
        return;
    std::vector<uint8_t> reply;
    bool closed = false;
    s_net->tcpPoll(vs.sessionId, reply, &closed);
    if (!reply.empty())
        vs.rxBytes.insert(vs.rxBytes.end(), reply.begin(), reply.end());
    if (closed)
        vs.remoteClosed = true;
}

void sleepReleasingContext(WinApplication* app, x86::CPU& cpu, uint32_t ms)
{
    if (ms == 0)
        return;
    const bool held = app->holdsContext(cpu);
    if (held)
        app->unlockContext(cpu);
    pf::sleepMs(ms);
    if (held)
        app->lockContext(cpu);
}

} // namespace

void setVirtualNet(VirtualNet* net)
{
    pf::LwLockGuard guard(s_mutex);
    s_net = net;
}

VirtualNet* virtualNet()
{
    return s_net;
}

int WSAStartup(WinApplication* app, x86::CPU& cpu, WORD wVersionRequested, x86::reg32 lpWSAData)
{
    RC_USE(wVersionRequested);
    if (!s_net)
    {
        offline(app, cpu, "WSAStartup");
        return WSASYSNOTREADY;
    }
    pf::LwLockGuard guard(s_mutex);
    ++s_startupCount;
    if (lpWSAData && win32::MemMap::isGuestRange(lpWSAData, 400))
    {
        uint8_t* dst = crt::ptr<uint8_t>(lpWSAData);
        memset(dst, 0, 400);
        const WORD ver = 0x0202;
        memcpy(dst + 0, &ver, 2);
        memcpy(dst + 2, &ver, 2);
        strcpy(reinterpret_cast<char*>(dst + 4), "NFSCVita Offline WinSock 2.0");
        strcpy(reinterpret_cast<char*>(dst + 261), "Running");
        const WORD maxSockets = 32767;
        const WORD maxUdp = 65467;
        memcpy(dst + 390, &maxSockets, 2);
        memcpy(dst + 392, &maxUdp, 2);
    }
    setLastError(app, cpu, 0);
    return 0;
}

int WSACleanup(WinApplication* app, x86::CPU& cpu)
{
    if (!s_net)
        return notInitialised(app, cpu, "WSACleanup");
    pf::LwLockGuard guard(s_mutex);
    if (s_startupCount <= 0)
    {
        setLastError(app, cpu, WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    --s_startupCount;
    if (s_startupCount == 0)
    {
        for (int i = 0; i < MAX_SOCKETS; ++i)
        {
            if (s_sockets[i].used && s_sockets[i].sessionId)
                s_net->tcpClose(s_sockets[i].sessionId);
            s_sockets[i] = VirtualSocket{};
        }
    }
    setLastError(app, cpu, 0);
    return 0;
}

int WSAGetLastError(WinApplication* app, x86::CPU& cpu)
{
    return int(app->getMemory<x86::reg32>(cpu.efs + teb::LastError));
}

int WSAIoctl(WinApplication* app, x86::CPU& cpu, SOCKET s, DWORD dwIoControlCode, x86::reg32 lpvInBuffer,
             DWORD cbInBuffer, x86::reg32 lpvOutBuffer, DWORD cbOutBuffer, x86::reg32 lpcbBytesReturned,
             x86::reg32 lpOverlapped, x86::reg32 lpCompletionRoutine)
{
    RC_USE(lpvInBuffer);
    RC_USE(cbInBuffer);
    RC_USE(lpvOutBuffer);
    RC_USE(cbOutBuffer);
    RC_USE(lpOverlapped);
    RC_USE(lpCompletionRoutine);
    if (!s_net)
        return notInitialised(app, cpu, "WSAIoctl");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (lpcbBytesReturned)
        app->getMemory<x86::reg32>(lpcbBytesReturned) = 0;
    RC_USE(dwIoControlCode);
    setLastError(app, cpu, 0);
    return 0;
}

SOCKET socket(WinApplication* app, x86::CPU& cpu, int af, int type, int protocol)
{
    RC_USE(protocol);
    if (!s_net)
    {
        notInitialised(app, cpu, "socket");
        return INVALID_SOCKET;
    }
    pf::LwLockGuard guard(s_mutex);
    if (s_startupCount <= 0)
    {
        setLastError(app, cpu, WSANOTINITIALISED);
        return INVALID_SOCKET;
    }
    if (af != AF_INET_VAL)
    {
        setLastError(app, cpu, WSAEAFNOSUPPORT);
        return INVALID_SOCKET;
    }
    if (type != SOCK_STREAM_VAL && type != SOCK_DGRAM_VAL)
    {
        setLastError(app, cpu, WSAEINVAL);
        return INVALID_SOCKET;
    }
    for (int i = 0; i < MAX_SOCKETS; ++i)
    {
        if (!s_sockets[i].used)
        {
            s_sockets[i] = VirtualSocket{};
            s_sockets[i].used = true;
            s_sockets[i].type = type;
            setLastError(app, cpu, 0);
            return SOCKET_HANDLE_BASE + SOCKET(i);
        }
    }
    setLastError(app, cpu, WSAEMFILE);
    return INVALID_SOCKET;
}

int closesocket(WinApplication* app, x86::CPU& cpu, SOCKET s)
{
    if (!s_net)
        return notInitialised(app, cpu, "closesocket");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (vs->sessionId)
        s_net->tcpClose(vs->sessionId);
    *vs = VirtualSocket{};
    setLastError(app, cpu, 0);
    return 0;
}

int shutdown(WinApplication* app, x86::CPU& cpu, SOCKET s, int how)
{
    if (!s_net)
        return notInitialised(app, cpu, "shutdown");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (how == 0 || how == 2)
        vs->shutdownRecv = true;
    if (how == 1 || how == 2)
        vs->shutdownSend = true;
    setLastError(app, cpu, 0);
    return 0;
}

int bind(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, int namelen)
{
    if (!s_net)
        return notInitialised(app, cpu, "bind");
    uint32_t ipNet = 0;
    uint16_t port = 0;
    if (!readSockAddrIn(app, name, namelen, &ipNet, &port))
    {
        setLastError(app, cpu, WSAEINVAL);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    vs->bound = true;
    vs->localIpNet = (ipNet == 0) ? LOOPBACK_NET : ipNet;
    vs->localPort = (port == 0) ? allocEphemeralPortLocked() : port;
    setLastError(app, cpu, 0);
    return 0;
}

int connect(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, int namelen)
{
    if (!s_net)
        return notInitialised(app, cpu, "connect");
    uint32_t ipNet = 0;
    uint16_t port = 0;
    if (!readSockAddrIn(app, name, namelen, &ipNet, &port))
    {
        setLastError(app, cpu, WSAEINVAL);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (!vs->bound)
    {
        vs->bound = true;
        vs->localIpNet = LOOPBACK_NET;
        vs->localPort = allocEphemeralPortLocked();
    }
    vs->peerIpNet = ipNet;
    vs->peerPort = port;
    if (vs->type == SOCK_DGRAM_VAL)
    {
        vs->connected = true;
        vs->lastSockError = 0;
        setLastError(app, cpu, 0);
        return 0;
    }
    // TCP connect via VirtualNet.
    if (vs->sessionId)
    {
        s_net->tcpClose(vs->sessionId);
        vs->sessionId = 0;
    }
    const uint32_t sid = s_net->tcpConnect(ipNet, port);
    if (!sid)
    {
        vs->connected = false;
        vs->connectPending = false;
        vs->lastSockError = WSAECONNREFUSED;
        setLastError(app, cpu, WSAECONNREFUSED);
        return SOCKET_ERROR;
    }
    vs->sessionId = sid;
    vs->connected = true;
    vs->remoteClosed = false;
    vs->lastSockError = 0;
    if (vs->nonBlocking)
    {
        vs->connectPending = true;
        setLastError(app, cpu, WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }
    setLastError(app, cpu, 0);
    return 0;
}

int listen(WinApplication* app, x86::CPU& cpu, SOCKET s, int backlog)
{
    RC_USE(backlog);
    if (!s_net)
        return notInitialised(app, cpu, "listen");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    vs->listening = true;
    setLastError(app, cpu, 0);
    return 0;
}

SOCKET accept(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 addr, x86::reg32 addrlen)
{
    RC_USE(addr);
    RC_USE(addrlen);
    if (!s_net)
    {
        notInitialised(app, cpu, "accept");
        return INVALID_SOCKET;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return INVALID_SOCKET;
    }
    // Offline mode never receives incoming external peers.
    setLastError(app, cpu, WSAEWOULDBLOCK);
    return INVALID_SOCKET;
}

int ioctlsocket(WinApplication* app, x86::CPU& cpu, SOCKET s, LONG cmd, x86::reg32 argp)
{
    if (!s_net)
        return notInitialised(app, cpu, "ioctlsocket");
    if (!argp)
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    const uint32_t ucmd = uint32_t(cmd);
    if (ucmd == FIONBIO_VAL)
    {
        vs->nonBlocking = (app->getMemory<x86::reg32>(argp) != 0);
        setLastError(app, cpu, 0);
        return 0;
    }
    if (ucmd == FIONREAD_VAL)
    {
        pollTcpSocketLocked(*vs);
        uint32_t avail = 0;
        if (vs->type == SOCK_STREAM_VAL)
            avail = uint32_t(vs->rxBytes.size());
        else if (!vs->rxUdp.empty())
            avail = uint32_t(vs->rxUdp.front().data.size());
        app->getMemory<x86::reg32>(argp) = avail;
        setLastError(app, cpu, 0);
        return 0;
    }
    setLastError(app, cpu, 0);
    return 0;
}

int setsockopt(WinApplication* app, x86::CPU& cpu, SOCKET s, int level, int optname, x86::reg32 optval,
               int optlen)
{
    RC_USE(level);
    RC_USE(optname);
    RC_USE(optval);
    RC_USE(optlen);
    if (!s_net)
        return notInitialised(app, cpu, "setsockopt");
    pf::LwLockGuard guard(s_mutex);
    if (!findSocketLocked(s))
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    setLastError(app, cpu, 0);
    return 0;
}

int getsockopt(WinApplication* app, x86::CPU& cpu, SOCKET s, int level, int optname, x86::reg32 optval,
               x86::reg32 optlen)
{
    if (!s_net)
        return notInitialised(app, cpu, "getsockopt");
    if (!optval || !optlen)
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    int len = int(app->getMemory<x86::reg32>(optlen));
    if (level == SOL_SOCKET_VAL && len >= 4)
    {
        x86::reg32 val = 0;
        if (optname == SO_ERROR_VAL)
        {
            val = x86::reg32(vs->lastSockError);
            vs->lastSockError = 0;
        }
        else if (optname == SO_TYPE_VAL)
        {
            val = x86::reg32(vs->type);
        }
        else if (optname == SO_SNDBUF_VAL || optname == SO_RCVBUF_VAL)
        {
            val = 65536;
        }
        else if (optname == SO_REUSEADDR_VAL || optname == SO_BROADCAST_VAL)
        {
            val = 1;
        }
        app->getMemory<x86::reg32>(optval) = val;
        app->getMemory<x86::reg32>(optlen) = 4;
    }
    setLastError(app, cpu, 0);
    return 0;
}

int send(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags)
{
    RC_USE(flags);
    if (!s_net)
        return notInitialised(app, cpu, "send");
    if (len < 0 || (len > 0 && !buf))
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (!vs->connected)
    {
        setLastError(app, cpu, WSAENOTCONN);
        return SOCKET_ERROR;
    }
    if (vs->type == SOCK_DGRAM_VAL)
    {
        const uint8_t* data = len ? crt::ptr<uint8_t>(buf) : nullptr;
        std::vector<VirtualUdpPacket> replies;
        s_net->udpSend(vs->localPort, vs->peerIpNet, vs->peerPort, data, size_t(len), replies);
        for (auto& pkt : replies)
            vs->rxUdp.push_back(std::move(pkt));
        setLastError(app, cpu, 0);
        return len;
    }
    if (vs->remoteClosed)
    {
        setLastError(app, cpu, WSAECONNRESET);
        return SOCKET_ERROR;
    }
    vs->connectPending = false;
    if (len > 0)
    {
        std::vector<uint8_t> reply;
        s_net->tcpSend(vs->sessionId, crt::ptr<uint8_t>(buf), size_t(len), reply);
        if (!reply.empty())
            vs->rxBytes.insert(vs->rxBytes.end(), reply.begin(), reply.end());
    }
    setLastError(app, cpu, 0);
    return len;
}

int sendto(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags, x86::reg32 to,
           int tolen)
{
    RC_USE(flags);
    if (!s_net)
        return notInitialised(app, cpu, "sendto");
    if (len < 0 || (len > 0 && !buf))
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    uint32_t dstIpNet = LOOPBACK_NET;
    uint16_t dstPort = 0;
    const bool hasTo = (to != 0 && tolen >= 16);
    if (hasTo && !readSockAddrIn(app, to, tolen, &dstIpNet, &dstPort))
    {
        setLastError(app, cpu, WSAEINVAL);
        return SOCKET_ERROR;
    }
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (!vs->bound)
    {
        vs->bound = true;
        vs->localIpNet = LOOPBACK_NET;
        vs->localPort = allocEphemeralPortLocked();
    }
    if (!hasTo)
    {
        if (!vs->connected)
        {
            setLastError(app, cpu, WSAENOTCONN);
            return SOCKET_ERROR;
        }
        dstIpNet = vs->peerIpNet;
        dstPort = vs->peerPort;
    }
    const uint8_t* data = len ? crt::ptr<uint8_t>(buf) : nullptr;
    // Deliver loopback UDP between local bound virtual sockets if one owns dstPort.
    if (dstIpNet == LOOPBACK_NET && dstPort != 0)
    {
        for (int i = 0; i < MAX_SOCKETS; ++i)
        {
            VirtualSocket& peer = s_sockets[i];
            if (peer.used && peer.type == SOCK_DGRAM_VAL && peer.bound && peer.localPort == dstPort)
            {
                VirtualUdpPacket pkt;
                pkt.srcIpNetOrder = vs->localIpNet;
                pkt.srcHostPort = vs->localPort;
                if (len > 0)
                    pkt.data.assign(data, data + len);
                peer.rxUdp.push_back(std::move(pkt));
                break;
            }
        }
    }
    // Dispatch to embedded server UDP handlers (Theater ECHO, ProtoPing, etc.).
    std::vector<VirtualUdpPacket> replies;
    s_net->udpSend(vs->localPort, dstIpNet, dstPort, data, size_t(len), replies);
    for (auto& pkt : replies)
        vs->rxUdp.push_back(std::move(pkt));
    setLastError(app, cpu, 0);
    return len;
}

int recv(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags)
{
    if (!s_net)
        return notInitialised(app, cpu, "recv");
    if (len < 0 || (len > 0 && !buf))
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    const bool peek = (flags & MSG_PEEK_VAL) != 0;
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        bool waitBlocking = false;
        {
            pf::LwLockGuard guard(s_mutex);
            VirtualSocket* vs = findSocketLocked(s);
            if (!vs)
            {
                setLastError(app, cpu, WSAENOTSOCK);
                return SOCKET_ERROR;
            }
            if (vs->type == SOCK_DGRAM_VAL)
            {
                if (!vs->rxUdp.empty())
                {
                    const VirtualUdpPacket& pkt = vs->rxUdp.front();
                    const int copy = std::min<int>(len, int(pkt.data.size()));
                    if (copy > 0)
                        memcpy(crt::ptr<uint8_t>(buf), pkt.data.data(), size_t(copy));
                    if (!peek)
                        vs->rxUdp.pop_front();
                    setLastError(app, cpu, 0);
                    return copy;
                }
                if (vs->nonBlocking)
                {
                    setLastError(app, cpu, WSAEWOULDBLOCK);
                    return SOCKET_ERROR;
                }
                waitBlocking = true;
            }
            else
            {
                pollTcpSocketLocked(*vs);
                if (!vs->rxBytes.empty())
                {
                    const int copy = std::min<int>(len, int(vs->rxBytes.size()));
                    uint8_t* dst = crt::ptr<uint8_t>(buf);
                    for (int i = 0; i < copy; ++i)
                        dst[i] = vs->rxBytes[size_t(i)];
                    if (!peek)
                        vs->rxBytes.erase(vs->rxBytes.begin(), vs->rxBytes.begin() + copy);
                    setLastError(app, cpu, 0);
                    return copy;
                }
                if (vs->remoteClosed || vs->shutdownRecv)
                {
                    setLastError(app, cpu, 0);
                    return 0;
                }
                if (vs->nonBlocking)
                {
                    setLastError(app, cpu, WSAEWOULDBLOCK);
                    return SOCKET_ERROR;
                }
                waitBlocking = true;
            }
        }
        if (waitBlocking)
            sleepReleasingContext(app, cpu, 2);
    }
    setLastError(app, cpu, WSAEWOULDBLOCK);
    return SOCKET_ERROR;
}

int recvfrom(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 buf, int len, int flags, x86::reg32 from,
             x86::reg32 fromlen)
{
    if (!s_net)
        return notInitialised(app, cpu, "recvfrom");
    if (len < 0 || (len > 0 && !buf))
    {
        setLastError(app, cpu, WSAEFAULT);
        return SOCKET_ERROR;
    }
    const bool peek = (flags & MSG_PEEK_VAL) != 0;
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (vs->type == SOCK_STREAM_VAL)
    {
        pollTcpSocketLocked(*vs);
        if (!vs->rxBytes.empty())
        {
            const int copy = std::min<int>(len, int(vs->rxBytes.size()));
            uint8_t* dst = crt::ptr<uint8_t>(buf);
            for (int i = 0; i < copy; ++i)
                dst[i] = vs->rxBytes[size_t(i)];
            if (!peek)
                vs->rxBytes.erase(vs->rxBytes.begin(), vs->rxBytes.begin() + copy);
            writeSockAddrIn(app, from, fromlen, vs->peerIpNet, vs->peerPort);
            setLastError(app, cpu, 0);
            return copy;
        }
        if (vs->remoteClosed)
        {
            setLastError(app, cpu, 0);
            return 0;
        }
        setLastError(app, cpu, WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }
    if (vs->rxUdp.empty())
    {
        setLastError(app, cpu, WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }
    const VirtualUdpPacket& pkt = vs->rxUdp.front();
    const int copy = std::min<int>(len, int(pkt.data.size()));
    if (copy > 0)
        memcpy(crt::ptr<uint8_t>(buf), pkt.data.data(), size_t(copy));
    writeSockAddrIn(app, from, fromlen, pkt.srcIpNetOrder, pkt.srcHostPort);
    if (!peek)
        vs->rxUdp.pop_front();
    setLastError(app, cpu, 0);
    return copy;
}

int select(WinApplication* app, x86::CPU& cpu, int nfds, x86::reg32 readfds, x86::reg32 writefds,
           x86::reg32 exceptfds, x86::reg32 timeout)
{
    RC_USE(nfds);
    if (!s_net)
        return notInitialised(app, cpu, "select");

    auto readSet = [app](x86::reg32 ptr, std::vector<SOCKET>& out) {
        out.clear();
        if (!ptr)
            return;
        uint32_t count = app->getMemory<x86::reg32>(ptr);
        if (count > 64)
            count = 64;
        for (uint32_t i = 0; i < count; ++i)
            out.push_back(app->getMemory<x86::reg32>(ptr + 4 + 4 * i));
    };
    auto writeSet = [app](x86::reg32 ptr, const std::vector<SOCKET>& in) {
        if (!ptr)
            return;
        app->getMemory<x86::reg32>(ptr) = uint32_t(in.size());
        for (size_t i = 0; i < in.size(); ++i)
            app->getMemory<x86::reg32>(ptr + 4 + 4 * uint32_t(i)) = in[i];
    };

    std::vector<SOCKET> inRead, inWrite, inExcept;
    readSet(readfds, inRead);
    readSet(writefds, inWrite);
    readSet(exceptfds, inExcept);

    uint32_t waitMs = 0;
    if (timeout)
    {
        const int32_t sec = int32_t(app->getMemory<x86::reg32>(timeout));
        const int32_t usec = int32_t(app->getMemory<x86::reg32>(timeout + 4));
        if (sec > 0 || usec > 0)
            waitMs = uint32_t(std::min<int64_t>(10, int64_t(sec) * 1000 + (int64_t(usec) + 999) / 1000));
    }

    std::vector<SOCKET> outRead, outWrite, outExcept;
    for (int pass = 0; pass < 2; ++pass)
    {
        outRead.clear();
        outWrite.clear();
        outExcept.clear();
        {
            pf::LwLockGuard guard(s_mutex);
            for (SOCKET s : inRead)
            {
                VirtualSocket* vs = findSocketLocked(s);
                if (!vs)
                    continue;
                pollTcpSocketLocked(*vs);
                const bool ready = (vs->type == SOCK_STREAM_VAL)
                                       ? (!vs->rxBytes.empty() || vs->remoteClosed)
                                       : !vs->rxUdp.empty();
                if (ready)
                    outRead.push_back(s);
            }
            for (SOCKET s : inWrite)
            {
                VirtualSocket* vs = findSocketLocked(s);
                if (!vs)
                    continue;
                pollTcpSocketLocked(*vs);
                const bool ready = (vs->type == SOCK_STREAM_VAL)
                                       ? (vs->connected && !vs->remoteClosed)
                                       : true;
                if (ready)
                {
                    vs->connectPending = false;
                    outWrite.push_back(s);
                }
            }
            for (SOCKET s : inExcept)
            {
                VirtualSocket* vs = findSocketLocked(s);
                if (!vs)
                    continue;
                if (vs->lastSockError != 0)
                    outExcept.push_back(s);
            }
        }
        const int total = int(outRead.size() + outWrite.size() + outExcept.size());
        if (total > 0 || pass > 0 || waitMs == 0)
        {
            writeSet(readfds, outRead);
            writeSet(writefds, outWrite);
            writeSet(exceptfds, outExcept);
            setLastError(app, cpu, 0);
            return total;
        }
        sleepReleasingContext(app, cpu, waitMs);
    }
    setLastError(app, cpu, 0);
    return 0;
}

int getpeername(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, x86::reg32 namelen)
{
    if (!s_net)
        return notInitialised(app, cpu, "getpeername");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (!vs->connected)
    {
        setLastError(app, cpu, WSAENOTCONN);
        return SOCKET_ERROR;
    }
    writeSockAddrIn(app, name, namelen, vs->peerIpNet, vs->peerPort);
    setLastError(app, cpu, 0);
    return 0;
}

int getsockname(WinApplication* app, x86::CPU& cpu, SOCKET s, x86::reg32 name, x86::reg32 namelen)
{
    if (!s_net)
        return notInitialised(app, cpu, "getsockname");
    pf::LwLockGuard guard(s_mutex);
    VirtualSocket* vs = findSocketLocked(s);
    if (!vs)
    {
        setLastError(app, cpu, WSAENOTSOCK);
        return SOCKET_ERROR;
    }
    if (!vs->bound)
    {
        vs->bound = true;
        vs->localIpNet = LOOPBACK_NET;
        vs->localPort = allocEphemeralPortLocked();
    }
    writeSockAddrIn(app, name, namelen, vs->localIpNet, vs->localPort);
    setLastError(app, cpu, 0);
    return 0;
}

x86::reg32 gethostbyname(WinApplication* app, x86::CPU& cpu, LPCSTR name)
{
    if (!s_net)
    {
        notInitialised(app, cpu, "gethostbyname");
        return 0;
    }
    const char* host = name ? name : "psvita";
    uint32_t ipNet = LOOPBACK_NET;
    if (!s_net->resolveHost(host, &ipNet))
    {
        setLastError(app, cpu, WSAHOST_NOT_FOUND);
        return 0;
    }
    // 4 rotating 128-byte slots in guest memory so concurrent lookups do not overwrite each other.
    const x86::reg32 table = crt::staticBlock("ws2_hostent", 512);
    const x86::reg32 slot = (s_hostentSlot.fetch_add(1) & 3u) * 128u;
    const x86::reg32 base = table + slot;
    uint8_t* p = crt::ptr<uint8_t>(base);
    memset(p, 0, 128);
    // Layout: +0 hostent(16), +16 h_addr_list[2](8), +24 ip(4), +28 aliases[1](4), +32 name(96)
    const x86::reg32 nameGuest = base + 32;
    const x86::reg32 aliasesGuest = base + 28;
    const x86::reg32 addrListGuest = base + 16;
    const x86::reg32 ipGuest = base + 24;
    const uint16_t afInet = AF_INET_VAL;
    const uint16_t addrLen = 4;
    memcpy(p + 0, &nameGuest, 4);
    memcpy(p + 4, &aliasesGuest, 4);
    memcpy(p + 8, &afInet, 2);
    memcpy(p + 10, &addrLen, 2);
    memcpy(p + 12, &addrListGuest, 4);
    memcpy(p + 16, &ipGuest, 4);
    memcpy(p + 24, &ipNet, 4);
    strncpy(reinterpret_cast<char*>(p + 32), host, 95);
    setLastError(app, cpu, 0);
    return base;
}

ULONG htonl(WinApplication* app, x86::CPU& cpu, ULONG hostlong)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap32(hostlong);
}

ULONG ntohl(WinApplication* app, x86::CPU& cpu, ULONG netlong)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap32(netlong);
}

WORD htons(WinApplication* app, x86::CPU& cpu, WORD hostshort)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap16(hostshort);
}

WORD ntohs(WinApplication* app, x86::CPU& cpu, WORD netshort)
{
    RC_USE(app);
    RC_USE(cpu);
    return swap16(netshort);
}

}}
