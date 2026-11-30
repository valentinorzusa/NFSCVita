// Hardware-accelerated H.264/AAC movie playback on PS Vita using SceAvPlayer.
//
// Hooks Carbon's MoviePlayer singleton ([0x00a97bb4]):
//   - 0x00595210 (MoviePlayer::Play): intercepts .vp6 playback, looks up the converted .mp4 in
//     ux0:data/NFSCVITA/MOVIES/, pauses game audio via Carbon's own FEAudio calls, sets up Carbon's
//     MovieTexture (0x00a97bf0) as a valid D3D9 texture, and starts SceAvPlayer + dedicated audio thread.
//   - 0x0058d670 (MoviePlayer::Step, called per frame by sub_595300): pulls hardware-decoded YUV frames
//     from sceAvPlayerGetVideoData and binds them directly to MovieTexture's GXM descriptor
//     (SCE_GXM_TEXTURE_FORMAT_YUV420P2_CSC0/CSC1, zero CPU copy / zero CPU color conversion). When
//     SceAvPlayer reaches EOF, tears down cleanly and sets [MoviePlayer + 0x124] = 0 so sub_595300 runs
//     Carbon's native audio resume and "movie_done" notification.
//   - 0x0057f1e0 (MoviePlayer::Stop, called on skip or menu exit): stops SceAvPlayer, clears the external
//     GXM texture override, waits for GPU idle before freeing video frame memblocks, and runs the guest body.
//
// Settings:
//   hw_movies               = on | off  (default: on)
//   movie_yuv_format        = yuv_csc0 | yuv_csc1 | yvu_csc0 | yvu_csc1  (default: yuv_csc0)
//   movie_software_fallback = on | off  (default: off; when off, missing .mp4 skips cleanly instead of 3 fps VP6)

#include "movies.h"

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/filesystem.h>
#include <platform/gxm.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <recomp.h>
#include <winapi/d3d9_internal.h>
#include <x86.h>

