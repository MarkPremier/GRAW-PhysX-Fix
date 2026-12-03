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
| `vt233g.py` | v69: triangle-mesh shape (0x1271A8) slots next to the convex shape's. Slot 34 is `getTriangleMesh`, like convex 34 `getConvexMesh` |
| `vt233j.py`, `vt233k.py` | v69: find the public `NxTriangleMesh` wrapper vtable (0x12B800) by its one-line forwards, and list its slots |
| `vt233m.py`, `vt233n.py` | v69: find the internal triangle mesh class (0x125950) and disassemble its `getCount`/`getFormat`/`getBase`/`getStride` |

The alignment uses each function's stack-argument size, read from its
`ret N`, against the size each header method should take. That includes 4
bytes for a hidden return pointer when a function returns a matrix or
vector by value.

## Triangle meshes (v69)

| Object | Vtable RVA | Slots |
|---|---|---|
| Triangle-mesh shape (`NxTriangleMeshShape`) | 0x1271A8 | 34 `getTriangleMesh` (35 is the const twin) |
| Triangle mesh (`NxTriangleMesh`, public wrapper) | 0x12B800 | 0 `saveToDesc`, 1 `getSubmeshCount`, 2 `getCount`, 3 `getFormat`, 4 `getBase`, 5 `getStride`. Arguments `(submesh 0, array)`, same as the convex mesh 0x128B18 |
| Internal triangle mesh | 0x125950 | +0x20..+0x30, what the wrapper forwards to |

The array argument (from `vt233n.py`):
- 0 is triangles: `NX_FORMAT_INT` (4), stride 12, 3 indices.
- 1 is vertices: `NX_FORMAT_FLOAT` (1), stride 12.
- 2 is normals: float, stride 12, computed lazily.

The forwards take no scene lock, so they can be read at any time while the mesh is alive.
