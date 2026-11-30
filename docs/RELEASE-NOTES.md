# Release notes

## Custom Fork (based on Swisha33/NFSCVita v0.1.8) — Full Playthrough Verified

Play-tested for **3+ hours on real PS Vita hardware with the full game completed**. Summarizes all fixes, optimizations, and features added on top of upstream `Swisha33/NFSCVita` v0.1.8 (`509faef`).

### Fixed
- **Garage `FeCarSelect` GPU OOM crash** (`gxm_render.cpp/.h`, `gxm_device.cpp`, `d3d9_resources.cpp`): `FrameRenderer::release()` now fences freed buffers with their actual `lastUse` instead of `m_lastIndex + 1` so `Buffer::releaseIdleRings()` and `drainPending()` reclaim idle GPU buffers immediately, and `GpuHeap::addChunk()` adds an emergency shared 1 MB `phycont` fallback chunk (plus exact-size dedicated `phycont` chunks for >1 MB vinyl/composite textures) when CDRAM and `USER_MAIN` run tight.
- **Mode-transition `SCE_GXM_ERROR_OUT_OF_MEMORY` (`0x805b0002`)** (`gxm_render.cpp`, `d3d9_device.cpp`, `gxm_device.cpp`): reserves 6 MB of `USER_MAIN` for `sceGxmCreateRenderTarget`, `FramePool`, and `SceGxmShaderPatcher` (e.g., Challenge Series → Race Wars); halves render-target dimensions on OOM instead of returning null; allocates the 2D front buffer lazily (freeing 3 MB CDRAM + 1.5 MB host heap permanently); caps dynamic buffer rings at 256 KB; and switches texture cache reclaim to selective 4 MB LRU eviction.
- **8-car pursuit Lua `AwardPoints` crash** (`src/nfsc/main.cpp`): guards `0x006565b0` and `0x0065c000` against null, despawned, or non-racer handles (e.g., police vehicles during 8-car pursuit races), preventing negative-index corruption before `GRaceStatus` and `dynamic_call(0)` traps.
- **Non-UTC timezone 13,000 Hz timer spin** (`src/lib/winapi/nfsc_imports.cpp`): `GetSystemTime` now returns UTC wall-clock time matching `GetSystemTimeAsFileTime`, stopping EA's timer thread (`0x0088cc9c`) from spinning in negative/non-UTC timezones.
- **Low-preset black cubemap / missing car reflections** (`src/nfsc/frame_natives.cpp`): eliminated phase collision between `envmap_interval` and Carbon's Low-detail cubemap scheduler (`1 face/frame`) and balanced Medium-detail face updates.
- **Missing buildings, cranes, and upper structures** (`src/nfsc/native_math.cpp`, `src/nfsc/render_natives.cpp`, `src/nfsc/main.cpp`): added radius-aware `scenery_scale`, `missing_lod_min_size=24` rescue for large models lacking low-detail LODs, and independent `world_detail` override.
- **30 Hz hypercar RPM overshoot** (`src/nfsc/main.cpp`): scales `EngineRacer` clutch/engaged RPM sync gain (`0x00a63884`) when running reduced `sim_hz`.
- **Map streaming & loading stalls** (`src/nfsc/load_trace.cpp`, `src/lib/file.cpp`): lowered loader pump idle wait from 100 ms to 16 ms, added multi-pass `fast_car_load`, eliminated 45 ms inter-frame `TrackStreamer` bubbles (`fast_track_stream`, 3–5× faster loading/busted cutscenes), and pinned `.bun` world/track file descriptors open under heavy audio handle load.

