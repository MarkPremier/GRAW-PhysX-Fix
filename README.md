# GRAW PhysX Compatibility Shim

A drop-in replacement `PhysXLoader.dll` that lets **Ghost Recon Advanced
Warfighter (GRAW 1)** run its AGEIA PhysX effects on a modern PC without a
PhysX PPU card, and without crashing on explosions.

Current version: **v45 (experimental)**, which runs explosion debris on NVIDIA's
real PhysX 2.8.3 CPU fluid solver, falling back to v44's built-in debris
simulation if 2.8.3 isn't available.

## Why this is needed

GRAW was built against AGEIA PhysX SDK **2.3.3** and expects an AGEIA PPU card.
Most of its physics (rigid bodies) exists in both hardware and software form, so
NVIDIA's legacy PhysX runtime can run it on the CPU once the game is told a PPU
is present. **Fluids are different.** In SDK 2.3.3 the particle-fluid solver
existed only on the PPU, so `createFluid()` returns NULL on a software scene and
the game crashes on the first grenade.

## What the shim does

1. **Loads NVIDIA's legacy `PhysXCore.dll` v2.3.3** and forwards the game's
   `Nx*`/`Np*` calls.
2. **Fakes PPU presence** (`getHWVersion`) so the game enables its PhysX effects.
3. **Redirects hardware scenes to software** (CPU physics).
4. **Replaces the PPU-only fluid**, returning a stand-in fluid object and
   filling the game's particle render buffer itself, in the format GRAW's
   renderer expects (positions in metres, particle *age* driving the size and
   opacity curves).
5. **Simulates the debris in one of two ways:**
   - **v45: real PhysX 2.8.3 fluid.** Loads NVIDIA's 2.8.3 runtime alongside
     2.3.3 and simulates each explosion as a genuine CPU fluid (SPH) in its own
     small scene. It has a ground plane at the real floor height, found by
     casting rays through GRAW's own collision engine.
   - **v44 fallback: built-in debris sim.** A one-shot burst of ballistic
     particles that bounce off level geometry using per-particle engine
     raycasts and cascade down stairs and ledges.
6. **Holds the debris colour constant**, using an inline hook on GRAW's particle
   renderer so the debris doesn't lighten as it fades.
7. **Guards against faults** (vectored exception handler plus abort handler) and
   logs to `PhysXShim.log` in the game folder.

## Requirements

- **NVIDIA PhysX Legacy System Software**, which provides
  `...\NVIDIA Corporation\PhysX\Engine\v2.3.3\PhysXCore.dll` and, for the v45
  fluid path, `...\Engine\v2.8.3\PhysXCore.dll` plus
  `...\PhysX\Common\cudart32_65.dll`.
- A 32-bit game. The shim builds as 32-bit x86.

## Install

1. In the GRAW folder, back up the original `PhysXLoader.dll` by renaming it to
   `PhysXLoader.dll.original`.
2. Copy the built `PhysXLoader.dll` into the game folder.
3. In `context.xml`, make sure the physics line has `novodex="hardware"`.
4. Launch the game. `PhysXShim.log` will appear in the game folder.

To revert, delete the shim and rename `PhysXLoader.dll.original` back.

## Build

From an "x86 Native Tools Command Prompt for VS" run `build.bat`, or:

```
cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll ^
   /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86
```

It must be built as 32-bit (`/MACHINE:X86`).

## Tuning (top of `PhysXLoader.cpp`; rebuild after changing)

| Setting | Effect |
|---|---|
| `ENABLE_PHYSX28_FLUID` | 1 = real 2.8.3 fluid (v45), 0 = v44 built-in sim |
| `F28_REST_PPM` | fluid particle spacing (particles per metre) |
| `F28_MOTION_LIMIT` | 2.8 speed cap, as a multiple of spacing per step |
| `F28_STIFFNESS`, `F28_VISCOSITY` | how the fluid holds together |
| `F28_RESTITUTION`, `F28_FRICTION` | bounce and slide on the ground plane |
| `F28_SIM_METHOD` | 1 = SPH (particles interact), 2 = no interaction |
| `BURST_COUNT` | debris particles per explosion (default 500) |
| `SPEED_SCALE`, `WORLD_GRAVITY`, `HORIZONTAL_SPREAD` | throw speed, fall speed, spray width |
| `LIFETIME_SCALE`, `LIFETIME_BONUS` | how long debris lasts |
| `ENABLE_COLLISION`, `COLLIDE_BUDGET`, `RESTITUTION`, `TANGENT_KEEP` | v44 sim's bounce physics |
| `COLOR_OVERRIDE_RGB` | debris tint (0xRRGGBB) |
| `ENABLE_PARTICLE_SIM` | 0 = crash fix only, no debris |

## Limitations

- **v45 floor only.** GRAW's level geometry isn't in any PhysX scene, so the
  2.8.3 fluid only knows about a flat ground plane at the floor height under
  the blast. It doesn't collide with walls or flow down stairs; the v44 sim
  does, via engine raycasts.
- **Units.** PhysX fluid space is metres and GRAW renders in centimetres (the
  renderer scales positions by 100). Wrong units make debris cross the screen
  in a frame or two, so it's invisible.
- **No GPU PhysX** for the 2.3.3 path: SDK 2.3.3 predates CUDA PhysX entirely.

## Layout

| Path | Purpose |
|---|---|
| `PhysXLoader.cpp` | Full annotated source of the shim |
| `PhysXLoader.def` | Export definitions (must match the original loader) |
| `build.bat` | One-step MSVC build |
| `tools/physx28-probe/` | Standalone test programs that proved PhysX 2.8.3 can create and step CPU fluids, including alongside 2.3.3 in one process |
