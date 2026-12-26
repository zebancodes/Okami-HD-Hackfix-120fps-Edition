# Okami HD High-FPS Patch

Runs the Steam release of Okami HD at any frame rate (60, 120, 144, 165, 240
and up, or uncapped) instead of its fixed 30, with the game's timing kept
intact: Amaterasu, enemies, effects, cutscenes, menus and timers move at the
same real-time speed as in the original game, with no slow motion when the
frame rate dips, as long as it stays above 30 fps. It also fixes the game's
sound panning, pitch and music fades, and adds nine visual upgrades.

It is a `DINPUT8.dll` proxy that patches the game in memory when it starts.
Nothing on disk is changed. Made for Steam build 6990973.

**To play:** copy `DINPUT8.dll` from the release zip next to `okami.exe`.
[release/README.txt](release/README.txt) covers settings, other mods and
Steam Deck / Proton.

**NOTICES:** if Microsoft Defender detects it as a virus, it is a false positive, you may need to restore the DLL if Defender quarantines it.

**Frame rate:** the game starts at 120 fps. Set `TargetFps` in `okami_hackfix.ini` for another limit (`30` to `1000`), or `0` for uncapped with a VRR display or your own limiter. **F9** switches between that and the game's own 30 fps timing. `VariableDt=0` brings back the fixed 30 / 60 / 120 modes of the earlier versions, where a dip slows the game down.

**Visual upgrades:** all nine are on by default: `PlayerContactShadow`, `AdaptiveBrushCurves`, `DenserGrass`, `PainterlyWater`, `SwimRipples`, `WindGusts` (with `WindStrength`), `SmoothShores`, `DriftingPetals` and `SceneryAtScreenEdges` (which only applies with `DrawDistance=0` and `PopInRoom=1`). Set any of them to `0` and restart for the original look.

**Draw distance:** `DrawDistance=2` in `okami_hackfix.ini` draws grass, scenery and objects twice as far, and brings them, items and villagers out twice as far, so they stop popping in near you (2 is recommended; up to 6, 0 = auto: out to where the fog hides them, and 1, the default, is as shipped). Areas then load with room for the extra scenery (`PopInRoom=1`, the default; 0 keeps the shipped budgets and memory).

**Sound:** the fixes for stereo panning, the starting pitch of effects and voices, and layered music fades are always on. `SincResampler=1` (clearer effects and voices) and `AudioBufferMs=33` (less delay) are optional and off by default.

**Recommended pairing:** pair this patch with **[RenoDX for Okami HD](https://www.nexusmods.com/okamihd/mods/11)** on Nexus Mods for native HDR10 with separate HUD brightness, NVIDIA DLSS/DLAA, painterly Living World Lighting, live GPU-repainted textures (plus custom DDS overrides), and 3D ground cover. When `WindGusts=1` is enabled here, the same gusts automatically drive RenoDX's 3D ground cover, and `PainterlyWater` pairs cleanly with its water reflections.

☕Like the work? Consider buying me a coffee! ko-fi.com/zebancodes ☕

**Bugs:** If you happen to notice any bugs, please report them in the issues tab and I'll take a look when I can!

## Design strategy

The engine has a 60 fps mode of its own, which the stock game uses briefly
during the title sequence: one byte makes it tick at 60 Hz with a time scale
of 0.5. Earlier releases built on that mode and extended it to a fixed 120 fps
at a time scale of 0.25. The mode was never finished, though. The port scales
physics by the time scale but leaves most durations and per-tick steps in
30 fps units, so timers, effects, fades and many animations run twice as fast
at 60 and four times as fast at 120.

In **2.0.0**, variable delta-time (`VariableDt=1`) is on by default. A
per-tick hook measures the real elapsed frame time with `QueryPerformanceCounter`
and feeds the matching step scale and virtual stock-rate pulses to every
patched system, so movement, physics, timers, cutscenes and animations hold
their original real-time speed across any frame rate (60, 120, 144, 165, 240+
or uncapped) with no slow motion on frame dips above 30 fps. Setting
`VariableDt=0` keeps the fixed 30 / 60 / 120 modes. All of this follows a few
rules:

- **Stock is the reference, per context.** Each rate is matched to what the
  unmodified game does in the same place: 30 Hz in play, 60 Hz in some menus.
  In fixed modes N = fps / that rate; under variable delta-time each tick
  scales by its measured elapsed fraction of a stock tick.
- **Scale the step, never the state.** Stored values stay in stock units;
  only how they are applied changes (`pos += vel * s`, `vel *= k^s`), so any
  other code reading them still sees stock numbers.
- **Integers are skipped, not scaled.** Counters, random draws and sign flips
  advance only on stock ticks (fixed skip masks in fixed modes, virtual
  stock-rate pulses under variable delta-time), which is exact stock behaviour
  with no rounding.
- **Nothing is patched on a guess.** A static census of the game code found
  12,485 places that might hold a per-tick quantity. Each one is patched, or
  excluded with a written reason, in `docs/animation`.
- **Generated and proven.** Patch tables are generated from the game binary,
  never typed by hand. Each generator proves its sites against the code
  (control flow, register liveness, flags) and writes nothing on a mismatch.
  An offline suite emulates the patched code against the original at fixed
  N = 1, 2 and 4 as well as variable rates (144 / 165 / 240 Hz and VRR
  jitter), and is itself checked by injecting faults it must catch.
- **Install once, switch by data.** All code is written at start-up and F9
  changes only data. At N = 1 every timing patch computes exactly what the
  original did, so 30 fps mode matches the unmodified game's timing (visual
  options stay as configured at start-up).
- **Fail safe.** Engine symbols are resolved by name and every byte is
  checked before it is written. On a game build it does not recognise, the
  patch changes nothing and says so on screen.
- **Measure, don't judge by feel.** A scripted input harness and the log's
  own measurements (movement speed, jump height, loading screens, day clock,
  menu transitions) compare each mode with stock.

## Building

Windows, CMake and Ninja with LLVM clang (or MinGW through pixi:
`pixi run -e build build`):

    cmake --preset clang
    cmake --build --preset clang

The DLL is written to `.build/bin/dinput8.dll`, and
`python tools/make_release.py` packages it with the player readme.
`bash tools/run_suite.sh <seed>` runs the offline suite; it needs Python with
capstone, pefile and unicorn, and reads the installed game's `main.dll`.

## Repository

- `src/`: the proxy (`dinput8_proxy.cpp`), variable delta-time clock, audio
  and visual enhancement runtimes (water, shores, wind, grass, petals, brush
  curves, contact shadow, swim ripples, draw distance / pop-in room), and the
  generated patch tables.
- `tools/`: analysis, the generators (`gen_*.py`), the verifiers
  (`verify_*.py`, `survey_*.py`, `check_patch_sites.py`) and packaging.
- `docs/technical-notes.md`: the patch fix by fix, with the measurements
  behind each one.
- `docs/animation/`: the animation work: the inventory, the census and the
  per-site reading records.
- `release/`: the player readme and settings file that go in the zip.

## Thanks

This project grew out of Enaium's Okami HD high-FPS patch. Enaium worked out what locks the game to 30 fps (the PS2
display mode, and a 30 Hz present that paces the whole engine), found the
engine's own 60 fps mode and the byte that selects it, and wrote the
`DINPUT8.dll` proxy, the frame pacing, the F9 toggle, the build setup and the
first reverse-engineering scripts. Everything here stands on that work.
Thank you, Enaium.

## License

MIT; see [LICENSE](LICENSE).
