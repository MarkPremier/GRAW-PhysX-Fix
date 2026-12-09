// Hand grenade setups (HandGrenade=launcher/fit/general) on a flat floor, optionally with a wall
// behind the blast. Built against a copy of the v114 source whose game rays hit the test level.
#include <algorithm>
#include <cassert>
#include <vector>
#include "fixture.cpp"

static float pct(std::vector<float> v, float q) {
    if (v.empty()) return 0.f;
    size_t at = (size_t)((v.size() - 1) * q);
    std::nth_element(v.begin(), v.begin() + at, v.end());
    return v[at];
}

static void run(const char* name, float speed, int mode, bool wall, float axisZ, float srcZ, float spread = 0.55f) {
    g_cfgHandGrenade = mode; g_cfgHandSpread = spread; g_cfgLauncherContact = true;
    g_cfgDamping = -1; g_cfgBounce = -1; g_cfgGroundStick = -1;
    // floor 60x60 m at z 0; wall at x = -0.3 (normal +x), 10 m high
    static const float level[] = {
        -30,-30,0, 30,-30,0, 30,30,0,  -30,-30,0, 30,30,0, -30,30,0,
        -0.3f,-30,0, -0.3f,30,0, -0.3f,30,10,  -0.3f,-30,0, -0.3f,30,10, -0.3f,-30,10 };
    LmGridFree(&fixtureGrid); fixtureLevel = level;
    assert(LmGridBuild(&fixtureGrid, level, wall ? 4 : 2, -30, -30, 30, 30, 1));
    DummyFluid& fl = g_fluids[0];
    DWORD owner = 0;
    fl.ownerScene = &owner; fl.inUse = 1; fl.gameB = 5;
    constexpr int n = 1800;
    std::vector<float> pos(n * 3), life(n);
    std::vector<DWORD> ids(n);
    fl.cap = n; fl.posStride = 12; fl.lifeStride = 4; fl.idStride = 4;
    fl.bufPos = (BYTE*)pos.data(); fl.bufLife = (BYTE*)life.data(); fl.bufId = (BYTE*)ids.data();
    DummyEmitter& em = fl.emitters[0];
    em.inUse = 1; em.oz = srcZ; em.floorHit = true; em.floorZ = 0;
    em.speed = speed; em.rate = 4000; em.life = 5;
    em.az = axisZ; em.ax = sqrtf(1.f - axisZ * axisZ); em.randAngle = 1.56865f;
    em.rpos[0] = em.rpos[1] = em.rpos[2] = .898726f;
    g_rngState = 0x1234abcd;
    int arrived = 0;
    for (int i = 0; i < 24; i++) { arrived = Create28(&fl, &em); if (arrived != 2) break; }
    assert(arrived == 1 && fl.nB28 == 1);
    Burst28& f = *fl.b28[0];
    printf("%-26s", name);
    float peak = 0;
    constexpr float dt = 1.f / 120;
    for (int tick = 1; tick <= 540; tick++) {
        ((PFN28_Sim)VT28(f.scene28, 140))(f.scene28, nullptr, dt);
        DWORD err = 0;
        assert(((PFN28_Fetch)VT28(f.scene28, 142))(f.scene28, nullptr, 1, 1, &err));
        unsigned drawn = 0;
        TickBurst28(&fl, &f, dt, &drawn);
        std::vector<float> z, r, ay, x;
        for (unsigned i = 0; i < drawn; i++) {
            z.push_back(pos[3 * i + 2]); r.push_back(hypotf(pos[3 * i], pos[3 * i + 1]));
            ay.push_back(fabsf(pos[3 * i + 1])); x.push_back(pos[3 * i]);
        }
        peak = fmaxf(peak, pct(z, .99f));
        if (tick == 72) {   // +0.6 s
            int above = 0; for (float h : z) above += h > 2.5f;
            printf(" | 0.6s: z90 %4.2f m, >2.5m %3d%%", pct(z, .9f), drawn ? 100 * above / (int)drawn : 0);
        }
        if (tick == 300 || tick == 540)   // +2.5 s, +4.5 s
            printf(" | %.1fs: r95 %5.2f, along-wall95 %5.2f, out95 %5.2f", tick * dt, pct(r, .95f), pct(ay, .95f), pct(x, .95f));
    }
    printf(" | peak99 %4.2f m\n", peak);
    Free28(&f); HeapFree(GetProcessHeap(), 0, &f); fl = {}; DrainMeshes28(); LmGridFree(&fixtureGrid);
}

int main() {
    g_logFile = fopen("hg-shim.log", "w");
    g_cfgStyle = 2; g_cfgMesh = 0; g_cfgChunks = 0; g_cfgStepRate = 120;
    assert(Init28());
    setvbuf(stdout, nullptr, _IONBF, 0);
    char nm[64];
    for (int wall = 1; wall >= 0; wall--) {
        puts(wall ? "WALL BLAST (axis out of the wall, 1 m up)" : "OPEN GROUND (axis up)");
        for (float s : {0.37f, 0.45f, 0.50f, 0.55f, 0.60f, 0.70f}) {
            sprintf(nm, "lift, spread %.2f", s);
            run(nm, 540, 1, wall, wall ? 0.f : 1.f, wall ? 1.0f : 0.05f, s);
        }
        run("launcher setup", 540, 0, wall, wall ? 0.f : 1.f, wall ? 1.0f : 0.05f);
    }
}
