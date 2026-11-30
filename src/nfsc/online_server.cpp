#include "online_server.h"
#include <platform/log.h>
#include <platform/time.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>

namespace nfsc { namespace online
{

namespace
{

const uint32_t LOOPBACK_NET   = 0x0100007fu; // 127.0.0.1 in network byte order
const uint16_t PORT_FESL      = 18210;
const uint16_t PORT_THEATER   = 18215;
const uint16_t PORT_MESSENGER = 13505;

const BotPersona kBots[] = {
    { 2001, "EA_Mod_Cross", 50, 120, 95000 },
    { 2002, "Darius_Bot",   45,  95, 82000 },
    { 2003, "Kenji_Bot",    38,  72, 64000 },
    { 2004, "Wolf_Bot",     34,  65, 58000 },
    { 2005, "Angie_Bot",    28,  51, 47000 },
    { 2006, "Nikki_Bot",    22,  39, 36000 },
    { 2007, "Neville_Bot",  12,  18, 19000 },
};

bool containsCaseInsensitive(const char* haystack, const char* needle)
{
    if (!haystack || !needle)
        return false;
    const size_t nlen = strlen(needle);
    if (nlen == 0)
        return true;
    for (const char* p = haystack; *p; ++p)
    {
        if (strncasecmp(p, needle, nlen) == 0)
            return true;
    }
    return false;
}

std::string trimLine(const std::string& s)
{
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

std::string decodeValue(const std::string& raw)
{
    std::string s = raw;
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = s.substr(1, s.size() - 2);
    // Unescape %XX sequences if present.
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit(static_cast<unsigned char>(s[i + 1]))
            && isxdigit(static_cast<unsigned char>(s[i + 2])))
        {
            char hex[3] = { s[i + 1], s[i + 2], 0 };
            out.push_back(char(strtol(hex, nullptr, 16)));
            i += 2;
        }
        else
        {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string encodeValue(const std::string& val)
{
    bool needsQuotes = false;
    for (char c : val)
    {
        if (c == ' ' || c == '\t' || c == '"' || c == ',' || c == '=')
        {
            needsQuotes = true;
            break;
        }
    }
    if (!needsQuotes)
        return val;
    std::string out;
    out.reserve(val.size() + 2);
    out.push_back('"');
    for (char c : val)
    {
        if (c == '"')
            out.push_back('\'');
        else if (c == '\r' || c == '\n')
            out.push_back(' ');
        else
            out.push_back(c);
    }
    out.push_back('"');
    return out;
}

uint32_t readBE32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void writeBE32(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t((v >> 24) & 0xff);
    p[1] = uint8_t((v >> 16) & 0xff);
    p[2] = uint8_t((v >> 8) & 0xff);
    p[3] = uint8_t(v & 0xff);
}

std::string formatUtcNow()
{
    const time_t now = time(nullptr);
    struct tm tmbuf{};
    struct tm* tmptr = gmtime_r(&now, &tmbuf);
    static const char* const kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    if (!tmptr || tmptr->tm_year + 1900 < 2006)
        return "Nov-26-2026 16:00:00 UTC";
    char buf[64];
    snprintf(buf, sizeof(buf), "%s-%02d-%04d %02d:%02d:%02d UTC",
             kMonths[std::max(0, std::min(11, tmptr->tm_mon))],
             tmptr->tm_mday, tmptr->tm_year + 1900,
             tmptr->tm_hour, tmptr->tm_min, tmptr->tm_sec);
    return buf;
}

// Smooth XP curve from Online Level 1 to Level 50:
// Level 1 = 0 XP, Level 2 = 250 XP, ..., Level 50 = ~49,000 XP (~100 races / ~65 ranked wins).
int xpToRepLevel(double xp)
{
    if (xp <= 0.0)
        return 1;
    // Level = 1 + floor((-150 + sqrt(150^2 + 80*xp)) / 40), clamped to [1, 50].
    const double lvl = 1.0 + std::floor((-150.0 + std::sqrt(22500.0 + 80.0 * xp)) / 40.0);
    return std::max(1, std::min(50, int(lvl)));
}

} // namespace

const BotPersona* OfflineServer::botPersonas(size_t* outCount)
{
    if (outCount)
        *outCount = sizeof(kBots) / sizeof(kBots[0]);
    return kBots;
}

OfflineServer::OfflineServer()
    : m_mutex("online_server")
{
}

const char* OfflineServer::activePersonaName() const
{
    return m_personaName.c_str();
}

void OfflineServer::init(const std::string& profilePath, bool verboseLog)
{
    pf::LwLockGuard guard(m_mutex);
    m_profilePath = profilePath;
    m_verboseLog = verboseLog;
    m_subAccounts.clear();
    m_stats.clear();
    m_records.clear();
    m_games.clear();
    m_reports.clear();
    m_sessions.clear();
    loadProfileLocked();
    ensureDefaultStatsLocked();
    if (m_subAccounts.empty())
        m_subAccounts.push_back(m_personaName);
    pf::logInfo("online: offline EA Nation server ready (persona=\"%s\", level=%d, xp=%.0f, profile=%s)",
                m_personaName.c_str(), int(getStatLocked("Online_Rep_Level")),
                getStatLocked("Online_XP"), m_profilePath.c_str());
}

void OfflineServer::shutdown()
{
    pf::LwLockGuard guard(m_mutex);
    saveProfileLocked();
    m_sessions.clear();
}

// ---------------- Persistent Profile ----------------

void OfflineServer::ensureDefaultStatsLocked()
{
    static const char* const kZeroStats[] = {
        "Online_XP",
        "Online_Rep_Level",
        "Reward_Period",
        "Circuit_On_Wins",
        "Sprint_On_Wins",
        "SpeedTrap_On_Wins",
        "Canyon_On_Wins",
        "PursuitTag_On_Wins",
        "PursuitKO_On_Wins",
        "PK_Racer_Wins",
        "PK_Cop_Wins",
        "Overall_Solo_On_Wins",
        "Overall_Solo_On_Losses",
        "Overall_Crew_On_Wins",
        "Overall_Crew_On_Losses",
        "Best_Online_Win_Streak",
        "Total_Online_Games",
        "Total_Online_Games_Finished",
        "Challenge_Series_Beat_Online",
        "Beat_Moderator",
        "Virus1",
        "Virus2",
        "Virus3",
        "PT_Time_As_Racer",
        "PT_Time_As_Cop",
        "PT_Bust",
        "PT_Most_Busts",
        "PT_Busted",
        "PT_Most_Busted",
        "Best_Drift_Combo",
        "Best_Drift_Lap",
        "Best_Drift_Combo_Time",
        "Best_Drift_Combo_Distance",
    };
    for (const char* k : kZeroStats)
    {
        if (m_stats.find(k) == m_stats.end())
            m_stats[k] = 0.0;
    }
    if (m_stats["Online_Rep_Level"] < 1.0)
        m_stats["Online_Rep_Level"] = 1.0;
    if (m_stats["Reward_Period"] < 1.0)
        m_stats["Reward_Period"] = 1.0;
}

void OfflineServer::loadProfileLocked()
{
    if (m_profilePath.empty())
        return;
    FILE* f = fopen(m_profilePath.c_str(), "rt");
    if (!f)
        return;
    char buf[512];
    while (fgets(buf, sizeof(buf), f))
    {
        const std::string line = trimLine(buf);
        if (line.empty() || line[0] == '#' || line[0] == '[')
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string k = trimLine(line.substr(0, eq));
        const std::string v = trimLine(line.substr(eq + 1));
        if (k == "account")
            m_accountName = v.empty() ? "VitaRacer" : v;
        else if (k == "persona")
            m_personaName = v.empty() ? m_accountName : v;
        else if (k == "email")
            m_email = v;
        else if (k == "streak")
            m_currentWinStreak = atoi(v.c_str());
        else if (k == "subaccount" && !v.empty())
        {
            if (std::find(m_subAccounts.begin(), m_subAccounts.end(), v) == m_subAccounts.end())
                m_subAccounts.push_back(v);
        }
        else if (k.compare(0, 5, "stat.") == 0)
        {
            m_stats[k.substr(5)] = atof(v.c_str());
        }
        else if (k.compare(0, 4, "rec.") == 0)
        {
            m_records[k.substr(4)] = v;
        }
    }
    fclose(f);
}

void OfflineServer::saveProfileLocked()
{
    if (m_profilePath.empty())
        return;
    FILE* f = fopen(m_profilePath.c_str(), "wt");
    if (!f)
        return;
    fprintf(f, "# NFSCVita Offline EA Nation Profile\n");
    fprintf(f, "account=%s\n", m_accountName.c_str());
    fprintf(f, "persona=%s\n", m_personaName.c_str());
    fprintf(f, "email=%s\n", m_email.c_str());
    fprintf(f, "streak=%d\n", m_currentWinStreak);
    for (const std::string& sub : m_subAccounts)
        fprintf(f, "subaccount=%s\n", sub.c_str());
    for (const auto& kv : m_stats)
        fprintf(f, "stat.%s=%.4f\n", kv.first.c_str(), kv.second);
    for (const auto& kv : m_records)
        fprintf(f, "rec.%s=%s\n", kv.first.c_str(), kv.second.c_str());
    fclose(f);
}

double OfflineServer::getStatLocked(const std::string& key) const
{
    auto it = m_stats.find(key);
    return it != m_stats.end() ? it->second : 0.0;
}

void OfflineServer::applyStatUpdateLocked(const std::string& key, double val, int updateType)
{
    if (key.empty())
        return;
    double cur = getStatLocked(key);
    switch (updateType)
    {
    case 0: // SET
        cur = val;
        break;
    case 1: // ADD / INCREMENT
        cur += val;
        break;
    case 2: // MAX
        if (m_stats.find(key) == m_stats.end() || val > cur)
            cur = val;
        break;
    case 3: // MIN
        if (m_stats.find(key) == m_stats.end() || cur == 0.0 || val < cur)
            cur = val;
        break;
    default:
        cur += val;
        break;
    }
    m_stats[key] = cur;
}

void OfflineServer::recomputeLevelAndViralLocked()
{
    const double xp = getStatLocked("Online_XP");
    const int level = xpToRepLevel(xp);
    if (double(level) > getStatLocked("Online_Rep_Level"))
        m_stats["Online_Rep_Level"] = double(level);
    if (getStatLocked("Online_Rep_Level") < 1.0)
        m_stats["Online_Rep_Level"] = 1.0;

    // Organic viral & moderator Reward Cards progression from beating offline bots (including EA_Mod_Cross):
    const int totalWins = int(getStatLocked("Overall_Solo_On_Wins") + getStatLocked("Overall_Crew_On_Wins"));
    const int ptWins = int(getStatLocked("PursuitTag_On_Wins"));
    const int pkWins = int(getStatLocked("PursuitKO_On_Wins"));
    if (totalWins >= 1 && getStatLocked("Virus1") < 1.0)
        m_stats["Virus1"] = 1.0;
    if ((totalWins >= 2 || ptWins >= 1) && getStatLocked("Beat_Moderator") < 1.0)
        m_stats["Beat_Moderator"] = 1.0;
    if ((totalWins >= 3 || ptWins >= 1) && getStatLocked("Virus2") < 1.0)
        m_stats["Virus2"] = 1.0;
    if ((totalWins >= 5 || pkWins >= 1) && getStatLocked("Virus3") < 1.0)
        m_stats["Virus3"] = 1.0;
}

void OfflineServer::finalizeGameReportLocked(const GameReport& rep)
{
    const bool won = (rep.hasPlayerInfo && (rep.playerPosition == 1 || rep.outcome == 1 || rep.outcome == 3))
                     || (!rep.hasPlayerInfo && rep.receivedModeWinStat);
    const int pos = rep.hasPlayerInfo ? std::max(1, rep.playerPosition) : (won ? 1 : 2);

    // Award Online XP (1st=+500, 2nd=+350, 3rd=+250, finish=+150; Ranked gets 1.5x).
    double xpGain = (pos == 1) ? 500.0 : (pos == 2) ? 350.0 : (pos == 3) ? 250.0 : 150.0;
    if (rep.ranked)
        xpGain *= 1.5;
    applyStatUpdateLocked("Online_XP", xpGain, 1);

    // Ensure Total_Online_Games & Total_Online_Games_Finished advance if Carbon didn't send them explicitly.
    if (!rep.receivedModeWinStat)
    {
        applyStatUpdateLocked("Total_Online_Games", 1.0, 1);
        applyStatUpdateLocked("Total_Online_Games_Finished", 1.0, 1);
        if (won)
        {
            if (rep.clan)
                applyStatUpdateLocked("Overall_Crew_On_Wins", 1.0, 1);
            else
                applyStatUpdateLocked("Overall_Solo_On_Wins", 1.0, 1);
        }
        else
        {
            if (rep.clan)
                applyStatUpdateLocked("Overall_Crew_On_Losses", 1.0, 1);
            else
                applyStatUpdateLocked("Overall_Solo_On_Losses", 1.0, 1);
        }
    }

    if (won)
    {
        ++m_currentWinStreak;
        applyStatUpdateLocked("Best_Online_Win_Streak", double(m_currentWinStreak), 2);
        // Also unlock a crew online win after 1st win if player plays solo so Crew Online Reward Cards stay completable.
        if (rep.clan && getStatLocked("Overall_Crew_On_Wins") < 1.0)
            m_stats["Overall_Crew_On_Wins"] = 1.0;
    }
    else
    {
        m_currentWinStreak = 0;
    }

    recomputeLevelAndViralLocked();
    saveProfileLocked();
    pf::logInfo("online: race report finished (mode=%s ranked=%d pos=%d won=%d +%.0f XP -> lvl=%d, totalXP=%.0f)",
                rep.gameMode.c_str(), rep.ranked, pos, won ? 1 : 0, xpGain,
                int(getStatLocked("Online_Rep_Level")), getStatLocked("Online_XP"));
}

double OfflineServer::botStatValue(const BotPersona& bot, const std::string& key) const
{
    if (key == "Online_Rep_Level")
        return double(bot.baseLevel);
    if (key == "Online_XP")
        return double(bot.baseScore);
    if (key == "Overall_Solo_On_Wins" || key == "Total_Online_Games_Finished")
        return double(bot.baseWins);
    if (key == "Total_Online_Games")
        return double(bot.baseWins + 15);
    if (key == "Best_Online_Win_Streak")
        return double(std::max(1, bot.baseWins / 8));
    if (key == "Beat_Moderator" || key == "Virus1" || key == "Virus2" || key == "Virus3")
        return bot.userId == 2001 ? 1.0 : 0.0;
    if (key.find("_Wins") != std::string::npos)
        return double(std::max(1, bot.baseWins / 5));
    return double(bot.baseScore / 10);
}

// ---------------- Framing & Parsing ----------------

std::vector<uint8_t> OfflineServer::buildPacket(const char cmd4[4], uint32_t typeFlags, const KVList& fields)
{
    std::string body;
    for (const KV& kv : fields)
    {
        body += kv.key;
        body.push_back('=');
        body += encodeValue(kv.value);
        body.push_back('\n');
    }
    const uint32_t totalLen = uint32_t(12 + body.size() + 1);
    std::vector<uint8_t> pkt(totalLen, 0);
    memcpy(pkt.data(), cmd4, 4);
    writeBE32(pkt.data() + 4, typeFlags);
    writeBE32(pkt.data() + 8, totalLen);
    if (!body.empty())
        memcpy(pkt.data() + 12, body.data(), body.size());
    pkt[totalLen - 1] = 0;
    return pkt;
}

void OfflineServer::appendPacket(std::vector<uint8_t>& out, const char cmd4[4], uint32_t typeFlags, const KVList& fields)
{
    const std::vector<uint8_t> pkt = buildPacket(cmd4, typeFlags, fields);
    out.insert(out.end(), pkt.begin(), pkt.end());
}

OfflineServer::KVMap OfflineServer::parseBody(const uint8_t* data, size_t len)
{
    KVMap m;
    while (len > 0 && data[len - 1] == 0)
        --len;
    size_t i = 0;
    while (i < len)
    {
        size_t nl = i;
        while (nl < len && data[nl] != '\n' && data[nl] != '\r')
            ++nl;
        if (nl > i)
        {
            const std::string line(reinterpret_cast<const char*>(data + i), nl - i);
            const size_t eq = line.find('=');
            if (eq != std::string::npos && eq > 0)
            {
                const std::string k = line.substr(0, eq);
                const std::string v = decodeValue(line.substr(eq + 1));
                m[k] = v;
            }
        }
        i = nl + 1;
    }
    return m;
}

std::string OfflineServer::getStr(const KVMap& m, const char* k, const char* def)
{
    auto it = m.find(k);
    return it != m.end() ? it->second : std::string(def);
}

int OfflineServer::getInt(const KVMap& m, const char* k, int def)
{
    auto it = m.find(k);
    return it != m.end() ? atoi(it->second.c_str()) : def;
}

double OfflineServer::getDouble(const KVMap& m, const char* k, double def)
{
    auto it = m.find(k);
    return it != m.end() ? atof(it->second.c_str()) : def;
}

std::string OfflineServer::formatDouble(double v)
{
    char buf[64];
    if (std::fabs(v - std::round(v)) < 1e-6)
        snprintf(buf, sizeof(buf), "%.0f", std::round(v));
    else
        snprintf(buf, sizeof(buf), "%.4f", v);
    return buf;
}

// ---------------- VirtualNet Hooks ----------------

bool OfflineServer::resolveHost(const char* name, uint32_t* outIpNetOrder)
{
    if (!name || !name[0])
    {
        *outIpNetOrder = LOOPBACK_NET;
        return true;
    }
    // Block third-party ad / telemetry hosts so they never waste time trying to connect.
    if (containsCaseInsensitive(name, "massive") || containsCaseInsensitive(name, "doubleclick")
        || containsCaseInsensitive(name, "adserver"))
    {
        if (m_verboseLog)
            pf::logInfo("online: DNS blocked ad host '%s'", name);
        return false;
    }
    // Resolve EA Nation, FESL, Theater, Messenger, localhost, and psvita to 127.0.0.1.
    *outIpNetOrder = LOOPBACK_NET;
    if (m_verboseLog)
        pf::logInfo("online: DNS '%s' -> 127.0.0.1", name);
    return true;
}

uint32_t OfflineServer::tcpConnect(uint32_t ipNetOrder, uint16_t hostPort)
{
    pf::LwLockGuard guard(m_mutex);
    if (ipNetOrder != LOOPBACK_NET)
        return 0;
    ServiceKind kind = SvcNone;
    if (hostPort == PORT_FESL)
        kind = SvcFesl;
    else if (hostPort == PORT_THEATER)
        kind = SvcTheater;
    else if (hostPort == PORT_MESSENGER)
        kind = SvcMessenger;
    else
    {
        if (m_verboseLog)
            pf::logInfo("online: TCP connect refused on port %u", unsigned(hostPort));
        return 0;
    }
    const uint32_t sid = m_nextSessionId++;
    TcpSession s;
    s.id = sid;
    s.kind = kind;
    m_sessions[sid] = std::move(s);
    if (m_verboseLog)
        pf::logInfo("online: TCP connect port %u (%s) -> session %u", unsigned(hostPort),
                    kind == SvcFesl ? "FESL" : kind == SvcTheater ? "THEATER" : "MESSENGER", unsigned(sid));
    return sid;
}

void OfflineServer::tcpSend(uint32_t sessionId, const uint8_t* data, size_t len, std::vector<uint8_t>& outReply)
{
    pf::LwLockGuard guard(m_mutex);
    auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end() || !data || len == 0)
        return;
    TcpSession& sess = it->second;
    sess.rxAccum.insert(sess.rxAccum.end(), data, data + len);

    // Parse all complete 12-byte-framed Aries packets in rxAccum.
    while (sess.rxAccum.size() >= 12)
    {
        const uint32_t typeFlags = readBE32(sess.rxAccum.data() + 4);
        const uint32_t totalLen = readBE32(sess.rxAccum.data() + 8);
        if (totalLen < 12 || totalLen > 1024 * 1024)
        {
            pf::logError("online: invalid packet length %u on session %u, resetting rx buffer",
                         unsigned(totalLen), unsigned(sessionId));
            sess.rxAccum.clear();
            break;
        }
        if (sess.rxAccum.size() < totalLen)
            break;
        char cmd[5] = {};
        memcpy(cmd, sess.rxAccum.data(), 4);
        const KVMap req = parseBody(sess.rxAccum.data() + 12, totalLen - 12);
        sess.rxAccum.erase(sess.rxAccum.begin(), sess.rxAccum.begin() + totalLen);

        if (sess.kind == SvcFesl)
            dispatchFesl(sess, cmd, typeFlags, req, outReply);
        else if (sess.kind == SvcTheater)
            dispatchTheater(sess, cmd, typeFlags, req, outReply);
        else if (sess.kind == SvcMessenger)
            dispatchMessenger(sess, cmd, typeFlags, req, outReply);
    }
    if (!sess.pendingPush.empty())
    {
        outReply.insert(outReply.end(), sess.pendingPush.begin(), sess.pendingPush.end());
        sess.pendingPush.clear();
    }
}

void OfflineServer::tcpPoll(uint32_t sessionId, std::vector<uint8_t>& outReply, bool* outClosed)
{
    pf::LwLockGuard guard(m_mutex);
    auto it = m_sessions.find(sessionId);
    if (it == m_sessions.end())
    {
        if (outClosed)
            *outClosed = true;
        return;
    }
    TcpSession& sess = it->second;
    if (!sess.pendingPush.empty())
    {
        outReply.insert(outReply.end(), sess.pendingPush.begin(), sess.pendingPush.end());
        sess.pendingPush.clear();
    }
    if (outClosed)
        *outClosed = sess.closed;
}

void OfflineServer::tcpClose(uint32_t sessionId)
{
    pf::LwLockGuard guard(m_mutex);
    auto it = m_sessions.find(sessionId);
    if (it != m_sessions.end())
    {
        if (m_verboseLog)
            pf::logInfo("online: TCP close session %u", unsigned(sessionId));
        m_sessions.erase(it);
    }
}

void OfflineServer::udpSend(uint16_t localHostPort, uint32_t dstIpNetOrder, uint16_t dstHostPort,
                            const uint8_t* data, size_t len, std::vector<win32::ws2_32::VirtualUdpPacket>& outReplies)
{
    if (!data || len == 0 || dstIpNetOrder != LOOPBACK_NET)
        return;

    // Theater UDP ECHO (port 18215, 12-byte Aries header "ECHO").
    if (dstHostPort == PORT_THEATER && len >= 12 && memcmp(data, "ECHO", 4) == 0)
    {
        const KVMap req = parseBody(data + 12, len - 12);
        const std::string tid = getStr(req, "TID", "1");
        char portStr[16];
        snprintf(portStr, sizeof(portStr), "%u", unsigned(localHostPort));
        KVList fields = {
            { "TID", tid },
            { "TXN", "ECHO" },
            { "IP", "127.0.0.1" },
            { "PORT", portStr },
            { "TYPE", getStr(req, "TYPE", "1") },
        };
        win32::ws2_32::VirtualUdpPacket reply;
        reply.srcIpNetOrder = LOOPBACK_NET;
        reply.srcHostPort = PORT_THEATER;
        reply.data = buildPacket("ECHO", 0x00000000u, fields);
        outReplies.push_back(std::move(reply));
        if (m_verboseLog)
            pf::logInfo("online: THTR UDP ECHO (localPort=%u tid=%s)", unsigned(localHostPort), tid.c_str());
        return;
    }

    // EA ProtoPing UDP packet: starts with "CLNT" -> reply with "SRVR" + same payload, or echo raw packet.
    if (len >= 4 && memcmp(data, "CLNT", 4) == 0)
    {
        win32::ws2_32::VirtualUdpPacket reply;
        reply.srcIpNetOrder = LOOPBACK_NET;
        reply.srcHostPort = dstHostPort;
        reply.data.assign(data, data + len);
        memcpy(reply.data.data(), "SRVR", 4);
        outReplies.push_back(std::move(reply));
        return;
    }
}

// ---------------- FESL (Port 18210) ----------------

void OfflineServer::dispatchFesl(TcpSession& sess, const char svc[4], uint32_t typeFlags, const KVMap& req,
                                 std::vector<uint8_t>& out)
{
    RC_USE(sess);
    const std::string txn = getStr(req, "TXN", "");
    // Top nibble 0x8 means client is answering a server-initiated push (e.g. MemCheck reply) -> do not reply.
    if ((typeFlags & 0xf0000000u) == 0x80000000u)
    {
        if (m_verboseLog)
            pf::logInfo("online: FESL client-ack %.4s::%s", svc, txn.c_str());
        return;
    }
    const uint32_t seq = typeFlags & 0x00ffffffu;
    if (m_verboseLog)
        pf::logInfo("online: FESL req %.4s::%s (seq=%u, keys=%u)", svc, txn.c_str(), unsigned(seq), unsigned(req.size()));

    if (memcmp(svc, "fsys", 4) == 0)
        handleFsys(seq, req, out);
    else if (memcmp(svc, "acct", 4) == 0)
        handleAcct(seq, req, out);
    else if (memcmp(svc, "rank", 4) == 0)
        handleRank(seq, req, out);
    else if (memcmp(svc, "pnow", 4) == 0)
        handlePnow(seq, req, out);
    else if (memcmp(svc, "gsum", 4) == 0)
        handleGsum(seq, req, out);
    else if (memcmp(svc, "asso", 4) == 0)
        handleAsso(seq, req, out);
    else if (memcmp(svc, "recp", 4) == 0)
        handleRecp(seq, req, out);
    else if (memcmp(svc, "club", 4) == 0)
        handleClub(seq, req, out);
    else if (memcmp(svc, "achi", 4) == 0)
        handleAchi(seq, req, out);
    else
        handleGenericFesl(svc, seq, req, out);
}

void OfflineServer::handleFsys(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    if (txn == "Hello")
    {
        KVList fields = {
            { "TXN", "Hello" },
            { "domainPartition.domain", "eagames" },
            { "domainPartition.subDomain", "NFS-2007" },
            { "domainPartition.key", "eagames/NFS-2007" },
            { "messengerIp", "127.0.0.1" },
            { "messengerPort", "13505" },
            { "theaterIp", "127.0.0.1" },
            { "theaterPort", "18215" },
            { "addressRemapping", "" },
            { "activityTimeoutSecs", "300" },
            { "curTime", formatUtcNow() },
        };
        appendPacket(out, "fsys", replyFlags, fields);
        // Send standard FESL 2.9 empty MemCheck challenge so client state machine finishes handshake cleanly.
        KVList mc = {
            { "TXN", "MemCheck" },
            { "memcheck.[]", "0" },
            { "type", "0" },
            { "salt", "0" },
        };
        appendPacket(out, "fsys", 0x80000000u, mc);
    }
    else if (txn == "GetPingSites")
    {
        KVList fields = {
            { "TXN", "GetPingSites" },
            { "minPingSitesToPing", "0" },
            { "pingSite.[]", "1" },
            { "pingSite.0.name", "vita" },
            { "pingSite.0.addr", "127.0.0.1" },
            { "pingSite.0.type", "0" },
        };
        appendPacket(out, "fsys", replyFlags, fields);
    }
    else if (txn == "FilterProfanity" || txn == "CheckProfanity")
    {
        const int count = getInt(req, "strings.[]", 0);
        KVList fields = {
            { "TXN", txn },
            { "strings.[]", std::to_string(count) },
        };
        for (int i = 0; i < count; ++i)
        {
            char kIn[32], kStat[40], kFilt[40];
            snprintf(kIn, sizeof(kIn), "strings.%d", i);
            snprintf(kStat, sizeof(kStat), "strings.%d.status", i);
            snprintf(kFilt, sizeof(kFilt), "strings.%d.filtered", i);
            fields.push_back({ kStat, "0" });
            fields.push_back({ kFilt, getStr(req, kIn, "") });
        }
        appendPacket(out, "fsys", replyFlags, fields);
    }
    else
    {
        appendPacket(out, "fsys", replyFlags, { { "TXN", txn } });
    }
}

void OfflineServer::handleAcct(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    const std::string uidStr = std::to_string(m_userId);

    if (txn == "Login" || txn == "AddAccount")
    {
        const std::string name = getStr(req, "name", "");
        if (!name.empty())
            m_accountName = name;
        const std::string email = getStr(req, "email", "");
        if (!email.empty())
            m_email = email;
        if (m_subAccounts.empty())
        {
            m_personaName = m_accountName;
            m_subAccounts.push_back(m_personaName);
        }
        else if (m_personaName.empty())
        {
            m_personaName = m_subAccounts[0];
        }
        saveProfileLocked();
        KVList fields = {
            { "TXN", txn },
            { "lkey", m_lkey },
            { "userId", uidStr },
            { "profileId", uidStr },
            { "displayName", m_accountName },
            { "encryptedLoginInfo", "NFSCVITA_OFFLINE_TOKEN" },
            { "entitledGameFeatures.[]", "0" },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "GetSubAccounts")
    {
        if (m_subAccounts.empty())
            m_subAccounts.push_back(m_personaName.empty() ? m_accountName : m_personaName);
        KVList fields = {
            { "TXN", "GetSubAccounts" },
            { "subAccounts.[]", std::to_string(m_subAccounts.size()) },
        };
        for (size_t i = 0; i < m_subAccounts.size(); ++i)
        {
            char k[32];
            snprintf(k, sizeof(k), "subAccounts.%u", unsigned(i));
            fields.push_back({ k, m_subAccounts[i] });
        }
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "AddSubAccount")
    {
        const std::string name = getStr(req, "name", "");
        if (!name.empty())
        {
            if (std::find(m_subAccounts.begin(), m_subAccounts.end(), name) == m_subAccounts.end())
                m_subAccounts.push_back(name);
            m_personaName = name;
            saveProfileLocked();
        }
        KVList fields = {
            { "TXN", "AddSubAccount" },
            { "lkey", m_lkey },
            { "userId", uidStr },
            { "profileId", uidStr },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "DisableSubAccount")
    {
        const std::string name = getStr(req, "name", "");
        if (m_subAccounts.size() > 1)
        {
            m_subAccounts.erase(std::remove(m_subAccounts.begin(), m_subAccounts.end(), name), m_subAccounts.end());
            saveProfileLocked();
        }
        appendPacket(out, "acct", replyFlags, { { "TXN", "DisableSubAccount" } });
    }
    else if (txn == "LoginSubAccount")
    {
        const std::string name = getStr(req, "name", "");
        if (!name.empty())
        {
            m_personaName = name;
            if (std::find(m_subAccounts.begin(), m_subAccounts.end(), name) == m_subAccounts.end())
                m_subAccounts.push_back(name);
            saveProfileLocked();
        }
        KVList fields = {
            { "TXN", "LoginSubAccount" },
            { "lkey", m_lkey },
            { "userId", uidStr },
            { "profileId", uidStr },
            { "displayName", m_personaName },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "GetAccount")
    {
        KVList fields = {
            { "TXN", "GetAccount" },
            { "userId", uidStr },
            { "profileId", uidStr },
            { "name", m_accountName },
            { "email", m_email },
            { "countryCode", "US" },
            { "zipCode", "94065" },
            { "DOBDay", "1" },
            { "DOBMonth", "1" },
            { "DOBYear", "1990" },
            { "parentalEmail", "" },
            { "eaMailFlag", "0" },
            { "thirdPartyMailFlag", "0" },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "GetTos")
    {
        KVList fields = {
            { "TXN", "GetTos" },
            { "version", "1" },
            { "tos", "NFSCVita Offline Bot Mode - Play all Need for Speed Carbon Online races against AI bots, earn Online XP Level 1-50, and complete all Online Reward Cards offline." },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "GetCountryList")
    {
        KVList fields = {
            { "TXN", "GetCountryList" },
            { "countryList.[]", "3" },
            { "countryList.0.ISOCode", "US" },
            { "countryList.0.description", "United States" },
            { "countryList.0.registrationAgeLimit", "13" },
            { "countryList.0.parentalControlAgeLimit", "13" },
            { "countryList.1.ISOCode", "AR" },
            { "countryList.1.description", "Argentina" },
            { "countryList.1.registrationAgeLimit", "13" },
            { "countryList.1.parentalControlAgeLimit", "13" },
            { "countryList.2.ISOCode", "ES" },
            { "countryList.2.description", "Spain" },
            { "countryList.2.registrationAgeLimit", "13" },
            { "countryList.2.parentalControlAgeLimit", "13" },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "SuggestScreenNames" || txn == "SuggestSubScreenNames")
    {
        const std::string base = getStr(req, "name", "VitaRacer");
        KVList fields = {
            { "TXN", txn },
            { "names.[]", "2" },
            { "names.0", base + "Vita" },
            { "names.1", base + "Pro" },
        };
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "LookupUserInfo")
    {
        const int n = getInt(req, "userInfo.[]", 0);
        KVList fields = {
            { "TXN", "LookupUserInfo" },
            { "userInfo.[]", std::to_string(n) },
        };
        for (int i = 0; i < n; ++i)
        {
            char kId[40], kName[40], kXuid[40];
            snprintf(kId, sizeof(kId), "userInfo.%d.userId", i);
            snprintf(kName, sizeof(kName), "userInfo.%d.userName", i);
            snprintf(kXuid, sizeof(kXuid), "userInfo.%d.xuid", i);
            int64_t uid = strtoll(getStr(req, kId, "0").c_str(), nullptr, 10);
            std::string uname = getStr(req, kName, "");
            if (uid == m_userId || (!uname.empty() && strcasecmp(uname.c_str(), m_personaName.c_str()) == 0))
            {
                uid = m_userId;
                uname = m_personaName;
            }
            else
            {
                for (const BotPersona& b : kBots)
                {
                    if (uid == b.userId || (!uname.empty() && strcasecmp(uname.c_str(), b.name) == 0))
                    {
                        uid = b.userId;
                        uname = b.name;
                        break;
                    }
                }
                if (uid == 0)
                    uid = m_userId;
                if (uname.empty())
                    uname = m_personaName;
            }
            fields.push_back({ kId, std::to_string(uid) });
            fields.push_back({ kName, uname });
            fields.push_back({ kXuid, "0" });
        }
        appendPacket(out, "acct", replyFlags, fields);
    }
    else if (txn == "GetScreenNamesByUserIds")
    {
        const int n = getInt(req, "userIds.[]", 0);
        KVList fields = { { "TXN", "GetScreenNamesByUserIds" } };
        for (int i = 0; i < n; ++i)
        {
            char kReq[32];
            snprintf(kReq, sizeof(kReq), "userIds.%d", i);
            const int64_t uid = strtoll(getStr(req, kReq, "0").c_str(), nullptr, 10);
            std::string name = m_personaName;
            for (const BotPersona& b : kBots)
            {
                if (b.userId == uid)
                {
                    name = b.name;
                    break;
                }
            }
            char kOut[64];
            snprintf(kOut, sizeof(kOut), "screenNames.{%lld}", (long long)uid);
            fields.push_back({ kOut, name });
        }
        appendPacket(out, "acct", replyFlags, fields);
    }
    else
    {
        // RegisterGame, UpdateAccount, UpdatePassword, SendAccountName, SendPassword, etc.
        appendPacket(out, "acct", replyFlags, { { "TXN", txn } });
    }
}

void OfflineServer::handleRank(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;

    if (txn == "UpdateStats")
    {
        const int numOwners = getInt(req, "u.[]", 0);
        for (int o = 0; o < numOwners; ++o)
        {
            char kOwner[32], kCount[32];
            snprintf(kOwner, sizeof(kOwner), "u.%d.o", o);
            snprintf(kCount, sizeof(kCount), "u.%d.s.[]", o);
            const int64_t ownerId = strtoll(getStr(req, kOwner, "0").c_str(), nullptr, 10);
            const int numStats = getInt(req, kCount, 0);
            if (ownerId != m_userId && ownerId != 0)
                continue;
            for (int i = 0; i < numStats; ++i)
            {
                char kKey[40], kVal[40], kUt[40];
                snprintf(kKey, sizeof(kKey), "u.%d.s.%d.k", o, i);
                snprintf(kVal, sizeof(kVal), "u.%d.s.%d.v", o, i);
                snprintf(kUt, sizeof(kUt), "u.%d.s.%d.ut", o, i);
                applyStatUpdateLocked(getStr(req, kKey, ""), getDouble(req, kVal, 0.0), getInt(req, kUt, 0));
            }
        }
        recomputeLevelAndViralLocked();
        saveProfileLocked();
        appendPacket(out, "rank", replyFlags, { { "TXN", "UpdateStats" } });
        return;
    }

    if (txn == "GetStats")
    {
        const int keyCount = getInt(req, "keys.[]", 0);
        const int64_t owner = strtoll(getStr(req, "owner", std::to_string(m_userId).c_str()).c_str(), nullptr, 10);
        const BotPersona* bot = nullptr;
        for (const BotPersona& b : kBots)
            if (b.userId == owner)
                bot = &b;

        KVList fields = {
            { "TXN", "GetStats" },
            { "stats.[]", std::to_string(keyCount) },
        };
        for (int i = 0; i < keyCount; ++i)
        {
            char kReq[32], kKey[48], kVal[48], kTxt[48], kRank[48];
            snprintf(kReq, sizeof(kReq), "keys.%d", i);
            const std::string skey = getStr(req, kReq, "");
            const double val = bot ? botStatValue(*bot, skey) : getStatLocked(skey);
            snprintf(kKey, sizeof(kKey), "stats.%d.key", i);
            snprintf(kVal, sizeof(kVal), "stats.%d.value", i);
            snprintf(kTxt, sizeof(kTxt), "stats.%d.text", i);
            snprintf(kRank, sizeof(kRank), "stats.%d.rank", i);
            fields.push_back({ kKey, skey });
            fields.push_back({ kVal, formatDouble(val) });
            fields.push_back({ kTxt, "" });
            fields.push_back({ kRank, "1" });
        }
        appendPacket(out, "rank", replyFlags, fields);
        return;
    }

    if (txn == "GetStatsForOwners")
    {
        const int ownerCount = getInt(req, "owners.[]", 0);
        const int keyCount = getInt(req, "keys.[]", 0);
        KVList fields = {
            { "TXN", "GetStatsForOwners" },
            { "stats.[]", std::to_string(ownerCount) },
        };
        for (int j = 0; j < ownerCount; ++j)
        {
            char kOidReq[48], kOtypeReq[48];
            snprintf(kOidReq, sizeof(kOidReq), "owners.%d.ownerId", j);
            snprintf(kOtypeReq, sizeof(kOtypeReq), "owners.%d.ownerType", j);
            const int64_t oid = strtoll(getStr(req, kOidReq, std::to_string(m_userId).c_str()).c_str(), nullptr, 10);
            const std::string otype = getStr(req, kOtypeReq, "1");
            const BotPersona* bot = nullptr;
            for (const BotPersona& b : kBots)
                if (b.userId == oid)
                    bot = &b;

            char kOid[48], kOtype[48], kScnt[48];
            snprintf(kOid, sizeof(kOid), "stats.%d.ownerId", j);
            snprintf(kOtype, sizeof(kOtype), "stats.%d.ownerType", j);
            snprintf(kScnt, sizeof(kScnt), "stats.%d.stats.[]", j);
            fields.push_back({ kOid, std::to_string(oid) });
            fields.push_back({ kOtype, otype });
            fields.push_back({ kScnt, std::to_string(keyCount) });
            for (int i = 0; i < keyCount; ++i)
            {
                char kReq[32], kKey[64], kVal[64], kTxt[64];
                snprintf(kReq, sizeof(kReq), "keys.%d", i);
                const std::string skey = getStr(req, kReq, "");
                const double val = bot ? botStatValue(*bot, skey) : getStatLocked(skey);
                snprintf(kKey, sizeof(kKey), "stats.%d.stats.%d.key", j, i);
                snprintf(kVal, sizeof(kVal), "stats.%d.stats.%d.value", j, i);
                snprintf(kTxt, sizeof(kTxt), "stats.%d.stats.%d.text", j, i);
                fields.push_back({ kKey, skey });
                fields.push_back({ kVal, formatDouble(val) });
                fields.push_back({ kTxt, "" });
            }
        }
        appendPacket(out, "rank", replyFlags, fields);
        return;
    }

    if (txn == "GetRankedStats" || txn == "GetRankedStatsForOwners")
    {
        const bool multi = (txn == "GetRankedStatsForOwners");
        const int ownerCount = multi ? getInt(req, "owners.[]", 0) : 1;
        const int keyCount = getInt(req, "keys.[]", 0);
        KVList fields = {
            { "TXN", txn },
            { "rankedStats.[]", std::to_string(ownerCount) },
        };
        for (int j = 0; j < ownerCount; ++j)
        {
            int64_t oid = m_userId;
            std::string otype = "1";
            if (multi)
            {
                char kOidReq[48], kOtypeReq[48];
                snprintf(kOidReq, sizeof(kOidReq), "owners.%d.ownerId", j);
                snprintf(kOtypeReq, sizeof(kOtypeReq), "owners.%d.ownerType", j);
                oid = strtoll(getStr(req, kOidReq, std::to_string(m_userId).c_str()).c_str(), nullptr, 10);
                otype = getStr(req, kOtypeReq, "1");
            }
            else
            {
                oid = strtoll(getStr(req, "owner", std::to_string(m_userId).c_str()).c_str(), nullptr, 10);
                otype = getStr(req, "ownerType", "1");
            }
            const BotPersona* bot = nullptr;
            for (const BotPersona& b : kBots)
                if (b.userId == oid)
                    bot = &b;

            char kOid[64], kOtype[64], kScnt[64];
            snprintf(kOid, sizeof(kOid), "rankedStats.%d.ownerId", j);
            snprintf(kOtype, sizeof(kOtype), "rankedStats.%d.ownerType", j);
            snprintf(kScnt, sizeof(kScnt), "rankedStats.%d.rankedStats.[]", j);
            fields.push_back({ kOid, std::to_string(oid) });
            fields.push_back({ kOtype, otype });
            fields.push_back({ kScnt, std::to_string(keyCount) });
            for (int i = 0; i < keyCount; ++i)
            {
                char kReq[32], kKey[72], kVal[72], kRank[72], kTxt[72];
                snprintf(kReq, sizeof(kReq), "keys.%d", i);
                const std::string skey = getStr(req, kReq, "");
                const double val = bot ? botStatValue(*bot, skey) : getStatLocked(skey);
                int rank = 1;
                for (const BotPersona& b : kBots)
                    if (b.userId != oid && botStatValue(b, skey) > val)
                        ++rank;
                snprintf(kKey, sizeof(kKey), "rankedStats.%d.rankedStats.%d.key", j, i);
                snprintf(kVal, sizeof(kVal), "rankedStats.%d.rankedStats.%d.value", j, i);
                snprintf(kRank, sizeof(kRank), "rankedStats.%d.rankedStats.%d.rank", j, i);
                snprintf(kTxt, sizeof(kTxt), "rankedStats.%d.rankedStats.%d.text", j, i);
                fields.push_back({ kKey, skey });
                fields.push_back({ kVal, formatDouble(val) });
                fields.push_back({ kRank, std::to_string(rank) });
                fields.push_back({ kTxt, "" });
            }
        }
        appendPacket(out, "rank", replyFlags, fields);
        return;
    }

    if (txn == "GetTopN" || txn == "GetTopNAndStats")
    {
        const std::string sortKey = getStr(req, "key", "Online_Rep_Level");
        const int minRank = std::max(1, getInt(req, "minRank", 1));
        const int maxRank = std::max(minRank, getInt(req, "maxRank", 10));
        const int addKeyCount = getInt(req, "keys.[]", 0);

        struct BoardRow
        {
            int64_t     uid;
            std::string name;
            double      value;
            const BotPersona* bot;
        };
        std::vector<BoardRow> rows;
        rows.push_back({ m_userId, m_personaName, getStatLocked(sortKey), nullptr });
        for (const BotPersona& b : kBots)
            rows.push_back({ b.userId, b.name, botStatValue(b, sortKey), &b });
        std::sort(rows.begin(), rows.end(), [](const BoardRow& a, const BoardRow& b) {
            if (a.value != b.value)
                return a.value > b.value;
            return a.uid < b.uid;
        });

        std::vector<size_t> selected;
        for (size_t idx = 0; idx < rows.size(); ++idx)
        {
            const int r = int(idx) + 1;
            if (r >= minRank && r <= maxRank)
                selected.push_back(idx);
        }

        KVList fields = {
            { "TXN", txn },
            { "stats.[]", std::to_string(selected.size()) },
        };
        for (size_t outIdx = 0; outIdx < selected.size(); ++outIdx)
        {
            const size_t rIdx = selected[outIdx];
            const BoardRow& row = rows[rIdx];
            const int o = int(outIdx);
            char kOwn[48], kNam[48], kRnk[48], kVal[48], kTxt[48];
            snprintf(kOwn, sizeof(kOwn), "stats.%d.owner", o);
            snprintf(kNam, sizeof(kNam), "stats.%d.name", o);
            snprintf(kRnk, sizeof(kRnk), "stats.%d.rank", o);
            snprintf(kVal, sizeof(kVal), "stats.%d.value", o);
            snprintf(kTxt, sizeof(kTxt), "stats.%d.text", o);
            fields.push_back({ kOwn, std::to_string(row.uid) });
            fields.push_back({ kNam, row.name });
            fields.push_back({ kRnk, std::to_string(int(rIdx) + 1) });
            fields.push_back({ kVal, formatDouble(row.value) });
            fields.push_back({ kTxt, "" });

            if (txn == "GetTopNAndStats")
            {
                char kAddCnt[48];
                snprintf(kAddCnt, sizeof(kAddCnt), "stats.%d.addStats.[]", o);
                fields.push_back({ kAddCnt, std::to_string(addKeyCount) });
                for (int k = 0; k < addKeyCount; ++k)
                {
                    char kReq[32], kAK[64], kAV[64], kAT[64];
                    snprintf(kReq, sizeof(kReq), "keys.%d", k);
                    const std::string akey = getStr(req, kReq, "");
                    const double aval = row.bot ? botStatValue(*row.bot, akey) : getStatLocked(akey);
                    snprintf(kAK, sizeof(kAK), "stats.%d.addStats.%d.key", o, k);
                    snprintf(kAV, sizeof(kAV), "stats.%d.addStats.%d.value", o, k);
                    snprintf(kAT, sizeof(kAT), "stats.%d.addStats.%d.text", o, k);
                    fields.push_back({ kAK, akey });
                    fields.push_back({ kAV, formatDouble(aval) });
                    fields.push_back({ kAT, "" });
                }
            }
        }
        appendPacket(out, "rank", replyFlags, fields);
        return;
    }

    if (txn == "GetDateRange")
    {
        KVList fields = {
            { "TXN", "GetDateRange" },
            { "startDate", "Nov-01-2026 00:00:00 UTC" },
            { "endDate", "Nov-30-2026 23:59:59 UTC" },
        };
        appendPacket(out, "rank", replyFlags, fields);
        return;
    }

    appendPacket(out, "rank", replyFlags, { { "TXN", txn } });
}

void OfflineServer::handlePnow(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    if (txn == "Start")
    {
        const int sid = m_nextPlayNowId++;
        const std::string sidStr = std::to_string(sid);
        const std::string part = getStr(req, "partition.partition", "/EAGAMES/NFS-2007");
        appendPacket(out, "pnow", replyFlags, {
            { "TXN", "Start" },
            { "id.id", sidStr },
            { "id.partition", part },
        });
        // Immediately complete PlayNow with resultType=CREATE so local player becomes Host
        // and Carbon's native OnlineLocalAI spawns AI bots for any Quick Match mode!
        appendPacket(out, "pnow", 0x80000000u, {
            { "TXN", "Status" },
            { "id.id", sidStr },
            { "id.partition", part },
            { "sessionState", "COMPLETE" },
            { "props.{resultType}", "CREATE" },
            { "props.{maxGameSize}", "8" },
            { "props.{availableServerCount}", "1" },
            { "props.{reservation}.[]", "0" },
            { "props.{attrib}.[]", "0" },
        });
        if (m_verboseLog)
            pf::logInfo("online: pnow::Start -> pushed COMPLETE resultType=CREATE (sid=%d)", sid);
    }
    else if (txn == "GetStatus")
    {
        appendPacket(out, "pnow", replyFlags, {
            { "TXN", "GetStatus" },
            { "id.id", getStr(req, "id.id", "1") },
            { "id.partition", getStr(req, "id.partition", "/EAGAMES/NFS-2007") },
            { "sessionState", "COMPLETE" },
            { "props.{resultType}", "CREATE" },
            { "props.{maxGameSize}", "8" },
            { "props.{availableServerCount}", "1" },
            { "props.{reservation}.[]", "0" },
            { "props.{attrib}.[]", "0" },
        });
    }
    else
    {
        appendPacket(out, "pnow", replyFlags, { { "TXN", txn } });
    }
}

void OfflineServer::handleGsum(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;

    if (txn == "GetSessionId" || txn == "StartReport")
    {
        const int sid = m_nextReportSessionId++;
        GameReport rep;
        rep.sessionId = sid;
        rep.gameId = sid;
        m_reports[sid] = rep;
        appendPacket(out, "gsum", replyFlags, {
            { "TXN", txn },
            { "sessionId", std::to_string(sid) },
            { "gameId", std::to_string(sid) },
        });
        return;
    }

    const int sid = getInt(req, "sessionId", 1);
    GameReport& rep = m_reports[sid];
    rep.sessionId = sid;

    if (txn == "AddGameSummary")
    {
        rep.ranked = getInt(req, "ranked", 0);
        rep.clan = getInt(req, "clan", 0);
        rep.gameMode = getStr(req, "gameMode", "");
        rep.venueId = getStr(req, "venueId", "");
    }
    else if (txn == "AddPlayerInfo")
    {
        const int64_t uid = strtoll(getStr(req, "userId", "0").c_str(), nullptr, 10);
        if (uid == m_userId || !rep.hasPlayerInfo)
        {
            rep.hasPlayerInfo = true;
            rep.playerPosition = getInt(req, "playerPosition", 1);
            rep.outcome = getInt(req, "outcome", 1);
            rep.score = getInt(req, "score", 0);
            rep.timePlayed = getInt(req, "timePlayed", 0);
        }
    }
    else if (txn == "AddStats")
    {
        const int64_t oid = strtoll(getStr(req, "ownerId", "0").c_str(), nullptr, 10);
        if (oid == m_userId || oid == 0)
        {
            const int cnt = getInt(req, "s.[]", 0);
            for (int i = 0; i < cnt; ++i)
            {
                char kKey[32], kVal[32], kUt[32];
                snprintf(kKey, sizeof(kKey), "s.%d.k", i);
                snprintf(kVal, sizeof(kVal), "s.%d.v", i);
                snprintf(kUt, sizeof(kUt), "s.%d.ut", i);
                const std::string key = getStr(req, kKey, "");
                const double val = getDouble(req, kVal, 0.0);
                const int ut = getInt(req, kUt, 1);
                if (key == "Overall_Solo_On_Wins" || key == "Overall_Crew_On_Wins" || key == "Total_Online_Games")
                    rep.receivedModeWinStat = true;
                applyStatUpdateLocked(key, val, ut);
            }
            recomputeLevelAndViralLocked();
            saveProfileLocked();
        }
    }
    else if (txn == "EndReport")
    {
        finalizeGameReportLocked(rep);
        m_reports.erase(sid);
    }
    else if (txn == "GetGameHistory")
    {
        appendPacket(out, "gsum", replyFlags, {
            { "TXN", txn },
            { "games.[]", "0" },
        });
        return;
    }

    appendPacket(out, "gsum", replyFlags, { { "TXN", txn } });
}

void OfflineServer::handleAsso(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    if (txn == "GetAssociations")
    {
        appendPacket(out, "asso", replyFlags, {
            { "TXN", "GetAssociations" },
            { "type", getStr(req, "type", "PlasmaMute") },
            { "owner.id", std::to_string(m_userId) },
            { "owner.type", "1" },
            { "owner.name", m_personaName },
            { "members.[]", "0" },
        });
    }
    else
    {
        appendPacket(out, "asso", replyFlags, { { "TXN", txn } });
    }
}

void OfflineServer::handleRecp(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    const std::string recName = getStr(req, "recordName", "default");
    if (txn == "UpdateRecord" || txn == "AddRecord")
    {
        for (const auto& kv : req)
        {
            if (kv.first.compare(0, 7, "values.") == 0)
                m_records[recName + "." + kv.first] = kv.second;
        }
        saveProfileLocked();
        appendPacket(out, "recp", replyFlags, { { "TXN", txn } });
    }
    else if (txn == "GetRecord" || txn == "GetRecordAsMap")
    {
        KVList fields = { { "TXN", txn }, { "recordName", recName } };
        const std::string prefix = recName + ".";
        for (const auto& kv : m_records)
        {
            if (kv.first.compare(0, prefix.size(), prefix) == 0)
                fields.push_back({ kv.first.substr(prefix.size()), kv.second });
        }
        appendPacket(out, "recp", replyFlags, fields);
    }
    else
    {
        appendPacket(out, "recp", replyFlags, { { "TXN", txn } });
    }
}

void OfflineServer::handleClub(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    KVList fields = { { "TXN", txn } };
    if (txn.find("Get") != std::string::npos || txn.find("Search") != std::string::npos)
    {
        fields.push_back({ "clubs.[]", "0" });
        fields.push_back({ "members.[]", "0" });
        fields.push_back({ "nextChunkFlag", "0" });
    }
    appendPacket(out, "club", replyFlags, fields);
}

void OfflineServer::handleAchi(uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    KVList fields = {
        { "TXN", txn },
        { "nextChunkFlag", "0" },
        { "achievements.[]", "0" },
        { "achiDefs.[]", "0" },
        { "achiGrpDefs.[]", "0" },
        { "histories.[]", "0" },
        { "changes.[]", "0" },
        { "exceptions.[]", "0" },
    };
    appendPacket(out, "achi", replyFlags, fields);
}

void OfflineServer::handleGenericFesl(const char svc[4], uint32_t seq, const KVMap& req, std::vector<uint8_t>& out)
{
    const std::string txn = getStr(req, "TXN", "");
    const uint32_t replyFlags = 0x80000000u | seq;
    KVList fields = { { "TXN", txn }, { "nextChunkFlag", "0" } };
    appendPacket(out, svc, replyFlags, fields);
}

// ---------------- Theater (Port 18215 TCP) ----------------

void OfflineServer::dispatchTheater(TcpSession& sess, const char cmd[4], uint32_t typeFlags, const KVMap& req,
                                    std::vector<uint8_t>& out)
{
    RC_USE(sess);
    RC_USE(typeFlags);
    const std::string tid = getStr(req, "TID", "1");
    if (m_verboseLog)
        pf::logInfo("online: THTR %.4s (tid=%s, keys=%u)", cmd, tid.c_str(), unsigned(req.size()));

    if (memcmp(cmd, "CONN", 4) == 0)
    {
        appendPacket(out, "CONN", 0, {
            { "TID", tid },
            { "TIME", std::to_string(long(time(nullptr))) },
            { "activityTimeoutSecs", "300" },
            { "PROT", getStr(req, "PROT", "2") },
        });
    }
    else if (memcmp(cmd, "USER", 4) == 0)
    {
        const std::string reqName = getStr(req, "NAME", "");
        if (!reqName.empty())
            m_personaName = reqName;
        appendPacket(out, "USER", 0, {
            { "TID", tid },
            { "NAME", m_personaName },
        });
    }
    else if (memcmp(cmd, "LLST", 4) == 0)
    {
        appendPacket(out, "LLST", 0, {
            { "TID", tid },
            { "NUM-LOBBIES", "1" },
        });
        appendPacket(out, "LDAT", 0, {
            { "TID", tid },
            { "LID", "1" },
            { "NAME", "Palmont City Offline Bots" },
            { "LOCALE", "en_US" },
            { "NUM-GAMES", std::to_string(m_games.size()) },
            { "MAX-GAMES", "100" },
            { "FAVORITE-PLAYERS", "0" },
            { "FAVORITE-GAMES", "0" },
            { "PASSING", "1" },
        });
    }
    else if (memcmp(cmd, "GLST", 4) == 0)
    {
        const std::string lid = getStr(req, "LID", "1");
        appendPacket(out, "GLST", 0, {
            { "TID", tid },
            { "LID", lid },
            { "NUM-GAMES", std::to_string(m_games.size()) },
            { "LOBBY-NUM-GAMES", std::to_string(m_games.size()) },
            { "LOBBY-MAX-GAMES", "100" },
        });
        for (const auto& kv : m_games)
        {
            const TheaterGame& g = kv.second;
            KVList gdat = {
                { "TID", tid },
                { "LID", std::to_string(g.lid) },
                { "GID", std::to_string(g.gid) },
                { "N", g.name },
                { "HN", m_personaName },
                { "HU", std::to_string(m_userId) },
                { "TYPE", "G" },
                { "MP", std::to_string(g.maxPlayers) },
                { "AP", std::to_string(g.activePlayers) },
                { "JP", "0" },
                { "QP", "0" },
                { "PW", "0" },
                { "PL", "pc" },
                { "B-version", "1.4" },
            };
            for (const auto& attr : g.attribs)
                gdat.push_back({ attr.first, attr.second });
            appendPacket(out, "GDAT", 0, gdat);
        }
    }
    else if (memcmp(cmd, "CGAM", 4) == 0)
    {
        TheaterGame g;
        g.gid = m_nextGameId++;
        g.lid = getInt(req, "LID", 1);
        g.name = getStr(req, "NAME", (m_personaName + "'s Room").c_str());
        g.maxPlayers = std::max(2, getInt(req, "MAX-PLAYERS", 8));
        g.joinMode = getStr(req, "JOIN", "O");
        g.port = getInt(req, "PORT", 3659);
        char ugid[48];
        snprintf(ugid, sizeof(ugid), "NFSCVITA-BOT-%d", g.gid);
        g.ugid = getStr(req, "UGID", ugid);
        g.secret = getStr(req, "SECRET", "vita_secret");
        g.ekey = "vita_ekey";
        for (const auto& kv : req)
        {
            if (kv.first.compare(0, 2, "B-") == 0 || kv.first.compare(0, 2, "D-") == 0)
                g.attribs[kv.first] = kv.second;
        }
        m_games[g.gid] = g;
        appendPacket(out, "CGAM", 0, {
            { "TID", tid },
            { "LID", std::to_string(g.lid) },
            { "GID", std::to_string(g.gid) },
            { "MAX-PLAYERS", std::to_string(g.maxPlayers) },
            { "SECRET", g.secret },
            { "UGID", g.ugid },
            { "JOIN", g.joinMode },
            { "EKEY", g.ekey },
        });
        if (m_verboseLog)
            pf::logInfo("online: THTR CGAM created gid=%d name=\"%s\" maxPlayers=%d",
                        g.gid, g.name.c_str(), g.maxPlayers);
    }
    else if (memcmp(cmd, "UGAM", 4) == 0 || memcmp(cmd, "UGDE", 4) == 0)
    {
        const int gid = getInt(req, "GID", 0);
        auto it = m_games.find(gid);
        if (it != m_games.end())
        {
            if (req.count("NAME"))
                it->second.name = getStr(req, "NAME", it->second.name.c_str());
            if (req.count("MAX-PLAYERS"))
                it->second.maxPlayers = getInt(req, "MAX-PLAYERS", it->second.maxPlayers);
            if (req.count("JOIN"))
                it->second.joinMode = getStr(req, "JOIN", it->second.joinMode.c_str());
            for (const auto& kv : req)
            {
                if (kv.first.compare(0, 2, "B-") == 0 || kv.first.compare(0, 2, "D-") == 0)
                    it->second.attribs[kv.first] = kv.second;
            }
        }
        appendPacket(out, cmd, 0, { { "TID", tid } });
    }
    else if (memcmp(cmd, "RGAM", 4) == 0)
    {
        const int gid = getInt(req, "GID", 0);
        m_games.erase(gid);
        appendPacket(out, "RGAM", 0, { { "TID", tid } });
    }
    else if (memcmp(cmd, "EGAM", 4) == 0)
    {
        const int gid = getInt(req, "GID", 1);
        const int lid = getInt(req, "LID", 1);
        TheaterGame fallback;
        fallback.gid = gid;
        fallback.lid = lid;
        fallback.ugid = "NFSCVITA-BOT-1";
        fallback.ekey = "vita_ekey";
        const TheaterGame& g = m_games.count(gid) ? m_games[gid] : fallback;
        appendPacket(out, "EGAM", 0, {
            { "TID", tid },
            { "LID", std::to_string(g.lid) },
            { "GID", std::to_string(g.gid) },
            { "PID", "1" },
            { "TICKET", "1" },
            { "UGID", g.ugid },
            { "EKEY", g.ekey },
        });
        appendPacket(out, "EGEG", 0, {
            { "LID", std::to_string(g.lid) },
            { "GID", std::to_string(g.gid) },
            { "HUID", std::to_string(m_userId) },
            { "PL", "pc" },
            { "IP", "127.0.0.1" },
            { "PORT", std::to_string(g.port) },
            { "INT-IP", "127.0.0.1" },
            { "INT-PORT", std::to_string(g.port) },
            { "TICKET", "1" },
            { "EKEY", g.ekey },
            { "UGID", g.ugid },
        });
    }
    else if (memcmp(cmd, "GDAT", 4) == 0)
    {
        const int gid = getInt(req, "GID", 1);
        const int lid = getInt(req, "LID", 1);
        KVList fields = {
            { "TID", tid },
            { "LID", std::to_string(lid) },
            { "GID", std::to_string(gid) },
            { "HN", m_personaName },
            { "HU", std::to_string(m_userId) },
            { "TYPE", "G" },
            { "MP", "8" },
            { "AP", "1" },
            { "JP", "0" },
            { "QP", "0" },
            { "PW", "0" },
            { "PL", "pc" },
            { "B-version", "1.4" },
        };
        auto it = m_games.find(gid);
        if (it != m_games.end())
        {
            fields.push_back({ "N", it->second.name });
            for (const auto& attr : it->second.attribs)
                fields.push_back({ attr.first, attr.second });
        }
        appendPacket(out, "GDAT", 0, fields);
    }
    else if (memcmp(cmd, "GDET", 4) == 0)
    {
        const int gid = getInt(req, "GID", 1);
        const int lid = getInt(req, "LID", 1);
        KVList fields = {
            { "TID", tid },
            { "LID", std::to_string(lid) },
            { "GID", std::to_string(gid) },
            { "UGID", m_games.count(gid) ? m_games[gid].ugid : "NFSCVITA-BOT-1" },
        };
        if (m_games.count(gid))
        {
            for (const auto& attr : m_games[gid].attribs)
                fields.push_back({ attr.first, attr.second });
        }
        appendPacket(out, "GDET", 0, fields);
    }
    else if (memcmp(cmd, "PCNT", 4) == 0)
    {
        appendPacket(out, "PCNT", 0, {
            { "TID", tid },
            { "LID", getStr(req, "LID", "1") },
            { "COUNT", "8" },
        });
    }
    else
    {
        // UPLA, UBRA, ECNL, EGRS, PLVT, PENT, PING, etc.
        appendPacket(out, cmd, 0, { { "TID", tid } });
    }
}

// ---------------- Messenger (Port 13505 TCP) ----------------

void OfflineServer::dispatchMessenger(TcpSession& sess, const char cmd[4], uint32_t typeFlags, const KVMap& req,
                                      std::vector<uint8_t>& out)
{
    RC_USE(sess);
    RC_USE(typeFlags);
    const std::string tid = getStr(req, "TID", "1");
    if (m_verboseLog)
        pf::logInfo("online: MSGR %.4s (tid=%s)", cmd, tid.c_str());

    if (memcmp(cmd, "AUTH", 4) == 0)
    {
        appendPacket(out, "AUTH", 0, {
            { "TID", tid },
            { "SESS", "1" },
            { "USER", m_personaName },
            { "TITL", "NFS-2007" },
            { "PROD", "nfs-pc" },
        });
    }
    else if (memcmp(cmd, "RGET", 4) == 0)
    {
        appendPacket(out, "RGET", 0, {
            { "TID", tid },
            { "SIZE", "0" },
        });
    }
    else if (memcmp(cmd, "PGET", 4) == 0)
    {
        appendPacket(out, "PGET", 0, {
            { "TID", tid },
            { "SIZE", "0" },
        });
    }
    else if (memcmp(cmd, "USCH", 4) == 0)
    {
        appendPacket(out, "USCH", 0, {
            { "TID", tid },
            { "SIZE", "0" },
        });
    }
    else
    {
        // PRES, PSET, PADD, PDEL, SEND, PING, DISC, etc.
        appendPacket(out, cmd, 0, { { "TID", tid } });
    }
}

}} // namespace nfsc::online
