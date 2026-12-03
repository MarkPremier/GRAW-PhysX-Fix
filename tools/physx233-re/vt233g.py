import os
import sys
# v69: the triangle-mesh shape and triangle-mesh vtables (compared with the convex ones the fix
# already uses), to read the level geometry GRAW copies into its PhysX scenes.
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233d.py')).read().split("A, S = 0x1277D0")[0])
for name, vt, rng in (('convex shape 0x127108', 0x127108, range(33, 38)),
                      ('trimesh shape 0x1271A8', 0x1271A8, range(33, 42))):
    for k in rng:
        show(name, vt, k, 12)
