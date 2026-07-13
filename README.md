# GRAW PhysX Compatibility Shim

A drop-in replacement `PhysXLoader.dll` that lets **Ghost Recon Advanced
Warfighter (GRAW 1)** run its AGEIA PhysX effects on a modern PC without a
PhysX PPU card, and without crashing on grenade / explosion effects.

## What it does

GRAW was built against AGEIA PhysX SDK **2.3.3** and expects a physical
PhysX **PPU** (the old add-in card). On modern systems that hardware path
either does nothing or crashes the game. This shim sits in place of the
original `PhysXLoader.dll` and:

1. **Loads NVIDIA's legacy `PhysXCore.dll` v2.3.3** from the installed
   PhysX System Software (via the `HKLM\SOFTWARE\AGEIA Technologies`
   registry path), and forwards the `Nx*` entry points to the `Np*`
   functions the modern DLL actually exports.
2. **Fakes PPU presence** — hooks the SDK's `getHWVersion()` so the game
   enables its PhysX effects instead of skipping them.
3. **Redirects hardware scenes to software** — patches each scene's
   `simType` from HW to SW so the physics runs on the CPU.
4. **Emulates fluids in software** — PhysX 2.3.x fluids are PPU-hardware-only
   (no software solver exists), so `createFluid()` normally returns NULL
   and the game crashes dereferencing it. The shim returns a dummy fluid
   backed by a lightweight CPU particle simulation: it captures the game's
   render buffer (registered via `setParticlesWriteData`), reads the
   emitter's world position / speed / lifetime from the descriptor, and
   each frame integrates a ballistic particle spray (gravity + drag +
   lifetime) into that buffer. Explosion/grenade particle sprays render
   again — not true SPH, but believable projectile motion.
5. **Guards against faults** — a vectored exception handler + abort guard
   catch stray faults inside PhysXCore and log diagnostics to
   `PhysXShim.log` in the game directory.

## Tuning the particle look

Top of `PhysXLoader.cpp` has one-line multipliers (rebuild after changing):
- `SPEED_SCALE`    — outward burst speed / spread
- `LIFETIME_SCALE` — how long particles linger
- `EMIT_RATE_SCALE`— how fast the cloud fills in
- `PARTICLE_DRAG`  — air damping (lower = particles carry further)

The simultaneous particle count is hard-capped by the game's own buffer
(~50 per explosion — the same limit the original PPU effect used).

## Requirements

- **NVIDIA PhysX Legacy System Software** installed, providing
  `...\NVIDIA Corporation\PhysX\Engine\v2.3.3\PhysXCore.dll`.
  (Download: NVIDIA "PhysX System Software - Legacy" / 9.xx package.)
- 32-bit game (GRAW is 32-bit); the shim is built as 32-bit x86.

## Installation

1. Go to your GRAW install folder, e.g.
   `C:\Program Files (x86)\Ubisoft\Ghost Recon Advanced Warfighter`.
2. **Back up the original**: rename the existing `PhysXLoader.dll` to
   `PhysXLoader.dll.original`.
3. Copy the `PhysXLoader.dll` from this package into the game folder.
4. Open `context.xml` in the game folder and make sure the physics line
   (around line 24) reads:
   ```xml
   <physics settings="\data\settings\physics_settings.xml" fps="60" novodex="hardware" />
   ```
   `novodex` must be `hardware` (not `software`/`disabled`) — the game has
   to *attempt* the effects for the shim to redirect them.
5. Launch the game. A `PhysXShim.log` will appear in the game folder with
   diagnostics.

## Uninstall / revert

Delete the shim `PhysXLoader.dll` and rename `PhysXLoader.dll.original`
back to `PhysXLoader.dll`.

## Known limitations

- **Fluid effects are approximated, not true SPH.** PhysX 2.3.x has no
  software fluid solver, so the shim substitutes a simple ballistic
  particle sim (gravity + drag + lifetime). It looks like the original
  spray but isn't fluid dynamics. Rigid-body debris and particle actors
  run for real on the CPU.
- Simultaneous particle count is capped at ~50/explosion by the game's
  own buffer.
- GPU acceleration is not possible for this title — SDK 2.3.3 predates
  CUDA PhysX entirely (see notes in the source header).

## Rebuilding from source

Requires Visual Studio with the C++ x86 toolset.

```
# From an "x86 Native Tools Command Prompt for VS":
build.bat
```

or manually:

```
cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll ^
   /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86
```

**Must be built as 32-bit (`/MACHINE:X86`).** A CMake file is also included
(`cmake -A Win32 ..`).

## Files

| File | Purpose |
|------|---------|
| `PhysXLoader.dll` | The built shim (32-bit) — copy this into the game folder |
| `PhysXLoader.cpp` | Full annotated source |
| `PhysXLoader.def` | Export definitions (must match the original DLL's exports) |
| `build.bat` | One-step MSVC build script |
| `CMakeLists.txt` | Alternative CMake build |
| `README.md` | This file |