### Faster
- **Native ARM/NEON render & visibility pipeline** (`src/nfsc/render_natives.cpp`, `src/nfsc/native_math.cpp`, `src/lib/winapi/d3d9_state.cpp`): native `Effect::SetTransforms` (`0x0071e660`), `MeshFlush` (`0x00727230`, #1 CPU hotspot), `SceneryBVH::Walk` (`0x0079fdb0`), single-precision Arvo box transform, and NEON 4×4 matrix math.
- **NEON 4×4 Morton-tiled texture swizzle/unswizzle** (`src/platform/texture.cpp`): strictly sequential 64/128/256-byte NEON bursts against uncached CDRAM.
- **D3DX9 Effect fast paths & lock overhead removal** (`src/lib/winapi/d3dx9_fx.cpp`, `d3d9.cpp`, `kernel32.cpp`): per-parameter revision tracking, WVP-only fast path, `.rdata` name lookup cache, and barrier-free critical-section profiling.
- **ARM/NEON audio kernels & TLS bank cache** (`src/nfsc/audio_kernels.cpp`, `src/nfsc/audio_thread.cpp`, `src/nfsc/bankcode.cpp`): native NEON EA XAS v1 4-bit ADPCM decoder (`0x8AB884`), spline-to-int16 (`0x00537310`), float clamp (`0x008b074c`), 4-wide NEON resampler, and 64-slot per-thread TLS bank cache eliminating 4 MB backward RAM scans inside EA's SND lock.
- **Unused road-reflection pass disabled** (`src/nfsc/main.cpp`): `road_reflections=off` by default saves hundreds of wasted draw calls per frame on Medium/High presets.

### New
- **Single-pass fused car reflections & Carbon bloom** (`shaders/gxp/ccar_reflect_*.gxp`, `shaders/gxp/filter4_sq_f.gxp`, `d3d9_device.cpp`, `d3d9_record.cpp`): single-pass car reflections with glass alpha masking, 2-pass 64×64 bloom (`carbon_bloom`, `bloom_scale`), and accurate 1× Carbon alpha math.
- **Hardware `SceAvPlayer` H.264/AAC cutscenes** (`src/nfsc/movies.cpp`, `src/lib/file.cpp`, `tools/convert_movies.py`): zero-copy `YUV420P2` GPU movie playback at 60 Hz cadence, 6-channel EA ADPCM → stereo AAC transcoding script, and `.vp6`→`.mp4` file-existence transparency.
- **Native PS Vita button prompts & cursor hiding** (`src/nfsc/prompts.cpp`): 4× supersampled PlayStation Vita icons (`A8R8G8B8` & `DXT3`, all mips) + `hide_cursor=on`.
- **PS2 control layout, digital gas & front touch triggers** (`src/nfsc/pad.cpp`, `src/nfsc/native_math.cpp`, `src/lib/controls.cpp`): `ps2_layout=on`, `digital_gas=on`, and optional `front_touch_triggers`.
- **Vita speaker EQ, audio boost, skid balance & DirectSound cushion** (`src/lib/audio.cpp`, `src/nfsc/bankcode.cpp`, `idirectsoundbuffer.cpp`): 4-stage NEON biquad speaker EQ, `audio_boost=4.5`, `skid_volume=0.40`, and 60 ms `audio_write_lead_ms` ring cushion.
- **100% Offline EA Nation + AI Bots** (`src/nfsc/online.cpp`, `src/nfsc/online_server.cpp`, `src/lib/winapi/ws2_32.cpp`, `tools/recompiler/generate.py`): embedded FESL 2.9 / Theater / Messenger / Stats loopback server enabling all Online modes, Leaderboards, XP Level 1–50, and Online Reward Cards offline against Carbon's native `OnlineLocalAI` bots.

---

## v0.1.8 (pre-release)

Crash fixes from your reports, and faster again. Install the new `NFSCVita.vpk` over the old one; your game files
and saves stay.

### Fixed
- **Crash on the loading screen after a career event** (issue #8: the first speed-camera event in career
  territory). The cutscene after the event needs a large texture, and the port's graphics memory could only grow
  in whole 16 MB blocks, so a smaller amount of free memory went unused and the texture could not be created. The
  graphics memory now also grows in smaller steps, and first frees textures the game has already let go. The same
  cause most likely explains the crashes in the Quick Race car selector (#4), before a canyon race (#6) and in a
  speed trap after the textures vanished (#7); any such failure is now written to the log.
- **Crash after 30-40 minutes of play** (#5): a debugging aid kept a history for every texture the game ever
  made, and the port's own memory slowly filled up. It is off now; memory use stays flat in long sessions.
- **Black screen after beating Kenji** (#9): while closing a file, the game waited for a read that needed one of
  its helper threads, and that thread could not run until the wait ended. The waiting loop now lets the helper
  thread run.

### Faster
- **About 18 % faster than v0.1.7** (free roam at 500 MHz: about 27.8 fps instead of about 23.4).
  - Log lines are written by a thread of their own: writing them to the memory card used to wait behind the
    game's own reads and caused many of the short in-race freezes.
  - New profile-guided optimization profile, native audio resampling, smaller sound-routine code, faster vector
    math (NEON), and cheaper effect state changes.

### Known issues
- Issues #4-#9 could not all be reproduced here; if one of them still happens, please attach `nfscvita.log` (it
  now says which memory ran out).
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.7 (pre-release)

Faster again, especially where the frame rate used to drop. Install the new `NFSCVita.vpk` over the old one; your
game files and saves stay.

### New
- **About 14 % faster.** Free roam at 500 MHz: about 23.4 fps instead of about 20.5; the slowest stretches about
  17.5 instead of 15.5 fps.
  - **Profile-guided optimization (PGO):** the build is optimized with profiles recorded on a real Vita (free roam,
    a race with full traffic, the menus), as [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) does. About
    +10 %.
  - **Smaller vertex uploads:** the game's per-frame buffers for particles, light glows and similar quads were copied
    to the GPU whole (180 KB) on every frame; now only the part the game wrote (usually ~25 KB). About +3 %.
  - **Cheaper clock reads:** the game reads the clock about 1000 times a frame, most of them while new city
    sections load.

### Known issues
- Rare short freezes (up to about a second) when the game's sound thread holds its lock for a long time; being
  investigated.
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.6 (pre-release)

Faster, a working world map, and the keyboard opens by itself. Install the new `NFSCVita.vpk` over the old one; your
game files and saves stay.

### New
- **About 6 % faster.** The recompiler now keeps the game's local variables in CPU registers instead of memory where
  no other code can see them (the stack-slot optimization from [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA)).
  Free roam at 500 MHz: about 20 fps instead of about 18.8.
- **World map and mouse menus work.** Carbon's PC map uses a mouse cursor, which the Vita did not have. The rear
  touch is now the cursor: the whole rear panel stands for the screen, the cursor goes where your finger is, and a
  short tap clicks (selects a race). The right stick moves it too. With the finger at the panel's edge (or the right
  stick pushing against it) the map scrolls that way. Only in menus and maps; while driving the rear touch keeps its
  look-back and camera functions.
- **The keyboard opens by itself** on text fields such as the profile name, and its title says what you are
  editing. Select + Triangle still opens it by hand.

### Fixed
- The game's log of the previous run is kept as `ux0:data/NFSCVITA/nfscvita.prev.log`, so a crash log survives a
  restart (please attach it to bug reports after a crash).

### Known issues
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.5 (pre-release)

The quick race freeze with a teammate is fixed. Install the new `NFSCVita.vpk` over the old one; your game files and
saves stay.

### Fixed
- **A quick race froze while loading when the teammate's car had finished loading in the menu**
  ([#1](https://github.com/Swisha33/NFSCVita/issues/1)). At the race start the game waits in a loop for the cars to
  load, while one of EA's worker threads does the reads. On the Vita only one thread runs game code at a time, and
  that loop never let the worker in: a deadlock. The loop now gives way for 1 ms per pass (`race_start_yield=off`
  restores the old behaviour). Loading that race can still take a while.

## v0.1.4 (pre-release)

Quick races with top-tier cars load again. Install the new `NFSCVita.vpk` over the old one; your game files and saves
stay.

### Fixed
- **Quick race (and other races) with top-tier cars such as the Lamborghinis froze while loading**
  ([#1](https://github.com/Swisha33/NFSCVita/issues/1)). The game's car memory was cut to 24 MB to make room for the
  city; a race full of exotic cars needs over 33 MB. It is now 46 MB (10 MB more memory for the game overall), and
  the city's 74 MB track section has its memory range kept free from the start, so both fit.

### Known issue
- A quick race can still freeze while loading if you pick a **teammate** and wait until **his car has finished
  loading** in the menu before starting. Start the race (X) before his car appears to avoid it. Being worked on.

## v0.1.3 (pre-release)

No more long freeze at the end of a race, and new artwork. Install the new `NFSCVita.vpk` over the old one; your game
files and saves stay.

### Fixed
- **The game froze for 20 seconds to over 2 minutes** (sound kept playing) when a race ended or a big track section
  was dropped. The game's chunk unloader searched the whole section again for every 64 pieces it removed; that took
  no time on a PC but minutes on the Vita. A native version does it in one pass. `fast_chunk_unload=off` runs the
  game's own code (for comparison).

### New
- **Icon and LiveArea artwork** by Reddit user u/Either-Version-9577 (also in the updated v0.1.2 VPK).

## v0.1.2 (pre-release)

Widescreen and headlights. Install the new `NFSCVita.vpk` over the old one; your game files and saves stay.

### New
- **Widescreen** ([#2](https://github.com/Swisha33/NFSCVita/issues/2)): the picture is drawn for the Vita's 960x544
  screen instead of a stretched 4:3 one. Cars and the world keep their shape, the race view shows more to the
  sides, and the HUD sits at the screen edges; menus are centred. It costs no speed (the game still draws 640x480).
  Values from ThirteenAG's NFSCarbon.WidescreenFix, as the macOS port uses them. Setting `widescreen_fov=0/1/2`
  picks the field-of-view variant (default 1).
- **Headlights** ([#2](https://github.com/Swisha33/NFSCVita/issues/2)): the headlight beam lights the road and walls
  at night again. `headlights=off` turns it off.

### Fixed
- A crash at the career start when video memory ran out (render target creation); the GPU heaps now use spare
  video and main memory and give empty chunks back.

## v0.1.1 (pre-release)

Bug-fix update for v0.1.0. Install the new `NFSCVita.vpk` over the old one; your game files and saves stay.

### Fixed
- **Crash when the free roam starts after the career prologue** ("guest memory exhausted"). The city's 74 MB
  section is loaded again at that point and no longer finds its memory taken: the freed range is kept for it, and
  under memory pressure the port now frees its own copies of static vertex/index buffers (they come back when the
  game needs them).
- **Road and building textures sliding when the camera view changes.** Some world shaders were given a random
  texture offset; it is now zero as on PC.
- **Missing characters in cutscenes**: bodies and faces are drawn (skinned meshes and the facial animation).

### Changes
- About 6 MB more memory for the game (smaller host heap).
- New diagnostic settings for bug reports: `pool_log=N` (the game's memory pools every N seconds),
  `debug_texoffset=on`.

## v0.1.0 (pre-release)

First public build of the Need for Speed Carbon (PC v1.4) port to the PS Vita. **Early and rough**: it boots,
races, free roam and the career start work, but it runs at about 20 fps and has known issues. Please report bugs
with `ux0:data/NFSCVITA/nfscvita.log` attached.

This port is vibe-coded: written almost entirely by an AI coding assistant (Claude Code), directed and play-tested
on a real Vita by the maintainer.

**You need your own copy of the PC game, version 1.4** (the `NFSC.exe` with SHA-256
`baaaaec33873d4ba7e4dbae6a5212049ffdcf9679a35d865d7625b4189952fd3`). No game data is included: copy your game folder
to `ux0:data/NFSCVITA/`. See the [README](../README.md#install).

### What works
- Boot, front end, profiles and saves (`ux0:data/NFSCVITA/save/`)
- Races and free roam with sound, HUD, minimap, traffic, car reflections
- Career start (intro race and the first city section)
- Vita control layout (NFSUG2_VITA's), changeable on the Controls screen; rear touch for look back / camera

### Performance
- About 20 fps in the city (CPU-bound; measured at 500 MHz with CapUnlocker). Recommended:
  [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (fourth core) and [PSVshell](https://github.com/Electry/PSVshell)
  at 500 MHz. The port no longer sets the
  CPU clock itself (setting `cpu_clock`, default `0`).
- Recent gains: the EA audio thread runs on its own core next to the Vita's audio mixer (+8 %), small scenery is
  culled earlier (`scenery_scale`, +7 %), five helper threads the game raises to high priority (network, file and EA thread library) stay at normal
  priority (+7 %).

### Known issues
- Movies are skipped (`skip_movies`): the VP6 video decoder is too slow on the Vita in this version.
- Memory is tight; the track streaming pool is smaller than on PC (`stream_track_kb=46000`), so the world can fill in
  late after a fast move into a new area. Later parts of the career are untested.
- No online play.

### Install
1. Install `NFSCVita.vpk` with VitaShell.
2. Copy everything in your game folder (with `NFSC.exe`) to `ux0:data/NFSCVITA/` (the `MOVIES` folder can be left
   out).
3. Start the game.

The VPK's icon and LiveArea show the game's own logo and art. A VPK you build yourself gets them from your copy
(`tools/vita/livearea_art.py`); without that step it has plain images with the game's name as text.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.
