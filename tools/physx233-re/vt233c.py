import os
import pickle, sys
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.py')).read().split("if __name__ == '__main__':")[0])
d = pickle.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.pkl'), 'rb'))
vts, rets = d['vts'], d['rets']
# actor: best alignment vs 2.2.0 and 2.6.4, interesting methods
A = 0x1277D0
for ver in ('2.2.0', '2.6.4'):
    hs = sigs(H[ver], 'NxActor'); sc, mp = align(hs, rets[A])
    keys = ['getGlobalPose', 'getGlobalPosition', 'moveGlobalPose', 'getNbShapes', 'getShapes', 'getGroup', 'readActorFlag', 'isDynamic',
            'getLinearVelocity', 'isSleeping', 'isGroupSleeping', 'readBodyFlag', 'getMass', 'saveToDesc', 'getName']
    print(f"actor vs {ver} (score {sc}):", {k: mp.get(k) for k in keys})
print("actor rets:", rets[A])
# scene
S = 0x12B190
for ver in ('2.2.0', '2.6.4'):
    hs = sigs(H[ver], 'NxScene'); sc, mp = align(hs, rets[S])
    keys = ['createActor', 'releaseActor', 'getNbActors', 'getActors', 'getGroupCollisionFlag', 'getTiming', 'getGravity', 'createFluid', 'simulate', 'fetchResults']
    print(f"scene vs {ver} (score {sc}):", {k: mp.get(k) for k in keys})
# shapes: tails
for a, n in vts:
    if 0x126E00 <= a <= 0x127300:
        print(f"shape vt 0x{a:X} ({n}): base23..: {rets[a][20:]}")
# convex mesh candidates
for a, n in vts:
    if a in (0x12CFCC, 0x12D954, 0x12F778, 0x12F798):
        print(f"convexmesh? 0x{a:X} ({n}): {rets[a]}")
print("convexmesh 2.2 sig:", sigs(H['2.2.0'], 'NxConvexMesh'))
print("convexmesh 2.6.4 sig:", sigs(H['2.6.4'], 'NxConvexMesh'))
