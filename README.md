# GRAW PhysX Compatibility Shim (v44)

A drop-in replacement `PhysXLoader.dll` that lets **Ghost Recon Advanced
Warfighter (GRAW 1)** run its AGEIA PhysX explosion/debris effects on a
modern PC without a PhysX PPU card, and without crashing.

## What it does

GRAW was built against AGEIA PhysX SDK **2.3.3** and expects a physical
PhysX **PPU** card. On modern systems that path does nothing or crashes.
This shim replaces the original `PhysXLoader.dll` and:

1. **Loads NVIDIA's legacy `PhysXCore.dll` v2.3.3** and forwards the game's
   `Nx*`/`Np*` calls.
2. **Fakes PPU presence** so the game enables its PhysX effects.
3. **Redirects hardware scenes to software** (CPU physics).
4. **Emulates the fluid debris in software** — PhysX 2.3.x has no software
   fluid solver, so the shim runs a CPU particle backend: a one-shot burst
   of debris per explosion (default 500 chunks), meter-scale ballistics,
   and correct rendering (drives the game's size/opacity curves by writing
   the particle age the renderer expects).
5. **Per-particle world collision** — each moving chunk sweeps a raycast
   through GRAW's own engine collision and bounces off the surface normal,
   so debris ricochets off walls and cascades down stairs/ledges. Budgeted
   per frame (`COLLIDE_BUDGET`) to bound CPU cost.
6. **Lands on the real floor** — even ballistic (non-colliding) chunks rest
   on the true ground under the blast, via an engine raycast.
7. **Constant debris color** — an inline detour on the particle renderer
   nulls the color curve for our debris (keeping the opacity fade) and tints
   it dark, so it doesn't lighten as it fades.
8. **Guards against faults** (VEH + abort handler); logs to `PhysXShim.log`.

## Tuning (top of `PhysXLoader.cpp`, rebuild after changing)

- `BURST_COUNT`        — debris per explosion (default 500)
- `COLLIDE_BUDGET`     — collision raycasts per fluid per frame (perf cap)
- `RESTITUTION`        — bounciness (higher = livelier)
- `TANGENT_KEEP`       — surface friction per bounce
- `SPEED_SCALE`        — outward throw distance
- `WORLD_GRAVITY`      — fall speed (m/s^2)
- `LIFETIME_SCALE` / `LIFETIME_BONUS` — how long debris lasts
- `HORIZONTAL_SPREAD`  — spray width
- `COLOR_OVERRIDE_RGB` — debris tint (0xRRGGBB)
- `ENABLE_COLLISION`   — 1 = bounce/cascade, 0 = simple fall-and-rest
- `ENABLE_PARTICLE_SIM`— 1 = full effect, 0 = crash-fix only (no particles)

## Requirements

- **NVIDIA PhysX Legacy System Software** providing
  `...\NVIDIA Corporation\PhysX\Engine\v2.3.3\PhysXCore.dll`.
- 32-bit game; the shim builds as 32-bit x86.

## Install

1. In the GRAW folder, back up the original `PhysXLoader.dll`
   (rename to `PhysXLoader.dll.original`).
2. Copy this `PhysXLoader.dll` into the game folder.
3. In `context.xml`, ensure the physics line has `novodex="hardware"`.
4. Launch. `PhysXShim.log` appears in the game folder.

## Uninstall / revert

Delete the shim `PhysXLoader.dll` and rename `PhysXLoader.dll.original`
back to `PhysXLoader.dll`.

## Rebuild

From an "x86 Native Tools Command Prompt for VS": `build.bat`, or:
```
cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll ^
   /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86
```

## Notes

- Debris uses GRAW's own collision engine for floor/bounce queries (world
  geometry isn't in the PhysX scene). Collision is applied to up to
  `COLLIDE_BUDGET` chunks per frame; the rest fall ballistically and land on
  the blast's floor level. Raise `COLLIDE_BUDGET` for more physics coverage
  (higher CPU cost) or lower `BURST_COUNT` if explosions dip the framerate.
- GPU acceleration is not possible for this title — SDK 2.3.3 predates
  CUDA PhysX entirely.

## Files

| File | Purpose |
|------|---------|
| `PhysXLoader.dll` | The built shim (32-bit) — copy into the game folder |
| `PhysXLoader.cpp` | Full annotated source |
| `PhysXLoader.def` | Export definitions |
| `build.bat`       | One-step MSVC build script |
| `README.md`       | This file |
