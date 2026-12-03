import os
import sys
# v69: candidate NxTriangleMesh vtable 0x12B800, all slots.
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233d.py')).read().split("A, S = 0x1277D0")[0])
for k in range(0, 15): show('trimesh? 0x12B800', 0x12B800, k, 12)
