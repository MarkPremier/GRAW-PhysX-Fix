# GRAW PhysX recorder

A pass-through `PhysXLoader.dll` that records what GRAW's physics did, frame by
frame, and changes nothing. On a PC with a real AGEIA PhysX card it captures the
original debris exactly as the card simulated it:

- every debris particle's position, velocity and life on every frame;
- the fluid and emitter settings the game passed (count, speed, rate, angle,
  damping, stickiness and so on);
- the game's flying chunks (only the ones that move) for 12 s after each blast;
- the level geometry and chunk shapes the game put into the PhysX scenes.

The same recorder in front of the GRAW PhysX fix records the fix, so the two can
be compared number for number with `analyze.py`.

## Build

Run `build.bat` (Visual Studio with the x86 tools). The result is
`out\PhysXLoader.dll`.

## Recording on a PC with an AGEIA PhysX card

1. You need Windows Vista or 7 (this build won't load on XP) and an AGEIA PhysX
   card that shows up in the PhysX control panel. You also need a PhysX System
   Software version that still supports the card. Version 9.09.0428 is reported
   to be the last one that does.
2. Check that GRAW uses the card. The effects should show in-game, and
   `context.xml` should say `novodex="hardware"`.
3. In the folder with `graw.exe`, rename the game's `PhysXLoader.dll` to
   `PhysXLoader.dll.original`.
4. Copy the recorder's `PhysXLoader.dll` into that folder.
5. Play and throw grenades or fire the launcher:
   - on open ground;
   - next to a wall;
   - on a slope or kerb;
   - into the same places as reference videos, for example the truck and the
     striped plaza in the first mission.

   Quit the game normally.
6. Next to `graw.exe` you'll find `PhysXRecord-<date>-<time>.bin` and `.log`. They
   are a few MB per blast.
7. To undo, delete the recorder's DLL and rename `PhysXLoader.dll.original` back.

## Recording the fix

Rename the fix's `PhysXLoader.dll` to `PhysXLoader.real.dll`, then copy the
recorder in as `PhysXLoader.dll`. The recorder loads `PhysXLoader.real.dll` first
and falls back to `PhysXLoader.dll.original`.

## Reading a recording

    python analyze.py PhysXRecord-....bin
    python analyze.py PhysXRecord-....bin --csv out_dir --step 0.1 --until 7 --raw

The output has these parts:

- **Per fluid:** the description the game passed, with each non-zero field and its
  offset.
- **Per emitter:** its position, axis, speed, rate, maximum count, angle and life.
- **A timeline from the blast, in 0.25 s steps:**
  - how far out the particles are (median, 90th percentile, max);
  - how high they are;
  - how fast they move;
  - the share at rest, sliding on the ground, and in the air.

`--csv` writes every particle and every moving chunk to CSV for plotting.

Units are the fluid's own frame: metres, Z up.

## Recording format v2 (v69)

- **Actor re-use:** an actor is described again when its address comes back in the same
  scene with a different shape count or first shape. GRAW releases and re-creates actors
  all the time, and v1 described each address only once, so it missed most of the
  geometry.
- **Triangle meshes:** for a triangle-mesh shape, the actor description's size field holds
  the mesh pointer, the vertex count and the triangle count (as u32). Each mesh's
  vertices and triangles go once into an `R_TRIMESH` record (type 14):
  - mesh pointer, vertex count, triangle count, triangle format;
  - the vertices as floats, in mesh-local game units;
  - the triangles as u32 indices.
- **analyze.py:** lists the recorded meshes with their sizes and local bounds.

## Level triangles (v69)

- **meshes.py:** every static triangle-mesh actor:
  - which scene it is in, its pose, and its world bounds;
  - for each emitter, the triangle heights under it in every scene.

  `--obj OUT.obj` exports them all for Blender. On the 2026-12-04 recording the
  triangles were only in the chunk scenes, each shifted by its own offset.
- **register.py:** finds each chunk scene's offset (world = local + offset). It slides
  the scene's walkable triangles under the debris that came to rest and keeps the
  offset where the heights agree best. Give `--around X Y` as the starting guess (it
  searches ±4 m).
- **../levelmesh-test:** runs the shim's own geometry code (`LevelMesh.h`) on an
  exported scene.

## Static shapes (v70)

`census.py REC [SCENEHEX OFFX OFFY ...]` counts each scene's actors by shape kind
(static / dynamic) and lists the static non-mesh shapes near each emitter. On the
2026-12-04 map the cars, posts and street furniture are static boxes, capsules,
spheres and convexes of the chunk scenes (not triangles); v70 copies them.

## World-space collision export

Run with Python 3.10 or newer and NumPy. Keep a session's recorder file, shim
log and PhysXBake-N files together because the bake numbering restarts each time.

    python collision_export.py PhysXRecord-20261208-164704.bin --shim-log PhysXShim.log --emitter 7 --age 3.1 --out guardrail-9-collision

The emitter number starts at 1. The tool matches the emitter handle and position
against the shim log to select the bake for that fluid scene. For recordings
without the shim log, supply the verified `--bake PhysXBake-N.bin` explicitly.

The level scene uses local coordinates. The exporter compares the corners of
stationary boxes and eight-vertex convexes to the copies GRAW mirrored into the
particle scene. It accepts an offset when at least three independent shapes
agree and the vote has a clear winner. `--level-scene HEX` can pin the source.
If there are too few matching shapes, give that scene and a measured
`--offset X Y Z`. The exporter records how the offset was determined.

- `collision.obj` contains the aligned level mesh, the particle bake, mirrored
  boxes, convex hull points and any recorded flecks at the requested age.
- `mirrors.json` stores the recorded collider types, world poses and shape data.
- `capture.json` contains the source scenes, timestamps, offset and anchor errors.
- `bake-source.bin` is an unchanged copy of the original bake dump.

Convex hull points represent the source shape without approximating it with a
box. Actor poses are the last observed values at the snapshot. The recorder
does not report individual actor deletion, so a scene reused across shots may
include earlier actor descriptions. The export describes GRAW's input geometry
and mirrors. The shim's cooked prisms are a separate representation.

## Optional level collision preload

Follow [Recording the fix](#recording-the-fix) and capture a blast in the area
you want to cover. Keep the recording, shim log and bake files from the same
session together. Run the world-space export command above with
`--preload` and a fresh output directory. The exporter needs enough matching
stationary shapes to align the level independently. If they are absent at
the selected shot, capture another blast near static objects in that area.

Copy the resulting `PhysXLevelCollision.bin` next to `graw.exe` and restart
the game. The export covers the geometry present in the selected scene.
With v104 and later, the first blast can use the export when the loaded level
triangles identify the level and live ground checks pass. Look for
`level preload verified against live ground` and `native triangle mesh` in
`PhysXShim.log`. Standard installation works without this file.

## Mission collision pilot

`mission_collision.py` reads a local GRAW PC installation. It resolves the
mission's placed units to the mesh and box shapes specified by their physics
bodies. It uses the patch bundle over the base bundle and reports unresolved
units, unsupported shapes and placements reserved for live collision.

    python mission_collision.py --game "C:/Games/GRAW" --mission mission09 --out mission09-collision

The output includes world-space triangles in `collision.npz`, the source and
triangle ranges for each placement in `placements.json`, and the counts and
problems in `coverage.json`. Use `--world world_ni` for that mission variant.
To measure against captured geometry, add `--compare X Y Z REFERENCE_F32` per
blast. The origin and the reference vertices use world metres and Z up.
The reference contains consecutive little-endian float32 XYZ points, three
points per triangle, including any recorded fixed box faces. The comparison
reports agreement within 2.5 cm at 17 sites around each blast.

Use `--match-recording RECORDING EMITTER` to compare a recorder file directly.
Emitter numbers start at 1. Use `--age` to select the snapshot age after the
blast. The tool requires a unique horizontal offset supported by static
triangles across several distinct placements. A capture of the wrong mission
fails before the tool writes export files. The report separates matching
recorded heights from sites where the captured collision had no surface.

To make an optional runtime preload, provide the recorder file, emitter number,
and raw `PhysXBake` file from the same game session. Repeat `--preload-bake` to
register more bake variants for the mission.

    python mission_collision.py --game "C:/Games/GRAW" --mission mission09 --out mission09-test --preload-bake PhysXRecord-20261208-164704.bin 7 PhysXBake-7.bin

Copy the resulting `mission09.bin` to `PhysXMissionCollision` beside the game
executable. The shim loads these optional files at PhysX startup. It selects a
mission only when the current bake matches a registered fingerprint and the
export agrees with live floor rays. In that case, the native ground mesh is
created before particles spawn. An unfamiliar bake or a failed floor check uses
the ordinary collision path. The standalone `PhysXLevelCollision.bin` format
described above is still supported.

Mission 01 and Guardrail IX exports have passed replay checks at captured
locations. Coverage outside those locations still needs testing.

## Ground debris draw distance

`ground_debris_materials.py` reads the installed game bundles to generate loose
material overrides. At the default 60 m spawn distance, rubble and loose
rubbish use a 63 m clipping plane and paper flyers fade between 56 m and 60 m.

    python ground_debris_materials.py --game "C:/Games/GRAW" --out "C:/Games/GRAW/Local/english"

With the game closed, generate the overrides and set `GroundDebrisRange=60`
under `[Effects]` in `PhysXShim.ini`. To use a different distance, pass
`--range METRES` and set the same value in the INI. The shared materials apply
wherever those props are placed. Move the generated files out of
`Local/english` and set `GroundDebrisRange=0` to restore the stock behavior.