#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/gxm.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace nfsc
{

void sub_595210_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_58d670_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_57f1e0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 MovieTextureInfoAddr = 0x00a97bf0u;
const uint32_t AudioGrainSamples = 1024;
const uint32_t AudioDefaultRate  = 48000;
const SceAvPlayerHandle InvalidAvHandle = 0;

bool isValidAvHandle(SceAvPlayerHandle h)
{
    const uint32_t u = uint32_t(h);
    // On PS Vita, SceAvPlayerHandle is a heap pointer (0x81xxxxxx..0x8fffffff) cast to int, so bit 31
    // is set and (h < 0) is true for VALID handles! Failures return 0 (NULL) or 0x806axxxx.
    return u != 0u && u != 0xffffffffu && (u & 0xffff0000u) != 0x806a0000u;
}

bool     s_hwMovies     = true;
bool     s_swFallback   = false;
bool     s_diagDump     = false;
uint32_t s_yuvFormat    = 2;        // 2=yvu_csc0 (NV12 BT.601 in GXM's MSB-to-LSB naming: byte0=U, byte1=V), 0..7=all YUV420P2/P3 modes
int      s_flipV        = 0;        // 0=auto (sets flip=1 right-side up), 1=force_on (1), 2=force_off (0)
bool     s_moduleLoaded = false;
bool     s_moduleTried  = false;
uint32_t s_movieAllocLogs = 0;

// Persistent 4 KB guest block holding PlatInfo (+0x00) and a 16x16 black A8R8G8B8 placeholder (+0x100)
// for Carbon's static MovieTexture TextureInfo at 0x00a97bf0.
win32::MemMap*              s_placeholderMem = nullptr;
pf::render::TextureStorage* s_texStorage     = nullptr;

// Active SceAvPlayer session state (game thread owns start/step/stop; audio thread reads s_player while running).
SceAvPlayerHandle   s_player       = InvalidAvHandle;
bool                s_hwActive     = false;
bool                s_pendingSkip  = false;
bool                s_gotFrame     = false;
bool                s_audioEnabled = true;
uint32_t            s_frameCount   = 0;
uint32_t            s_stepCalls    = 0;
uint64_t            s_lastFrameTs  = ~0ULL;
const void*         s_lastFramePtr = nullptr;
uint64_t            s_startTimeUs  = 0;
std::string         s_currentFile;

// Dedicated hardware-movie audio output thread.
pf::Thread*         s_audioThread  = nullptr;
std::atomic<bool>   s_audioRunning{false};
std::atomic<bool>   s_avEnded{false};
std::atomic<bool>   s_avFailed{false};

// Tracked GPU-mapped memblocks allocated for SceAvPlayer's decoded video frames and VPU decoder workspace.
struct AvTexBlock
{
    void*       rawBase;
    void*       retPtr;
    SceUID      uid;
    uint32_t    size;
};

pf::LwMutex             s_texBlockLock{"av_tex"};
std::vector<AvTexBlock> s_texBlocks;

uint32_t alignUp(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

uintptr_t alignUpPtr(uintptr_t value, uintptr_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

uint32_t nextPow2(uint32_t v)
{
    if (v <= 1u)
        return 1u;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

void* avAlloc(void*, uint32_t alignment, uint32_t size)
{
    const uint32_t a = std::max<uint32_t>(alignment, 16u);
    return memalign(a, size ? size : 16u);
}

void avFree(void*, void* ptr)
{
    free(ptr);
}

void* avAllocTexture(void*, uint32_t alignment, uint32_t size)
{
    // Prefer physically contiguous uncached RAM (1 MB gran, required by SceVideodec's 1 MB-aligned DPB),
    // then CDRAM (256 KB gran), then main NC RAM (4 KB gran).
    // Never pass HAS_ALIGNMENT > pool granularity to sceKernelAllocMemBlock (the Vita kernel rejects 1 MB
    // alignment on CDRAM/MAIN_NC with ILLEGAL_ALIGNMENT_SIZE); over-allocate and round the returned pointer instead.
    struct TrySpec { SceKernelMemBlockType type; uint32_t gran; const char* tag; };
    static const TrySpec Tries[3] = {
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1024u * 1024u, "av_phycont" },
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,            256u * 1024u, "av_cdram"   },
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW,            4u * 1024u, "av_main_nc" }
    };
    const uint32_t want = size ? size : 4096u;
    const uint32_t align = std::max<uint32_t>(nextPow2(alignment ? alignment : 128u), 128u);
    int errs[3] = { 0, 0, 0 };
    for (int idx = 0; idx < 3; ++idx)
    {
        const TrySpec& t = Tries[idx];
        const uint32_t pad = (align > t.gran) ? (align - t.gran) : 0u;
        const uint32_t allocSize = alignUp(want + pad, t.gran);
        const SceUID uid = sceKernelAllocMemBlock(t.tag, t.type, int(allocSize), nullptr);
        if (uid < 0)
        {
            errs[idx] = uid;
            continue;
        }
        void* rawBase = nullptr;
        const int baseRes = sceKernelGetMemBlockBase(uid, &rawBase);
        if (baseRes < 0 || !rawBase)
        {
            errs[idx] = baseRes < 0 ? baseRes : -1;
            sceKernelFreeMemBlock(uid);
            continue;
        }
        const int mapRes = sceGxmMapMemory(rawBase, allocSize, SCE_GXM_MEMORY_ATTRIB_READ);
        if (mapRes < 0)
        {
            errs[idx] = mapRes;
            pf::logError("movies: sceGxmMapMemory(%u KB, %s) failed: 0x%08x",
                         unsigned(allocSize / 1024), t.tag, mapRes);
            sceKernelFreeMemBlock(uid);
            continue;
        }
        void* retPtr = reinterpret_cast<void*>(alignUpPtr(uintptr_t(rawBase), uintptr_t(align)));
        {
            pf::LwLockGuard guard(s_texBlockLock);
            s_texBlocks.push_back(AvTexBlock{ rawBase, retPtr, uid, allocSize });
        }
        if (s_movieAllocLogs < 4)
        {
            ++s_movieAllocLogs;
            pf::logInfo("movies: alloc video buffer %u KB (block %u KB, align %u, %s) -> %p",
                        unsigned(want / 1024), unsigned(allocSize / 1024), unsigned(alignment), t.tag, retPtr);
        }
        return retPtr;
    }
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize(&info);
    pf::logError("movies: failed to allocate %u KB video buffer (align %u; phy=0x%08x cdram=0x%08x main=0x%08x; "
                 "free user %d KB, cdram %d KB, phycont %d KB)",
                 unsigned(want / 1024), unsigned(alignment), unsigned(errs[0]), unsigned(errs[1]), unsigned(errs[2]),
                 info.size_user / 1024, info.size_cdram / 1024, info.size_phycont / 1024);
    s_avFailed.store(true, std::memory_order_release);
    return nullptr;
}

void avFreeTexture(void*, void* ptr)
{
    if (!ptr)
        return;
    SceUID uid = -1;
    void* rawBase = nullptr;
    {
        pf::LwLockGuard guard(s_texBlockLock);
        for (size_t i = 0; i < s_texBlocks.size(); ++i)
        {
            if (s_texBlocks[i].retPtr == ptr)
            {
                uid = s_texBlocks[i].uid;
                rawBase = s_texBlocks[i].rawBase;
                s_texBlocks.erase(s_texBlocks.begin() + ptrdiff_t(i));
                break;
            }
        }
    }
    if (uid >= 0)
    {
        if (rawBase)
            sceGxmUnmapMemory(rawBase);
        sceKernelFreeMemBlock(uid);
    }
}

int audioThreadEntry(void*)
{
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, AudioGrainSamples,
                                   AudioDefaultRate, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0)
    {
        pf::logError("movies: sceAudioOutOpenPort(MAIN) failed: 0x%08x", port);
        return 0;
    }
    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(port, SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);

    uint32_t curRate = AudioDefaultRate;
    uint16_t curChannels = 2;
    bool loggedFirstAudio = false;
    std::vector<uint8_t> staging;
    staging.reserve(AudioGrainSamples * 4 * 2);
    std::vector<int16_t> outBuf(AudioGrainSamples * 2, 0);

    while (s_audioRunning.load(std::memory_order_acquire))
    {
        SceAvPlayerFrameInfo info;
        memset(&info, 0, sizeof(info));
        if (isValidAvHandle(s_player) && sceAvPlayerGetAudioData(s_player, &info) == SCE_TRUE && info.pData)
        {
            const uint32_t rate = info.details.audio.sampleRate ? info.details.audio.sampleRate : AudioDefaultRate;
            const uint16_t ch = info.details.audio.channelCount == 1 ? 1 : 2;
            if (rate != curRate || ch != curChannels)
            {
                const SceAudioOutMode mode = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
                if (sceAudioOutSetConfig(port, AudioGrainSamples, int(rate), mode) >= 0)
                {
                    curRate = rate;
                    curChannels = ch;
                    staging.clear();
                }
            }
            const uint32_t bytesPerGrain = AudioGrainSamples * curChannels * sizeof(int16_t);
            const uint32_t reportedSize = info.details.audio.size;
            // SceAvPlayer delivers 1024 PCM samples per AAC-LC frame; if firmware leaves details.audio.size==0
            // (or reports sample count 1024 instead of byte count), treat it as one full grain.
            const uint32_t rem = (reportedSize == 0 || reportedSize == AudioGrainSamples)
                                     ? bytesPerGrain
                                     : reportedSize;
            if (!loggedFirstAudio)
            {
                loggedFirstAudio = true;
                pf::logInfo("movies: first audio frame rate=%u ch=%u reportedSize=%u (using %u B)",
                            unsigned(rate), unsigned(ch), unsigned(reportedSize), unsigned(rem));
            }
            const uint8_t* src = info.pData;
            if (staging.empty() && rem == bytesPerGrain)
            {
                sceAudioOutOutput(port, src);
            }
            else
            {
                staging.insert(staging.end(), src, src + rem);
                while (staging.size() >= bytesPerGrain && s_audioRunning.load(std::memory_order_acquire))
                {
                    memcpy(outBuf.data(), staging.data(), bytesPerGrain);
                    staging.erase(staging.begin(), staging.begin() + ptrdiff_t(bytesPerGrain));
                    sceAudioOutOutput(port, outBuf.data());
                }
            }
        }
        else
        {
            sceKernelDelayThread(2000);
        }
    }

    sceAudioOutOutput(port, nullptr);
    sceAudioOutReleasePort(port);
    return 0;
}

