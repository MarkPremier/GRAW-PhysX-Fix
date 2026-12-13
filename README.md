# GRAW PhysX Compatibility Shim

A drop-in replacement `PhysXLoader.dll` that lets **Ghost Recon Advanced
Warfighter (GRAW 1)** run its AGEIA PhysX effects on a modern PC without a
PhysX PPU card. It stops the game crashing on explosions and brings back the
PPU-only explosion debris, simulated on the CPU.

**[Download v127](https://github.com/MarkPremier/GRAW-PhysX-Fix/releases/download/v127/GRAW-PhysX-Fix-v127.zip)** · Latest stable release

The ready-to-use zip (the DLL, `PhysXShim.ini`, a 4 GB patch
script for `graw.exe` and `INSTALL.txt`) is on the
[Releases page](https://github.com/MarkPremier/GRAW-PhysX-Fix/releases).
No Visual Studio needed.

The shim can build native triangle ground from collision GRAW loads at
runtime. A local collision export can also provide native triangle ground on
the first blast when GRAW starts with a new bake. See the
[recorder guide](tools/ppu-recorder/README.md#optional-level-collision-preload)
to prepare an optional export from your own GRAW session.

## Why this is needed

GRAW was built against AGEIA PhysX SDK **2.3.3** and expects an AGEIA PPU card.
Most of its physics (rigid bodies) exists in both hardware and software form, so
NVIDIA's legacy PhysX runtime can run it on the CPU once the game is told a PPU
is present. **Fluids are different.** In SDK 2.3.3 the particle-fluid solver
existed only on the PPU, so `createFluid()` returns NULL on a software scene and
the game crashes on the first grenade. The fluid is what draws the cloud of
small debris flecks thrown out by every grenade and rocket.

## What the shim does

1. **Loads NVIDIA's legacy `PhysXCore.dll` v2.3.3** and forwards the game's
   `Nx*`/`Np*` calls.
2. **Fakes PPU presence** (`getHWVersion`) so the game enables its PhysX effects.
3. **Redirects hardware scenes to software** (CPU physics).
4. **Simulates the debris on NVIDIA's PhysX 2.8.3 CPU fluid solver.** Each
   explosion gets its own small 2.8.3 fluid scene, and the shim fills the
   game's particle render buffer from it. Since v50 each scene steps on its
   own thread: a step starts at the end of the game's physics tick and is
   collected at the start of the next one, so it runs during the rest of the
   game's frame instead of holding it up.
5. **Gives the debris the surroundings the AGEIA card gave it.** By default
   (`Style=card`, v74-v86b) the debris is thrown the way GRAW's own emitter
   asks (4000 flecks a second for 0.45 s over a half sphere, at the speed
   measured in PPU footage), and it collides with what the game prepared for
   the card:
   - the triangles GRAW bakes for the card's fluid around each blast (roads,
     kerbs, cars, posts), turned into the debris scene's frame;
   - copies of the game's static boxes and capsules, and of its flying chunks;
   - where the bake has no ground (the road beside some kerbs), the level's own
     ground triangles, lined up with the game's ground rays and joined to the
     bake with no step at the seam (v86);
   - it slides out and settles the way the card's debris did: almost no
     friction, no bounce, and air drag (v64-v72), stepped 120 times a second.

   In v125 the starting positions follow measurements of the PhysX 2.8.3
   software emitter. Flecks can start on either side of the centre in open
   space. The shim checks for obstructions before accepting each position.
   GRAW controls opacity by age. Hand-grenade flecks start fading in after
   0.63 s and reach full effect opacity at 2.41 s. Launcher flecks start
   visible. The exact distribution on the earlier AGEIA card is unverified.

   The older `ball` and `stream` styles instead rebuild the surroundings from
   ray tests. GRAW's level geometry isn't in any PhysX scene, so they scan the
   area around each blast with the game's own ray tests, out to 10 m:
   - ground, steps and kerbs become boxes;
   - slopes and sloped roofs become tilted slabs;
   - balconies and overhangs become floating slabs, with open space kept underneath;
   - walls are found with horizontal rays;
   - objects such as cars are scanned at a finer size;
   - since v50, sloped ground is built from **cooked convex pieces** whose
     top corners are the surface sampled at each cell corner. Neighbouring
     pieces share corners, so there are no steps or ridges for debris to
     catch on. Since v51 sloped roofs and balconies get the same treatment.
     If cooking isn't available, slopes stay tilted boxes.
   - since v51, **the game's own flying chunks collide with the debris.**
     Explosion chunks, ragdolls and loose props are real PhysX 2.3.3
     actors. Each game scene is read right after its own step, and the
     moving actors within 12 m of a blast are copied into its debris scene
     as kinematic boxes, spheres, capsules or cooked convex shapes, which
     follow the chunks every step. v56 added capsules, though GRAW's
     characters and ragdolls turned out to be almost never PhysX capsules
     (v57's shape census: 0-1 capsules among 200-600 moving actors).
     Chunks that have come to rest are no longer moved every step. GRAW's physics scenes are offset from the world by
     an offset; the shim measures it from the chunks that appear around
     the first explosions (v54), so collision starts after two or three
     blasts and then stays on for the whole map (v57). Triggers and shapes the game itself
     doesn't collide with are not copied (v55). Debris
     bounces off them and piles against them where they land. Scan rays
     that hit a chunk are cast again from beneath it, so chunks no longer
     become phantom walls.

   The scan is spread over the first few frames, rechecked once the blast's
   own flying chunks have moved away, and reused for repeat hits on the same
   spot. Since v59 that includes the part needed before the debris can spawn:
   it runs in stages of about 2 ms a frame instead of 3–7 ms in one go on the
   explosion's frame, so the debris appears a frame or a few later. A reused
  scan is rebuilt over frames too (v61). A safety
   floor at street level catches anything the scan misses.
6. **Draws debris the way the game's effect files describe it.** It uses the
   effect's own opacity and colour curves, which run from birth to death as
   authored. It also draws each burst coming out of the exact impact point.
7. **Cleans up finished bursts on a background thread**, and reuses their
   physics scenes, so debris disappearing doesn't cause a stutter.
8. **Guards against faults** with a vectored exception handler and an abort
   handler, and logs to `PhysXShim.log` in the game folder. Since v50 the log
   also shows the game's free address space every 10 seconds.

If PhysX 2.8.3 isn't installed, debris falls back to a simpler built-in
simulation (v44): ballistic particles that bounce off level geometry using
engine ray tests.

## Requirements

- **NVIDIA PhysX Legacy System Software**, which provides:
  - `...\NVIDIA Corporation\PhysX\Engine\v2.3.3\PhysXCore.dll` (required);
  - `...\Engine\v2.8.3\PhysXCore.dll` and `...\PhysX\Common\cudart32_65.dll`
    (for the 2.8.3 debris).
- GRAW 1 (32-bit). The shim is a 32-bit DLL.

## Install

The release zip's `INSTALL.txt` has the same steps.

1. In the GRAW folder, back up the original `PhysXLoader.dll` by renaming it to
   `PhysXLoader.dll.original`.
2. Copy `PhysXLoader.dll` and `PhysXShim.ini` into the game folder, next to
   `graw.exe`.
3. In `context.xml`, make sure the physics line has `novodex="hardware"`.
4. Recommended: run `release\Enable-4GB.cmd` from the game folder (copy it
   and `Enable-4GB.ps1` there first). See *4 GB patch* below.
5. Launch the game. `PhysXShim.log` appears in the game folder.

**Upgrading from an earlier release?** Keep your original backup and replace
the shim DLL. To keep a customised INI and use the new shared pool, set
`SharedParticleCap=1` under `[Debris]`. An explicit `0` keeps independent bursts.

**To roll back**, delete the shim `PhysXLoader.dll` and `PhysXShim.ini`, then
rename `PhysXLoader.dll.original` back to `PhysXLoader.dll`. If you ran the
4 GB patch, copy `graw.exe.bak` over `graw.exe`.

## Settings (`PhysXShim.ini`)

Edit it in Notepad. Changes take effect the next time the game starts. If the
file is missing, the shim writes one with the defaults. The log's `settings:`
line shows the values in use.

| Setting | Default | Effect |
|---|---|---|
| `DebrisCount` | 1800 | Particles per explosion (100–3000). More looks denser and costs more CPU. |
| `SharedParticleCap` | 1 | In card mode, overlapping bursts in the same GRAW fluid share its particle limit. `1` discards excess flecks, so rapid follow-ups can look sparser. `0` gives each burst its own budget. `2` waits for free slots and can emit flecks several seconds later, as observed in PhysX 2.6.4 and 2.8.3 software tests. The original PPU's overflow behaviour remains unverified. |
| `SizeScale` | 1.0 | Fleck size. 1.0 is the game's own 9 cm flecks. |
| `ThrowScale` | 1.0 | Launch speed multiplier. In card mode it scales `SpeedCap` up to the cap. |
| `SpeedCap` | 8.64 | Debris speed limit in m/s and the default launch speed in card mode. Set to 0 to use the converted emitter speed. |
| `Color` | game | `game` uses the effect's own colour (grey darkening to near-black); `red` is a test tint; `RRGGBB` holds a fixed colour, e.g. `201810`. |
| `GroundStickiness` | 0.008 | How firmly debris stays where it lands on flat ground (0–1). Lower values slide further. 0.008 flows out like on the AGEIA card; 0.9 was v63. |
| `Bounce` | 0 | How much debris bounces off the ground (0–1). 0 is like the card. |
| `Damping` | 0.3 | How quickly debris slows down in the air and while sliding (0–5, per second). |
| `LauncherContact` | 1 | In card mode, use the launcher contact profile fitted to hardware footage. It uses GRAW’s 0.60 damping and CPU solver values for static bounce and stickiness. Set to 0 to use the general debris settings. |
| `HandGrenade` | lift | Hand grenade debris in card mode. `lift` uses an upward acceleration and horizontal spread fitted to hardware footage. `launcher` uses the launcher’s throw and contact profile. `general` uses the full throw with the general debris settings. |
| `HandGrenadeSpread` | 0.55 | Sideways throw with `HandGrenade=lift` (0.1–1). Higher spreads the flecks wider across walls and the ground. 0.37 was v111. |
| `RaisedColliders` | 0 | Not on the original card (off keeps it authentic). Set to 1 and grenade and launcher debris also collide with raised surfaces the game's own rays find near the blast, such as car roofs and bonnets, which are missing from the level data the debris otherwise uses. Built from 0.5 m boxes. |
| `HandGrenadeUpright` | 0 | Keep GRAW's emitter direction, including sideways and downward directions. Set to 1 to aim low hand-grenade effects upright unless a nearby wall matches their direction. |
| `Gpu` | 0 | Experimental. Set to 1 to run grenade and launcher debris on an NVIDIA GPU (one that still runs 32-bit CUDA) when the burst lands on verified level triangles. Other bursts, and PCs without GPU PhysX, stay on the CPU. The log says where each burst ran. |
| `SettleSpeed` | 0.3 | A fleck on the ground slower than this (m/s) stops where it is. 0 = off. |
| `CreepSpeed` | 1.0 | A slow fleck that a shallow slope keeps moving stops too, so debris doesn't drain into the road's dips. 0 = off. |
| `SlideStickiness` | 0.1 | Stickiness on moving pieces mirrored into the debris scene (0–1). |
| `ChunkCollision` | 1 | 1 = debris collides with moving objects. Card debris uses the objects GRAW mirrored into its fluid scene. 0 = off. |
| `ChunkBounce` | 0.1 | How much debris bounces off flying chunks (0–1). |
| `StepRate` | 120 | Debris physics steps per second (60–240). Higher gives finer kerb and car collisions and costs more CPU. |
| `Style` | card | `card` builds native ground from GRAW’s baked collision and aligned live level geometry, and uses the shapes GRAW mirrors into the debris scene. `ball` and `stream` use the older ray-mapped paths. |
| `LevelMesh` | 1 | 1 = debris collides with the game's baked triangles, the level triangles and the static shapes. 0 = the v68 ground built from ray tests. |
| `CardFill` | 1 | In card mode, fills missing ground and walls and skips raised bake strips where GRAW confirms continuous ground underneath. Level collision aligns to GRAW's mirrored shapes when they give a unique match. 0 uses the bake and its mirrors. |
| `Stairs` | 1 | Card mode: GRAW's physics has smooth ramps where stairs are drawn (the embassy monument). 1 = debris tumbles down steps cut from those ramps (v89; the AGEIA card had the ramp). 0 = the ramp, as the game has it. |
| `StairRise` | 0.25 | Height of one cut step in metres (0.10-0.50); each ramp's height is split evenly. |
| `[Effects] PhysXHitRange` | -1 | Bullet hits' PhysX effects (the sandbag fluid) spawn only within this many metres of the point the game measures from. -1 = the game's own 30 m (`max_dist="3000"`), 0 = any distance, N = N metres (v89f). |
| `[Effects] DustFall` | 1 | The embassy's PhysX dust fall (Mission 3). 1 = shown, as on the AGEIA card; 0 = not shown, as without a PhysX card (the game has no plain version of it) (v89i). |
| `[Effects] DustFallSize` | 1.5 | Multiplies the embassy dust fall's sprite size (0.1–50; 1 = as authored). Default 1.5 since v89q, a little easier to see (v89k). |
| `[Effects] GroundDebrisRange` | 0 | Sets a minimum spawn distance in metres for placed rubble, loose rubbish and paper flyers in GRAW 1.35. Use 60 with the [matching material overrides](tools/ppu-recorder/README.md#ground-debris-draw-distance). |
| `[Diagnostics] Profile` | 0 | 1 = every 10 s, log where the game thread's time goes (by module) and its top hot spots. |
| `[Diagnostics] PhysXTrace` | 0 | 1 = every 30 s, log how often the game calls each PhysX scene/actor/SDK function and the shim's fluid functions, by calling module. Adds overhead; for diagnosis only. |

## Build

From an "x86 Native Tools Command Prompt for VS" run `build.bat`, or:

```
cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll ^
   /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86
```

It must be built as 32-bit (`/MACHINE:X86`). Deeper tuning constants
(`F28_*` for the scan and fluid, `ENABLE_PHYSX28_FLUID` to force the v44
fallback) are at the top of `PhysXLoader.cpp`.

## Notes

- **Background stepping (v50).** PhysX 2.8 refuses SDK-level calls such as
  creating a scene or a convex mesh while any scene is mid-step ("WriteLock is
  still acquired"). So each tick first collects every step, then creates,
  maps and draws, and only then starts the next steps. Convex meshes of
  released pieces wait in a queue until that safe point. In probe16, six
  bursts kept the game thread busy for 5.8 ms per frame when stepped in line,
  and 2.4 ms in the background, with only 4 ms of other work per frame.
- **Late steps aren't waited for (v60).** Collecting a step used to block
  until it finished, which on busy spots (many boxes and chunk copies) cost
  the game 3–10 ms now and then. Now the tick only collects the steps that
  have finished (`fetchResults` with block off). A late burst is drawn from
  its previous step for that frame and is otherwise left alone: no stream,
  scan, chunk moves or new step until it's collected. Only SDK-level work
  (a new scene, a convex mesh, releasing a scene) still waits for every step
  in flight. The log counts both per burst.
- **Cooked slopes (v50).** Pieces are cooked with the installed
  `Engine\v2.8.3\PhysXCooking.dll`, at 0.06 ms each, and are kinematic, so
  the fluid's low "slide" stickiness applies to them. In probe16, 2.5 times
  more debris slid past a bend in a slope than with tilted boxes, and none
  fell through. Overlapping the pieces made it worse.
- **PhysX 2.3.3 layouts (v51).** There are no 2.3.3 headers and the core has
  no RTTI. Its vtables were found from the addresses the constructors write,
  and each function's argument size was read from its `ret N`. Those sizes
  were aligned against the method lists of the 2.2.0 and 2.6.4 headers, then
  the getters were disassembled to confirm them. Used slots:
  - actor: 9 getGlobalPose, 19/20 getNbShapes/getShapes, 25 readActorFlag,
    26 isDynamic;
  - scene: 27/28 getNbActors/getActors, 81 simulate, 83 fetchResults;
  - shape: 6 getFlag, 10 getLocalPose;
  - box: 34 getDimensions;
  - sphere: 34 getRadius;
  - capsule: 35 getRadius, 37 getHeight;
  - convex: 34 getConvexMesh;
  - convex mesh: 2–5 getCount/getFormat/getBase/getStride.

  Every object's vtable address is checked against NVIDIA's 2.3.3 build
  before use, and chunk collision switches off with a log line if one
  doesn't match.
- **Scene offset (v54).** GRAW's physics scenes don't share the world's
  origin: on the test map physics = world − (159.8, −367.8, 0). (A v54
  test seemed to show it change after a reload; that was a false
  measurement, see v57 below.) After each blast, the actors that appeared within
  0.7 s are the blast's chunks; blast point minus their median position is
  one estimate of the offset. Once two estimates agree within 2 m, the
  median is used and collision switches on (log: `chunk collision ACTIVE`).
  The two estimates must come from blast points at least 3 m apart.
- **New scenes are not map loads (v57).** GRAW creates a PhysX scene for
  every new debris effect, about one every 10 s in a firefight. v54–v56
  restarted the measurement on each one, losing collision for later blasts.
  A scene's own first actors also sit at its origin, so measuring right
  after it appears gives the blast point itself as the "offset"; two blasts
  on one spot could agree on that and put the copied chunks metres away,
  which left debris hanging in the air. Now new scenes' first 3 s are
  ignored, and after the lock every blast still checks the offset: it only
  changes when two blasts from different spots agree on a new one. On the
  test map it measured (159.8, −367.8, 0) and held for every blast. Scripts are in
  `tools/physx233-re/`.
- **Remembered offsets (v59–v62, retired in v63).** Offsets were saved to
  `PhysXShim.offsets` and reused at start. Since a set's offset depends on
  where it was built (below), that only ever helped at the starting spot;
  v63 no longer reads or writes the file, which can be deleted.
- **The offset moves with the chunk scenes (v61).** It isn't fixed per map:
  GRAW builds its chunk scenes as a set (two or three `createScene` calls
  within a few ms) at the start and again when the fighting moves to another
  area, and each set sits near the blast that triggered it. In the v60 test
  that was (158, −367.8) at the start and (132.2, −376.7) after moving 27 m.
  So the remembered offset only helps at the starting spot. Since v61 a new
  set is noticed, and the first estimate from that set's own scenes (20 or
  more new actors) sets the offset straight away, instead of two agreeing
  estimates from different spots.
- **Offset from the triggering blast (v62).** Each set turned out to sit
  where the blast that made the game build it went off, within about 1 m
  (the spread of the estimates themselves) and at z 0. So the offset is now
  taken from that blast the moment the set appears, and collision works from
  the first grenade in every area. The set's first estimate then averages in,
  or replaces it if it's more than 2 m off. Agreeing estimates are averaged
  (up to 8) instead of ignored, so the offset settles rather than jumping
  between readings 1–2 m apart.
- **An offset per set (v63).** Two sets can be alive at once (v62 test: one
  near x≈132 and one near x≈143, with a blast's chunks in either), so one
  shared offset flipped between them. Now each set has its own: taken from
  its triggering blast, then refined by the estimates whose new actors
  appeared in that set's scenes (agreeing ones averaged, a seed-only offset
  replaced, otherwise two agreeing challengers from different spots).
  Each captured chunk carries its scene's offset. Scenes in no set (one per
  debris effect) use the most recently updated set's offset.
- **4 GB patch.** `graw.exe` is 32-bit and limited to 2 GB of address space
  unless its large-address-aware flag is set. The 2.3.3 and 2.8.3 PhysX
  cores and the CUDA runtime all load into that space. Setting the flag (bit
  `0x20` of the PE file header characteristics, as any "4 GB patch" tool
  does, with a backup) gives it 4 GB on 64-bit Windows. The log's `memory:`
  line shows the headroom. `release/Enable-4GB.cmd` does this for you.

- **Capsule axis (v56).** A PhysX capsule always runs along its shape's
  local Y. Converting a Z-up game pose to the debris scene's Y-up frame
  swaps rows and columns (to stay a proper rotation), which turns the
  shape's Y into Z. So capsule twins get one more 90° turn about local X,
  and the axis lines up again.
- **Stream style (v58).** The effect files describe a point emitter
  (4000 particles/s, a ~90° cone around the emitter's axis, no particle
  interaction). `Style=stream` does the same: the impact point, pushed 15 cm off
  a wall it touches, gets each tick's share via the 2.8.3 fluid's
  `addParticles` (vt[5]) between steps, at the effect's speed ±25%. Without
  particle interaction they can start on one point, which the SPH ball could
  not. In play the stream read as a thinner spray than the ball, so `ball`
  stays the default. The axis the game gives each emitter looks like the
  surface normal of what was hit (straight up on open ground, sideways at walls).
  The chunk twins (v58) are the 256 nearest to that point, ranked every
  tick; a twin stays until its chunk drops below rank 288.
- **Units.** GRAW's world and ray tests use centimetres, Z up. PhysX fluid
  space is metres, and the renderer scales positions by 100.
- **Curve time.** The renderer samples each effect curve at
  t = (B − life) / B, so the life field holds the *remaining* life, as PhysX
  fluids report it. Writing the elapsed age instead runs every curve backwards.
- **No GPU PhysX.** SDK 2.3.3 predates CUDA PhysX, and the debris runs on the
  CPU.

## Layout

| Path | Purpose |
|---|---|
| `PhysXLoader.cpp` | Full annotated source of the shim |
| `PhysXLoader.def` | Export definitions (must match the original loader) |
| `PhysXShim.ini` | Default settings file |
| `build.bat` | One-step MSVC build |
| `release/` | `INSTALL.txt` and the `graw.exe` 4 GB patch script that go in the release zip |
| `tools/physx233-re/` | Scripts that mapped the PhysX 2.3.3 vtables (argument-size alignment against the 2.2.0/2.6.4 headers, then disassembly of the getters) |
| `tools/physx28-probe/` | Standalone test programs behind each design decision (2.8.3 fluids alongside 2.3.3, box collision, costs, adhesion, kinematic slopes, background clean-up; probe16: background stepping and cooked convex slopes) |
