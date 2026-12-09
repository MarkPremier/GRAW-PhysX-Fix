"""Write fixture.cpp: a copy of ../../PhysXLoader.cpp whose GrawRaySeg hits the test level
(LmRaySeg on fixtureGrid) instead of calling graw.exe. Run from this folder, then build.cmd."""
import os
here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, '..', '..', 'PhysXLoader.cpp')
b = open(src, encoding='utf-8', newline='').read().replace('\r\n', '\n')
i = b.find('    int ok = 0;\n    if (!g_grawBase) return 0;\n    __try {\n        PFN_RayQCtor ctor')
assert i > 0, 'GrawRaySeg body not found'
j = b.find('    return ok;\n}', i)
fs = b.rfind('\n', 0, b.rfind('GrawRaySeg(', 0, i))
body = '''    const float a[3] = {fx,fy,fz}, b[3] = {tx,ty,tz};
    float t;
    const int hit = LmRaySeg(&fixtureGrid, fixtureLevel, a, b, 0, &t);
    if (hit < 0) return 0;
    if (outP) for (int i=0; i<3; i++) outP[i] = a[i] + (b[i]-a[i])*t;
    if (outN) LmNormal(fixtureLevel+hit*9,outN);
    return 1;
}'''
b = b[:fs] + '\nstatic const float* fixtureLevel;\nstatic LmGrid fixtureGrid;' + b[fs:i] + body + b[j + len('    return ok;\n}'):]
open(os.path.join(here, 'fixture.cpp'), 'w', encoding='utf-8').write(b)
print('fixture.cpp written')