bool ensureAvModuleLoaded()
{
    if (s_moduleTried)
        return s_moduleLoaded;
    s_moduleTried = true;
    const int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    s_moduleLoaded = (r >= 0);
    if (s_moduleLoaded)
        pf::logInfo("movies: SCE_SYSMODULE_AVPLAYER loaded (0x%08x)", r);
    else
        pf::logError("movies: sceSysmoduleLoadModule(AVPLAYER) failed: 0x%08x", r);
    return s_moduleLoaded;
}

void avEventCallback(void*, int32_t eventId, int32_t sourceId, void* eventData)
{
    pf::logInfo("movies: avplayer event=0x%02x src=%d data=%p", int(eventId), int(sourceId), eventData);
}

void stopPlayer()
{
    pf::gxm::Device::get().setVblanksOverride(0);
    // First detach the external NV12 descriptor from Carbon's MovieTexture and wait until every
    // submitted GXM frame has finished sampling it, so avFreeTexture never unmaps live GPU memory.
    if (s_texStorage)
        pf::gxm::Device::get().clearTextureExternal(s_texStorage);
    if (s_hwActive || isValidAvHandle(s_player))
        pf::gxm::Device::get().waitIdle();

    s_audioRunning.store(false, std::memory_order_release);
    if (s_audioThread)
    {
        s_audioThread->join();
        delete s_audioThread;
        s_audioThread = nullptr;
    }

    if (isValidAvHandle(s_player))
    {
        sceAvPlayerStop(s_player);
        sceAvPlayerClose(s_player);
        s_player = InvalidAvHandle;
    }

    s_hwActive = false;
    s_gotFrame = false;
    s_frameCount = 0;
    s_stepCalls = 0;
    s_lastFrameTs = ~0ULL;
    s_lastFramePtr = nullptr;
    s_avEnded.store(false, std::memory_order_release);
    s_avFailed.store(false, std::memory_order_release);
    s_currentFile.clear();
}

