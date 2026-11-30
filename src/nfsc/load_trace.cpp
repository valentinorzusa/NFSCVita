// Diagnostic wrappers around the game's callback queue and the car loader (generate.py NATIVE_OVERRIDES), for the
// quick race freeze when the teammate's car finished loading in the menu (STATUS runs 302-309): the car loader
// 0xb77018 waits with its busy flag [+0x14] set while no callback is queued to clear it.
//
// Setting load_trace=on logs, at most TraceLines lines:
//   006997a0 queue(callback, argument, defer)   cdecl: the entry, the queue counts, the caller
//   006b68d0 run the queue                      entry/exit counts when there is work, and the nesting depth
//   007d7440 car preview start (thiscall; car)  the car, its done byte +0x19, the loader flag
//   007e6e00 car loader re-check (thiscall; car) the loader flag before and after, the preview state
//   007e4b30 race start: unload cars            entry and exit
// Off (default), each calls the translated body and nothing else.

#include "movies.h"
#include <lib/memmap.h>
#include <lib/winapp.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

namespace win32
{
uint64_t lastFrameUs();     // src/lib/winapp.cpp
}

namespace nfsc
{

void sub_6997a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b68d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a7230(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d7440_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e6e00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e4b30_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 QueueCount = 0x00a995dc, DeferredCount = 0x00a995e4, Running = 0x00a995e0;
const reg32 UnpackCount = 0x00a995d8, IssuedCount = 0x00a99698, IssuedHead = 0x00a99a94, QueuedHead = 0x00a99c40;
const reg32 GameFlow = 0x00a99bbc;
const reg32 LoaderFlag = 0x00b7702c, PreviewState = 0x00b76894;
const reg32 TrackStreamer = 0x00b70650, TrackStreamerBusy = 0x00a995f8;
const int TraceLines = 30000;

bool tracing()
{
    static pf::LazyBool on_setting;
    const bool on = on_setting.get("load_trace", false);
    static int s_lines = 0;
    if (!on || s_lines >= TraceLines)
        return false;
    if (++s_lines == TraceLines)
        pf::logInfo("load_trace: line limit reached");
    return true;
}

int s_depth = 0;
// True while 007e4b30 (race start: unload cars) runs: it spins `while [LoaderFlag] call 006b68d0` without a wait
// or a Present, so it never gives up the execution lock. Run 313: the car reads it waits for sat queued at EA's job
// worker (thread 6, entry 008d6b40), which thread_normal keeps at normal priority, so yieldContext never hands it
// the lock: deadlock (quick race freeze when the teammate's car loaded in the menu, issue #1).
bool s_raceStartWait = false;

// Setting race_start_yield (default on): in that loop, give up the execution lock for 1 ms per pass.
void raceStartYield(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool on_setting;
    const bool on = on_setting.get("race_start_yield", true);
    static bool s_logged = false;
    if (!on || !s_raceStartWait || !rc::ld32(LoaderFlag) || !app->holdsContext(cpu))
        return;
    if (!s_logged)
    {
        s_logged = true;
        pf::logInfo("load_trace: race start waits for the car loader; yielding the execution lock (race_start_yield)");
    }
    app->unlockContext(cpu);
    pf::sleepUs(1000);
    app->lockContext(cpu);
}

// Any wait loop that pumps 006b68d0 without a Present has the same deadlock when what it waits for needs an EA job
// worker: 006b7be0 (close a file handle) spins `while ([handle + 0x30] == 0) call 006b68d0` until its read is done,
// and the read's completion runs on job worker 0 (issue #9: black screen after the Kenji boss race, FEAnyMovie.fng
// open, worker 0 with one job, one issued read, main thread holding the lock for 10+ minutes).
// Setting pump_yield (default on): once the pump ran PumpSpins times since the last Present and that Present is
// PumpIdleUs old, each further pass while a job worker (entry 008d6b40) has a job gives up the lock for 200 us.
// Keep PumpIdleUs at 16 ms (down from 100 ms) so blocking waits like TrackStreamer::BlockUntilLoaded (007a7e80)
// hand the execution lock to the EA IO worker promptly instead of burning 100 ms per stall.
const unsigned PumpSpins = 16;
const uint64_t PumpIdleUs = 16000;

bool workerBusy()
{
    static reg32 s_workers[4] = {};
    static unsigned s_found = 0;
    if (s_found < 2)
    {
        s_found = 0;
        for (unsigned i = 0; i < 4; ++i)
        {
            s_workers[i] = win32::kernel32::threadParameter(0x008d6b40, i);
            if (s_workers[i])
                ++s_found;
        }
    }
    for (unsigned i = 0; i < 4; ++i)
        if (s_workers[i] && rc::ld32(s_workers[i] + 0x10))
            return true;
    return false;
}

void pumpYield(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool on_setting;
    if (!on_setting.get("pump_yield", true))
        return;
    static uint64_t s_frame = 0;
    static unsigned s_spins = 0;
    static uint32_t s_episodes = 0, s_yields = 0;
    const uint64_t frame = win32::lastFrameUs();
    if (frame != s_frame)
    {
        if (s_yields && s_episodes <= 20)
            pf::logInfo("load_trace: pump_yield: frames again after %u yields", s_yields);
        s_frame = frame;
        s_spins = s_yields = 0;
        return;
    }
    if (++s_spins < PumpSpins || pf::ticksUs() - frame < PumpIdleUs || !workerBusy() || !app->holdsContext(cpu))
        return;
    if (s_yields++ == 0 && ++s_episodes <= 20)
        pf::logInfo("load_trace: the loader pump spins without a frame (%u passes) while a job worker has work; "
                    "yielding the execution lock (pump_yield)", s_spins);
    app->unlockContext(cpu);
    pf::sleepUs(200);
    app->lockContext(cpu);
}

bool hasReadyLoaderWork(bool includeDeferred)
{
    if (rc::ld32(QueueCount) != 0 || rc::ld32(UnpackCount) != 0)
        return true;
    if (includeDeferred && rc::ld32(DeferredCount) != 0)
        return true;
    const reg32 issued = rc::ld32(IssuedCount);
    if (issued > 0)
    {
        const reg32 head = rc::ld32(IssuedHead);
        if (head && head != IssuedHead && win32::MemMap::isGuestRange(head + 0x40, 4) && rc::ld32(head + 0x40) != 1)
            return true;
    }
    return issued == 0 && rc::ld32(QueuedHead) != QueuedHead;
}

bool hasInFlightRead()
{
    if (rc::ld32(IssuedCount) == 0)
        return false;
    const reg32 head = rc::ld32(IssuedHead);
    return head && head != IssuedHead && win32::MemMap::isGuestRange(head + 0x40, 4) && rc::ld32(head + 0x40) == 1;
}

bool trackStreamerActive()
{
    const reg32 sections = rc::ld32(TrackStreamer);
    const int32_t count = int32_t(rc::ld32(TrackStreamer + 4u));
    const reg32 phase = rc::ld32(TrackStreamer + 0x1f0u);
    return sections != 0u && count > 0 && phase >= 1u && phase <= 6u;
}

bool kickTrackStreamer(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 retEsp, bool clearYieldAfterUnload)
{
    static bool s_inKick = false;
    if (s_inKick || rc::ld8(TrackStreamerBusy) != 0u || !trackStreamerActive())
        return false;
    if (rc::ld32(TrackStreamer + 0x20u) != 0u)
        return false;
    if (!clearYieldAfterUnload && rc::ld8(TrackStreamer + 0x328u) != 0u)
        return false;

    if (clearYieldAfterUnload)
        rc::st8(TrackStreamer + 0x328u, 0u);

    const reg32 savedEax = cpu.eax, savedEcx = cpu.ecx, savedEdx = cpu.edx;
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    s_inKick = true;
    ++s_depth;
    cpu.ecx = TrackStreamer;
    cpu.esp = retEsp - 4u; // thiscall 0-arg: callee's ret pops this return-address slot
    sub_7a7230(app, cpu);
    --s_depth;
    s_inKick = false;
    cpu.eax = savedEax;
    cpu.ecx = savedEcx;
    cpu.edx = savedEdx;
    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = retEsp;
    return true;
}

// Settings fast_car_load (default on) & fast_track_stream (default on):
// 1. Carbon's main loader pump 0x006b68d0 completes at most 1 QueuedFile and unpacks 1 ResourceFile per call, so in
//    menus/loading screens cars took 5-12 s at 30 fps. Drain multiple ready passes within a per-frame time budget.
// 2. Carbon's main loop calls TrackStreamer::ServiceStreaming (0x007a7230) AFTER 0x006b68d0, creating a 45 ms
//    inter-frame bubble on every 2-section wave, plus another 45 ms stall via [TrackStreamer+0x328] after unloads.
//    During distant busted cutscenes (GameFlow==6 with [TrackStreamer+0x1fb]==1, >=30 m camera jump) and loading
//    screens (GameFlow 1/4/5), kick TrackStreamer between waves, clear +0x328, and yield 250 us slices for in-flight
//    SD reads so the map loads 3-5x faster. During normal driving, kick TrackStreamer to issue the next wave's SD read
//    in the same frame (no IO sleep/yield -> zero FPS cost).
void fastCarLoadPump(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_onSetting;
    static pf::LazyBool s_trackSetting;
    const bool fastCar = s_onSetting.get("fast_car_load", true);
    const bool fastTrack = s_trackSetting.get("fast_track_stream", true);
    if ((!fastCar && !fastTrack) || s_raceStartWait || nfsc::movies::isPlaying())
        return;

    // Log car load durations in the front end (LoaderFlag 0 -> 1 -> 0).
    static bool s_trackingCar = false;
    static uint64_t s_carStartUs = 0;
    static uint32_t s_carExtraPasses = 0;
    const reg32 flow = rc::ld32(GameFlow);
    const bool frontEnd = flow == 3u;
    const bool loadingScreen = (flow == 1u || flow == 4u || flow == 5u);
    const bool carLoading = rc::ld32(LoaderFlag) != 0;
    if (frontEnd && carLoading && !s_trackingCar)
    {
        s_trackingCar = true;
        s_carStartUs = pf::ticksUs();
        s_carExtraPasses = 0;
    }
    else if (s_trackingCar && (!carLoading || !frontEnd))
    {
        const uint32_t ms = uint32_t((pf::ticksUs() - s_carStartUs) / 1000);
        if (ms >= 50)
            pf::logInfo("fast_car_load: car loaded in %u ms (%u extra pump passes)", unsigned(ms),
                        unsigned(s_carExtraPasses));
        s_trackingCar = false;
    }

    // Track distant teleport streaming (e.g. busted cutscene jumping >= 30 m across Palmont City).
    static bool s_trackingTeleport = false;
    static uint64_t s_tpStartUs = 0;
    static uint32_t s_tpPasses = 0, s_tpKicks = 0;
    const bool tsActive = fastTrack && trackStreamerActive();
    const bool tsTeleport = tsActive && rc::ld8(TrackStreamer + 0x1fbu) != 0u;
    if (tsTeleport && !s_trackingTeleport)
    {
        s_trackingTeleport = true;
        s_tpStartUs = pf::ticksUs();
        s_tpPasses = 0;
        s_tpKicks = 0;
    }
    else if (s_trackingTeleport && !tsTeleport)
    {
        const uint32_t ms = uint32_t((pf::ticksUs() - s_tpStartUs) / 1000);
        if (ms >= 50)
            pf::logInfo("fast_track_stream: teleport map loaded in %u ms (%u pump passes, %u stream kicks)",
                        unsigned(ms), unsigned(s_tpPasses), unsigned(s_tpKicks));
        s_trackingTeleport = false;
    }

    const bool anyWork = (fastCar && (carLoading || rc::ld32(IssuedCount) != 0 || rc::ld32(QueuedHead) != QueuedHead
                                      || rc::ld32(UnpackCount) != 0))
                      || tsActive;
    if (!anyWork)
        return;

    static uint64_t s_budgetFrame = 0;
    static uint64_t s_frameBoostUs = 0;
    static uint32_t s_framePasses = 0;
    static uint32_t s_frameTrackKicks = 0;
    const uint64_t frame = win32::lastFrameUs();
    if (frame != s_budgetFrame)
    {
        s_budgetFrame = frame;
        s_frameBoostUs = 0;
        s_framePasses = 0;
        s_frameTrackKicks = 0;
    }

    const bool urgentStream = frontEnd || loadingScreen || tsTeleport;
    const uint64_t budgetUs = tsTeleport ? 24000u : (urgentStream ? 18000u : 5000u);
    const uint32_t maxPasses = urgentStream ? 48u : 12u;
    const uint32_t maxTrackKicks = urgentStream ? 24u : 2u;
    const x86::reg32 retEsp = cpu.esp;

    while (!cpu.terminate && s_frameBoostUs < budgetUs && s_framePasses < maxPasses)
    {
        const uint64_t t0 = pf::ticksUs();
        const bool curCarLoading = rc::ld32(LoaderFlag) != 0;
        const bool curTsActive = fastTrack && trackStreamerActive();
        const bool curTsTeleport = curTsActive && rc::ld8(TrackStreamer + 0x1fbu) != 0u;
        const bool curUrgent = frontEnd || loadingScreen || curTsTeleport;
        if (hasReadyLoaderWork(frontEnd && curCarLoading))
        {
            cpu.esp = retEsp - 4; // cdecl 0-arg call: callee's ret pops this return-address slot
            ++s_depth;
            sub_6b68d0_guest(app, cpu);
            --s_depth;
            cpu.esp = retEsp;
            ++s_framePasses;
            if (s_trackingCar)
                ++s_carExtraPasses;
            if (s_trackingTeleport)
                ++s_tpPasses;
            s_frameBoostUs += pf::ticksUs() - t0;
        }
        else if (curTsActive && s_frameTrackKicks < maxTrackKicks && rc::ld32(TrackStreamer + 0x20u) == 0u
                 && rc::ld32(IssuedCount) == 0u && rc::ld32(QueuedHead) == QueuedHead
                 && kickTrackStreamer(app, cpu, retEsp, curUrgent))
        {
            ++s_frameTrackKicks;
            if (s_trackingTeleport)
                ++s_tpKicks;
            s_frameBoostUs += pf::ticksUs() - t0;
            // If TrackStreamer just unloaded sections it sets +0x328=1; during urgent loads let the next pass
            // immediately allocate & queue into the freed space. Otherwise if no new work was queued, stop spinning.
            const bool unloadedWait = curUrgent && rc::ld8(TrackStreamer + 0x328u) != 0u;
            if (!unloadedWait && !hasReadyLoaderWork(frontEnd && curCarLoading) && !hasInFlightRead()
                && rc::ld32(TrackStreamer + 0x20u) == 0u)
                break;
        }
        else if (curUrgent && (curCarLoading || curTsActive || rc::ld32(QueuedHead) != QueuedHead)
                 && hasInFlightRead() && app->holdsContext(cpu))
        {
            app->unlockContext(cpu);
            pf::sleepUs(250);
            app->lockContext(cpu);
            s_frameBoostUs += pf::ticksUs() - t0;
        }
        else
        {
            break;
        }
    }

    if (s_trackingCar && rc::ld32(LoaderFlag) == 0)
    {
        const uint32_t ms = uint32_t((pf::ticksUs() - s_carStartUs) / 1000);
        if (ms >= 50)
            pf::logInfo("fast_car_load: car loaded in %u ms (%u extra pump passes)", unsigned(ms),
                        unsigned(s_carExtraPasses));
        s_trackingCar = false;
    }
    if (s_trackingTeleport && !(fastTrack && trackStreamerActive() && rc::ld8(TrackStreamer + 0x1fbu) != 0u))
    {
        const uint32_t ms = uint32_t((pf::ticksUs() - s_tpStartUs) / 1000);
        if (ms >= 50)
            pf::logInfo("fast_track_stream: teleport map loaded in %u ms (%u pump passes, %u stream kicks)",
                        unsigned(ms), unsigned(s_tpPasses), unsigned(s_tpKicks));
        s_trackingTeleport = false;
    }
}

}

namespace native
{

void sub_6997a0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (tracing())
        pf::logInfo("load_trace: queue %08x(%08x) defer %u from %08x | running %u queue %u deferred %u flag %u",
                    unsigned(rc::ld32(cpu.esp + 4)), unsigned(rc::ld32(cpu.esp + 8)),
                    unsigned(rc::ld8(cpu.esp + 12)), unsigned(rc::ld32(cpu.esp)), unsigned(rc::ld8(Running)),
                    unsigned(rc::ld32(QueueCount)), unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld32(LoaderFlag)));
    sub_6997a0_guest(app, cpu);
}

