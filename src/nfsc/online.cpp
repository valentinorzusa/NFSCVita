// Offline EA Nation + AI Bots integration for Need for Speed Carbon on PS Vita.
//
// Wires the embedded FESL 2.9 / Theater / Messenger / Stats server (online_server.cpp) into the
// virtual Winsock layer (ws2_32.cpp) and overrides five guest functions so every Online Mode
// (Quick Match, Custom Match, Ranked & Unranked, Circuit, Sprint, Speedtrap, Canyon Duel,
// Pursuit Tag, Pursuit Knockout, Crew Online, Leaderboards, XP Level 1-50, and all Online Reward
// Cards) plays 100% offline against Carbon's native OnlineLocalAI bots.
//
// Settings:
//   offline_online = on | off  (default: on)
//   online_log     = on | off  (default: on)

#include "online.h"
#include "online_server.h"

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <winapi/ws2_32.h>
#include <x86.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace nfsc
{

void sub_57cf20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_57cf80_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5a9840_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_63e540_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_831040_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

// 8 x 32-byte static guest string slots in the mapped zero padding after .rsrc (0x00c2b500..0x00c2b5ff),
// well clear of main.cpp (0xc2b400..0xc2b404) and widescreen.cpp (0xc2b440..0xc2b468).
constexpr reg32 BotNameSlotBase   = 0x00c2b500;
constexpr reg32 BotNameSlotStride = 32;

// Carbon globals verified from NFSC.exe PC v1.4:
constexpr reg32 AddrOnlineAIEnabled  = 0x00a7b380; // byte g_OnlineAIEnabled (default 1)
constexpr reg32 AddrIsOnlineRace     = 0x00b4d854; // dword read by sub_75cf70 (IsOnlineRace)
constexpr reg32 AddrOnlineSessionMgr = 0x00bba418; // ptr read by sub_4a1aa0 (IsOnlineSessionActive)

online::OfflineServer s_server;
bool                  s_enabled = false;
bool                  s_verboseLog = true;
std::atomic<uint32_t> s_botSpawnCounter{0};

bool isOnlineActive(win32::WinApplication* app)
{
    if (app->getMemory<reg32>(AddrIsOnlineRace) != 0)
        return true;
    const reg32 mgr = app->getMemory<reg32>(AddrOnlineSessionMgr);
    if (!mgr || !win32::MemMap::isGuestRange(mgr + 4, 4))
        return false;
    const reg32 inner = app->getMemory<reg32>(mgr + 4);
    if (!inner || !win32::MemMap::isGuestRange(inner + 0x10, 4))
        return false;
    return app->getMemory<reg32>(inner + 0x10) != 0;
}

} // namespace

namespace online
{

void init(win32::WinApplication& app, const char* dataDirectory)
{
    s_enabled = pf::Config::getBool("offline_online", true);
    s_verboseLog = pf::Config::getBool("online_log", true);
    if (!s_enabled)
    {
        win32::ws2_32::setVirtualNet(nullptr);
        pf::logInfo("online: offline_online=off (Winsock stays offline)");
        return;
    }

    // Populate static guest bot-name table for OnlineLocalAI (sub_831040).
    size_t botCount = 0;
    const BotPersona* bots = OfflineServer::botPersonas(&botCount);
    for (size_t i = 0; i < botCount && i < 8; ++i)
    {
        const reg32 slot = BotNameSlotBase + reg32(i) * BotNameSlotStride;
        char* dst = reinterpret_cast<char*>(win32::g_guestBase + slot);
        memset(dst, 0, BotNameSlotStride);
        strncpy(dst, bots[i].name, BotNameSlotStride - 1);
    }

    // Ensure Carbon's native OnlineLocalAI switch is enabled.
    app.getMemory<x86::reg8>(AddrOnlineAIEnabled) = 1;

    const std::string profilePath = std::string(dataDirectory) + "/online_profile.ini";
    s_server.init(profilePath, s_verboseLog);
    win32::ws2_32::setVirtualNet(&s_server);
    pf::logInfo("online: offline EA Nation bot mode enabled (offline_online=on, online_log=%s)",
                s_verboseLog ? "on" : "off");
}

void shutdown()
{
    if (!s_enabled)
        return;
    win32::ws2_32::setVirtualNet(nullptr);
    s_server.shutdown();
    s_enabled = false;
}

void onPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    RC_USE(cpu);
    if (!s_enabled)
        return;
    // Keep OnlineLocalAI always enabled while offline bot mode is active.
    if (app->getMemory<x86::reg8>(AddrOnlineAIEnabled) == 0)
        app->getMemory<x86::reg8>(AddrOnlineAIEnabled) = 1;
}

} // namespace online