// Resolves a Carbon guest movie path (e.g. "MOVIES\\seq01_opening_english_ntsc.vp6") to its
// converted Vita .mp4 path under ux0:data/NFSCVITA/MOVIES/. Returns empty string if not found.
std::string resolveMp4Path(const char* guestPath)
{
    if (!guestPath || !guestPath[0])
        return std::string();

    const char* slash = guestPath;
    for (const char* p = guestPath; *p; ++p)
        if (*p == '\\' || *p == '/')
            slash = p + 1;

    std::string stem(slash);
    if (stem.empty())
        return std::string();
    const size_t dot = stem.rfind('.');
    if (dot != std::string::npos)
        stem.resize(dot);

    std::string lowerRel = "movies/";
    lowerRel.reserve(lowerRel.size() + stem.size() + 4);
    for (char c : stem)
        lowerRel += char(std::tolower(static_cast<unsigned char>(c)));
    lowerRel += ".mp4";

    static const std::string Root = "ux0:data/NFSCVITA/";
    const std::string resolved = Root + pf::resolveCase(Root, lowerRel);
    if (access(resolved.c_str(), F_OK) == 0)
        return resolved;
    return std::string();
}

uint32_t eaStringHash(const char* s)
{
    uint32_t h = 0xffffffffu;
    while (*s)
        h = h * 33u + uint8_t(*s++);
    return h;
}

// Invokes a 0-stack-arg guest function (thiscall or cdecl), preserving caller registers.
reg32 callGuest0(win32::WinApplication* app, x86::CPU& cpu, reg32 target, reg32 ecxArg)
{
    const reg32 sEax = cpu.eax, sEcx = cpu.ecx, sEdx = cpu.edx, sEbx = cpu.ebx;
    const reg32 sEsp = cpu.esp, sEbp = cpu.ebp, sEsi = cpu.esi, sEdi = cpu.edi;
    cpu.esp -= 4;
    rc::st32(cpu.esp, target);
    cpu.ecx = ecxArg;
    app->dynamic_call(target, cpu);
    const reg32 retVal = cpu.eax;
    cpu.eax = sEax; cpu.ecx = sEcx; cpu.edx = sEdx; cpu.ebx = sEbx;
    cpu.esp = sEsp; cpu.ebp = sEbp; cpu.esi = sEsi; cpu.edi = sEdi;
    return retVal;
}

