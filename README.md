# NFSCVita

![NFSCVita](assets/logo.png)

[![standard-readme compliant](https://img.shields.io/badge/readme%20style-standard-brightgreen.svg?style=flat-square)](https://github.com/RichardLitt/standard-readme)
![status](https://img.shields.io/badge/playtested-3%2B%20hours%20%E2%80%94%20full%20game%20completed-success.svg?style=flat-square)
![platform](https://img.shields.io/badge/platform-PS%20Vita-003791.svg?style=flat-square)
[![license](https://img.shields.io/badge/license-MIT-blue.svg?style=flat-square)](LICENSE)

Static recompilation port of Need for Speed Carbon (PC v1.4) for PlayStation Vita.

This repository is a custom fork built on top of [Swisha33/NFSCVita](https://github.com/Swisha33/NFSCVita) (v0.1.8), **play-tested for 3+ hours on real PS Vita hardware with the full game completed**. Compared to upstream v0.1.8, it adds major stability and crash fixes (garage `FeCarSelect` and mode-transition GPU OOM recovery, 8-car pursuit Lua `AwardPoints` crash guard, non-UTC timezone 13,000 Hz spin fix), ARM/NEON render and audio kernels, single-pass car reflections and Carbon bloom shaders, hardware `SceAvPlayer` H.264 cutscenes, native PlayStation Vita button prompts, a classic PS2 control layout, Vita speaker EQ and gain boost, accelerated TrackStreamer I/O, and a full offline EA Nation server with AI bots.

**No game files are included.** You must supply your own legal copy of *Need for Speed Carbon* for PC (v1.4). Neither the repository nor any build ships original game executables, assets, or generated game C++.

> [!NOTE]
> **PS2 Version (WIP):** There is also an experimental PS2-to-PS Vita static recompilation port of *Need for Speed Carbon* (`SLUS_214.94`) at [valentinorzusa/NFSCVita-PS2](https://github.com/valentinorzusa/NFSCVita-PS2). It is currently a work in progress and runs extremely slowly — use this PC v1.4 port for playable gameplay.

![PS Vita Controls Layout](assets/controls_layout.png)

## Table of Contents

- [Screenshots](#screenshots)
- [Background](#background)
- [Install](#install)
- [Usage](#usage)
- [Fixes and Improvements Over Upstream](#fixes-and-improvements-over-upstream)
- [Configuration](#configuration)
- [Build](#build)
- [Known Issues](#known-issues)
- [Credits](#credits)
- [Contributing](#contributing)
- [License](#license)

## Screenshots

All screenshots below were captured natively (`960×544`) on real PlayStation Vita hardware.

| | |
|---|---|
| ![8-Car Race War in Downtown](assets/screenshots/race_war_city.png)<br><sub>8-Car Race War in Fortuna / Downtown (293 km/h)</sub> | ![Safe House Car Select with PS Vita Prompts](assets/screenshots/garage_car_select.png)<br><sub>Safe House Car Select with native PS Vita button prompts</sub> |
| ![Police Pursuit](assets/screenshots/police_pursuit.png)<br><sub>Police Pursuit (9 units, Cost to State, 250 km/h)</sub> | ![Crew Wingman 8-Car Race](assets/screenshots/race_war_wingman.png)<br><sub>8-Car Race War with Crew Wingman</sub> |
| ![Tunnel Pursuit](assets/screenshots/tunnel_pursuit.png)<br><sub>Highway Tunnel Police Chase</sub> | ![Car Customization Paint Shop](assets/screenshots/garage_paint.png)<br><sub>Safe House Paint Shop with floor reflections</sub> |
| ![Downtown Circuit](assets/screenshots/muscle_downtown.png)<br><sub>Downtown Circuit with custom vinyls & Carbon bloom</sub> | ![Highway Free Roam](assets/screenshots/highway_free_roam.png)<br><sub>High-speed Free Roam on the highway (357 km/h)</sub> |
| ![Final Boss Canyon Duel vs Darius](assets/screenshots/canyon_duel_darius.png)<br><sub>Final Boss Canyon Duel vs Darius</sub> | ![Career Completed Credits](assets/screenshots/career_credits.png)<br><sub>Full Career completed on real PS Vita hardware</sub> |

## Background

NFSCVita is not an emulator or a from-scratch rewrite. A static recompiler translates the x86 machine code of your own `NFSC.exe` (and its audio banks) into C++ ahead of time, which is then compiled natively for the PlayStation Vita's ARM Cortex-A9 with Clang, ThinLTO, and Profile-Guided Optimization (PGO).

To run on Vita hardware, the runtime replaces the original Windows dependencies with Vita-native implementations:

- **Direct3D 9 / D3DX9** → `sceGxm` renderer and precompiled Cg/GXP shaders
- **DirectSound** → `sceAudioOut` mixer with NEON resampling, native bank kernels, and speaker EQ
- **DirectInput / Win32 / Winsock** → `sceCtrl` / touch input, POSIX/Vita I/O, and embedded offline EA Nation server
- **VP6 Movies** → `SceAvPlayer` hardware H.264 + AAC playback for converted `.mp4` cutscenes

The port builds directly on [NDRWhun/UG1VITA](https://github.com/NDRWhun/UG1VITA) and [Swisha33/NFSCVita](https://github.com/Swisha33/NFSCVita) (v0.1.8). Full changelog history lives in [docs/RELEASE-NOTES.md](docs/RELEASE-NOTES.md) and [docs/STATUS.md](docs/STATUS.md).

## Install

### Requirements

- **Need for Speed Carbon (PC, version 1.4)** — exact unwrapped `NFSC.exe`:
  - Size: `7,217,152` bytes
  - SHA-256: `baaaaec33873d4ba7e4dbae6a5212049ffdcf9679a35d865d7625b4189952fd3`
- **PlayStation Vita** with HENkaku / Ensō and [VitaShell](https://github.com/TheOfficialFloW/VitaShell)
- **Storage**: ~5.5 GB free on `ux0:` (~4.5 GB without `MOVIES/`)
- **[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)** (strongly recommended): unlocks the fourth CPU core for background streaming/audio/render work
- **[PSVshell](https://github.com/Electry/PSVshell)** (strongly recommended): set CPU to 500 MHz (or configure `cpu_clock=500` in `nfscvita.cfg`)

### Vita Setup

1. Build `NFSCVita.vpk` (see [Build](#build)) and install it via VitaShell.
2. Copy the full contents of your PC *Need for Speed Carbon* installation into `ux0:data/NFSCVITA/`:

```text
ux0:data/NFSCVITA/
├── NFSC.exe           # PC v1.4 executable (verified by SHA-256 at startup)
├── GLOBAL/
├── CARS/
├── TRACKS/
├── SOUND/
├── MOVIES/            # Optional: place converted .mp4 cutscenes here for HW playback
├── nfscvita.cfg       # Optional: user settings (key=value)
└── save/              # Created automatically for profiles and saves
```

3. Install [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) and launch **NFS Carbon** from LiveArea.

If the game exits immediately on startup, inspect `ux0:data/NFSCVITA/nfscvita.log` (or `nfscvita.prev.log`) for the exact cause.

### Optional: Hardware-Decoded Movies

The game's original VP6 software decoder is too slow for real-time playback on Vita. Use `tools/convert_movies.py` to transcode Carbon's `.vp6` cutscenes (including 6-channel 5.1 EA `adpcm_ea_r3` audio downmixed cleanly to 48 kHz stereo AAC) into `960x480` H.264 Main@L3.1 `.mp4` files decoded by Vita's `SceAvPlayer` hardware:

```powershell
python tools/convert_movies.py --in "<NFSC>/MOVIES" --out "work/movies_mp4" --jobs 4
```

Copy the resulting `.mp4` files into `ux0:data/NFSCVITA/MOVIES/`. You can safely delete the original `.vp6` files to save storage (`src/lib/file.cpp` resolves `.mp4` automatically for Carbon's file existence checks). Missing `.mp4` files skip cleanly when `hw_movies=on` and `movie_software_fallback=off`.

## Usage

Create or edit `ux0:data/NFSCVITA/nfscvita.cfg` using one `key=value` entry per line (`#` starts a comment). Recommended configuration (tested across a full playthrough):

```ini
# Recommended 500 MHz + CapUnlocker profile
cpu_clock=500
frame_rate=30
gfx_detail=low
scenery_scale=0.5
missing_lod_min_size=24
car_reflections=on
carbon_bloom=on
fast_track_stream=on
hw_movies=on
button_prompts=vita
ps2_layout=on
digital_gas=on
speaker_eq=on
audio_boost=4.5
offline_online=on
```

### Controls

Two built-in layouts are available (`ug2_layout=on` by default, or `ps2_layout=on` for the PS2 Classic layout shown at the top). Custom remaps made on the in-game **Controls** screen are saved with your profile. See [docs/CONTROLS.md](docs/CONTROLS.md) for the complete reference including rear/front touch quadrants.

#### Driving

| Action | Default (`ug2_layout=on`) | PS2 Layout (`ps2_layout=on`) |
|---|---|---|
| Gas | `R` | `Cross` |
| Brake / Reverse | `L` | `Square` |
| Steer | Left stick | Left stick |
| Handbrake | `Cross` | `Circle` |
| Nitrous | `Circle` | `L` |
| Speedbreaker | D-pad Down | `R` |
| Crew | D-pad Left | `Triangle` |
| Engage Event / Shop | D-pad Up | D-pad Up |
| Shift Up / Down | `Triangle` / `Square` | Unbound (automatic) |
| World Map / SMS | — | D-pad Left / D-pad Right |
| Change Camera | Rear touch (lower right) | Rear touch (upper left) |
| Look Back | Rear touch (lower left) | Rear touch (lower left) |
| Reset Car | `Select` | `Select` |
| Pause | `Start` | `Start` |

#### Menus, World Map, and Text Entry

- **Navigate:** D-pad or Left stick
- **Accept / Back:** `Cross` / `Circle` (or `Cross` / `Triangle` with `ps2_layout=on`)
- **World map & menu cursor:** Rear touch pad (short tap to click, hold near edge to pan) or Right stick; `L` / `R` zoom the world map
- **On-screen keyboard:** Opens automatically on text fields, or manually via `Select + Triangle`

## Fixes and Improvements Over Upstream

All changes below are built on top of [Swisha33/NFSCVita](https://github.com/Swisha33/NFSCVita) v0.1.8 (`509faef`) and verified over **3+ hours of continuous gameplay through full game completion** on real PS Vita hardware (see also [docs/RELEASE-NOTES.md](docs/RELEASE-NOTES.md)):

### Stability, Crash Fixes & Memory Management

- **Garage `FeCarSelect` GPU OOM fix (`gxm_render.cpp/.h`, `gxm_device.cpp`, `d3d9_resources.cpp`):** Fixed `FrameRenderer::release()` tagging released buffers with `m_lastIndex + 1` (which prevented `Buffer::releaseIdleRings()` and `drainPending()` from freeing idle GPU buffers immediately), and added an emergency shared 1 MB `phycont` fallback chunk + exact-size dedicated `phycont` chunks for large (>1 MB) vinyl/composite textures when CDRAM and `USER_MAIN` run tight.
- **Mode-transition `SCE_GXM_ERROR_OUT_OF_MEMORY` (`0x805b0002`) fix (`gxm_render.cpp`, `d3d9_device.cpp`, `gxm_device.cpp`):** Reserved 6 MB of `USER_MAIN` for `sceGxmCreateRenderTarget`, `FramePool`, and `SceGxmShaderPatcher` across heavy transitions (e.g., Challenge Series → Race Wars); added automatic render-target halving on OOM instead of returning null; switched 2D front-buffer allocation to lazy (permanently freeing 3 MB CDRAM + 1.5 MB host heap); capped dynamic buffer rings at 256 KB and changed texture cache reclaim to selective 4 MB LRU eviction.
- **8-car pursuit Lua `AwardPoints` crash fix (`src/nfsc/main.cpp`):** Guarded `0x006565b0` and `0x0065c000` against null, despawned, or non-racer handles (such as police vehicles in 8-car races with pursuits), preventing negative-index memory corruption before `GRaceStatus` and `dynamic_call(0)` traps.
- **Non-UTC timezone 13,000 Hz timer spin fix (`src/lib/winapi/nfsc_imports.cpp`):** Fixed `GetSystemTime` to return UTC wall-clock time matching `GetSystemTimeAsFileTime`, stopping EA's timer thread (`0x0088cc9c`) from spinning at 13,000 Hz in negative/non-UTC timezones.
- **30 Hz hypercar RPM overshoot fix (`src/nfsc/main.cpp`):** Scaled `EngineRacer` clutch/engaged RPM sync gain (`0x00a63884`) when running reduced `sim_hz` so low-flywheel hypercars stay stable.
- **Streaming & I/O stalls eliminated (`src/nfsc/load_trace.cpp`, `src/lib/file.cpp`):** Cut loader pump idle wait from 100 ms to 16 ms, drained multiple `QueuedFile`/`ResourceFile` passes per frame (`fast_car_load`), eliminated 45 ms inter-frame `TrackStreamer` bubbles for 3–5× faster loading and busted cutscenes (`fast_track_stream`), and pinned `.bun` world/track file descriptors open so 80+ active audio handles never stall map streaming.

### Performance & ARM/NEON Optimizations

- **Native ARM/NEON render & visibility pipeline (`src/nfsc/render_natives.cpp`, `src/nfsc/native_math.cpp`, `src/lib/winapi/d3d9_state.cpp`):** Replaced hot x86 paths with native ARM/NEON implementations for `Effect::SetTransforms` (`0x0071e660`), `MeshFlush` (`0x00727230`, #1 CPU hotspot), `SceneryBVH::Walk` (`0x0079fdb0`, register-resident NEON BVH traversal with fast pre-cull), single-precision Arvo box transforms, and NEON 4×4 matrix multiplies.
- **NEON 4×4 Morton-tiled texture swizzle/unswizzle (`src/platform/texture.cpp`):** Sequential 64/128/256-byte NEON bursts against uncached CDRAM, eliminating uncached CDRAM read-back stalls.
- **D3DX9 Effect fast paths & lock overhead removal (`src/lib/winapi/d3dx9_fx.cpp`, `d3d9.cpp`, `kernel32.cpp`):** Added per-parameter revision tracking, a WVP-only commit fast path, an `.rdata` parameter-name cache, and removed C++11 static-guard memory barriers on hot `Enter/LeaveCriticalSection` paths.
- **ARM/NEON audio kernels & lock-free bank lookup (`src/nfsc/audio_kernels.cpp`, `src/nfsc/audio_thread.cpp`, `src/nfsc/bankcode.cpp`):** Native NEON EA XAS v1 4-bit ADPCM decoder (`0x8AB884`), spline-to-int16 (`0x00537310`), float clamp (`0x008b074c`), 4-wide NEON resampler, and a 64-slot per-thread TLS bank cache eliminating 4 MB backward RAM scans and lock contention inside EA's SND lock.

### Visuals & Shader Upgrades

- **Single-pass fused car reflections (`shaders/gxp/ccar_reflect_*.gxp`, `d3d9_device.cpp`, `d3dx9.cpp`):** Replaced duplicate reflection draws with a single-pass fused car reflection shader supporting glass/window alpha masking.
- **Low-preset black cubemap fix (`src/nfsc/frame_natives.cpp`):** Fixed phase collision between `envmap_interval` and Carbon's Low-detail cubemap scheduler (`1 face/frame`) that starved reflections to black, and balanced Medium-detail face updates.
- **Missing world geometry & buildings rescue (`src/nfsc/native_math.cpp`, `src/nfsc/render_natives.cpp`, `src/nfsc/main.cpp`):** Radius-aware `scenery_scale` preserves skyscrapers, cranes, and bridges at full distance while culling small props; `missing_lod_min_size=24` rescues large entities lacking low-detail LODs; `world_detail` overrides world LOD independently of car/shader detail.
- **Carbon bloom post-process (`shaders/gxp/filter4_sq_f.gxp`, `d3d9_device.cpp`):** Fast 2-pass 64×64 downsample + bright-pass + 4-bilinear-tap halo blur (`carbon_bloom`, `bloom_scale`).
- **Wasted road-reflection pass disabled (`src/nfsc/main.cpp`) & accurate Carbon alpha (`d3d9_record.cpp`):** Disabled unused `g_RoadReflectionEnable` (`road_reflections=off`) to save hundreds of draw calls on Medium/High presets, and fixed 1× alpha math across world, car, and screen shaders.

### Hardware Movies, Audio, UI, Controls & Offline EA Nation

- **Hardware `SceAvPlayer` H.264/AAC cutscenes (`src/nfsc/movies.cpp`, `tools/convert_movies.py`):** Zero-copy `YUV420P2` GPU playback at 60 Hz cadence with 5.1-to-stereo transcoding tool (`tools/convert_movies.py`) and `.vp6`→`.mp4` file-existence transparency.
- **Native PlayStation Vita button prompts (`src/nfsc/prompts.cpp`):** In-place 4× supersampled PlayStation Vita icons replacing PC keyboard/mouse prompt textures (`A8R8G8B8` & `DXT3`, all mips) plus mouse cursor hiding (`hide_cursor=on`).
- **PS2 control layout, digital throttle & front touch triggers (`src/nfsc/pad.cpp`, `src/nfsc/native_math.cpp`, `src/lib/controls.cpp`):** Added `ps2_layout=on`, smooth `digital_gas=on` throttle response, and optional 4-quadrant front-touch L2/R2/L3/R3 (`front_touch_triggers`).
- **PS Vita speaker EQ, volume boost, skid balance & DirectSound cushion (`src/lib/audio.cpp`, `src/nfsc/bankcode.cpp`, `idirectsoundbuffer.cpp`):** 4-stage NEON biquad speaker EQ (150 Hz HPF + 250 Hz punch + 2.2 kHz presence + 5.5 kHz air), `audio_boost=4.5`, `skid_volume=0.40` (-8 dB tire-screech balance), and 60 ms DirectSound write-cursor safety cushion (`audio_write_lead_ms`) to prevent SFX underruns.
- **100% Offline EA Nation + AI Bots (`src/nfsc/online.cpp`, `src/nfsc/online_server.cpp`, `src/lib/winapi/ws2_32.cpp`, `tools/recompiler/generate.py`):** Embedded FESL 2.9 / Theater / Messenger / Stats loopback server enabling Quick/Custom Match, Ranked/Unranked, Circuit, Sprint, Speedtrap, Canyon Duel, Pursuit Tag, Pursuit Knockout, Crew Online, Leaderboards, XP Level 1–50, and all Online Reward Cards completely offline against Carbon's native `OnlineLocalAI` bots.

## Configuration

All known keys are defined in [src/platform/config.cpp](src/platform/config.cpp). Key user-facing settings:

| Setting | Default | Options / Range | Description |
|---|---|---|---|
| `cpu_clock` | `0` | `0`, `333`, `444`, `500` | `0` defers to PSVshell; non-zero sets ARM clock at startup |
| `frame_rate` | `30` | `30`, `60` | Presentation VBlank target |
| `sim_hz` | `60` | integer | Physics/simulation tick rate |
| `gfx_detail` | `low` | `low`, `medium`, `high` | Game LOD preset |
| `world_detail` | `-1` | `-1` (auto), `0`–`3` | Override world geometry LOD independently of cars/shaders |
| `scenery_scale` | `0.5` | `0.5` – `1.0` | Radius-aware cull factor for small background scenery |
| `missing_lod_min_size` | `24` | integer | Rescues large world entities/buildings missing lower LODs |
| `car_reflections` | `on` | `on` / `off` | Single-pass environment reflections on vehicles |
| `road_reflections` | `off` | `on` / `off` | Road specular reflection pass |
| `carbon_bloom` | `on` | `on` / `off` | Carbon 2-pass post-process bloom shader |
| `bloom_scale` | `0.85` | `0.0` – `4.0` | Bloom intensity multiplier |
| `fast_track_stream` | `on` | `on` / `off` | Accelerated TrackStreamer + pinned `.bun` file descriptors |
| `hw_movies` | `on` | `on` / `off` | Hardware `SceAvPlayer` playback for converted `.mp4` movies |
| `skip_movies` | `off` | `on` / `off` | Skip all movie playback immediately |
| `button_prompts` | `vita` | `vita`, `pc` | On-screen PlayStation Vita button prompt icons |
| `hide_cursor` | `on` | `on` / `off` | Hide PC mouse cursor texture in menus |
| `ps2_layout` | `off` | `on` / `off` | Enable classic PS2 driving/menu layout |
| `digital_gas` | `on` | `on` / `off` | Smooth digital throttle ramp for Vita buttons |
| `rear_touch` | `on` | `on` / `off` | Rear touch camera/look-back and menu cursor |
| `front_touch_triggers` | `off` | `on` / `off` | Optional front-screen 4-corner L2/R2/L3/R3 trigger zones |
| `speaker_eq` | `on` | `on` / `off` | 4-stage NEON biquad EQ tuned for PS Vita speakers |
| `audio_boost` | `4.5` | float | Output volume gain multiplier |
| `skid_volume` | `0.40` | `0.0` – `1.0` | Tire skid volume multiplier (-8 dB default) |
| `offline_online` | `on` | `on` / `off` | Embedded offline EA Nation server + AI bots |
| `use_core3` | `on` | `on` / `off` | Enable 4th core worker when CapUnlocker is active |
| `stream_track_kb` | `46000` | integer (KB) | Track streaming pool size |

## Build

### Prerequisites

- Windows 10/11 with PowerShell and [Python 3](https://www.python.org/downloads/)
- ~10 GB free RAM (pagefile included) and ~15 GB free disk space
- First build automatically fetches pinned [VitaSDK](https://vitasdk.org/), [LLVM/Clang](https://llvm.org/), CMake, Ninja, and Capstone into `.deps/` and `.pydeps/`

### First Full Build

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Game "<folder with NFSC.exe>"
```

The first build translates `NFSC.exe` and `SOUND/**/*.abk` into `src/nfsc/generated/` (~45–60 min) and links `build-release-clang/NFSCVita.vpk` (or `build-release-clangpgo/NFSCVita.vpk` when a `.profdata` PGO profile is present).

### Fast Incremental Rebuild (Runtime Changes Only)

When editing runtime C++ sources without changing the recompiler or game inputs:

```powershell
cmake --build build-release-clangpgo --parallel
```

- **LiveArea art:** Generate official-style icons from your own game files with `python -I tools/vita/livearea_art.py "<game folder>"` (writes to git-ignored `sce_sys/game/`).
- **Shaders:** Prebuilt `.gxp` binaries live in `shaders/gxp/` (compiled on Vita via `tools/shadercomp.ps1`).
- **Wi-Fi deploy:** Set `$env:VITA_IP` in `tools/env.local.ps1` and use `tools/vita.ps1` with [vitacompanion](https://github.com/devnoname120/vitacompanion).

### Repository Layout

| Path | Contents |
|---|---|
| `include/` | Virtual x86 CPU, runtime, Win32/D3D9/Winsock, and platform headers |
| `src/lib/` | Runtime core: guest memory, threads, Win32, CRT, D3D9/D3DX, DirectSound, Winsock |
| `src/platform/` | Vita backend: `sceGxm` renderer, NEON texture swizzle, audio mixer, input, sync, logging, profiler |
| `src/nfsc/` | Carbon integration: entry point, controls, prompts, hardware movies, offline EA Nation, ARM/NEON native kernels |
| `shaders/` | Cg shader sources and compiled `.gxp` programs |
| `tools/recompiler/` | Static x86→C++ recompiler and audio bank translator |
| `tools/` | Build, movie conversion (`convert_movies.py`), shader compilation, and Vita deploy scripts |
| `docs/` | Engineering log ([STATUS.md](docs/STATUS.md)), release notes ([RELEASE-NOTES.md](docs/RELEASE-NOTES.md)), imports, and testing docs |

## Known Issues

- **Frame rate:** Typically 21–29.5 FPS in free roam and pursuits at 500 MHz with CapUnlocker, dipping to ~19 FPS in heavy 8-car Race Wars events (CPU-bound).
- **Cutscenes require conversion:** Original `.vp6` videos must be converted with `tools/convert_movies.py` into `.mp4` files under `ux0:data/NFSCVITA/MOVIES/` for hardware playback; unconverted movies are skipped by default.
- **Executable version:** Only the exact PC v1.4 `NFSC.exe` SHA-256 listed above is supported.
- **Online play:** `offline_online=on` provides full offline EA Nation modes and progression against Carbon's native `OnlineLocalAI` bots; internet multiplayer with remote players is not supported.
- **Memory headroom:** Although the full game has been completed over 3+ hours with the GXM OOM fixes above, Vita memory remains tight during rapid back-to-back mode transitions—report any crash with logs.

## Credits

- [Swisha33](https://github.com/Swisha33): [NFSCVita](https://github.com/Swisha33/NFSCVita) upstream port (v0.1.8 base)
- [NDRWhun](https://github.com/NDRWhun): [UG1VITA](https://github.com/NDRWhun/UG1VITA) (runtime, static recompiler, `sceGxm` renderer)
- [danos-x5](https://github.com/danos-x5): [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) (control layout, on-Vita shader compiler, sampling profiler, LiveArea art tooling, stack-slot optimization)
- [vasist15-source](https://github.com/vasist15-source): [nfs-carbon-mac](https://github.com/vasist15-source/nfs-carbon-mac) (Carbon addresses and data structures)
- [ThirteenAG](https://github.com/ThirteenAG): [WidescreenFixesPack](https://github.com/ThirteenAG/WidescreenFixesPack) (widescreen values, MIT)
- [codepdbh](https://github.com/codepdbh): [nfscarbonpc-androidevolved](https://github.com/codepdbh/nfscarbonpc-androidevolved)
- [Grarak](https://github.com/Grarak): [psp2-tooling](https://github.com/Grarak/psp2-tooling) and [mh3-wii](https://github.com/Grarak/mh3-wii)
- [GrapheneCt](https://github.com/GrapheneCt): [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)
- EA Black Box: *Need for Speed Carbon*

## Contributing

Bug reports, profiling data, and pull requests are welcome via GitHub Issues and Pull Requests on this repository.

- Never commit original game assets, `NFSC.exe`, audio banks, or generated C++ files from `src/nfsc/generated/`.
- When reporting a crash or regression, attach `ux0:data/NFSCVITA/nfscvita.log` (and `nfscvita.prev.log` or any `ux0:data/psp2core-*.psp2dmp` crash dump) along with your `nfscvita.cfg`.
- Verify incremental compilation with `cmake --build` (or `-DNFSU_RUNTIME_CHECK=ON` when testing standalone runtime changes) before opening a PR.

## License

[MIT](LICENSE) © 2026 NDRWhun (UG1VITA) & the NFSCVita contributors. Third-party notices are listed in [THIRD_PARTY.md](THIRD_PARTY.md).

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts. *Need for Speed* and *Carbon* are trademarks of Electronic Arts Inc. You must own the game.
