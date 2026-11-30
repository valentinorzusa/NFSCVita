#ifndef NFSC_ONLINE_SERVER_H_
#define NFSC_ONLINE_SERVER_H_

#include <winapi/ws2_32.h>
#include <platform/sync.h>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace nfsc { namespace online
{

struct BotPersona
{
    int64_t     userId;
    const char* name;
    int         baseLevel;
    int         baseWins;
    int         baseScore;
};

// Self-contained offline EA Nation (FESL 2.9 + Theater + Messenger + ProtoPing) server.
// Implements win32::ws2_32::VirtualNet so Carbon runs full EA Nation Online Mode with AI bots,
// Ranked/Unranked Quick Match & Custom Match, XP Levels 1-50, Leaderboards, and 100% completable
// Online Reward Cards completely offline without Wi-Fi or external servers.
class OfflineServer : public win32::ws2_32::VirtualNet
{
public:
    OfflineServer();
    ~OfflineServer() override = default;

    void init(const std::string& profilePath, bool verboseLog);
    void shutdown();

    // VirtualNet overrides (thread-safe).
    bool     resolveHost(const char* name, uint32_t* outIpNetOrder) override;
    uint32_t tcpConnect(uint32_t ipNetOrder, uint16_t hostPort) override;
    void     tcpSend(uint32_t sessionId, const uint8_t* data, size_t len, std::vector<uint8_t>& outReply) override;
    void     tcpPoll(uint32_t sessionId, std::vector<uint8_t>& outReply, bool* outClosed) override;
    void     tcpClose(uint32_t sessionId) override;
    void     udpSend(uint16_t localHostPort, uint32_t dstIpNetOrder, uint16_t dstHostPort,
                     const uint8_t* data, size_t len, std::vector<win32::ws2_32::VirtualUdpPacket>& outReplies) override;

    // Direct local helpers for online.cpp (e.g. bot names, reward progression).
    static const BotPersona* botPersonas(size_t* outCount);
    const char* activePersonaName() const;

private:
    enum ServiceKind { SvcNone = 0, SvcFesl = 1, SvcTheater = 2, SvcMessenger = 3 };

    struct TcpSession
    {
        uint32_t             id = 0;
        ServiceKind          kind = SvcNone;
        std::vector<uint8_t> rxAccum;
        std::vector<uint8_t> pendingPush;
        bool                 closed = false;
    };

    struct KV
    {
        std::string key;
        std::string value;
    };
    using KVList = std::vector<KV>;
    using KVMap  = std::map<std::string, std::string>;

    struct TheaterGame
    {
        int         gid = 1;
        int         lid = 1;
        std::string name;
        std::string ugid;
        std::string secret;
        std::string ekey;
        std::string joinMode = "O";
        int         maxPlayers = 8;
        int         activePlayers = 1;
        int         port = 3659;
        KVMap       attribs; // B-U-* / D-* / B-*
    };

    struct GameReport
    {
        int         sessionId = 1;
        int         gameId = 1;
        int         ranked = 0;
        int         clan = 0;
        std::string gameMode;
        std::string venueId;
        int         playerPosition = 1;
        int         outcome = 0;
        int         score = 0;
        int         timePlayed = 0;
        bool        hasPlayerInfo = false;
        bool        receivedModeWinStat = false;
    };

    // Packet framing helpers (12-byte big-endian Aries header + key=val\n + NUL).
    static std::vector<uint8_t> buildPacket(const char cmd4[4], uint32_t typeFlags, const KVList& fields);
    static void appendPacket(std::vector<uint8_t>& out, const char cmd4[4], uint32_t typeFlags, const KVList& fields);
    static KVMap parseBody(const uint8_t* data, size_t len);
    static std::string getStr(const KVMap& m, const char* k, const char* def = "");
    static int getInt(const KVMap& m, const char* k, int def = 0);
    static double getDouble(const KVMap& m, const char* k, double def = 0.0);
    static std::string formatDouble(double v);

    // Protocol dispatchers (called with m_mutex held).
    void dispatchFesl(TcpSession& sess, const char svc[4], uint32_t typeFlags, const KVMap& req, std::vector<uint8_t>& out);
    void dispatchTheater(TcpSession& sess, const char cmd[4], uint32_t typeFlags, const KVMap& req, std::vector<uint8_t>& out);
    void dispatchMessenger(TcpSession& sess, const char cmd[4], uint32_t typeFlags, const KVMap& req, std::vector<uint8_t>& out);

    void handleFsys(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleAcct(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleRank(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handlePnow(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleGsum(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleAsso(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleRecp(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleClub(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleAchi(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);
    void handleGenericFesl(const char svc[4], uint32_t seq, const KVMap& req, std::vector<uint8_t>& out);

    // Persistent online profile & stats helpers.
    void loadProfileLocked();
    void saveProfileLocked();
    void ensureDefaultStatsLocked();
    double getStatLocked(const std::string& key) const;
    void applyStatUpdateLocked(const std::string& key, double val, int updateType);
    void finalizeGameReportLocked(const GameReport& rep);
    void recomputeLevelAndViralLocked();
    double botStatValue(const BotPersona& bot, const std::string& key) const;

    pf::LwMutex                      m_mutex;
    std::string                      m_profilePath;
    bool                             m_verboseLog = true;
    uint32_t                         m_nextSessionId = 1;
    std::map<uint32_t, TcpSession>   m_sessions;

    // Account / persona state.
    int64_t                          m_userId = 1001;
    std::string                      m_accountName = "VitaRacer";
    std::string                      m_personaName = "VitaRacer";
    std::string                      m_email = "player@vita.local";
    std::string                      m_lkey = "NFSCVITA-OFFLINE-LKEY-0001";
    std::vector<std::string>         m_subAccounts;

    // Persistent stats, records & active game/report state.
    std::map<std::string, double>      m_stats;
    std::map<std::string, std::string> m_records;
    int                                m_currentWinStreak = 0;
    int                                m_nextPlayNowId = 1;
    int                                m_nextGameId = 1;
    int                                m_nextReportSessionId = 1;
    std::map<int, TheaterGame>         m_games;
    std::map<int, GameReport>          m_reports;
};

}} // namespace nfsc::online

#endif
