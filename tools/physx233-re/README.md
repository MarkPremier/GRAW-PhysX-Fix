# PhysX 2.3.3 vtable mapping (v51)

These scripts map the vtables of NVIDIA's PhysXCore 2.3.3, which GRAW uses. It
has no RTTI and there are no 2.3.3 SDK headers. They need Python with
`pefile` and `capstone`, plus the PhysX 2.2.0 and 2.6.4 SDK header folders:
set `PHYSX220_INC` and `PHYSX264_INC` to their `Physics/include` paths.

| Script | What it does |
|---|---|
| `vt233.py` | Finds pointer runs in the core and aligns them against the header method lists |
| `vt233b.py` | Splits the runs at the addresses that constructors write. Checks the result against slots already proven in GRAW (createFluid 69, simulate 81, fetchResults 83), then aligns again |
| `vt233c.py` | Prints the actor and scene mappings, and the tails of each shape vtable |
| `vt233d.py` | Disassembles the getters used by the shim |
| `vt233e.py`, `vt233f.py` | Find the SDK vtable, then the convex mesh vtable through `createConvexMesh` |

The alignment uses each function's stack-argument size, read from its
`ret N`, against the size each header method should take. That includes 4
bytes for a hidden return pointer when a function returns a matrix or
vector by value.
