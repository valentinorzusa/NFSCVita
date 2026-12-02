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
#include <lib/heap.h>
#include <lib/memmap.h>
#include <lib/winapp.h>
#include <winapi/d3d9_native.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/gxm.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>
#include <algorithm>
#include <cstdio>

namespace win32
{
uint64_t lastFrameUs();     // src/lib/winapp.cpp
}

namespace nfsc
{

void sub_6997a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b68d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_725b40(win32::WinApplication* app, x86::CPU& cpu);
void sub_726090(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a7230(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d7440_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e46c0(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e6e00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e4b30_guest(win32::WinApplication* app, x86::CPU& cpu);

uint32_t drainDeferredTextures(win32::WinApplication* app, x86::CPU& cpu);
uint32_t drainDeferredVertexBuffers(win32::WinApplication* app, x86::CPU& cpu);
void trimCarCache(win32::WinApplication* app, x86::CPU& cpu);
bool oomReclaimCallback(win32::WinApplication* app, x86::CPU& cpu);
void installTrackPoolOverflow(win32::WinApplication& app);

namespace
{

using x86::reg32;

const reg32 QueueCount = 0x00a995dc, DeferredCount = 0x00a995e4, Running = 0x00a995e0;
const reg32 UnpackCount = 0x00a995d8, IssuedCount = 0x00a99698, IssuedHead = 0x00a99a94, QueuedHead = 0x00a99c40;
const reg32 GameFlow = 0x00a99bbc;
const reg32 CarLoader = 0x00b77018, LoaderFlag = 0x00b7702c, PreviewState = 0x00b76894;
const reg32 CarLoaderLoaded = 0x00b77034, CarLoaderUsed = 0x00b77038, CarLoaderPool = 0x00b77084;
const reg32 DeferredVbHead = 0x00b1dbf8, DeferredTexHead = 0x00b1eab0, DeviceLostFlag = 0x00ab09ec;
const reg32 TrackStreamer = 0x00b70650, TrackStreamerBusy = 0x00a995f8, TrackCompactDepth = 0x00a8ff90;
const reg32 Pool7AllocAddr = 0x007a2480, Pool7LargestAddr = 0x007a2520;
const int TraceLines = 30000;

win32::MethodPtr s_origPool7Alloc = nullptr;
win32::MethodPtr s_origPool7Largest = nullptr;

// TrackStreamer Pool 7 overflow (setting track_overflow_mb, default 40 MB, 0 = off):
// On Vita, stream_track_kb is capped at 46 MB (vs PC 70 MB) only so the permanent Pool 7 leaves room for Y0's 74.4 MB
// initial load buffer (city_reserve). Once Y0 unpacks and frees that 74.4 MB, it sits idle at the top of the guest
// arena while Downtown switchbacks (B41 = 10.34 MB + 7.15 MB compaction, working set 38.8-53.2 MB) overflow Pool 7 and
// force TrackStreamer (sub_7a7060 -> sub_7a2a90) to permanently drop needed road/world sections even at 0 km/h.
// Only TrackStreamer section/compaction allocations pass flags 0x2087 (or 0x20c7 with bit 0x40 toggled) while
// TrackStreamerBusy [0xa995f8] != 0 or TrackCompactDepth [0xa8ff90] != 0, and all three section free sites (0079e75a,
// 0079a2b5, 006adc6d) are patched to call msvcr71 free(), which frees guest-heap blocks directly and forwards native
// Pool 7 blocks to bFree. Native Pool 7 is always tried first; only excess spills to 4 KB-aligned high-arena blocks.
reg32 trackOverflowAvailable(bool compacting)
{
    static pf::LazyInt s_capSetting;
    const int capMb = s_capSetting.get("track_overflow_mb", 40);
    if (capMb <= 0)
        return 0u;
    const reg32 capBytes = reg32(std::min(capMb, 64)) * 1024u * 1024u;
    const reg32 compactReserve = capBytes > 16u * 1024u * 1024u ? (12u * 1024u * 1024u) : (capBytes / 4u);
    const reg32 limitBytes = compacting ? capBytes : (capBytes - compactReserve);
    const reg32 used = win32::heap::overflowUsed();
    if (used >= limitBytes)
        return 0u;
    reg32 totalFree = 0u, largestFree = 0u;
    win32::MemMap::freeStats(totalFree, largestFree);
    // Keep 16 MB guest headroom for normal section loads (so overflow stays 0 during Y0's 74.4 MB load),
    // and 4 MB during compaction (which frees the larger source buffer immediately after copying).
    const reg32 reserveFree = compacting ? (4u * 1024u * 1024u) : (16u * 1024u * 1024u);
    if (totalFree <= reserveFree)
        return 0u;
    const reg32 guestHeadroom = std::min(totalFree - reserveFree, largestFree);
    return std::min(limitBytes - used, guestHeadroom);
}

void pool7AllocHook(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 size = rc::ld32(cpu.esp + 8u);
    const reg32 flags = rc::ld32(cpu.esp + 0x14u);
    s_origPool7Alloc(app, cpu);
    if (cpu.eax != 0u || size == 0u)
        return;
    if ((flags & ~0x40u) != 0x2087u)
        return;
    const bool compacting = rc::ld32(TrackCompactDepth) != 0u;
    const bool streaming = rc::ld8(TrackStreamerBusy) != 0u;
    if (!streaming && !compacting)
        return;
    const reg32 avail = trackOverflowAvailable(compacting);
    if (size > avail)
        return;
    const reg32 addr = win32::heap::tryAllocateOverflow(size);
    if (!addr)
        return;
    cpu.eax = addr;
    static uint32_t s_allocCount = 0;
    static uint32_t s_peakMb = 0;
    const uint32_t usedMb = (win32::heap::overflowUsed() + 512u * 1024u) / (1024u * 1024u);
    ++s_allocCount;
    if (s_allocCount <= 12u || usedMb > s_peakMb)
    {
        if (usedMb > s_peakMb)
            s_peakMb = usedMb;
        pf::logInfo("track_overflow: %s %u KB at 0x%08x (live %u MB, peak %u MB, #%u)",
                    compacting ? "compact" : "section", unsigned((size + 1023u) / 1024u), unsigned(addr),
                    unsigned(usedMb), unsigned(s_peakMb), unsigned(s_allocCount));
    }
}

void pool7LargestHook(win32::WinApplication* app, x86::CPU& cpu)
{
    s_origPool7Largest(app, cpu);
    if (rc::ld8(TrackStreamerBusy) == 0u)
        return;
    const reg32 avail = trackOverflowAvailable(false);
    if (avail > cpu.eax)
        cpu.eax = avail;
}

void logDroppedTrackSections()
{
    static reg32 s_lastDropped = 0u;
    static reg32 s_lastBytes = 0u;
    const reg32 dropped = rc::ld32(TrackStreamer + 0x214u);
    const reg32 droppedBytes = rc::ld32(TrackStreamer + 0x210u);
    if (dropped == s_lastDropped && droppedBytes == s_lastBytes)
        return;
    s_lastDropped = dropped;
    s_lastBytes = droppedBytes;
    if (dropped == 0u)
        return;
    char ids[160];
    int at = 0;
    ids[0] = 0;
    const reg32 limit = std::min<reg32>(dropped, 12u);
    for (reg32 i = 0; i < limit; ++i)
    {
        const reg32 sec = rc::ld32(TrackStreamer + 0x218u + i * 4u);
        if (!sec || !win32::MemMap::isGuestRange(sec, 0x1cu))
            continue;
        const int16_t num = int16_t(rc::ld16(sec + 8u));
        const reg32 sz = rc::ld32(sec + 0x18u);
        at += snprintf(ids + at, sizeof(ids) - size_t(at), " %d(%uKB)", int(num), unsigned((sz + 1023u) / 1024u));
        if (at >= int(sizeof(ids)) - 20)
            break;
    }
    pf::logInfo("track_stream: Pool 7 OOM dropped %u needed section(s) (%u KB, overflow %u KB):%s",
                unsigned(dropped), unsigned(droppedBytes / 1024u),
                unsigned(win32::heap::overflowUsed() / 1024u), ids);
}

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
    const uint32_t maxTrackKicks = urgentStream ? 24u : 4u;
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
            drainDeferredTextures(app, cpu);
            drainDeferredVertexBuffers(app, cpu);
            ++s_framePasses;
            if (s_trackingCar)
                ++s_carExtraPasses;
            if (s_trackingTeleport)
                ++s_tpPasses;
            s_frameBoostUs += pf::ticksUs() - t0;
        }
        else if (curTsActive && s_frameTrackKicks < maxTrackKicks && rc::ld32(TrackStreamer + 0x20u) == 0u)
        {
            const reg32 prevPhase = rc::ld32(TrackStreamer + 0x1f0u);
            if (!kickTrackStreamer(app, cpu, retEsp, true))
                break;
            drainDeferredTextures(app, cpu);
            drainDeferredVertexBuffers(app, cpu);
            ++s_frameTrackKicks;
            if (s_trackingTeleport)
                ++s_tpKicks;
            s_frameBoostUs += pf::ticksUs() - t0;
            // If TrackStreamer just unloaded sections it sets +0x328=1; let the next pass immediately allocate &
            // queue the next wave's async SD read instead of stalling 1-3 frames idle on every section boundary.
            const bool unloadedWait = rc::ld8(TrackStreamer + 0x328u) != 0u;
            const bool madeProgress = unloadedWait || rc::ld32(TrackStreamer + 0x20u) != 0u
                                   || rc::ld32(TrackStreamer + 0x1f0u) != prevPhase
                                   || hasReadyLoaderWork(frontEnd && curCarLoading);
            if (!madeProgress)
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

    logDroppedTrackSections();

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

// Carbon's eTexture::Uninit (0x00721f10) and texture replacement (0x00725cb2) do NOT Release() D3D9 textures
// immediately; they append each IDirect3DTexture9* to the circular FIFO at 0x00b1eab0, and the per-frame drainer
// sub_726090 (0x00726090) releases at most 3 textures per frame. Teleporting across Palmont City unloads hundreds
// of track textures into 0x00b1eab0 right before an 8-car Race War paints temporary 4 MB 1024x1024 A8R8G8B8 car
// vinyl textures (sub_7d7580 -> sub_732ca0); those dead 4 MB vinyl textures get trapped behind hundreds of track
// textures in the 3/frame FIFO (+48 MB VRAM spike -> GPU OOM -> null deref). On PS Vita, Texture::~Texture()
// already defers GPU frees safely in FrameRenderer::m_pending (checked against both completed GPU frames and async
// texture uploads), so draining 0x00b1eab0 completely is instant and safe. Setting drain_deferred_textures (on).
uint32_t drainDeferredTextures(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_onSetting;
    if (!s_onSetting.get("drain_deferred_textures", true) || cpu.terminate || !app->holdsContext(cpu))
        return 0u;
    static bool s_draining = false;
    if (s_draining || rc::ld8(DeviceLostFlag) != 0u)
        return 0u;
    reg32 head = rc::ld32(DeferredTexHead);
    if (!head || head == DeferredTexHead || !win32::MemMap::isGuestRange(head, 12))
        return 0u;

    uint32_t pending = 0;
    for (reg32 node = head; node && node != DeferredTexHead && pending < 16384u; ++pending)
    {
        if (!win32::MemMap::isGuestRange(node, 12))
            break;
        const reg32 next = rc::ld32(node);
        if (next == node)
            break;
        node = next;
    }
    if (!pending)
        return 0u;

    const reg32 savedEax = cpu.eax, savedEcx = cpu.ecx, savedEdx = cpu.edx;
    const reg32 savedEbx = cpu.ebx, savedEsp = cpu.esp, savedEbp = cpu.ebp;
    const reg32 savedEsi = cpu.esi, savedEdi = cpu.edi, savedIp = cpu.ip;
    const x86::CPU::Flags savedFlags = cpu.flags;

    s_draining = true;
    uint32_t passes = 0;
    while (!cpu.terminate && passes < 4096u)
    {
        const reg32 before = rc::ld32(DeferredTexHead);
        if (!before || before == DeferredTexHead || !win32::MemMap::isGuestRange(before, 12))
            break;
        cpu.esp = savedEsp - 4u; // cdecl 0-arg: callee's ret pops this return-address slot
        sub_726090(app, cpu);
        cpu.esp = savedEsp;
        ++passes;
        if (rc::ld32(DeferredTexHead) == before)
            break;
    }
    s_draining = false;

    cpu.eax = savedEax;
    cpu.ecx = savedEcx;
    cpu.edx = savedEdx;
    cpu.ebx = savedEbx;
    cpu.esp = savedEsp;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.ip = savedIp;
    cpu.flags = savedFlags;

    uint32_t remain = 0;
    for (reg32 node = rc::ld32(DeferredTexHead); node && node != DeferredTexHead && remain < 16384u; ++remain)
    {
        if (!win32::MemMap::isGuestRange(node, 12))
            break;
        const reg32 next = rc::ld32(node);
        if (next == node)
            break;
        node = next;
    }
    const uint32_t drained = pending > remain ? (pending - remain) : 0u;
    if (drained >= 16u)
    {
        static uint32_t s_burstLogs = 0;
        if (++s_burstLogs <= 24u || (s_burstLogs & (s_burstLogs - 1u)) == 0u)
            pf::logInfo("vram: drained %u deferred textures from 0xb1eab0 (%u passes)",
                        unsigned(drained), unsigned(passes));
    }
    return drained;
}

// Carbon's eSolid::UninitGeometry (0x00721e50) does NOT Release() vertex buffers immediately; it appends each VB to
// the circular list at 0x00b1dbf8, and the per-frame drainer sub_725b40 (0x00725b40) releases at most 3 VBs per frame.
// One unloaded car enqueues ~400-600 VBs (~4 MB), so browsing cars in Dealership (FeCarSelect.fng) or Crew Management
// piles up 3,000+ zombie VBs (~25-35 MB of gxm_buffers) for 60+ seconds until CDRAM + movie phycont are exhausted.
// On PS Vita, Buffer::~Buffer() already defers GPU frees safely in FrameRenderer::m_pending with zero GPU stall, so
// draining 0x00b1dbf8 completely is both instant and safe. Setting drain_deferred_vbs (default on).
uint32_t drainDeferredVertexBuffers(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_onSetting;
    if (!s_onSetting.get("drain_deferred_vbs", true) || cpu.terminate || !app->holdsContext(cpu))
        return 0u;
    static bool s_draining = false;
    if (s_draining)
        return 0u;
    reg32 head = rc::ld32(DeferredVbHead);
    if (!head || head == DeferredVbHead || !win32::MemMap::isGuestRange(head, 12))
        return 0u;

    // Count queued VBs before draining (bounded walk).
    uint32_t pending = 0;
    for (reg32 node = head; node && node != DeferredVbHead && pending < 16384u; ++pending)
    {
        if (!win32::MemMap::isGuestRange(node, 12))
            break;
        const reg32 next = rc::ld32(node);
        if (next == node)
            break;
        node = next;
    }
    if (!pending)
        return 0u;

    const reg32 savedEax = cpu.eax, savedEcx = cpu.ecx, savedEdx = cpu.edx;
    const reg32 savedEbx = cpu.ebx, savedEsp = cpu.esp, savedEbp = cpu.ebp;
    const reg32 savedEsi = cpu.esi, savedEdi = cpu.edi, savedIp = cpu.ip;
    const x86::CPU::Flags savedFlags = cpu.flags;

    s_draining = true;
    uint32_t passes = 0;
    while (!cpu.terminate && passes < 4096u)
    {
        const reg32 before = rc::ld32(DeferredVbHead);
        if (!before || before == DeferredVbHead || !win32::MemMap::isGuestRange(before, 12))
            break;
        cpu.esp = savedEsp - 4u; // cdecl 0-arg: callee's ret pops this return-address slot
        sub_725b40(app, cpu);
        cpu.esp = savedEsp;
        ++passes;
        if (rc::ld32(DeferredVbHead) == before)
            break;
    }
    s_draining = false;

    cpu.eax = savedEax;
    cpu.ecx = savedEcx;
    cpu.edx = savedEdx;
    cpu.ebx = savedEbx;
    cpu.esp = savedEsp;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.ip = savedIp;
    cpu.flags = savedFlags;

    // Count any remainder (expected 0).
    uint32_t remain = 0;
    for (reg32 node = rc::ld32(DeferredVbHead); node && node != DeferredVbHead && remain < 16384u; ++remain)
    {
        if (!win32::MemMap::isGuestRange(node, 12))
            break;
        const reg32 next = rc::ld32(node);
        if (next == node)
            break;
        node = next;
    }
    const uint32_t drained = pending > remain ? (pending - remain) : 0u;
    if (drained >= 64u)
    {
        static uint32_t s_burstLogs = 0;
        if (++s_burstLogs <= 24u || (s_burstLogs & (s_burstLogs - 1u)) == 0u)
            pf::logInfo("vram: drained %u deferred vertex buffers from 0xb1dbf8 (%u passes)",
                        unsigned(drained), unsigned(passes));
    }
    return drained;
}

// Carbon's CarLoader (0x00b77018) keeps unused browsed cars cached in Pool 6 (46 MB) until the pool is completely
// full or slot pool [0xb74d04] has <30 free slots. On PS Vita, 8-10 cached showroom/crew cars hold ~30-35 MB of
// textures (including 4 MB 1024x1024 vinyl composites) + ~30 MB of geometry VBs, starving CDRAM/phycont.
// Carbon's own sub_7e46c0(0x00b77018, keepThreshold) walks the LRU list from oldest to newest and ONLY unloads cars
// with refcount <= 0 (never touching active/displayed cars). Setting car_cache_trim (default on).
void trimCarCache(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_onSetting;
    if (!s_onSetting.get("car_cache_trim", true) || cpu.terminate || !app->holdsContext(cpu))
        return;
    static bool s_inTrim = false;
    if (s_inTrim || s_depth != 0 || s_raceStartWait || nfsc::movies::isPlaying())
        return;
    if (rc::ld32(CarLoaderPool) == 0u || rc::ld32(LoaderFlag) != 0u)
        return;
    if (rc::ld32(QueueCount) != 0u || rc::ld32(DeferredCount) != 0u || rc::ld32(UnpackCount) != 0u)
        return;

    const reg32 loaded = rc::ld32(CarLoaderLoaded);
    const reg32 used = rc::ld32(CarLoaderUsed);
    const int32_t unused = int32_t(loaded) - int32_t(used);
    if (unused <= 0)
        return;

    const reg32 flow = rc::ld32(GameFlow);
    const uint32_t gpuUsedMb = pf::gxm::Device::get().gpuHeapUsedBytes() >> 20;
    const uint32_t gpuTotalMb = pf::gxm::Device::get().gpuHeapTotalBytes() >> 20;

    int32_t maxUnused = 0;
    if (flow == 3u)
    {
        // Front end (Garage / Dealership FeCarSelect / Crew Management): keep at most 1 unused car for fast
        // Left/Right flipping, or 0 once GPU heaps cross 64 MB used / 76 MB reserved.
        maxUnused = (gpuUsedMb >= 64u || gpuTotalMb >= 76u) ? 0 : 1;
    }
    else
    {
        // Open world / World Map / races: evict ALL stale unused cars once GPU memory crosses 56 MB used / 66 MB
        // reserved (e.g. the 7 leftover opponent cars after an 8-car Race War that otherwise pin ~15-20 MB of VBs
        // and textures into the next Race War), and never keep more than 2 unused cars cached in Pool 6.
        if (gpuUsedMb >= 56u || gpuTotalMb >= 66u)
            maxUnused = 0;
        else if (unused >= 3)
            maxUnused = 2;
        else
            return;
    }
    if (unused <= maxUnused)
        return;

    // sub_7e46c0(this=0x00b77018, keepThreshold) evicts while (loaded - used) >= keepThreshold.
    const reg32 keepThreshold = reg32(maxUnused + 1);
    const reg32 savedEax = cpu.eax, savedEcx = cpu.ecx, savedEdx = cpu.edx;
    const reg32 savedEbx = cpu.ebx, savedEsp = cpu.esp, savedEbp = cpu.ebp;
    const reg32 savedEsi = cpu.esi, savedEdi = cpu.edi, savedIp = cpu.ip;
    const x86::CPU::Flags savedFlags = cpu.flags;

    s_inTrim = true;
    ++s_depth;
    cpu.ecx = CarLoader;
    cpu.esp = savedEsp - 8u; // thiscall 1-arg (ret 4): [esp]=ret, [esp+4]=keepThreshold
    rc::st32(cpu.esp + 0u, 0u);
    rc::st32(cpu.esp + 4u, keepThreshold);
    sub_7e46c0(app, cpu);
    --s_depth;
    s_inTrim = false;

    cpu.eax = savedEax;
    cpu.ecx = savedEcx;
    cpu.edx = savedEdx;
    cpu.ebx = savedEbx;
    cpu.esp = savedEsp;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.ip = savedIp;
    cpu.flags = savedFlags;

    const uint32_t drainedTex = drainDeferredTextures(app, cpu);
    const uint32_t drainedVbs = drainDeferredVertexBuffers(app, cpu);
    const reg32 loadedAfter = rc::ld32(CarLoaderLoaded);
    if (loadedAfter < loaded)
    {
        pf::logInfo("car_cache_trim: evicted %u unused car(s) (flow %u, loaded %u->%u, used %u, drained %u tex / %u VBs, "
                    "gpu %u/%u MB)", unsigned(loaded - loadedAfter), unsigned(flow), unsigned(loaded),
                    unsigned(loadedAfter), unsigned(used), unsigned(drainedTex), unsigned(drainedVbs),
                    unsigned(gpuUsedMb), unsigned(gpuTotalMb));
    }
}

bool oomReclaimCallback(win32::WinApplication* app, x86::CPU& cpu)
{
    const uint32_t drainedTex = drainDeferredTextures(app, cpu);
    const uint32_t drainedVbs = drainDeferredVertexBuffers(app, cpu);
    if (drainedTex || drainedVbs)
        pf::logInfo("d3d9: OOM reclaim drained %u deferred textures (0xb1eab0) and %u deferred VBs (0xb1dbf8)",
                    unsigned(drainedTex), unsigned(drainedVbs));
    return drainedTex != 0u || drainedVbs != 0u;
}

void installTrackPoolOverflow(win32::WinApplication& app)
{
    const int capMb = pf::Config::getInt("track_overflow_mb", 40);
    if (capMb <= 0)
    {
        pf::logInfo("track_overflow: disabled (track_overflow_mb=%d)", capMb);
        return;
    }
    s_origPool7Alloc = app.replaceMethod(Pool7AllocAddr, &pool7AllocHook);
    s_origPool7Largest = app.replaceMethod(Pool7LargestAddr, &pool7LargestHook);
    if (!s_origPool7Alloc || !s_origPool7Largest)
        pf::logError("track_overflow: Pool 7 callbacks 0x%08x / 0x%08x not registered",
                     unsigned(Pool7AllocAddr), unsigned(Pool7LargestAddr));
    else
        pf::logInfo("track_overflow: Pool 7 high-arena overflow enabled (cap %d MB, setting track_overflow_mb)",
                    std::min(capMb, 64));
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
        drainDeferredTextures(app, cpu);
        drainDeferredVertexBuffers(app, cpu);
        trimCarCache(app, cpu);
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