// Ensures Carbon's static MovieTexture (0x00a97bf0) has a valid D3D9 IDirect3DTexture9* backing it
// (matching sub_55aa30's TextureInfo + PlatInfo layout) and caches its pf::render::TextureStorage*.
bool ensureMovieTexture(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_placeholderMem)
    {
        s_placeholderMem = new win32::MemMap(4096, win32::MemMap::Low);
        memset(rc::host(s_placeholderMem->getBlockStart()), 0, 4096);
    }

    const reg32 platAddr = s_placeholderMem->getBlockStart();
    const reg32 pixAddr  = platAddr + 0x100u;

    // Check if 0x00a97bf0 already points to our PlatInfo with a live D3D9 Texture object.
    const reg32 curPlat = rc::ld32(MovieTextureInfoAddr);
    if (curPlat == platAddr)
    {
        const reg32 guestTex = rc::ld32(platAddr + 0x10u);
        win32::d3d9::Object* obj = guestTex ? win32::d3d9::lookup(guestTex) : nullptr;
        if (obj && obj->kind() == win32::d3d9::KindTexture)
        {
            s_texStorage = static_cast<win32::d3d9::Texture*>(obj)->storage();
            if (s_texStorage)
                return true;
        }
    }

    // Populate TextureInfo at 0x00a97bf0 identically to sub_55aa30 (16x16 black A8R8G8B8 = 1 KB VRAM).
    const uint16_t w = 16, h = 16;
    const uint32_t bytes = uint32_t(w) * uint32_t(h) * 4u;
    memset(rc::host(platAddr), 0, 0x40);
    memset(rc::host(pixAddr), 0, bytes);
    // Opaque black pixels so before the first decoded video frame arrives the quad renders solid black.
    uint8_t* px = rc::host(pixAddr);
    for (uint32_t i = 0; i < bytes; i += 4)
        px[i + 3] = 0xff;

    rc::st32(platAddr + 0x0cu, 0x15u);          // D3DFMT_A8R8G8B8
    memset(rc::host(MovieTextureInfoAddr), 0, 0x7cu);
    rc::st32(MovieTextureInfoAddr + 0x00u, platAddr);
    rc::st32(MovieTextureInfoAddr + 0x0cu, eaStringHash("MovieTexture"));
    rc::st32(MovieTextureInfoAddr + 0x1cu, bytes);
    rc::st32(MovieTextureInfoAddr + 0x24u, bytes);
    rc::st16(MovieTextureInfoAddr + 0x28u, w);
    rc::st16(MovieTextureInfoAddr + 0x2au, h);
    rc::st8 (MovieTextureInfoAddr + 0x2cu, 4);  // log2(16)
    rc::st8 (MovieTextureInfoAddr + 0x2du, 4);  // log2(16)
    rc::st8 (MovieTextureInfoAddr + 0x2eu, 0x20);
    rc::st8 (MovieTextureInfoAddr + 0x32u, 1);  // mip count
    rc::st16(MovieTextureInfoAddr + 0x46u, 0x100u);
    rc::st16(MovieTextureInfoAddr + 0x48u, 0x100u);
    rc::st32(MovieTextureInfoAddr + 0x50u, pixAddr);
    rc::st8 (MovieTextureInfoAddr + 0x58u, 15);
    memcpy(rc::host(MovieTextureInfoAddr + 0x59u), "MovieTexture", 13);

    // Upload through Carbon's native texture uploader (0x00725c80) to create the IDirect3DTexture9*.
    callGuest0(app, cpu, 0x00725c80u, MovieTextureInfoAddr);

    const reg32 guestTex = rc::ld32(platAddr + 0x10u);
    win32::d3d9::Object* obj = guestTex ? win32::d3d9::lookup(guestTex) : nullptr;
    if (!obj || obj->kind() != win32::d3d9::KindTexture)
    {
        pf::logError("movies: failed to create placeholder D3D9 texture for 0x00a97bf0 (handle 0x%08x)",
                     unsigned(guestTex));
        s_texStorage = nullptr;
        return false;
    }
    s_texStorage = static_cast<win32::d3d9::Texture*>(obj)->storage();
    return s_texStorage != nullptr;
}

