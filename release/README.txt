Okami HD High-FPS Patch 2.0.0
=============================

Runs the Steam version of Okami HD at any frame rate your PC and display can
manage (60, 120, 144, 165, 240 and up, or uncapped) instead of its fixed 30,
with the game's speed kept right: Amaterasu runs, jumps and fights at the
same pace as at 30 fps, and timers, cutscenes, menus and animations last as
long as they do at 30. If the frame rate dips, the game keeps its speed as
long as it stays above 30 fps.

It also:

- fixes the sound: effects are heard from the right side at the right
  strength, effects and voices start at their right pitch, and layered music
  fades take as long as they do at 30.
- adds nine visual upgrades, all on by default: painted water, denser grass,
  gusts of wind and more. Each can be turned off (see "Visual upgrades").
- can draw scenery farther out, so less of it pops in near you.
- shortens the loading screens and skips the logos at the start.

Made for the Steam release of Okami HD (build 6990973). The patch checks
the game's code before it changes anything. On a version it does not
recognise, it leaves the game as shipped and says so on screen.


Install
-------

1. Find the game folder: in Steam, right-click Okami HD, then Manage >
   Browse local files. It is the folder with okami.exe in it.
2. Copy DINPUT8.dll into that folder.
3. Start the game. A short notice at the top left shows the frame rate.

okami_hackfix.ini is optional. Copy it in as well if you want to change a
setting; the patch works the same without it.


In game
-------

The game starts at 120 fps. F9 switches between the patch's frame rate and
30 fps, the game's own timing, and a notice shows the change for a moment.
The game starts next time in the one you last picked; the patch saves it in
okami_hackfix.ini, which it creates in the game folder if it is not there.

F9 changes the timing only. The visual upgrades stay as they were set when
the game started.

To play at another frame rate, set TargetFps in okami_hackfix.ini and restart
the game:

  TargetFps=-1    follow DefaultFps: 120 fps, or 60 with DefaultFps=60
                  (default)
  TargetFps=144   that many fps: any number from 30 to 1000
  TargetFps=0     uncapped, for a VRR display or a frame limiter of your own

- Dips do not slow the game down as long as it stays above 30 fps. Below 30
  it runs in slow motion.
- A G-Sync / FreeSync / VRR display gives the smoothest result. On other
  displays, pick a rate the display can show and your PC can hold.
- Frame generation (for example NVIDIA Smooth Motion) is best left off.

VariableDt=0 brings back the fixed modes of the earlier versions: F9 then
cycles 30 -> 60 -> 120, and TargetFps is not used. In those modes the game
advances one step per frame, so if it drops below the rate you picked, or a
frame limiter holds it there, the whole game slows down.


Settings (okami_hackfix.ini)
----------------------------

