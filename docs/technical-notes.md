Okami HD High-FPS Patch: technical notes
========================================

The long-form record of the patch, bug by bug, with the measurements behind
each fix. The project's introduction is the [README](../README.md); the
animation work's census and reading records are in [animation/](animation/).

Unlocks the Steam PC release of Okami HD (大神絶景版) from its 30 fps
presentation lock, with an in-game hotkey to switch between the unlocked
rate and stock 30 fps. Built and tested against build 6990973 (buildid from
`appmanifest_587620.acf`).

**Status (2.0.0, 2026-12): the game keeps its speed at any frame rate from
30 fps up.** Variable delta-time (`VariableDt=1`) is the default: each
frame's steps follow the real time it took. The limit is 120 fps unless
`TargetFps` sets another or removes it. `VariableDt=0` keeps the fixed 30, 60
and 120 modes of 1.0.5 and earlier. See "Variable delta-time (VariableDt)".

The sections on 60 and 120 fps below describe those fixed modes and the
measurements made in them. They still matter: variable delta-time corrects
the same sites, with a step that changes from frame to frame.

**The foundation (2026-09): movement and jumping run at real time in 60 fps
mode.** The engine ticks at a rock-solid 60 Hz with its own 60 fps configuration, and
the patch fixes the movement code the port left in 30 fps units, so Amaterasu
covers the same ground per second in both modes and her animation matches.
The jump and wall jump reach their proper height too, which removes the
long-standing reason to drop to 30 fps to scale a wall - that turned out to be
three frame-rate bugs in one action, not the unauthored data the original
investigation suspected. This was verified by
measurement, not by feel: see "Movement at 60 fps" and "Jump height at
60 fps" below.

Beyond movement, the patch also corrects the engine's *durations*. The port
compensates per-tick physics by the time scale and doubles input windows for
60 fps, but it leaves almost every object state duration alone, so action
timers, effect spawn rates, lifetimes, fade meters, damping factors and the
interface's own oscillators all ran at double speed. 1435 sites are converted
in seven families; see "Durations at 60 fps" below.

Features
--------

- Variable delta-time by default (`VariableDt=1`), at 120 fps: the steps
  follow each frame's real time, so a dip that stays above 30 fps does not
  slow the game down. `TargetFps` sets another limit (30 to 1000) or none
  (0). **F9** switches between it and stock 30 fps in-game, without
  restarting, and the last choice is kept for the next start.
- The fixed modes with `VariableDt=0`: an evenly paced 60 Hz with the
  engine's own 60 fps configuration (fps=60, timeScale=0.5), or 120 on the
  next rung of the same ladder. **F9** then cycles 30 / 60 / 120 fps.
- The player camera follows at its 30 fps pace at every rate
  (`FixCameraFollow`).
- Real-time movement at 60 fps: the jog, run and dash speeds and their
  animation rates are corrected to their 30 fps values (**F8** A/Bs the fix).
- Full-height jumps at 60 fps, including the wall jump, which the port left
  at a quarter of its proper height (**F7** A/Bs the fix).
- Real-time durations at 60 fps: action and recovery windows, effect spawn
  rates, lifetimes, fades, scrolls, damping and the interface's own pulse all
  last as long as they do at 30 fps -- 1435 sites in seven families
  (**F6** and **F5** A/B the two halves of this).
- Everything the patch resolves and verifies is logged to
  `okami_hackfix.log`, and an optional on-screen overlay shows the mode, the
  movement fix state and live walking speed.
- Runtime-only patch: nothing on disk is modified, Steam validation is
  unaffected, uninstall = delete the two files.
- Self-verifying: every engine symbol is resolved by export name and every
  code site is checked before it is written. On an unknown game build the
  patch logs the mismatch and leaves the game completely stock instead of
  corrupting it.
- Configurable through an optional `okami_hackfix.ini` (start rate, hotkey,
  focus requirement, beep, present sync interval, draw distance, chaining to
  another `dinput8` proxy); the development-era `okami.ini` is still read
  when it is the only one, with the development features on.
- Draw distance (`DrawDistance`, 1 to 6 or 0 for auto, and `DrawDistanceKey`
  to cycle it in game): placed objects, the grass tufts among them, drawn,
  faded and updated out to that many times their stock distance, or under
  auto out to the fog's end; the spawners that bring scenery, items, map
  pieces and villagers' stand-ins out follow it. While it is not 1, areas
  load with room for what it brings out (`PopInRoom`, on by default).
- Sound fixes, on by default: the stereo position of effects, their starting
  pitch and the length of music fades. Optional: a cleaner resampler, a
  shorter output buffer and music from a rebuilt archive. See "Sound fixes
  and optional upgrades".
- Nine visual upgrades, on by default and each with its own switch:
  `PlayerContactShadow`, `AdaptiveBrushCurves`, `DenserGrass`,
  `PainterlyWater`, `SwimRipples`, `WindGusts`, `SmoothShores`,
  `DriftingPetals` and `SceneryAtScreenEdges` (the last one only has an
  effect with `DrawDistance=0` and `PopInRoom=1`). The changelog describes
  each.
- The HUD's and menus' integer clocks (`FixIntegerSkips`, on by default since
  1.0.4): the audited sites in [integer_skips.csv](animation/integer_skips.csv),
  among them the battle clock behind the results' time grade. Counters keep
  whole stock steps: 30 Hz in gameplay and 60 Hz in stock menus, at any
  frame rate. F9 stock mode and the family's A/B key
  (`IntegerToggleKey`, F4 with `Developer=1`) execute the original
  instructions.
- Coexists with ReShade (and its add-ons such as RenoDX or ReLimiter), the
  Steam overlay and NVIDIA's driver present layer (`NvPresent64.dll`).

The integer prototype is generated with
`.venv/Scripts/python tools/gen_integer_skips.py` and checked with
`.venv/Scripts/python tools/verify_integer_skips.py` after building the DLL.
The generator uses the installed `main.dll` and the recorded classification;
it records a reason for every refused UI integer candidate. The verifier
maps the game DLL without running it, checks the actual installed bytes,
emulates stock and skipped ticks, and tests mode changes and failed installs.

What 60 fps mode actually does
------------------------------

The M2 port wrapper (`main.dll` + `flower_kernel.dll`) has a genuine 60 fps
configuration: `flower_tick` writes `fps=60, timeScale=0.5` when its mode
byte is 1, `timeScale` is consumed at ~140 code sites, a 60 fps flag is used
as a shift at ~320 sites to double frame-count durations, and the input
key-repeat timers decay by `mode` per tick. The stock game uses this
configuration itself for a few seconds during the title sequence, ticking
at 60 Hz there.

What the port did **not** do is convert every per-tick quantity. Speeds and
timers are stored per tick, so anything the port missed covers twice the
ground, or counts down twice as fast, per second at 60 fps. The compensation
it did apply is easy to spot in the disassembly: the 60 fps flag used as a
shift (`shl reg, cl`) to double a duration, or a constant multiplied by
`timeScale` before use. Whole subsystems have none of it: the HUD classes
(`cCock*`), the sub-screens (`cSubScr*`) and the effect system (`esp*`)
contain no such site at all, while the player and character code is full of
them.

Movement at 60 fps
------------------

Amaterasu's speed lives at `pl00+0xE48` in units per tick. The port scaled
the top dash stage by `timeScale` (at main+0x3B3826) but left the jog and
run states in 30 fps units, which is why the flower dash felt *slower* than
a plain run: it was the only stage that was correct.

Measured with the patch's 10 Hz player probe (`SpeedLog=1`), units per
second on flat ground:

| Stage | 30 fps (stock) | 60 fps before | 60 fps with the fix |
|-------|----------------|---------------|---------------------|
| jog   | 123 | 232 | 126 |
| run   | 158 | 324 | 162 |
| dash (flowers) | 206 | 207 | 207 |

The fix mirrors what the port already does for the dash:

- **Run.** The target speed is the raw 5.4 (or 2.7) constant. A detour at
  main+0x3B351C multiplies that target by the engine's `timeScale` just
  before it is used. The same constant in `xmm6` is left alone because it is
  also the divisor for the animation rate, which stays in per-tick units.
- **Jog.** Its parameters are a private block in `.data`, and the speed there
  is an equilibrium between a per-tick acceleration and two damping terms,
  so the target alone is not enough. For `dv/dtick` at 60 fps to be half of
  30 fps with `v` halved, the acceleration must be halved and the quadratic
  damping coefficient doubled. The patch scales the target (4.2 -> 2.1), the
  dash-charge threshold (2.7 -> 1.35), the accelerations (0.2 -> 0.1,
  0.4 -> 0.2), the damping coefficient (0.01 -> 0.02) and the charge frame
  count (200 -> 400) while 60 fps mode is on, and restores them on the way
  back. The game reloads that block on some transitions, so the patch keeps
  the values applied rather than writing them once.
- **Animation.** The playback rate is `speed / k` with a floor, so halving
  the speed also halved the leg cycle. Three detours (jog, run, dash) scale
  the numerator back up, which puts the rate at its 30 fps value: measured
  1.08 / 1.00 / 1.28 at 60 fps against 1.06 / 0.99 / 1.27 at 30 fps.

`FixRunSpeed` and `FixAnimRate` control these, and **F8** switches them off
and on in-game for comparison. They are independent of the experimental
`Fixes` toggle on F10 so they cannot be disabled by accident.

Jump height at 60 fps
---------------------

At 60 fps the jump reached a fraction of its proper height, and the wall jump
barely left the wall at all. It is three separate frame-rate mistakes in the
same action, and all three had to be fixed before the heights matched.

Vertical motion itself is one of the places the port got the hard part right.
The player's update integrates it in real time:

```
pl00+0xE54   -= timeScale * 0.7        gravity    (main+3AB636)
transform.y  += timeScale * pl00+0xE54  position  (main+3AB66B)
```

Both the velocity and the acceleration carry the time scale, which makes that
an ordinary Euler step with `dt = timeScale`. A jump then reaches the same
height at either frame rate - provided nothing else in the action is counted
in raw ticks. Three things were.

### 1. The launch velocity was scaled twice

The jump state (`E35 = 03`, handler main+0x3B3FF0) seeds its launch
accumulator with

```
pl00+0xE14 = timeScale * 5.0         main+3B4447
```

That is the right conversion for the horizontal speed field `+0xE48`, which
really is a per-tick displacement, and the wrong one for a velocity the
integrator is about to scale a second time. Apex height goes as the square of
the launch velocity, so halving it left a quarter of the height. A detour
multiplies that store by `1/timeScale`, undoing the one multiply that should
not be there.

### 2. The charge window was counted in ticks

Holding the button grows the same accumulator by `timeScale * 0.9 * modifier`
per tick (main+0x3B4614) for as long as the wind-up timer `pl00+0xE3C` runs.
The increment is a correct per-tick quantity; the window is not, because it is
seeded with a hard-coded 5 (`mov r9d, 5`, main+0x3B4407). Five ticks is 167 ms
at 30 fps but only 83 ms at 60, so a jump accumulated half the charge. Doubling
that window restored the peak accumulator to the 30 fps value of 8.60 exactly.

### 3. The float was counted in ticks

This one is most of the height. While the button is held and `pl00+0xE3C` is
still running, the handler adds `timeScale * 0.5` back to the velocity every
tick (main+0x3B4B4F), cancelling most of the 0.7 gravity. That is the jump's
float, and its window is a *second* hard-coded 5 seeded just after the launch
(`mov r9d, 5`, main+0x3B480D). The climb trace shows it plainly - the velocity
falls by 0.20 per tick while the float lasts and by 0.70 after it:

```
30 fps  per-tick drop:  0.20 0.20 0.20 0.20 0.70 0.70 0.70 ...   4 float ticks
60 fps  per-tick drop:  0.10 x8                0.35 0.35 ...     8 float ticks
```

Both windows are the action timer `pl00+0xE3C`, and **neither is patched here
any more**. Doubling the two seeds by hand worked but needed different
arithmetic for each -- the charge tests the timer before decrementing so it
wants `2*N`, the float decrements first so it wants `2*(N-1)+1`, and using
`2*N` for the float gave a ninth lift tick and overshot the 30 fps height by
about 9%. Both were instances of a fault the whole character state machine has,
so they are now covered by the general action timer fix, which has no such
asymmetry because it slows the countdown instead of enlarging the seed. See
"Durations at 60 fps".

### Result

Measured with the patch's jump probe, matched by the peak launch accumulator
(units of height, launch velocity in units per tick):

| | accumulator | launch | rise | climb |
|---|---|---|---|---|
| 30 fps | 8.60 | 8.40 | 69.1 | 508 ms |
| 60 fps before | 8.60 | 4.92 | 17.3 | - |
| 60 fps fixed | 8.60 | 8.50 | 72.6 | 498 ms |

The wall jump is where this was felt, because it *adds* the impulse to the
velocity already present (main+0x3B47C7, when the sub-action byte `+0x1145` is
`0x1E`) rather than replacing it: at a quarter strength, applied part-way
through a fall, it barely lifted her - which is exactly the "plays the
animation, gains no height" behaviour the original investigation recorded and
blamed on an unauthored entry in the encrypted motion data. It is not a data
problem.

`FixJumpHeight` controls all three parts and **F7** switches them off and on
in-game.

**A residual 5%.** The fixed 60 fps jump rises about 5% higher than the 30 fps
one (72.6 against 69.1) from the same launch velocity. That is not a scaling
error left over: it is the integrator's own discretisation. Summing the same
trajectory in 28 half-size steps loses less height to staircase error than
summing it in 14 full ones, and working the sums through by hand predicts
+2.9% of it. The 60 fps arc is the more accurate one; 30 fps is the outlier.
It could be tuned away by shortening the float window by one tick, at the cost
of hard-coding a correction for one launch velocity, so it is left alone.

### The same mistake elsewhere

An absolute vertical velocity assigned as `timeScale * constant` appears at
23 further sites in the player and enemy state handlers - knockback and various
special moves. They are the same bug as part 1, so those actions were launching
short at 60 fps too, and they are now fixed the same way; see "Launch
velocities" under "Durations at 60 fps".

Durations at 60 fps
-------------------

The port compensates for 60 fps in exactly two ways: it multiplies per-tick
quantities by the time scale (137 reads), and it doubles durations by shifting
them with the 60 fps flag (322 reads). Of those 322, **321 feed `cPad::ActSet`**
and the last scales a duration into a pad-effect structure. The input windows
are compensated and **almost no object state duration is**.

The exceptions are worth naming, because they are what makes the rest an
oversight rather than a design. Four times the port works out the right
conversion and applies it in one place only: a per-mode table of damping
factors that stores 0.9274 for 60 fps where 30 fps has 0.86, and 0.9274 is
exactly the square root of 0.86; two effect throttles in `pl01` written as
`frameCounter % (fps / 2)` where thirty-odd siblings use a fixed mask; a
handful of byte timers seeded from the fps byte itself; and that one pad-effect
duration. Everything else that measures time in ticks simply runs at double
speed.

That is a large share of how the game feels: attack and recovery windows,
stagger and invulnerability, effect spawn rates, lifetimes, screen fades, menu
and gauge animation, the interface's own pulse, and every smoothing filter. The
jump was simply the case that happened to be measurable -- its wind-up and
float windows were two instances of a fault the whole engine has.

Seven shapes cover it, 1435 sites in all. Six are found by a tool in `tools/`
that writes a table into `src/`, so they can be regenerated against another
build; the seventh is ten hand-identified sites listed in the patch source.

### Action timers (787 sites, three encodings)

Durations live in five fields of the shared character object -- `+0xE3C`,
`+0xE3E`, `+0xE40`, `+0xE42` and `+0xE76` -- and are always counted a tick at a
time. The compiler emits that count three different ways, and each has to be
searched for separately. When the new value is wanted afterwards it goes
through a register:

```
movzx eax, word ptr [rsi+0xE3C]
test  ax, ax
je    done
dec   ax                          <- 3 bytes
mov   word ptr [rsi+0xE3C], ax    <- 7 bytes
```

When it is not wanted at all, it counts straight against memory, with no load
and no store to recognise:

```
dec   word ptr [rsi+0xE3C]
cmp   word ptr [rsi+0xE3C], 0
jg    still_running
inc   byte ptr [rsi+0xE36]        ... otherwise advance the sub-state
```

And when the handler needs the value from *before* the count, `dec` is no use
-- it would clobber the flags the code is about to branch on and overwrite the
value it still needs -- so the compiler reaches for `lea`:

```
movzx eax, word ptr [rdx+0xE3C]
lea   eax, [rcx - 1]              <- new = old - 1, flags untouched
mov   word ptr [rdx+0xE3C], ax
test  cx, cx                      <- ... and the branch tests the OLD value
jne   still_running
```

That is 259, 422 and 106 sites. The first table alone was less than a third of
them, which is why so much of the game still ran fast after it was patched.
Roughly a seventh of the total count *up* toward a limit rather than down; that
is the same thing and is treated the same way.

Doubling every seed is impractical -- most are registers or come from data --
so the patch skips the count on alternate ticks instead, which makes every one
of these timers last twice as many ticks and so the same real time. Parity
comes from the engine's own tick counter, so the stub needs no per-frame
upkeep, and one mask byte switches all 787 off at once.

It also gets the boundaries right for free. Hand-doubling the jump's two seeds
needed `2*N` for one window and `2*(N-1)+1` for the other, because they test
the timer on opposite sides of the decrement, and getting that wrong was a
visible 9% error in jump height. Skipping the count has no such asymmetry, so
the general fix replaced both hand-tuned patches.

The three encodings need three different things of the skip path, and getting
any of them wrong would be a crash or a stuck state rather than a wrong number:

- **register form** -- patch the decrement rather than the store, so the
  register and the field stay in agreement; 72 of these sites go on to use the
  register. Flags are preserved across the parity test, because the displaced
  store does not touch them.
- **memory form** -- here the count *is* the flag producer: 159 sites are a
  `dec` read directly by `jne`, plus seven `jns` and five `je` (and nothing
  else, checked by walking forward through unconditional jumps rather than
  stopping at them). Restoring the flags the site was entered with would be
  meaningless, but what every one of those consumers wants on a skipped tick is
  the same answer, "not finished yet", so the skip path publishes exactly that
  with `test rsp, rsp` -- ZF=0, SF=0, and the field untouched.
- **lea form** -- neither instruction touches the flags, so preserving them is
  enough; but the `lea` writes a *different* register from the one it reads, at
  all 106 sites, and at a few of them the branch tests that destination rather
  than the load register. Leaving it alone on a skipped tick would compare
  stale contents, so the skip path copies the old value into it with a
  synthesised `mov dst, src`.

A timer sitting at zero therefore survives one more tick and expires on the
next real count, which is precisely the one-tick-later behaviour the fix exists
to produce.

One site is excluded by name. `hm68` steps `+0xE3C` for sixty ticks and then
uses `+0xE3E` to pick the next of its sub-objects out of a pointer array. That
field is a sequence position, not a duration, and slowing it would change which
object is addressed rather than how long anything lasts. The generators find
that case by looking for the field being used as an array index inside the same
function, with function bounds taken from the PE exception table so the test is
exact.

### Effect rate gates (33 sites)

Repeating effects are not timed by a countdown at all. They are gated straight
off the global frame counter:

```
test byte ptr [rip+frameCounter], 7
jne  skip
...                          ; every eighth frame: spawn the dust, the spark
skip:
```

That is how footstep dust, trail sparks, ripples and aura pulses are rated, and
the mask is a tick count like any other, so every one of them appeared twice as
often at 60 fps. Widening the mask is the whole fix, one byte per site: 7
becomes 15 at 60 fps and 31 at 120. Every site taken is the memory form, whose
only effect is on the flags the `jne` reads, and every one is a `jne` -- a
plain guard, never an if/else pair that would change meaning when the period
changes. Four further sites load the counter into a register and go on to use
it for something else; those are left alone.

### Interface oscillators (22 sites)

The other way the frame counter is read is as an angle:

```
mov  eax, dword ptr [rip+frameCounter]
lea  ecx, [rax + rax*4]
add  ecx, ecx                       ; ecx = frame * 10
...                                 ; ecx % 360
cvtsi2ss xmm0, rax
call sin
```

Ten degrees a frame is a 36-frame cycle: 1.2 s at 30 fps, 0.6 s at 60. This is
most of what was left of "the interface still looks hurried" -- the option
screens, the save screen, the treasure and vital pickups and the enemy marker
all wobbled at double speed.

Widening a mask does not work here, because the value is used rather than
tested, so these reads are retargeted at a private copy of the counter that the
patch keeps at `frameCounter >> shift`. It is *derived* rather than
accumulated, so it is right whenever it is written and cannot drift. Nothing
else that reads the counter is affected: not the rate gates above, not the
`frame % (fps / 2)` throttles, and not the "have I already run this frame"
comparisons, which must keep seeing the real value.

`objScroll` is deliberately excluded. It bumps the counter by one around a
nested update so that its second scroll layer runs a frame out of phase with
the first, and a counter sampled once per frame cannot reproduce that -- both
layers would come out identical, which would look worse than the speed does.

### Doubly-compensated input windows (10 sites)

The port's usual way of writing a frame-rate-independent input window is a raw
constant shifted by the 60 fps flag. Ten sites in the player code build the
same window arithmetically instead, and then shift it as well:

```
movzx ecx, byte ptr [fps]    ; 30 or 60
mov   eax, 0x88888889
mul   ecx
mov   ecx, dword ptr [shift]
shr   edx, 4                 ; edx = fps / 30
lea   ebx, [rdx + rdx*2]     ; ebx = 3 * (fps / 30)   <- already scaled
shl   ebx, cl                ;                        <- scaled again
```

Three ticks at 30 fps become twelve at 60, which is twice the real time, and
would be forty-eight at 120. The `fps / 30` term is the correct conversion on
its own, so the fix is to drop the shift: two bytes per site, `shl ebx, cl`
becomes a `nop`.

### Float phase steps (366 instructions)

The float equivalent: a field stepped by a literal every tick, then checked
against a limit.

```
movss  xmm0, dword ptr [rbx+0x19C]
subss  xmm0, dword ptr [rip+...]      ; = 1.0
movss  dword ptr [rbx+0x19C], xmm0
comiss xmm3, xmm0                     ; espEmitter lifetime, ticking out
```

698 sites step a field by a literal and two of them consult the time scale.
Here the step is *halved* rather than skipped, so the motion stays smooth: 60
half-size steps a second instead of 30 full ones.

Not every such site is per-tick -- a one-off nudge in an event handler looks
identical in isolation -- and the limit check is what separates them. The split
is clean: clamped sites step by 0.05, 0.1, 0.02 and 0.01, unclamped ones by 10,
20, 40, 64 and 100. Only the clamped sites with a step of at most 1.0 are taken.

A phase kept inside +-pi goes through the engine's angle wrap (`13F2E0`) before
it is stored, so it has a call where the others have a compare. The same shape
also turns an object round by pi once, so the shape alone is not enough: a wrap
step is taken only where the tracer session saw the store change its field on
every execution in a stock 30 Hz context (`docs/animation/classification.csv`).
One site qualifies so far, the "Now Loading" sign's pulse (`4003AF`, +0.3 a
tick). Five more of the shape are listed by the tool and left alone.

