# NFSCVita

![NFSCVita](assets/logo.png)

[![standard-readme compliant](https://img.shields.io/badge/readme%20style-standard-brightgreen.svg?style=flat-square)](https://github.com/RichardLitt/standard-readme)
![platform](https://img.shields.io/badge/platform-PS%20Vita-003791.svg?style=flat-square)
[![license](https://img.shields.io/badge/license-MIT-blue.svg?style=flat-square)](LICENSE)

Static recompilation port of Need for Speed Carbon (PC v1.4) for PlayStation Vita.

This repository is a custom fork built on top of [Swisha33/NFSCVita](https://github.com/Swisha33/NFSCVita) (v0.1.8). It adds ARM/NEON native game kernels, single-pass car reflections and Carbon bloom shaders, hardware-accelerated `SceAvPlayer` H.264 movie playback, native PlayStation Vita button prompts, an optional PS2 control layout, Vita speaker EQ and gain boost, TrackStreamer acceleration, local offline EA Nation emulation, and GXM GPU memory stability fixes (including render-target and garage `FeCarSelect` OOM recovery).

**No game files are included.** You must supply your own legal copy of *Need for Speed Carbon* for PC (v1.4). Neither the repository nor any build ships original game executables, assets, or generated game C++.

## Table of Contents

- [Background](#background)
- [Install](#install)
- [Usage](#usage)
- [Configuration](#configuration)
- [Build](#build)
- [Known Issues](#known-issues)
- [Credits](#credits)
- [Contributing](#contributing)
- [License](#license)

## Background

NFSCVita is not an emulator or a from-scratch rewrite. A static recompiler translates the x86 machine code of your own `NFSC.exe` (and its audio banks) into C++ ahead of time, which is then compiled natively for the PlayStation Vita's ARM Cortex-A9 with Clang, ThinLTO, and Profile-Guided Optimization (PGO).

To run on Vita hardware, the runtime replaces the original Windows dependencies with Vita-native implementations:

- **Direct3D 9 / D3DX9** → `sceGxm` renderer and precompiled Cg/GXP shaders
- **DirectSound** → `sceAudioOut` mixer with NEON resampling, native bank kernels, and speaker EQ
- **DirectInput / Win32 / Winsock** → `sceCtrl` / touch input, POSIX/Vita I/O, and local loopback EA Nation stubs
- **VP6 Movies** → `SceAvPlayer` hardware H.264 + AAC playback for converted `.mp4` cutscenes

The port builds directly on the runtime and recompiler lineage of [NDRWhun/UG1VITA](https://github.com/NDRWhun/UG1VITA) and [Swisha33/NFSCVita](https://github.com/Swisha33/NFSCVita). Detailed engineering history lives in [docs/STATUS.md](docs/STATUS.md) and [docs/RELEASE-NOTES.md](docs/RELEASE-NOTES.md).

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

If the game exits immediately on startup, inspect `ux0:data/NFSCVITA/nfscvita.log` for the exact cause (typically a missing file or an unsupported `NFSC.exe` hash).

### Optional: Hardware-Decoded Movies

The game's original VP6 software decoder is too slow for real-time playback on Vita. This fork includes `tools/convert_movies.py` to transcode Carbon's `.vp6` cutscenes (including 6-channel EA `adpcm_ea_r3` audio downmixed cleanly to stereo AAC) into `960x480` H.264 Main@L3.1 `.mp4` files decoded by Vita's `SceAvPlayer` hardware:

```powershell
python tools/convert_movies.py --in "<NFSC>/MOVIES" --out "work/movies_mp4" --jobs 4
```

Copy the resulting `.mp4` files into `ux0:data/NFSCVITA/MOVIES/`. Missing `.mp4` files are skipped cleanly when `hw_movies=on` and `movie_software_fallback=off`.

## Usage

Create or edit `ux0:data/NFSCVITA/nfscvita.cfg` using one `key=value` entry per line (`#` starts a comment). Example tuned configuration:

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

Two built-in layouts are available (`ug2_layout=on` by default, or `ps2_layout=on` for a classic PlayStation 2 layout). Custom remaps made on the in-game **Controls** screen are saved with your profile.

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

## Configuration

All known keys are defined in [src/platform/config.cpp](src/platform/config.cpp). The most useful user-facing settings:

| Setting | Default | Options / Range | Description |
|---|---|---|---|
| `cpu_clock` | `0` | `0`, `333`, `444`, `500` | `0` defers to PSVshell; non-zero sets ARM clock at startup |
| `frame_rate` | `30` | `30`, `60` | Presentation VBlank target |
| `sim_hz` | `60` | integer | Physics/simulation tick rate |
| `gfx_detail` | `low` | `low`, `medium`, `high` | Game LOD preset |
| `world_detail` | `-1` | `-1` (auto) or integer | Override world geometry detail level |
| `scenery_scale` | `0.5` | `0.5` – `1.0` | Distance/size cull factor for background scenery |
| `missing_lod_min_size` | `24` | integer | Rescues large world entities/buildings missing lower LODs |
| `car_reflections` | `on` | `on` / `off` | Single-pass environment reflections on vehicles |
| `road_reflections` | `off` | `on` / `off` | Road specular reflection pass |
| `carbon_bloom` | `on` | `on` / `off` | Carbon post-process bloom shader |
| `bloom_scale` | `0.85` | `0.0` – `4.0` | Bloom intensity multiplier |
| `fast_track_stream` | `on` | `on` / `off` | Accelerated TrackStreamer + pinned `.bun` file descriptors |
| `hw_movies` | `on` | `on` / `off` | Hardware `SceAvPlayer` playback for converted `.mp4` movies |
| `skip_movies` | `off` | `on` / `off` | Skip all movie playback immediately |
| `button_prompts` | `vita` | `vita`, `pc` | On-screen button prompt icons |
| `ps2_layout` | `off` | `on` / `off` | Enable classic PS2 driving/menu layout |
| `digital_gas` | `on` | `on` / `off` | Smooth digital throttle ramp for Vita face/shoulder buttons |
| `rear_touch` | `on` | `on` / `off` | Rear touch camera/look-back and menu cursor |
| `front_touch_triggers` | `off` | `on` / `off` | Optional front-screen corner trigger zones |
| `speaker_eq` | `on` | `on` / `off` | Built-in EQ curve tuned for PS Vita speakers |
| `audio_boost` | `4.5` | float | Output volume gain multiplier |
| `offline_online` | `on` | `on` / `off` | Local loopback EA Nation server for offline menu access |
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
| `src/platform/` | Vita backend: `sceGxm` renderer, audio mixer, input, sync, logging, profiler |
| `src/nfsc/` | Carbon integration: entry point, controls, prompts, hardware movies, offline EA Nation, ARM/NEON native kernels |
| `shaders/` | Cg shader sources and compiled `.gxp` programs |
| `tools/recompiler/` | Static x86→C++ recompiler and audio bank translator |
| `tools/` | Build, movie conversion (`convert_movies.py`), shader compilation, and Vita deploy scripts |
| `docs/` | Engineering log ([STATUS.md](docs/STATUS.md)), release notes, imports, and testing docs |

## Known Issues

- **Frame rate:** Typically 21–29.5 FPS in free roam and pursuits at 500 MHz with CapUnlocker, dropping to ~19 FPS in heavy 8-car Race Wars events (CPU-bound).
- **Memory headroom:** Carbon's PC streaming pools exceed the Vita's available RAM and are downsized to fit. Although GXM render-target recovery and garage `FeCarSelect` OOM fallback fixes are included, extreme rapid streaming or long sessions remain tight on memory.
- **Cutscenes require conversion:** Original `.vp6` videos must be converted with `tools/convert_movies.py` into `.mp4` files under `ux0:data/NFSCVITA/MOVIES/` for hardware playback; unconverted movies are skipped by default.
- **Executable version:** Only the exact PC v1.4 `NFSC.exe` SHA-256 listed above is supported.
- **Online play:** `offline_online=on` emulates local EA Nation endpoints for offline menu access only; real internet multiplayer is not supported.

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