The file in this zip lists the settings, with their defaults:

  DefaultFps     the rate the game starts at: 30, 60 or 120 (default 120;
                 F9 updates it)
  VariableDt     1 = the right speed at any frame rate (default); 0 = the
                 fixed 30, 60 and 120 modes of the earlier versions
  TargetFps      the frame rate limit with VariableDt=1: -1 = follow
                 DefaultFps (default), 0 = uncapped, or 30 to 1000
  ToggleKey      the key that changes the rate (F9; None turns it off)
  RequireFocus   the key only works while the game window is in front
  Beep           a system beep when the rate changes
  SyncInterval   0 = the patch paces frames (best with VRR); 1 = wait for
                 the display's refresh, for a fixed-rate display in a window
  DrawDistance   1 = as shipped; 2 to 6 = draw scenery and objects that many
                 times farther, and bring them, items and villagers out that
                 much farther (costs frame time; the area's fog still hides
                 what is past its end). 2 is recommended: it brings in the
                 grass, scenery and objects that otherwise pop in near you.
                 0 = auto: out to where the area's fog hides them
  DrawDistanceMax  how far auto reaches at most (32767 by default)
  DrawDistanceKey  a key that cycles DrawDistance 1 to 6 and auto in game,
                 with a notice, and saves it (None by default)
  PopInRoom      1 = while DrawDistance is not 1, areas load with room for
                 the scenery it brings out; the engine's object memory is
                 128 MB instead of 64 for it (default; read at the start).
                 0 = as shipped
  SkipIntro      1 = skip the logos at the start (default); 0 = show them
  FastLoading    1 = loading screens last only as long as the loading
                 takes (default); 0 = at the frame rate
  NativeResolution  1 = above 4K, the highest resolution is your display's
                 own (default); 0 = 3840 x 2160 at most, as shipped
  AudioBufferMs  how much sound is queued ahead, in milliseconds: 0 = as
                 shipped (67); 33 plays sounds about 33 ms sooner. Raise
                 it or set 0 if you hear crackling
  SincResampler  1 = clearer effects and voices (a better sample rate
                 conversion than the game's); 0 = as shipped (default)
  ProxyDll       another mod's DINPUT8.dll to load as well (see below)

The sound fixes (stereo position, pitch and music fades) are always on.


Visual upgrades
---------------

All nine are on by default. To get the original look back, set any of them
to 0 in okami_hackfix.ini and restart the game.

  PlayerContactShadow   Amaterasu's ground shadow shrinks a little in a jump
  AdaptiveBrushCurves   long, curved brush strokes look smoother on screen;
                        what the game recognizes is unchanged
  DenserGrass           adds a smaller companion to the grass you see
  PainterlyWater        moving brush strokes on many rivers, lakes and seas
                        (uses D3DCompiler_47.dll, which comes with Windows)
  SwimRipples           a wider wash behind Amaterasu while swimming
  WindGusts             gusts that lean trees, bushes, grass and flowers.
                        WindStrength sets how far, in percent (0 to 200,
                        default 100)
  SmoothShores          rounds the sharp corners of the waves along shores
  DriftingPetals        cherry petals or leaves drift by in seven more
                        areas, once they are restored
  SceneryAtScreenEdges  loads plants farther toward the corners of the view.
                        It only applies with DrawDistance=0 and PopInRoom=1


Other mods
----------

ReShade and its add-ons (RenoDX and ReLimiter included) and the Steam overlay
work alongside the patch. To let ReLimiter or another limiter set the frame
rate, use TargetFps=0.

Recommended pairing: RenoDX for Okami HD on Nexus Mods
(https://www.nexusmods.com/okamihd/mods/11) adds native HDR10 with separate
HUD brightness, NVIDIA DLSS/DLAA, painterly Living World Lighting, live
GPU-repainted textures, and 3D ground cover. With WindGusts=1, the same gusts
automatically drive RenoDX's 3D ground cover.

If another mod also comes as a DINPUT8.dll, rename that mod's file (for
example to dinput8_other.dll), put both files in the game folder, and set
ProxyDll=dinput8_other.dll in okami_hackfix.ini.


Steam Deck and Linux (Proton)
-----------------------------

Not tested. Proton loads its own dinput8 unless told otherwise, so set the
game's launch options in Steam to:

  WINEDLLOVERRIDES="dinput8=n,b" %command%


Uninstall
---------

Delete DINPUT8.dll from the game folder, and okami_hackfix.ini and
okami_hackfix.log if they are there. The patch changes nothing on disk, so
nothing else needs undoing, and Steam's "Verify integrity of game files"
has nothing to repair.


If something looks wrong
------------------------

- A red notice at start-up means part of the patch did not go in, or the
  game version was not recognised. The game still runs. If the version was
  not recognised, it runs as shipped at 30. If part did not go in, that part
  may run too fast above 30 fps, or a visual upgrade may be missing;
  okami_hackfix.log says which.
- Something animating too fast or too slow: press F9 to compare with the
  game's own 30 fps timing. A few animations may still run at the wrong
  speed; reports help.
- Something looks different from the original: set the visual upgrades to 0
  one at a time to find which one it is.
- Crackling sound: set AudioBufferMs=0 if you changed it.
- With a report, include okami_hackfix.log from the game folder. It records
  what the patch found and changed at start-up.


License
-------

MIT; see LICENSE.txt.