namespace native
{

// 0x0057cf20 (thiscall, 0 stack args): HasEnoughPlayersForRankedOrCrew (normally >= 2 solo / >= 4 crew).
// Always allow 1 human player + OnlineLocalAI bots to launch Ranked & Crew matches offline.
void sub_57cf20(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_enabled)
    {
        sub_57cf20_guest(app, cpu);
        return;
    }
    cpu.eax = 1;
    cpu.esp += 4;
}

// 0x0057cf80 (thiscall, 0 stack args): GameRoom HasEnoughPlayers (playerCount >= [this + 0x100]).
// Force minPlayers = 1 and return true so Custom Match & Quick Match launch immediately with bots.
void sub_57cf80(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_enabled)
    {
        sub_57cf80_guest(app, cpu);
        return;
    }
    if (cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 0x100, 4))
        app->getMemory<reg32>(cpu.ecx + 0x100) = 1;
    cpu.eax = 1;
    cpu.esp += 4;
}

// 0x005a9840 (thiscall, 0 stack args): GameRoom status / Launch label update.
// Force minPlayers ([this + 0x100]) = 1 before delegating so the UI reflects Launch-ready state.
void sub_5a9840(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_enabled && cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 0x100, 4))
        app->getMemory<reg32>(cpu.ecx + 0x100) = 1;
    sub_5a9840_guest(app, cpu);
}

// 0x0063e540 (thiscall, 0 stack args): RaceParameters::GetAIOpponentsEnabled().
// During an active online session / race, force AI opponents ON for every mode (Ranked, Unranked,
// Circuit, Sprint, Speedtrap, Canyon Duel, Pursuit Tag, Pursuit Knockout) while leaving offline
// Career / Quick Race / Challenge Series completely untouched.
void sub_63e540(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_enabled && isOnlineActive(app) && cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 4, 4)
        && app->getMemory<reg32>(cpu.ecx + 4) != 0)
    {
        cpu.eax = 1;
        cpu.esp += 4;
        return;
    }
    sub_63e540_guest(app, cpu);
}

// 0x00831040 (thiscall, 3 stack args: presetId, vehicle, const char* name): creates an OnlineLocalAI
// racer and registers its RacerInfo (HUD / standings / minimap). Assigns Carbon rival names
// (EA_Mod_Cross, Darius_Bot, Kenji_Bot, Wolf_Bot, Angie_Bot, Nikki_Bot, Neville_Bot).
void sub_831040(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_enabled)
    {
        size_t botCount = 0;
        const online::BotPersona* bots = online::OfflineServer::botPersonas(&botCount);
        if (botCount > 0)
        {
            const uint32_t idx = s_botSpawnCounter.fetch_add(1) % uint32_t(botCount);
            const reg32 nameSlot = BotNameSlotBase + idx * BotNameSlotStride;
            app->getMemory<reg32>(cpu.esp + 0xc) = nameSlot;
            if (s_verboseLog)
                pf::logInfo("online: spawning OnlineLocalAI bot \"%s\"", bots[idx].name);
        }
    }
    sub_831040_guest(app, cpu);
}

} // namespace native

} // namespace nfsc
