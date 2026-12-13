# Handoff notes for coding agents (Codex, Claude, ...)

Read this first. It covers how the fix works, how to build and test it, the binary
facts we rely on, and where the work stands. User-facing docs are `README.md` and
`release/INSTALL.txt`.

## Ground rules

- **Commits:** author `Mark P <95424852+MarkPremier@users.noreply.github.com>`. Never put
  the owner's real e-mail address in commits, files or requests.
- **Pushing:** don't push, tag or make GitHub releases unless the owner asks.
  The repo is `MarkPremier/GRAW-PhysX-Fix`. The latest release is
  v127 (2026-12-13, SharedParticleCap=1, Gpu=0). v104 and v106 are prereleases. The zip is built from
  PhysXLoader.dll, PhysXShim.ini and release/*.
- **Settings to keep (v75, owner-approved):**
  - `Style=card`: GRAW's own emitter, run as the card ran it.
  - Throw speed `SpeedCap` 8.64 m/s, measured from the owner's PPU video. Owner: "looks a
    lot better". 4.32 "clumped too close"; 6 was v74b.
  - The v72 settle rule.
  - Ground: the game's PPU bake soup, then level triangles, then static shapes. Card mode
    (v82+) uses the bake + mirrored shapes; v86 fills only the bake's holes with level ground.
- **The goal:** debris that looks like GRAW on a real AGEIA PPU (see the screenshots and
  video the owner supplied). Dense, it slides and flows out across the ground, stops only
  against kerbs and objects, no bounce, no swarming or square/strip artifacts. The owner
  has no PPU card.

## v90: budget the extra ground setup (2026-12-08)

- Installed locally as `PhysXLoader.real.dll`. Rollback is
  `PhysXLoader.real.dll.v89q`. The release remains v89q.
- The Guardrail 9 shot at (110.63, −384.60) in the 23:55:24 v89q session took
  210.1 ms in setup. Several wide registrations ran on the same fetch, then the
  721-ray fallback added 52.7 ms on that fetch.
- v90 starts the burst using the bake and a cached level fit where available.
  Missing ground is prepared while the burst runs. Supplementary raycasts stay
  on the game thread with a 2.5 ms work allowance shared by bursts on that scene
  fetch. Integer fit samples can be reused by the 1 m fallback grid. Wide fits
  run on worker-owned copies, with at most two queued at once. The game thread
  polls the results and rejects any fit whose level scene has changed.
- The final triangle assembly and prism cooking still run on the game thread.
  Prism cooking keeps its existing per-tick budget. Cold areas get supplemental
  collision later than v89q. Game-based testing of the first flecks in the
  affected spot is pending.
- The x86 harness (`%TEMP%\graw-v90-review\ground-budget.cpp`) reproduced a flat
  registration failure at the same coordinates with simulated 73 μs game rays.
  It used 1,502 game rays and produced the same 1,310 fallback triangles as the
  synchronous builder. The largest work slice was 2.56 ms, and final mesh build
  was 1.12 ms. It also tested scene replacement and worker cleanup after a burst
  is cancelled. Look for `ground fit on worker` and `deferred ground setup` when
  testing in the game.

## v91: stitch verified ground seams (2026-12-08)

- Installed locally as `PhysXLoader.real.dll`. Rollback is
  `PhysXLoader.real.dll.v90`.
- `StitchGround28` checks the join after hole clipping and before stair
  conversion and prism cooking. A fill corner may move vertically by up to
  8 mm to meet an adjoining or overlapping ground face. Two game rays on
  opposite sides must agree with that face to within 1.5 mm, accounting for
  slope. Shared fill vertex copies move together. The baked triangles are
  kept as supplied, and the pass leaves gaps where the rays find no ground.
  It starts near the impact and uses a 12-check limit and a 2 ms target.
- The x86 runtime probe in `%TEMP%\graw-v91-review\seam-stitch.cpp` sent 256
  flecks at an artificial 8 mm lip. Before the pass 0 crossed. With the pass
  all crossed in bake/fill, fill/fill and overlapping-triangle fixtures. A
  genuine 8 mm lip and a 100 mm kerb still stopped them.
- A replay of the kept Guardrail 9 mesh for bake 3, with ground rays simulated
  from the captured geometry, stitched 12 corners and retained the same
  sampled coverage. The earlier 2 cm neighbour scan included ordinary slopes.
  With slope removed from that measurement, the steepest fill-to-fill change
  in the bake 3 sample fell from 2.2 to 1.7 mm. Gameplay testing is pending.

## v92: resume drawing settled flecks after impacts (2026-12-08)

- Installed locally as `PhysXLoader.real.dll`. Rollback is
  `PhysXLoader.real.dll.v91`.
- `TickBurst28` keeps the previous simulated position and speed of each held
  fleck. A sharp speed gain or sudden displacement can release it when that
  previous position was within 30 cm of the draw position. This covers a hit
  that moves the simulated fleck outside the old release radius in one step.
  Displacement also catches a PhysX contact that moves a fleck without adding
  appreciable velocity. The threshold allows for gravity and small position
  corrections. The existing slide and stop settings are preserved.
- The x86 `settled-impact.cpp` probe in `%TEMP%\graw-v92-review` simulated a
  10 cm stationary kerb and a moving kinematic chunk. The fleck stayed parked
  at the kerb. The chunk moved another fleck from 28.0 to 31.2 cm from its draw
  position in one update with zero reported horizontal velocity. The next
  draw used the simulated position. A nearby shove, a sudden speed gain, and
  the old nearby release also passed. Gradual drift and a later distant hit
  stayed held. Gameplay testing is pending.

## v93: optional shared debris pool (2026-12-08)

- Installed locally as `PhysXLoader.real.dll`, with `[Debris] SharedParticleCap=1`
  in the game INI for testing. The shipped INI and the built-in default leave it
  off. Both installed files have a `.v92` rollback copy.
- In card mode, grenade and launcher bursts share the live fleck limit from
  their original GRAW fluid descriptor (2,000 for the recorded debris fluid).
  Both the initial batch and each streamed batch check the same limit. Active
  particles keep their slots until expiry, including those outside the draw
  buffer or awaiting a late physics step. Emissions due while the pool is full
  are dropped. Emissions from another fluid get their own budget.
- The x86 PhysX 2.8.3 harness at `%TEMP%\graw-v93-review\shared-pool.cpp` ran
  three overlapping blasts in one fluid. With the cap enabled it admitted
  1,800, 200 and zero while a separate fluid emitted 1,800. It verified the
  2,000 peak in both simulation and render counts, cleanup of the empty
  third burst, and a full 1,800 from a later shot after expiry. With the cap
  disabled all three emitted 1,800. The card's eviction or drop policy still
  needs a repeat-blast comparison on original hardware.
- The v89q Guardrail 9 recording `PhysXRecord-20261207-235524.bin` is a useful
  replay reference. It reached 3,600 live flecks in one GRAW fluid before this
  change. For a v93 retest, use the launcher for two quick shots and look for
  `shared particle cap 2000 skipped ... emission slots` in the shim log.

## v127 release (2026-12-13)

- The owner selected SharedParticleCap=1 locally and for release. Mode 2 restarted
  streams after older flecks expired. Mode 1 kept all seven v126 streams
  within 0.45 s. The DLL change leaves all settings alone.
- Before merging supplemental static faces, CardWallPrepare28 checks the
  actual projected triangles against the 15 m radius. This excludes a
  roughly 391 m long diagonal wall that passed the bounding box check.
  Large faces crossing or enclosing the radius are kept.
- CardGroundDraw28 uses the local floor grid at the fleck's own XY on
  verified level ground. A miss retains game-ray recovery. Bake-only and
  fallback scenes retain their old behaviour. No change to step-down gravity.
- In PhysXRecord-20261213-180211.bin, emitter 7 at +0.897 s, the 40 cm cell
  centre was on the pavement while a fleck at (67.8279, -7.93488) was still
  on the road. Offline with the saved level and bake, using mesh rays as
  game rays, that sample went from 12.393 cm lift to none. At emitters 3
  and 7 with small safety-plane variations, three convex cook errors across
  seven trials became zero. The v127 live run with the pool off had seven
  native bursts, no failed hulls and no logged lifts. The owner then turned
  mode 1 back on. The packaged INI and missing-key default both use 1.
  Preserve explicit settings on upgrade. Keep the v126 DLL for rollback.
- Added kerb, gap and face range checks to tools/hand-grenade-test/hg.cpp.
  Regenerate fixture.cpp before building. The separate Guardrail street,
  wall, 10 cm kerb and captured raised-edge replays passed on CPU.

## v126 local test build (2026-12-13)

- Local SharedParticleCap=2. Default 0 keeps independent streams. Mode 1
  retains v93 discard behaviour. Mode 2 waits for slots in the same game
  fluid and resumes at the configured emitter rate. Existing flecks keep
  their own age. Releasing or replacing the source emitter cancels only
  pending births. Each burst still uses its own 2.8.3 collision scene.
- With a 2,000 limit, 2.6.4 and 2.8.3 software each peaked at 1,999 live.
  With emitters one second apart, the second initially added 199. It resumed
  as the first group expired and reached 1,800. This is an approximation
  of the observed budget and rate. The 2.3.3 PPU remains unverified.
- The hand-grenade-test fixture covers all three modes, 60/120 Hz frames,
  separate fluid budgets, a third burst starting with no space, fresh
  lifetime on resume, emitter release and serial reuse. Rerun make-fixture.py
  before build.cmd, hg.exe and emission.exe. In-game check pending.
- Look for shared pool waiting, shared pool resumed or shared pool emitter
  ended in PhysXShim.log. Only overlapping emitters sharing one GRAW fluid
  will compete. Rollback files PhysXLoader.real.dll.v125 and PhysXShim.ini.v125.

## v125 local test build (2026-12-13)

- Compared the captured constant-flow settings with the native PhysX 2.8.3
  CPU emitter in free space. This is a later SDK than GRAW's 2.3.3 PPU.
  With 1,800 particles, 4,000/s, 120 Hz and 8.64 m/s, native randomPos
  spans both signs of the emitter axis. Native 47.5% behind the centre,
  v124 0%, v125 47.4% (0.1 mm tolerance). Mean axial offset was 3.58 cm
  native, 44.91 cm v124, 4.34 cm v125. With randomPos zero, both have
  mean 3.39 cm. Emission slot i of n in a substep starts i/(n+1) of a
  step forward. The existing uniform polar angle was already close.
- Card mode now uses the game's rotation for position jitter, including
  the full lateral randomPos for the hand effect. HandGrenadeSpread still
  scales horizontal velocity. Position choices that cross geometry try the
  opposite offset and bounded retries. Each burst owns its nearby box list.
  A rear wall found by a game ray but missing on the mesh ray keeps the
  forward-only constraint for that burst. No new collision surfaces.
- The first simulation step counts the initial particles once. At 120 Hz
  the first three totals are 33, 66, 100 and tick 54 reaches 1,800.
  The renderer already handles opacity from each fleck's remaining life.
  The hand effect starts fading in at age 0.63204 s and reaches 220 at
  2.40926 s. Launcher starts at 220. No extra rendering delay.
- Local HandGrenadeUpright=0 restores GRAW's direction, including sideways
  and downward. Hand lift, velocity spread, contact, GPU, shared cap and
  embassy settings unchanged. Backups PhysXLoader.real.dll.v124 and
  PhysXShim.ini.v124. Local gameplay verification pending.
- In tools/hand-grenade-test run python make-fixture.py, build.cmd, then
  emission.exe and hg.exe. Both passed. Covers native scatter and staggering,
  wall, floor and box rejection, tilt, frame grouping (60/120 Hz), writeback
  ages against XML keys, late ground refresh and ground alignment.

## v124: optional HandGrenadeUpright (Claude, 2026-12-13; local test, not pushed)

- Owner: v123's hand grenade looked too full: debris already on the ground, then the airborne flecks landing on it. Not caused by v123. The recorder shows 1800 flecks per blast in both v122 and v123. The difference is the game's emitter axis.
  - Upright grenades get axis (0,0,1): 0-12% of flecks on the ground at +0.25 s.
  - A grenade lying on its side gets a sideways or slightly downward axis, for example (0.88,-0.46,-0.13), (-0.15,-0.95,-0.26) or (0.98,0,0.20): 30-58% on the ground at +0.25 s, and 94% for (0.20,0.03,-0.98) in the 9 Dec recording.
  - Half of the 90-degree cone starts in the ground and slides out at once. The card was given the same axis and rule, so this is probably authentic. No footage of a sideways grenade exists.
- `[Debris] HandGrenadeUpright` (default 0). With 1, a card-mode hand grenade (speed 540) that goes off within 0.5 m of the floor with axis z < 0.9 is aimed at (0,0,1).
  - Exception: when the axis's horizontal part points out of a wall from the blast's wall hits (`aimN`, dot > 0.7), the game's axis is kept.
  - Log lines: `hand grenade on the ground, axis (...) -> straight up` or `hand grenade against a wall, game axis kept`.
- Installed with HandGrenadeUpright=1 in the game INI (backup `PhysXShim.ini.v123`). The v123 DLL is in `PhysXLoader.real.dll.v123`.

## v123 local test build (2026-12-13)

- Installed as `PhysXLoader.real.dll`, with v122 in `PhysXLoader.real.dll.v122`.
  The recorder and INI are unchanged. No release. Gameplay verification is pending.
- In `PhysXRecord-20261209-232112.bin`, emitter 3, an old scene snapshot aligned
  at X −53.385 m by seven mirrors to six. That placement failed six of the wider
  floor checks but v122 still used 890 of its triangles. The fresh snapshot
  aligned at X −83.385 m by 15 to seven and passed all 16 available samples.
- Card debris now rejects a placement with more than two mismatches before
  filling gaps or caching the offset. The shim requests one early reread per
  affected burst at the scene's next completed fetch, even with an unchanged
  static actor count. It preserves GRAW's bake while waiting. Sparse consistent
  samples can still support a combined floor. Look for
  `rejected conflicting ground alignment` followed by `live level ground verified`.
- When rebuilding an active fluid, verify the new particle IDs against the seed
  rows before restoring draw heights and falling speeds. Recheck settled flecks
  against the new contacts. If ID mapping fails, clear the history and log
  `ID mapping unverified`. The hand grenade harness checks ground selection,
  a 16 cm descent across a changed particle ID and the remaining lifetime.
- The x86 replay used captured geometry and frame intervals, with game rays
  simulated from that geometry and moving twins omitted. With fresh collision
  supplied at the next update, all 1,800 flecks survived and the first 300
  updates needed zero draw lifts. With the original 1.31 s delay, small
  corrections remained. Neither run had isolated drops over 4 cm. Holding
  refresh at the original frame in a separate comparison, v122 reproduced
  16 such drops and the new refresh function eliminated them. CPU and GPU
  remapping, the Guardrail street, a wall, the raised edge and a 10 cm kerb
  passed offline. Retest the first blast after moving along the street.

## v122: a GPU fault no longer cascades into a crash (Claude, 2026-12-09)

- Game crash with Gpu=1 (log 23:17): a launcher burst on the GPU (preloaded native triangle ground + 8 mirrored convexes, blast at 1.8 m against a wall) faulted inside PhysXCore 2.8.3 simulate: AV read 0 at PhysXCore.dll+0x1CA4C6 (stack +0x1BFBF8, +0xE8D86; nvgpucomp32 on the stack). Kick28All caught it and marked the burst dead, but the worker released its actors fine and POOLED the scene. The next burst reused it (`Scene::simulate: still processing last simulate call`, 118 of 120 frames late, 105 particles), and the game died on the blast after (no FAULT line). The same spot ran 6 GPU launcher bursts fine before: intermittent, inside NVIDIA's code.
- v122: a burst whose simulate throws is `faulted28`: its scene, fluid, actors and buffers are never touched again (leaked; Tick28, worker, StepRelease28 and ReleaseFluidState all skip it), and if it was a GPU burst `g28GpuAvailable` goes false for the session (new bursts and refreshes stay on the CPU).
- The owner's game INI is back to Gpu=0 (the shipped default). GPU debris stays experimental.

## v121b: car-roof columns and the survey off by default (Claude, 2026-12-09)

- v121 game test: 20/15/48 columns added, the car cells turned to colliders, but only 2-5 flecks per burst settled up high. The owner chose authenticity: `RaisedColliders` and `RaisedSurvey` now default to 0 (code, INI template, README). Both stay available.
- Owner asked whether the grenade flecks leave the ground fast enough. Current: STREAM of 1800 at the emitter's 4000/s (0.45 s to emit, as GRAW authored), each at `SpeedCap` 8.64 m/s = the card's own motion limit (restPPM 50, motionLimitMultiplier 3.6, 120 Hz) and the owner's PPU video; GRAW's emitter asks for 540 (5.4 m/s). Faster would exceed what the card could do.

## v121: card debris lands on car roofs, [Debris] RaisedColliders (Claude, 2026-12-09)

- v120f survey (one hand grenade next to a car, 182.3,-148.0): the car's roof and bonnet (0.6-1.4 m, 1-5 m east of the blast) were seen ONLY by the game's ground + sight rays: not in the 168-triangle bake, not in any level scene's static shapes, not in the preloaded mission triangles. Nearby scene[1] moving boxes (1.03 m and 0.80 m, z ~0.65) are not GRAW fluid-scene mirrors, so card debris (v94: GRAW mirrors only) does not follow them. Ray heights dropped ~0.2 m over 1.5 s, so the car moves after the blast.
- `RaisedColumns28`: during the survey's first two passes (frames 1-17 and 40-56), each raised 1 m cell the burst lacks (ray normal z >= 0.7) is sampled at its four 0.5 m quarters; a quarter hitting an upward face 0.3-2.6 m above the floor that no burst collider covers gets a 0.5 x 0.5 m static box from floor+0.02 to the hit (convex hull with Gpu on). A GPU burst is refreshed once per pass that added columns. The survey runs when either RaisedSurvey or RaisedColliders is on; logging only with RaisedSurvey.
- Departs from strict card authenticity (card mode had no ray-built colliders); default on at the owner's request (debris should land on cars). Known limits: static columns don't follow a car pushed by the blast; a standing soldier hit by a sight ray could get a column.

## v120b: GPU debris that actually runs on the GPU (Claude, 2026-12-09)

- First game test of v120 (Gpu=1): 0 of 4 bursts ran on the GPU. Bake floors (`mNativeBakeFloor28`) and mirrored static shapes were both excluded, and nearly every card burst has one or the other.
- gpu-fluid-probe now has `convex` and `plane` ground: on the GPU both report static contact just like the CPU (37.5% / 100% at 2.5 / 5 s), while a box reports none (12% from the mesh edge only, earlier). So the only real GPU gap is box shapes.
- With Gpu on, `AddBox28` cooks each box as an 8-corner convex hull posed like the box (`BoxConvex28`, counted in `mGpuBoxHulls28`; the hull goes through `QueueMesh28` like the v50 prisms). Gpu=0 still adds plain boxes.
- `GpuGroundFallback28` now keeps a burst on the CPU only for mirrored spheres or capsules (GPU contact not probed yet) or non-card / authored debris.
- Opening the 2.8.3 SDK with hardware takes ~120-170 ms (CUDA start-up) vs ~2 ms without: that was the first-blast stutter. `NxCreatePhysicsSDK` now calls `Init28()` at game start when Gpu is on.
- Log wording: `debris fluid on the GPU` / `debris fluid on the CPU: <reason>` plus the hull count.
- shimtest: new check that a GPU fleck rests on a box-as-hull at 1.506 m (top 1.500) with contact; all checks pass. hg.exe CPU numbers unaffected (Gpu=0 path unchanged).
- Open: user saw flecks not landing on a car roof in the v120 test, which ran on the CPU, so not a GPU issue; the car is probably not in the burst scene's collision. Not yet diagnosed.
- v120c: car-roof diagnosis. In the v120 log, blast 1 started on GRAW's bake (207 triangles, which carry cars as boxes/plates), then 37 ms later its ground was swapped for live level triangles of scene[1] ("0 of the game's PPU bake"), which have no cars; in card mode the level scenes' static boxes (v70) are not mirrored either, only the 3 shapes in GRAW's fluid scene. The later "verified static faces" pass (228 added, 83 not confirmed by rays) may or may not restore a roof. Suspected cause, not confirmed.
- v120c adds `SurveyRaised28` ([Debris] RaisedSurvey=1 default): at frames 2, 40 and 240 of each burst, a 13 x 13 grid of the game's ground rays (1 m) around the blast; each cell above floor+0.3 m is classed C (burst has it: triangles / mirrored shapes / added colliders), b (only in GRAW's bake), s (only in an uncopied level-scene static shape, listed with size), X (nothing). Logged as a map row string plus fleck counts resting raised / on the floor / moving.
- v120c test (2026-12-09): 4 of 4 bursts on the GPU, GPU opened at startup. The ground-ray survey saw nothing raised within 6 m except a 2.25-2.5 m object 6 m west, yet the user threw at a car and no flecks landed on it: GRAW's ground rays apparently do not see the car, and the 9 ms all-at-once survey was too costly.
- v120d/e: the survey spreads one row (17 rays) per frame over 17 x 17 m, uses ground + sight slots (the mask `CardWallMatch28` uses to confirm static faces), and also takes heights from GRAW's bake and from every level scene's static shapes, so a car shows even if rays miss it (map letters g/b/l/a, capital = burst has it). Settled flecks now come from `frz28`/`fp28` (the fluid's velocities never reach zero). Hypothesis to check: in live-level mode the bake (which has cars) is dropped and a car box's roof faces are rejected by `CardWallMatch28` because the rays miss cars.

## v120: optional GPU debris fluids, [Debris] Gpu (Codex + Claude, 2026-12-09)

Codex started this from the GPU handoff note below; their credits ran out before it was
wired. Claude finished it. With `Gpu=0` (the default), the only changes are one log line,
an INI line and `Gpu=0` in the settings line.

**What it does with `Gpu=1`:**

- **SDK (Codex, `OpenSdk28`).** `Init28` opens the 2.8.3 SDK with hardware allowed, a
  32 MB GPU heap and the default mesh cache. It sets `g28GpuAvailable` from `getHWVersion`
  (vtable slot 31). If that SDK fails, it reopens the CPU-only SDK. The log line is
  `PhysX 2.8.3 GPU fluids: hardware available` or `unavailable, using CPU`.
- **Which bursts may use the GPU (Codex, `GpuGroundFallback28`).** Only card grenade or
  launcher debris standing on verified level triangles (`mDirectGround28`). The burst must
  have no native bake floor, no pending ground work and no mirrored static shapes.
  Everything else stays on the CPU. Reason: on the GPU, flecks on boxes and other
  primitives get no `NX_FP_COLLISION_WITH_STATIC`, which the settle code needs (probe
  README).
- **Fallback (Codex, `CreateFluidWithFallback28`).** After creating the fluid it reads
  `getFlag(NX_FF_HARDWARE)` back (fluid slot 57). If the SDK kept the fluid off the GPU,
  or refused it, the hardware bit is cleared in the saved descriptor and the fluid is
  created on the CPU.
- **Spawn (Claude).** `Start28Spawn` sets fluid flag `0x10` when the rule allows it,
  creates the fluid through the fallback and records `gpu28`. Each card burst logs
  `debris fluid on the GPU`, or on the CPU with the reason.
- **Late ground (Claude).** `RefreshNativeFluid28` already rebuilds the fluid when native
  ground is cooked mid-burst: 2.8.3 does not pick up meshes added during a run, and the
  2.8 manual says the same for hardware fluid compartments. Before rebuilding, it now
  checks the rule again and sets or clears the hardware bit. A burst can therefore move to
  the GPU when verified ground arrives late, or back to the CPU. Moves are logged.
- **Scorecard (Claude).** A second line at shutdown, `N of M grenade/launcher bursts ran
  their debris on the GPU`.
- **Docs.** INI template, repo `PhysXShim.ini` and a README row. The banner is v120.

**Tests:**

- `tools/gpu-fluid-probe/shimtest.cpp` runs the shim's own code through the fixture
  (`make-fixture.py`, then `shimtest.cmd`). It checks:
  - with `Gpu=1`, GPU PhysX is found;
  - a burst with no verified ground stays on the CPU, with the reason;
  - late native ground moves the fleck to the GPU, where it keeps its lifetime, lands at
    0.006 m and reports static contact with normal y = 1.00 (the GPU writes contact
    normals on meshes too);
  - a fluid the SDK refuses has its hardware flag cleared.
- `hg.exe` CPU results are identical to v114.

**Not verified in game yet.** Things to watch for:

- how often bursts qualify (they need native level ground; see the scorecard);
- moving chunks on GPU fluids;
- GPU behaviour with many blast scenes;
- the safety plane under GPU fluids, which was not probed for contact flags.

If a burst on the GPU looks wrong, compare the same spot with `Gpu=0`.

## Handoff: optional GPU debris fluids (Claude, 2026-12-09; no shim change)

The owner asked for this as a note for Codex. It is not a task to start unasked. Run the
probe first: `tools/gpu-fluid-probe` (commit `576776b`). Its README has the numbers.

**Finding.** The installed 2.8.3 core (2.8.3.46) runs the debris fluid on the owner's
RTX 4080 SUPER, with no new runtime or headers. The GPU fluid runs the same solver:

- Across hand, launcher and general setups on flat, kerb and 12,960-triangle mesh ground,
  r50, r90, r95, the furthest fleck, the 95th-percentile height, the share on the ground
  and the share moving all match the CPU within 0.01 m and 0.1%.
- One burst on mesh ground costs 0.45 ms a step against 1.2 ms (launcher 0.41 against 1.8).
- Four overlapping bursts cost 1.9 ms against 4.9 ms. 4 x 30,000 flecks cost 6.7 ms
  against 58.5 ms.

The gain is headroom (more flecks, overlapping blasts, finer steps), not a different look.

**What a `[Debris] Gpu=0/1` switch would change (default 0):**

1. **SDK** (`sdkd` near `PhysXLoader.cpp:1375`):
   - `sdkd[4]` = 2 (`NX_SDKF_PER_SCENE_BATCHING`) instead of 1 (`NX_SDKF_NO_HARDWARE`).
   - `sdkd[5]` = 32 (`gpuHeapSize`, MB). The shim passes 0 today.
   - `sdkd[6]` = `0xffffffff` (`meshCacheSize`, the SDK default).
   - Then check the SDK's `getHWVersion` (vtable slot 31, destructor at 0). A result of 0
     means no GPU: log it and keep CPU fluids.
2. **Fluid flags** (`U28(fd, 0x13C) = 0x09` in the card fluid setup): use `0x19` when the
   switch is on and the SDK has a GPU.
   - After `createFluid`, read back `getFlag(0x10)` (fluid slot 57). If it is false, the
     fluid is on the CPU: log it and carry on.
   - Decide separately whether authored effects (`EffectFluidDesc28`) should follow.
   - Scenes stay `NX_SIMULATION_SW` (BoS-PhysX-Fix does the same with 2.8.4).
3. **The blocker is contact flags.** `HasParticleGroundContact28` reads
   `NX_FP_COLLISION_WITH_STATIC` (bit 0):
   - On triangle meshes the GPU sets it like the CPU does.
   - On static boxes it is missing or partial: one flat box gives 0% (CPU 100%); the
     two-box kerb gives 26–28%.
   - Card ground also uses mirrored primitive shapes, plus the safety ground plane, which
     was not tested. Flecks resting on those would lose the contact signal that v106
     settling and the later late-ground code rely on.
   - Options: cook those shapes as triangle meshes in GPU mode, or fall back to a
     position and velocity test there.
   - Also check that `contactNormals28` are filled on the GPU. The probe only counted the flag.
4. **Fallback.** CPU stays the default and the fallback. AMD has no CUDA. RTX 50 cards
   reportedly dropped 32-bit CUDA, which is not verified here.

**From the 2.8 user guide (added 2026-12-09):** hardware fluids live in a fluid
compartment. The SDK mirrors static shapes into it and "cooks mesh data on the fly"
as particles reach their bounding boxes. Its caveats for a GPU switch:

- Static triangle meshes, heightfields and convexes created or removed during the
  simulation are "not mirrored correctly". Particles may miss new ones and keep hitting
  removed ones. The shim adds and retires ground meshes in the middle of a burst
  (v116), so test this first. Search results attribute a fix to the 2.8.4.2 release
  notes ("fluids now collide properly when static shapes are removed or added"); that
  line was not checked against the notes themselves. The installed 2.8.3 core would lack
  that fix, and 2.8.4.12 is installed too.
- A fluid packet can touch at most 8,192 mesh triangles. Beyond that, particles pass
  through. Dense bake soups may need a smaller `packetSizeMultiplier` (the shim uses 16).
- Busy meshes can stall while they are cooked. `NxScene::cookFluidMeshHotspot`
  pre-cooks an area.
- All fluids sharing a mesh must use the same motion limit, kernel radius, packet size
  and rest spacing.

**Untested, to check before a release:**

- Moving (kinematic) chunks, and the `ChunkCollision` contact values.
- Per-blast scene create/release while graw.exe runs with its 2.3.3 core loaded.
- Stepping on a background thread with `NX_SF_SIMULATE_SEPARATE_THREAD` (0x4).
- Whether each tick still gets that step's particle buffers in time for the draw-time
  ground corrections. The probe waited for every step.
- GPU memory with many small scenes, and the `SharedParticleCap` pool.

## Mission collision export and replay (2026-12-09)

- `tools/ppu-recorder/mission_collision.py` resolves placed units to authored
  static meshes and boxes. `--match-recording RECORDING EMITTER` requires
  a unique horizontal fit using triangle anchors across several placements.
  It compares 17 sites after matching. The wrong-mission test rejected the
  v114b Mission 01 capture against the Mission 09 export.
- The v114b capture `PhysXRecord-20261209-155426.bin` (emitters 1–4) is
  Mission 01. Three recorded boxes identify warehouse placement 272 near
  (162.5, −117.5). The earlier Mission 09 comparison used this wrong mission.
  The corrected comparisons match 17, 17, 16 and 16 of 17 recorded heights.
  The two misses are over a live trailer body, which belongs in the runtime
  collision selection.
- The Guardrail IX capture `PhysXRecord-20261207-235524.bin` (emitters 4 and 5)
  matches Mission 09 with 5,458 and 8,785 triangle anchors. Both compared
  against scene `0x37337460`, translated by about (159.240, −368.247) metres.
  All 13 and 15 recorded floor hits match. At shot 4, two sites have only
  export coverage and another two have neither source.
- The x86 PhysX 2.8.3 replay used native ground at all six captured impacts.
  In Mission 01, 255 of 256 flecks crossed the join between placements 314
  and 370. The scene replay from the recorded geometry gave the same result.
  The wall stop differed by 1 mm between the two solver runs and the kerb
  stop matched to the printed precision. Guardrail IX shot 5 crossed the
  paved join and stopped at the recorded wall and raised edge. The archive
  and recorded-geometry controls printed the same positions at all three.
- Read the reports and replay logs in the `mission01-collision-validated`
  and `mission09-collision-validated` folders under
  `Documents/GRAW-PhysX-Captures`. The local replay harnesses are in
  `%TEMP%/graw-mission-export/physics-replay`. The shim still uses v115's
  normal collision path in the game. Follow-up load tests need mission
  identification and checks outside the recorded areas.

## v117 skips collapsed bake faces and pilots mission preload (2026-12-09)

- The three failed convex cooks from the latest capture came from collapsed
  bake triangles. `MeshBegin28` filters a face when its shortest 3D altitude
  is at most 0.05 mm. It repeats the check after strip clipping. The fourth
  burst replay skipped all three and logged zero cooking failures. The 100 mm
  kerb, wall and open ground seam checks still passed.
- `mission_collision.py --preload-bake` writes a world-space `PXM1` file for
  captured bake fingerprints that passed the offline floor check. The shim
  indexes optional `PhysXMissionCollision/missionNN.bin` files at SDK startup.
  A burst requires a unique match to its current raw bake and agreement with
  17 local live-floor samples before choosing the export. Mission selection
  is made for each burst. The older single-export format remains supported.
- The x86 replay in `%TEMP%/graw-v117-review/cold` started with a fresh SDK
  and replayed Mission 01, Guardrail IX, then Mission 01 again in one process.
  Five bursts used the native mission floor on initial setup in 2.6–5.2 ms
  with no deferred floor switch. A 40 cm shift in reference ground forced the
  normal path even with a matching bake. The pilot is limited to the registered
  bake variants. A cold in-game load and mission switch still need owner checks.
- Installed the v117 backend and the two optional mission files in the local
  game directory. The recorder wrapper and INI are untouched. Use
  `PhysXLoader.real.dll.v116` for rollback.

## v116 refreshes native collision during a burst (2026-12-09)

- The v115 playtest at 21:03 had four verified native-ground bursts.
  The fourth blast at (185.4, -151.3) still needed 90,833 draw lifts,
  usually about 15.4 cm. The fresh 2.8.3 flat-floor probe isolated the
  issue. An active fluid ignored a native triangle actor created after
  the fluid started, even if the actor matched its original floor.
  When the provisional actor was removed, flecks landed on the safety
  plane underneath the replacement.
- Once the native actors are ready, the shim creates a fresh fluid in
  the same scene and transfers the live positions, velocities and
  remaining lifetimes. It checks the accepted particle count before
  releasing the previous fluid or the provisional ground. Emission
  continues on its existing schedule. With new SDK IDs, the shim clears
  the per-ID draw and settling caches.
- The replay of the captured blast and its 502-triangle live floor in
  `%TEMP%/graw-v116-recovery` went from about 59,000 simulated height
  corrections to zero and still emitted 1,800 flecks. The permanent
  `tools/hand-grenade-test` check landed on a late-added floor and
  verified the original lifetime after the handoff. The Guardrail
  street, wall and kerb replays passed under the rebuilt shim.
- Local rollback is `PhysXLoader.real.dll.v115`. A new gameplay capture
  at the last test spot is still needed to verify the visible result.

## v115 uses native ground across continuous paving (2026-12-09)

- GRAW exposes local collision as its PhysX scenes load. Prefer verified live
  geometry, including scenes aligned by a current game-ray fit. The same 17
  sites and existing tolerances still check the fit. The verifier now sees
  fixed box tops and back-facing roof triangles from GRAW. Nearby static
  faces recovered from the level still require game ray confirmation.
- When live ground lacks coverage, cook the filtered and stitched upward
  surfaces from the bake and aligned level as one native triangle mesh.
  Preserve separate wall and riser colliders. Verified ceiling faces use
  native triangles at their original height on both sides. Retry with
  newly loaded live geometry for up to four seconds when the current
  floor has holes or needs draw lifts. The optional preload is read at SDK
  creation and still verified before use.
- Four v114b captures replayed without a preload file and all verified as
  live ground. Three Guardrail street replays left 0, 0 and 1 of 1,800
  flecks on the old line. A synthetic join passed 256 of 256 flecks in
  bake/fill, fill/fill and overlapping fixtures. The genuine lip and kerb
  stopped them. A captured raised edge matched the live height within
  8 mm. The late-load replay switched at 2.09 seconds and rejected a
  scene shifted up by 60 cm. Harnesses and logs are in
  `%TEMP%\graw-v115-review`.
- The shutdown scorecard records native ground sources individually, plus
  fallback sources and peak draw lift. Keep the optional export and older
  fallbacks until cold starts, bake switches and other missions have been
  tested in the game. Whole-mission preloading would require a separate
  export that resolves mission placements to their collision assets.

## v114b: log why native level ground was not used (Claude, 2026-12-09)

- v114 test (one minute, 3 hand grenades at new spots, bakes at x 170-195, y -175..-90):
  the scorecard showed 0 of 3 on native ground, all bake plus level prisms. The lifted
  flecks were small (peak 9.1 cm, about 11k draws; v106 had 27.5 cm and about 150k).
- Why none went native:
  - The preload file covers only its 2 exported bakes.
  - Live native ground needs `how == 6` (offset from GRAW's mirrored shapes) and then
    `CardCheckLiveLevelFloor28`. Burst 1's offset came from ground-ray fitting (how 4)
    and burst 3's from an earlier blast (how 5), so neither was tried at the start.
  - Burst 2 was aligned from mirrors (how 6) and failed the check silently.
  - The colonnade exclusion (`mOpenWalkway28`, y -258) doesn't apply here.
- Suspicion, unconfirmed: near a wall, several of the 17 samples (out to 12 m) land on the
  building. There, `CardGroundRay28`'s ground-slot ray and the level's roof triangles
  disagree, so the 3rd mismatch fails the check.
- v114b adds logging only; the verdict is unchanged:
  - A failed check logs `live level ground NOT verified (reason): ... samples [..]` with
    one code per sample: `=` agree, `x` differ, `L` only level hit, `G` only game ray hit,
    `.` neither. Each mismatch is also listed with both heights relative to the blast floor.
  - The sample loop no longer stops at the 3rd mismatch, so up to 17 game rays are used
    (the same as a passing check).
  - When the offset didn't come from mirrors, the log says `native ground not tried at the
    start` and names the source.
- Installed with `.v114` as the rollback. Next: one more play test, then decide from the
  sample codes whether the check should ignore samples well above the floor or switch
  the ray mask.

### v114b test result (2026-12-09, 4 hand grenades at 2 spots)

- Bursts 1, 3 and 4 were never checked: their offsets came from ground-ray fits, and
  there was no mirror alignment at the start.
- Burst 2 was aligned from mirrors and checked against scene[1], [4] and [5]. All three
  gave the same samples `[==G===G=====G=G==]`. Each mismatch is `G`: the game's
  ground-slot ray hits, but the level triangles have no up-facing surface at that spot:
  - (-3,0) and (-7,7): floor height (0.00 m above the blast floor);
  - (-8,0) and (-12,0): a roof at 5.00 m.
- So the live PhysX level scenes are missing surfaces the game's own rays see, including
  floor 3 m from the blast. Native ground there would leave holes, and the check is right
  to reject it. The scenes also stream in over time: scene[6] went from 2,059 to 16,609
  triangles within 18 s of blast 3.
- The scorecard's "fallback" (bake plus level prisms) is the more complete ground at these
  spots, not a failure. Don't loosen the check. If native coverage matters, retry the
  check as the scenes fill in, or keep the bake where the level has no surface.
- Lifted flecks: peak 13.8 / 16.4 / 20.1 cm per burst. Most draws (8,280) were in burst 1.

## v114: wider hand grenade spread, [Debris] HandGrenade switch (Claude, 2026-12-09)

- Why: see the review note below. Against the original footage, v111's hand grenade ground
  band was about 1.5x too short, and its flecks bunched at the impact instead of spreading
  across the wall up to the awning.
- `tools/hand-grenade-test` replays a 540 emitter on a flat floor, with and without a wall
  behind it. Its fixture is generated from the current source by `make-fixture.py`, with
  game rays swapped for the test level as in Codex's v112 fixture. Results:
  - v111 is not low. Its 0.6 s height (z90 2.96 m at walls, 3.78 m on open ground) and
    its 7.4 m peak are both above the launcher setup's (2.34 / 2.88 m, peak 3.9 m).
  - The 0.37 sideways cut is what made it look small: the flecks rise but stay narrow.
  - The launcher setup (full throw plus LauncherContact) spreads about 2x v111 and loses
    the specks above the awning that v110 matched. That is too far the other way.
  - Spread is linear in the sideways factor. 0.55 gives 1.49x v111 at 2.5 s (walls: r95
    7.52 vs 5.06 m, along the wall 6.25 vs 4.20; open ground: 7.30 vs 4.91), with the same
    height and peak.
- v114 settings:
  - `[Debris] HandGrenade=lift` (default): v110's 5.8 m/s² upward push plus
    `HandGrenadeSpread` of the sideways throw (default 0.55; 0.37 = v111).
  - `HandGrenade=launcher`: the launcher's throw and, with `LauncherContact=1`, its contact.
  - `HandGrenade=general`: full throw, general contact (pre-v109).
  - The `settings:` log line shows both values. Each hand grenade burst logs
    `hand grenade burst N: lift setup, sideways 0.55`.
- The review note's suggestion (default to the launcher setup) is superseded by this test.
- Installed with `.v113` DLL and `PhysXShim.ini.v113` backups. The game ini gained
  `HandGrenade=lift` and `HandGrenadeSpread=0.55`. Not yet play-tested. To compare, throw
  from the same spot as `Recording 2026-12-08 232211.mp4` and check the band at +2.5 s.

## Review: hand grenade spread vs the original (Claude, 2026-12-09; no code change)

- Same spot, timed from the flash (original `Screen Recording 2026-12-08 232208.mp4`, flash
  6.83 s; v110 recreation `234741.mp4`, flash 9.93 s; strips at +0.6/1.5/2.5/3.3/4.2/5.0 s).
  Using the car as the scale:
  - From +2.5 to +4.2 s the original's ground band along the pavement is about 2 car
    lengths (~9 m). v110's is about 1.3-1.6 car lengths, so roughly 1.5x shorter.
  - At +0.6 s the original's flecks already reach the awning across the whole wall. v110's
    stay low, around the impact.
  - Both fade between +4.2 and +5.0 s, so v108's lifetime matches.
- The plaza original (`230625.mp4`, flash ~2.3 s) also covers the plaza out to the camera.
- So the v109-v111 hand-grenade fit (x0.37 horizontal plus 5.8 m/s2 lift) looks too narrow
  and too low. High and wide together fit a faster launch under normal gravity better. The
  game's hand-grenade and launcher emitters are near-identical (540 vs 600, both capped).
- Suggested: put the hand-grenade fit behind an ini switch, defaulting to the launcher
  setup, and compare band length at +2.5 s from the same spot.

## v113: scorecard line at shutdown (Claude, 2026-12-09)

- At exit the log has one `SCORECARD:` line. It covers the grenade/launcher bursts of the
  session: how many used native level ground (live level, preload file, or switched to it
  late) and how many fell back (bake + level prisms, ground from game rays, bake only, no
  ground). It also gives how many bursts had their draw lift a fleck more than 4 cm, and the
  peak lift. Each burst is counted once when it finishes (`Score28`, also on fluid release
  and at exit). Use it to decide whether the bake-repair fallback can be retired.
- Recorder captures up to 2026-12-08 (144 files, 31 GB) were moved out of the game folder to
  `C:\Users\spark\Documents\GRAW-PhysX-Captures`. Capture names cited in these notes are
  there now. The recorder DLL is still installed and keeps writing new captures.
- Build note: in Claude's shell `vcvars32.bat` didn't find the UCRT (no `vswhere`, no
  `UniversalCRTSdkDir`), so `ctype.h` was missing. A wrapper that adds
  `Windows Kits\10\Include\10.0.26100.0\ucrt` and `Lib\...\ucrt\x86` to INCLUDE/LIB
  then calls `build.bat` works. `build.bat` is unchanged.
- Installed locally as `PhysXLoader.real.dll`, rollback `PhysXLoader.real.dll.v112`.

## v112: tune launcher landings and slide (2026-12-09)

- `[Debris] LauncherContact=1` applies only to the stock launcher emitter
  in card mode. It uses GRAW's 0.60 damping, with 0.10 static restitution
  and 0.0025 ground stickiness fitted in PhysX 2.8.3. `LauncherContact=0`
  (also the fallback for older INIs without the key) uses the general
  `Damping`, `Bounce` and `GroundStickiness` values.
- The recorded AGEIA launcher blast settles about 12–13 m out near the
  kerb. In the x86 flat-floor fixture, a 0.7 m high horizontal shot went
  from a 13.63 m radius containing 90% of its flecks at 4.5 s to 12.24 m.
  Simulated median speeds in the outer grounded strip at 2–2.5 and
  2.5–3 s were 1.90 and 1.30 m/s. The tracked card speeds for those
  intervals were about 1.9 and 1.3 m/s. In this fixture, the raw game
  values (0.60 damping, 0.30 bounce, 0.02 adhesion) gave a 9.16 m radius
  and roughly 29 cm at the 99th percentile of rebound height. v112's rebound
  was 3.9 cm by the same measure.
- `%TEMP%\graw-v112-review\release-check` verified the opt-out and the
  launcher colliding with a wall and a 10 cm kerb. The hand grenade flight,
  lifetime, empty-bake and settling checks produced the v111 results.
- Installed locally with `.v111` DLL and INI backups. The local
  `DustFallSize=1.5` is the owner's visibility setting. The launcher still
  needs an in-game comparison.

## Ground contact for authored explosion fragments (2026-12-09)

- GRAW's `ExploCIVILCAR` throws its own `dirt_flakes` and `Greg_FragsWood`
  under gravity. The main ten-particle `DEBRIS` emitter starts 0.5 m up
  with 5.01–10.00 m/s upward velocity and 7.8 m/s² downward acceleration.
  It has no ground-collision node. `fuel_explode`, `fuel_explode_small` and
  `cistern_explo` use the same kind of ballistic fragments. In contrast,
  GRAW's `GasStation_Explo` already gives its fragments `mini_physics`.
- The hand grenade and launcher are the only regular explosions with the
  separate 1,800-fleck PhysX fluid. The small barrel effect consists of smoke.
  The scripted `fugit_fuel_tank_explosion` has no matching fragment emitter.
- `tools/explosion-ground.py` reads the installed GRAW bundles (patch entries
  take precedence) and adds the gas-station debris collision settings to
  ballistic explosion emitters using GRAW's dirt-flake, wood-fragment or
  wood-splint sprites. It preserves velocities, gravity, sprites, lifetimes,
  and emitters with existing `mini_physics` or `novodex` collision. Grenade
  and 40 mm effects keep their own setup. The launcher remains on v111.
- On this installation, the tool added ground contact to 106 emitters in
  42 effects across ten loose XML files. Parsing the patched and stock trees
  with the additions removed matched each other. GRAW opened and read all
  ten loose files at startup. No visible floor pass-through was confirmed
  in the stock effects, and the owner had not observed any.
- The trial is disabled to preserve stock behavior. Its ten verified XML
  files were moved from `Local/english/effects` to
  `ExplosionGroundOverride.disabled` in the game directory. The generator
  is still available for local testing. It reads the existing bundles and
  refuses to overwrite a different loose override. The v111 PhysX DLL
  remains installed.

## v111: raise the hand grenade fleck arc (2026-12-08)

- In `Recording 2026-12-08 234744.mp4`, the second blast shows the fine
  flecks clearly above the awning around 19.3 s. The matching captured
  emitters are 11 and 12 in `PhysXRecord-20261208-234337.bin`. They peak
  at 6.16 m and 6.91 m above their respective emitters in v110.
- Raise the hand grenade's card-mode upward acceleration from 5.2 to
  5.8 m/s². Use 0.37 for the horizontal launch and spawn multiplier so
  the extra flight time preserves the compact ground spread.
- In `%TEMP%\graw-v111-review\release-fixtures`, the two captured bakes
  and emitter angles with fixture ground rays peak at 7.44 and 7.57 m,
  each about 0.64 m higher than the same replay in v110. At 4.5 s all
  flecks have landed and the 95% radius is 5.91–5.96 m. The 3 m solid
  ceiling, launcher trajectory, particle lifetimes, empty-bake and
  settling checks passed.
- Installed locally with `.v110` as the rollback. In-game verification
  of the new arc is pending.

## v110: reproduce the longer airborne hand grenade flecks (2026-12-08)

- Align `Recording 2026-12-08 232211.mp4` at about 6.87 s with the first
  throw in `Recording 2026-12-08 233256.mp4` at about 3.40 s. The original
  has fine dark specks visible above the awning about 1.5–2.8 s after the
  flash. Both clips show ordinary smoke under the awning and large chunks
  rising around it. The second throw in the recreation also ignites the car.
- In the recreation's `PhysXRecord-20261208-232952.bin`, emitter 7 is the
  first filmed throw. At 2.0 s the highest of its 1,800 v109 flecks was
  1.07 m above the emitter. All had landed by 2.5 s.
- GRAW's `GrenadeExplo_physx` supplies an upward `external_force` to the
  fluid, in addition to the separate stock smoke and dust emitters. The
  launcher supplies the same raw force, so it does not explain a weapon-
  specific difference by itself. Card-mode hand grenade flecks now get
  5.2 m/s² of upward acceleration in PhysX 2.8.3. This is a visual fit, since
  the hardware interpretation of the raw value is unknown. The horizontal
  launch and jitter multiplier is 0.38 to compensate for the longer flight.
- The x86 replay in `%TEMP%\graw-v110-review` used the first throw's emitter
  angle and captured bake 7 with fixture ground rays. At 2.8 s, 35 flecks
  were still above 4 m, with the highest at 5.23 m. At 4.5 s the radius
  containing 95% was 5.89 m, versus 5.90 m for v109 in the same replay.
  A separate 3 m solid ceiling stopped all flecks from passing through.
  Both grenades kept the same count and lifetime, and the launcher radius,
  empty-bake and ground-contact checks passed.
- Installed locally as `PhysXLoader.real.dll`, with `.v109` as the rollback.
  Same-view gameplay verification is pending.

## v109: shorten the hand grenade's fleck spread (2026-12-08)

- GRAW's `GrenadeExplo_physx` gives its fluid emitter a launch velocity of
  54,000 cm/s versus 60,000 for `GrenadeLauncherExplo_physx`. Both reach
  the same 8.64 m/s shim cap. These velocities do not establish a half-range
  difference on original hardware.
- In card mode the hand grenade's horizontal launch velocity and horizontal
  spawn jitter use 45% of their old values. Vertical launch, count, lifetime
  and collision parameters use their existing values. The launcher and other
  effects use their existing launch settings.
- In the flat-floor x86 PhysX test at 4.5 s, the hand grenade radius containing
  95% of flecks fell from 13.4–13.5 m to 5.9–6.0 m for vertical and oblique
  emitters. Launcher radii matched to five decimals, and both grenade types
  still emitted 1,800 flecks with the same lifetime. Fixture and logs are in
  `%TEMP%\graw-v109-review`.
- The stock hand grenade effect runs `WhiteSmokeAddVerti`, `SmallDust` and
  `SmallDustBlack` as separate sprite emitters outside fluid simulation.
  `WhiteSmokeAddVerti` has a vertical launch component up to 20 m/s and its
  velocity multiplier reaches zero around the first third of the effect. The
  shim does not control these dust sprites. Their stock settings were retained.
- Installed locally as `PhysXLoader.real.dll`, with `.v108` as the rollback.
  In-game verification is pending.

## v108: use GRAW's fleck lifetime for the fade (2026-12-08)

- In the owner's plaza reference `Recording 2026-12-08 230628.mp4`, the
  blast starts at 2.00 s. Fine flecks are visible spreading over the tiles
  at 3.4 s and between the larger chunks at 5.5–6.4 s.
- In the installed `Bundles/patch.bundle`, the `GrenadeExplo_physx` and
  `GrenadeLauncherExplo_physx` visualizers both use 9 cm camera-facing
  `one_FirePaper` sprites, a gray level of 68 at birth and 26 by about
  0.71 s. Both emit 1,800 flecks at 4,000/s, with a 5 s lifetime.
  The hand grenade begins fading in at about 0.63 s after each fleck's
  birth and reaches its peak at 2.41 s. The launcher starts at peak
  opacity. Both fade from about 4.39 s to 4.86 s per fleck.
- Card-mode bursts now pass the emitter's exact lifetime to PhysX for both
  initial and streamed particles. The renderer gets the simulation's
  remaining life in GRAW's expected units. This also keeps fade and
  settling age in step with particle motion when the renderer repeats a
  frame. The effect's own sprite, color and opacity are used.
- The x86 fixture in `%TEMP%\graw-v108-review` checked both emitter types.
  Each produced 1,800 flecks. The first particles were present through
  4.992 s and the last through 5.425 s in the 120 Hz run. Extra draws
  between SDK steps kept the same age. The v107 fallback replay and
  v106 empty-bake and settling fixtures passed.
- Installed locally as `PhysXLoader.real.dll`, with `.v107` as the rollback.
  A same-view comparison in GRAW is pending.

## v107: upgrade fallback ground when the level finishes loading (2026-12-08)

- Blast 7 in `PhysXRecord-20261208-223204.bin` had 329 of 349 sampled
  cells without bake collision. Its ground fit used scene 5. Scene 7 read
  the fuller level collision about 0.29 seconds into the burst, after the
  fallback had finished. The old scene failed the broader live ground
  check against the newer geometry. Scene 7 passed with 26 independent
  mirrors and all 17 ground samples agreeing.
- During a young burst with holes or draw-height recovery, a new level
  harvest can trigger another native-ground check. The shim requires
  mirror alignment and near and far ground agreement before changing
  collision. The old prism actors are retired after the replacement
  is cooked, and GRAW's mirrored shapes stay. The existing fallback
  stays in use when the check fails.
- The x86 replay in `%TEMP%\graw-v107-review` counted 86,160 draws
  lifted more than 4 cm with the fallback and 10,994 after switching to
  the later native floor. When the newer collision was available before
  the fallback build, the replay counted zero late lifts. A floor raised
  by 60 cm was rejected. The kerb, pillar, doorway, colonnade, empty-bake
  and settling fixtures passed.
- Installed locally as `PhysXLoader.real.dll`, with `.v106` as the rollback.
  The game log reports `native ground replaced fallback from newly loaded
  level collision` when the retry succeeds. A fresh in-game run is pending.

## v106: use ground contact to settle flecks (2026-12-08)

- Emitter 7 in `PhysXRecord-20261208-220410.bin` was already at
  (28.827, 3.548, -18.604) when GRAW called createEmitter. The bake had
  zero triangles and the owner scene had zero mirrored actors. The
  recording showed no geometry in that fluid scene through the next
  four seconds. The aligned level samples and saved export also had no
  ground under that position. The record does not identify the gameplay
  event that requested this emitter.
- A card debris burst with an explicitly empty bake, no mirrored shapes
  and no floor hits runs without a safety plane. GRAW's emission still
  runs and the regular ground search can attach collision later. An
  updated scene harvest can trigger one more search in the first 1.5
  simulated seconds. Scenes without a plane stay out of the normal scene
  pool, and a new game scene clears any bake saved under a reused address.
- Slow flecks need an upward static contact reported by PhysX before
  settling. The displayed position must also be within 2.5 cm of the
  simulated height, including while falling from a corrected draw height.
- The x86 fixtures in `%TEMP%\graw-v106-review` verified free fall for the
  recorded no-ground case, recovery when a floor appeared on a later
  harvest, and preservation of the safety plane when a ring ray hit ground.
  Static floor contact, wall contact, airborne and lifted draw cases, and
  pushes that dislodge a settled fleck passed. The v105 street, kerb and
  wall replays also passed.
- Installed locally as `PhysXLoader.real.dll`, with `.v105` as the rollback.
  All seven blasts in the `PhysXRecord-20261208-223204.bin` run emitted
  flecks. Four used native ground and shutdown recorded zero VEH exceptions.
  Several fallback blasts still used visible ground recovery. One logged
  151,621 corrected draws with a maximum lift of 27.5 cm. Safety-plane
  omission was exercised in replay testing.

## v105: build native debris ground from the live level (2026-12-08)

- A live level scene aligned by GRAW's mirrored shapes can supply native
  triangle ground without a preload file. The shim checks near and far
  ground rays on each burst. Sparse coverage or mismatched heights keep the
  existing fallback. Authored effects and the special colonnade opening use
  their existing paths.
- Bake faces and fixed boxes in the aligned level go through the existing
  live face checks. A deferred build retires the provisional bake after
  the replacement is ready and keeps GRAW's mirrored shapes in the scene.
- The x86 replay in `%TEMP%\graw-v105-review` loaded no preload file.
  Three re-emissions at the old street seam used 348, 420 and 348 native
  ground triangles. At 4.5 s, respectively 0, 0 and 1 of 1,800 flecks
  occupied the old line. The far wall still stopped flecks. A raised edge
  from `PhysXRecord-20261208-214021.bin` stopped a test fleck within 8 mm
  of the game surface from either side. The 10 cm kerb, wall, no-bake,
  deferred replacement, stale doorway and colonnade fixtures passed.
- Installed locally as `PhysXLoader.real.dll`, with `.v104` as the rollback.
  In the v105 playtest, three blasts used live level ground and three used
  the saved export. All six used native triangle collision. The seventh
  blast is the empty-bake case investigated in v106.

## v104: recognise the level on a cold start with an unlisted bake (2026-12-08)

- The loader can identify the preloaded collision from the static triangles
  GRAW loads before the first shot. It looks for matching vertices spread
  across the level at one horizontal translation. This runs when the shim
  reads the scene. Any scene moved to a new set needs a fresh read.
- The first and later blasts still compare the export with live ground rays.
  A matching level can use native triangle ground with a previously unseen
  bake. The two v103 fingerprints and the existing export file still work.
- The x86 replay in `%TEMP%\graw-v104-review` used the 7,637-triangle startup
  subset from `PhysXRecord-20261208-194307.bin`. It used native ground on
  the first blast for an unlisted 328-triangle bake and a 327-triangle bake
  with a changed fingerprint. Both had 11 agreeing ground samples and no
  flecks left on the old street line. The recorded 315- and 327-triangle
  bakes also passed. The replay rejected stale scenes, unrelated triangles
  and ground raised by 40 cm. Matching took under 0.1 ms per tested harvest.
- Installed locally as `PhysXLoader.real.dll`, with `.v103` as the rollback.
  A fresh in-game run is pending. The first-shot log for an unlisted bake
  should show `matching live level triangles` and `native triangle mesh`.

## v103: accept both recorded bakes on a cold start (2026-12-08)

- The retest capture `PhysXRecord-20261208-193717.bin` started with the
  327-triangle bake. The local level export recognised only the 315-triangle
  bake from a different run. All three shots therefore used the prism
  fallback and never reached the v102 native-ground wall rebound.
- The collision exporter accepts repeated `--also-bake` arguments with
  `--preload` for additional bakes recorded in the same level. PXL2 stores
  all of their fingerprints alongside one copy of the level mesh. The
  loader still accepts PXL1 files. The live ray checks still run on every
  burst and the same-session verification rule is retained.
- The installed export contains byte-identical level triangles and keys
  for the 315- and 327-triangle variants. The native harness in
  `%TEMP%\graw-v103-review` starts cold for every test shot. With the
  327-triangle bake, all three shots selected native ground immediately.
  At the end of the re-emissions, the old X=70 street line held 0, 0 and
  3 flecks. The loader accepted both file versions and rejected a
  truncated key table.
- Installed locally as `PhysXLoader.real.dll` and
  `PhysXLevelCollision.bin`. Both previous files are backed up with
  `.v102` appended. In-game verification is pending.

## v102: let flecks rebound from short upright faces (2026-12-08)

- The v101 video `Recording 2026-12-08 191220.mp4` and capture
  `PhysXRecord-20261208-191004.bin` showed a line on the upper pavement
  extending from a genuine buttress. Its side is at Y=-1.8005 m and
  ends at X=65.75 m. Some flecks left the end with nearly zero sideways
  velocity and followed Y=-1.794 m as far as X=77.78 m. This was a
  tangential stream after contact rather than a floor seam.
- In the native-ground path, a verified upright face up to 1.2 m across
  and at least 45 cm high can use the existing chunk rebound. The
  collider is stationary and kinematic so PhysX uses its dynamic
  collision coefficients on that face. The ground and low kerbs keep
  their existing contact response. Short-face rebound is a deliberate
  tuning change. A matching PPU recording of this hit is unavailable.
- The native harness in `%TEMP%\graw-v102-review` re-emitted all four
  recorded shots. Peak counts beyond the buttress fell from 89, 75, 27
  and 131 to 16, 15, 10 and 17. At the 4.5 s mark the strongest shot
  fell from 117 flecks on the line to seven. The far wall retained the
  same contact pattern. A 90 cm wall still blocked the test fleck with
  a small rebound, and a 10 cm kerb still blocked it with zero rebound.
- Installed locally as `PhysXLoader.real.dll` with rollback
  `PhysXLoader.real.dll.v101`. In-game verification is pending.

## v101: use native triangles for verified ground (2026-12-08)

- The v100 retest `PhysXRecord-20261208-185228.bin` used the preloaded level
  on the first shot, then switched from the 315-triangle bake to a
  327-triangle bake. Those later two shots fell back to the old prism
  path and showed the street line again. After an exact match, a preload
  now stays eligible across bake changes while a verified level scene
  is still loaded. Each burst must still pass the live ground checks.
  Releasing the level scene clears its match.
- The 2.8.3 SDK triangle mesh descriptor defaults to `NX_NOT_HEIGHTFIELD`
  (`0xff` at offset `0x24`). Leaving it at zero selected an X-up legacy
  heightfield and caused the failures recorded by probe18. With the
  correct descriptor, 2.8.3 CPU fluids landed on a direct triangle mesh
  at positive X and stopped at a real 10 cm kerb.
- The verified preload path now attaches the level floor directly as a
  triangle mesh, with the winding corrected for the axis swap. Existing
  verified walls and mirrored objects still supply their collision.
  A failed native cook falls back to convex prisms. The actor and its
  triangle mesh retire through the normal per-burst release path.
- `PhysXBake-N.bin` stores the geometry passed to the hardware cooking
  call. It is not the serialized PPU packet output. A bake-only direct
  mesh still left hundreds of flecks below nearby surfaces in the offline
  capture replays. The verified level ground held the flecks.
- The x86 production-path replay in `%TEMP%\graw-direct-bake` used the game
  scene flags. All three shots used native ground, including both after
  the bake switch. At the end of the full-life replay, 1 of 1,265
  flecks over supported ground ended up more than 3.5 cm below it in the
  first shot, and zero of 1,405 and 1,413 in the next two. The isolated
  all-triangle kerb can still leak in the original stress probe. The
  installed path keeps the verified wall and kerb faces. The doorway,
  pillar and previous fallback probes passed.
- Installed locally as `PhysXLoader.real.dll` with rollback
  `PhysXLoader.real.dll.v100` and the existing level export. In-game
  verification is pending.

## v100: preload verified GRAW collision (2026-12-08)

- The v99 retest `PhysXRecord-20261208-181829.bin` still had the X=70
  line on the first blast. Alignment did not finish before the fallback
  chose the bake and ray-built ground. Two later blasts still caught on
  baked shapes near the columns. The recorded gameplay box positions
  differ from the baked positions in this street.
- The exporter now has `--preload`. It writes `PhysXLevelCollision.bin`
  with world-space level triangles and static box faces after obtaining
  the scene's transform from independent shape matches. The game loader
  reads it on the first level harvest. The current bake fingerprint and
  live ground rays, including a measured change in height, must agree
  before the file can supply collision.
- The preload path uses the exported level ground as one surface. The
  shim checks additional baked faces and level walls against live
  collision before cooking those parts. Moving actors still use the
  fluid scene's live mirrors. Without an accepted export, the v99 path
  runs as before. The local export covers the recorded last-mission
  scene and uses the matching PhysX bake. It does not certify coverage
  of every section that may stream in later.
- The native replay in `%TEMP%\graw-v100-review` found zero flecks on the
  main street line at the end of all three replays. The largest count
  across the surrounding measured strips fell to 40, 40 and 47. A wrong
  bake fingerprint and an export shifted vertically failed validation.
  The pillar, doorway, kerb and existing fallback probes passed.
- Installed locally with the captured export and the v99 DLL backup
  `PhysXLoader.real.dll.v99`. The export is test data kept outside Git.
  Live verification is pending.
- The separate `BOS-PhysX-Fix` project mirrors original cooked triangle
  meshes directly into a PhysX 2.6.3 CPU fluid scene or a 2.8.4 GPU scene.
  That is a lead for replacing GRAW's CPU prisms. BoS fire uses mixed
  mode and its gas uses SPH, while GRAW card-style grenade flecks use
  non-interacting particles. See the BoS README sections “Level
  collision” and “Density for new particles.”

## v99: complete floor checks and clear enclosed emitters (2026-12-08)

- The v98 retest `PhysXRecord-20261208-180611.bin` contained three blasts.
  The first put roughly 1,170 flecks along the west face of the baked wall at
  X=65.128. The emitter was inside the 25 cm wall slab and the old vertical
  clearance reached its 1.50 m limit. Card emitters now clear nearby opposing
  baked wall faces in their authored launch direction when the spawn is
  enclosed and the exit is clear. The wall stays in the simulation.
- The later two blasts verified only 27 bake faces each before the live
  ray budget ran out. Removing a partial batch moved some catches to
  adjoining bake edges. The validation now resumes across scene fetches and
  applies the complete result in one rebuild. It tests both raised patches
  and depressions missed by the game floor. Genuine lower surfaces beneath
  kerbs and other objects are retained. Checked results are tied to the
  level harvest and the original bake triangles.
- The x86 replay in `%TEMP%\graw-v99-review` rechecked the retest capture
  with a simulated game ray cost. The two later blasts had 104 and 103
  flecks on the main street line at the end of the baseline replay, then
  3 and 1 with the fix. The first launch fixture had 29 on its line before
  the clearance change and zero afterward. The wall, doorway, 10 cm kerb,
  false depression and cold replacement probes passed. The Guardrail 9
  strip still blocked hundreds when deliberately enabled and stopped
  far fewer with normal filtering.
- Installed locally as `PhysXLoader.real.dll` with rollback
  `PhysXLoader.real.dll.v98`. Game verification is pending.

## v98: reconcile raised bake floor patches (2026-12-08)

- In the last-mission capture `PhysXRecord-20261208-174912.bin`, repeated blasts
  stopped along the ends of flat bake patches at world X=70 m and X=75 m.
  Aligned level collision extended smoothly across those boundaries. The
  exposed sides of the bake prisms caught debris on the lower approach.
- Card mode checks nearby upward-facing bake faces around the floor. It looks
  for coverage and a height discrepancy in aligned level triangles, then
  confirms the replacement surface against live game rays. The existing hole
  fill uses the remaining bake and the original level triangles. The check
  is geometry-driven and uses a 3 ms target per build. Walls and props keep
  their own collision and an unverified patch stays in the bake.
- A deferred fit may already have spawned provisional bake prisms. They
  remain until the new prisms cook successfully, then are retired using the
  normal mesh work budget. A failed cook keeps the provisional actors.
- Offline PhysX 2.8.3 replays in `%TEMP%\graw-v98-review` cut the two peaks from
  113 to 13 and 78 to 14. A third line of flecks travelling alongside a baked
  column changed little (144 to 140). The Guardrail 9 strip, genuine 10 cm
  kerb, missing pillar, doorway and deferred replacement probes passed.
- Installed locally as `PhysXLoader.real.dll` with rollback
  `PhysXLoader.real.dll.v97`. Gameplay verification is pending.

## v97: align level collision from static mirrors (2026-12-08)

- In card mode, the live shim can register GRAW's level triangles using
  stationary shapes that appear both in the level scene and the debris fluid
  scene. A local box and its world-space convex copy match when their eight
  posed corners agree. At least three separate anchors must support the
  same horizontal translation, cover at least a metre in plan and win
  against repeated arrangements. Three ground rays must also agree.
- The shim tries the match at startup and when a new level scene finishes
  its first harvest. It uses the existing ground-ray fit if the matching
  shapes are sparse, disagree, or run out of time. Accepted offsets are
  cached for the scene harvest. The shim log says `level shape alignment`
  and includes the source scene, world offset and number of mirrors.
- The x86 harness in `%TEMP%\graw-v97-align-review` uses the Guardrail 9
  capture's native triangle and shape data with simulated game rays.
  It found `(148.34564, -373.53662)` m from six mirrors at startup and
  after a late harvest, matching the offline export. Repeated props with
  tied votes, mismatched ground and sparse anchors all used the fallback.
  A replay of the street shot peaked at 17 flecks on the old bake edge.
  The existing deferred-ground and seam harnesses also passed.
- Installed locally as `PhysXLoader.real.dll`. Rollback is
  `PhysXLoader.real.dll.v96`. Live gameplay verification is pending.

## World-space collision export (2026-12-08)

- `tools/ppu-recorder/collision_export.py` combines the R_TRIMESH level mesh,
  the particle scene's recorded shapes and poses, and the original PPU bake
  dump for one emitter. `--shim-log` ties the emitter handle, position and
  fluid scene to the bake sequence. The export keeps the OBJ layers, raw
  bake and exact recorded mirror shape data separately.
- Registration uses matching static box corners rather than ground heights.
  The Guardrail 9 capture `PhysXRecord-20261208-164704.bin`, emitter 7,
  uses bake 5 and particle scene `3566bde8`. Six static mirrors matched
  level scene `37474b88` at offset `(148.345646, -373.536633, 0)` m.
  The largest anchor corner discrepancy was about 0.043 mm. The prior fitted
  offset was `(148.335, -373.530, 0)` m, about 1.3 cm away. The aligned road
  still lacks the raised strip in the bake at Y = -367.50 m.
- The tool reconstructs world geometry from registered inputs. It does not
  capture the engine's pre-rebase meshes directly or export the shim's
  cooked prisms. The recorder has no individual actor deletion events.
  See the recorder README for using a measured offset if anchors are absent
  or ambiguous.

## v96: suppress verified false ground strips (2026-12-08)

- Installed locally as `PhysXLoader.real.dll`. Rollback is
  `PhysXLoader.real.dll.v95`. The game INI still has `SharedParticleCap=0`.
- The Guardrail 9 recording `Recording 2026-12-08 164909.mp4` and capture
  `PhysXRecord-20261208-164704.bin` show flecks stopping along Y = -367.50 m.
  An upper strip in the bake sits above the asphalt. Treating its triangles
  as solid prisms makes the edge a barrier. The same strip was in the v94
  capture. The v95 wall fallback made no difference in the collision replay.
- `FilterBakeStrips28` checks narrow, upward-facing strips in any card-mode
  bake with `CardFill=1`. It removes individual sections only where the bake
  already contains a supporting floor and GRAW's downward rays agree that
  the floor continues beneath and on both sides. The rays start above the
  strip so they can see an actual kerb top. Sections lacking that evidence
  keep their original collision. The cuts are cached per burst so the later
  ground rebuild uses the same geometry. The query pass is limited to 64
  rays and checks a 4 ms deadline between sections.
- The x86 PhysX replay at `%TEMP%\graw-v97-review\replay-street.cpp` used
  captured geometry and 73 us simulated game rays. Peak flecks in the 5 cm
  band fell from 284 to 45 and from 265 to 17. Axis-aligned and rotated
  synthetic tests removed false strips while retaining real 10 cm kerbs.
  The missing pillar, open doorway and colonnade tests also passed. Live
  gameplay testing remains pending. The original AGEIA video does not
  show this street, so card behavior at this seam is unverified.

## v95: recover walls omitted from the bake (2026-12-08)

- With `Style=card` and `CardFill=1`, the shim looks for missing wall faces
  in the same registered level mesh used for ground fill. This also runs
  when the baked ground has no holes. Wall candidates come from GRAW's
  triangles and must match the live game's horizontal collision queries
  at multiple points. Baked faces are kept, and the colonnade clipping
  applies to copied walls. Wall checks and cooking share the existing
  per-frame mesh budget. If the shim cannot register the level mesh or
  confirm a face, it leaves that face out.
- In the Guardrail 9 video `Recording 2026-12-08 163410.mp4` and capture
  `PhysXRecord-20261208-163301.bin`, both bakes omit the pillar opposite
  the metal container. The captured level mesh has the face near
  Y = -369.99 m. About one second into the second shot, 80 flecks were
  recorded inside a conservative rectangle in the pillar.
- The x86 replay at `%TEMP%\graw-v95-review\missing-wall.cpp` uses both
  recorded bakes and the captured level triangles to simulate the wall
  rays. The two 1,800-fleck replays dropped from 26 and 33 peak flecks
  inside the test rectangle to zero. The replay also passed with no
  ground holes. A synthetic doorway remained open when stale level
  triangles spanned it, and the colonnade clip removed candidate faces
  across the opening. With simulated 73 us horizontal rays, the largest
  mesh work slice in these replays was 2.37 ms. The existing seam and
  deferred ground regression probes also passed.
- Installed locally as `PhysXLoader.real.dll` with `PhysXLoader.real.dll.v94`
  for rollback. The installed INI still has `SharedParticleCap=0`. In-game
  testing of the live wall queries is pending.

## v94: move with GRAW's selected debris colliders (2026-12-08)

- Installed locally as `PhysXLoader.real.dll` with `PhysXLoader.real.dll.v93`
  for rollback. At the owner's request, the game INI now has `SharedParticleCap=0`,
  pending confirmation of the original card's full-pool behavior.
- In card mode, the grenade and launcher debris now copy dynamic actors
  directly from the game's own fluid scene after a completed fetch. This
  uses GRAW's original mirror query and its slot and size filters. The
  world-space poses need no chunk-scene offset. The solver follows a mirror
  while GRAW keeps it in that scene and releases its copy on removal.
  Legacy modes and other authored effects use their existing moving colliders.
- The Guardrail 9 recording `PhysXRecord-20261207-235524.bin` has 19 dynamic
  convex mirrors near the 67.20 s shot. The 81.73 s shot has two at 6.63 m
  and 6.87 m from the blast to the actor origins. A radius applied to the
  copied actor origins would discard both. The x86 `card-chunks.cpp` harness
  in `%TEMP%\graw-v94-review` recooked both recorded convexes and tested
  movement past the old 12 m radius, exclusion of unrelated nearby bodies,
  caller-scene isolation, an incomplete fetch, and removal. Gameplay testing
  is pending.
- Repeat blasts on original hardware are visible at 3.167 s and 7.467 s
  in `C:\Users\spark\OneDrive\Videos\Screen Recordings\Screen Recording 2026-12-03 234613.mp4`.
  The second impact starts smoking around 7.400 s and destroys the truck.
  Registering the road on the near kerb shows flecks from the first blast
  still on the road at 7.9 s, after the second blast. The footage shows that
  the first debris cloud wasn't cleared wholesale. Flash, smoke and the truck's
  own debris hide the emission point, and the clip doesn't show whether the
  two shots shared a full fluid or how many new flecks it admitted. See
  `%TEMP%\graw-v94-review\repeat-blast-track.py` for the registration.

## Possible follow-ups
- **Debris lifetime at the end of a blast.** The recorded game emitter asks
  for 5 s per fleck. The shim varies lifetime from 4.75 to 5 s. Compare the
  disappearance timing against the original card footage and use the result
  to check how slots free up during overlapping shots.

## v87: authored fluid effects (2026-12-04)

- v87 (`01ed906`) is installed locally as `PhysXLoader.real.dll`. The rollback
  is `PhysXLoader.dll.v86b`. The public release tag was still v86b then (v89k released 2026-12-05).
- The v86b baseline `PhysXRecord-20261204-174028.bin` captured the embassy dust
  emitter at 648.074 s. Its descriptor confirmed a pool of 20,000, SPH mode,
  200 particles per second, six-second particle life and damping 1.0.
- The v87 retest `PhysXRecord-20261204-175411.bin` ran the same emitter twice at
  the same position. Both used the authored settings and launched at 6 m/s.
  The recorder sampled 601 and 598 live particles about three seconds in, with
  peaks of 959 and 950. Median solver density at three seconds was 906.64 in
  both runs. The v86b baseline wrote a constant density of 1. The v87 session
  logged zero exceptions at shutdown. Comparison footage from the original
  AGEIA card for this embassy effect is still unavailable.
- `AcquireFluid` reads the 2.3.3 creation descriptor and `Hook_CreateEmitter`
  captures the emitter descriptor. `IsTunedDebrisEffect` recognizes the grenade
  and launcher signature found across the existing recordings. These still use
  the tuned spray, 8.64 m/s by default, and their existing slide and draw behavior.
- Other effects use `EffectFluidDesc28` and `MakeEffectEmitter28` to configure a
  2.8.3 CPU fluid with a native emitter. They keep the fluid capacity and emitter
  quota, flow or pressure mode, rate, shape, pose, spread, lifetime, damping,
  adhesion and interaction mode. SPH keeps the descriptor's spacing, density,
  stiffness and viscosity. Launch speed uses the converted descriptor value up
  to `SpeedCap`. PhysX returns remaining lifespan and density to the renderer.
  The grenade-specific settling and sprite overrides apply to debris only.
- Authored effects use the existing 2.8.3 scene gravity and collision policy.
  Translation of the 2.3.3 external acceleration and changes to emitter state
  after creation other than release still need real mission data. Repeat-blast
  pool sharing and moving-collider selection are outside this change.
- The x86 probe at `%TEMP%\graw-v76-review\authored-effects.cpp` exercises the
  hook path against the installed 2.8.3 DLL. It passed the recorded grenade and
  launcher signatures, a 20,000-capacity SPH effect, capped fast spray, a 50-second
  pressure effect, lifetime expiry, continued emission at quota zero and emitter
  slot reuse. The `authored effect pool=...` log line identifies the translated
  settings when the game triggers an effect. The emitter translation follows the
  [original SDK descriptor](https://raw.githubusercontent.com/FWGS/XashXT/master/phys_shared/fluids/NxFluidEmitterDesc.h).

## v88: where the game bakes nothing (Claude, 2026-12-04)

- **Installed:** v88 as `PhysXLoader.real.dll`, rollback `PhysXLoader.dll.v87`. Not yet
  tested in game. Built on Codex's v87.
- **Owner's report:** on the embassy level (Mission 3) "there's a raised area with stairs,
  the grenade debris falls through it and disappears".
- **Why (v87 log, 17:59, four grenades at z 4.0 / 8.5):**
  - The game called `NxCookFluidHardwareTriangles` for none of them, and its mirror copied
    no shapes. Elsewhere on the same level every grenade bakes (the 17:48 street blasts).
    So the card's own collision was empty here.
  - Card mode then had only its safety plane. For two blasts the ring rays found the
    ground beside the terrace, so the plane was at 2.47 m under the 4.0 m terrace, and
    the flecks fell 1.5 m through it out of sight.
  - The level triangles were there (the chunk scenes), but this blast's set of chunk
    scenes is read about 1 ms after the burst starts, and the old fallback (`LvlPick`)
    needs the ray-map offset fit, which card mode never runs.
  - Whether the card's debris also fell through here can't be known without footage.
    With nothing baked and nothing mirrored, it had nothing to land on either.
- **What v88 does (`MeshBegin28`, `CardFillPick28`, `TickBurst28`):**
  - Card mode with no bake (`mNoBake28`): `CardFillPick28(f, NULL, NULL, ...)` treats
    every cell as a hole and lines a scene up with the game's ground rays (the v86 fit:
    `LmRegisterWide`, pinned and unique, cached per scene content).
  - If it is used, **all** of the scene's triangles within 15 m (walls, stair risers,
    treads) and its static shapes go in, like the v69 level path. v86's hole fill only
    adds ground because the bake is there too; here there is nothing else.
  - If no scene has been read yet, the burst tries again on each of the next 40 ticks
    (`F28_NOBAKE_RETRY`, `mMeshRetry28`) until the rays have been cast once
    (`mFillFinal28`). On success it cooks the nearest 4 m at once (`MeshStep28`, start
    budget). Retries are quiet; only the last failure logs.
  - `mFill28 = n`, so the draw check only lifts flecks near the safety plane, as on
    filled ground.
- **Log lines:** `... using mirrored shapes and safety floor: no PPU bake ... -- trying
  again for a few ticks`, then `level triangles found N tick(s) after the start` and the
  `ground = ...` line ending `all of them: the game baked nothing here (v88)`. A refusal
  logs `bake holes (349 of 349 cells): scene[..] fitted ... -- not used (...)`.
- **Ask the owner to check:** grenades on the embassy terrace and its stairs stay on
  them; whether those blasts hitch. The fit casts 349 game rays in one tick: v86 bursts in
  the 17:48 log show "setup 33.8 / 54.4 / 40.0 ms" in one frame. Spreading the rays over
  frames is the obvious next fix if the owner notices.

## v88c: the monument stairs are a ramp in the physics data (Claude, 2026-12-04)

- **Installed**, rollback `PhysXLoader.dll.v88b`. Not yet tested.
- **Owner on v88b:** "no change, they're travelling down the slope just under the stairs".
- **Found (recording `PhysXRecord-20261204-191300.bin`, emitter 0, scene offset
  (-22.988, 2.344), `stairprof.py` in Claude's scratchpad):** around the blast at
  (-23.0, 2.4, 4.0) the chunk scenes' level triangles drop in straight lines from 4.0 m
  to 2.5 m (normal z about 0.88, about 28 degrees) with no treads: the monument's stairs
  are a **ramp** in GRAW's physics data. The game's ground rays (`F28_GROUND_SLOT`) fit
  those triangles within 1 cm (334 of 346), so they see the ramp too. The card's bake
  would have been built from the same geometry. The debris slides down the ramp, which
  runs under the visible step edges.
- **v88c:**
  - `StairProbe28` (diagnostic, first 4 card bursts with a slope): on the nearest slope
    triangle within 8 m, casts 41 rays 5 cm apart along the downhill line with the
    ground, default, sight and every-slot masks, and logs the hit heights (cm). If any
    mask shows treads and risers, that mask can give the steps.
  - Registration: up to 4 candidate scenes (was 2); each scene slot's last good offset
    (`g_cardLast28`, survives `LvlFree`) is tried first against the new rays (inliers
    >= 40 and 30%, 0.3 m shifts lose the margin). In the v88b log two of four stair
    blasts failed: one candidate set had no triangles here, and one wide fit picked
    (-23.31, 1.55) with the true (-22.98, 2.36) as its rival.

## v88b: the fill waits for this blast's level triangles (Claude, 2026-12-04)

- **Installed** for the next game start (the game was running: v88 renamed to
  `PhysXLoader.dll.v88`, the rollback). Not yet tested.
- **Owner on v88:** better, but on the embassy monument's round stairs the flecks
  "don't travel down this stair area, they just teleport down".
- **v88 log (18:58-18:59):** this time the game *did* bake (60 triangles, 8-10 near each
  blast), so v88's no-bake path never ran and v86's hole fill applied. It worked for one
  of four blasts. In the others, flecks fell through the unbaked steps to the safety
  plane 1.5 m down, and the v83-v85 draw fix lifted their drawn height to the steps,
  so they looked like they jumped down.
  - Two blasts: "no scene's level triangles reach here". The game builds a new set of
    chunk scenes for each blast and the shim reads them about 1 ms after the burst
    starts. v88 only retried when there was no bake at all.
  - One blast: no fill line at all. Both scenes had been refused (`cardState 2`) 7 s
    earlier for the embassy dust, 75 m away, and the refusal was cached for every blast.
- **Fixes:**
  - `CardFillCands28` (split out of `CardFillPick28`) finds the scenes that can reach a
    burst. With none yet (`mFillWait28`), any card burst waits up to 40 ticks; once one
    reaches it, `MeshFree28` drops the bake-only ground and `MeshBegin28(f, 1)` builds it
    again with the fill (bake from `mOwner28`). Prisms already cooked stay; the bake's
    few are cooked twice, which is harmless.
  - A refusal now holds only within 4 m of where it was decided (`cardRef`).
- **Log:** `... reach here yet -- waiting a few ticks`, then `level triangles reach here
  N tick(s) after the start -- ground rebuilt with them`.
- **Also reported, not investigated yet:** looking down, the screen is mostly black
  (HUD and a grass tuft drawn, no world).

## Rubble pop-in: investigated, dropped (v89l-v89p reverted) (Claude, 2026-12-05)

Owner: ordinary level rubble (there before any blast, not PhysX) and grass pop in close to
the player. Out of the shim's scope; owner agreed to leave it after these all failed in game
(the code was reverted, these notes are what is left):

- Not the camera: far plane 6000 m. Debris chunk check VA 0x56BB10 (only caller the
  SimpleUnitVisualizer ModelGroup render 0x61C710) and dsl::Model's 0x73EDB0 are frustum plus
  a sphere list, no distance. SimpleUnit groups are only a blast's flying chunks (~7 s; the
  update 0x61DAD0 shows a chunk only within its particle's birth/death times +0x40/+0x44).
- Not settings files, object `max_distance` (no rubble object sets one), or
  `EffectSurfaceParameters` far/near_distance_clip.
- Not the mass-unit spawn data: changing `mass_object_brush_small` (17/18 m) in
  data/units/mass.xml, the units' xi:include macro text, and the baked spawn strings in the
  three compiled units files (patch 0x54130, quick 0xAE0170 / 0xB663FC) changed nothing, not
  even grass. Hooks on the spawn parsers (0x547340, the type loader near 0x54A990, 0x5508C0, via
  the xml float reader 0x40CDA0) and on the spawn update 0x54FA80 were never called.
- Unexplored: the pooled path (`SimplePooledUnitTypes::update(Viewers, float)` per the debug
  type info in quick.bundle) and level-baked brush data.

## v118 pilot: the pooled rubble spawn distance (2026-12-09)

- The owner retested the loose brush XML and saw the same pop-in. The session
  at 21:53 had zero grenade bursts and bullet hits around (170.5, -168.4) m.
  Mission 01 places `b_debris_pipe`, `b_debris_bricks` and
  `b_debris_half_brick` around wrecked van unit 387. The five `b_debris_`
  types use the pooled unit path. This is separate from the non-pooled update
  at 0x54FA80 that v89p tried.
- GRAW looks up the linear radii in cm at 0x5502A0 from pool insertion, the
  one-viewer and multi-viewer spawn passes, and despawn. In v118 the optional
  `[Effects] GroundDebrisRange` setting raises the radii of those five named
  units only. Each call site is checked before installation. The local trial
  uses 35 m to spawn with a 38 m minimum despawn radius. The ineffective loose
  XML and compiled override are archived under `%TEMP%/graw-rubble-render`.
- The x86 test in that folder used the installed executable's call bytes,
  verified clean rejection of a mismatched site and tested the range edits.
  Gameplay still needs the owner's verification. A `ground debris pool:` line
  with a `b_debris_` name records the live pool distances, while the startup
  line alone only confirms the patch was installed.
- The owner's 22:14 trace confirmed that all eight bricks and pipes beside
  wrecked van 387 were active by 34.33 m and stayed enabled through repeated
  crossings of the visible cutoff between about 13 and 17 m. The shared
  `brush_debris` material uses `<clip_plane value="0 0 -1 1500"/>`.
  The local install now overrides that plane to 3800 cm in both source and
  compiled `Local/english/objects/brush/debris/materials.xml` files. The
  `concrete_debris` material keeps its stock definition. The active backend
  is normal v118 with `GroundDebrisRange=35`. The trace build and session log
  are archived under `%TEMP%/graw-rubble-render/trace-v118`. Visual verification
  of the material override is pending.

## v119 extends the range for placed rubble and litter (2026-12-09)

- Ten of the eleven campaign `massunit.bin` files contain the seventeen rubble,
  rubbish and paper flyer brush types. The same definitions are used in
  multiplayer maps. The pool hook applies the opt-in range to those units
  wherever the game places them. The x86 test checked all seventeen names and
  the installed executable's call sites.
- `ground_debris_materials.py` generates five material overrides in both game
  formats from the local bundles. The rubble and rubbish clip planes move
  from 15 m to 38 m. The three placed flyer variants keep a 4 m fade band,
  now from 31 to 35 m. The generator verifies the parsed changes and rejects
  a different existing override. It can be rerun with the same settings.
- Installed v119 locally with `GroundDebrisRange=35` and all ten material files.
  The rollback DLL is `PhysXLoader.real.dll.v118`. The other eight loose files
  added in v119 are under `Local/english/objects/brush/trash` and `flyers`.
- The owner approved the 35 m trial and requested 60 m. The same v119 backend
  now runs locally with `GroundDebrisRange=60`. The updated materials use
  63 m clip planes and a 56–60 m flyer fade. The x86 test confirmed all
  seventeen brush types get 60 m activation and 63 m release distances.
  The previous settings and materials are in
  `%TEMP%/graw-ground-range-60/installed-at-35m`.

## Online references checked for authentic settings (Claude, 2026-12-05; no code change)

**PhysX 2.x docs.** The 2.8.1 SDK help files (`PhysicsSDK.chm`, `PhysXDocumentation.chm`) and
release notes back to 2.3.2 are mirrored in GitHub repo `badotter/badotter-ogitor-physx`
(`Dependencies/physx/Docs`, `release_notes.html`). NVIDIA no longer hosts them.
- 2.8.0 renamed the 2.3-era fluid fields: `staticCollisionAdhesion` became
  `dynamicFrictionForStaticShapes`, `dynamicCollisionAdhesion` became
  `dynamicFrictionForDynamicShapes`, and `*CollisionRestitution` became `restitutionFor*Shapes`.
  So the game's "adhesion" (desc 0x94/0xA4) is dynamic friction: the share of tangential
  velocity removed at each contact. 1 sticks, 0 slides. That is the shim's mapping already.
- The fluid damping is "applied similarly to the damping parameter for rigid bodies"
  (reasonable 0-1). It is a global velocity damping, not a per-contact one.
- 2.3.2 added `motionLimitMultiplier`. The notes say it "effectively limits the maximal velocity
  of a particle", and the emitter docs say emission speed is bound by it. 3.6 is the SDK
  default (3 x kernelRadiusMultiplier), so GRAW kept the default. This confirms the per-step
  speed cap. Nothing in the docs explains the ~120 steps/s seen in the PPU video: compartments
  only have `timeScale`, and fluid scenes (2.3.2: "a special hardware scene") step with the scene.
- `collisionDistanceMultiplier` only arrived for hardware fluids in 2.6. GRAW's 2.3.3 card
  kept no gap between flecks and surfaces.

**PPU stills** (no measurable video survives: the Tom's Hardware zips, the PC Perspective
fileshack links and an AnandTech forum owner's AVI are all 404 and not in the Wayback Machine):
- bit-tech BFG review p.4, 1600x1200 originals
  (`images.bit-tech.net/content_images/2006/05/bfg_ageia_physx_ppu_review/{car1p,car2p,wallp,sparksp}.jpg`,
  PPU off is the name without `p`):
  - grenade on a car: dozens of dark 10-20 cm chunks; a moment later, chunks above the
    third-floor windows and fine dark specks in the dust near the ground;
  - "it all fades away to nothing shortly afterwards";
  - pistol shots on a stone wall: dozens of 3D rocks (2-15 cm) and spark streaks;
  - bullet sparks on a car bounce on the road and the body and fade after a few seconds.
- PC Perspective BFG/ASUS reviews p.4-5 (550 px only): with the card, shots at a kerb throw a
  fountain of small dark specks (`graw-physx-7`); without it, only a dust puff.
- The chunks, rocks, specks and sparks are the game's `bullet_*_physx` / `efx_*` rigid-body
  `<particle_effect>`s (see "Every PhysX fluid effect"). They run on NVIDIA's 2.3.3 CPU core when
  the selector's 30 m check passes (v89g: it does). They are not the shim's fluid. The stills
  are a visual check for the owner, not tuning data. `Damping` 0.3 / `Bounce` 0 /
  `GroundStickiness` can only be checked against the owner's PPU video.

**More PPU references (2026-12-09).** None covers how the 2.3.3 card ran GRAW's fluid
in detail. The internals were never published beyond the patent.

- PhysX 2.8 user guide as a PDF (readable with a simple text dump):
  `www2.denizyuret.com/bib/nvidia/PhysX28/PhysXDocumentation.pdf`. It covers fluid
  compartments, packets, collision, hardware limits and mesh paging. See the GPU handoff
  note for the parts that matter here. It also says hardware fluids were the default and
  software fluids were the slower fallback.
- AGEIA patent application US 2005/0075849 (granted as US 7,895,411; also US 7,739,479).
  The chip has a RISC control engine (PCE), a data movement engine (DME) and a
  vector/VLIW floating-point engine (4 VPEs of 4 VPUs). It uses double-buffered on-chip
  memory with no caches, and talks to the host through command and response queues.
- Blachford, "Lets Get Physical" parts 1–3 (blachford.info): a readable walk through the
  patent. Card facts: 125M transistors, 130 nm, 128 MB GDDR3, about 28 W.
- Greathouse, EECS 573 case study (2007, computermachines.org/joe/presentations/PhysXArchitecture.pdf):
  - the same block diagram;
  - estimates 96 FP ops per clock;
  - "PhysX is a lot like Cell".
- Müller (AGEIA head of research), "Real Time Fluids in Games", SIGGRAPH 2007 course
  (cs.ubc.ca/~rbridson/fluidsimulation/GameFluids2007.pdf):
  - PhysX fluids are SPH or particles without interaction (spray, splashing);
  - neighbours are found with a spatial hash;
  - collision detection is named as a main bottleneck.
  - The SPH basis is Müller, Charypar & Gross 2003 (SCA, "Particle-Based Fluid Simulation
    for Interactive Applications").
- Yeh et al., "ParallAX" (ISCA 2007): academic work on physics processor design, with
  PhysX as related work. Not GRAW-specific.
- GRAW 1 reviews list it as PPU debris only, with no fluids named.
  - PC Perspective 2007: "Ageia's PhysX brings new physical realism to ... GRAW".
  - Already noted above: bit-tech, Hexus, TechPowerUp, The Register.
- Dead ends: the physxinfo.com wiki and release-note pages are now spam, and the
  gamedev.net fluid-vs-trianglemesh thread (topic 480878) returns 403.

## v89q: DustFallSize defaults to 1.5 (Claude, 2026-12-05)

Owner tried 2 and 1, then chose 1.5 as the default (released as v89q). Only the default
changed: `g_cfgDustFallSize`, PhysXShim.ini, README. v89l-v89p were the reverted
rubble draw-distance experiments, hence the jump.

## v89k: authored effects bounce as authored; DustFallSize (Claude, 2026-12-04)

Authenticity audit (owner asked what else might be missing or not authentic):

- Only four fluid effects are reachable from gameplay selectors: `GrenadeExplo_physx`,
  `GrenadeLauncherExplo_physx`, `embassy_dustfall_physx` (only in quick.bundle's level data),
  `heavy_bullet_sandbag_physx`. All four appear in the recordings (emitter speeds 600, 540,
  600 / 20000 particles, 4.0 / 20 particles). `Dust`, `fluid_smoke`, `foam`,
  `heatshimmer_physx`, `shrapnels` and the `*_test` effects are referenced by no selector.
- Every recorded fluid desc has restPPM 50, motionLimitMultiplier 3.6 (offset 0x54), so the
  card's cap is 3.6/50 x 120 = 8.64 m/s for all four (matching the video).
- Not authentic by the owner's choice: `Stairs`, `CardFill`/level-ground fill. Tuned to the
  PPU video instead of copied (grenades only): Damping 0.3 (game 0.6), Bounce 0 (game 0.3),
  GroundStickiness 0.008 (game 0.02 at 60 Hz), Settle/Creep (2.8.3 has no static friction).
- 2.3.3 NxFluidDesc: static restitution 0x74, static adhesion 0x78, dynamic restitution 0x7C,
  dynamic adhesion 0x80 (recorded sandbag 0.1/0.8/0.5/0.5, dust fall 0.3/0.02/1/1). Note
  `FD_LEGACY_ACCEL` (0x74) is really static restitution; the external acceleration is
  0x68-0x70 (dust fall (0, 0, 6500)).

v89k: authored effects take their own restitution (fd 0x90 static, 0xA0 dynamic) instead of
`Bounce`/`ChunkBounce`; the grenades are unchanged. `[Effects] DustFallSize` multiplies the
dust fall's sprite size in the render hook (fluid flagged `dustFall` in createEmitter: authored,
>= 10000 particles, >= 5.5 s); the owner's game ini has 10 to see what the effect is.

Owner's video at x10 (2026-12-04 22:28): the dust fall is dark specks slowly drifting down
over the ruined embassy. That is the authored effect: visualizer `spark`, normal blend,
`size="4 4"` (4 cm; the grenade's is 9 cm `one_FirePaper`), grey 68 -> 26, 200/s for 120 s
from a 13 x 13 x 5 m volume 13 m up, 6 s life (~1200 live). At 30 m a 4 cm speck is ~1-2 px,
so at x1 it is barely visible; the owner had not noticed it. Its desc asks for
externalAcceleration (0, 0, 6500) at 0x68 (scene gravity (0, 0, -9.81) at scene desc 0x04);
the grenade's asks for (0, 0, 6800) and the PPU video shows grenade debris falling, so the card
did not apply it as an acceleration; the shim ignores it for both.

## v89j: the dust fall at the card's speed again (Claude, 2026-12-04)

After comparing with `DustFall=0`, the owner asked for the PhysX dust back "with their
original PPU settings". v89h's exception is gone: every authored emitter launches at the speed
the game gives, capped by `SpeedCap` (the dust fall's 600 -> 8.64 m/s, the sandbag's 4 m/s), as
in v89g. The 8.64 m/s cap is the estimate from the owner's PPU grenade video; the card's real
motion limit for this effect is unverified. Game ini back to `DustFall=1`.

## v89i: [Effects] DustFall switch (Claude, 2026-12-04)

The owner wanted to see the embassy explosion without the PhysX dust. The `embassy_dustfall`
selector has only the physx choice (no plain fallback), so without a card nothing showed
there. `DustFall=0` skips the burst for an authored emitter of >= 10000 particles and >= 5.5 s
life (only `embassy_dustfall_physx`: 20000, 6 s); the game's fluid stays, empty. Repo ini
default 1; the owner's game ini has 0 for the comparison.

## v89h: the dust fall back at 6 m/s (Claude, 2026-12-04)

Owner: the sandbag spray at 4 m/s "looks good", but wanted the embassy dust fall back as it
was. Authored emitters whose given speed is above `SpeedCap` (the dust fall's 600) keep v87's
x0.01 (6 m/s); speeds at or below it (the sandbag's 4.0) are m/s as given. The shim has no
effect name to tell them apart; the speed does.

## v89g: authored fluid effects launch at the game's own speed (Claude, 2026-12-04)

v89f's log answered v89f: the point the selector measures from is the player (it follows
them through the level), so `max_dist="3000"` is the game's own 30 m LOD and works; with the
player inside 30 m the sandbag fluid is created (6 times in one minute of play). Leave
`PhysXHitRange=-1`.

But v87's authored-effect path multiplied the emitter speed by `SPEED_SCALE` (0.01). The game
already hands authored emitters m/s: the sandbag's `velocity="400"` (cm/s) arrives as 4.0, so
it sprayed at 0.04 m/s and just dropped. v89g uses the given speed capped by `SpeedCap`
(8.64 m/s), as the card's motion limit capped it. The embassy dust fall (600 given) now
launches at 8.64 m/s instead of 6; the owner chose to change it too (recheck it). The
grenade path (not authored) is unchanged.

## v89f: why the sandbag fluid never appears; bullet-hit PhysX range (Claude, 2026-12-04)

The user shot sandbags with the SCAR-H from under 10 m and saw only brown dust; the recorder
saw no createFluid for it (only grenades and the embassy dust fall). Static read of graw.exe:

- `<effect_selector>` (vtable 0x9C5474, parser 0x588BD0, create vfunc 0x57EDD0, `__thiscall`,
  5 args, `ret 0x14`). Each choice is 0x1C bytes: effect id, `physx` byte at +4, `max_dist`
  float at +8 (cm, -1 when absent), statsblock rules at +0x10. The first choice that passes wins.
- A physx choice fails when 0x570D40 (PhysX present: [0xB71FF8]+0x89, mode [0xB700A0]+0x314
  not 0/3) is false, or when arg 5 is non-null and |pos(+0xB0 of arg5->vfunc6()) - arg1+8| >
  max_dist. With arg 5 null the distance is 0.
- In the bundles every bullet `*_physx` choice has `max_dist="3000"` (30 m); `GrenadeExplo_physx`
  has none. `heavy_bullet_hit_physx` and `bullet_hit_physx` are only a sound; the only bullet
  effect with a fluid is `heavy_bullet_sandbag_physx` (one emitter, 20 particles, 400 cm/s,
  `max_particles=2000`). `bullet_sandbag_physx` (5.56) has particle effects only.
- Since grenades pass the same PhysX check, the 30 m test is what fails. What arg 5 is (the
  camera?) was not settled statically.

v89f hooks 0x57EDD0 (7-byte prologue `83 EC 10 53 8B 59 44` checked) and logs, for selectors
with a physx+max_dist choice, the distance the game measures, both points, the PhysX check and
whether the physx choice passes ("effect selector #N"). `[Effects] PhysXHitRange` (-1 default =
the game's 30 m, 0 = any distance, N m) rewrites the choice's max_dist for the call only.

## v89e: flat ground near a wall hit; ground from the game's rays as the last resort (Claude, 2026-12-04)

- **Installed:** v89e, rollback `PhysXLoader.real.dll.v89d`. Not yet tested in game.
- **Owner's report on v89d:** "no change when shooting the wall".
- **Why (v89d log 19:46:11 / :26):** launcher hits 6-7 m up the wall over the flat 4.0 m
  terrace at x = -12. The only scenes that covered the blast fit "flat" (291 vs 289 at
  0.3 m off). The safety plane was at 4.00 (all 16 ring rays at 4.5 / 9 m found terrace),
  and a PhysX plane pushes anything below it up onto it: flecks reaching the stairs 12 m
  away sat on the plane above them.
- **Offline check** (scratchpad `flatsim.py` / `flatsim2.py`, recording
  `PhysXRecord-20261204-194541.bin`, truth = scene 0x39E93EC8 at its pinned offset
  (-12.310, 1.948)): with a scene that has the stairs, the cells alone pin the fit
  (margin 14-19) and 1 m far rays pin it strongly (54-92). The scene the game offered
  (0x39DEC980) has no stairs near: cells margin 2; with far rays margin 7, and its best
  offset moved 1.9 m. So far rays only help when the scene has the features.
- **What v89e does:**
  - `CardFillRaysFar28`: when a wide fit is "flat", 1 m rays from 7 to 14 m out are added
    and the same fit is run again, needing a margin of 12 or 2% of the inliers.
  - A known offset no longer needs the flatness test when its content is known to be
    the one pinned: the kept copy (`LVL_KEEP`), and a slot's last offset while it holds the
    same set (`g_cardLast28[].seq/scene`).
  - Card mode casts a third ring of 8 rays at 13.5 m for the safety plane, so a terrace's
    plane goes under the stairs and street beside it.
  - `RayGround28`: card bursts (not authored effects) with bake holes and no level
    triangles get ground from the game's own ground rays on a 1 m grid out to 14 m (about
    700 rays; two triangles per square whose corners are within 1.2 m). With a bake it goes
    through the v86 hole fill (`FillPrep28` / `FillTri28`); stairs ramps in it get steps. A
    later rebuild (v88b/v89d retry) replaces it. Log `ground from the game's own rays`.
- **What the AGEIA card did there (owner asked):** it had only the game's bake (18
  triangles for these hits, inside the ~6 m mirror radius) and the mirrored shapes.
  Flecks flying beyond that had nothing to land on, so they would most likely have fallen
  through the stairs and vanished; floating is the shim's safety plane, and the level and
  ray ground beyond the bake go further than the card did.

## v89d: wait for the blast's own chunk scenes instead of fitting stale ones (Claude, 2026-12-04)

- **Installed:** v89d, rollback `PhysXLoader.real.dll.v89c`. Not yet tested in game.
- **Owner's report on v89c:** dust good, "the particles still float".
- **Why (v89c log, 19:41:40 / :51 / :58, grenades and launcher on the monument):** each
  blast made the game build a new set of chunk scenes (`the game built set #N`) in the
  same frame. The fit ran on the slots' old contents (the previous set, or the dust
  fall's), failed, and the new set was read 25-45 ms later, but nothing retried because
  some candidate had existed (v88b only waited when there was none). The burst kept the
  safety plane at the terrace's 4.00 m, which reaches out over the stairs: flecks
  floated there.
- **What v89d does:**
  - `LevelScene28.harvN` (a global harvest count, `g_lvlHarvN`) and `harvSeq` (its set's
    `seq` when read). `CardFillCands28` skips a slot whose set has been rebuilt since it
    was read (stale), and takes `newer` to accept only scenes read after a harvest number.
  - When every candidate is refused, `CardFillPick28` sets `mFillWait28` and
    `mFillNewer28 = g_lvlHarvN`; the burst arms the 40-tick retry, which rebuilds the
    ground once a newer scene can reach it (`MeshFree28` + `MeshBegin28(f, 1)`).
- **Still open:** fluid[2] at 19:41:45 hit a wall 9.8 m up over the flat 4.0 m terrace.
  Every fit there is "flat: 0.3 m off fits as well" (nothing but level ground within the
  ray cells), so it stays on the 4.0 m plane. Flecks that reach the stairs from there
  would float.

## v89c: the embassy dust fall lands on the street (Claude, 2026-12-04)

- **Installed:** v89c, rollback `PhysXLoader.real.dll.v89b`. Not yet tested in game.
- **Found in the v89 log (19:32:07) and the v88c one (19:19:17):** `embassy_dustfall_physx`
  at (-48.1, 71.0, 13.2) gets no bake, no mirrored shapes, and no level triangles (the
  chunk scenes loaded then cover the monument; every fit failed, 4 fits = 71 ms in one
  frame; the owner did not notice a hitch). Its ground was only the safety plane at
  -0.93 m, under the lowest ring ray, 0.7 m below the street the ground rays found at
  -0.24 m. What the AGEIA card did there is unknown: it had no bake to collide with either.
- **What v89c does:**
  - An authored effect in card mode whose ground rays agree (`nHits >= 3`) gets its
    safety plane on that floor (`planeLow28` is stored negative to mark it; log `safety
    plane at .. , on the floor (authored effect: its ground; ...)`). Where the ring rays
    found lower ground (2 of 16 there) the dust now rests at street height above it.
  - `CardFillPick28` skips round 2 (the wide fits) for authored effects. They still get
    the cheap checks (a slot's known offset, the kept copy). Log `authored effect -- no
    wide fit`.
  - Debris from grenades and the launcher is unchanged.

## v89b: the last level ground that lined up is kept (Claude, 2026-12-04)

- **Installed:** v89b, rollback `PhysXLoader.real.dll.v89`. Not yet tested in game.
- **Owner's report on v89:** the steps look good, but a launcher round on a higher wall
  left flecks "hovering in the air instead of going down the stairs".
- **Why (v89 log 19:32:17, blast (-21.4, 10.3, 4.9)):** the game still held the chunk
  scenes made for the embassy dust fall at (-48, 71) 10 s earlier, and read this blast's
  own set 1.0 s later (19:32:18.86), after the stream was done. All four fits failed (0
  inliers, 48 ms), so the burst had only the 12-triangle bake and the safety plane at
  2.47 m, which hangs above the lower 2.5 -> 0.1 m flights. The grenades just before and
  after lined up at (-22.669, 5.958).
- **What v89b does (`CardFillPick28`, `CardKeep28`, `g_lvl[LVL_KEEP]` = slot 32):**
  - Each scene that lines up is deep-copied (triangles, grid, shapes) with its offset.
  - The picker runs three rounds, cheapest first: each candidate's known offset, then the
    kept copy (if the blast is inside its bounds), checked with `CardFillCheck28` (the
    v88c test: >= 40 and >= 30% of the rays within 1 cm, the 0.3 m shifts lose by the
    margin), then the wide fits. The kept copy is used as `how` 5.
  - With no candidate scene at all and the copy refused, the burst still waits for its
    own scenes (`mFillFinal28` cleared again).
  - Ray casting and the offset check are now `CardFillRays28` and `CardFillCheck28`.
- **Log line:** `the level ground kept from an earlier blast at (x, y): N of M game
  ground rays ... -- USED`.

## v89: steps cut from GRAW's stair ramps (Claude, 2026-12-04)

- **Installed:** v89 as `PhysXLoader.real.dll`, rollback `PhysXLoader.real.dll.v88d`. Not
  yet tested in game.
- **Owner's choice:** after the v88c probe showed the monument stairs are a ramp to every
  game ray, the owner chose "fake the steps" over the authentic ramp. ini `Stairs=1`
  (default on), `StairRise=0.25`; `Stairs=0` gives the ramp back.
- **What it does (`StairSteps28`, called in `MeshBegin28` just before `LmMerge`):**
  - Candidates: triangles with normal z 0.78-0.94 (20-38 degrees), area > 0.01 m2,
    grouped into coplanar patches that share a corner (within 2 cm).
  - A patch is a stair ramp if it is 0.3-4 m high and `StairGround28` finds, 0.3 m past
    its foot and its top: level ground at that height, or nothing that says no (no
    triangle there, which happens past the burst's 15 m of triangles, or a slope that
    doesn't face back, like the next flight round a corner). At least one end must be level
    ground. Walls (normal z < 0.3) are ignored there. A roof fails: its ridge meets a slope
    facing the other way.
  - Cut: N = round(height / StairRise) even steps. Each triangle is sliced by the ramp's
    height lines; a slice becomes a level tread at its **upper** height (the ramp runs
    through the inner corners, so the steps sit on it, matching the owner's report that
    the flecks slid "just under the stairs"). Each height line gets a vertical riser
    quad facing downhill, from that height up one step. Prisms do the rest (treads pushed
    down, risers pushed back into the stair).
  - Replaced triangles are dropped (soup ones too: `mSoup28` and `nSoup` are lowered);
    new ones go after the rest.
- **Offline check** (scratchpad `stairtest.py`, a Python port, run on
  `PhysXRecord-20261204-191843.bin` emitter 0 at offset (-22.610, 5.631)): the monument's
  4.0 -> 2.5 m flights get 6 steps of 0.25 m, the 2.5 -> 0.1 m flights 10 of 0.24 m; one
  corner flight 13 m from the blast stays a ramp (the slope at its top faces back).
  Sculpture slopes at 7-10 m stay as they are.
- **Log lines:** `stairs: ramp (normal z ..) at (x, y) cut into N steps of r m`, the
  total with ms, and up to 4 `left as it is: <why>` lines per burst.

## v88d: stair probe result, and fits that also search around the blast (Claude, 2026-12-04)

- **Installed:** v88d as `PhysXLoader.real.dll`, rollback `PhysXLoader.real.dll.v88c`.
- **Stair probe result (v88c log, 19:19, monument stairs):** the game's rays with the
  ground mask, mask 0, the sight mask (`F28_LOS_SLOT`) and every slot all return the
  same smooth ramp, e.g. 4.00 m falling to 2.98 m over 2 m, 2.5 cm every 5 cm. **No
  collision anywhere in GRAW 1 has the visible steps.** The PPU card most likely had the
  ramp too, so flecks sliding down it is probably authentic. The probe is now off
  (`F28_STAIR_PROBES 0`); set it to 4 to run it again.
- **Line-up failures seen in the same log:**
  - A new set of chunk scenes keeps the old seed until it is re-estimated. For the
    `embassy_dustfall_physx` blast at (-48.1, 71.0) the fit searched around
    (-23.76, 5.86), the previous grenade's seed: 23 and 0 inliers.
  - The re-estimate can be wrong too: a grenade at (-22.6, 9.0) got seed
    (-46.63, -12.45): 0 inliers. The same slot lined up at (-22.610, 5.631) for the
    grenades just before and after.
  - Every offset that lined up was within about 3.5 m of its blast.
- **What v88d does (`CardFillPick28`):** if the fit around the set's seed is not used and
  the seed is more than 2 m from the blast, it runs `LmRegisterWide` again around the
  blast itself (same ±9 m, same pinned/unique tests). The log line says
  `around (x, y) (the blast)`. Cost: one more ~10 ms fit, only when the first fails.

## Every PhysX fluid effect in GRAW 1 (Claude, 2026-12-04, static reading of the bundles)

`Bundles/quick.bundle` and `patch.bundle` define 12 `<fluid>` effects. Each was traced to
the effects whose `<effect_selector>` picks it (`physx="true"`) and to the sequences and
units that start those. Only four can play:

| Fluid effect | Started by | Where | Emitter | Fluid |
|---|---|---|---|---|
| `GrenadeExplo_physx` | `GrenadeExplo` | every grenade | 1800, 4000/s, flow, 540 m/s | 5 s, no SPH |
| `GrenadeLauncherExplo_physx` | `GrenadeLauncherExplo` | every launcher grenade | 1800, 4000/s, flow, 600 m/s | 5 s, no SPH |
| `heavy_bullet_sandbag_physx` | `heavy_bullet_sandbag` via `heavy_bullet_hit` (`decal_type="bullet_hit_sandbag"`) | heavy bullets hitting sandbags, any level | 20, 100/s, **constant pressure**, rectangle 10 x 10 cm, 4 m/s | 2 s, no SPH, adhesion 0.8 |
| `embassy_dustfall_physx` | `embassy_dustfall`, element of the `cen_us_embassy_exploded_street` sequence at 4.0 s | Mission 3 embassy explosion | 20000, 200/s, flow, 600 m/s, 13 m spread | 6 s, SPH |

- Not started anywhere (definitions only): `fluid_smoke`, `water_test`, `foam`,
  `shrapnels`, `gasoline_test`, `fire_test`, `Dust`, `heatshimmer_physx`. `water_test` is
  commented out in the cistern sequence (`<!--<element type="Effect" name="water_test"
  object="efx_fluid"/> FLUIDS! -->`).
- The sandbag effect is the only one not yet seen in a recording. v87 should take it
  down the authored path (it doesn't match the grenade signature). Its constant-pressure
  emitter is the case to check.
- Other `*_physx` effects (`bullet_*_physx`, `heavy_bullet_*_physx`, `efx_wall_physx0N`,
  `efx_mainstructure_physx`, `AGEIA_cistern_horizontal` on the `ageia` effect surface)
  are `<particle_effect>` rigid bodies (units such as `beton02_box`), not fluids. They
  run as ordinary 2.3.3 actors on NVIDIA's CPU core and need nothing from the shim.
- Scripts: `fluidmap2.py` / `ctx.py` in Claude's session scratchpad (not kept). Method:
  for each `<fluid time=`, the nearest preceding `<effect name="...">`; then selectors
  and `"name"` references.

## v86: the bake's holes filled with level ground (Claude, 2026-12-04)

The owner asked: fill the holes with the level triangles, but with no seams that catch
the particles like last time ("invisible seams").

- **Installed:** v86b as `PhysXLoader.real.dll`, rollbacks `PhysXLoader.dll.v86` and
  `PhysXLoader.dll.v85`. Not yet tested in game. The game folder's ini has no `CardFill` key, so it is on (default 1).
- **Why the holes:** `PhysXBake-2/3.bin` (Guardrail 9, the 15:09 session) have almost no
  ground: only 14 and 30 of 445 downward rays within 14 m meet the bake. Most of their
  triangles are vertical faces (guardrail, kerb). The road the flecks land on is only in
  the level triangles. Bake 2 also has 80 triangles of a box-like object stored as
  `(x, z, y)` (world x, height, world y); v86 only turned `(x, -z, y)` pieces, so they were
  dropped. That is an object about 3 m from the blast (x 165.3-167.0, y -380.9 to -378.7,
  1.6 m high), not the road. **v86b** (`MeshBegin28`) turns these too: y and z swapped,
  which is a mirror, so corners 1 and 2 are swapped as well to keep the faces outward
  (offline 74 of 80 faces point out from the box centre, 6 of 80 without the corner swap).
  A piece is taken as `(x, h, -y)` if that puts it within 60 m of the blast, else as
  `(x, h, y)` if that does, else dropped. Both count in the log's "turned from Y-up".
- **Registration (the hard part):**
  - The old fit needs the ray map's ground rays, which card mode no longer casts.
  - The chunk set's seed is the blast that made the set, and the level triangles' offset
    can be up to about 7 m from it. Sets 4 and 5 were (5.0, 6.8) away, set 1 (3.2, 5.0).
    So the old ±2.6 m search around the set estimate cannot be used here.
  - Matching bake vertices to level vertices is exact (220 coincident vertices at
    Guardrail 9), but it is NOT reliable. The bake's vertical faces match repeated pieces
    at the wrong copy. In bake 1 all 104 vertical faces match at (160.45, −364.51) while
    the ground matches at (163.04, −363.01). Fits to the bake's own ground pick wrong
    lattice cells too.
  - What works: `CardFillPick28` casts the game's own ground rays (`F28_GROUND_SLOT`) on
    the 349 map cells. This happens only when at least 3 cells have no bake surface, and
    only once per scene content (`LevelScene28.cardState`/`cardHarv`).
    `LmRegisterWide` (LevelMesh.h) then searches ±9 m around the set's seed:
    - a 0.2 m coarse pass on about 200 rays;
    - the 6 best separate minima refined to 1 cm;
    - judged by exact rays (samples on the triangles within 1 cm).
  - It is used only if:
    - at least 40 rays and 30% of them are on the triangles;
    - it is **pinned**: 0.3 m off loses at least max(6, inl/25) rays;
    - it is **unique**: no other minimum at least 0.6 m away comes that close.
  - Flat or periodic spots are refused and keep the v85 behaviour. Offline that refused
    bake 5 (the colonnade's 0.5 m paving), bake 6 and bake 4.
  - Offline it found the true offset within 1–5 cm on bakes 1, 2, 3 and 7. That is 11–17 ms
    plus the rays, once per new set of chunk scenes.
- **What is added (`FillPrep28`, `FillTri28`):**
  - Only level triangles facing up (normal z ≥ 0.5) within 15 m. No walls, and not the
    level scene's cars or posts (the bake and the mirrored shapes stay the card's).
  - Each corner within 2 cm of the bake's ground is first put exactly on it. Then corners
    at one spot (2 mm) within 1.5 cm of each other are welded to one height. This happens
    **before** splitting: snapping after splitting tripled the small steps (a split corner
    on a neighbour's unsplit edge opens a crack).
  - Each triangle is tested at 7 points (centre, corners and edge middles, 10% in) along
    a vertical ±0.5 m through the bake:
    - no bake surface = hole;
    - bake within 2 cm = the same ground, so the bake is kept;
    - bake at another height = dropped.
  - Mixed triangles are split, down to 0.75 m edges and 5 levels. Big ones are always
    looked at in 16 parts, so a thin bake strip between the 7 points is not missed. An
    area with no bake triangle in its buckets is added whole, without rays.
  - The v81 colonnade trim still runs over the added part.
- **Draw (v83–v85):** with a fill, `NeedsGroundDrawCheck28` lifts only flecks within 3 cm
  of the safety plane (`F28_FILL_DRAW`), the ones that fell through a hole the fill did
  not cover. A fleck on filled ground is drawn where it is.
- **Offline check** (`tools/levelmesh-test`: `fill_export.py`, `fill_build.bat`,
  `fillharness.exe`; usage in their headers). The game's rays are simulated as the higher
  of level and bake. The step count is the 3–50 mm steps between two different flat
  triangles 2 cm apart.

  | Bake | Ground rays covered within 2 cm (bake → bake + fill) | Fill/fill steps | Fill/bake border steps | Bake/bake steps (the bake's own) |
  |---|---|---|---|---|
  | 2 (Guardrail 9) | 14 → 436 of 436 | 15 of 3,901 (≤ 5.4 mm) | 0 of 2 | 0 |
  | 3 (Guardrail 9) | 30 → 440 of 440 | 1 of 3,754 (3.3 mm) | 0 of 2 | 0 |
  | 1 | 251 → 416 of 432 | 103 of 4,035 (≤ 3.3 mm) | 22 of 281 | 16 of 1,498 |
  | 7 | 298 → 405 of 438 | 0 of 2,907 | 25 of 231 | 17 of 2,132 |

  - The border steps (4–40 mm) have the same sizes as the bake's own lips and gutters
    (6–33 mm). They look like real geometry, where the bake ends at a lip.
  - Not yet checked: real game rays (only simulated here), and fleck physics across the
    border in PhysX itself.
- **Log lines:**
  - `bake holes (N of 349 cells): scene[..] fitted to N game ground rays ... -- USED / not used (...)`;
  - `bake holes filled: ... added, ... left to the bake, ... dropped; ... corners put onto the bake, ... welded`;
  - `ground = ... + level triangles of scene[..] ... (fitted to the game's ground rays for the card's holes)`.
- `CardFill=0` in the ini gives v85's bake-only collision.
- **Ask the owner to check:**
  - Guardrail 9: flecks stay visible on the road and slide.
  - No lines of stopped flecks where the bake ends.
  - The colonnade: probably refused there, so v85 behaviour.
  - Any blast's first frame for a hitch.

## Handover to Claude (v85, 2026-12-04)

- The x86 v85 build (`7c55a7f`) is installed as `PhysXLoader.real.dll` in the game
  folder. `PhysXLoader.dll` is the pass-through recorder. The rollback is
  `PhysXLoader.dll.v84`. The game INI still uses `Style=card`. All these commits are
  local and the owner handles gameplay testing.
- The owner reported that v84 improved visibility, then noticed flecks dropping
  to the bottom of a kerb in a single frame. The owner reported that v85 looks
  good after the gameplay retest. The x86 build and synthetic kerb regression
  also passed.
- Keep the card path based on GRAW's supplied collision. The owner explicitly
  asked to stop building barriers from ray hits. The CPU shim still uses one
  safety plane. Ground rays for v83–v85 correct the rendered height only.

### Changes since Claude's v75 handoff

| Build | Commit | Change |
| --- | --- | --- |
| v76 | `1b6d0ab` | Default 120 Hz PhysX debris steps, configurable from 60 to 240. Rescaled the motion limit and ground stickiness per substep. Set moving chunk bounce and stickiness to 0.1. Updated probe19 for the new timing and contact values. |
| v77 | `431535d` | Applied the measured 8.64 m/s at emission in card mode. An upper speed limit alone let the converted game emitter launch slower. Added a kerb case to probe19. The PPU recording provided the speed estimate. Its hardware step rate remains unverified. |
| v78 | `02f72d1` | Restored floor coverage where the first authentic-collision pass left gaps and filtered unverified ray-built walls. The owner could see the flecks again and still reported lines of debris at seams. |
| v79 | `32a2bdd` | Tightened the fallback wall filter and moved fixed geometry to static contact so moving chunk restitution applied to moving pieces. |
| v80 | `e39035d` | Suppressed ray-built wall proxies overlapping the game's bake radius. Their proposed width could close an opening the bake left clear. |
| v81 | `c95f71c` | Found two vertical faces in the captured colonnade bake at X −105.25 and −104.75. `HasWalkwayFaces28` requires the matching pair before `RemoveWalkwayCollision28` trims the faces across the open paving. Preserves the short section at the end. This level-specific repair has no dependency on the height of the impact. |
| v82 | `179e911` | Card mode uses the applicable PPU triangle bake and exact static shapes mirrored from the owning scene. When the bake is unavailable it can use registered level triangles, mirrored shapes and its safety plane. Card mode skips the ray-built wall and cell paths and their replay cache. The legacy `stream` and `ball` paths retain them. The colonnade repair still applies. |
| v83 | `3adde43` | Guardrail 9 flecks could settle under pavement on the lower safety plane. Extended draw-only recovery to a maximum 0.70 m above the plane and 0.08 m above the measured blast floor. It still used the old 32-ray-per-frame allowance and some flecks flickered while waiting for a sample. |
| v84 | `e713078` | For deep card gaps, `CardGroundDraw28` samples each 0.40 m patch on its first use and shares the height and normal among the flecks. Cached misses avoid redundant rays. The deeper card correction has no per-particle quota. Raised the card startup budget from 2 to 4 ms while keeping staged setup. |
| v85 | `7c55a7f` | `CardDrawFall28` remembers the visible height of lifted flecks by PhysX particle ID. When the target height falls, it descends at 9.8 m/s² and lands at the new target. The first ground lift and a higher target still apply immediately. The change runs after `NeedsGroundDrawCheck28` in `TickBurst28` and affects rendered Z only. |

### Reference captures and verification

- Original AGEIA PPU video is `C:\Users\spark\Desktop\Recording 2026-12-03 234615.mp4`.
  Owner's local comparison is `Recording 2026-12-04 133456.mp4` and the colonnade
  repro is `Recording 2026-12-04 140952.mp4` in the same folder.
- v83 recorder `PhysXRecord-20261204-145506.bin` in the game folder recorded the
  first 50 flecks 15–36 ms from emitter creation on two Guardrail 9 shots near
  (162, −381). The shim recorded a safety plane near −0.16 m and a measured floor
  near 0 m. Grouping the recorded flecks into 0.40 m patches gave a peak of 15 new
  patches per frame per shot. This motivated the shared ground queries.
- v84 recorder `PhysXRecord-20261204-150259.bin` and its companion log cover six
  Guardrail 9 bursts. The corresponding `PhysXShim.log` showed 1,446–2,084 shared
  floor samples per burst by frame 300, with safety planes from about −0.13 m to
  −0.53 m. A copy of the shim log is in
  `%TEMP%\graw-v76-review\PhysXShim-v84-guardrail9.log`.
- The v85 retest is `PhysXRecord-20261204-150922.bin` and its companion log.
  It captured eight bursts, including Guardrail 9 and the colonnade. The v85
  `PhysXShim.log` reported zero exceptions at shutdown.
- The temporary x86 harness at `%TEMP%\graw-v76-review\guardrail-kerb-fall.cpp`
  exercised the actual ground helpers with a stubbed game raycast. It covered
  first-draw recovery of 1,800 flecks, a 10 cm step down at 60 and 120 Hz, a missing
  lower sample, a slope, cached misses, an airborne fleck and the legacy allowance.
  The 10 cm drop took about 0.14 s, within one frame of the analytic result. The
  0.40 m patches still approximate where the particle leaves the edge.
- For future collision changes, compare against this retest. Check immediate
  visibility and descent to the road at Guardrail 9 and whether debris still
  crosses the colonnade opening. Include blasts higher up on the wall.

## Historical state at v75 (2026-12-04)

- **Installed:**
  - `PhysXLoader.real.dll` = v75, behind the recorder.
  - Backups `PhysXLoader.dll.v70b` ... `.v74b`.
  - The game folder's `PhysXShim.ini` has `Style=card` and no `SpeedCap` / `SettleSpeed` /
    `CreepSpeed` keys, so the code defaults apply.
- **Debris path:**
  - Each blast becomes a 2.8.3 CPU fluid with no particle interaction (`simulationMethod 2`).
  - It is fed by `StreamOne28` in card mode:
    - 4000 flecks a second for 0.45 s, as the game's emitter asks;
    - launch angle uniform in [0, randomAngle 90°];
    - every fleck at `SpeedCap`;
    - start offsets up to randomPos 0.9 m around the impact.
  - Ground friction 0.008 per step (`GroundStickiness`), damping 0.3/s, restitution 0.
  - Settle rule (v72): flecks slower than 0.3 m/s, or creeping under 1 m/s without slowing,
    are frozen in place.
  - Ground = the PPU bake soup + level triangles + static shapes as cooked prisms; the ray
    map is the fallback.
- **Measured against the PPU video** (section "PPU video" below; scripts in
  `tools/video-measure`):
  - speed over time and reach match the probe at 8.64 m/s;
  - share still moving on the road at 4 s: video ~80%, probe 82%;
  - on the raised pavement past a kerb, the card's flecks stop almost at once.
- **Not yet compared:** the owner's own play of v75 at the video's spot (the truck by the
  palm-tree roundabout). A recording from the same view would allow a like-for-like run of
  the video scripts.
- **Unexplained:** the 8.6 m/s is 7.2 cm a step at 120 steps/s, but the game asks for
  fixed 1/60 s steps. GRAW 2 (also 1/60 s, up to 3 substeps) doesn't explain it.

## What the fix is

`PhysXLoader.cpp` builds a replacement `PhysXLoader.dll`, 32-bit, for GRAW 1. GRAW was
built against AGEIA PhysX 2.3.3 and passes SDK version 0x02030300.

- **Rigid bodies:** these calls go to NVIDIA's legacy 2.3.3 core
  (`C:\Program Files (x86)\NVIDIA Corporation\PhysX\Engine\v2.3.3\PhysXCore.dll`).
- **Fluids:** the 2.3.3 software core can't run the game's PPU-only fluids (debris,
  sparks). The shim fakes the 2.3.3 fluid and emitter objects the game sees. Each blast
  ("burst") runs as a real **PhysX 2.8.3 CPU fluid** in its own 2.8.3 scene:
  - 2.8.3's `PhysXCore.dll` and `PhysXCooking.dll` are loaded next to the 2.3.3 core.
  - Scenes are pooled, and steps run on PhysX's own thread during the game's frame.
  - A worker thread does the clean-up.
- **Particle positions:** each frame they are copied back into the game's
  `NxParticleData` buffers (`setParticlesWriteData`), and the game renders them.
- **Ground:** the 2.8.3 scene doesn't have the level, so the shim maps it.
  - It casts rays with GRAW's own Diesel `RayQuery` (world centimetres, Z-up) on a
    cell grid around the blast. 14 m scan radius, cells fine near the blast.
  - Each cell becomes a static box column, or a cooked convex slope piece on slopes.
  - Horizontal rays in height bands become wall boxes.
  - Scans are cached per spot and replayed for repeat blasts.
- **Local 2.8.3 frame:** Y-up, origin at the blast X/Y,
  `local = (wx - blastX, wz - o28z, wy - blastY)`. This swap of Y and Z is a reflection:
  triangle winding flips, so swap two indices when converting game triangles.
- **Chunk twins:** GRAW's flying chunks (real 2.3.3 actors) are copied into each burst
  as kinematic twins (box, sphere, capsule, cooked convex), so debris piles against them.
  - GRAW's 2.3.3 "chunk" scenes are offset from the world, and the shim measures an
    offset per *set*. GRAW builds 3 scenes per set: 2 chunk scenes and 1 fluid scene.
    See `ChunkSeed`, `OffSetEstimate`, `ChunkCalibrate`.
  - The seed is the blast that made the set, which suggests the game centres each new
    set on a blast.
- **Fallback:** a built-in particle sim (v44), used if 2.8.3 can't load.
- **Settings:** in `PhysXShim.ini` (template in the repo; the game folder has its own).
  The log is `PhysXShim.log` in the game folder.

## Build and test loop

- **Shim:** run `build.bat` in the repo root. It finds VS 2026 (`...\Microsoft Visual
  Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat`) or 2022. Output:
  `PhysXLoader.dll` in the repo root. From PowerShell or bash, call it through `cmd /c`
  with the full path. If that fails, call `vcvars32.bat`, then
  `cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS PhysXLoader.cpp /Fe:PhysXLoader.dll /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86`.
- **Game folder:** `C:\Program Files (x86)\Ubisoft\Ghost Recon Advanced Warfighter`.
  During development:
  - `PhysXLoader.dll` is the **recorder** (`tools/ppu-recorder`, pass-through).
  - `PhysXLoader.real.dll` is the **shim build under test**.
  - Older builds are kept as `PhysXLoader.dll.vNN`.
  - To test a new shim, copy it over `PhysXLoader.real.dll` and keep a backup of the
    previous one.
- **Each run produces:**
  - `PhysXShim.log`: the shim's own log, with a version banner at the top and per-burst
    map stats.
  - `PhysXRecord-<date>-<time>.bin/.log`: the recorder's output. Read it with
    `python tools/ppu-recorder/analyze.py <bin>` (per-fluid desc, timeline of spread,
    height, speed, rest/slide/air) and `topdown.py <bin> <outdir> --times 0.5,1,2,3,4`
    (BMP top-down debris maps).
- **Testing is manual:** only the owner can play. After building, install, commit
  locally, and ask them to test (throw grenades on open road, at kerbs, next to walls,
  on slopes and stairs).
- **Python:** has `pefile` and `capstone`. Don't use `python -I` for the RE scripts,
  because capstone is a user-site package.
- **Bash heredocs:** they turn `\\n` inside Python string literals into real newlines and
  break C sources. Write scripts with a file-writing tool instead.

## Tools

| Folder | What |
|---|---|
| `tools/ppu-recorder` | Pass-through `PhysXLoader.dll` that records particles, fluid/emitter descs, actors and triangle meshes; `analyze.py`, `topdown.py`; v69: `meshes.py` (which scene holds the level triangles, their poses, `--obj` export) and `register.py` (each scene's offset from the resting debris). See its README (format v2) |
| `tools/levelmesh-test` | `export.py` (one scene's triangles + test ray hits from a recording) and `lmtest.exe` (runs `LevelMesh.h` — the shim's merge / ray / offset-fit code — on them). `build.bat` |
| `tools/physx28-probe` | Stand-alone 2.8.3 experiments (`probeNN.cpp`, header comment = question + usage). `probe17` = slide/bounce tuning on boxes; `probe18` = triangle mesh vs convex prisms vs box ground (see below) |
| `tools/physx233-re` | Disassembly scripts that mapped the 2.3.3 vtables (no headers/RTTI). See its README |
| `tools/physx28-probe/probe19.cpp` | Flat or V-valley ground with the shim's settle rule. Modes: 0 = ball, 1 / 2 = card emitter. Prints r50, r90, v50 and the moving share every 0.5 s. Usage is in its header; see "v74" below |
| `tools/video-measure` | Fleck speeds from a gameplay video (OpenCV): `track.py` (grey frames), `blobs.py` (dark specks), `link3.py` (tracks with duplicate frames dropped, ground speed via the calibration in "PPU video"), `stop3.py` (share still moving). `pip install opencv-python` |

**Building a probe:**

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
cl /nologo /O2 /EHsc probe18.cpp /Fe:probe18.exe
```

Probes load the installed NVIDIA 2.8.3 runtime from `C:\Program Files (x86)\NVIDIA
Corporation\PhysX\Engine\v2.8.3\`.

## Binary facts

### PhysX 2.3.3 (game side, NVIDIA legacy core)

**Vtable slots:**

| Object | Slots |
|---|---|
| SDK | 4 `createScene` |
| Scene | 27 `getNbActors`, 28 `getActors`, 69 `createFluid`, 70 `releaseFluid`, 81 `simulate`, 83 `fetchResults` |
| Fluid | 1 `createEmitter`, 2 `releaseEmitter`, 9 `setParticlesWriteData` |
| Actor | 9 `getGlobalPose(NxMat34*)`, 19 `getNbShapes`, 20 `getShapes`, 25 `readActorFlag`, 26 `isDynamic` |
| Shape (all kinds) | 6 `getFlag(mask)`, 10 `getLocalPose`, 16 `getGlobalPose` |
| Box | 34 `getDimensions(out)` |
| Sphere | 34 `getRadius` |
| Capsule | 35 `getRadius`, 37 `getHeight` |
| Convex | 34 `getConvexMesh` |
| Triangle mesh | 34 `getTriangleMesh` |
| Mesh, convex or triangle | 2 `getCount`, 3 `getFormat`, 4 `getBase`, 5 `getStride`, each called with `(submesh 0, array)` |

Mesh arrays: 0 = triangles (int, stride 12), 1 = vertices (float, stride 12).

**Vtable RVAs in the known core:**

| Object | RVA |
|---|---|
| Scene | 0x12B190 |
| Actor | 0x1277D0 |
| Sphere | 0x126F08 |
| Box | 0x126FB0 |
| Capsule | 0x127058 |
| Convex shape | 0x127108 |
| Plane | 0x126E68 |
| Triangle-mesh shape | 0x1271A8 |
| Convex mesh | 0x128B18 |
| Triangle mesh | 0x12B800 |
| SDK | 0x129C18 |

Always check an object's vtable against these RVAs before calling into it (`Vt233()`).

**Game's NxFluidDesc (2.3.3), as recorded:**

| Offset | Field | Value |
|---|---|---|
| 0x44 | maxParticles | 2000 |
| 0x48 | restParticlesPerMeter | 50 |
| 0x4C | restDensity | 1000 |
| 0x50 | kernelRadiusMultiplier | 1.2 |
| 0x54 | motionLimit | 3.6 |
| 0x5C | stiffness | 0.1 |
| 0x60 | viscosity | 30 |
| 0x64 | damping | 0.6 |
| 0x68–0x70 | externalAcceleration | (0, 0, 6800) |
| 0x74 | staticRestitution | 0.3 |
| 0x78 | staticAdhesion | 0.02 |
| 0x7C | dynamicRestitution | 0.1 |
| 0x80 | dynamicAdhesion | 0.1 |
| 0x8C | simulationMethod | 2 (no particle interaction) |
| 0x90 | collisionMethod | 3 |

The shim's `FD_EXTERNAL_ACCEL 0x74` is wrong; only the v44 fallback uses it.
NxSceneDesc 2.3.3: gravity at +0x04, simType at +0x30.

**Emitter desc:**

| Offset | Field |
|---|---|
| 0x24 | pos |
| 0x38 | maxParticles |
| 0x54 | randomAngle |
| 0x58 | velocity |
| 0x5C | rate |
| 0x60 | lifetime |

The game's emitters: 600 cm/s, 4000/s, max 1800, life 5 s.

**Effect file:** it asks the game to mirror level triangles within 6 m into the fluid scene:

```xml
<sample mirror_radius="600" slot_mask="1 13 20 15 16 17" dynamic="true" collide_as_ray="true" min_area="1000"/>
```

### PhysX 2.8.3 (debris side)

**Vtable slots:**

| Object | Slots |
|---|---|
| SDK | 4 `createScene`, 5 `releaseScene`, 8 `createTriangleMesh`, 9 `releaseTriangleMesh`, 18 `createConvexMesh`, 19 `releaseConvexMesh` |
| Scene | 7 `createActor`, 126 `createFluid`, 140 `simulate`, 142 `fetchResults` |

**Cooking** (`PhysXCooking.dll`): `NxInitCooking(NULL, stream)`,
`NxCookConvexMesh(desc, stream)`, `NxCookTriangleMesh(desc, stream)`. Use an in-memory
`NxStream`: `Mem28Stream` in the shim, `MemStream` in `probe18`.

**Desc layouts:**

- **NxSimpleTriangleMesh:**
  - 0x00 numVertices
  - 0x04 numTriangles
  - 0x08 pointStride
  - 0x0C triangleStride
  - 0x10 points
  - 0x14 triangles
  - 0x18 flags
- **NxTriangleMeshDesc:** adds materialIndexStride 0x1C, materialIndices 0x20,
  heightFieldVerticalAxis 0x24, heightFieldVerticalExtent 0x28, pmap 0x2C,
  convexEdgeThreshold 0x30. Size 0x34.
- **NxConvexMeshDesc:** 0x1C bytes; flags 4 = `NX_CF_COMPUTE_CONVEX`.
- **Shape desc:** the NxShapeDesc base has a vptr, and its type is at +4. Mesh and convex
  data sit at +0x6C, meshFlags at +0x70, paging at +0x74. Shape types: 2 box, 5 convex,
  6 triangle mesh.
- **NxFluidDesc (0x15C):**

  | Offset | Field |
  |---|---|
  | 0x40 | maxParticles |
  | 0x48 | restPPM |
  | 0x4C | restDensity |
  | 0x50 | kernelRadiusMultiplier |
  | 0x54 | motionLimit |
  | 0x58 | collisionDistanceMultiplier |
  | 0x5C | packetSizeMultiplier |
  | 0x60 | stiffness |
  | 0x64 | viscosity |
  | 0x6C | damping |
  | 0x90 | staticRestitution |
  | 0x94 | staticFriction (2.3 "adhesion"; applied per sub-step, so far stronger than it sounds) |
  | 0xA0 | dynamicRestitution |
  | 0xA4 | dynamicFriction |
  | 0xB0 | collisionResponse |
  | 0xB4 | simulationMethod |
  | 0xB8 | collisionMethod |
  | 0x13C | flags |

  The particle write data follows.

## Where the tuning stands (v68 constants, still current in v75; later versions changed the ground, settling, emitter and speed, see below)

The owner's feedback drove each version:

| Version | Feedback | Changes |
|---|---|---|
| v64 | — | Took the game's own slide, bounce and damping from the recorded desc |
| v65 | "particles don't slide out far enough and they bounce a bit" | Restitution 0, lower friction |
| v66 | "don't flow out far enough and not as dense" | Full 5 s life, even launch speed (±10%), further slide, 14 m scan, 1800 particles |
| v67 | "move too much… like ants… squares" | `simulationMethod 2` (no particle interaction, as the game asks); flat ground heights snapped to shared levels (`F28_FLAT_SNAP`) |
| v68 | "strips… swarm to one side… bunch up off a curb" | Kerb-ramp corners snap onto the same levels as the flat boxes (`SnapLevel28`) |

**Current v68 constants:**

| Constant | Value |
|---|---|
| `F28_RESTITUTION` | 0 |
| `F28_FRICTION` | 0.008 |
| `F28_DAMPING` | 0.30 |
| `F28_DYN_RESTITUTION` | 0 |
| `F28_LIFE_SCALE` | 1 |
| `F28_LIFE_MIN` | 0.95 |
| `F28_SPEED_JITTER` | 0.2 |
| `F28_SIM_METHOD` | 2 |
| `F28_FLAT_SNAP` | 0.04 |
| `F28_SLOPE_ADHESION` | 0.02 |
| `F28_MAP_RADIUS` | 14 |
| `F28_WALL_RANGE` | 13 |
| `BURST_COUNT` | 1800 |

The ini can override `Bounce`, `Damping`, `GroundStickiness` and `SlideStickiness`.

v72 to v75 added ini keys:

| Key | Default | Added in |
|---|---|---|
| `SettleSpeed` | 0.3 | v72 |
| `CreepSpeed` | 1.0 | v72 |
| `SpeedCap` | 8.64 | v73; 6 in v74b, 8.64 in v75 |
| `Style` | card | v74: `ball`, `stream`, `card` |

(Historical, solved by v69 to v72: the strips, steps and kerb pile-ups came from colliding
with ray-built boxes instead of the game's triangles.)

## Current work: use the game's own level triangles as the debris ground (v69)

The plan approved by the owner has four steps:

1. **Done:** recorder v2 re-describes actors on address reuse and dumps triangle meshes.
   It is built and installed as the game's `PhysXLoader.dll`; the old recorder is
   backed up as `PhysXLoader.dll.rec1`.
2. **Done:** the 2.3.3 triangle-mesh accessors are mapped (see Binary facts).
3. **Done:** `probe18`, a 2.8.3 fluid on a cooked ground. Results:
   - **Historical result, superseded by v101.** This test accidentally selected
     an X-up legacy heightfield, so the following results apply to that descriptor.
     - 2.8.3 software fluids only collide with a static triangle mesh in fluid packets
       whose x index ≤ 0, i.e. world x < packet size (16 × kernel radius = 0.96 m at
       `restPPM` 20).
     - Anywhere at positive x every particle falls through. This doesn't depend on mesh
       position, size, tessellation, double-sided or paging flags, or y/z.
     - Even at negative x, particles slip through the seam where a road meets a vertical
       kerb face, because the mesh is one-sided with no volume.
     - Reversed winding: everything falls through.
   - **One cooked convex prism per triangle works:** the triangle extruded 0.3 m along
     its inward normal. There are no leaks anywhere, the kerb holds, and the slide
     matches a flat box slab (r50 7.46 m vs 7.74 m after 5 s over 840 seams).
     - Cost is ~0.037 ms per prism to cook and add (840 in 31 ms). Convex meshes are
       SDK-level, so cache them per world triangle and reuse them across blasts.
     - Merging coplanar triangle pairs would halve the count.
4. **Done (v69, built and installed as `PhysXLoader.real.dll`, waiting for the owner's
   test; v68 is backed up as `PhysXLoader.dll.v68`):** the prisms come from the game's
   own triangles.

### What the recording showed (`PhysXRecord-20261204-101603`, 6 grenades, v68 behind recorder v2)

- **The level triangles live only in the chunk scenes**, not in the debris (fluid)
  scene: 26–34 static triangle-mesh actors and 13–15k triangles per chunk scene
  (`meshes.py`). Each chunk scene holds the same level, shifted by its own offset
  (world = local + offset, z offset 0). Scenes of one set differ by a few cm
  (e.g. 157.42 vs 157.36 in x).
- **The heights are exact.** At the true offset the triangles match the shim's own
  ground rays to a few mm (blast 1: −0.07 / −0.03; blast 2: the 1.70 m ledge; blast 5:
  −0.12 road / −0.15 gutter).
- **The 5 m tile grid.** Level pieces sit on a 5 m grid: in every scene the mesh
  actors' positions share one residue mod 5 m (e.g. x ≡ 0.08, y ≡ 1.40). With the
  fitted offsets, both sets put the world's tile centres at x ≡ 2.5, y ≡ 2.5 (to ~2 cm).
  So a scene's offset = its set's rough estimate snapped to the lattice
  `P − phase (mod 5)`, once the world phase P is known. The rough estimate only has to
  be within 2.5 m. v68's estimate was 0.1 m off on set #1 and 0.6 m off on set #2.
- **Winding is consistent.** Front faces are never blocked within 0.5 m (400 samples),
  and solids are mostly ≥ 0.25 m thick behind a face.
- Counts: 700–1200 triangles within 14 m of a blast. Merging coplanar neighbours
  gives 260–410 convex polygons.

### How v69 works (`PhysXLoader.cpp`, block "v69: the game's own level triangles"; geometry in `LevelMesh.h`)

- **Harvest** (`LvlHarvest`, from `ChunkCapture233` after each game scene's fetch):
  copies the static triangle meshes, scene-local, into `g_lvl[slot]`. It builds a 2 m
  bucket grid and the tile phase (`LmPhase`). It re-checks every 2 s and re-reads when
  the static actor count changes. `SceneSlotReset` frees it.
- **Offset** (`LvlOffset`): once the world phase is known, the offset is the scene's set
  estimate (or its own fit) snapped to the 5 m lattice. Before that, a fitted scene
  uses its fit.
- **Fit** (`MeshAfterMap28` → `LmRegister`, at map done):
  - It rasterises the triangles' first surface below `mTop28` at 5 cm.
  - It searches ±2.6 m around the set estimate (10 cm, then 1 cm) for the offset that
    puts the burst's cell ray hits onto it (mean of min(|dz|, 0.15)).
  - It accepts a fit ≤ 25 mm that is ≥ 1.5 mm better than 0.3 m away. Flat ground
    pins nothing.
  - It takes ~7 ms and runs at most 8 times a session. The world phase is the mean of
    the accepted fits; one more than 15 cm from the mean is logged and ignored.
  - Offline (`lmtest`, exact rays) it lands within 0–11 cm from 0.3 m and 2.5 m off;
    the lattice then makes it exact.
- **Per burst** (`MeshBegin28` in `Start28Setup`):
  - It picks the scene covering the blast and copies its triangles within 15 m and
    `rayBot28..mTop28+1` (world).
  - It buckets them (0.5 m) and merges them (`LmMerge`: same plane within 3 mm /
    0.6°, convex, ≤ 24 corners), sorted nearest first.
  - The first bursts of a session use the ray map until a fit has pinned the world
    phase, and the log says why.
- **Prisms** (`MeshPrism28` / `AddPrism28`, `MeshStep28`):
  - Each polygon's corners plus the same pushed `T` into the surface along the normal
    (local Y-up). `T` = 0.30 m, or less where a centroid ray finds the back face sooner.
  - They are cooked as convex meshes (hull from points, so the axis-swap reflection
    doesn't matter) and are STATIC, so they use the flat-ground fluid settings.
  - The ones within spawn radius + push + 1 m are built in `Start28Cells` before the
    spawn; the rest at 2 ms a frame in `TickBurst28`.
  - Spawn checks get an oriented box. Flat ground at or below the floor is not recorded
    (`g_noSBox28`).
  - Prism meshes are released with the burst (no cross-burst cache yet). The scan
    cache is off for these bursts.
- **Ray map kept as the check and fallback** (`MeshCellCovered28`, `MeshCoversWall28`):
  - A cell whose first ray hit is within 4 cm of the triangles' first surface along the
    same ray gets no box; a miss over triangles gets none either.
  - Anything else gets its v68 boxes: cars, crates, chunks, gaps.
  - A wall hit with triangles within 10 cm along the ray gets no wall box, but still
    feeds the spawn push.
  - The chunk twins are unchanged.
- **Log lines to look for:** `level mesh: scene[..] ... read`, `level mesh: scene[..]
  fitted ... USED`, `the world's 5 m tile grid is at`, `ground = the game's level
  triangles` / `ground = ray map (v68): <why>`, `level-triangle ground done`,
  `level triangles: N cells ... (no box)`.
- `LevelMesh=0` in the ini switches it off.

### v69 test (2026-12-04, recording `PhysXRecord-20261204-104319`)

- Owner: "looks good", but small debris went **through cars**.
- Log: every burst after the first used the triangles; fits 8–21 mm; the world's
  5 m grid at about (5.0, 5.0) ≡ (0, 0); 168–430 prisms per burst, 11–35 ms
  spread over 7–20 frames; max 2.3–3.3 ms in one start-up frame.
- Cause (`tools/ppu-recorder/census.py` + a check of the triangles):
  - the triangles under both cars are flat road (highest point 0.00 m);
  - the car bodies are static **boxes** in the same chunk scenes, e.g. the burnt
    car at (147.3, −376.6) is a box with half sizes 1.22 × 1.51 × 1.29 m turned
    about 80°, and another is 1.2 × 3.1 × 0.92 m;
  - lamp posts are 0.17 m capsules 8.85 m long; there are also small boxes, spheres
    and convexes (street furniture).
  - v69 left all of these to the ray map's 0.5–2 m columns, so debris slid through
    the parts of a car the cell rays missed.
  - Cars are not dynamic actors (no large dynamic shapes in the recording).

### How v70 adds them

- `LvlHarvest` also copies each static box / sphere / capsule / convex shape
  (collision on) in a scene that has triangles: actor pose × shape pose, sizes, convex
  points already posed, bounds (`LvlShape28`, `LvlShapeBounds`). Up to 1024 per
  scene; convexes up to 256 points.
- `MeshBegin28` takes those within 15 m of the blast, moved by the same offset as the
  triangles.
- `MeshShapes28` (first `MeshStep28` call, before the spawn) adds them as STATIC
  actors: the rotation becomes P R Pᵀ (P swaps Y and Z), box half sizes swap the
  same way, a capsule's axis is turned from column Z back to column Y (as in
  `ChunkTwin28`), and a convex is re-cooked from its points. A shape whose top is at
  or below the floor + 5 cm gets no spawn-check box (like flat prisms).
- `MeshCellCovered28` / `MeshCoversWall28`: a ray hit within 10 cm of a copied shape
  (`LvlShapeHas`; a convex is judged by its bounds) needs no v68 box. Such cells get
  `cellHas28 = 3`, so they are never rechecked and never used as ground samples
  for the offset fit.
- New log text: the harvest line lists "N other static shapes (box, sphere, capsule,
  convex)"; the burst line "+ N static shapes"; the map line "M of them on a copied
  car/post/box shape" and "(K bands on copied shapes)"; the done line "N static
  shapes".

### How the AGEIA card got its collision (graw.exe RE, 2026-12-04)

- **Scene settings (recorder `R_SCENE`, `tools/ppu-recorder/mirror.py --desc`):** every
  game scene asks for gravity (0, 0, −9.81) at +0x0C, maxTimestep 1/60 at +0x1C,
  maxIter 4 at +0x20, timestep method 0 (fixed) at +0x24. The game calls simulate()
  about 140 times a second with the frame time (~0.007 s), so physics, and the
  card's fluid, stepped at a fixed 60 Hz.
- **Speed cap on the card:** motionLimitMultiplier 3.6 × (1 / restPPM 50) = 7.2 cm per
  step = **4.3 m/s** at 60 Hz. The emitters ask for 5.4–6 m/s, so the card probably
  clipped the throw. The shim's 2.8.3 fluid uses 7 × 5 cm (about 21 m/s). Not changed yet.
- **The `<sample>` block** (parser `0x692DD0`): slot mask +0, mirror_radius +8,
  dynamic +0xC, collide_as_ray +0xD, max_mesh_vertices_soft +0x10, hard +0x14,
  min_area +0x18 (it sits at effect desc +0xF8).
- **Mirror** (`0x6925A0`): a world query of radius mirror_radius around the blast;
  per body, callback `0x6924F0` (skips flag bit 14; min_area check via `0x4854A0`)
  then `0x579AA0` (mode 2 if dynamic, else 0) mirrors it into the fluid's scene.
  - The recording shows the result: static convex actors in world coordinates
    inside the fluid's own scene. Near blast 2 the car became 17 pieces (3 thin
    plates at 0.9 / 1.35 / 1.8 m and 14 fins 0.1 × 0.4 m, 6.2 m long, in four layers);
    a lamp post became a 14-point hull 9.2 m tall plus its base. Later blasts got only
    the bottom row of 5 fins. Listed by `mirror.py`.
- **Meshes are baked, not mirrored as actors** (`0x577DF0` → `0x574160`): the
  collected triangle soup goes to NxCooking's `NxCookFluidHardwareTriangles(50, 1.2,
  3.6, 256, float3* soup, nTriangles, stream)` (graw.exe IAT 0x9AB234; `bakelog`
  writes `bake_vertices_*.dat`). The cooked stream is then given to the fluid's scene
  through 2.3.3 NxScene vtable slot 77 (one NxStream&, returns bool; right after the
  four implicit-mesh slots 73–76, so presumably createFluidHardwareTriangleMesh).
  So **on the card the debris collided with the game's own level triangles within
  6 m of the blast** (after the min_area / vertex limits), plus the mirrored convexes.
- **Novodex console** (strings near 0x9C4B18): `hw_actors`, `dump`, `bakelog`, and
  `enable/disable/toggle [subsystem]` with subsystems mirror, ic, hardware, meshes,
  convexes, capsules, boxes, spheres, units.
- **v70b (diagnostic):** hooks graw.exe's `NxCookFluidHardwareTriangles` import
  (`HookBakeImport`, `Hook_CookFluidHw`) and scene slot 77 (`Hook_Scene77`). It logs
  "PPU bake N: ... triangles ... bounds" and "slot 77 ... -> r", and saves the first 24
  soups as `PhysXBake-N.bin` in the game folder (4 floats: restPPM, krm, mlm, packets;
  u32 nTri; nTri × 9 floats).
  - Next: check whether the game still bakes under the software core, which frame the
    soup is in (world or a chunk scene's), and how it compares with the v69 triangles
    and the 6 m radius. If it is there, use exactly these triangles (and the fluid
    scene's mirrored convexes) as the debris collision.

### v70b result and v71 (2026-12-04, recording `PhysXRecord-20261204-110422`)

- **The game still bakes under the software core.** Every new debris fluid calls
  `NxCookFluidHardwareTriangles` once, right after `createFluid` and before
  `createEmitter`, then hands the stream to slot 77 of the same scene (which returns 0 on
  the software core).
  - About 300 triangles a blast, in world metres, Z-up, no offset, wound outward.
  - The soup holds the road and kerbs as big strips (e.g. 10 × 2 m), cars (a burnt car
    as a full box, another as plates and fins) and a lamp post.
  - A few pieces come in a Y-up frame: world = (x, −z, y), e.g. an awning at 3.8 m
    stored with z ≈ 369.
- **No new bake** for a second emitter on a reused fluid, nor for a second fluid in an
  already-baked scene (11:05:29: 30 m from that scene's bake). On the card those
  blasts kept the first blast's mesh.
- **The v70 pass-through** (11:05:38): `LvlPick` took the newest, best-fitted scene
  whose bounds held the spot, but that scene had only 41 triangles there. The burst fell
  back to the coarse ray map.
- **v71** (`Bake28`, `BakeKeep28` from the cooking hook, `BakeFile28` from the slot-77
  hook, used in `MeshBegin28`):
  1. A burst first takes its fluid scene's soup: the Y-up pieces turned when that puts
     them within 60 m of the blast, then the same z-range and `F28_MESH_R` filters as
     level triangles.
  2. Then the level triangles of the picked scene, dropping any whose centre and
     corners all lie on the soup (±5 cm along its normal), counted as "already in the
     bake".
  3. Then the v70 static shapes.
  - Everything goes through the same merge, prism and cell path as v69.
  - With no soup and no scene, it falls back to the ray map as before.
  - `LvlPick` now counts triangles within 8 m of the blast (`LvlNear`, at least 8) and
    takes the scene with the most. A fitted offset or newer harvest wins only within
    15%.
  - Log line: "ground = the card's own triangles: N of the game's PPU bake K (of M;
    S turned from Y-up) + level triangles ..., X more (D already in the bake) ...".

### v71 test (2026-12-04, recording `PhysXRecord-20261204-111451`)

- **Cars:** debris no longer passes through them. Every burst had a non-zero soup count,
  including the first. "Already in the bake" was mostly 0: where the bake covers the
  road, its strips and the level triangles differ slightly, so both are kept.
- **Lines of debris "across a seam"** (also visible in the v69/v70 recordings):
  - In `topdown.py`, dense, lower (blue) lines, 20 m and longer.
  - They are real valleys in GRAW's road triangles, not prism cracks. At
    (126.2, −381.5) the road falls 5.5 cm per metre from both sides to x = 126.234.
    At (167.1, −373.0) it has two dips, 5–8 cm deep, at y −0.7 and +1.8 from the
    blast.
  - The particles sit exactly in the valley bottoms. Bakes 1, 4 and 5 contain the
    same sloped strips, so the card's debris lay on them too.
- **`tools/physx28-probe/probe19.cpp`** (a V-valley of two tilted static boxes, 600
  particles at 6 m/s) reproduces it:
  - current settings (friction 0.008, damping 0.3): 19% end in the valley bottom by
    5 s, still sliding at 0.5 m/s;
  - the game's own numbers (0.02, 0.6): 22%, with a shorter spread.
  - The 2.8.3 software fluid ignores every candidate static-friction field (fd 0x88,
    0x8C, 0x98, 0x9C, 0xA8, 0xAC give identical runs), so a slow fleck can't be held
    on a slope.
  - Any fix would be non-authentic: flatten shallow cross-slopes in the prisms, or
    freeze slow grounded particles from the shim.
- **v72 (the owner chose freezing; flattening is the fallback if it looks odd):** the
  settle rule lives in `TickBurst28`, with per-ID `frz28`, `fp28`, `slowT28`, `vRef28`.
  - A fleck counts as "on the ground" when it is older than 0.3 s and its vertical
    speed is under 0.15 m/s.
  - It stops if it stays slower than `SettleSpeed` (0.3) for 0.1 s.
  - It also stops if it is slower than `CreepSpeed` (1.0) and, over a 0.25 s window,
    hasn't lost 10% of its speed. That means a slope is driving it; on flat ground it
    decays ~18% per window.
  - A stopped fleck is drawn at its stop point with zero velocity. The 2.8 particle
    keeps simulating underneath, invisible.
  - It moves again only if its sim twin is faster than 2 m/s while still within 30 cm
    of the stop point (a chunk hit it).
  - probe19 emulates the same rule (args 8–9):
    - blast in a 5.5% valley: 19% → 9% in the bottom;
    - 2 m off the valley: 18% → 1%;
    - flat ground: r50 7.74 → 7.54 m.
  - Log after 300 frames: "settle: N flecks stopped in its first T s (...)". Ini keys `SettleSpeed` and
    `CreepSpeed`; 0 turns either off.

### v72 test (2026-12-04, recording `PhysXRecord-20261204-112847`)

- Owner: "looks better".
- Per blast, 440–990 flecks were stopped within the first 2–3 s: both rules fired,
  the creep rule from 60 up to 640 per blast.
- 0–16 flecks per blast were knocked loose again by chunks.
- No ray-map fallbacks.

- **Bake vs level triangles** (blast 162.2, −364.5, bake 4, scene[0]):
  - 53% of road points agree within 1 mm; the fitted offset is already the best (a
    ±5 m search found nothing better).
  - The large differences are real content differences, not misalignment:
    - cars' bottom plates in the bake (z 0..0.06 over a road at −0.15);
    - the map's pavement over the bake's road strips.
  - Keeping both (their union) is right.
- **Option 2 (flatten shallow slopes for the debris) was not built.** The dips are
  5–8 cm deep; small kerbs are ~10 cm (−0.13 → −0.03 at 167.1, −373.0).
  - Flattening by height would merge small kerbs too.
  - Flattening each triangle level leaves 3–5 cm steps at its edges, worse than the
    1–2 cm steps that made v66/v67 debris stop in squares and lines.
  - v72's settling handles the dips instead.

### v73: the card's speed limit (owner asked to try it)

- GRAW's fluid desc has motionLimitMultiplier 3.6 at restPPM 50, in scenes stepped at
  a fixed 1/60 s. That is 7.2 cm a step, or 4.32 m/s: the emitter's 6 m/s throw was cut
  to that on the first step, and so were falls.
- The shim's 2.8 scene also steps at a fixed 1/60 s, so the 2.8 motion limit (fd 0x54,
  ×(1/restPPM) per step) is set to `SpeedCap / 60 × 20`. Ini `SpeedCap` (default 4.32;
  0 = v72's limit of 7 ≈ 21 m/s).
- probe19 on flat ground (with settling):
  - r50 7.5 → 4.7 m and r90 8.9 → 5.5 m, so about 2.6× denser;
  - everything settled by ~3.5 s instead of ~4.5 s.
- Backup of v72: `PhysXLoader.dll.v72`.
- **How long the card's debris slides** (owner's PPU video, truck blast at ~7.6 s, camera
  still until ~11.7 s):
  - Measured on the road beyond the left kerb: the share of small specks that moved more
    than ~3 px in 0.5 s.
  - Still moving: ~68% at 1.1 s after the blast, ~47% at 1.6 s, ~27% at 2.6 s, ~16% at
    3.6 s. So stopping is gradual: half stopped by ~1.6 s, a tail creeping to ~4 s.
  - probe19 on flat ground (uniform ±10% throw) stops everything together instead:
    - v72: 95% still moving at 3 s, all stopped by 4.5 s;
    - v73 cap: 92% at 2.5 s, all stopped by 4 s;
    - cap + game damping 0.6: 91% at 2 s, all stopped by 3 s.
  - The card's spread of stop times probably came from its emitter's 90° cone (the
    horizontal speed varies with angle) and the uneven ground. That would be the
    next thing to match.

### v74: Style=card, GRAW's emitter as the card ran it (owner: "I think the original had an emitter that released them over time")

- **The recorded 2.3.3 NxFluidEmitterDesc:**
  - +0x34 type 2 (constant flow rate); +0x38 maxParticles 1800; +0x3C shape 2 (ellipse);
    +0x40/+0x44 size 0 × 0 (a point);
  - +0x48 randomPos (0.9, 0.9, 0.9) m; +0x54 randomAngle 1.569 (90°); +0x58 velocity
    600; +0x5C rate 4000; +0x60 lifetime 5; +0x64 flags 0x19.
  - Released ~6 s after creation.
  - So the card emitted 4000/s for 0.45 s, over a half sphere, from up to 0.9 m around
    the point. The motion limit cut the 600 to 4.32 m/s for every particle.
- **`Style=card`** (new default; `StreamOne28` with `card28`):
  - the stream path (v58) at the emitter's rate;
  - the angle from the axis uniform in [0, randomAngle], not uniform in solid angle;
  - every fleck at `SpeedCap`;
  - start offsets ±randomPos across the axis and 0..+randomPos along it (never into the
    ground or a wall). An offset is rejected if the point is inside a scan box or the
    segment from the impact crosses a level triangle.
- **probe19 mode 2** (flat ground, current friction and damping) — share still moving:

  | | 1.5 s | 2.5 s | 3.5 s | 4 s |
  |---|---|---|---|---|
  | card | 92% | 81% | 46% | 0% |
  | ball | 99% | 92% | 18% | 0% |

  - Stopping is more gradual; r50 4.3 m, r90 5.6 m.
  - The video strip (68/47/27/16% at 1.1/1.6/2.6/3.6 s) is at the edge of the spread,
    where flecks arrive already slow, so friction was not fitted to it.
- The game ini was set to `Style=card`. Backups: `PhysXLoader.dll.v73`,
  `PhysXShim.ini.v73`.

### v74b (owner on v74: "the particles definitely need to flow out further, they clump too close")

- The default `SpeedCap` is now 6 (the owner's 6 m/s throw); 4.32 remains the card's
  exact value.
- probe19 mode 2 on flat ground:

  | | r50 | r90 | still moving at 3.5 s |
  |---|---|---|---|
  | card at 6 m/s | 7.2 m | 8.8 m | 76% |
  | v72 ball (approved spread) | 7.5 m | 8.9 m | 89% |
  | card at 4.32 m/s | 4.3 m | 5.6 m | — |

  - Damping 0.15 at 4.32 only reached r50 5.1 m.
- Backup of v74: `PhysXLoader.dll.v74`.

### PPU video: how fast the card's flecks moved (2026-12-04)

The owner asked why the card spread so far with a 4.32 m/s cap.

**Video and method**
- Video: `Recording 2026-12-03 234615.mp4`, 30 fps, blast at 7.45 s.
- About 1 frame in 5 is a duplicate; drop them and use real timestamps.
- Scale:
  - Horizon at y 413, a level camera (the kerb stripes fit it).
  - Eye height 1.8 m; the truck's 4.4 m wheelbase and 1.04 m wheels agree.
  - f = 1200 px, from the vanishing points of the square checker tiles; the kerb
    stripes give 1220. That is about a 63° horizontal FOV.
  - The truck is about 23 m from the camera.
- Specks: OpenCV blackhat blobs, linked with a constant-velocity tracker (3 px gate,
  at least 5 frames), on the road left of the gun.

**Results**
- Flecks reach about 10 m from the blast by 1.7 s and are still doing 3.5 m/s there.
  - A 4.32 cap can't do that: that is over 7.3 m in 1.7 s.
- Median ground speed: 2.5 m/s at 1.5–2 s, 1.9 at 2–2.5, 1.3 at 2.5–3, 1.0 at 3–3.5,
  0.7 at 3.5–4.
- They stop about 12–13 m out, against the near kerb.
- Speeds fall smoothly, with no constant-speed plateau. So the "cap only limits each
  step, the 600 m/s survives inside" idea is wrong.
- 2.8's limit cuts the speed itself: probe19 launched at 600 m/s gives the same spread as
  at 4.32.

**What fits**
- A launch of about 8.6 m/s, which is 7.2 cm per step at 120 steps/s.
- So the card most likely stepped its fluid twice per 1/60 s. This is inferred, not
  proven.
- probe19 mode 2 at 8.64 m/s with the current friction and damping:

  | | 2.0 s | 2.5 s | 3.0 s | 3.5 s |
  |---|---|---|---|---|
  | v50 (m/s) | 2.5 | 1.7 | 1.1 | 0.8 |

  - This matches the video's medians.
  - r90 is 10.2 m at 2 s and 13.2 m at the end.
- The owner tested `SpeedCap=8.64` in the ini: "looks a lot better".
- **v75** makes 8.64 the default; that is the only change.
  - The ini test line was removed.
  - Backups: `PhysXLoader.dll.v74b` and `PhysXShim.ini.v74b`.

### GRAW 2 compared (2026-12-04, static reading only, nothing run)

The install is a third-party repack.

**GRAW 1's own debris effect** (quick.bundle, plain XML), e.g. `GrenadeExplo_physx`:
- `<fluid time="3">`;
- `fluid_properties`:
  - max_particles 2000; external_force 0 0 6800;
  - stiffness 0.1, viscosity 30, damping 0.6;
  - static restitution / adhesion 0.3 / 0.02; dynamic 0.1 / 0.1;
- `<emitter type="constant_flow_rate" max_particles="1800" random_position="89.87 cm" random_angle="89.88" velocity="54000" rate="4000">`.
- The emitter speed is 540 m/s in the effect's cm units, so the designers relied on the
  card's speed limit to set the throw.

**GRAW 2 has no `<fluid>` effects.** It uses a new FluidDebris system:
- per-effect `<fluid_debris shape="flat|long" restitution="0.16" friction="0.75" lift wind_coefficient anti_gravity ...>`
  for casings, paper, leaves and chunks;
- ground by raycasts (`fluid_raycasts_per_second` 300, low 200, high 600);
- `fluid_max_packets` 200;
- maxParticles 5000;
- `<fluid_debris><scene packet_size="300|200" activation_bubble_radius ...>` in
  physics_settings;
- restPPM = 16 / packet size.

Its numbers don't map onto GRAW 1's fluid.

**GRAW 2's scene timing** (graw2.exe 0x5e6b44): `timestep` tweak default 1/60 and
`max_substeps` default 3 (2 on `ageia_bonus_mission`) feed NxScene::setTiming. So rigid
bodies step at 60 Hz, as in GRAW 1. The ~120 steps/s implied by the video is still not
explained by the game's timing.

### v75 slide ending checked (owner asked to tune the tail; no change needed)

- **Method:** a fleck counts as still if, after the view settles (0.65 s), the spot where it
  was keeps 60% of its dark contrast 0.5 s later.
  - Check: specks from earlier blasts read as 70–100% still.
  - Script: `tools/video-measure/stop3.py [lag s]`, run on `blobs.py` output.
- **Road** in front of the camera (x 355–622, y 545–715 px), share still moving:

  | Time after blast | 1 s | 2 s | 3 s | 3.5–4 s |
  |---|---|---|---|---|
  | Video | 78% | 86% | 85% | 77–79% |

  - probe19 at 8.64 m/s says 82% at 4 s.
- **Raised pavement and kerb top** past the left kerb: only 7–35% moving at any time; they
  stop almost as soon as they land there.
- The older figure ("half stopped by 1.6 s") came from that pavement strip, so it was not
  a road tail to cut. The stop timing was left as it is.

### Next

- Ask the owner for a short recording of v75 at the PPU video's spot. Run `tools/video-measure`
  on it for a like-for-like comparison of reach, speeds and the moving share (road vs pavement).
- Check that flecks hopping onto pavement stop as fast as on the card (the probe has no
  kerb). If not, a lower SettleSpeed threshold right after a step-up could match it.

**Older notes (v71 era):**

- The owner tests v71 near cars and posts and on road. In the log, check:
  - each burst has a non-zero soup count, including the session's first blast;
  - how many level triangles were dropped as duplicates;
  - prism counts and setup ms;
  - whether anything still passes through.
- Anything the debris still passes through is either not in the game's PhysX at all
  (check with `census.py` and the triangles) or a convex judged by its bounds.
- (Superseded: the speed cap is applied since v73; v75 uses the measured 8.64 m/s.)
- Possible follow-ups:
  - cache cooked prisms across bursts (they are SDK-level);
  - cook on a worker thread (cooking isn't SDK-level; lock it against the game
    thread's slope cooking);
  - if the fit never pins (flat areas), cast extra rays across the kerb edges the
    triangles predict near the blast.

## Code map (`PhysXLoader.cpp`, ~5.7k lines)

| Area | Functions |
|---|---|
| 2.8.3 loading | `Init28`, `Scene28Desc`, `Mem28Stream`, `g28Cook`, `DrainMeshes28` |
| Burst start, staged across frames | `Start28Setup` → `Start28Walls` / `Start28Replay` → `Start28Cells` → `Start28Spawn`; `Create28` |
| Ground map | `MapCellOne28` (columns, split cells), `ConvexSlope28`, `SlopeCorner28`, `SnapLevel28`, `AddBox28`, `AddConvex28`, `MapWallDir28`, `MapStep28` (per frame), `RecheckStep28`, `CacheStore28` / `CacheFind28` / `CacheReplay*` |
| Level triangles (v69), static shapes (v70), the game's PPU bake (v71) | `Hook_CookFluidHw` / `Hook_Scene77` → `BakeKeep28` / `BakeFile28` (`g_bake28`), `LvlHarvest`, `LvlOffset`, `LvlNear`, `LvlPick`, `MeshBegin28`, `MeshCellCovered28`, `MeshCoversWall28`, `MeshOnShape28` / `LvlShapeHas`, `MeshShapes28`, `MeshPrism28` / `AddPrism28`, `MeshStep28`, `MeshAfterMap28`; pure geometry in `LevelMesh.h` (`LmPhase`, `LmGrid*`, `LmRaySeg`, `LmMerge`, `LmRegister`) |
| Chunks | `ChunkCapture233` (per game scene after its fetch), `ChunkSnapshot28`, `ChunkSync28`, `ChunkTwin28`, `ChunkConvex28`, offset sets (`OffSet28`, `SceneOffset`, `ChunkSeed`, `ChunkCalibrate`) |
| Per frame | `TickBurst28` (draw loop includes the v72 settle rule: `frz28`, `fp28`, `slowT28`, `vRef28`), `Tick28`, `Collect28*`, `Kick28All`, `TickFluid`, `TickFluidsForScene` |
| Emission (v58 stream, v74 card) | `StreamOne28` (`card28`, `emAngle28`, `emRP28`), the stream spawn block in `Start28Spawn`; `g_cfgStyle`, `g_cfgSpeedCap` (fd 0x54 motion limit = SpeedCap / 60 × restPPM) |
| Hooks | `Hook_CreateFluid`, `Hook_CreateEmitter`, `Hook_SetParticlesWriteData`, `Hook_ReleaseEmitter`, `Hook_ReleaseFluid`; the version banner is near `ShimLog("=== PhysX Shim v..` |

Edits are usually small scripted replacements (assert the old text occurs exactly once,
then replace). Every version bumps the banner and the ini template comments.
