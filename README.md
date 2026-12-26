# Okami HD High-FPS Patch

Unlocks the Steam release of Okami HD (build 6990973) to run at any frame rate (60 / 120 / 144 / 165 / 240+ / uncapped) with **true variable delta-time** — no frame interpolation, and no slow motion when frame rate dips above 30 fps. Implemented as an in-memory `DINPUT8.dll` proxy; no game files on disk are modified.

**Install:** Copy `DINPUT8.dll` from the latest release next to `okami.exe`. See [release/README.txt](release/README.txt) for settings, other mods, and Steam Deck / Proton.

**Notice:** Microsoft Defender may flag an unsigned `DINPUT8.dll` proxy as a false positive; restore/allow it if quarantined. Report issues in the Issues tab with `okami_hackfix.log`.

## What's Included

- **Variable frame rate (default on):** Starts at 120 fps (`VariableDt=1`, `DefaultFps=120`). Set `TargetFps` (`30`–`1000`, or `0` for uncapped/VRR). **F9** toggles against stock 30 fps timing; `VariableDt=0` restores legacy fixed 30 / 60 / 120 modes.
- **Visual upgrades (all 9 on by default):** `PainterlyWater`, `SmoothShores`, `WindGusts` (+ `WindStrength`), `DenserGrass`, `DriftingPetals`, `PlayerContactShadow`, `AdaptiveBrushCurves`, `SwimRipples`, and `SceneryAtScreenEdges` (active with `DrawDistance=0` + `PopInRoom=1`). Set any to `0` in `okami_hackfix.ini` and restart to disable.
- **Draw distance & pop-in:** `DrawDistance=2` recommended (up to `6`, `0` = auto to fog, `1` default). `PopInRoom=1` (default) doubles object memory to 128 MB and raises area budgets.
- **Audio:** Always-on fixes for 3D stereo panning, initial pitch, and layered music fades. Optional `SincResampler=1` and `AudioBufferMs=33` (both `0` by default).
- **Performance & >4K:** Faster loading (`FastLoading=1`), intro skip (`SkipIntro=1`), lower CPU usage, and native >4K resolution support (`NativeResolution=1`).
- **Recommended pairing:** **[RenoDX for Okami HD](https://www.nexusmods.com/okamihd/mods/11)** on Nexus Mods adds HDR10 with separate HUD brightness, NVIDIA DLSS/DLAA, Living World Lighting, GPU-repainted textures, and 3D ground cover (automatically synced with `WindGusts=1` and compatible with `PainterlyWater`).

## How It Works

Okami HD's PC port contains a half-finished 60 fps mode that scales physics by a time scale while leaving most timers, effects, and animations in 30 fps units. Version 2.0 measures real elapsed frame time per tick (`QueryPerformanceCounter`) and drives every patched system with a shared step scale and virtual stock-rate pulses:

- **Stock is the reference, per context:** 30 Hz in play, 60 Hz in stock 60 Hz menus.
- **Scale steps, skip integers:** Continuous values scale (`pos += vel * s`, `vel *= k^s`); integer counters and RNG draws advance only on stock ticks.
- **Census-driven & generated:** A static census of 12,485 candidate sites feeds binary-verified patch generators — nothing is hand-typed or guessed.
- **Emulated & fault-injected:** An offline Unicorn suite validates patched code against stock at fixed N = 1, 2, 4 plus variable rates (144 / 165 / 240 Hz and VRR jitter), including injected faults that must fail.
- **Fail-safe & data-switched:** Every byte is verified before patching, and F9 switches timing by data alone (visual options stay as set at startup).

## Building

Windows with CMake, Ninja, and LLVM clang (or MinGW via `pixi run -e build build`):

```powershell
cmake --preset clang
cmake --build --preset clang
```

Outputs `.build/bin/dinput8.dll`. Run `python tools/make_release.py` to package the release zip, and `bash tools/run_suite.sh <seed>` for the offline suite (requires Python with `capstone`, `pefile`, `unicorn`, and the game's `main.dll`).

## Repository & Reverse-Engineering Reference

Beyond the proxy itself, this repository serves as an open **reverse-engineering reference** for Okami HD's timing, physics, audio, and rendering internals (no game source code or assets are included):

- `src/` — `dinput8_proxy.cpp`, variable delta-time clock, audio/visual runtimes, and generated patch tables.
- `docs/` — 526 documented files: [technical-notes.md](docs/technical-notes.md) (fix-by-fix notes and measurements) plus `docs/animation/` (the 12,485-site census and per-site reading records).
- `tools/` — 135 analysis, generator (`gen_*.py`), verifier (`verify_*.py`, `check_patch_sites.py`), and packaging scripts.
- `release/` — player README and default `okami_hackfix.ini`.

## Thanks & License

Built on **Enaium's** original Okami HD high-FPS patch (PS2 display mode unlock, 30 Hz present bypass, 60 fps mode discovery, `DINPUT8.dll` proxy, and initial RE scripts). Thank you, Enaium!

Support: `ko-fi.com/zebancodes` · License: MIT ([LICENSE](LICENSE))