void sub_6b68d0(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 queued = rc::ld32(QueueCount), deferred = rc::ld32(DeferredCount);
    const bool work = queued || deferred;
    if (work && tracing())
        pf::logInfo("load_trace: run depth %d | queue %u deferred %u, first %08x(%08x)", s_depth, unsigned(queued),
                    unsigned(deferred), unsigned(rc::ld32(0x00a99358)), unsigned(rc::ld32(0x00a9935c)));
    ++s_depth;
    sub_6b68d0_guest(app, cpu);
    --s_depth;
    if (s_depth == 0)
    {
        raceStartYield(app, cpu);
        pumpYield(app, cpu);
        fastCarLoadPump(app, cpu);
    }
    if (work && tracing())
        pf::logInfo("load_trace: run depth %d done | queue %u deferred %u flag %u", s_depth,
                    unsigned(rc::ld32(QueueCount)), unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld32(LoaderFlag)));
}

void sub_7d7440(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 car = rc::ld32(cpu.esp + 4);
    const reg32 self = cpu.ecx;
    if (tracing())
        pf::logInfo("load_trace: preview start this %08x car %08x done %u id %08x from %08x | flag %u state %u",
                    unsigned(self), unsigned(car), car ? unsigned(rc::ld8(car + 0x19)) : 0u,
                    car ? unsigned(rc::ld32(car + 8)) : 0u, unsigned(rc::ld32(cpu.esp)),
                    unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(PreviewState)));
    sub_7d7440_guest(app, cpu);
    if (tracing())
        pf::logInfo("load_trace: preview start returns %u | flag %u", unsigned(cpu.eax), unsigned(rc::ld32(LoaderFlag)));
}

void sub_7e6e00(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 car = rc::ld32(cpu.esp + 4);
    const reg32 before = rc::ld32(LoaderFlag);
    sub_7e6e00_guest(app, cpu);
    if (tracing())
        pf::logInfo("load_trace: re-check car %08x | flag %u -> %u, state %u, car done %u", unsigned(car),
                    unsigned(before), unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(PreviewState)),
                    car ? unsigned(rc::ld8(car + 0x19)) : 0u);
}

void sub_7e4b30(win32::WinApplication* app, x86::CPU& cpu)
{
    if (tracing())
        pf::logInfo("load_trace: unload cars from %08x | flag %u queue %u deferred %u running %u",
                    unsigned(rc::ld32(cpu.esp)), unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(QueueCount)),
                    unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld8(Running)));
    s_raceStartWait = true;
    sub_7e4b30_guest(app, cpu);
    s_raceStartWait = false;
    if (tracing())
        pf::logInfo("load_trace: unload cars done | flag %u", unsigned(rc::ld32(LoaderFlag)));
}

}

}