**The step follows the stock context, not the time scale alone.** The stock
game does not always tick at 30: in its mode-1 contexts (the options pages, the
memory-card screens, the pause menu's interior, the title) it ticks at 60, so a
per-tick step there runs 60 times a second in the stock game too. Scaled by the
time scale alone, those sites ran at half their stock speed at both 60 and 120
fps. The tracer session saw four of them there: the save screen's wave
(`1C5059`), the pause menu's `42EEDC` and `42EF08`, and the scene transition's
`439B48` (in both contexts). So in a stock 60 Hz context a tick is worth twice
the time scale: the step is halved at 120 fps and left as shipped at 60. The
context is the shadow mode byte, read by the per-tick hook on `flower_tick`'s
counter increment, which rewrites the private copies on the very tick the
context changes (the watcher does it instead if that hook is not installed). The
decay factors below follow the same rule. `tools/verify_const_pools.py` runs the
real install on a mapped main.dll, checks every copy on every tick through
every change of fps, context and A/B key, and emulates all 561 instructions:
N patched ticks against one stock tick.

### Decay factors (195 instructions)

Smoothing is a per-tick multiply, and applied twice as often it decays twice as
fast, so velocities bleed off early and camera smoothing snaps. The correct
conversion is not `k/2` but

```
k' = k ** timeScale
```

which is exactly what the engine's own per-mode table at main+0x7A81B8 does: it
holds 0.86 for 30 fps and 0.9274 for 60, and 0.9274 is the square root of 0.86.
That table is one of the three places the port got a duration right; it built
it for one pair of constants and left every other decay alone. Only factors in
[0.8, 1) are taken -- a multiply that close to 1 is
pointless unless it repeats, which makes it a safe signature, while 0.5 and 0.2
are usually a one-shot "halve it on impact".

### Launch velocities (23 sites)

The jump bug at every other site that has it: an absolute vertical velocity
assigned as `timeScale * constant`, which the integrator then scales a second
time. Knockbacks, pounces and special-move launches all reached a quarter of
their height. The gravity steps look similar (`v = v - timeScale * 0.7`) but
read the field first, and the generator excludes them on exactly that basis --
getting that wrong would have broken gravity everywhere.

### The mode byte (60 float sites + 6 integer sites)

This family only matters at 120 fps, and it is the reason 120 fps was not
merely fast but wrong.

The engine does not always ask the time scale what frame rate it is running at.
Very often it tests the **mode byte** at `main+0xB6AC45`, which is `2` for the
30 fps configuration and `1` for the fast one. The patch's 120 fps mode leaves
that byte at `1`, because `1` is what selects the fast configuration at all --
so every site that reads the mode byte and picks a hard-coded 60 fps constant
keeps handing out the 60 fps value at 120 fps.

**The float half.** The port ships a pre-computed damping pool at
`main+0x7A8150`: pairs of `{k**0.5, k}` for k = 0.99, 0.98 ... 0.05 and the
matching growth factors up to 1.9, each read as `pair[mode - 1]`. It is the same
square root this patch derives for its own decay factors -- the engine did it
for itself, for every constant it uses, and then only for two frame rates. Of
the 60 pairs, 20 are actually reached; all 20 are genuinely `{sqrt(k), k}`, and
no instruction anywhere reads one of the rewritten slots as a plain scalar, so
rewriting them has no collateral effect. Six further sites select a hard-coded
`0.5` against `1.0` off the same byte -- the per-tick time step, including the
motion advance in `sub_4B9C80`, which is why Amaterasu covered ground twice as
fast as her legs moved. That `0.5` is shared `.rdata` that hundreds of unrelated
instructions read, so those six are retargeted at a private copy rather than the
constant being rewritten.

Both are corrected with the exponent the engine's own table implies,
`k ** timeScale`, which reproduces the shipped value exactly at 60 fps.

**The integer half**, which a float scan can never find, because the per-mode
table is the instruction itself:

```
    cmp   byte ptr [B6AC45], 1
    ...
    jne   skip
    add   eax, eax          <- the entire table, as one instruction
  skip:
    ret
```

and, branchless,

```
    cmp   byte ptr [B6AC45], 1
    sete  al
    inc   eax               <- eax = 1 or 2
    imul  eax, <n>
```

Both are `n * (mode == 1 ? 2 : 1)`, and at all seven sites `n` is a duration in
ticks: the four track-length getters of the 2D layout player that animates every
HUD and menu element (colour, position, rotation and scale tracks -- earlier
versions of this README called them `esp80` keyframes, but every caller is in
the layout player at main+1B2530..1B6A40), the compare that finds the current
keyframe, the span a keyframe interpolates over, and the length of a motion
blend in the player's own animation handler (`cKamikiFree +0xF50`). At 120 fps each still
doubles where it needs to quadruple, so everything they time runs at exactly
twice the speed it should.

The hard-coded `2` becomes a dword the patch holds at 2 below 120 fps, so the
patched code is bit-for-bit stock at 60 fps, at 30, and whenever the timer A/B
key has the family muted -- which is why these detours are left installed rather
than toggled in and out of the code.

`FixModeConstants` and `FixModeMultipliers`; generated by
`tools/find_mode_constants.py` and `tools/find_mode_multipliers.py`.

### The movement speed target (2 sites)

The run fix scaled the target speed, but the target is a *sum* and only one of
its two terms was ever scaled:

```
run   main+3B34FC   movss xmm1, [pl+0xB0]     <- this term
                    mulss xmm1, 1.3 or 1.1
                    movss xmm0, [pl+0xE48]    <- the run fix detours here,
                    addss xmm1, xmm2             scaling xmm2 (5.4 or 2.7)

dash  main+3B381A   movss xmm1, [pl+0xB0]     <- the same term
                    movss xmm0, [timeScale]   <- the engine scales its own
                    mulss xmm0, 6.9              base, correctly
                    mulss xmm1, 1.3 or 1.1
                    addss xmm1, xmm0
```

`pl+0xB0` is dimensionless -- it holds `1.0`, or `0x3F32B8C2` (0.698 rad, 40
degrees) -- so `[0xB0] * 1.3` is a speed contribution in per-tick units and has
to carry the time scale exactly like the base. Nothing scales it, at either
site, in stock or patched code.

The arithmetic is why this survived so long. With `[0xB0] = 1` the dash target
is `1.3 + timeScale * 6.9`:

| | 30 fps | 60 fps | 120 fps |
|---|---|---|---|
| correct target (per tick) | 8.2 | 4.10 | 2.05 |
| what the game computes | 8.2 | 4.75 | **3.025** |
| overspeed | -- | 16% | **48%** |

and on flat ground `[0xB0]` contributes nothing at all, so the measurements that
established "60 fps movement is correct" were all taken in the one case where
the bug is silent. The 120 fps log measured 3.030 per tick against the 3.025
this predicts.

Both sites are fixed by scaling `xmm1` where it is loaded, before the 1.3/1.1
multiply. The branch that chooses between 1.3 and 1.1 tests the *sign* of
`[0xB0]` and the time scale is positive, so it is unaffected.

`FixSlopeTerm`. Found by reading Ghidra's decompilation of `FUN_1803b2cf0`,
where both targets are two lines of C; in the disassembly they are forty
instructions apart in different branches of a state machine.

### Per-tick speed thresholds in the jump path (4 sites)

`pl00+0xE48` is a displacement *per tick*, so any constant compared against it
is also per tick and stands for a different real speed at every tick rate. All
of the engine's are written for 30 fps, where a full run is about 3.05 per
tick. At 120 fps the same run is 0.76 per tick, and three comparisons in the
jump path fall on the other side of their constant:

```
main+3B4149   if (v < 3.5 && slope < 0) v += slope * 8.0    // clamped at 0
main+3B41E6   if (2.0 <= v) launch = 5.4; else launch = 4.2
main+3B5466   if (v < 3.0) { v += ts*a; v *= k^ts; }
```

The first is an uphill penalty applied once at takeoff. The increment is a
per-tick velocity carrying no time scale, so at 120 fps it is four times too
large -- a slope of `-0.1` takes 0.8 off a speed of 0.76 and the clamp just
below turns that into a dead stop.

The second picks the running jump over the standing one, with its own animation
and its own launch velocity into `pl00+0xE14`. A 30 fps run clears 2.0 and a
120 fps run never does, so above 30 fps the fast variant is unreachable. This
one is visible in any test log with both modes in it, as the `want` figure:

| | 30 fps | 120 fps | ratio |
|---|---|---|---|
| measured `want` | 42.6 | 34.4 | 1.24 |
| 5.4 / 4.2 predicts | | | 1.29 |

The third gates the airborne steering block, and it is what makes a jump keep
its momentum. The block is a leaky integrator whose equilibrium is the
*steering* speed, not the run speed. At 30 fps a run launches above the gate,
the block never runs, and the launch speed survives the whole jump. At 120 fps
a run launches below it, the block runs every tick, and it drags the launch
speed down to the steering speed with a 0.22 s time constant -- so a jump out
of a dash loses most of its speed before the apex.

Each fix scales the constant rather than the field, so the comparison keeps its
exact form. `main+3B41E6` is the exception: its constant is handed to
`FUN_1804ba080` as an animation blend length a few instructions later, so
scaling it there would change the animation too. That site scales the field
into `xmm1` instead, which is dead -- both branches reach a call four
instructions on, and it is volatile across that call.

`FixAirGates`.

### A decay the finder could not see (8 sites)

`tools/find_decay_factors.py` matches the damp that reads its constant inline:

```asm
movss xmm0, [rsi+0xE48]
mulss xmm0, dword ptr [rip+K]      ; <- it sees this
movss [rsi+0xE48], xmm0
```

When a function uses the same constant more than once, the compiler hoists the
load into a callee-saved register and the damp loses its `rip` operand:

```asm
movss xmm6, dword ptr [rip+K]      ; ... hundreds of bytes earlier
mulss xmm0, xmm6                   ; <- identical arithmetic, nothing to match
```

`main+3B55C0` is one of these: `hspeed *= 0.1`, once per tick, in the jump
wind-up. The first harness run at 120 fps caught it exactly:

```
tick   ms       hspeed    state/sub
264    2206.65  1.05917   02/01
265    2214.73  0.10592   03/01   <- x0.100003
266    2223.15  0.01319
267    2231.38  0.00426
271    2264.72  0.00330
272    2273.00  0.00330   03/03   <- y finally leaves 0.500
```

`y` does not move until tick 272, so all of that happens while she is standing
on the ground. She launches with a third of a percent of her run speed. At
30 fps the same line runs a quarter as often, which is the whole difference.

All eight sites damp the one field, `pl00+0xE48`. The factor is a surviving
fraction, so it takes the exponent directly: `k^ts`, and 0.1 becomes 0.562 at
120 fps.

The load is verified and left alone, because it may feed other things. What
gets replaced is the multiply *and the store after it*, by a detour that
multiplies by a private `k^ts` slot. The register is never assumed to survive
the detour -- only to have held `k` at the moment of the multiply.

That last point is what `tools/find_hoisted_decay.py` has to prove, and the
test is local rather than whole-function. A callee-saved register is loaded
with one constant, used, then loaded with another, so asking "is it written
once in this function" rejects every real site -- the first version of the
tool found zero. What actually has to hold is:

* the **nearest preceding** definition of the register is a rodata load of a
  float strictly between 0 and 1, and
* control cannot reach the multiply without passing through that load, which
  is checked as: no branch **from outside** the interval lands inside it.

A branch that both starts and ends inside the interval is harmless, because
the only way to be executing in there at all is to have fallen through the
load. Allowing that took the count from 2 to 8.

`FixHoistDecay`, and `src/hoisted_decay.h` is generated.

### How everything in the game turns (163 call sites)

`main+2DA510` is the angular approach:

```
facing = wrap(facing + k * wrap(wrap(target) - wrap(facing)))
```

with `main+13F2E0` as the wrap to `(-PI, PI]`. `k` arrives in `xmm2` and is a
per-tick blend, so the fraction of the gap that *survives* a tick is `1 - k`,
and that is the quantity carrying the exponent:

```
k' = 1 - (1 - k)^ts          0.6 -> 0.205 at 120 fps
```

The player's ground turn passes 0.6 (`main+3A7390`), so unpatched she reaches
the target heading three to four times too quickly at 120 fps.

About half the 163 call sites pass `k` in a register rather than a constant,
so there is nothing to retarget at the call sites and the fix has to go on the
one function they all funnel through. `ts` is only ever 1, 1/2 or 1/4, so the
exponent is a chain of `sqrtss` -- none, one or two -- rather than a call to
`powf`, which matters when this runs for every actor every tick.

The transform is skipped unless `0 < k < 1`. Outside that range `(1-k)^ts` is
a NaN or a sign flip, and a caller passing `k >= 1` means "snap to the target",
which is already rate-independent.

`FixTurnRate`. It touches every actor and the camera, not only Amaterasu,
which makes it the one most worth A/B-ing with F8.

#### Not every caller passes a stock per-tick blend

The conversion is right only for a `k` in stock units, and funnelling every
caller through one hook converts all of them. `tools/gen_turn_callers.py`
slices the coefficient of each of the 163 calls back through its function's
control flow to its leaves (`docs/animation/turn_callers.csv` has every one):

* **122 pass a stock per-tick blend** -- a constant (0.05 to 0.6, or 1 for a
  snap), or a field whose writers were read and found to hold one. The hook
  is right for these.
* **37 build `k` from the engine's own per-mode table**: `g - 1`, with `g`
  from a `{g^0.5, g}` pair that `FixModeConstants` already rewrites to
  `{g^ts, g}`. The jump handler's airborne steering (`main+3B5530`) passed
  `1.1^0.25 - 1 = 0.0241` at 120 fps and the hook converted it again, to
  `0.0061`: a quarter of the stock steering, where stock wants
  `1 - 0.9^0.25 = 0.0260`. Excluding these from the conversion would not do
  either: `g^ts - 1` is the engine's approximation, and a poor one for large
  `g` (the 1.9 entry would leave 4.6 times the stock gap). So each table read
  is retargeted at a private `{fast, stock}` pair (`src/turn_callers.h`) whose
  fast slot holds the stock `g` while the hook converts -- the caller passes
  the stock coefficient and the hook converts it once -- and the real table's
  value while it does not.
* **4 pass something that is not a per-tick blend at all**: the keyframe
  interpolator's fraction between two keys (`main+4B7575`), and the motion
  blend-in's `1/n` (`main+4B7700`), which lerps the other channels with the
  same weight unconverted. Those calls go to the relocated prologue at the end
  of the stub, past the conversion.

A slice follows data, not control, so every function that holds a converted
call and reads the mode byte, the fps flag or the time scale anywhere was also
read by hand (`RATE_REVIEWED`): none picks its turn coefficient by mode. The
retargets and bypasses go in with the hook or not at all.

`tools/verify_turn_callers.py` runs the DLL's own install on a mapped
`main.dll` and emulates the result under Unicorn: from a fixed facing and
target, 1/`ts` updates at 30, 60 and 120 fps must leave the gap one stock
update leaves, for all 37 table reads, every distinct constant, the jump
handler and the ground turn end to end (from building `k` to storing the
facing), and every bypassed call must return the unconverted result.
`--break table` puts the double scaling back: the jump handler's gap after
four 120 fps updates goes from 2.160 (stock) to 2.342.

#### Verifying a stub that is emitted, not declared

`installTurnRate` writes its bytes one at a time with two `rip` displacements
and four `rel8` fixups. A wrong fixup builds fine, installs fine, logs fine,
and then crashes inside the function every actor turns with.

`tools/verify_turn_stub.py` mirrors the emitter, lays the result out at a
plausible address and disassembles it. It caught a real one on the first run:
`cmp byte [rip+d], imm8` carries an immediate *after* the displacement, so
`rip` is one byte further along than the other forms and the displacement has
to be one smaller. Unfixed, the stub reads the byte after the counter.

The lesson generalises, and it is why the check exists at all: a displacement
helper that assumes the displacement is the last field of the instruction is
wrong for every opcode with a trailing immediate.

### Relocating a displaced instruction

`installScaleDetour` rewrites a site by copying its instruction into a code
cave and jumping there. The cave is wherever `allocNear` found a free page, so
**an instruction that addresses memory relative to `rip` reads from a different
address once it moves.**

Every site patched before this was `[reg+disp32]`, which relocates unchanged,
so it never came up. The airborne acceleration site is not:

```
main+3B547C   mulss xmm0, [rip+0x7B57B4]      ; the time scale
```

Copied verbatim into the cave, that read whatever lay 8 MB past the cave
instead of the time scale, and the detour multiplied the airborne acceleration
by an arbitrary float -- close enough to zero that Amaterasu lost all
horizontal control the moment she left the ground. The fix it was meant to
apply never ran at all.

`copyDisplaced` now finds the ModRM byte past any prefixes and rewrites the
displacement when `mod=00, rm=101`. `tools/check_patch_sites.py` reports which
displaced instructions are rip-relative and fails if the fixup is ever removed.

### Passthrough: the control

Every measurement in this project has been taken against "30 fps mode", which is
**not the stock game** -- it is the patched DLL with its fixes restored and its
mode-byte writers still rewritten. If that restore is incomplete in any way then
the baseline itself is wrong, and every delta measured against it inherits the
error silently.

`Passthrough=1` forwards `DirectInput8Create`, installs the harness and the
overlay, and does nothing else: no fps ladder, no fixes, no mode pinning, and F9
says so rather than pretending to work. It is the real game measured with the
same instrument.

A passthrough run is kept in its own slot and its own file
(`okami_harness_stock.csv`), because a stock run and a patched 30 fps run are
different experiments and must never share a column. The overlay says
`OKAMI PASSTHROUGH -- STOCK GAME, NO PATCHES` so a control run cannot be
mistaken for a patched build with everything muted.

### A test you can change without rebuilding

The input script is data. Omit it and the built-in one runs; otherwise:

```
Step1=600,0,0,none,settle
Step2=1600,0,1,none,run
Step3=300,0,1,jump,jump
Step4=500,0,1,none,airborne
Step5=900,1,0,none,steer across
Step6=600,0,0,none,stop
```

`<ms>,<dirX>,<dirY>,<action>,<label>` -- durations are wall-clock, which is what
makes one script mean the same thing at every frame rate. Steps run from `Step1`
and stop at the first one missing, up to 16. A malformed step anywhere (a bad
field, an unknown action, a zero length) discards the whole custom script,
the steps before it included, and the complete built-in one runs instead, with
its own length -- and the log says so, rather than running half a test.
`tools/verify_harness_script.py` loads the script through the DLL for each of
those cases and for valid and absent scripts.

This matters because the two things most worth testing next need a different
script and nothing else: a **dash** (hold longer before jumping) and a **slope**
(the same script, run on a hill). The report already tells you whether
`pl00+0xB0` ever left zero -- that is, whether the slope terms were exercised at
all -- and the answer on flat ground is no.

Runs taken with different scripts are not comparable. The script length goes
into the record, and the report calls it out rather than lining the columns up
as though they were the same experiment.

#### A note on ini sections

`Passthrough`, `Harness`, `HarnessKey` and `HarnessStick` live in `[Harness]`,
not `[Main]`. They were briefly read from the wrong section, which failed
completely silently -- every default equalled the documented value, so the keys
looked like they worked and simply ignored whatever you set them to. All four
are now echoed into the log at startup for exactly that reason.

### Reading a harness run

Two files land in the game directory after a run:

```
okami_harness.csv            one summary line per rate -- the baseline store
okami_harness_<N>fps.csv     the full per-tick trace of the last run at <N>
```

`tools/harness_report.py` reads the traces and takes a run apart. The in-game
report answers "do these two rates move her the same distance"; this answers
*where* they stopped agreeing:

```
==== 30 fps vs 120 fps ====
  t(ms)        dist30    dist120     delta
  1800          112.8      110.6     -2.0%
  2200          149.4      146.9     -1.7%
  2600          186.1      168.8     -9.3%    <- the jump starts here
  3400          259.2      212.7    -17.9%
  TOTAL         303.5      251.1    -17.3%
  launch         5.40       4.20   <- 5.4 is the running jump, 4.2 the standing one
```

#### The run that looks perfect and is worthless

The first real session produced two runs that every number said were fine --
120.0 ticks/s, 0.10 ms standard deviation, every sub-state reached, the fast
jump variant selected, the slope terms exercised -- and both were useless,
because Amaterasu was pressed against geometry.

Nothing in the run shows it. The speed field is the *requested* velocity and a
wall does not change what the controller asks for, so `hspeed` reads a healthy
130 units/s while she covers 26 units in four and a half seconds.

The check is that `pl00+0xE48` **is** the per-tick displacement the movement
code intended. Measured against what she actually covered:

```
        ratio    what it means
free    1.00     tracking exactly
30 fps  0.10     pinned for essentially the whole run
120 fps 0.78     ran free for 1.3 s, then hit something at ~1900 ms
```

So the harness reports `moveEff`, refuses to let a blocked run be read as a
result, and says which millisecond she was first pinned at. Below 0.70 the
overlay says `HARNESS BLOCKED -- MOVE TO OPEN GROUND` and the comparison
refuses to print a delta; between 0.70 and 0.92 it notes she brushed
something.

The per-tick *speed* data from a blocked run is still good -- that is how the
`main+3B55C0` decay was found in a run whose distances were all wrong.

#### What makes a run invalid

A number is worthless if the run that produced it was not the run you thought
you were doing, so both the in-game report and the offline tool refuse to be
quiet about it:

* **she never moved** -- two such runs compare as a perfect 0% match, which
  reads as a pass. Any run under 5 units is declared invalid and discarded.
* **the rate missed its target** -- a 120 fps run that only achieved 95 is not a
  120 fps measurement. The achieved rate is computed from the samples, not
  assumed from the mode, and the overlay carries a live `120/120 Hz` readout so
  you can see it before committing to a run.
* **a stall** -- one long tick invalidates a comparison the totals will not show.
* **the target heading differed between runs** -- `main+B6B134` is the direction
  the stick is asking for, stick deflection combined with camera. The airborne
  acceleration is scaled by how well the facing matches it, so the same script
  under a different camera is a different experiment. It is sampled on the first
  tick the script deflects the stick, not on the first tick of the run: with the
  stick centred the field still holds whatever it last held.
* **no repeat run** -- two runs at the *same* rate give the noise floor, and a
  cross-rate delta smaller than that floor means nothing. The report says so
  until a repeat exists.

#### What a run did and did not cover

Every fix in this patch has a condition under which it does nothing, so the
report says what the run actually reached:

* `pl00+0xB0` stayed at 0 -> the run was entirely on flat ground and
  **FixSlopeTerm was not tested at all**. Repeat on a hill for that one.
* `pl00+0xE14` peaked at 4.2 rather than 5.4 -> she only ever got the *standing*
  jump, which above 30 fps is the `main+3B41E6` bug itself.
* sub-states visited, airborne tick count, and peak per-tick speed, so "we
  tested it and it was fine" can be checked against what the code actually saw.

The script deliberately steers across in mid-air rather than holding one
direction, because the airborne accelerate block and its `v < 3.0` gate are only
exercised with a large camera-alignment term.

### Finding every copy of a bug

The airborne acceleration bug was found with a hardware watchpoint, which can
only ever see the copy that is executing. Searching for the *shape* instead --
a multiply by the time scale whose result is added into `obj+0xE48` within ten
instructions -- finds **fourteen copies of that block in the binary**, four of
them in the player:

| site | state | form |
|---|---|---|
| `main+3B547C` | jump (`main+3B3FF0`) | `v += ts*a; v *= k^ts` (table `7A81B8`) |
| `main+3C32F9` | `main+3C2E80` | identical, same 3.0 gate, same table |
| `main+3C9BE0` | `main+3C9940` | `v += ts*a; v *= k^ts` (table `7A8160`) |
| `main+3BE265` | `main+3BDCB0` | `v = v*k^ts + ts*a` (table `7A8218`) |

The last applies its decay before the increment rather than after, which changes
nothing that matters: the equilibrium is `ts*a / (1 - k^ts)` either way, and
`1 - k^ts` is about `-ts*ln k`, so the `ts` cancels and the real speed goes as
`1/ts` exactly as it does in the measured copy. `main+3C2E80` also carries its
own copy of the `v < 3.0` gate, loading the *same constant address*
(`main+674F58`) as the jump handler -- so it is fixed as a fourth `FixAirGates`
site.

The remaining ten copies are in `main+246E60`, `main+2488B0` and `main+249A90`,
which are not player code. They are the same bug and very probably make those
actors four times too fast at 120 fps, but there is no test for them yet, so
they are reported and left alone.

#### Swimming (4 sites, 2026-10-02)

The water states 0x3B (`main+3C3C70`) and 0x3C (`main+3C43C0`, swimming) have
the same block, with k = 0.97 from table `7A8160`, but they *load* the time
scale (`movss xmmN, [timeScale]`) and multiply by the constant after, so the
search above, which looks for a multiply by it, missed them. Swimming settled
at 309 units/s at 120 fps against 98 at 30. `kSwimAccelSites` gives the four
increments (`3C401A`, `3C4048`, `3C467D`, `3C47D6`) the second factor of ts.

The speed `+0xE48` has to stay a per-tick value here, as on the ground and in
the air: the ground enters 0x3B, a jump or fall enters 0x3D, and swimming hands
its speed to the stroke 0x54 and back. A first attempt scaled the water states'
moves instead. Swimming came out at the right speed, but every one of those
switches started at 4x or a quarter of the right speed, and with k = 0.97 a
switch took about a second to settle.

#### The stick drift (3 sites, 2026-09-23)

The same steering, with the time scale missing entirely, sat in three more
player states that the search above could not see, because they store to
`+0x10E8`, not `+0xE48`. When an attack hits a wall she recoils (state 0x2B,
`main+3C20E0`, then 0x2C, `main+3C2430`). While she recoils, and in state 0x48
(`main+3C70C0`), the stick steers her each tick:
`v = v * table7A81B8[mode-1] + |stick| * 1.7/1024`, then `position += v`
along her heading. The decay is k^ts through the mode constants. The stick
term has no factor of ts at all, so with the stick held she settled at 15x
stock at 120 fps (4x at the port's own 60): the "pinball" off the walls of a
small room.

The fix (`FixStickDrift`) multiplies the stick term by
`ts * (1 - k^ts) / (1 - k)`. With v stored per tick at the current rate, that
keeps both her settled speed and her rise to it exactly stock's, and it is 1
at 30 fps. The ts^2 the airborne sites use would settle 5.6% slow here. The
search for this shape (a multiply by the 1/1024 stick constant stored to
`+0x10E8`, with no time-scale multiply) finds exactly these three.
`tools/verify_stick_drift.py` checks the installed detours, the gain in every
state, the three sites under Unicorn, and the motion against stock (within 0.7%
of stock's distance; settled speed equal).

`tools/find_tick_thresholds.py` prints all of this, along with every constant
compared against a per-tick velocity, resolved by tracking xmm definitions
rather than by proximity -- the naive version over-reports by about four to one.
It also flags which findings sit inside one of the 56 player state handlers
reachable from the dispatcher at `main+3AF020`, because those are the ones the
harness can actually exercise.

### The scripted input harness

Every measurement in this project came from playing the game and reading the
log, and the noise in that is larger than most of the effects being chased.
Three consecutive 30 fps jumps in one log launched at `3.049`, `1.793` and
`3.373` per tick -- a **1.9x spread from human variation alone** -- against bugs
that are 20-50% effects. Two of three diagnoses made against that baseline were
wrong, and one "confirmed" fix turned out to be a detour that had never executed
correctly at all.

The harness removes the player from the measurement. It writes the analog stick
(`main+B6B128/B6B129`) and the action bits (`main+B6B0A8` held,
`main+B6B0D8` edge) directly, on a fixed script measured in **milliseconds**, and
samples the player once per tick. Because the script is wall-clock, it means the
same thing at every frame rate -- which is precisely the property the patch is
trying to establish -- so two runs can be diffed directly.

```
harness: ==== 30 fps vs 120 fps ====
harness:    t(ms)  dist30    dist120    delta   height30  height120
harness:      200       0.0       0.0    +0.0%       0.0        0.0
harness:     1000      41.2      40.9    -0.7%       0.0        0.0
harness:     2200      88.3      71.0   -19.6%      31.4       26.8
harness:   TOTAL      147.6     121.2   -17.9%   <- 0% means the two rates match
```

#### Where it hooks and why there

`main+3AF020` is the player's per-tick state dispatcher: a jump table at
`main+3AF8A0` over `pl00+0xE34` that calls `main+3B2CF0` for ground movement,
`main+3B3FF0` for the jump, and so on. Its first five bytes are one relocatable
instruction with no branch target inside, and `rcx` holds the player object.

Hooking that entry is the only place an injected input is deterministic: it is
after the pad update for the tick and before anything reads the stick. An
external input tool -- AutoHotkey, a virtual pad driver, a Cheat Engine timer --
cannot get that ordering, and could not do the sampling half at all, because
only code inside the tick can sample exactly once per tick. Given the sampler
has to live here regardless, driving the input from the same place is free.

For the same reason the general-purpose options were rejected:
[libTAS](https://clementgallet.github.io/libTAS/) is Linux-only and
[Hourglass](https://tasvideos.org/EmulatorResources/Hourglass) is 32-bit and
unmaintained, so neither covers a Windows x64 title.

#### Cost control

The hook does no I/O and takes no locks -- it writes into a static array and
returns -- so a run is not perturbed by its own measurement. The report is
written afterwards from the watcher thread. A run aborts and is discarded if the
frame rate changes underneath it, because a run that spans a toggle cannot be
compared with anything.

The stub is hand-assembled into a code cave rather than written as a naked
function, so unlike the older trace hooks the harness works in the MSVC build
too.

`Harness`, `HarnessKey`, `HarnessStick`.

### Reading a test log

Every A/B key reports, and the full state is dumped on each fps change:

```
fix state (fps mode): fps=120 | movement=on jump=on timers=MUTED phase=on | mask=0 speed=x0.250 jump=x4.000
```

This exists because a session was silently invalid without it. The timer A/B key
had no log line of its own -- its only output came from the mask byte changing,
and in 30 fps mode that byte is `0` whether the fix is muted or not. Pressing the
key there flipped the mute and printed nothing at all, the three timer families
never re-armed on the way back to 120 fps, and every measurement taken afterwards
was of a 120 fps game running stock 30 fps timer semantics. Any status line with
a `MUTED=` field describes a measurement that cannot be compared with a clean one.

### How these are patched

Only the action timers need a real detour, and they get one: a stub that tests
the tick parity and either runs the displaced count or skips it.

Everything else is patched in place. The float phase steps, the decay factors
and the interface oscillators are all the plain rip-relative form, so only the
4-byte displacement is rewritten, to point at a private copy the patch keeps
scaled. Constants are shared -- one address holds the 1.0 that hundreds of
instructions read -- but retargeting a single instruction cannot disturb any
other reader, and switching a fix off just writes the stock value back into the
private copy. The rate gates and the doubly-compensated windows are smaller
still: one immediate byte and two bytes of `nop` respectively.

`tools/check_patch_sites.py` checks all 1435 together: every `orig` byte string
is still what the game ships, no two patched ranges touch, so no detour can
land inside another patch's instruction, and none of the 9341 destinations of
the game's 903 switch tables lands part-way through a relocated one. Fourteen
destinations land exactly *on* a patched site, which is fine -- the jump enters
the stub at its first byte.

What is still wrong at 60 fps
-----------------------------

A whole-program inventory of what still animates per tick -- the effect engine
(every flame, spark and glow), per-object texture scrolling, the HUD fade, the
loading screen, the scene transitions, and the port's own compensations that
stop at 60 fps -- is in [docs/animation/README.md](animation/README.md),
with every candidate site in `docs/animation/sites.csv`. It also records that
the stock game ticks at 60, not 30, inside the options, memory-card and
pause-menu screens, which the table below does not yet take into account.

| System | Behaviour | Notes |
|--------|-----------|-------|
| **Class-specific countdowns** | still run at double speed | **the largest identified gap.** 156 sites use the same `dec`/`cmp`/`jg` countdown, but on a field of their own class rather than one of the five shared character fields -- `cCockInkGauge+0x7C`, `cTitle+0x1B`, `cOptionSoundSetting+0x94`, `et0f+0x1138` and so on. They are deliberately not patched: they are spread over roughly eighty classes and a hundred-odd offsets with no shared structure to reason from, nothing to measure any of them against, and 42 of them are shorter than the five bytes a detour needs. The character-object timers were safe to sweep because they are one field of one base class with a measurable ground truth; these are eighty separate guesses |
| One-shot float nudges | unchanged by design | 285 sites step a field by 10, 20, 40 or 100 with no limit check; they look like event handlers, not per-tick phases, so they are left alone. 56 more step by 1.0 or less with no limit test either way, and 50 step by more than 1.0 *with* a limit test -- the ink gauge's slide-in is one of those, at 62 units a tick |
| Aggressive damping (`k` < 0.8) | unchanged by design | 76 sites; a factor of 0.5 or 0.2 a tick is more likely a one-shot "halve it on impact" than smoothing |
| 15 register-form action timers | unchanged | their decrement and store are not adjacent, so there is no room to relocate them |
| 4 frame-counter gates | unchanged | they load the counter into a register and then reuse that register, so widening the mask is not provably side-effect free |
| `objScroll`'s two layers | unchanged | it desynchronises them by bumping the global frame counter by one, which a counter sampled once per frame cannot reproduce |
| Per-object rates (`field += obj->speed`) | not investigated | the port's 137 time-scale multiplies are meant to cover these; a blanket sweep would include position integration and is too dangerous to attempt by pattern |

Three things that sound like they should be bugs were checked and are not:

- **Per-tick exponential growth.** 18 sites multiply a field by a factor between
  1 and 2, which would compound twice as fast at 60 fps -- but nine of them are
  `+0xF54`, the animation rate, and the rest are `+0xE10`/`+0xE18` velocity
  components. A factor of 1.3 applied every tick would run away inside a second,
  so these are one-shot boosts, not per-tick growth.
- **Integer angle accumulators.** None exist. Every rotation in this engine is a
  float, so it is already covered by the phase step family.
- **Time-scale abuse.** The time scale at main+0xB6AC38 is written by
  `flower_tick` and by nothing else in the image, so no cutscene, brush mode or
  slow-motion effect manipulates it behind the patch's back. It is also only
  ever multiplied -- never divided by, never compared against a literal -- which
  is what makes 0.25 safe at 120 fps.

The patch ships the tools used to find the movement bug (see
"Diagnostics") plus experimental per-group gating (`FixMenus`, `FixHud`,
`FixEffects`), all off by default: half-rating the effect system was
measured to slow the game down, and gating anything that also draws can make
it flicker. The same method that fixed movement applies here, one subsystem
at a time.

### Engine structure notes (build 6990973)

- `flower_tick` (exported) runs one frame: Steam callbacks, the frame
  configuration, the game's update-message callback (stored at
  main+0xB6C570/+0xB6C578 by the exported
  `flower_set_update_message_function`), render packet update, then the
  task manager step, pad update and system events.
- `cTaskManager::run` (main+0x456530) steps every task once per tick through
  `cTaskManager::step(entry)` (main+0x456600). Entries are 0x70 bytes; the
  task object is at +0x18 and is a `hdlr::Handler` wrapping the task's
  entry function at +0x10; each task is an OS thread woken for one frame.
  The patch detours `step` to log each distinct task function and to
  optionally skip listed ones on odd ticks (`HalfRateTasks`).
- Only seven long-lived tasks exist in play: boot (fn main+0x436180),
  kernel (main+0x4B52C0, main+0x437360), title/loading (main+0x492B40,
  main+0x5FE8C0), HUD (main+0x1C1DB0, references `cCockBase`) and the main
  game control task (main+0x531260, a coroutine yielding through
  main+0x4567C0). Opening the pause menu or the Celestial Brush creates no
  new task; both run inside the main game task, so gating a whole task
  does not isolate them.
- The player is class `pl00`; its setup method stores the instance in
  main+0xB6B2D0. Its transform is at `[pl00+0xA8]` with x/y/z at +0/+4/+8
  (the `status:` probe reads it); state bytes at +0xE34/+0xE35; the movement
  sub-state at +0xE36 (1 jog, 3 turn, 5 run, 7 skid, 9 dash); horizontal
  speed per tick at +0xE48; vertical velocity at +0xE54 (correctly
  time-scaled by the engine); the dash charge counter at +0x1174; the
  animation playback rate at +0xF54. The movement handlers are at
  main+0x3B3183 (jog), main+0x3B34C8 (run) and main+0x3B381A (dash), and
  their speed targets are the subject of the movement fix above. Enemy
  classes are `em00`..`em60`, objects derive from `cObjBase` (transform
  pointer likewise at +0xA8).
- Per-mode constant tables exist: main+0x7A81B8 is indexed by the frame-rate
  mode byte and holds pairs of per-tick decay factors where the 60 fps entry
  is the square root of the 30 fps one (0.9274 against 0.86). Finding more
  of these is a good way to spot what the port did and did not convert.
- Menu screens are global instances built by static initializers
  (main+0x12CFC0 ff.): the brush HUD window `cCockFudeWnd` at
  main+0xB1CC20, the brush screen `cSubScrFude` at main+0xB1EBA0, further
  `cSubScrBase` screens at main+0xB1E100, +0xB1F240, +0xB1F510,
  +0xB200A0. Their per-frame update is dispatched from inside the main
  game task; locating that dispatch (and the effect system `espSys`) is the
  next step toward real-time menus and brush at 60 fps.

Turning the PS2 display mode off is unrelated to game speed: the game code
consults `IsPs2DispMode` for UI/framing offsets only.

Usage
-----

1. Copy `DINPUT8.dll` into the game folder (`<Steam>\steamapps\common\Okami\`,
   next to `okami.exe`). A settings file is optional: `okami_hackfix.ini`
   (the player's keys, `release/okami_hackfix.ini`), or the development-era
   `okami.ini` (every key, this folder's), read when `okami_hackfix.ini` is
   absent.
2. Start the game from Steam. It boots at `DefaultFps` (120 by default) with
   every fix applied, and a notice at the top left shows the rate.
3. **F9** switches between variable delta-time and stock 30 fps, with a notice
   and a beep each press. With `VariableDt=0` it cycles 30 -> 60 -> 120 -> 30
   (120 only where `checkFpsImms` passes). The choice is saved as `DefaultFps`
   in `okami_hackfix.ini` (created if absent), never in `okami.ini`.
4. With `Developer=1` (the default when the file is `okami.ini`) the A/B keys,
   the harness (F3), the brush and enemy watches and the 5 s `status:` lines
   are on, as before; `Overlay=1` shows the current state, the live walking
   speed and the height of the last jump on screen.

   | Key | Switches |
   |-----|----------|
   | **F9** | variable delta-time / stock 30 fps (30 / 60 / 120 with `VariableDt=0`) |
   | **F8** | the movement fixes (speed and animation rate) |
   | **F7** | the jump and launch velocity fixes |
   | **F6** | the duration fixes: action timers, effect rates, interface pulse, input windows |
   | **F5** | the float phase step and decay fixes |
   | **F10** | the experimental interface gating (off by default) |
5. `okami_hackfix.log` next to the game records which settings file was
   read, what the patch resolved and installed, and each toggle.

To uninstall, delete `DINPUT8.dll`, the ini and `okami_hackfix.log`. The
player's package is built by `tools/make_release.py` (`release/README.txt`).

Why `DINPUT8.dll`? `flower_kernel.dll` imports `DirectInput8Create` by
name, so a proxy DLL placed in the game folder is loaded by the system
loader and forwards to the real `%SystemRoot%\System32\dinput8.dll` while
applying the runtime patches from a watcher thread. Same technique as the
DGS (The Great Ace Attorney) high-FPS patch this project is modeled on.

Configuration (`okami_hackfix.ini` or `okami.ini`, section `[Main]`)
--------------------------------------------------------------------

`okami_hackfix.ini` is read when present, else `okami.ini`; without either
the defaults apply with `Developer=0`.

| Key | Default | Meaning |
|-----|---------|---------|
| `Developer` | `0` (`1` in `okami.ini`) | The development features' defaults: the A/B keys F4..F8 and F10, the harness and F3, `BrushWatch`, `EnemyWatch`, `StatusInterval=5`. Each key below still overrides. |
| `VariableDt` | `1` | Variable delta-time: each frame's steps follow the real time it took, so the game keeps its speed at any rate from 30 fps up (see "Variable delta-time (VariableDt)"). `Fps120` has no effect with it. `0` = the fixed 30, 60 and 120 modes. |
| `TargetFps` | `-1` | The frame rate limit with `VariableDt=1`. `-1` follows `DefaultFps` (120 when that is 30), `0` = uncapped, `30` to `1000` = that rate. |
| `DefaultFps` | `120` | Rate the game starts at: `30` (stock), `60` or `120`. With `VariableDt=1`, `60` and `120` start variable delta-time and are its limit while `TargetFps=-1`. With `VariableDt=0` they are the fixed modes (60 where 120 is not offered). F9 saves it in `okami_hackfix.ini`. The repository's `okami.ini` sets `60`. |
| `ToggleKey` | `F9` | Hotkey that changes the frame rate. With `VariableDt=1` it switches between variable delta-time and stock 30 fps; with `0` it cycles 30 / 60 / 120. Key names: `F1`..`F24`, a letter/digit, `Home`, `End`, `Insert`, `Delete`, `Pause`, `ScrollLock`, `Numpad0`..`Numpad9`, a hex virtual-key code (`0x78`), or `None` to disable. |
| `RequireFocus` | `1` | Only react to the hotkey while the game window is in the foreground. |
| `Beep` | `1` | System beep on each switch. |
| `SyncInterval` | `0` | DXGI present sync interval in 60 fps mode. `0` presents immediately and the patch paces frames itself (recommended, ideal with G-Sync / FreeSync). `1` waits for vblank; only useful on a fixed 60 Hz display in borderless or windowed mode to avoid tearing. |
| `FixEngineLimiter` | `1` | At 60 and 120 the patch alone paces: the engine's own limiter goes half again above the rate and the patch waits just before Present (see "The engine's own frame limiter"). `0` keeps the engine's limiter at the rate and the patch's wait after Present, as 1.0.0 to 1.0.4 did. |
| `FixWorkerSpin` | `1` | Two of the engine's worker threads sleep 1 ms between their checks for work, as its other workers do, instead of spinning a CPU core each for the whole session (see "Two worker threads that spin"). `0` leaves them as shipped. |
| `FixDeviceScan` | `1` | The engine's check for controllers plugged in or out, five times a second, is answered from a list of DirectInput's devices, listed again when Windows reports a device change and every 5 s, instead of a full listing each time (see "The engine's device scan"). `0` leaves it as shipped. |
| `SkipIntro` | `1` | Skip the CAPCOM, HEXA DRIVE and CRIWARE logos at the boot, about 16 s, through the title's own skip (see "The intro logos"). `0` keeps them. |
| `FastLoading` | `1` | At 60 and 120, an area change's loading screen (a save's load is one) and the boot's run the game's frames as fast as they can be made and show one a slot, so they last as long as the loading takes: 0.3 to 1.1 s at 120 instead of 1.5 to 3.2 s (see "Loading screens"). `0` keeps them at the frame rate. |
| `NativeResolution` | `1` | On a primary display larger than 4K, the game's highest resolution (3840x2160 as shipped) becomes the display's largest 16:9 size, so the game renders at it, and the Display Settings label says so (see "The top resolution"). `0` keeps the table as shipped. |
| `FixWakePriority` | `1` | After a second of pacing, the game's frame thread is registered with Windows' multimedia scheduler (MMCSS) as "Games", as frame limiters do, so the pacer's timed waits wake on time more often (see "The pacer's late wakes"). Skipped when another tool (ReLimiter, say) already did it. `0` leaves the thread at its own priority. |
| `FixRunSpeed` | `1` | Correct the jog, run and dash speeds in 60 fps mode (see "Movement at 60 fps"). |
| `FixAnimRate` | `1` | Keep the jog, run and dash animation playback rates at their 30 fps values. |
| `SpeedToggleKey` | `F8` | Hotkey that switches the two fixes above off and on, for A/B comparison. |
| `FixJumpHeight` | `1` | Make jumps and the wall jump reach their 30 fps height in 60 fps mode (see "Jump height at 60 fps"). |
| `JumpToggleKey` | `F7` | Hotkey that switches the jump fix off and on. Separate from `SpeedToggleKey` so a movement test cannot change the jump by accident. |
| `FixActionTimers` | `1` | Make character action durations last the same real time at 60 fps (682 sites, register and memory form; see "Durations at 60 fps"). |
| `FixInputWindows` | `1` | Undo the ten input windows that are compensated twice, once from the fps byte and again by the duration shift. |
| `FixFrameGates` | `1` | Make repeating effects -- footstep dust, sparks, ripples, aura pulses -- appear at their 30 fps rate (33 sites). |
| `FixFramePhases` | `1` | Slow the interface oscillators to real time: option screens, the save screen, pickups and the enemy marker (22 sites). |
| `TimerToggleKey` | `F6` | Hotkey that A/Bs the four fixes above together. |
| `FixPhaseSteps` | `1` | Halve per-tick float steps: effect lifetimes, fades, scrolls, oscillator phases (366 instructions). |
| `FixDecay` | `1` | Raise per-tick damping factors to the time scale instead of applying them twice as often (195 instructions). |
| `PhaseToggleKey` | `F5` | Hotkey that A/Bs the two fixes above. |
| `FixLaunchVelocity` | `1` | Undo the double-scaled vertical launch velocities for knockbacks and special moves (23 sites). |
| `FixCameraFollow` | `1` | The player camera's follow, height, distance, yaw and pitch ease at their 30 fps pace, with `VariableDt=1` and at the fixed 60 and 120. Follows the mode constants and `SpeedToggleKey`. |
| `FixSoundPan` | `1` | Positioned mono sound effects are panned by the game's own curve for their angle (see "Sound fixes and optional upgrades"). `0` = as shipped, here and in the two rows below. |
| `FixSoundPitch` | `1` | A sound effect has its pitch from its first sample. |
| `FixBgmFades` | `1` | Layered music fades take their shipped time at any frame rate. |
| `SincResampler` | `0` | `1` = resample sounds with a 16-tap windowed sinc instead of linear interpolation. |
| `AudioBufferMs` | `0` | The sound output buffer in milliseconds, `30` to `200`. `0` = as shipped (67). Read at the start. |
| `CustomMusic` | `1` | Stream the music, and the gallery's copies of it, from `data_pc\bgm\hq00.afs2` when that file exists. Nothing changes without it. `0` = always the game's own. Read at the start. |
| `PlayerContactShadow` | `1` | The player's ground shadow shrinks by up to 10% during a jump. This and the visual rows below are read at the start; `0` = as shipped. |
| `AdaptiveBrushCurves` | `1` | Smoother bends in the visible brush stroke. Recognition keeps the original. |
| `DenserGrass` | `1` | A smaller companion beside each visible grass tuft or cluster. |
| `PainterlyWater` | `1` | Moving brush strokes on selected water in 29 areas. Needs the system D3DCompiler_47. |
| `SwimRipples` | `1` | A slightly wider wash behind the player while swimming. |
| `WindGusts` | `1` | Gusts that cross the land and lean trees, bushes, grass and flowers. |
| `WindStrength` | `100` | How far they lean, in percent, `0` to `200`. |
| `SmoothShores` | `1` | Rounded edges on the painted waves along rivers, lakes and beaches. |
| `DriftingPetals` | `1` | Cherry petals or leaves in seven more areas, once they are restored. |
| `SceneryAtScreenEdges` | `1` | Vegetation loads farther out toward the corners of the view. Only with `DrawDistance=0` and `PopInRoom=1`. |
| `Fps120` | `0` | Move the engine's frame ladder to its next rung: timeScale 0.25, duration shift 2, fps 120, and the frame limiter's cap from 60 to 120 (180 with `FixEngineLimiter`). Measured working; see "What is still wrong" for the headroom and frame-generation caveats. Needs a display that can run at 120 and nothing capping or synthesising frames. |
| `Overlay` | `0` | Draw a status line over the game: mode, movement and jump fix state, live walking speed, height of the last jump, active gate set. |
| `StatusInterval` | `5` | Seconds between `status:` lines in the log (`0` = off). Each line includes the player position, path length per second and peak speed with the player state byte. |
| `SpeedLog` | `0` | Log every 100 ms player sample: speed, movement sub-state, dash charge and animation rate. |
| `Fixes` | `1` | Master switch for the experimental interface gating below. |
| `FixToggleKey` | `F10` | Hotkey toggling `Fixes` in-game (same key names as `ToggleKey`). |
| `FixMenus`, `FixHud`, `FixEffects` | `0` | Step the sub-screen, HUD or effect classes every other tick in 60 fps mode. Experimental: gating something that draws can make it flicker, and `FixEffects` was measured to slow the game down. |
| `HalfRateTasks` | (empty) | Game tasks stepped every other tick while fixes are active in 60 fps mode, as comma-separated prefixes of the names logged as `task: ...`. |
| `JumpTrace` | `0` | Log every 10 ms sample of a jump's climb (height, vertical velocity, physics flags). Noisy; for working on the jump. |
| `Probes`, `ExtraGates`, `GateSets`, `GateSetNames`, `SetKey`, `MarkKey`, `GateTrace`, `WatchBytes` | (empty / off) | Diagnostics, see below. |
| `ProxyDll` | (empty) | Forward DirectInput to another `dinput8` proxy instead of the system DLL, so this patch can coexist with mods that also ship a `DINPUT8.dll` (rename theirs and point at it here). |
| `DrawDistance` | `1` | Placed objects' draw, fade and update distance times this, 1 (as shipped) to 6; 0 = auto, fogged objects out to the fog's end. The spawners follow it. See "Draw distance". |
| `DrawDistanceMax` | `32767` | Auto's ceiling in view-depth units, 1000 to 32767. |
| `PopInRoom` | `1` | While `DrawDistance` is not 1, each area loads with room for the scenery and items it brings out. The engine's default heap is 128 MB instead of 64, whatever `DrawDistance` is. Read at the start. `0` = as shipped. |
| `DrawDistanceKey` | `None` | Hotkey cycling `DrawDistance` 1 -> 6 -> auto -> 1 in game, saved like F9's rate (same key names as `ToggleKey`). With a key the code goes in even at `DrawDistance=1`. |

An existing `okami.ini` in the game folder is never overwritten by
`tools/deploy.py`.

Diagnostics
-----------

The movement bug was found by measuring the running game, not by reading
code alone, and the instrumentation that did it ships with the patch. All of
it is off by default and costs nothing when unused.

- **Player probe.** Every `status:` line carries the player's position, path
  length per second and peak speed. `SpeedLog=1` adds a line per 100 ms
  sample with the movement sub-state, the dash charge counter and the
  animation rate, which is what produced the speed tables above.
- **Jump probe.** The watcher samples the player at 100 Hz and measures every
  jump as the rise from the sample where the vertical velocity turns positive
  to the one where it turns negative, which also captures a wall jump landing
  part-way through a fall. Each one is logged as a `jump:` line with the rise,
  the launch velocity implied by it, the player state and whether the fix was
  active, and the last rise is shown on the overlay. `JumpTrace=1` adds a line
  per 10 ms sample of the climb, with the height, the vertical velocity and the
  physics flags; collapsing those samples to one per tick is what exposed the
  float window, since it shows the per-tick gravity directly.
- **Probes.** `Probes=cs:<rva>` patches one `call rel32` site to count how
  often that call runs; `Probes=fn:<rva>:<len>[:<fixup>/...]` detours a whole
  function the same way (`len` is the number of prologue bytes to relocate,
  each `fixup` the byte offset of a rip-relative or rel32 field inside them).
  Counts appear in the log as `gates:` lines. This is how the per-frame
  dispatcher at main+0x4BA500 was mapped subsystem by subsystem.
- **Gate sets.** `GateSets` takes `|`-separated groups of probe names to run
  at half rate, `GateSetNames` labels them, and `SetKey` cycles through them
  in-game. With `Overlay=1` naming the active set, several hypotheses can be
  compared in a single play session.
- **Marks.** `MarkKey` writes a labelled snapshot of every probe counter to
  the log, so a session can be split into phases (walking, menu, brush)
  without guessing from timestamps.
- **Watches.** `WatchBytes=<rva>,<rva>` appends those bytes of `main.dll` to
  each status line, for watching game state flags change.
- **Caller traces.** `GateTrace=N` logs the return-address chain for the
  first N calls of each probe, which identifies who drives a subsystem.

`tools/` holds the offline counterparts (pefile + capstone): RTTI vtable and
class dumping, cross-references, disassembly by range and import/export
summaries.

Seven of them are generators. Each one scans `main.dll` for one bug shape and
writes a table into `src/`, so every patched site is reproducible from the game
binary rather than hand-collected, and the whole set can be rebuilt against
another build of the game:

    tools/find_action_timers.py      the register-form action countdowns
    tools/find_memory_timers.py      the memory-form encoding of the same
    tools/find_lea_timers.py         the lea-form encoding of the same
    tools/find_frame_gates.py        effect rate gates on the frame counter
    tools/find_frame_phases.py       interface oscillators on the frame counter
    tools/find_phase_steps.py        float per-tick steps with a limit check
    tools/find_decay_factors.py      per-tick damping multiplies
    tools/find_launch_velocities.py  double-scaled vertical launches

`tools/check_patch_sites.py` validates all seven together: that every `orig`
byte string still matches the shipped binary, that no two patched ranges
overlap, and -- the one a generator cannot see on its own -- that none of the
9341 destinations of the game's 903 image-base-relative switch tables lands
part-way through a relocated instruction. Run it after regenerating anything.

How the 30 fps lock works (reverse-engineered)
----------------------------------------------

- The game boots with its "PS2 display mode" flag enabled, which drives the
  whole presentation pipeline at 30 fps.
- Every frame, `flower_tick` (exported from main.dll) writes the engine's
  frame configuration: `fps = 30`, `timeScale = 1.0` unless the mode byte
  next to it equals `1`, in which case it writes `fps = 60`,
  `timeScale = 0.5` (the engine's native 60 fps mode, also used by menus).
- The game host loop only drains `flower_tick()`, and the render packet
  update inside it presents the swap chain (`SwapChain::swap` in
  flower_kernel.dll, `IDXGISwapChain::Present` on the pointer stored in a
  flower_kernel global). The present cadence *is* the game step rate. On a
  fixed 60 Hz display in exclusive fullscreen the swap chain targets a 30 Hz
  mode so each synchronous present blocks 33.3 ms; in PS2 display mode the
  engine paces to 30 steps/s regardless of display mode.

Implementing 60 fps
-------------------

The patch applies five coordinated fixes at runtime (in memory only):

1. **Disable PS2 display mode** - calls the engine's own exported
   `SetPs2DispMode(false)` once the engine DLLs are loaded.

2. **Pin the engine's 60 fps configuration byte to 1.** The address of the
   byte is read out of `flower_tick`'s own code (its
   `cmp byte ptr [mode], 1`). The game's system-state machine rewrites the
   byte to 2 (30 fps semantics) throughout gameplay, so the patch scans
   main.dll's code for every `mov byte ptr [mode], 2` whose target is that
   byte (11 sites on build 6990973) and rewrites their immediate to 1, so
   the engine's own writers emit the 60 fps configuration. The watcher
   thread also re-asserts the byte as a safety net.

3. **Decouple the game step rate from the swap chain's present** - hook
   `IDXGISwapChain::Present` (vtable slot 8 of the object stored in the
   flower_kernel global, located by parsing `SwapChain::swap`). The shim
   waits on a drift-free grid at the rate (60 or 120 Hz) using a
   high-resolution waitable timer with a short final spin, and presents with
   `SyncInterval` (default 0, no vblank wait), so frames go out every 16.667
   or 8.333 ms to within tens of microseconds. The wait comes just before
   the game's Present while the engine's own limiter is kept out of the way
   (`FixEngineLimiter`, the default; see "The engine's own frame limiter"),
   and after it otherwise. The timer is asked to wake a
   margin early, the 99th percentile of its measured lateness over the last
   128 waits plus 0.15 ms, from 0.5 to 2 ms, and the spin covers the rest.
   A frame that misses its slot is never held: late by up to a quarter of a
   period (0.5 ms at least) it starts at once and the grid stays, so small
   overruns cost no game time; later than that the grid restarts from that
   moment. A slot more than two periods ahead (a stale grid) restarts it too,
   so no wait is longer than two periods. These are ReLimiter's rules
   (`docs/FRAME_PACING.md` and `src/wake_guard.cpp` there, MIT). Overlays
   and drivers wrap the swap chain in proxy objects
   (ReShade, NVIDIA `NvPresent64.dll`), so the patch keeps a table of every
   vtable it has hooked with its original `Present`, and a per-thread
   re-entrancy guard makes sure a game frame that passes through several
   hooked layers is paced exactly once. Resolution changes and swap chain
   recreation are handled by re-checking the hook every 50 ms.

   Two rules since 2026-11-28, when the game showed only a white window
   with ReLimiter 4.1 installed (every build until then). The game hands
   that global to `CreateSwapChain` itself, so while ReShade's add-ons set
   up (0.17 s with ReLimiter) it holds the native swap chain, and the patch
   hooked DXGI's own class vtable then. ReLimiter 4.1 copies a native swap
   chain's class vtable as it stands, puts its own thunks in `Present` and
   `Present1`, and calls the `Present` the copy was made from: the patch's,
   with the object on the copy, which no hook named, so the call failed and
   nothing was shown. Now a vtable not hooked before is hooked only once the
   global has held the same object for 0.5 s (so only ReShade's proxy is
   hooked), and a vtable the patch did not hook resolves to the hooked one
   whose other `IDXGISwapChain` methods it shares (12 of the 17 at least), a
   copy, and goes on to that one's original. With the hook off (30 fps) such
   a call is forwarded untouched. `tools/verify_present_chain.py` plays it
   through on a fake swap chain (`--break copy` reproduces the failure).

4. **Set the config refresh rate to 60** via the engine's own exported
   `SystemConfig::SetRefleshRate(60)`.

5. **Convert the player movement code the port left in 30 fps units** -
   a detour on the run handler's target speed, scaled parameters for the
   jog handler, and three detours keeping the animation playback rates at
   their 30 fps values. See "Movement at 60 fps"; every site is verified
   against its expected bytes before it is written, and everything is
   restored when switching back to 30 fps.

Together these make the game run at 60 steps/s with the engine's correct
60 fps frame configuration, with movement at real speed while animation and
input run twice as smoothly.

The engine's own frame limiter
------------------------------

The engine has a frame limiter of its own, and it runs right before Present.
`GXPacket::update` calls two callbacks each frame (handed to it at
`4B64F0`): `4B57F0` clears the limiter's no-wait flag (`main+B6C4E0`; nothing
sets it), and `4B52B0` jumps to `4B6BF0` with the limiter at `main+B6C4B8`
and the frame-skip setting. The cap `mov r8d, 60` (`4B6BFD`), divided by
that setting when it is above 1, becomes a period (`OSFPSToTicks`). The
limiter spins on `OSGetTick`, yielding only with more than 16 ms to go,
until that long has passed since it last returned, then takes now as its
start. So it limits the shortest frame rather than keeping a grid, and its
spin is the frame's last work before the game calls Present.

- **At F9's 30** that is the game's pacing (60 / 2), and the patch's Present
  hook is out.
- **1.0.0 to 1.0.4** raised the cap to the rate at 60 and 120 while the patch
  paced as well, after Present, so two limiters ran at one rate with an
  arbitrary phase between them. The engine's spin took whatever time the
  patch's grid left and kept a core busy. The patch found most frames late
  within its tolerance and seldom waited: thousands a minute in the
  `pacing:` line. The presents were even only because the engine's spin,
  last before Present, paced them, and the game's part of the frame read 4
  or 8 ms by the window whatever the load.
- **With `FixEngineLimiter`** (the default), while the patch's hook is in, the
  cap goes half again above the rate (90, 180). The patch waits in the shim
  just before the game's Present, so each frame goes out at its slot as it
  did with the engine's spin, and the wait sits where that spin did. The
  engine's period (11.1, 5.56 ms) is shorter than the shortest frame the
  patch's grid can start, which is the slot less the tolerance it keeps a
  late frame within (12.5, 6.25 ms), so the engine's spin never waits. A cap
  a quarter above the rate would give 6.67 ms at 120 and still wait after
  such a frame. With the hook out, the cap is the rate again within one
  watcher pass. Moving the cap alone, with the patch's wait still after
  Present, made the presents wander by the game's own time: 13% of the
  gaps were more than 0.5 ms off at 120.
- **Measured** on the development PC (2026-11-27, Kamiki, 8 s windows, the two
  settings alternated, with ReLimiter and without):
  - The presents are as even as before: 8.3/8.4/8.4 ms (p1/p50/p99) at 120
    and 16.7 at 60, with at most 0.1% of the gaps more than 0.5 ms off.
  - The game's part of the frame is 0.6 to 0.7 ms, against 1.3 to 6.6 ms
    with the engine's spin.
  - The process uses 1 to 6 ms less CPU a frame at 120 and 0.5 to 2 at 60.
  - A minute at 120 shows no frames late within the tolerance and no grid
    restarts in the `pacing:` line.
- **Checks** (`tools/verify_engine_limiter.py`, with `--break loose`, both in
  the suite):
  - The callbacks, the limiter's code (the cap, the divider, the
    `OSFPSToTicks` call, the flag test, the yield, the start store) and the
    cap's bytes decode as described.
  - The DLL's choice of cap is right in all 32 states (rate, fix, the scene
    control's `limiter stock`, the hook).
  - The margin holds at 60 and 120.

Two worker threads that spin
----------------------------

flower_kernel's `OSYieldThread` takes microseconds and sleeps `us / 1000`
ms: it jumps to `Sleep`. Two of main.dll's worker loops yield 10 us between
their polls, which is `Sleep(0)`. That returns at once whenever no other
thread waits for the core, so each loop spins a full core from the boot to
the exit: in play, in the menus and paused, at every rate, stock or patched.

- **The request slots' thread** (`main+1B0040`, started at `1AF9EF`) walks
  16 request slots, works through the filled ones, copies their buffers
  back, and yields (`1B0158`).
- **The package parser's thread** (`main+1417A0`, started at `14094A`)
  takes a semaphore, parses a posted resource package if there is one
  (chunks tagged DDS, EMD, EFF, PAC, SCP and so on), gives the semaphore
  back, and yields (`141A30`). The semaphore's two calls and `Sleep(0)` put
  half its time in the kernel.
- **The fix.** The engine's other worker loops yield 1000 us, a real
  `Sleep(1)` (the save data thread's, `142A73` and `151D1D`), and
  `FixWorkerSpin` (the default) gives these two the same. With the patch's
  `timeBeginPeriod(1)` a pass then takes 1 to 2 ms, so a job waits that
  long at most to be picked up. The game's other short yields (four of
  1 us, and the engine limiter's of 0) only wait while something is
  pending, and none of them spins in play.
- **Measured** on the development PC (2026-11-27, a per-thread profile of
  the game in play at 120 in Kamiki; Windows' Balanced power plan):
  - The process used 2.22 cores of CPU, 1.96 of them these two threads.
    With the fix it uses 0.26 to 0.42 cores, by the spot. A frame costs 2.8
    to 3.1 ms of CPU instead of 19.4 to 20.6. At F9's 30 the process uses
    1.14 cores instead of 3.08 (the rest is mostly the engine's own limiter
    spinning, the shipped 30 fps pacing).
  - The game's part of the frame (0.64 to 0.70 ms) and the gaps between
    presents (8.4/8.4/8.4 ms at p1/p50/p99) are the same.
  - Without ReLimiter, the pacer's timer woke past its margin about four
    times as often with these threads asleep. 0.2% of the waits ended more
    than 0.5 ms past their slot, against 0.05% with them spinning (90 s of
    each, alternated), and each such wait puts one present late and the
    next early. With ReLimiter, which registers the frame thread with
    MMCSS, the rate was 0.07 to 0.09% either way. No frame ran over its
    slot, so the game never waits for these threads. `FixWakePriority`
    registers the frame thread the same way, which brings it to 0.06 to
    0.07% (see
    "The pacer's late wakes").
  - Area loads between Kamiki and Shinshu Field, both ways and alternated
    with the stock yield, took the same time within a frame or two: 1.5 to
    1.6 s one way, 2.4 s the other. Neither thread does much in an area
    load; the main thread loads.
  - The boot's loading screen (2.5 s) and a save's load (3.2 s) took as
    long as in eight sessions before the fix (2.3 to 2.6 s and 3.1 to
    3.2 s).
- **What is left** in that scene (0.26 to 0.42 cores):
  - The engine's controller thread lists every DirectInput device five
    times a second, 12 to 17% of a core; `FixDeviceScan` takes that to
    0.4% (see "The engine's device scan").
  - The main thread (3 to 21% by the spot), a worker that runs each frame,
    and the patch's own watcher (1 to 3%).
- **Checks** (`tools/verify_worker_spin.py`, with `--break short`, both in
  the suite):
  - `OSYieldThread`'s code and arithmetic: 10 us is `Sleep(0)`, 1000 is
    `Sleep(1)`.
  - The two threads' starts and loops.
  - Every `OSYieldThread` call in main.dll and its argument.
  - The source's sites and values, and that no other patched range touches
    the two sites.
- The scene control's `workers stock|sleep` switches the yields live.

The engine's device scan
------------------------

flower_kernel's `ControllerManager` starts a thread (its loop at
`flower_kernel+27FE0`) that asks DirectInput for every attached device five
times a second: `IDirectInput8W::EnumDevices` for every class with
`DIEDFL_ATTACHEDONLY`, then `OSYieldThread(200000)`. That is how a
controller plugged in or out mid-game is noticed. Each listing walks the
system's HID devices (SetupAPI and CfgMgr calls, and a handle and requests
to each), through the Steam overlay's and ReShade's hooks. On the
development PC, where DirectInput lists 23 devices, that is about 29 ms of
CPU a listing, 12 to 17% of a core for the whole session. Quitting waits
for this thread, so a longer sleep would delay the quit by as much.

- **The fix.** flower_kernel takes `DirectInput8Create` from this DLL, so
  with `FixDeviceScan` (the default) the `IDirectInput8W` it gets is a
  wrapper. Every method goes to DirectInput's object except `EnumDevices`.
  That answers from the last real listing of the same class and flags
  while the listing is current: begun more than 2 s after the last device
  change Windows reported, and less than 5 s ago. The changes come from
  `CM_Register_Notification`: any device interface arriving or leaving.
  - In the 2 s after a change, while DirectInput's own view settles, every
    scan lists afresh, as shipped. So a controller plugged in is still
    seen within the engine's 200 ms.
  - Without the notification (it failed to register), a listing holds 1 s.
  - The engine's callback gets DirectInput's records in DirectInput's
    order, and `DIENUM_STOP` ends the replay.
- **Measured** (2026-11-27, at 120 in Kamiki): the controller thread uses
  0.4% of a core instead of 12.3%. In the first minute, 274 scans were
  answered with 11 listings. The menus and movement, through DirectInput's
  keyboard, work as before. Plugging a controller in and out was not tried
  on the development PC.
- **Checks** (`tools/verify_device_scan.py`, with `--break changes`, both
  in the suite):
  - flower_kernel's scan loop, the quit's wait for it, and its import of
    `DirectInput8Create` from `DINPUT8.dll`.
  - The wrapper's IID and its eleven methods in `IDirectInput8W`'s order.
  - The rule, on a fake DirectInput over 22 timed cases against a model of
    it: listings kept and dropped, a device added, `DIENUM_STOP`, a failed
    listing, no notification, `devscan stock`, and the wrapper's
    references.
- `FixDeviceScan=0` (and Passthrough) hands the game DirectInput's own
  object. The scene control's `devscan stock|cached` switches live, and
  `devscan` alone gives the scans, the listings and the changes so far.

The pacer's late wakes
----------------------

The pacer's wait sleeps on a high-resolution timer until a margin before
the slot, then spins the rest (see "Implementing 60 fps"). The margin is
learned: the 99th percentile of the last 128 wakes' lateness, plus
0.15 ms. A timer that fires later than the margin still delays the frame.
Such a wait puts one present late and the next early, and these waits are
nearly all of the gaps more than 0.5 ms off in the `frame work:` line. That
line now counts them, with the timer's lateness percentiles.

Measured on the development PC (2026-11-27, at 120 in Kamiki, 30 s
windows, three of each, alternated):

| Setup | Waits more than 0.5 ms past their slot |
|---|---|
| ReLimiter installed (it registers the frame thread with MMCSS), any setting below | 0.07 to 0.09% |
| No ReLimiter, frame thread at normal priority | 0.18 to 0.23% |
| No ReLimiter, frame thread registered with MMCSS as "Games" | 0.06 to 0.07% |
| No ReLimiter, normal priority, the two worker loops spinning as shipped | 0.05% |

- The timer is usually 0.28 ms late (the median), 0.6 to 0.7 ms at the
  99th percentile, and 1 to 1.4 ms at the 99.9th. Its latest wakes were
  2 to 4.7 ms late in every setup, so no margin short of a few ms (a spin
  that long each frame) would cover them.
- These made no difference with ReLimiter:
  - sleeping in two stages, so the wake that times the frame starts from
    a core already awake;
  - a margin from the 99.9th percentile of 1024 wakes, which costs
    0.6 ms more CPU a frame;
  - the frame thread opted out of power throttling ("High QoS");
  - `FixDeviceScan` on or off.
- **The fix** (`FixWakePriority`, the default): after a second of pacing,
  the patch registers the frame thread with MMCSS (Windows' multimedia
  class scheduler) as "Games", which runs it at a raised priority, as
  ReLimiter does for the thread that presents.
  - It skips this when the thread already runs above normal priority
    (another tool's registration: ReLimiter's comes with its first
    Present). The log says which.
  - The registration holds for the session, F9's 30 included, as
    ReLimiter's does.
  - The scene control's `mmcss on|off` puts the patch's own registration
    in or out, live.

The intro logos
---------------

After the boot's loading screen the game shows three logos (CAPCOM, HEXA
DRIVE, CRIWARE) before the story scroll: about 16 s of each launch. A
button cuts the logo on screen short, but each needs its own press.

- **The title** is a static object, `cTitle` at `main+B74400`. Its state
  machine (`main+600FF0`) dispatches on its byte `+14`, and the step within
  a state is `+15`. The first time in a session, `main+5FF830` starts it
  in state 0 (`main+601270`, the logos) and sets bit 27 of `main+B6ACC4`,
  so a return to the title later goes to the story instead.
- **State 0's first test** is bit 15 of the flags at `main+B6ACC8`. When
  it is set, state 0 clears it and goes to state 2, what the last logo step
  hands over to, before any logo is drawn. Nothing in `main.dll` sets that
  bit, and every write to the word is a one-bit `lock cmpxchg`, so a bit
  set early stays until state 0 takes it.
- **The fix** (`SkipIntro`, the default): the patch sets the bit at its
  install, a few seconds before the title starts. The install checks the
  title's code first. If the title is already past its first step (an
  install that came late), it leaves the bit alone, since a skip mid-logo
  would leave that logo's sprite on screen.
- **Measured** (2026-11-27): the story scroll began 5.4 s after the patch
  was ready, instead of 23.5 s. The title, a save's load (3.2 s, as
  before) and play went on as usual.
- **Checks** (`tools/verify_skip_intro.py`, with `--break bit14`, both in
  the suite): the dispatcher and its table, state 0's test and its skip
  against the last logo step, the first entry's bit 27, every write to the
  flags word (none sets bit 15), and the install's constants and byte
  checks.

Loading screens
---------------

An area change, and a save's load, shows the parchment loading screen:
the NOW LOADING seal pulsing at the right, paw prints walking in from the
left. The boot's first screen is the same object in another state.

- **The screen** is `cCockLoading` at `main+B1D480`. It runs as a task of
  its own (`main+437360`): each frame its update (vtable slot 3) and draw
  (slot 4), then a wait of one frame (`4567C0`), until two bytes are set:
  open (`main+B31980`, by `437030`, which also clears done) and done
  (`main+B31981`, by `437110`, which the area loader calls once it has
  finished). Every other write to them clears them.
- **The load is counted in frames.** The loader does a step a frame and
  polls between them, so it takes about as many frames at any rate: Kamiki
  to Shinshu Field 187 frames (1.5 s at 120, 2.4 s at 60), back 285 (2.4 s,
  4.1 s), a save's load 381 (3.2 s); about 4 s and 7.5 s at 30. There is no
  minimum time, except with the loading screen's game on (bit 18 of
  `main+B217C4`, a menu setting): then a button draws flowers or keeps time
  with the paws, every 60 presses give a reward (five at most), and the
  screen stays up 480 of U's ticks.
- **Fast loading** (`FastLoading`, the default) runs those frames as fast
  as they can be made while an area change's screen is open and not done,
  at 60 and 120 and never with the screen's game on. The area change is
  bit 15 of `main+B6B2AC`, set by the change's setup (`4896DE`) and cleared
  by the area loader once it is done (`494A3E`). The file manager's own
  NOW LOADING screen (opened at `1AF6DD` and `1AFB9F`) only opens with that
  bit clear, so a stall of the file manager in play never runs fast. The
  boot's screen is bit 4 of `main+B6B2B0`: the boot load (`4B52C0`) sets it
  (`4B52ED`) just before it opens the screen, and the screen's close and its
  task's exit clear it; nothing else sets it. Meanwhile:
  - the pacer does not wait, and the engine's limiter goes to 1000;
  - one frame a slot is shown. The others return from Present without
    presenting, so no vsync, ReLimiter or driver limiter further down holds
    them back (the first try, with every frame presented, ran at
    ReLimiter's 152: 1.2 s instead of 1.5);
  - the screen's own update runs once a slot, on the slots' cadence, so
    its seal, its fade and its paws step as at the rate; the frames between
    draw it as it is. The paws count once per 10 stock ticks, on a single
    tick of the frame clock, which an update once a slot would only meet by
    chance, so during fast loading the update hook keeps their count on a
    clock at the rate (`fastPawsNext`), in the screen's states with paws (0
    and 1; the boot's, 4, has none).
- **Measured** (2026-11-27, at 120): Kamiki to Shinshu 1.5 s -> 0.3 s (268
  frames at about 950 a second, 34 shown), back 2.4 s -> 0.4 s, a save's
  load 3.2 s -> 0.6 s, the boot's screen 2.3 to 2.5 s -> 0.9 to 1.1 s (730
  to 930 frames, 93 to 115 shown; it loads the game's core data, and some of
  its frames wait on the disk), the paws a step every 0.33 s throughout. The fades
  before and after are as they were. Through the load nothing moves, as at
  the frame rate:
  Amaterasu is placed at the entrance and waits there, the day clock stands
  still, and both go on with the fade-in. The faster load polls more often
  (268 frames instead of 187), in frames where nothing but the loader runs.
- **The paws** (a fix): their step is paced twice, by `frame_clocks.h`
  (the read at `4003E0` gets H(10,0), 0 only on a stock tick's first tick)
  and by `world_anims.h`'s count at `40059A` (taken on the ticks with
  `fc & (n - 1) == 0`). S's stock ticks began where its last rebase fell,
  so the two met only when that was a multiple of n: at 120 the paws walked
  in about one session of four, and 63 of the screens in the archived test
  sessions never showed a step. S's stock ticks now begin where the counter
  is 0 mod n (`scaledCounter`), the ticks F1's gates and the frame gates
  count theirs on.
- **Checks** (`tools/verify_fast_load.py`, in the suite with `--break bit14`
  and `--break phase`): the task's loop and exit, every write to the open
  and done bytes, every write to the area change's bit and the file
  manager's test of it, every write to the boot's bit, the screen's game
  bit, the paws' read, step and wrap, the source's constants and byte
  checks, and the DLL's self-test: the install, `fastLoadFrame` over all 512
  combinations of what it tests,
  the once-a-slot cadence, and the paw clock against the screen's own step
  at the rate through the real `frameClockStep` (2000 starts at 120 and 60,
  a rebase on every phase). `tools/verify_frame_clocks.py` checks that S
  and U step where the counter is 0 mod their rate, and
  `tools/verify_loading_watch.py` steps the paws where `40059A` does.

The top resolution
------------------

The game renders its 3D scene at one of ten sizes and stretches it to the
back buffer, which in borderless and fullscreen is the display's own size.
The largest is 3840x2160, so on a larger display the scene is 4K.

- **The table** is ten `hx::Size {w, h}` at `main+7E7020`, built by
  main.dll's static initializer `12BBE0`: 640x480, 800x600, 1024x768,
  1280x720, 1360x768, 1366x768, 1600x900, 1920x1080, 2560x1440 and
  3840x2160. `okami_cnf.ini`'s `WindowSize` is the index.
- **Applying one**: `WindowControl::setResolution` (`164710`) takes the
  largest entry that fits the display (`1639A0`, from index 9 down; in a
  window `163B10`, the virtual desktop less 32 pixels) and creates the
  render targets at it (`resizeRenderBuffers`, `164360`; the aspect resets
  of `RespectControl` do the same). `requestResolution` (`1642C0`) stores
  `+28` = the index and `+20` = 1, and `WindowControl::update` applies it on
  the game's thread; the object is the static at `main+7E6B70`.
- **The fix** (`NativeResolution`, the default): when the primary display's
  largest 16:9 size is larger than 3840x2160, the install puts it at index 9
  before the game first applies a resolution (it runs first of all), or
  asks the game to apply index 9 again if it already has. The other nine
  stay. The game reads the entry every time, so changing the resolution in
  the menu and back works as before.
- **The label**: the Display Settings show message `0x2C9` + the index
  (`15C890`), fixed text such as "3840 x 2160px". A message is 16-bit glyph
  codes (the digits `000D` + d, the space `0000`, x `0048`, p `0040`), then
  the control code `A301` and the end code `8001`, looked up by `1C8A80`
  on the object at `[main+79BEF8]`. The game rewrites its own refresh
  rate's message (`0x2DA`) in place the same way. The patch learns each
  character's glyph from the ten shipped labels (each must always get the
  same one) and writes "W x Hpx" over `0x2D2`, from the watcher, whenever
  it finds the shipped text there.
- **Measured** (2026-11-27, a 5120x2880 desktop): the scene renders at
  5120x2880 from the first frame (`render resolution:` in the log, `render`
  in the scene control's `state`); the label reads "5120 x 2880px"; one step
  left gives 2560x1440 and back gives 5120x2880 again. The title, the story
  scroll, the menus, play and the Celestial Brush's paper look right. The
  game's part of the frame is 0.68 ms and Present 0.04 ms at 120, with no
  frame over the slot.
- **The effects at 5K** (2026-11-28): the game's effect buffers are full,
  half and quarter of the render size (`GXPacket::createRenderTarget`,
  flower_kernel+C540; the two fixed 256x256 targets, 9 and 10, are CPU
  read-back scratch). The same views were shot at 5120x2880, 1920x1080 and
  1280x720 seconds apart, the size switched live through WindowControl's
  request, and compared box-filtered to 1280 wide, where even 720p has the
  detail. Nothing changes with the render size except the finest detail:
  the ink outlines cover the same share of the picture at all three (36 to
  39% of a house, 15 to 16% of a tree), the cave walls' soft focus and the
  distant hills' haze match at every scale but the finest, the brush's
  paper has the same grain (sharper at 5K), a frozen brush frame differs by
  0.2 to 0.35 of 255 above the finest scale (two 5K shots: 0.00), and the
  light outside the mirror's glowing disk matches from 30 to 80 px (within
  20 px the lower sizes are 1 to 2% brighter, their softer edge).
- **Limits**: in a window on such a display index 9 no longer fits, so the
  largest there is 2560x1440 (4K before); 3840x2160 is no longer offered on
  it; displays up to 4K are untouched. The game itself offers nothing
  between the table's sizes, and nothing above the display.
- **Checks** (`tools/verify_native_resolution.py`, in the suite with
  `--break table` and `--break label`): the initializer's ten sizes, every
  reference into the table (24, all accounted for), the pickers' start at
  index 9, the request and its handling in `update`, the singleton, the
  label's message ids and the lookup, `resizeRenderBuffers`'s 16-bit sizes,
  the source's constants, and the DLL's self-test: the 16:9 size for 15
  displays, the install for a 4K and a 5K display with the window control
  not yet built, being built and built (its guard as MSVC's thread-safe
  statics have it: 0, -1, then an epoch counting up from INT_MIN, so
  negative), and the label written over message data built as
  the game's (its control codes kept, the other labels untouched, nothing
  written when a label is not "W x Hpx").

Texture filtering
-----------------

Already 16x. `AFMode` 0 to 4 in `okami_cnf.ini` is 1x to 16x:
`PCGraphicsSettings::Update` (`163520`) sets the device's allowed count to
`1 << AFMode`, and flower_kernel's per-texture sampler setup (its call of
`getAllowedAnisotropyRage` at `flower_kernel+30E30`) asks for anisotropic
filtering at that ratio, except for textures whose description asks for
another filter. The default, 4, is 16x; nothing to add.

Hotkey toggle (F9)
------------------

With `VariableDt=1`, **F9** switches live between variable delta-time and
stock 30 fps. The rest of this section is about the fixed modes
(`VariableDt=0`), where it cycles 30 -> 60 -> 120 fps (120 is the `Fps120`
rung below, offered only where `checkFpsImms` passes). The two engine modes:

| Mode  | Engine config          | Step rate | Behavior |
|-------|------------------------|-----------|----------|
| 60 fps | fps=60, timeScale=0.5 (mode byte pinned to 1), PS2 disp off | 16.667 ms (paced by the patch) | evenly paced 60 Hz, movement at real time, interface faster than stock |
| 30 fps | fps=30, timeScale=1.0 (mode byte 2), PS2 disp on | stock present cadence | stock game, untouched |

Switching to 30 fps restores every hooked `Present` slot to its original
implementation, restores the mode-writer immediates from 1 back to 2 and
re-asserts mode=2, and re-enables PS2 display mode. Switching back to 60 fps
re-applies all four fixes. The switch takes effect on the next frame; a beep
plays and the choice is logged.

The key is polled with `GetAsyncKeyState` (edge-triggered on the physical
key state) from the patch's own thread, so it works with any input method;
by default it only fires while the game window is in the foreground.

Draw distance
-------------

`DrawDistance` (1 = as shipped, up to 6; 0 = auto) draws placed objects
farther: the grass tufts, bushes, signs, rocks and the rest of the scenery,
and objects in general. The stage's own geometry is not affected. It is an
option, not a speed fix, and applies at every rate, F9's 30 included.

- **What decides it.** A placed model (`cModel` and all 780 classes under
  it) is drawn while its view depth (`3E5F50`, the camera-space depth of its
  position) is at most its own limit `+D72`, and it fades out over the last
  `+D74` of that (`20C620`, vtable slot 1 of every one of them). The limits
  are set per class: 1000 by default, 600 to 5000 for most others, 20000 for
  the bosses, some from data. The patch multiplies the limit by k at the
  eight places that read it to cull, fade, register and update an object,
  and to show the Mermaid Spring's effect (`kDrawDistanceSites`). The other
  ten readers stay as shipped: three copies of a parent's limit into a child
  (scaling them would square k), a floor of 2000, the fade width's setup,
  and five activity ranges. One of those, `ut90`'s at `227A45`, was scaled
  in 1.0.0 to 1.0.4: its near/far state only starts, switches and kills its
  effect `0x2A8` (`1989F0` spawns an effect, `198670` kills effects by tag).
  The eighth site, `gtfe`'s (the Mermaid Spring) at `2FE54C`, spawns the
  spring's effect (`2/0x75`) only while the player is within the limit, on
  the ground plane, and kills it past it, so a farther-drawn spring would
  show without its effect; it scales with the rest. The 304 classes with a
  cull of their own in slot 5 reach `cObjBase`'s (`20F1D0`) from it, or
  never cull by distance at all (`cModel`'s own `20D030`, `ut9a`'s
  `22A300`, `et00`'s `2E1620`), so the eight cover every placed model's
  distance.
- **Auto** (`DrawDistance=0`). The fog is opaque at its end: `Mesh_SetupFog`
  (`3E3A90`) gives the vertex shader f = saturate((end - w) / (end - start))
  and the pixel shaders blend lerp(fog colour, colour, f). So a fogged
  object can be drawn out to the fog's end with nothing to pop: its limit
  becomes max(+D72, min(fog end + its fade width +D74, `DrawDistanceMax`)),
  and its fade lands past the end, where it is already the fog's colour.
  The stubs read the fog live (the two floats above, and `main+B6ACC4`, whose
  bit 3 turns the fog off, through `20BC15`), so time of day, areas and
  event fog apply at once. An object keeps its stock limit when the fog is
  off or garbage (its end not above its start, not in 1..10^7), when its
  +D7E picks an override fog, when a part it draws (+D48, next at +5F8) has
  a part flag (+70) of 1, 17, 18, 21 or 28 (no fog, another fog set), when
  it draws no part, or when it has more than 64 parts: drawn without the
  area's fog it would show sharp at the fog's end. A part with flag bit 0 is
  not drawn at all (the part draws `20BBF0`, `20C220`, `20C4A0`, `20C520`,
  `3E3E90` and `3E4030` return on it, `20C5D0`'s loop skips it), so its
  other flags don't count. Until 2026-12-11 a hidden part kept the whole
  object off auto: Kamiki's leafy trees (`vt17`, 25 of them, limits 1400,
  1600 and 3000, fade width 150) hide the cut end of the trunk this way
  (part flags `0x1080` and `0x1081`). `36FD70` hides part 1 and `36FFB0`
  reveals it during the break reaction. These trees faded at their stock
  limits well inside the fog while everything around them was drawn to it.
  Others the same: `et44`, `gt12`, `ut94`, Amaterasu's `wp20`/`wp30`. Limits
  of 0 or below stay as they are.
- **What still limits it.** The camera's far plane is 60000 (`48326D`),
  well past 5000 x 6. The fog is set per area (start `main+B699C0`, end
  `+B699C4`, the floats `3E3CD3`/`3E3CDB` load into the fog constants), and
  the game already skips multi-part models past the fog's end (`20C869`), so
  the fog is the real ceiling. The view depth the culls compare is a 16-bit
  word, so a scaled limit past 32767 (a boss's 20000 at x2) means never
  culled by distance: the 16-bit stubs clamp it at 32767 and the 32-bit ones
  never see a depth that large. Past 32767 the depth wraps in the stock game
  too.
- **The spawners** (`src/pop_in_runtime.h`). Drawing farther shows nothing
  that does not exist, and four spawners bring objects out at fixed radii
  around the player (`playerPos3`). They follow the mode:

  | Spawner | Site | As shipped (in / out) | x k | Auto |
  |---|---|---|---|---|
  | Scenery and props (TRE records, `210F20`; +D72 = 200 r) | `210F45`..`210F60` | 200 r + 100 / + 200 | 200 r k + 100 / + 200 | at least R_auto / R_auto + 100 |
  | Items and their hiding places (`49D600`, `49D980`; +D72 = 1000) | `49D677`, `49D9F7` | 20 r / 20 r + 100 | at least 1000 k + 100 | at least R_auto + 100 |
  | Map pieces of the field areas (`376400`) | `376493`, `376486` | 2000 / 2100 | 2000 k / 2100 k | max(2000, min(fog end + 1000, max + 2000)) / + 100 |
  | Villagers' stand-ins (`cHumanAlt`, `313170`) | `3131F0` | +68 (1600) | +68 x k | at least R_auto |

  R_auto = min(fog end + 150, `DrawDistanceMax`), where a fogged object is
  drawn to. No radius drops below the shipped one, and at k = 1 every stub
  computes what the game does, bit for bit. The stand-in is patched where
  `NpcEntry_WantsStandIn` reads its radius (`3131F0`), not where
  `NpcEntry_Init` stores it, since the store runs at area setup, before the
  fog is known.
- **Vegetation at screen edges** (`SceneryAtScreenEdges=1`, experimental).
  Fog compares depth along the camera axis. A tree near a corner can be
  inside the fog end while outside the player's spherical spawn range.
  With automatic distance, valid fog, a symmetric perspective projection
  and verified enlarged area budgets, TRE types `0Bxx` use a wider floor.
  Let `k = min(1.25, sqrt(1 + 1/P00² + 1/P11²))` for view 0 at `9CEE00`.
  The spawn floor reaches `min(DrawDistanceMax, k × fog end + 150)` and
  the keep floor adds 100. The room guard counts the same candidates
  before capping either radius. The allowance applies in all directions
  and cannot account for a detached camera. More plants can consume
  object space and change the timing of initialization and interactions.
- **The room guard.** Every object lives in the world vector (`9C6C18`)
  and one typed list (`9C6DA8` for the map pieces, `9C6DB0` for the rest),
  both sized at area setup from the area's `RHT` row and never grown;
  `ObjList_HasRoom` (`359D60`) refuses a spawn once either is full. The
  scenery spawner retries, but other spawners write through what they get
  back (`ObjScroll_CreateFromRecord`, `37E570`, through its object and the
  part `PartHeap_Alloc` returns), so extra scenery must not take the room
  the game's own spawns count on. Each watcher tick (10 ms) the patch counts,
  for both lists, the live objects that are not scenery records, the records
  the game keeps anyway, and the extra candidates by distance, and caps the
  scenery's spawn radius at R_fit: the largest radius at which the records
  within it, the other live objects and a reserve of max(64, capacity / 4)
  still fit. The part heap (`9CED38`, free count `9CED3C`) is a third budget,
  in parts (the most any live scenery object has, per spawn), after the map
  pieces still to stream (at most 16; the most any field area streams is 10).
  A joint heap (`9C1F08`/`9C1F0C`) below its reserve stops the extension.
  The object heap (`g_ObjHeap`, `9C6A90`, its size at +130) is a fourth
  budget, in bytes: the live typed objects' blocks (the factory's size of
  each one's type, +E6C), each record's own and a reserve of max(256 KB,
  size / 4). When the room (below) enlarged the area, the reserves are
  taken from the stock row's capacities, since the game's own spawns need
  no more than they did.
  Objects already out keep a second cap from half the reserve, so a radius
  that shrinks does not kill what it just spawned. The items' floor is on
  only when all the items it adds fit, first; the map pieces' radii only
  while the part heap holds every piece still to come. The pieces' own list
  always holds them all: in every field area each `RHT` row's type-0 count
  is at least the area's `SCR` records (the closest, `rf0a`, 269 of 270).
  The watcher reads the lists and the spawner's tables only while an area
  runs: `GameMain_Task` (`492B40`) in state 4 (`GameFrame_Run`; its state
  byte `main+B661D0`) and bit 31 of `main+B6ACC4` set (the task loops while
  it is; the game quits when it clears), and each table and item record
  inside `g_AreaHeap`'s region (`+20`, size `+130`; zero once destroyed).
  At an area's teardown and at quit the game releases what they point to,
  and at quit `Mem_DestroyHeaps` (`1BE200`) frees the heaps' memory itself:
  until 2026-12-11 the watcher read a freed table there, three faults at
  quit, caught and logged as `EXCEPTION` (`DINPUT8.dll+521AA` in 79f22441).
  A table outside `g_AreaHeap` gives one `pop-in: area ...: spawner table
  N is not in the area heap` line and the shipped radii there.
  During a spawn `21104B` sets the record state to 2 before `2114F5` stores
  the object. The low word of the old pointer can still hold a retry
  delay. The watcher reads the model's part count at `+D75` within the
  object heap and checks the factory type at `+E88` and the record again.
  An unpublished or mismatched object counts as pending. This avoids
  chasing part links while the game is recycling them.
- **The room** (`PopInRoom`, on by default). `Area_CreateObjLists`
  (`494C50`) sizes the lists, the object heap and the joint and part heaps
  once per area from the area's `RHT` row (the row `g_AreaVariant` picks;
  +0 the type-0 count, +2 the typed count, +4 the object heap / 8, +8, +C
  and +10 the encounter, NPC and item heaps on `g_AreaHeap`, +14 the effect
  heap / 2, +18 joints, +1A parts, both x1.5 in `0201` and `0F0A`). The
  stock rows leave little past what the shipped radii bring out: Kamiki's
  had room for about 30 of the 118 records auto wanted out. A hook at
  `494C7F`, where the row's address is formed (`mov edi, ebx; shl rdi, 5;
  add rdi, rax`), hands the game a copy when the draw distance is not 1 as
  the area loads: typed + 1 for each record of the area's four `TRE` tables
  (ids 1 to FFFE, as `ObjSpawner_Update` takes them) and 2 for each `ITS`
  slot of the area's `.bin` (an item and its hiding place; at most 0x80);
  the object heap + each record's block (the factory's size for its type,
  `ObjFactory_Create` `3599D0`: the registry at `7A17B0`, the A, C and F
  families) and 0x1238 for each item object; joints and parts + 4 for each
  record and 2 for each item object (the scenery measured 2 to 3 parts a
  spawn). The item heap (+10, on `g_AreaHeap`) doubles, by 16 MB at most,
  when the area has item slots: the items' models live there, and with all
  of them out at once Kamiki's used 3.4 of its 5 MB (the area with the
  most slots for its heap, `rf02`, has 119 in 4.4 MB). The type-0 count,
  the encounter and NPC heaps, the effect heap and the table id stay. The
  function reads the row only through `rdi`
  after the hook, at those ten fields, and the stub keeps every other
  register and the flags as they were.
- **Why it is safe.** The lists, the object heap, the joint and part heaps,
  the map pieces' heap and the effect heap all come from flower_kernel's
  default heap, a fixed region (64 MB as shipped, 128 MB with the room on:
  see *The kernel pool*) that never
  grows, and `ObjVec_Create`, `JointHeap_Create` and `PartHeap_Create` write
  through what they get without a check. At area setup it holds about 440
  bytes (five blocks, measured right before `494C50`): the teardown
  (`GameMain_StateAreaTeardown`, state 5) frees the last area's budgets,
  and the joint and part heaps free their old block before they make the
  new one. The stock game's largest row (`rd05`) takes 48.2 MB of 64, so
  whatever else an area puts there fits in the 15.8 MB that leaves. An
  enlarged row is held to the heap's size less 24 MB (40 MB of the stock
  64, 104 of 128) and to the largest free block less 24 MB, both on an
  upper bound of its eleven blocks (sizes, 0x28-byte headers and alignment:
  6 228 880 bytes for Kamiki's stock row, measured 6 228 592), so every
  enlarged area leaves the default heap at least 8 MB more than `rd05` does
  in 64 MB. A room that does not fit shrinks in sixteenths; a row past
  the limit stays as shipped. With the heap as measured, every area's rows
  are enlarged in full; the largest then takes 15.3 MB (`r104`), Kamiki 5.9
  -> 9.3 MB. The item heap grows only while `g_AreaHeap` (256 MB, about
  45 MB used in Kamiki and Shinshu) has a free block that holds the
  encounter, NPC and item heaps with 64 MB to spare; the encounter and NPC
  heaps are not touched (with everything out in Kamiki they used 1.0 of 8
  and 0.8 of 18 MB), nor is the map pieces' list: the census above holds
  for every row.
- **The kernel pool.** flower_kernel makes the default heap in
  `fk_KernelInitialize` (`fk+125E0`): `cHeap::createHeap(g_KernelDefaultHeap
  11B130, 0x4000000, NULL, 2)`, reserved and committed at once in one
  `VirtualAlloc` region (`ReserveRegion`, `fk+3FFC0`). Only flower_kernel's
  DllMain runs it, on `DLL_PROCESS_ATTACH` (it is not exported); okami.exe
  delay-loads flower_kernel, which imports this DLL (`DirectInput8Create`)
  in its import table, so the loader runs our DllMain first. With
  `PopInRoom=1` (read there, so the pool is set for the session; Passthrough
  keeps it stock) the patch checks the 45 bytes of the site and writes
  `0x8000000` over the size (`fk+12609`) before flower_kernel's own code
  runs: in our DllMain when flower_kernel is already mapped (it is whenever
  we load as its import), else from the loader's notification when it maps
  it. A site that differs is refused and logged. The heap keeps its size in
  a 32-bit field (`+0x130`) and each block's in another; 128 MB keeps them
  far from 2^31, and `main.dll` only allocates from the heap and never reads
  its size (`MemSystemInitialize`, `main+1BE2B0`, makes its own heaps
  apart from it: the menu heap of `0x4000000`, `g_AreaHeap` 256 MB, the
  decrypt heap 128 MB, the movie heap 96 MB). The room's limits then never
  bind: every area fits in full at 64 MB already, with room to spare at
  128.
- **The other buffers** that fill with the objects out, surveyed: the
  render packet pool (2048 a frame, not checked; models carry packets of
  their own, the pool takes blob shadows, effects and text), the vertex
  buffer pool (13 312, checked: it hands out nothing when full), the two
  effect pools (1024 and 256, return nothing when full), the buckets' ordering
  tables (linked, no limit), the collision list (`AKT`, linked, 0x88 per
  object from the object heap, so the room covers it), the resource
  manager's 40 request slots (when all are busy it runs the queue until
  one frees) and the brush's 64-entry list (`Brush_CollectType300Objs`, no
  caller). Measured with everything out (Kamiki, Shinshu Field, the room
  on): at most 332 packets, 1 468 vertex buffers, 469 and 66 effects.
  None has a limit the extra scenery comes near, and no fixed array grows
  with an area's record count.
- **In game.** `DrawDistanceKey` cycles 1 -> 2 -> ... -> 6 -> auto -> 1
  with a notice, and saves it as `DrawDistance` (0 for auto). The stubs read
  the factor and the auto switch at every use, so the draw distance changes
  from the next frame and the spawners' radii from the watcher's next tick;
  at 1 they compute what the game does for every limit from 0 to 32767
  (et08's load stub, the one that caps at 32767, would differ for a negative
  limit; every limit the code sets as a constant is positive). With a key
  the code goes in even at `DrawDistance=1`.
- **What it shows and costs.** A `fog:` line per area gives the fog's start
  and end and how far a limit of 1000 and 5000 reach at the factor in force
  (under auto: how far a fogged object's limit reaches). A `pop-in:` line
  per area and once a minute while the mode is not 1 gives the lists, the
  heaps and the radii (see "What the log tells you").
  A `frame work:` line a minute while the patch paces gives each frame's
  work against its slot (below); a factor change ends the window, so each
  factor gets lines of its own.
- **Checks** (`tools/verify_draw_distance.py`; `--break factor`, `--break
  fog`, `--break auto`, `--break hidden` (the reference lets a hidden part's
  flags count) and `--break draw` (it expects a function that tests no part
  flag to skip one) must fail, all in the suite): a census of every
  reader of `+D72` in `.text` (21: the 8, the 10 kept and 3 `cVec` calls on
  another class's `+D70`), no way into a site past its first byte, the DLL's
  own install with each stub and its auto tail decoded, the flags dead after
  each load stub, every site under Unicorn against the original at k = 1..6
  (1 152 runs) and under auto with fake objects (hidden parts among them:
  one, one with a no-fog flag, all) and fogs (2 160 runs), the fog's two
  loads, its `end - start`, the game's own compare at `20C869` and the
  fog-off flags' load at `20BC15`, and that each part draw named above
  returns (or moves to the next part) on bit 0 calling nothing but the
  stack-cookie check. `tools/verify_pop_in.py`
  (`--break flags`, `order`, `rfit` and `census` must fail, all in the
  suite): the spawners' sites and constants, no way into them, xmm0 dead
  after the scenery site, the addresses the guard reads, the DLL's install
  with each stub decoded, every stub under Unicorn against the original
  (stock slots bit for bit the game), the census of the field areas' `RHT`
  rows against their `SCR` records, and the guard on 600 cases against a
  Python port (`--break heap`: the port forgets the object heap). The
  snapshot (`--break gate`: the reference reads the lists while quitting):
  `GameMain_Task`'s state byte, its six states, state 4 `GameFrame_Run`,
  the bit-31 loop, `Mem_DestroyHeaps` destroying `g_AreaHeap`, then
  `OkamiPopInSnapshotTest` runs the snapshot on a made-up image with what it
  must not read unreadable: running it counts; quitting, at a teardown,
  loading, with the heap destroyed, a table outside or past `g_AreaHeap`
  it reads nothing; an item outside is skipped; the heap's memory freed with
  its fields set faults while running (the old fault) and is not read once
  quitting. For the
  room (`--break room`: the port leaves out the item slots; `--break
  limit`: it ignores the largest free block): the site's bytes and no way
  into it, the row read only through `rdi` at its ten fields, the 1.5 in
  `0201`/`0F0A`, the factory's sizes and registry, the `TRE` and `ITS`
  readers, the budgets' heap calls (the joint and part heaps free first),
  flower_kernel's `getNeedSize` run under Unicorn for the node sizes, the
  stub decoded and run 200 times with a stand-in callee that spoils every
  volatile register and the flags (all as the game's but `rdi`, the call on
  an aligned stack), then `OkamiPopInRoomTest` sizes every `RHT` row of
  every area with each of its `.bin` files at five heaps (64 and 128 MB, as
  measured and at random; 2 205 cases) against a Python port, holding each
  to the heap's size less 24 MB, the largest block less 24 MB and its
  fields' ranges, every area in full at either size, and the item heap
  within its `g_AreaHeap` bound (`--break items`: the port ignores it;
  `--break pool`: the port takes the heap as 64 MB whatever its size).
  `tools/verify_kernel_pool.py` checks the pool's site (the bytes, the
  decode through the `createHeap` call and `MemDefaultHeapPtr`, no
  relocations), that only flower_kernel's DllMain runs it and the import
  order that puts our DllMain first, the heap's 32-bit size and its one
  region, then loads the real flower_kernel with the built DLL as its
  import in a process of its own and reads the heap it makes: 128 MB as
  its import and when loaded before it, 64 MB with `PopInRoom=0`, and a
  changed site refused (`--break site`, `--break stock` must fail).
  `tools/check_defaults.py` keeps
  `PopInRoom` on and the pool decided after the ini is read (`--break room`,
  `--break pool` must fail).

Variable delta-time (VariableDt)
--------------------------------

`VariableDt=1`, the default since 2.0.0, gives each frame the share of a
stock tick that its real time is worth. The fixed modes advance the game by
the same step every frame, so a machine that misses the rate runs the game
slow. Here a longer frame takes a larger step, down to 30 fps. Below that a
frame still counts as 1/30 s and the game slows, as the stock game does.

- **The clock** (`src/frame_time_clock.h`). The hook on the frame counter's
  increment (`main+4B651E`, in `flower_tick`) reads QPC once per tick. The
  frame time is held between 0.25 ms and 1/30 s; the first active frame takes
  the target rate's. It gives three scales:
  - `s30`, the frame's share of a 30 Hz tick: min(dt x 30, 1);
  - `s60`, its share of a 60 Hz tick: min(dt x 60, 1);
  - `sCtx`, the one of the two that fits the stock game's current context: 30
    Hz in play, 60 Hz on the screens it runs at 60 (options, memory card, the
    open pause menu, the title). The context is the shadow mode byte.
- **Continuous steps.** The engine stays on its own 60 fps configuration (fps
  byte 60, duration shift 1, mode byte 1) and the hook writes `s30` over its
  time scale each tick, before the tick's updates read it. The patch's own
  slots follow in the same call: a linear step is multiplied by the scale,
  and a damping factor k becomes k^s.
- **Whole steps.** Integer timers cannot take a fraction, so they run on
  virtual stock ticks. One accumulator, in 30 Hz ticks, holds the time since
  the current tick began. Its halves are the 60 Hz ticks, so the two streams
  never drift apart. The frame that uses up a tick is that tick's last, and
  the next one is the first of a new tick: the pulse. A pulse fires at most
  once a frame.
  - `pulse30` drives the action timers, the 30 Hz frame gates and, with
    `pulse60`, the world animations' counters, each group at its stock rate.
  - `pulseCtx` drives the integer skips, the day clock, the menu transitions'
    whole steps, the frame-counter clocks and the scripted task waits.
  - Quantities the port ties to its mode byte count 60 Hz ticks. In a 30 Hz
    context below 60 fps two of those can start on one frame, and both count,
    so these keep time down to 30 fps too.
- **Stored speeds.** A few velocities are kept as one frame's displacement:
  Amaterasu's `pl00+0xE48`, two weapon objects' and the push on a villager.
  When the step changes, the hook rescales them by the new share over the
  last one before anything reads them.
- **Residual consumers** (`src/variable_consumers_runtime.h`). 16 more sites
  still counted by the pinned 60 fps configuration: five countdown checks, a
  rumble timer, two float steps, the screen fade's count, four layout
  counters, the motion blend and two sound checks on the frame count. They
  are patched as one group, or not at all.
- **Exact triggers** (`src/exact_triggers_runtime.h`). A fractional step can
  jump over a value the game tests for equality. 15 sites are handled:
  - the event script's cut clock (`EventVm_StepCut`, `main+135537`) and nine
    boss sub-objects' ages stop on every integer they pass and carry the rest
    into the next frame, so each keyframe is reached exactly once;
  - the overlay's slide is clamped to its end value of 6.0 (`main+48A300`,
    `main+48AF4D`);
  - three tests in `et99`, `em59` and `em4d` fire on the frame that crosses
    their value.
- **The camera** (`FixCameraFollow`, `src/camera_follow_runtime.h`). The
  player camera (`main+47A3A0`) and its pitch step (`main+482B40`) ease by
  g - 1, with g from the engine's per-mode table. g^s is right for a growth
  factor, but as a blend it falls short of the stock 1 - (2 - g)^s: at a
  fifth of a tick (150 fps) the follow distance was 7% slow and the pitch 14%
  and 19%. The follow rate (`main+4818E0`) also counted the time scale twice,
  so a dash that pulls the camera 0.45 of the way in a stock tick pulled it
  0.18. The blends now read a mirror of the table with the right values, the
  rate is kept in stock units, and `main+47A746` converts it for the frame.
  The fix works in the fixed 60 and 120 modes too.
- **The limit.** `TargetFps=-1` follows `DefaultFps` (120 when that is 30).
  30 to 1000 sets that rate; 1 to 29 become 30. The engine's own limiter goes
  half again above it, as in the fixed modes (see "The engine's own frame
  limiter"). 0 turns the patch's pacer off, for a variable-refresh display or
  a limiter of your own, and leaves the engine's at 1000.
- **F9** switches between variable delta-time and stock 30 fps. It saves
  `DefaultFps` (30, or 60 or 120 to start with variable delta-time) and never
  changes `TargetFps`.
- **`VariableDt=0`** brings back the fixed modes. The self-tests that check
  those paths turn it off themselves (`FixedRateScope`).

The checks run offline, against the shipped `main.dll`:

- `tools/verify_frame_time_clock.py` compares the clock with an exact
  fractional model at 30, 40, 45, 60, 120, 144, 165 and 240 Hz, with VRR
  jitter, stutters, stalls and F9 switches (`--break clamp` and `--break
  mode` must fail).
- `tools/verify_variable_consumers.py` and `tools/verify_exact_triggers.py`
  run every one of their stubs under Unicorn against the original
  instructions, at 60, 144, 165 and 240 Hz and with VRR jitter. The first
  adds 40 and 45 Hz, the second 100 ms hitches and F9 during a cutscene.
- `tools/verify_task_waits.py` and `tools/verify_turn_callers.py` cover 144,
  165 and 240 Hz, and `tools/verify_frame_clocks.py` those and 200 Hz, steady
  and jittered.
- `tools/verify_camera_follow.py` runs the patched camera code under Unicorn
  and follows a target at fixed rates and with 20% jitter. The blend per 1/30
  s must be the stock one.

Sound fixes and optional upgrades
---------------------------------

`src/audio_runtime.h` changes the game's sound code and the CRI Atom library
inside `main.dll`. The three fixes are on by default. Of the options, only
`CustomMusic` is, and it does nothing without its file.

- **`FixSoundPan`.** The game gives each positioned effect an angle around the
  listener: 0 is left, 90 in front, 180 right, 270 behind. For a mono effect
  it then sets wrap(angle - 90) / 360 as the pan, on a scale from -1 (left
  only) to +1 (right only). A sound right beside the listener got 0.25, one
  behind up to 0.5, and one passing behind jumped from one side to the other.
  The patch redirects the call at `main+45276D` and sets the game's own curve
  for the angle (`main+4554C0`): fully left, centre in front and behind, fully
  right.
- **`FixSoundPitch`.** `SeSys_Play` (`main+454C70`) works out an effect's
  pitch but starts it with only its volume and pan. A positioned effect got
  the pitch at its next update, up to a stock tick (33 ms) later, and one
  without updates never did. The patch sends the pitch with the pan
  (`main+454EA7`).
- **`FixBgmFades`.** Layered music moves each layer's level by one step per
  rendered frame, so at 120 fps a 10 s crossfade took 2.5 s. The two calls
  that store the level (`main+444AB1`, `main+444036`) now take this frame's
  part of the step.
- **`SincResampler`** (off). The game stores most effects and voices at 8 to
  32 kHz, and CRI brings them to the mixer's 48 kHz by linear interpolation.
  At 0.4 of a sound's own rate that loses 4.8 dB and leaves mirror images at
  -12 dB, the metallic edge on the voices. The option wraps the mixer's one
  call (`main+61597`) and writes the output again with a 16-tap windowed sinc
  (`src/audio_resampler.h`), which loses 0.3 dB there and keeps the images
  under -50. Sounds come out 7 of their own samples later: 0.9 ms at 8 kHz.
- **`AudioBufferMs`** (0, as shipped). CRI opens WASAPI with 67 ms of buffer,
  four of its 60 Hz server frames, so a new sound waits behind 43 to 55 ms of
  queued audio. The patch calls the library's own setter (`main+50F58`, which
  the game never calls) before the library starts. 33 cuts the wait to 9 to
  21 ms; nothing ran dry at 33 in 4 minutes of play with an area load, nor
  with every core busy. Values are held to 30 to 200. Below 33 the buffer can
  run dry between server frames.
- **`CustomMusic`** (on). When `data_pc\bgm\hq00.afs2` exists, the music
  streams from it instead of `bgm00.afs2`, through the path format that
  `main+45097C` loads. The patch does not include such a file. It must be a
  copy of `bgm00.afs2` with the same stream IDs. Stereo streams may be rebuilt
  at another rate; the layered four-channel ones may not.
  - The music gallery has its own archive, `gl00.afs2`. 171 of its streams are
    copies of the game's music, and with `hq00.afs2` in use the gallery plays
    those from it too (`main+452BDC`, table in `src/gallery_music.h`). This
    needs `gl00.afs2` at its shipped size of 366,099,602 bytes. The gallery's
    four-channel streams, and those without a copy, stay as they are.

`tools/verify_audio.py` runs the game's own functions with these calls in
place: the resampler at 16 rates and 1 to 8 channels, and the fades at 30 to
1000 fps, even and uneven. `tools/gen_gallery_music.py --check` compares the
gallery table with the game's files. Both have `--break` runs in the suite
that must fail.

Startup safety and mod interoperability
---------------------------------------

The patch writes to code while the game and other mods are starting up. Two
rules keep that safe.

- **Other threads are paused for the writes.** The draw distance sites and the
  constants of the phase steps and decay factors used to be written while the
  game's other threads could run the same code. Another mod that patched the
  same pages could also restore their protection in the middle of a write.
  - Both installs now go through `suspendOthers`, as the frame clocks do. If a
    thread cannot be paused, the patch resumes them all, waits 1 ms and tries
    again, up to eight attempts in all.
  - The draw distance also retries while a thread is stopped inside one of its
    eight sites, and checks the original bytes again before it writes. The
    eight go in together or not at all. If a failed write cannot be undone,
    the sites left in place compute what the game does.
  - The constants change only an instruction's displacement, so where a thread
    stopped does not matter there.
  - If every attempt fails, the code stays the game's own and the log gives
    the failed step, or the busy thread and its address.
- **Another mod may hook the rigid draw first.** `DenserGrass` and
  `PainterlyWater` share a hook on the call at `main+20BCF2`, which calls the
  rigid draw at `main+20BD10`. The patch never writes to that function's
  entry, but its layout check (`grassLayout`) wanted the original first bytes
  there. A mod that had already detoured the entry, such as RenoDX's Okami
  add-on under ReShade, left both options off for that launch.
  - The check now accepts the original prologue, a 5-byte `E9` jump with the
    rest of the prologue intact, or a 14-byte `FF 25 00 00 00 00` jump.
    Anything else is still refused, and the checks of the call site and of the
    function's body are unchanged.
  - So both options go in whichever mod loads first.

Scene control (in-game tests without a player)
----------------------------------------------

For checks that need the running game (what the draw distance shows, what a
setting costs), `tools/scene.py` drives a test session, and the patch's
scene control does what needs the game's own state. It is off unless the
ini says `[Scene] Control=1`, which only `tools/scene.py`'s test ini does.

- **The session.** `scene.py launch` saves the player's `okami_hackfix.ini`
  in `okami_scene\`, writes the test ini (the player's plus `[Scene]
  Control=1` and any `--set Section.Key=Value`), starts the game through
  Steam and waits for the patch's `okami_scene\ready.txt`. `scene.py quit`
  closes the game, puts the player's ini back, and archives the log, the
  shots and the results in `.sessions/<time>/`.
- **Commands** (`scene.py cmd "dd 3" "wait 2000" "shot field_x3"`): a batch
  goes to `okami_scene\cmd.txt` (written as `cmd.tmp`, then renamed), the
  watcher runs it in order, some commands over time, and answers in
  `done-<id>.txt`, an `ok ...` or `error ...` line each. `dd K` (the draw
  distance factor), `fps R` (30, 60 or 120, as F9, not saved), `wait MS`,
  `work MS` (the frame work over MS, as in the `frame work:` line, with
  presents per second), `shot NAME [W] [NITS] [auto|sdr|pq|scrgb]`, `fog`
  (start, end, colour), `pos` (Amaterasu's position and state bytes),
  `state` (the rate, the factor, the presents, the hook, the engine's cap,
  where the patch waits, the worker yields, the device scan, the frame
  thread's MMCSS registration and priority, the wake margin, and the render
  resolution),
  `limiter stock|loose` (the engine's limiter at the rate, as 1.0.4, or
  `FixEngineLimiter`'s, not saved), `workers stock|sleep` (the two spinning
  worker loops at the stock 10 us or `FixWorkerSpin`'s 1000 us, not saved),
  `devscan [stock|cached]` (every device scan listing, or `FixDeviceScan`'s
  list, not saved; with the scans, listings and device changes so far),
  `mmcss on|off` (the patch's MMCSS registration of the frame thread in or
  out, not saved), `fastload [on|off]` (fast loading, not saved; with the
  frames run fast and shown so far and the screen's bytes), `wind [on|off]`
  (`WindGusts`, not saved; with its clock, the plants leaning and the
  largest lean), `shores [on|off]` (`SmoothShores`, not saved and only for the
  scenery made from then on; with the area's strips and points),
  `petals [on|off|reset]` (`DriftingPetals`, not saved; with the area, what the
  conditions say, whether the effect runs and how often it started. `story`
  covers cursed ground too. A second start is normal when the game's camera
  flight on a first visit leaves the trees), `log TEXT`.
- **Shots.** In the shim before Present, the frame thread copies the back
  buffer to a staging texture (resolving it first if multisampled), reads it
  back on a later frame without waiting for the GPU, and hands it to a
  worker thread. The worker box-filters it to `W` wide (1280 by default) in
  linear light and writes an sRGB PNG through WIC. Any format a back buffer
  takes here works: 8-bit (sRGB), R10G10B10A2 (HDR10: PQ and BT.2020 to
  BT.709) and half float (scRGB), with HDR shown with `NITS` at white (203
  by default) and clipped above. With RenoDX in the game folder the back
  buffer is RenoDX's upgraded one, so the shot is what the display gets,
  before ReShade's own effects. Shots work while the patch hooks Present
  (60 and 120 fps; at F9's 30 the shim is out).
- **Input** is `scene.py`'s: keys as DirectInput scan codes and relative
  mouse moves through SendInput, and only while `okami.exe` owns the
  foreground window. Anything else is refused before a single event is
  sent, so no key can reach another program. `scene.py focus` tries to bring
  the game to the front. `scene.py load [SLOT]` plays the menus from the
  boot to a loaded save (the story scroll, the title, Continue, the slot,
  Yes). `scene.py goto X Z` steers Amaterasu to world coordinates: it reads
  the camera's facing from a short run, turns with the mouse (calibrated
  each call), runs, and repeats, stopping at a loading screen.
  `launch --aside FILE` sets another add-on aside for the session (a frame
  limiter, say) and `quit` puts it back.
- **What a cost reads like.** With `FixEngineLimiter` nothing waits inside
  the game's part of the frame, so it is the game's CPU time: on the
  development PC (RTX 5090, 5K, 8x MSAA, Kamiki) 0.6 to 0.7 ms at 60 and
  120, with the GPU at 20 to 30%. ReLimiter (enforcement at SimulationStart)
  would wait inside it too, but only for frames faster than its cap. With
  `limiter stock` the game's part holds the engine's spin and reads 1.3 to
  8 ms by the window, whatever the load. The process's CPU time is not the
  frame's either, since other threads run beside it. At 120 in Kamiki the
  process uses about 0.15 to 0.2 cores (1.3 to 1.8 ms of CPU a frame) with
  `FixWorkerSpin` and `FixDeviceScan`, mostly the main thread and a worker
  that runs each frame. Without `FixDeviceScan` (`devscan stock`) it is
  0.1 core more, the controller thread listing devices. Without
  `FixWorkerSpin` (`workers stock`) it is 2.2 cores, two worker loops
  spinning a core each. `tools/thread_profile.py PID`
  splits it by thread: each one's CPU, its start, and where the busiest
  run. Presents per second, the frames
  over the slot, the gaps between presents and the GPU's load (the sweep
  samples `nvidia-smi`) complete the picture.
- **The draw distance sweep** (`scene.py sweep`): for each heading, two shots
  at the first factor a settle apart (the scene's own motion alone: grass,
  water, cloud shadows, the day's light, the ink outlines' wavering), then
  for each other factor a shot at the first factor and, a settle later, one
  at that factor, then a `work` measure; a mouse turn to the next heading.
  `tools/compare_shots.py` reads the pairs: the share of pixels that changed
  in each (overall and by thirds of the frame) next to the first pair's,
  the noise floor, and a contact sheet of each pair beside its difference.
  Comparing every factor with one early shot measures the time between
  them instead (cloud shadows alone moved 12% of the frame in a minute).
- **Checks** (`tools/verify_shots.py`, with `--break white`, both in the
  suite): the DLL's `OkamiShotSelfTest` converts a frame with a white, a
  BT.709 red, a linear grey 0.18 and a black quarter in every format (HDR at
  203 nits white) and must give 255, (255, 0, 0), 118 and 0 within 2. It
  then sends the PQ frame through the real D3D11 copy and read-back on a WARP
  device, and a 4x multisampled texture through the resolve; each PNG is
  decoded and must hold the reported values.

What the log tells you
----------------------

`okami_hackfix.log` (next to the game) is the first thing to look at when
something is off:

- `resolved:` lines show where the patch found the mode byte, the writer
  sites and the swap chain slot; `verify:` / `FATAL:` lines mean the game
  build did not match and nothing was patched.
- `present hooked: vtable <module> orig <module>` names the layer whose
  swap chain proxy the engine is presenting through (ReShade's `dxgi.dll`,
  NVIDIA's `NvPresent64.dll`, the system `dxgi.dll`, ...).
- `swapchain:` shows the swap chain the game created (size, refresh,
  windowed, swap effect) and `present:` the sync interval the game asked for.
- `status: N ticks/s, M presents/s (cfg fps=.. tscale=.. mode=.. ps2=..)`:
  `ticks/s` is the engine's own frame counter (game speed), `presents/s`
  the frames the patch paced. Both should read ~60 in 60 fps mode and
  ticks/s ~30 in 30 fps mode.
- `frame work: N frames in S s at R Hz: game avg .. ms (p50, p95, p99,
  max), Present avg .. (max ..); F over the .. ms slot; presents every
  p1/p50/p99 ms (max ..), O% more than 0.5 ms off; timer late
  p50/p99/p99.9 .. ms (max ..) over W waits, L ended more than 0.5 ms past
  their slot (max ..)`: a line a minute while the patch paces, with the
  draw distance in force when it is in. Measured in the Present shim:
  - The game's part runs from the later of the last Present's return and
    the patch's last wait to the game's call of Present: its tick and draw
    calls.
  - Present's part blocks while the GPU is behind.
  - The gaps run from one Present call to the next: the cadence the
    display gets.
  - The timer's lateness is how long after the wake it was asked for the
    pacer's timer fired (the margin's spin covers that up to the margin).
    The waits past their slot are the ones it did not cover; each puts one
    present late and the next early (see "The pacer's late wakes").

  Another limiter's wait lands inside the game's part: the engine's own
  spin with `FixEngineLimiter=0`, and ReLimiter's (enforcement at
  SimulationStart) when it binds. Otherwise the game's part against the
  slot is the CPU headroom. Frames over the slot are the ones that slow the
  game down; gaps off the period are frames that go out unevenly.
- `engine limiter: cap A -> B (...)`: the engine's own limiter's cap as the
  patch sets it: above the rate while the patch alone paces (waiting before
  Present), at the rate when the engine paces too (`FixEngineLimiter=0`, or
  the hook out), and the shipped 60 at F9's 30.
- `worker yields: 2 of 2 loops sleep 1 ms between polls (...)`: at the
  start, `FixWorkerSpin`'s two sites written (see "Two worker threads that
  spin"). A site that does not hold the expected code is named and left
  alone; with `FixWorkerSpin=0` the line says the loops yield as shipped.
- `device scan: the engine's DirectInput scans are answered from a list
  (...)`: when the game first creates DirectInput, with `FixDeviceScan`
  (see "The engine's device scan"). Later, `device scan: Windows reports a
  device added (N so far)` (a burst is one line) and `device scan:
  DirectInput lists N devices (was M)` show a controller plugged in or out
  being seen.
- `skip intro: the CAPCOM, HEXA DRIVE and CRIWARE logos are skipped (...)`
  at the start, with `SkipIntro` (see "The intro logos"). Instead, `the
  title has already started` or `is not the title's logo state as
  expected` means the logos stay.
- `fast loading: on (...)` at the start, or `off (FastLoading=0 ...)`; or
  `the loading screen's loop is not as expected; off`.
- `native resolution: the top resolution, 3840x2160, is now WxH for this WxH
  display` at the start, with `NativeResolution` on a display larger than 4K
  (or why not: `not larger than 4K`, `not as expected`), then `the top
  resolution's label (message 0x2D2) reads "W x Hpx"` once the messages are
  loaded. `render resolution: WxH` whenever the scene's size changes.
- `present hooked: vtable ...`: once, for ReShade's proxy when ReShade is in
  (`dxgi.dll+43AB50` with ReShade 6.8). `present: swap chain vtable ... is
  another layer's copy of the hooked vtable ...` means a layer such as
  ReLimiter 4.1 copied it and its calls go through; `warn: present on an
  unknown vtable ... failed` means frames are not reaching the screen.
- `loading screen: T s, N updates (R/s) | dot every ... | sign pulse ... |
  fps=.. clocks=/n steps=.. | fast: F frames, S shown | object ...` once a
  screen has closed: how long it was up, the paws' and the seal's rates
  against stock (they should read OK), and how many frames fast loading ran
  (`fast: not this screen` for one that is not run fast, `fast: off`
  without it).
- `frame thread: registered with MMCSS as Games (priority 0 -> 9)` about a
  second into pacing, with `FixWakePriority` (see "The pacer's late
  wakes"), or `frame thread: already at priority 14 (another tool's MMCSS
  registration ...)` when ReLimiter or another tool did it first.
- `fog: A to B here; at draw distance xk a limit of 1000 reaches ...`: the
  area's fog, when the draw distance is in, once per area (or a 5% change)
  and at each factor change; under auto, `... at draw distance auto a
  fogged object's limit reaches at least N (fog end + its fade width, at
  most DrawDistanceMax M)`.
- `pop-in: area AAAA, draw distance M, fog end F; typed n/cap, world
  n/cap, parts free n/cap (P per spawn), joints free n/cap, object heap
  used n/cap KB (room); TRE alive A of N, O of C past the shipped radii out;
  R_fit R (keep K); floors: spawn S, keep S2, items I, map pieces P2,
  stand-ins T (xX); since the area loaded: ...`: the spawners and the room
  guard, 5 s after each area change, once a minute while the draw distance
  is not 1, and at each mode change. `(room)`: the area loaded enlarged.
  R_fit `none` means every candidate fits; 0 means none does (the shipped
  radii only). The floors are what the stubs read now: 0 for the items
  while they do not fit, 2000 for the map pieces while they stay as
  shipped. The tail gives the peaks since the area loaded.
- `pop-in: area AAAA: spawner table N is not in the area heap; the shipped
  radii here`: once per area, should the area keep a scenery table outside
  `g_AreaHeap` (none seen); the watcher then does not read it.
- `pop-in room: area AAAA: typed a -> b, world a -> b, object heap a -> b
  KB, parts a -> b, joints a -> b, item heap a -> b KB (for N TRE records,
  I item slots; F/16 of the full room); budgets X -> Y MB of the P MB
  default heap (limit L; ...)`:
  once per area set up, the row the game got; or `stock budgets (why; ...)`
  when it got its own (`PopInRoom=0`, draw distance 1 as it loaded, nothing
  to make room for, no room under the limit).
- `kernel pool: flower_kernel's default heap will be 128 MB, not 64 (...,
  written in our DllMain, before flower_kernel's)` at the start (or
  `written when the loader mapped flower_kernel`); `... as shipped, 64 MB
  (PopInRoom=0)`; or why it stays as shipped (the site differs, it was too
  late). The `pop-in room: hook ...` line then says the heap's size as made.
- `EXCEPTION ... at <module+offset>` is logged for the first hard faults in
  the process, so a crash report can say which module faulted.

Verified on build 6990973 with ReShade 6.8 + RenoDX + ReLimiter and the
NVIDIA present layer active (borderless window, 160 Hz VRR display):

| Run | ticks/s | presents/s | engine config |
|-----|---------|------------|---------------|
| stock (`DefaultFps=30`, nothing patched) | 29.9 | - | fps=30, tscale=1.0, mode=2, ps2=1 |
| stock, title phase (game's own switch) | ~60 | - | fps=60, tscale=0.5, mode=1, ps2=1 |
| 60 fps mode | 59.8 - 60.2 | 59.7 - 60.2 | fps=60, tscale=0.5, mode=1, ps2=0 |
| after F9 back to 30 | 29.9 | - | fps=30, tscale=1.0, mode=2, ps2=1 |

The stock game briefly runs its own 60 fps configuration outside gameplay
(title / menus), which is why 30 fps mode leaves the mode byte entirely to
the game instead of forcing it.

Movement speeds, measured the same way (units per second, flat ground):

| Stage | 30 fps | 60 fps with the fix |
|-------|--------|---------------------|
| jog   | 123 | 126 |
| run   | 158 | 162 |
| dash  | 206 | 207 |

Animation playback rates over the same runs were 1.06 / 0.99 / 1.27 at
30 fps against 1.08 / 1.00 / 1.28 at 60 fps.

Build
-----

Any of these toolchains works; the result is a single static `dinput8.dll`
with no runtime dependencies beyond `user32`/`winmm`.

**LLVM clang + Ninja** (needs the Windows SDK and MSVC headers from Visual
Studio or the Build Tools; `clang` auto-detects them):

    cmake --preset clang
    cmake --build --preset clang
    python tools/deploy.py        # copies DINPUT8.dll (+ okami.ini) into the game

**Visual Studio 2026** (`cl.exe`):

    cmake --preset msvc
    cmake --build --preset msvc

**MinGW via [pixi](https://pixi.sh)** (conda-forge toolchain, no Visual
Studio needed):

    pixi run -e build configure
    pixi run -e build build
    pixi run -e build deploy

GCC has no `__try`/`__except`, so the few callbacks that must survive a fault
in game memory go through `guardedCall`, which is `__try` on the MSVC-ABI
compilers and a vectored exception handler on GCC.
`tools/verify_fault_guard.py --dll <dll>` checks either; define
`OKAMI_VEH_GUARD` to build the GCC path with clang.

Output lands in `.build/bin/` (`.build-msvc/bin/Release/` for the VS
preset). `tools/deploy.py` finds the game through the Steam library list
(`libraryfolders.vdf`); override with `--game-dir` or the `OKAMI_DIR`
environment variable, and use `--uninstall` to remove the deployed files.

A tracing variant (per-frame instrumentation for reverse engineering,
gcc/clang only, hard-coded build 6990973 offsets) builds with the
`clang-trace` / `mingw-trace` presets into `.build-trace`.

Notes / limitations
-------------------

The notes on 60 and 120 fps modes here are about the fixed ones
(`VariableDt=0`). With variable delta-time a shortfall no longer slows the
game while it stays above 30 fps, and `TargetFps` takes any rate from 30 to
1000.

- Movement is real time in 60 fps mode, but the interface is not: menus,
  parts of the HUD and some effects animate faster than on the stock game.
- The movement and jump fixes cover Amaterasu. Other characters have their
  own speed code and have not been audited the same way.
- The duration fixes are found by pattern, not by understanding each site.
  They are backed by measurement on the jump and by a clean structural
  signature everywhere else, but 842 patched sites is a wide net: if something
  behaves oddly, **F6** and **F5** narrow it down quickly.
- 120 fps (`Fps120=1`) **runs**. Measured on a 4K 160 Hz display: a steady
  120.0 ticks/s with presents tracking ticks exactly, sustained dash speed of
  209.5 units/s against 206.8 at 60 fps and a 206 reference at 30, and a jump
  whose rise/want ratio is 1.46-1.51 against 1.48-1.50 at 60 fps. The whole fix
  stack follows the time scale down to 0.25 on its own, and the action timer
  mask widening to 3 -- counting once every four ticks -- lands the jump in the
  same regime as 60 fps. It is still only about eighty seconds in one area with
  no combat, so treat it as working rather than verified. Every reader
  of the four frame-config fields has been checked: the duration shift is only
  ever loaded into `ecx` and used as `shl reg, cl`, so a 2 quadruples a window
  as cleanly as a 1 doubles it; the fps byte is only ever halved, divided by 30
  or doubled, all of which stay exact at 120, and its largest consumer reaches
  240 in a byte field; the time scale is only ever multiplied, never divided by
  or compared against; and the frame divider at main+0xB6AC3C has **no reader at
  all** -- no rip-relative access outside the two writes, and its address
  appears nowhere in the image, so nothing can be reading it indirectly either.
  The one thing that would have broken it is now handled: the game paces itself
  in `sub_4B6BF0`, the wait callback `GXPacket::update` runs each frame, and
  that starts from a hard-coded `mov r8d, 60`. Left alone it would have held
  the engine to 60 frames a second while the config told every timer a frame
  was worth a quarter of a step, and the game would have run at **half speed**.
  It is retuned with the rest of the ladder.
- **120 fps leaves very little headroom, and a shortfall slows the game rather
  than making it choppy.** The engine advances game time by the time scale once
  per rendered frame, so at `tscale=0.250` anything under 120 fps is game time
  running slow in proportion: 90 fps is 75% speed. This is true at 60 fps too,
  but there the same machine holds 59.4/60 with room to spare, where at 120 it
  dipped to 107-114 several times in a short session. Check `ticks/s` in the
  log rather than any external frame counter.
- **Frame generation and frame-rate limiters must be off.** NVIDIA Smooth
  Motion held the render rate at 75 fps, which the patch faithfully turned into
  62% game speed. Anything that caps or synthesises frames will do the same.
- The ladder only has power-of-two rungs: 30, 60, 120, 240. There is no 90 fps
  option, because the duration shift has to be an integer shift count and the
  action timer mask has to be a power of two minus one.
- Frame pacing is a fixed step (16.667 ms at 60, 8.333 at 120) enforced by
  the patch, and the game advances one step per frame. A machine that cannot
  sustain the rate runs as fast as it can, and the game runs that much
  slower: 9 ms a frame at 120 is 111 fps, the game at 93% speed. Any other
  frame limiter (ReLimiter, RTSS, the driver's) must be set at or above the
  patch's rate, and its background cap slows the game while the window is in
  the background.
- Presentation in 60 fps mode is asynchronous by default (`SyncInterval=0`).
  On a variable-refresh display (G-Sync / FreeSync) this is tear-free and
  perfectly smooth. On a fixed-refresh display a tear line may occasionally
  be visible; on a 60 Hz display in borderless/windowed mode try
  `SyncInterval=1`. 30 fps mode always uses the stock (vsync'd) present.
- `SetRefleshRate(60)` goes through the game's own config manager, so the
  game persists it into `%APPDATA%\OKAMI HD\okami_cnf.ini` when it saves
  its settings (stored scaled, as `RefleshRate=6000000`, read back as
  60 Hz). The stock 30 fps pacing does not depend on this value (measured
  29.9 ticks/s in stock mode with it set), so it is harmless to leave.
- Only one `DINPUT8.dll` can sit in the game folder. To combine with
  another dinput8-based mod (e.g. the CrashFix DirectInput enumeration fix),
  rename that mod's DLL and set `ProxyDll=` to it.

Project layout
--------------

    CMakeLists.txt          builds the proxy DLL with clang, MSVC or MinGW
    CMakePresets.json       clang / msvc / mingw (+ -trace, clang-tracer) presets
    pixi.toml               pixi workspace for the MinGW route + tasks
    src/dinput8_proxy.cpp   proxy + runtime patch engine (settings, F9, pacer, installs)
    src/mingw_guard_fix.c   MinGW CRT stack-canary workaround (MinGW only)
    src/frame_time_clock.h  the variable delta-time clock: scales and virtual stock ticks
    src/variable_consumers_runtime.h  the residual sites paced by that clock (table: variable_consumers.h)
    src/exact_triggers_runtime.h  equality tests on fractional clocks (exact_triggers.h)
    src/camera_follow_runtime.h  the player camera's follow (camera_follow.h)
    src/world_anim_runtime.h  the world animations (world_anims.h)
    src/task_wait_runtime.h  scripted pauses and stepping loops (task_waits.h)
    src/integer_skip_runtime.h  HUD and menu integer clocks (integer_skips.h)
    src/day_clock_runtime.h  the day/night clock (day_clock.h)
    src/menu_transition_runtime.h  menu transitions (menu_transitions.h)
    src/{action,memory,lea}_timers.h, frame_{gates,phases,clocks}.h, phase_steps.h,
        {decay_factors,hoisted_decay,launch_velocities}.h, turn_callers.h, shadow_mode.h,
        mode_{constants,multipliers}.h  generated tables that dinput8_proxy.cpp installs itself
    src/pop_in_runtime.h    spawners that follow the draw distance, area room, kernel pool
    src/scenery_coverage.h  how far SceneryAtScreenEdges widens the spawn range
    src/audio_runtime.h     sound fixes, output buffer, CustomMusic
    src/audio_resampler.h   the windowed sinc of SincResampler
    src/gallery_music.h     gallery streams that are copies of the game's music (generated)
    src/graphics_runtime.h  installs the visual upgrades; player shadow, brush and grass draws
    src/contact_shadow.h, brush_curve.h, grass_detail.h  their shapes
    src/water_runtime.h     PainterlyWater and SwimRipples (water_detail.h, water_shader.h,
                            water_d3d.h, swim_ripples.h)
    src/wind_runtime.h      WindGusts (wind_gusts.h)
    src/shore_runtime.h     SmoothShores (shore_curves.h)
    src/petals_runtime.h    DriftingPetals (petals_detail.h)
    src/brush_watch_runtime.h, enemy_watch_runtime.h  read-only watches for the log
                            (brush_watch.h, enemy_watch.h)
    release/                the player's package: okami_hackfix.ini and README.txt
    tools/gamedir.py        locates the game through the Steam library list
    tools/deploy.py         copies the build into the game folder
    tools/find_*.py         generate the patch site tables from main.dll
    tools/check_patch_sites.py  validate every table against the game binary
    tools/check_defaults.py  every fix family the coverage counts is on for players
    tools/check_count_tests.py  guard count rows whose register is re-tested
    tools/pcode_census.py   Ghidra p-code census: every self-updating store and clock read
    tools/animation_inventory.py  census -> docs/animation/{sites,clock_reads}.csv, summary.md
    tools/ghidra_lines.py   decompile functions with an instruction RVA on every line
    tools/gen_tracer.py     tracer stub pool for every candidate -> src/generated/tracer_sites.h
    tools/verify_tracer.py  emulate every tracer stub against the original bytes (Unicorn)
    tools/tracer_selftest.py  run the tracer DLL's install outside the game and check it
    tools/tracer_report.py  tracer session + static classes -> docs/animation/classification.csv
    tools/verify_tracer_report.py  which phase file the report reads, per case (finished, autosave, exit, cut short, restarted runs)
    tools/gen_turn_callers.py  where each turn caller's coefficient comes from -> src/turn_callers.h
    tools/verify_turn_callers.py  the turn fix's heading gap against stock, emulated (Unicorn)
    tools/verify_install_failure.py  the turn and frame-clock installs failing at each write: undone, or left stock
    tools/verify_harness_script.py  which script F3 runs for every shape of Step<n>
    tools/verify_fault_guard.py  the fault guard in a built DLL (either implementation)
    tools/site_facts.py     classify every candidate from the code (Ghidra p-code)
    src/tracer_runtime.h    tracer install, dump, shedding, route overlay (tracer build only)
    docs/animation/         what still animates per tick at 120 fps, and where (README.md)
    tools/*.py              RE + analysis scripts (pefile/capstone)
    okami.ini               user settings (documented inline)

Changelog
---------

**2.0.0** - variable delta-time, audio fixes, pop-in room and visual upgrades.
- New: variable delta-time (`VariableDt`), on by default. Each frame's steps
  follow the real time it took, so the game keeps its speed at any rate from
  30 fps up instead of slowing down on a dip. `TargetFps` sets the limit: -1
  follows `DefaultFps` (120), 0 is uncapped, 30 to 1000 is that rate. F9
  switches between it and stock 30 fps. `VariableDt=0` keeps the fixed 30, 60
  and 120 modes.
- Fixed: the player camera's follow, height, distance, yaw and pitch ease at
  their 30 fps pace at every rate (`FixCameraFollow`). At 150 fps a dash
  pulled the camera 0.18 of the way per stock tick instead of 0.45.
- Fixed: positioned sound effects are panned by the game's own curve
  (`FixSoundPan`), effects start at their own pitch (`FixSoundPitch`), and
  layered music fades take their shipped time at any rate (`FixBgmFades`).
- New, optional: `SincResampler` resamples effects and voices more cleanly
  (off), `AudioBufferMs` shortens the 67 ms output buffer (0, as shipped), and
  `CustomMusic` streams the music from `data_pc\bgm\hq00.afs2` when that file
  exists. The gallery then plays its copies of the same music from it too.
- New: `DrawDistance=0`, auto: fogged objects are drawn out to the fog's
  end, where the fog hides them anyway, at most `DrawDistanceMax` (32767 by
  default); `DrawDistanceKey` cycles 1 -> 6 -> auto -> 1. Objects with a
  hidden part (Kamiki's leafy trees) follow the fog too; they faded at
  their stock limits.
- New: the spawners follow the draw distance. Scenery and props, items,
  the field areas' streamed map pieces and the villagers' stand-ins were
  brought out at fixed radii (500 for most items, 700 to 1100 for most
  scenery), so they still popped in at any draw distance. Their radii now
  grow with it, the scenery's under a guard that keeps room in the game's
  object lists and part heap for its own spawns.
- New: areas load with room for that scenery (`PopInRoom`, on by default).
  The object lists, the object heap and the joint and part heaps are sized
  per area, and the shipped sizes left little past the shipped radii
  (Kamiki had room for about 30 of the 118 records wanted). While the draw
  distance is not 1, an area now loads with a slot, the bytes and the
  parts for each of its scenery records and item slots, within the engine's
  default heap less 24 MB (the largest area takes 15.3 MB with them; the
  game's own largest, 48.2 MB), and the item heap doubles. With it the
  default heap is made 128 MB instead of 64 at the start, so the limits
  never bind. The room
  guard counts the object heap's bytes as well, and no longer follows the
  spawner's tables into the last area's freed data at an area change (a
  fault it caught and logged as `EXCEPTION`), nor reads them at all while
  an area loads or the game quits (three such faults at every quit).
  `pop-in room:` log lines give each area's budgets.
- Fixed: the Mermaid Spring (`gtfe`) drawn farther showed without its
  effect, which it spawns only within its draw limit (`2FE54C`); that limit
  now scales with the rest: eight sites.
- Nine graphics options under `[Main]` default to 1. To disable one, set it
  to 0 and restart the game. The patch checks the relevant instructions
  before making changes.
- `PainterlyWater` adds moving, tapered highlights to selected rivers, lakes,
  seas and their shorelines in 29 areas. Highlights use world coordinates and
  fade with distance. The shoreline keeps the original opacity and alpha
  test. The option uses the system D3DCompiler_47 and skips incompatible
  shader or constant-buffer bindings.
  - `src/water_detail.h` lists each surface by area, group and row, with the
    texture, scroll and point counts it must have. Anything else stays as it
    is.
  - Waterfalls, rapids, cursed water, frozen lakes, boss arenas and most very
    small pools are left out. So is the main lake on the Agata Forest map,
    whose mesh includes a waterfall. The sea under Kamui's drift ice and a
    few small pools, such as the one in Gale Shrine's gate room, are included.
  - Live testing covered nine areas: Kamiki, Shinshu Field, Ryoshima Coast,
    North Ryoshima Coast, Kamui, and fishing at Sei-an, the lake at Sei-an,
    Agata and Kamui. The other 20 still need a visual check.
- `SwimRipples` widens the centered wash in the player's existing swimming
  wake by up to 9.5%. Only the four temporary draw corners change. Particle
  creation, timing, the white ring and the lily pads keep their original
  behavior. Both water options pause during the Celestial Brush and can
  be enabled independently.
- `DenserGrass` draws a smaller, angled companion on eligible grass tufts
  and clusters. It reuses the plant's material, lighting and wind, with
  one extra draw per eligible plant. The original plant still controls
  culling. The extra blades can intersect uneven ground. No additional
  actors or brush targets are created by this option.
- `WindGusts` sends gusts of wind across the land. Trees, bushes, grass and
  flowers lean with them and swing back a little, on top of their own sway.
  The strongest gust leans a tree by 2 degrees and a grass tuft by 3.8;
  `WindStrength` scales that. Caves and interiors get 30%.
  - The lean depends on where a plant stands and on the wind's clock: three
    waves that travel downwind at 660 to 1,050 units a second, and two
    long, slow ones that bring calm spells. The clock counts the game's own
    time, so it is the same at every frame rate and stops with the world.
  - The plants lean only while the frame is drawn (`main+4B64C9`). Their
    matrices are put back afterward, so collision, slashes, the brush and
    drops are unaffected. A plant that is touched, cut or used in a scene
    loses the wind within about a second.
  - `src/wind_gusts.h` lists the 42 plant types by ID and class. The same
    classes also build a clock, coral, a stone spire and seaweed, which
    stay still.
  - `OkamiWindState` is exported for other mods that draw plants. It gives
    the wind's clock and strength, so theirs can sway with the game's.
- `SmoothShores` rounds the painted waves along rivers, lakes and beaches. The
  game draws them on flat strips with few points, so they turn in corners.
  When an area's scenery is made, each strip of 59 textures in 53 areas that
  scrolls toward its shore gets a refined copy of its mesh.
  - The strip's own points stay where they are. An edge that runs along the
    strip becomes a curve of five pieces through both ends, at most 24 units
    from the straight line. An opaque edge against a bank stays straight, and
    so does an edge whose curve would fold the strip.
  - The copies are made from the player's own files at run time and take up to
    400 KB and 2 ms in the largest area. They live in the patch's memory until
    the game has released the last piece of the area (`main+494EAA`).
  - Files, collision, the other scenery and the textures stay as they are.
    `PainterlyWater` knows the refined strips by their original counts.
  - The log has one line for each area: the strips refined and the points
    before and after. In field areas a second line counts the strips that the
    game made later, when the player came near.
  - `src/shore_curves.h` lists the areas and textures.
- `DriftingPetals` lets cherry petals or leaves drift past the camera in seven
  areas that ship without them. The effects are the game's own: the petals are
  Kamiki's, with 11 pieces, and the leaves are Shinshu Field's, with 7 pieces,
  or with 5 pieces in some areas as in Taka Pass.
  - Petals: Sei-an's aristocratic quarter and Kamiki in the past. Leaves: City
    Checkpoint, Kusa Village, Agata Forest, Ryoshima Coast and North Ryoshima
    Coast.
  - They wait until the game counts the area as restored. Petals also wait for
    every cherry tree outdoors to bloom. In the aristocratic quarter and on
    both coasts they stop during the later fog or dark sky. In the past they
    start with flag `0x300005`, which the game sets when the delivery there
    finishes and the village's normal music returns.
  - Indoors the game hides them, as it does Kamiki's. They also stay out of the
    caves in Agata Forest and under Kamiki. At City Checkpoint and on the
    coasts the leaves drift only near the trees.
  - Some cursed patches are restored one at a time, even in an area that
    already counts as restored. The game keeps a bit for each such group in the
    area's save record (`+A0`, group n is bit 16 - n, bit 0 is the whole area;
    `main+4378A0`) and hides the group's trees until it is set. No leaves drift
    near a cursed patch: at City Checkpoint's west end (groups 1, 2, 4, 5, 7
    and 8; the east end has none), one patch in Kusa Village (1), three places
    in Agata Forest (1 to 3) and two groves on Ryoshima Coast (4, and 1 to 3).
  - An area lists its effects in a table in its file. The patch copies the
    table to its own memory with one more effect, number 29, and gives the game
    that copy (`main+4946C9`). Files and the original table stay as they are.
    If a table looks different or already uses the number, the area keeps its
    own and the log says so.
  - The conditions are checked each tick (`main+18E1BF`), just before the game
    decides which effects run. It starts, fades and stops ours like its own.
  - `src/petals_detail.h` lists the areas. A first live test found leaves over
    the cursed ground at City Checkpoint. With the check for each group, a
    second one saw leaves in four of the seven areas (City Checkpoint, Agata
    Forest and both coasts) and none over the cursed ground at City
    Checkpoint's west end. The petals (`0x0200`, `0x0302`) and Kusa Village's
    leaves (`0x0108`) have been checked offline only.
- `SceneryAtScreenEdges` can load vegetation earlier toward the edges
  of the view with `DrawDistance=0` and `PopInRoom=1`. This uses real
  scenery objects and remains subject to the area budgets.
- The scenery watcher now reads the model's part count without walking
  a potentially stale list during spawning. It checks that an item record
  contains its range byte before reading it.
- `PlayerContactShadow` shrinks the player's ordinary ground shadow as the
  player rises. The width and length decrease by up to 10% and return to
  their original values on landing. The game still sets the color, ground
  alignment and offset. Other actors keep their original draws.
- `AdaptiveBrushCurves` draws pronounced bends in the visible Celestial
  Brush stroke with five to seven pieces. A triangle strip shares the
  interior vertices and stays within the original 16 vertices per curve.
  The texture runs continuously along the strip, so its grain can shift
  slightly. Straight strokes, capture, recognition and replay keep the
  original drawing path.
- At startup the patch now makes up to eight attempts to pause the other
  threads for the frame clocks. If it cannot read every thread's position,
  or one is inside the tick or a gate detour, it resumes the threads and
  logs the failed step and Windows error or the occupied address. It waits
  1 ms between attempts and takes a fresh snapshot each time.
- Once the threads are stopped, the patch checks each instruction again.
  If any has changed or all eight attempts fail, it leaves the clock sites
  untouched. It never retries a failed write.
- The draw distance sites and the constants of the phase steps and decay
  factors are now written with the other threads paused, also with up to
  eight attempts. The eight draw distance sites go in together or not at all.
- Fixed: `PainterlyWater` and `DenserGrass` stayed off for a launch when
  another mod, such as RenoDX's Okami add-on, had already detoured the rigid
  draw at `main+20BD10`. `grassLayout` now accepts a 5-byte or 14-byte jump
  at that entry.
- `tools/verify_install_failure.py` checks recovery from temporary failures,
  a context read that always fails, a tick that stays busy and a competing
  edit. It checks the log, the bytes written and whether a waiting thread
  can run again.

**1.0.5** - frame pacing and CPU use.
- Fixed: a frame that took longer than its period made the next one wait a
  whole period more. The grid restarted one period after the late frame, so
  a PC that needed a little more than 8.3 ms a frame at 120 lost a period on
  every such frame: at 9 ms a frame it ran at 58 fps, the game at half speed,
  and frames of 5 to 9 ms ran at 102. A late frame now starts the next one at
  once: 9 ms a frame runs at 111 fps, and 5 to 9 ms at 120.
- Late by up to a quarter of a period (0.5 ms at least), a frame keeps the
  grid, so small overruns cost no game time; a later one restarts the grid
  from that moment, with no catch-up burst.
- A grid left stale by a rate change restarts instead of waiting for a slot
  that may be seconds ahead, so no wait is longer than two periods.
- The timer is asked to wake early by what it measures its own lateness to
  be (the 99th percentile of the last 128 waits plus 0.15 ms, from 0.5 to
  2 ms) instead of a fixed 0.5 ms, so a timer that wakes late on a busy
  system costs a short spin instead of a late frame.
- The rules are ReLimiter's (MIT). A `pacing:` log line each minute while
  the patch paces, when a frame was late or the margin moved, gives the
  late frames, the grid restarts and the margin. `tools/verify_pacing.py`,
  in the suite with `--break old`, runs the rules on simulated frames.
- Fixed: at 60 and 120 the engine's own frame limiter paced as well as the
  patch, at the same rate. Its spin, right before Present, kept a core busy
  and took whatever time the patch's grid left, so the patch seldom waited.
  The engine's limiter is now set half again above the rate, where it never
  waits, and the patch waits just before Present instead of after it, so
  each frame still goes out at its slot. On the development PC the presents
  are as even as before (8.3/8.4/8.4 ms at 120), the game's part of the
  frame is its real work (0.6 to 0.7 ms, against 1.3 to 6.6), and the
  process uses 1 to 6 ms less CPU a frame at 120. `FixEngineLimiter=0`
  keeps the old way. `tools/verify_engine_limiter.py`, in the suite with
  `--break loose`, checks the limiter's code and the margins.
- Fixed: two of the engine's worker threads each kept a CPU core busy for
  the whole session, at every rate and paused or not, also in the
  unpatched game. Between their checks for work they yield 10 us, which
  the engine turns into `Sleep(0)`, a call that returns at once when
  nothing else waits for the core. They now sleep 1 ms, as the engine's
  other workers do. On the development PC the game in play at 120 uses
  0.26 to 0.42 cores of CPU instead of 2.2, with the load times the same.
  `FixWorkerSpin=0` leaves them as shipped.
  `tools/verify_worker_spin.py`, in the suite with `--break short`, checks
  the loops and the sites.
- Fixed: the engine's check for controllers plugged in or out listed every
  DirectInput device five times a second: about 29 ms of CPU each time on
  the development PC, 12 to 17% of a core. It is now answered from a list,
  listed again 2 s after Windows reports a device added or removed, and
  every 5 s. A controller plugged in is still seen within 200 ms.
  `FixDeviceScan=0` leaves it as shipped. `tools/verify_device_scan.py`,
  in the suite with `--break changes`, checks the engine's code and the
  list's rules.
- New: after a second of pacing, the patch registers the game's frame
  thread with Windows' multimedia scheduler (MMCSS) as "Games", as
  ReLimiter does, unless another tool already has. With the worker threads
  above asleep, the pacer's timer at normal priority woke too late for its
  slot on 0.2% of frames, against 0.05% with them spinning; registered, it
  is 0.06 to 0.07%. `FixWakePriority=0` leaves the thread as it is.
- New: the CAPCOM, HEXA DRIVE and CRIWARE logos at the boot are skipped,
  so the story scroll starts some 18 s sooner. The patch uses the title's
  own skip, a flag bit the game tests before the first logo but never
  sets. `SkipIntro=0` keeps the logos. `tools/verify_skip_intro.py`, in
  the suite with `--break bit14`, checks the title's code.
- New: the loading screens between areas, and a save's, last only as long
  as the loading takes: at 120, 0.3 to 0.6 s instead of 1.5 to 3.2 s (at
  60, 2.4 to 4.1 s before). The game loads a step a frame, so the patch
  lets those frames run as fast as they can be made, shows one a slot, and
  keeps the screen's own animation at its pace. Only while an area change's
  screen is up, at 60 and 120, and never with the loading screen's game on.
  `FastLoading=0` keeps them at the frame rate. `tools/verify_fast_load.py`,
  in the suite with two breaks, checks the screen's code and the patch's.
- New: the first loading screen at the start is fast too: about a second
  instead of 2.3 to 2.5 s at 120.
- New: on a display larger than 4K, the game's highest resolution becomes
  the display's own (5120 x 2880 on a 5K display, instead of 3840 x 2160
  stretched up), and the Display Settings show it. `NativeResolution=0`
  keeps 3840 x 2160. `tools/verify_native_resolution.py`, in the suite with
  two breaks, checks the resolution code and the patch's.
- Fixed: with ReLimiter 4.1 installed the game showed only a white window at
  60 and 120 (every earlier version too). While ReShade's add-ons set up the
  game's swap chain, the patch hooked the native swap chain's class vtable;
  ReLimiter 4.1 copies that vtable onto the swap chain and calls through the
  copy, which the patch did not recognise, so every frame's Present failed.
  The patch now hooks a swap chain only once the game has held it for half a
  second, recognises a copy of a vtable it hooked by the methods they share,
  and passes such calls on. `tools/verify_present_chain.py`, in the suite
  with two breaks, plays it through on a fake swap chain.
- Fixed: the paw prints on the loading screen usually did not walk at 60
  and 120 (since 1.0.0): two of the patch's fixes paced their step, and they
  only agreed on which tick to take it in about one session of four at 120.
  The frame clock's stock ticks now start on the ticks the other fixes count
  on.
- Fixed: at process exit the patch took its log's lock to close the file.
  A thread that had died inside a log call could have held the lock and
  hung the exit. The log is flushed every line, so at exit it is left to
  Windows.
- Fixed (testing): the input harness read its script's `[Harness] StepN`
  lines from `okami.ini` only, so a script in `okami_hackfix.ini` was
  ignored and the built-in one ran. It now reads the ini the config came
  from; `tools/verify_harness_script.py` checks both files.
- The cave self-test (`tools/verify_cave_pressure.py`) asks for the
  installs' real sizes, taken from the tables and the generated headers.
  The typed-in sizes had gone short: 45 KB for the world animations' 292 KB
  pool. It now checks the crowded case twice. With the first chunk
  reserved as at `main.dll`'s mapping, every install fits. Without it,
  every install that fits a 64 KB granule does, and the world animations'
  pool is noted as needing the first chunk.
- `pixi.toml`'s analysis environment includes unicorn, which ten of the
  suite's checks need.
- A `frame work:` log line each minute while the patch paces gives how much
  of each frame's slot goes to the game's own part (its tick and draw
  calls, and any other limiter that waits inside it: average, median, 95th
  and 99th percentile, maximum) and to Present (the GPU), the frames over
  the slot, how evenly the frames go out (the gaps between presents), and
  the pacer's timer: how late it fired, and the waits that ended past their
  slot.
- Fixed: `DrawDistance` also stretched one object's activity range.
  `ut90`'s near/far state (`227A45`) only starts, switches and kills its
  effect, like the five activity ranges the option already left as shipped.
  It is left as shipped too.
- New: `DrawDistanceKey` cycles the draw distance 1 -> 6 in game, with a
  notice, and saves it; `fog:` log lines give each area's fog and how far
  the usual limits reach at the factor in force (the fog is the real
  ceiling: the camera's far plane is 60000).
- Fixed: a key name the patch did not know became F9, so a typo in any
  other key's name also cycled the frame rate. It now turns that key off;
  only `ToggleKey` falls back to F9.
- New for testing (off for players): the scene control (`[Scene] Control`)
  and `tools/scene.py`, which run a test session without a player. They
  start the game, give it keys and mouse moves, change the draw distance,
  the rate, the engine's limiter, the worker yields, the device scan and
  the frame thread's MMCSS registration, measure the frame work and take
  screenshots, and
  `tools/compare_shots.py` compares a draw distance sweep's shots. See
  "Scene control".

- Guarded bare `count` register re-tests flagged in code review
  (`cCockHappyPoint` `3FE1F0`, `cCockMapTitle` `4022B2`,
  `cSubScrStatus` `43500D`/`4351B0`/`435352`/`4354F6`, `et74` `2F6BB7`)
  plus `anc7` `202180` with 12 `notyet`/`notyetb` rows in
  `src/world_anims.h`, added `0x3FE1F2` to
  `early_countdowns.RESTING_REVIEWED`, and added
  `tools/check_count_tests.py` (`--check` / `--break notyet`, wired into
  `tools/run_suite.sh`).

- Removed loop-count pacing from `em13`/`em14` `261AC0` state 6
  (`261BE1`, `261C2E`) via `tools/event_counters.py` `NOT_PACED` after
  offline Blowfish decryption of `em/em13.dat` and `em/em14.dat`
  confirmed slots 12 and 13 loop (`mtb3` `byte 7 bit 0 = 1`); extended
  `tools/survey_event_counters.py` to enforce `NOT_PACED` across
  `all_world_sites()` as well.

- Fixed 31 remaining per-tick timing sites in `tools/gen_world_anims.py`
  (`src/world_anims.h`, `4,250` sites total): the event script cutscene
  sequencer clock (`EventVm_StepCut` `135537`, `nextTime = time + 1.0f`
  each tick, now scaled so `ev*.dat` cutscenes keep stock pace while
  interpolating smoothly), five boss homing-missile forward steps
  (`26B80C`, `281E99`, `2B4B40`, `5DBE6C`, `5E9D75` via `dstarg`
  extended to `mulss xmm, m32`), six boss-projectile Euler loops
  (`26B160` mode 4, `29B300` modes 2 and 3 plus the `29BBD0` Galestorm
  push, `2B4800` modes 4 and 5, `5D4090` mode 4), two late-phase
  sub-object moves (`5E9715`, `5F4333`), and `em81` frame 45's float
  equality effect spawn (`2D6F50`, `notyet` extended to
  `ucomiss`/`comiss` followed by `jp`/`jne`).

**1.0.4** - the battle clock.
- Fixed: a battle's time counted on every tick, four times as fast at 120
  and twice at 60, so the results' time grade, and the yen bonus it sets,
  came out low. The grade (`3F69F0`) is the clock's ticks since the battle
  began over a par, a sum of per-enemy allowances in stock ticks (600 when
  an enemy has none listed); a ratio up to 1.0 gets the top grade, and it
  drops a step above 1.0, 1.25, 1.5 and 1.75. At 120, a fight that took more
  than a quarter of its par lost the top grade, and one over 44% of it got
  the lowest. The clock's one increment, `cCockBattleResult+0x184` at
  `3F7544`, is an integer clock (`integer_skips.h`), and that family counts
  it on stock ticks only. The family had been built and measured in play
  before 1.0.0, but it defaulted to off and no release turned it on.
  `FixIntegerSkips` now defaults to on, which also gives its other counters
  their stock length: how long the life, ink, astral pouch and money
  displays stay up after a change, the combo count, praise and the enemy's
  life bar, the battle results screen's waits, the pause menu's close, the
  status and bestiary screens, the save screens' waits and the controller
  options' timeouts (39 counters in all). No other family paces any of
  them: where a world row works in the same functions (the money count-up,
  the ink cooldown, the life gauge's pulse, the memory-card wait's length,
  the save screen's scale), it is on a different field.
- `tools/check_defaults.py`, in the suite with `--break integers`: every
  fix flag is on by default in both places a player's settings come from
  (no ini, or an ini without the line), the release ini turns none off, and
  every family `coverage_report.py` counts maps to one of those flags.

**1.0.3** - digging, and an enemy's aim.
- Fixed: digging a hole still took about 27 presses at 120 and 16 at 60,
  against about 10 at 30. 1.0.2 made Amaterasu count every press, but the
  hole counts them too: each press adds 2 to its size (6 once she digs
  deeper; the hole is dug at 45, from 10) and time before it closes, in
  `459D90`, which only the dig's press handler `3C18B0` calls. Two `count`
  rows paced those adds to stock ticks, so at 120 only the presses that fell
  on a stock tick grew the hole, and a slow dig could run out of time. The
  rows are gone, and the hole grows by the same amount per press at every
  rate.
- Fixed: some enemies (`2422E0`'s classes: em00..em04, em7a, em80, em81,
  em83, em84) turn toward Amaterasu by up to 20 degrees once, when the motion
  of their state 7 ends and they pick their next move. That turn was scaled
  as if it ran every tick, so at 120 it was 5 degrees. It is a one-off aim,
  the same at any rate, and is now left as shipped (`2486F8`).
- `tools/survey_event_counters.py` now follows a counter up to two calls to
  its event test: a function counts as event-gated when it is only called
  directly (its address is never taken) and every call is behind a press or
  a motion's end. On the 1.0.2 tables it finds the dig's two rows and no
  others. It also takes an event test's edge only when the test alone leads
  to it: a branch to a block the other path reaches too is not the event's.
  Read across every family's patched sites, the same test found the turn
  above; the rest behind a press or a motion's end set a value on the event
  (a wait's length, a launch speed), or add one tick's worth of an enemy
  clock that counts down every tick elsewhere.

**1.0.2** - fixes for what players reported in 1.0.1.
- Fixed: ink refilled four times as fast at 120 (twice at 60). The ink only
  changes through one function whose amount is its caller's argument, so the
  census saw no per-tick step in the callers. The refill, the idle drain, the
  drain while drawing and the one ink-eating enemy's drain now act once per
  stock tick.
- Fixed: with a gamepad, the Celestial Brush moved four times as fast at
  120. The cursor's step is now a quarter per tick. The game drops a move
  shorter than 4 (8 when it turns back) and puts the cursor back on its last
  point; it tests the squared length, so those limits are now a sixteenth,
  and a quarter step is kept exactly when the original step would be (the
  first offline build left them, and the cursor did not move at all). Its
  pull toward a nearby target while the stick is still is a quarter per tick
  too. A stroke drains ink while it is drawn and ends when it has used a pot,
  and with a gamepad that drain is per tick, so it is paced too: a stroke can
  be as long as at 30.
- Fixed: with the Thief's Glove, Issun took four times as long to reach the
  enemy at 120. He flies along the brush stroke one recorded point a tick,
  and the stroke records a point every tick, but his step had been paced to
  stock ticks. The same for two other characters that follow a stroke.
- Fixed: counters that count events were paced as if they counted ticks, so
  an event between two stock ticks was lost. Digging counts the dig button's
  presses (one paw stroke each, more than five finish the dig), and at 120
  three presses in four were lost, so Amaterasu kept digging one paw at a
  time. Actions that repeat an animation a set number of times (an action of
  hers that loops five times, animals' and other characters' idles) repeated
  it up to four times as often, button mashing to break free lost presses,
  and the loading screen's mini-game missed well-timed presses. 43 such counters (animation loops, presses, and
  indexes into the brush stroke) now run as in the original game; a new
  check, `tools/survey_event_counters.py`, fails if any counter that an
  animation's end or a button press gates is paced without a written review
  (`tools/event_counters.py`).
- Fixed: the object one brush technique drops onto the ground fell four
  times its distance at 120, ending below the ground.
- Fixed: the green light trail behind Amaterasu at a run looked much wider
  at 120. The trail strips keep a fixed number of their emitter's past
  positions and add one every tick, so at 120 a strip covered a quarter of
  the distance at full width. They now add a point once per stock tick, and
  the head still follows her every tick.
- Fixed: the dash after the sprint charge lasted a quarter of its time at
  120. Its length is the charge frames + 150 ticks, counted from the charge
  frames, and the run fix's scaled charge frames cancel out of it: only the
  150 needed pacing.
- Fixed: the dash and the walk reached their speed four times as fast at 120.
  Both approach a target speed by a fraction each tick; the targets were
  scaled, the fractions were not (the jog had the same fault, fixed before).
- Fixed: three moves that start with a forward boost capped it at the stock
  speed per tick, so at 120 the cap almost never applied, and when it did it
  set a stock-tick speed. The cap is now in the current tick's units.
- Fixed: things that fall through the game's generic fall (villagers, dropped
  items, a hopping animal, carried objects, a weapon object) fell four
  times as far, and hopped four times as high, at 120. The fall applied the
  time scale to gravity but moved by the full speed every tick.
- Fixed: a ride the player steers reached four times its speed at 120 (its
  acceleration fought a decay that was already converted, as swimming did),
  and a pull toward a point sped up four times as fast.
- Fixed: about a dozen of Amaterasu's moves set her speed to a fixed value
  and moved by it every tick (a hop back, a dive, weapon lunges and others),
  so they went four times as far at 120. A census candidate is a value that
  updates itself; a plain set never was one.
- Fixed: comparisons of her per-tick speed against fixed values picked the
  other branch at 120: a running attack's fast variant could not trigger, a
  charge's hitbox switched off early, she was snapped to the ground at a full
  run, and two camera modes did not end when she walked away.
- Fixed: knocked objects (pots, crates and the like) popped up many times too
  fast at 120 before falling: the pop's lift and its movement were per tick,
  and only the gravity had the time scale. An effect thrown at the player fell
  sixteen times too fast for the same reason.
- Fixed: four of the player's weapon objects moved by the slow-motion step
  without the time scale (four times as far at 120), and two aerial attacks
  fell or rose four times as fast.

- Follow-up FPS audit (2026-10-06/07, offline): the walk animation now recovers
  stock-unit speed before its rate divide; 36 per-tick enemy chance trials
  are paced together; and 69 additional forward-movement calls apply the
  time scale to their distance. All 129 direct calls to the forward mover
  have been classified, including the already-scaled and one-off uses.
  Two inherited em85 counter gates were removed after caller tracing showed
  that they count selected attack attempts; the chance branches now establish
  attempt frequency, and the fourth accepted attempt still starts the cooldown.
  The remaining review queues and evidence are in
  [fps-followups.md](animation/fps-followups.md).
- Fixed: three more enemies (em65, em60 and the boss em88) drew their
  decisions every tick once a cooldown was spent, with chances of 0.1% to
  50% a tick, so at 120 they chose an attack about four times as often. Their
  186 trials now fail between stock ticks, as em16's, em85's and em89's do.
  `tools/chance_trials.py` follows each draw to the compares it decides and
  plans the gates; `tools/verify_chance_chains.py` runs whole chains on the
  original and the patched code with random states and draws.
- Fixed: sounds, effects and spawns keyed to an exact animation frame
  (`(int)frame == K`, with no check that the frame has just changed) ran on
  every tick the frame lasted: four times at 120, since frames step by a
  quarter. That covered footstep dust, many enemies' attack sounds and
  effects, one enemy's projectile volleys (five projectiles four times over),
  another's spawns and a camera shake. 39 such tests now pass once a stock
  tick; `tools/frame_events.py --check` fails on any unguarded one with
  neither a row nor a written review.
- Fixed: the same for counters that are paced to the original tick rate: a
  sound, effect or motion start at an exact count (or every N counts) ran
  on each of the N ticks the count lasts. That covered a countdown's beeps,
  some objects' repeating sounds, sparks and sounds in a few of Amaterasu's
  moves, and some enemy and object effects (31 tests); the same check now
  covers counters too.
- Fixed offline: four weapon objects applied a retained signed direction's
  full distance every tick while their waits already ran at the original
  pace. The heading calls now scale only that distance. A returning weapon's
  outbound and homing distances and an enemy's airborne vector movement
  had the same missing conversion; their source units and target geometry
  are preserved. One weapon's per-tick random spin increment now scales
  separately. Directed heading/vector checks include missing-conversion
  and extra-scale fault injections. In-game validation remains pending;
  [fps-followups.md](animation/fps-followups.md) records the unresolved cases.
- Fixed offline: a floating enemy with four parts (em8f) and three objects
  (uta4, utb6, utb7) bob on a phase in degrees that gains 1 a tick. In their
  usual branch it was never paced, so the hover bobbed four times as fast at
  120; the census had filed the phase as a state step. The phase now steps
  once a stock tick, and the sideways sway it drives, which the vector
  mover 2DA3F0 adds every tick, is scaled to the share of a stock tick. em8f
  stores that vector with no constant to scale, so a new kind, `callvec`,
  hands the mover a copy with xyz times s and keeps the stored vector in
  stock units. uta4's forward glide (0.4 x (sin + 1) a tick) went four times
  as far; its constants are scaled. Directed checks run each class's own
  code against the original, with missing-conversion and extra-scale faults.
- Fixed offline: the coverage report counted a candidate fixed when any
  patch lay within 8 bytes of its load and store, even on another branch or
  on another step of the same update. It now asks for a patch on the
  update's own path, and reading what that turned up (and every unscaled
  literal step beside a scaled one) fixed about 30 more spots: one direction
  of several two-way fades and blends (the other was patched), the motion
  blend's extra step, slow-motion and remaining-distance countdowns, enemy
  and object countdowns, the money display counting up four times as fast,
  a spin and a turn, an extra damping on Amaterasu's speed and on the camera,
  and an object whose velocity damped correctly while its position still
  took the whole velocity every frame.
- Fixed offline: four bosses' movements (em86's, em87's and em89's) went
  four times as far at 120 (one also settled at four times its speed, 16x in
  all, in a dash). Their moves now take a quarter of the vector (`callvec`),
  one keeps its distance to Amaterasu by a blend, and the missing push and
  decay steps of their speeds are converted. One of em86's moves (a factor
  that can exceed 1) is still left.
- Fixed offline: a new tracer, `tools/trace_steps.py`, follows each update's
  step back through the function's control flow, stack slots and vector
  calls, separates it from the update's own old value, and checks that every
  path of the step goes through a conversion (or follows the field it adds to
  the code that writes it). Run over every update the coverage report counts
  fixed (4,318), it found about 20 that were not: em86 closing in on
  Amaterasu (an approach whose factor reaches 1, now a blend on its
  constant), another boss's volleys every sixth tick and its push on its far
  distance bands, a third boss's speed decay on one branch (it settled near
  half speed), an enemy's charge growing x1.2 a tick, an enemy's timed
  attack clock, slow-time steps of one boss's sub-objects, Amaterasu turning
  toward a target and rising on a lift, the camera's tilt in two camera
  modes, weapon spins, an acceleration and a sweeping hit point, an object's
  spin and another's fall (their velocities' ramps were scaled, the
  integration not), the Files screen's info panel sliding N times as far,
  a menu's slide and zoom, the game-over screen and a screen wipe's fade.
  Four falls the port audit had passed (a dog-like character and three
  object classes: gravity times the time scale, but the position took the
  whole velocity every tick, four times the fall at 120) are fixed too.
  `--check` now runs in the suite: it fails on any covered update whose step
  is not converted and that has no written reading.
- Fixed offline: a villager's repeated backward hop and a push back copy a
  vector in stock units into the root motion every tick, where the motion
  advance keeps a tick's share. The hop came four times as often and slid
  about nine times as far at 120; the push took a quarter of the time. The
  vector now starts at a tick's share and changes once a stock period, in
  the original order around the copy, and the hop's reload countdown
  changes on each period's last tick (`countlast` now also takes an integer
  counter's store). Both match the original tick for tick in a model of
  their code.
- Fixed offline: the turn-step survey had scaled two turns that happen once,
  as a move starts: an object thrown at Amaterasu turns toward her by up to
  30 degrees, and an enemy's leap by up to 90, and at 120 they turned a
  quarter of the way. `tools/once_blocks.py` finds code that runs once per
  phase of a state (reached only while a phase byte has one value, which
  every path then changes), and the survey leaves such calls alone. No
  other world row sits in such a block. (The thrown object's random
  scatter is drawn once per throw, not every tick: nothing to pace.)
- Fixed offline: every random draw in the game now has a reading (2,568;
  `tools/roll_reads.py`, verdicts in `docs/animation/followup_reviews.csv`).
  Most are drawn once per state, hit or spawn. Those that were not:
  - A motion's sound and flag keys fire while its frame is within one step
    of the key, measured with a 30 fps step. The port's 60 fps mode steps
    half of it (a quarter at 120), so each keyed sound, footstep dust,
    keyed voice and keyed shake fired on two frames at 60 and four at 120.
    The window is now one step wide at every rate; Amaterasu's run has
    three dust windows of its own, fixed the same way.
  - The sun's lens flare spawns its sprites every tick and each lives two
    original ticks, so at 120 about four times as many were drawn over each
    other, and its fade in and out ran four times as fast.
  - In arena battles, the wait between reinforcements (10 ticks) was never
    converted: at 120 enemies appeared four times as fast.
  - A mini-game's spawner and an object's two random effects rolled their
    chance every tick, and a character's flicker counted down every tick;
    they now roll and count once per original tick. Three animal timers
    and one enemy's rare special moves got the same exact cadence.
- Fixed offline: nine enemies and objects (animals jumping down, enemies
  landing from a leap or a fall, three weapon objects) decide that they have
  landed by adding their vertical speed to their height and comparing it with
  the ground. Their fall moves a tick's share of that speed, so the check
  looked a whole original tick ahead: at 120 they snapped to the ground up to
  three ticks early. It now adds a tick's share.
- Fixed offline: two enemies turned toward Amaterasu by a stock-unit step
  every tick, and the imps' dropped weapon moved by its stock speed every
  tick (it slid about four times as far at 120). They now take a tick's
  share. The turn-step survey now counts a converted time step on a turn's
  own path (five weapon turns were already converted that way).
- Fixed offline: a motion that does not loop answers "ended" on every tick
  after its end, so a roll there that mostly does nothing (an animal's 1 in
  4 to leave a resting pose, an enemy's waits) was retried four times as
  often at 120. Between original ticks those tests now read "not ended"
  unless the motion loops (two kinds, `notyetend` and, where the test leaves
  no room for a window, `callend`). A boss's 98% choice between two paths,
  drawn every tick once Amaterasu has stayed high up long enough, is now
  decided on the original tick and kept until the next (`hold`).
- Fixed offline: two chain-like effects integrate a spring chain once a
  tick, and at 120 they swung and settled about four times as fast. Their
  pushes, damping, positions and one's relaxation now take a tick's share.
- Fixed offline: the lock-on retarget delay is set through the frame-rate
  byte, which the port already doubles at 60, and its countdown was paced
  too, so it took twice its original time at 60 and 120. It now counts every
  tick from the length x N. A sound Amaterasu repeats every half second
  (`frame % (fps / 2)`) played twice as often at 120; the divisor is now
  scaled (`divn`).
- Fixed offline: a countdown the port paces holds each value for N ticks.
  A zero test that runs before its decrement (or reads the decrement's
  result) saw 0 on the ticks after the original tick that stored it, so the
  action came up to three ticks early, and a timer reloaded there ran each
  cycle an original tick short (a four-tick cycle took three). 30 such tests
  read "not yet" between original ticks (`notyet`, and `notyett` for the
  timer families, which follows their mask): those whose zero side reloads
  the timer with a nonzero value on every path. Countdowns that can rest at 0
  (a hit lock, whose zero path is the normal one) are left alone: a "not
  yet" there runs the active path between original ticks for as long as
  the timer sits at 0. The first version took a change of the object's state
  as enough and gated 131 tests; in play, smoke puffs then kept coming and
  piled up over a battle's enemies at 60 and 120, and the 101 tests it could
  not prove are back as in 1.0.1. `tools/early_countdowns.py --check` runs in
  the suite and fails on an early test with neither a row nor a review, and
  on any "not yet" row on a countdown that can rest at 0.

- Fixed offline: the integer-update census now has a separate closed review
  of 302 previously unseen sites (`tools/find_uncensused.py --check`). Nine
  clocks need pacing: the brush idle gap, three UV phases, two material
  flipbooks, an emitter phase and two stage sound delays. Three compare
  gates prevent duplicate emissions or sounds while their counters are
  held. Input, stroke points, animation loops and other event counts remain
  unchanged. The brush gap's idempotent nonpositive flag needs no gate.
- Fixed offline: five camera-shake initializers derived their length from
  the FPS byte although `476030` already paces the shared camera countdown.
  `B663D8` is camera `B661E0+1F8`, read/decremented/stored at
  `47603A/476076/476081`. Those five lengths lasted twice as long at both
  60 and 120. Their FPS reads supply the stock context's 30/60 while the
  objects gate is active;
  constant duration writers and family-off behavior retain their units.
  The subsequent local retention correction is described below.
- Fixed offline: three battle scripts divided an already stock-paced
  record's `+40` count by the FPS byte, reporting half the active battle
  time at 60/120 and changing time-based results. Manager slots 2, 3 and 1
  refer to plain pool records; the count increments at `23D789`. Reads
  `4B1FE2/4FBD8B/538422` now use divisor 30 with actor pacing enabled.
  New `stockfps` kind 43 preserves the original byte when the matching
  family is off, preserves flags, and leaves the shared FPS byte untouched.

  Validation for these 20 rows: all new windows passed 64-state directed
  checks and each failed alone with its conversion broken. Suite seed 100
  passed 66/66 expectations; the world verifier completed 583,296 window
  cases and 23,376 call cases with zero problems. Coverage remains 12,485
  of 12,485 settled. In-game validation remains pending.

- Fixed offline: five camera-shake initializers copied a mode-table fade
  factor into `B663D0`, whose reader already runs at stock cadence. At 120
  the rewritten fourth-root factor therefore faded too slowly. `stockpair`
  kind 44 uses the exact shipped pair locally, selected by live shadow mode
  while camera gate `476030` is active. It preserves the original read at
  mask zero and its result for unknown live modes. No shared table change
  is needed, and the correction works with mode-table rewriting on or off.
- Fixed offline: the five quake duration inputs now retain both stock
  contexts, supplying 30/60 from the tick snapshot that also determines
  camera pacing. Retention uses live mode because its original index is
  read later; existing quakes keep their saved factor on later changes.
  Ordinary pause/options stop flags exclude the five writers and reader.
  Other modal paths remain bounded; their input units no longer depend on
  proving a universal gameplay-only restriction. See
  [quake retention and context](animation/misc_reading/quake_retention13.md).

  Validation: all ten affected windows passed separately at 64 states and
  N=1/2/4, and each failed alone with its correction broken. The directed
  quake check passed 240 initializer cases and 2,400 camera updates; both
  altered-retention and wrong-context negative controls were detected.
  Suite seed 101 passed 69/69 expectations in 1,103 s on DLL SHA1
  `2be402905848df22c3d260f7fa21499dec926051`. The full world verifier
  completed 584,256 window cases and 23,376 call cases without problems.
  Coverage remains 12,485 of 12,485 settled. In-game validation is pending.

- Fixed: the brush cursor did not move with a gamepad at 120 (in play on
  the first 1.0.2 builds; it did at 30). After the brush update `16C7E0`
  moves the cursor, it drops the move if its squared length is under 16,
  or under 64 when it turns back toward the previous point, and returns
  the cursor to its last kept point `799360`. Full tilt is 0.095 x 127 =
  12 a tick from one stick byte (`B6B12C`) and 20 from the other (`B6B142`,
  x 1.65); scaled to a quarter, 3 and 5, so every move from the first was
  dropped. New `limsq` kind 45 loads such a limit and multiplies it by s
  twice (`16DB50`, `16DB59`; the loads use xmm12 and xmm13, too long for an
  `sq` literal). Its proof follows every path from the load to the
  register's rewrite: the only reads are the named compares, and the other
  side of each is a sum of two squares made just before it. The mouse's
  limit while it moves (0.1) is left: its moves are not scaled. With the
  stick and mouse still, the cursor is drawn to a target within 50 by
  min(8, 3000 / d^2) a tick and put on it inside 5; that pull ran every
  tick, so two `lin` rows scale the 3000 and the cap (`16FC15`, `16FC21`).
  With the mouse at rest the cursor glides onto the pointer by an unpaced
  blend whose steps are not scaled, so at 120 it now settles within 1 of the
  pointer instead of 4.

  `tools/step_limits.py --check` runs in the suite. It reads each side of
  every float test and clamp in the 962 functions the patch scales a value
  in (3,490) as a polynomial in s, from the rows and families that put s
  there. It fails on a step that carries s tested against a nonzero side
  free of s that it has not reviewed: 57 are, mostly turn clamps (the angle
  left, limited to the most a tick turns times s) and tests of pl00's
  per-frame speed +E48. With the brush's limits read unscaled it fails at
  `16DC73` and `16DCA7`. Three one-time reads of the same kind found
  nothing to fix: a move derived from a position's history (x - prev)
  tested against a constant anywhere in the game, a scaled step truncated
  to an integer, and such a move stored and tested elsewhere.

  Validation: both new windows passed 144 directed runs, and every run at
  N=2 and N=4 failed with s forced to 1. Suite seed 105, with the check
  above and its break run, passed 71/71 expectations in 1,198 s on DLL SHA1
  `6452f99f44fe8df1e27597bb6d03003a4c2edd92`; the world verifier completed
  566,208 window cases and 23,376 call cases without problems. Coverage
  remains 12,485 of 12,485 settled. In-game validation is pending.

**1.0.1**
- The game starts at 120 fps by default (it was 60), with or without
  `okami_hackfix.ini`; where 120 is not offered it starts at 60. A saved
  `DefaultFps` still wins.

**1.0.0** - the first public release.
- 30, 60 and 120 fps, cycled in game with F9; the choice is kept for the next
  start. 30 fps is the game as shipped.
- Movement, jumps, swimming, action timers, effects, menus, the day clock,
  scripted pauses and the world's animations run at their stock real-time
  speed at 60 and 120: every one of the 12,485 candidate sites in the census
  is patched or excluded with a recorded reason (`docs/animation`).
- Optional `okami_hackfix.ini` with the player's settings (start rate, key,
  sync interval, draw distance, `ProxyDll`); the development features (A/B
  keys, harness, watches, status lines) are off unless `Developer=1`.
- An on-screen notice at start-up and on each F9 press; a red one when part of
  the patch did not go in or the game version is not recognised, in which case
  the game runs as shipped.

Development versions
--------------------

The versions below are the development builds before the public release,
numbered on from Enaium's original patch; public numbering starts at 1.0.0
above.

**dev 1.5.0**
- Fixed: the other two encodings of the action timers. The 1.4.0 table only
  covered the form that counts through a register, which is 259 of 787 sites.
  When the compiler has no further use for the value it counts straight against
  memory (422 sites), and when the handler needs the value from before the count
  it uses `lea` instead of `dec` so as not to clobber the flags (106 sites).
  Neither was visible to a pattern written around a load/store pair, and between
  them they are why so much of the game still ran at double speed. Each needs a
  different skip path: the memory form publishes its own "not finished yet"
  flags, because there the count *is* what the following `jne` reads, and the
  lea form copies the old value into the register the `lea` would have written.
- Fixed: one site in `hm68` was in the memory-timer table by mistake. It steps
  `+0xE3E` to select the next of a set of sub-objects from a pointer array, so
  it is a sequence position rather than a duration. The generators now exclude
  any field used as an array index inside the same function.
- Fixed: effect spawn rates. 33 sites gate repeating effects straight off the
  frame counter with `test byte ptr [frameCounter], N`, so footstep dust, trail
  sparks, ripples and aura pulses all appeared twice as often at 60 fps. The
  mask is widened instead, one byte per site.
- Fixed: the interface oscillators. 22 reads feed the frame counter into a sine
  at ten degrees a frame, which is what made the option screens, the save
  screen, pickups and the enemy marker pulse at double speed. They are
  retargeted at a halved copy of the counter; nothing else that reads it is
  touched.
- Fixed: ten input windows in the player code that are compensated twice, once
  as `3 * (fps / 30)` and again by the duration shift, making them twice as long
  in real time at 60 fps as at 30.
- Fixed: `Fps120` would have run the game at half speed. The engine's own frame
  limiter starts from a hard-coded `mov r8d, 60`, so the config would have asked
  for quarter-sized steps while the limiter still delivered 60 of them a second.
  It is now part of the ladder.
- Settled: the frame divider at main+0xB6AC3C, the last documented unknown about
  120 fps, has no reader anywhere in the image.
- Changed: the overlay now reports how many sites each toggle is holding.
- Added: `tools/find_memory_timers.py`, `tools/find_lea_timers.py`,
  `tools/find_frame_gates.py` and `tools/find_frame_phases.py`, and
  `tools/check_patch_sites.py`, which validates all seven tables against the
  shipped binary -- bytes, overlap, and whether any switch-table destination
  lands inside a relocated instruction.

**dev 1.4.0**
- Fixed: the engine's durations. The port doubles input windows for 60 fps but
  no object state duration anywhere, so every action window, effect lifetime,
  fade, scroll and damping factor ran at double speed. Four families are now
  converted: 259 character action timers, 365 float phase steps, 195 per-tick
  decay factors and 23 double-scaled launch velocities. See "Durations at
  60 fps" for how each is found and patched.
- Changed: the jump's wind-up and float windows are no longer patched by hand.
  They were two instances of the general action timer fault, and the general
  fix covers them without the boundary asymmetry that the hand-tuned seeds
  needed (`2*N` for one window, `2*(N-1)+1` for the other).
- Added: `tools/find_action_timers.py`, `tools/find_phase_steps.py`,
  `tools/find_decay_factors.py` and `tools/find_launch_velocities.py`, which
  generate the four tables in `src/` so they can be rebuilt against another
  build of the game.
- Added: `Fps120`, a move to the next rung of the
  engine's frame ladder (timeScale 0.25, duration shift 2). Every fix in the
  patch is expressed in terms of the engine's time scale, so they follow it.
- Fixed: `gateSetLabel` formatted `"set %d"` with no argument, reading a
  missing vararg whenever an unnamed gate set was shown on the overlay.

**dev 1.3.0**
- Fixed: jumps fell far short of their proper height in 60 fps mode, from
  three independent frame-rate mistakes in the same action. The vertical
  integrator is already time-scaled on both the velocity and the gravity, so
  a jump is frame-rate independent, but (1) the jump state seeds its launch
  velocity with `timeScale * 5.0` and so scales it twice, (2) the window in
  which holding the button charges that velocity is a hard-coded 5 ticks, and
  (3) so is the window in which the jump floats by adding `timeScale * 0.5`
  back to the velocity each tick. The patch undoes the double scaling and
  makes both windows last the same real time as at 30 fps. Measured rise from
  the same launch: 17.3 before, 72.6 after, against 69.1 at 30 fps.
- Fixed, as a consequence: the wall jump. It adds its impulse to a fall in
  progress, so at half strength it gained almost nothing - the "spins in
  place and gains no height" behaviour that previous versions worked around
  by telling you to drop to 30 fps. The earlier diagnosis (an unauthored
  60 fps entry in the motion data) was wrong; it is a code bug and the data
  is not involved.
- Added: `FixJumpHeight` and a dedicated **F7** A/B key, kept separate from
  the movement fixes on F8.
- Added: jump measurement. The player is now sampled at 100 Hz, every jump is
  logged with its rise, launch velocity, climb time and wind-up, and the
  overlay shows the height of the last one. `JumpTrace=1` traces the whole
  climb sample by sample, which is what made the per-tick gravity visible.
- Fixed: `gateSetLabel` formatted `"set %d"` with no argument, reading a
  missing vararg whenever an unnamed gate set was shown on the overlay.
- Documented: 23 further sites in the player state handlers (knockback and
  special moves) that make the same mistake and are left unpatched.

**dev 1.2.0**
- Fixed: Amaterasu's jog and run were roughly twice as fast in 60 fps mode
  while the top dash stage was correct, so the flower dash was slower than a
  plain run. The port scales the dash target by `timeScale` and misses the
  other two; the patch now scales the run target the same way and converts
  the jog's acceleration, damping, target, dash-charge threshold and charge
  frame count. Measured against 30 fps: 126/162/207 against 123/158/206
  units per second.
- Fixed: the run, jog and dash animation playback rates are kept at their
  30 fps values, so the leg cycle matches the ground speed.
- Changed: the game starts in 60 fps mode again, now that movement is real
  time there. The interface layer is still faster than stock.
- Changed: the movement fixes are independent of the experimental `Fixes`
  toggle and have their own key (**F8**), so they cannot be switched off by
  accident.
- Added: an optional on-screen overlay (`Overlay=1`) showing the mode, the
  movement fix state, live walking speed and the active gate set.
- Added: diagnostics used to find the bug and kept for the interface work
  still outstanding: call-site and function probes, gate sets cycled
  in-game, log marks, byte watches and caller traces.
- Added: task and virtual-slot gating for the interface classes
  (`FixMenus`, `FixHud`, `FixEffects`), off by default and unproven.

**dev 1.1.0**
- Changed: the game starts in stock 30 fps mode; 60 fps mode is opt-in and
  documented as double-speed gameplay (the engine's 60 fps configuration
  does not slow down the game logic). The previous README's claim that
  movement and combat behave correctly at 60 fps did not hold up in testing.
- Fixed: 30 fps mode no longer forces the mode byte to 2 every 50 ms; the
  stock game uses its 60 fps configuration itself during the title sequence.
- Fixed: the watcher thread stopped after 10 minutes, taking the hotkey, the
  mode-byte safety net and swap chain re-hooking with it.
- Fixed: hooking through layered swap chain proxies (ReShade, NVIDIA
  NvPresent64) crashed the game or paced it twice (30 ticks/s at "60 fps").
  The hook now keeps a per-vtable table of originals and paces once per
  frame.
- Fixed: the hotkey read `GetAsyncKeyState`'s unreliable "pressed since last
  call" bit; it now edge-detects the real key state and, by default, only
  fires while the game is focused.
- Improved: frame pacing uses a high-resolution waitable timer and a
  drift-free 60 Hz grid instead of `Sleep()` at the default 15.6 ms timer
  resolution (a source of uneven 55-58 fps and stutter).
- Improved: engine symbols resolved by export name; mode byte, writer sites
  and swap chain global located by code scanning and verified before
  patching. Found 11 mode-writer sites; the previous release patched 4.
- Added: `okami.ini` settings, log diagnostics (swap chain, present layers,
  exceptions), `ProxyDll` chaining, Steam-library auto-detection in the
  tools, clang and MSVC build presets.

**dev 1.0.0** - Enaium's original patch: the 60 fps unlock and the F9 30/60 toggle.

License: MIT (see LICENSE).
