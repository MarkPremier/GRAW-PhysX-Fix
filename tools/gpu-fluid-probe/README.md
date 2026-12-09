# GPU fluid probe (Claude, 2026-12-09)

`gpuprobe.exe` runs one card-mode debris burst twice: as a CPU fluid, which is what the
shim uses, and as a GPU fluid (`NX_FF_HARDWARE`). Both runs use the same emission and the
same ground. It uses the installed 2.8.3 `PhysXCore.dll` through the same headerless ABI
as `PhysXLoader.cpp`. The vtable slots were checked against the public 2.8.4 headers
(q4a/physx-sdk2.8.4-win), where the destructor takes slot 0:

| Call | Slot |
| --- | --- |
| SDK `getHWVersion` | 31 |
| SDK `getNbPPUs` | 32 |
| fluid `getFlag` | 57 |
| fluid `getSimulationMethod` | 20 |

`build.cmd` builds it, and the usage is in the header of `gpuprobe.cpp`. A typical run:
`gpuprobe both hand mesh 1800 4`.

## Enabling GPU fluids in 2.8.3

To put a fluid on the GPU:

- Clear `NX_SDKF_NO_HARDWARE` (desc[4]). The probe sets `NX_SDKF_PER_SCENE_BATCHING` (2), the SDK default.
- Give a GPU heap: `gpuHeapSize` (desc[5]) of 32 MB and `meshCacheSize` (desc[6]) of `0xffffffff`.
  The shim currently passes 0 for both.
- Set fluid flag `0x10`.

`PhysXDevice.dll` is never loaded. The scene stays `NX_SIMULATION_SW`, as in BoS-PhysX-Fix.

## Results on the RTX 4080 SUPER (2.8.3.46, 120 steps/s)

**Behaviour matches.** These were compared every 0.5 s for the hand grenade, launcher and
general profiles, on flat, kerb and mesh ground:

- r50, r90, r95 and the furthest fleck
- the 95th-percentile height
- the share on the ground and the share still moving

They agree within 0.01 m and 0.1%. The GPU fluid is the same solver, not a re-tune.

**Cost.** The time to simulate and fetch one step, waiting for the result:

| Case | CPU ms/step | GPU ms/step |
| --- | --- | --- |
| 1 hand grenade, mesh ground (12,960 triangles) | 1.20 | 0.45 |
| 1 launcher grenade, mesh | 1.80 | 0.41 |
| 4 bursts at once, 1,800 each, mesh | 4.9 | 1.9 |
| the same at 240 steps/s | 4.6 | 1.8 |
| 4 × 8,000, mesh | 19.1 | 3.1 |
| 4 × 30,000, mesh | 58.5 | 6.7 |

At 120 steps/s, four overlapping grenades already use about 60% of a core on the CPU.

**Contact flags are not written for boxes on the GPU.** The shim reads
`NX_FP_COLLISION_WITH_STATIC` to settle flecks (v106). On a cooked triangle mesh the GPU
sets it like the CPU does. On static boxes it is missing or partial, even though the
positions are identical:

- one flat box: 0% on the GPU against 100% on the CPU;
- the kerb, made of two boxes: 26–28%.

The shim's mirrored static shapes, and probably its safety ground plane, would lose the
contact signal. To use the GPU, either give ground contact as triangle meshes or settle
flecks from positions and velocities. The ground plane was not tested.

## Not covered yet

- Moving (kinematic) chunks.
- Many small scenes created and released per blast while the game runs.
- The shim's background-thread stepping with `NX_SF_SIMULATE_SEPARATE_THREAD`.
- RTX 50 cards: the probe needs a GPU with 32-bit CUDA.
- Running inside graw.exe next to the game's 2.3.3 core.