// Replicates sub_595210's prologue (00595240..0059527f): increments play counter, timestamps [0xa97bc0],
// and pauses Front-End game audio so the movie soundtrack plays cleanly without overlap.
void pauseGameAudioForMovie(win32::WinApplication* app, x86::CPU& cpu, reg32 moviePlayer)
{
    rc::st32(moviePlayer + 0x11cu, rc::ld32(moviePlayer + 0x11cu) + 1u);
    const reg32 timerObj = rc::ld32(0x00a97bc0u);
    if (timerObj && win32::MemMap::isGuestRange(timerObj, 12))
    {
        const reg32 now = callGuest0(app, cpu, 0x0046cec0u, 0);
        rc::st32(timerObj + 8u, now);
    }
    const reg32 feAudio = rc::ld32(0x00a97a7cu);
    if (feAudio && win32::MemMap::isGuestRange(feAudio, 0xb4))
    {
        const reg32 sub = rc::ld32(feAudio + 0xb0u);
        if (sub && win32::MemMap::isGuestRange(sub, 0x1c) && rc::ld32(sub + 0x18u) != 0xffffffffu)
        {
            callGuest0(app, cpu, 0x005799d0u, sub);
        }
        else
        {
            const reg32 vt = rc::ld32(feAudio);
            if (vt && win32::MemMap::isGuestRange(vt, 0x68))
            {
                const reg32 fn = rc::ld32(vt + 0x64u);
                if (fn)
                    callGuest0(app, cpu, fn, feAudio);
            }
        }
    }
}

bool startPlayer(const std::string& mp4Path, bool withAudio)
{
    if (!ensureAvModuleLoaded())
        return false;

    SceAvPlayerInitData init;
    memset(&init, 0, sizeof(init));
    init.memoryReplacement.allocate          = &avAlloc;
    init.memoryReplacement.deallocate        = &avFree;
    init.memoryReplacement.allocateTexture   = &avAllocTexture;
    init.memoryReplacement.deallocateTexture = &avFreeTexture;
    init.eventReplacement.eventCallback      = &avEventCallback;
    init.debugLevel                 = 0;
    // Use high-normal Vita thread priority (0x60 = 96; 0xA0 = 160 starved SceAvPlayer's demux/VPU threads).
    // 4 output buffers at 960x544 NV12 = 3,060 KB, fitting inside the exact same 3,072 KB (3 MB) phycont block
    // as 3 buffers while preventing frame ring contention against the 3-slot GXM pipeline.
    init.basePriority               = 0x60;
    init.numOutputVideoFrameBuffers = 4;
    init.autoStart                  = SCE_TRUE;

    s_movieAllocLogs = 0;
    s_avEnded.store(false, std::memory_order_release);
    s_avFailed.store(false, std::memory_order_release);

    const SceAvPlayerHandle h = sceAvPlayerInit(&init);
    if (!isValidAvHandle(h))
    {
        pf::logError("movies: sceAvPlayerInit failed: 0x%08x", unsigned(h));
        return false;
    }

    const int addRes = sceAvPlayerAddSource(h, mp4Path.c_str());
    if (addRes < 0)
    {
        pf::logError("movies: sceAvPlayerAddSource(%s) failed: 0x%08x (handle=0x%08x)",
                     mp4Path.c_str(), unsigned(addRes), unsigned(h));
        sceAvPlayerClose(h);
        return false;
    }

    s_player = h;
    s_hwActive = true;
    s_gotFrame = false;
    s_frameCount = 0;
    s_stepCalls = 0;
    s_lastFrameTs = ~0ULL;
    s_lastFramePtr = nullptr;
    s_audioEnabled = withAudio;
    s_startTimeUs = sceKernelGetProcessTimeWide();
    s_currentFile = mp4Path;
    // Present at 60 Hz during movies so 25 fps cutscenes use smooth 3:2 cadence (16.7 ms steps) instead of 33.3 ms judder.
    pf::gxm::Device::get().setVblanksOverride(1);

    if (withAudio)
    {
        s_audioRunning.store(true, std::memory_order_release);
        s_audioThread = new pf::Thread("movie_audio", &audioThreadEntry, nullptr, pf::Thread::PriorityHigh,
                                       64 * 1024, pf::cores::mask(pf::cores::Audio));
        s_audioThread->start();
    }
    return true;
}

} // namespace

namespace movies
{

void configure()
{
    s_hwMovies = pf::Config::getBool("hw_movies", true);
    s_swFallback = pf::Config::getBool("movie_software_fallback", false);
    s_diagDump = pf::Config::getBool("movie_diag_dump", false);
    static const char* const YuvModes[] = {
        "yuv_csc0", "yuv_csc1", "yvu_csc0", "yvu_csc1",
        "yuvp3_csc0", "yuvp3_csc1", "yvup3_csc0", "yvup3_csc1"
    };
    s_yuvFormat = uint32_t(pf::Config::getChoice("movie_yuv_format", YuvModes, 8, 2));
    static const char* const FlipModes[] = { "auto", "on", "off" };
    s_flipV = pf::Config::getChoice("movie_flip_v", FlipModes, 3, 0);
    pf::logInfo("movies: hw_movies=%s, yuv_format=%s, flip_v=%s, sw_fallback=%s, diag=%s",
                s_hwMovies ? "on" : "off", YuvModes[s_yuvFormat], FlipModes[s_flipV],
                s_swFallback ? "on" : "off", s_diagDump ? "on" : "off");
}

void shutdown()
{
    stopPlayer();
    if (s_placeholderMem)
    {
        delete s_placeholderMem;
        s_placeholderMem = nullptr;
    }
    s_texStorage = nullptr;
}

bool isPlaying()
{
    return s_hwActive;
}

} // namespace movies

namespace native
{

// 0x00595210 (thiscall, ecx = MoviePlayer*, 0 stack args): starts playback of [ecx + 0x1c].
void sub_595210(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_hwMovies || rc::ld32(0x00a9e6d8u) != 0)
    {
        sub_595210_guest(app, cpu);
        return;
    }

    const reg32 moviePlayer = cpu.ecx;
    if (!moviePlayer || !win32::MemMap::isGuestRange(moviePlayer, 0x148))
    {
        sub_595210_guest(app, cpu);
        return;
    }

    char guestPath[256] = {};
    memcpy(guestPath, rc::host(moviePlayer + 0x1cu), sizeof(guestPath) - 1);
    guestPath[sizeof(guestPath) - 1] = 0;

    stopPlayer();
    s_pendingSkip = false;

    const std::string mp4Path = resolveMp4Path(guestPath);
    if (mp4Path.empty())
    {
        if (s_swFallback)
        {
            pf::logInfo("movies: no .mp4 for \"%s\", falling back to guest VP6", guestPath);
            sub_595210_guest(app, cpu);
            return;
        }
        pf::logInfo("movies: no .mp4 for \"%s\", skipping (convert with tools/convert_movies.py)", guestPath);
        // Set state=5 / next=0 so sub_595300 fires Carbon's native movie_done & audio resume next frame.
        rc::st32(moviePlayer + 0x120u, 5u);
        rc::st32(moviePlayer + 0x124u, 0u);
        s_pendingSkip = true;
        cpu.esp += 4;
        return;
    }

    pauseGameAudioForMovie(app, cpu, moviePlayer);
    if (cpu.terminate)
        return;

    rc::st32(moviePlayer + 0x120u, 5u);
    rc::st32(moviePlayer + 0x124u, 5u);
    const reg32 origFlip = rc::ld32(moviePlayer + 0x10u);
    const uint32_t targetFlip = (s_flipV == 2) ? 0u : 1u;
    rc::st32(moviePlayer + 0x10u, targetFlip);

    const bool withAudio = rc::ld8(moviePlayer + 0x19u) != 0;
    win32::d3d9::Buffer::releaseIdleRings();
    pf::gxm::Device::get().drainPending();
    if (!ensureMovieTexture(app, cpu) || !startPlayer(mp4Path, withAudio))
    {
        pf::logError("movies: hardware playback failed for %s, skipping cleanly", mp4Path.c_str());
        stopPlayer();
        rc::st32(moviePlayer + 0x124u, 0u);
        s_pendingSkip = true;
        cpu.esp += 4;
        return;
    }

    pf::logInfo("movies: playing %s (SceAvPlayer handle=0x%08x, audio=%s, origFlip=%u, setFlip=%u, yuv=%u)",
                mp4Path.c_str(), unsigned(s_player), withAudio ? "on" : "off",
                unsigned(origFlip), unsigned(targetFlip), unsigned(s_yuvFormat));
    cpu.esp += 4;
}

// 0x0058d670 (thiscall, ecx = MoviePlayer*, 0 stack args): per-frame movie update called by sub_595300.
void sub_58d670(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_hwActive)
    {
        if (s_pendingSkip)
        {
            s_pendingSkip = false;
            if (cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 0x124u, 4))
                rc::st32(cpu.ecx + 0x124u, 0u);
            cpu.esp += 4;
            return;
        }
        sub_58d670_guest(app, cpu);
        return;
    }

    // Keep orientation right-side up throughout playback
    if (cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 0x10u, 4))
        rc::st32(cpu.ecx + 0x10u, (s_flipV == 2) ? 0u : 1u);

    // Poll sceAvPlayerGetVideoData exactly once per present: SceAvPlayer already paces frames to the audio clock
    // internally, so calling it in a drain loop consumes and discards queued decoded frames (causing ~30% drops).
    ++s_stepCalls;
    SceAvPlayerFrameInfo latest;
    memset(&latest, 0, sizeof(latest));
    bool hasNewFrame = false;
    if (sceAvPlayerGetVideoData(s_player, &latest) == SCE_TRUE
        && latest.pData && latest.details.video.width >= 16 && latest.details.video.height >= 2)
    {
        if (latest.pData != s_lastFramePtr || latest.timeStamp != s_lastFrameTs)
        {
            s_lastFramePtr = latest.pData;
            s_lastFrameTs = latest.timeStamp;
            hasNewFrame = true;
        }
    }

    if (hasNewFrame && s_texStorage)
    {
        const int r = pf::gxm::Device::get().setTextureExternalYuv(
            s_texStorage, latest.pData, latest.details.video.width, latest.details.video.height, s_yuvFormat);
        ++s_frameCount;
        if (!s_gotFrame)
        {
            s_gotFrame = true;
            pf::logInfo("movies: first hw frame %ux%u (aspect %.3f, gxm=%d, yuv=%u, pData=%p, res=0x%08x) for %s",
                        unsigned(latest.details.video.width), unsigned(latest.details.video.height),
                        double(latest.details.video.aspectRatio), r, unsigned(s_yuvFormat),
                        latest.pData, unsigned(latest.reserved), s_currentFile.c_str());
        }
        if (s_diagDump && s_frameCount <= 8)
        {
            pf::logInfo("movies: diag frame #%u pData=%p %ux%u ts=%llu",
                        unsigned(s_frameCount), latest.pData,
                        unsigned(latest.details.video.width), unsigned(latest.details.video.height),
                        (unsigned long long)latest.timeStamp);
        }
        if (s_diagDump && (s_frameCount == 20 || (s_frameCount == 25 && s_currentFile.find("nikki") != std::string::npos)))
        {
            const uint32_t w = latest.details.video.width;
            const uint32_t h = latest.details.video.height;
            const uint32_t sz = w * h * 3u / 2u;
            const char* outPath = (s_currentFile.find("nikki") != std::string::npos)
                ? "ux0:data/NFSCVITA/movie_frame_nikki.raw"
                : "ux0:data/NFSCVITA/movie_frame_bumper.raw";
            if (FILE* f = fopen(outPath, "wb"))
            {
                fwrite(latest.pData, 1, sz, f);
                fclose(f);
                pf::logInfo("movies: dumped %ux%u (%u B) frame #%u to %s",
                            unsigned(w), unsigned(h), unsigned(sz), unsigned(s_frameCount), outPath);
            }
        }
    }

    const uint64_t elapsedUs = sceKernelGetProcessTimeWide() - s_startTimeUs;
    const bool ended = s_avFailed.load(std::memory_order_acquire)
                    || (sceAvPlayerIsActive(s_player) == SCE_FALSE && (s_gotFrame || s_avEnded.load(std::memory_order_acquire) || elapsedUs > 3000000ULL));
    if (ended)
    {
        pf::logInfo("movies: finished %s (%u frames / %u steps, %.1f s)",
                    s_currentFile.c_str(), unsigned(s_frameCount), unsigned(s_stepCalls), double(elapsedUs) / 1.0e6);
        stopPlayer();
        if (cpu.ecx && win32::MemMap::isGuestRange(cpu.ecx + 0x124u, 4))
            rc::st32(cpu.ecx + 0x124u, 0u);
    }

    cpu.esp += 4;
}

// 0x0057f1e0 (thiscall, ecx = MoviePlayer*, 0 stack args): stops playback (skip button or screen exit).
void sub_57f1e0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_hwActive)
    {
        const uint64_t elapsedUs = sceKernelGetProcessTimeWide() - s_startTimeUs;
        pf::logInfo("movies: stopped %s (%u frames / %u steps, %.1f s)",
                    s_currentFile.c_str(), unsigned(s_frameCount), unsigned(s_stepCalls), double(elapsedUs) / 1.0e6);
        stopPlayer();
    }
    s_pendingSkip = false;
    sub_57f1e0_guest(app, cpu);
}

} // namespace native

} // namespace nfsc
