// Hand grenade setups and collision refresh checks. Run make-fixture.py
// before building so game rays hit the test level in the current shim.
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

static void run(const char* name, float speed, int mode, bool wall, float axisZ, float srcZ, float spread = 0.55f, int hz = 120) {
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
    const float dt = 1.f / hz;
    // GRAW creates the burst and ticks it before the first simulate.
    unsigned first = 0;
    TickBurst28(&fl, &f, dt, &first);
    assert(f.emAdded28 == 4000u / hz && f.emLeft28 == 1800 - f.emAdded28);
    assert(fabsf(f.emAx28[2] - axisZ) < .0001f);
    if (wall && !f.mesh28) assert(f.emForwardOnly28);
    int firstVisible = 0, firstPeak = 0;
    for (int tick = 1; tick <= hz*9/2; tick++) {
        ((PFN28_Sim)VT28(f.scene28, 140))(f.scene28, nullptr, dt);
        DWORD err = 0;
        assert(((PFN28_Fetch)VT28(f.scene28, 142))(f.scene28, nullptr, 1, 1, &err));
        unsigned drawn = 0;
        TickBurst28(&fl, &f, dt, &drawn);
        if (tick <= hz*9/20) assert(drawn == unsigned(tick * 4000 / hz));
        std::vector<float> z, r, ay, x;
        for (unsigned i = 0; i < drawn; i++) {
            // Per-fleck visibility from e_explosions.xml, applied by GRAW.
            const float age = 1.f - life[i] / fl.gameB;
            assert(age >= 0 && age <= 1);
            if (!firstVisible && (speed == 600 || age > .126408f)) firstVisible = tick;
            if (!firstPeak && (speed == 600 || age >= .481852f)) firstPeak = tick;
            if (wall && tick <= 54) assert(pos[3*i] > -.30f);
            z.push_back(pos[3 * i + 2]); r.push_back(hypotf(pos[3 * i], pos[3 * i + 1]));
            ay.push_back(fabsf(pos[3 * i + 1])); x.push_back(pos[3 * i]);
        }
        peak = fmaxf(peak, pct(z, .99f));
        if (tick == hz*3/5) {   // +0.6 s
            int above = 0; for (float h : z) above += h > 2.5f;
            printf(" | 0.6s: z90 %4.2f m, >2.5m %3d%%", pct(z, .9f), drawn ? 100 * above / (int)drawn : 0);
        }
        if (tick == hz*5/2 || tick == hz*9/2)   // +2.5 s, +4.5 s
            printf(" | %.1fs: r95 %5.2f, along-wall95 %5.2f, out95 %5.2f", tick * dt, pct(r, .95f), pct(ay, .95f), pct(x, .95f));
    }
    assert(firstVisible == (speed == 600 ? 1 : int(ceil(.126408*5*hz))));
    assert(firstPeak == (speed == 600 ? 1 : int(ceil(.481852*5*hz))));
    printf(" | peak99 %4.2f m\n", peak);
    Free28(&f); HeapFree(GetProcessHeap(), 0, &f); fl = {}; DrainMeshes28(); LmGridFree(&fixtureGrid);
}

static void checkGroundPlacement() {
    const float ground[] = {-20,-20,0, 20,-20,0, 20,20,0, -20,-20,0, 20,20,0, -20,20,0};
    fixtureLevel = ground;
    assert(LmGridBuild(&fixtureGrid, ground, 2, -21, -21, 21, 21, 1));
    Burst28 f = {};
    f.card28 = 1;
    f.mTop28 = 2;
    f.rayBot28 = -F28_MAP_DOWN;
    // Open road verifies at a good offset. At the map edge too few rays
    // hit, but every available height agrees. Neither warrants a reread.
    LevelScene28& level = g_lvl[0];
    level.tri = (float*)malloc(sizeof(ground));
    assert(level.tri);
    memcpy(level.tri, ground, sizeof(ground));
    level.nTri = 2;
    level.harvN = ++g_lvlHarvN;
    assert(LmGridBuild(&level.grid, level.tri, 2, -21, -21, 21, 21, 1));
    const float off[] = {0, 0};
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const LONGLONG end = CardGroundNow28() + frequency.QuadPart;
    assert(CardTestPlacement28(&f, 0, off, end) == FloorVerified28);
    f.o28x = 26;
    assert(CardTestPlacement28(&f, 0, off, end) == FloorSparse28 && !level.recheckGround);
    f.o28x = 0;
    assert(CardTestPlacement28(&f, 0, off, 0) == FloorTimeout28 && !level.recheckGround);
    // A cached placement now conflicts with the game. Discard it and
    // request one read even if the number of shapes hasn't changed.
    for (int i = 2; i < 18; i += 3) level.tri[i] += .4f;
    level.cardState = 1;
    g_cardLast28[0].ok = 1;
    assert(CardTestPlacement28(&f, 0, off, end) == FloorConflict28);
    assert(level.recheckGround && !level.cardState && !g_cardLast28[0].ok);
    level.recheckGround = false;
    assert(CardTestPlacement28(&f, 0, off, end) == FloorConflict28 && !level.recheckGround);
    LvlFree(0);
    LmGridFree(&fixtureGrid);
    fixtureLevel = nullptr;
    puts("Ground alignment: valid, sparse, timed out and conflicting placements passed.");
}

static void checkLateNativeGround() {
    Burst28 f = {};
    f.card28 = 1;
    f.o28z = -0.15f;
    f.max28 = 2;
    BYTE sd[0xA4];
    Scene28Desc(sd);
    f.scene28 = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, nullptr, sd);
    assert(f.scene28);

    // A fleck already in flight when the local ground finishes cooking.
    f.pos28 = (float*)Alloc28(f.max28 * 12);
    f.vel28 = (float*)Alloc28(f.max28 * 12);
    f.lifeOut28 = (float*)Alloc28(f.max28 * sizeof(float));
    f.id28 = (unsigned*)Alloc28(f.max28 * sizeof(unsigned));
    f.drawFall28 = (DrawFall28*)Alloc28(f.max28 * sizeof(DrawFall28));
    assert(f.pos28 && f.vel28 && f.lifeOut28 && f.id28 && f.drawFall28);
    float initial[3] = {1, 1, 1}, velocity[3] = {0, -1, 0}, life = 5.0f;
    DWORD count = 1;
    BYTE* desc = f.fluidDesc28;
    U28(desc, 0x40) = f.max28;
    F28(desc, 0x48) = 20; F28(desc, 0x4C) = 1000; F28(desc, 0x50) = 1.2f;
    F28(desc, 0x54) = 1.44f; F28(desc, 0x58) = .12f; U28(desc, 0x5C) = 16;
    F28(desc, 0x60) = 20; F28(desc, 0x64) = 6; F28(desc, 0x84) = 1;
    U28(desc, 0xB4) = 2; U28(desc, 0xB8) = 3; U28(desc, 0x13C) = 9;
    U28(desc, 0xD4) = (DWORD)&f.n28; U28(desc, 0xD8) = (DWORD)f.pos28;
    U28(desc, 0xDC) = (DWORD)f.vel28; U28(desc, 0xE0) = (DWORD)f.lifeOut28;
    U28(desc, 0xF4) = U28(desc, 0xF8) = 12; U28(desc, 0xFC) = 4;
    U28(desc, 0xE8) = (DWORD)f.id28; U28(desc, 0x104) = sizeof(unsigned);
    f.fluid28 = ((PFN28_Make)VT28(f.scene28, 126))(f.scene28, nullptr, desc);
    assert(f.fluid28);
    BYTE particle[0x40] = {};
    U28(particle, 0x00) = (DWORD)&count;
    U28(particle, 0x04) = (DWORD)initial; U28(particle, 0x08) = (DWORD)velocity;
    U28(particle, 0x0C) = (DWORD)&life;
    U28(particle, 0x20) = U28(particle, 0x24) = 12; U28(particle, 0x28) = 4;
    assert(((PFN28_Add)VT28(f.fluid28, 5))(f.fluid28, nullptr, particle, 0) == 1);

    const float ground[] = {-5,-5,0, 5,-5,0, 5,5,0, -5,-5,0, 5,5,0, -5,5,0};
    constexpr float step = 1.0f / 120.0f;
    for (int i = 0; i < 120; i++) {
        if (i == 10) {
            // Force a change of particle ID and reproduce a 16 cm step down.
            f.id28[0] = 1;
            const float target = f.pos28[1] + f.o28z;
            f.drawFall28[1] = {target + .16f, .5f, true};
            assert(AddDirectGround28(&f, ground, 2));
            assert(f.mNativeFluidRefresh28);
            MeshStep28(&f, 5.0, 1e30f);
            assert(!f.mNativeFluidRefresh28);
            assert(f.n28 == 1 && f.id28[0] == 0 && !f.drawFall28[1].active);
            DrawFall28& fall = f.drawFall28[0];
            assert(fall.active && fall.speed == .5f);
            const float first = CardDrawFall28(fall, target, target, step);
            assert(first > target + .15f && first < target + .16f);
            for (int tick = 0; tick < 30; ++tick) CardDrawFall28(fall, target, target, step);
            assert(!fall.active && fall.z == target);
        }
        ((PFN28_Sim)VT28(f.scene28, 140))(f.scene28, nullptr, step);
        DWORD error = 0;
        assert(((PFN28_Fetch)VT28(f.scene28, 142))(f.scene28, nullptr, 1, 1, &error) && f.n28 == 1);
        assert(fabsf(f.lifeOut28[0] - (life - (i + 1) * step)) < .001f);
    }
    const float restingHeight = f.pos28[1] + f.o28z;
    assert(restingHeight >= 0.0f && restingHeight < .025f);
    printf("Late native ground: fleck landed at %.3f m and kept its original lifetime.\n", restingHeight);
    Free28(&f);
    DrainMeshes28();
}

// Drive the same 2.8.3 solver and game-facing writeback as a live burst.
// One fluid, two emitters a second apart, plus a third born into a full pool.
static void checkPool(int mode, int hz, bool cancel, bool keepThird = false) {
    g_cfgSharedParticleCap = mode;
    const float dt = 1.f / hz;
    static const float level[] = {
        -100,-100,0, 100,-100,0, 100,100,0, -100,-100,0, 100,100,0, -100,100,0 };
    fixtureLevel = level;
    assert(LmGridBuild(&fixtureGrid, level, 2, -100, -100, 100, 100, 1));
    DummyFluid& fl = g_fluids[0];
    DWORD owner = 0;
    fl.ownerScene = &owner; fl.inUse = 1; fl.gameB = 5; fl.effect.maxParticles = 2000;
    fl.cap = 4000; fl.posStride = 12; fl.lifeStride = 4; fl.idStride = 4;
    std::vector<float> pos(fl.cap * 3), life(fl.cap);
    std::vector<DWORD> ids(fl.cap);
    fl.bufPos = (BYTE*)pos.data(); fl.bufLife = (BYTE*)life.data(); fl.bufId = (BYTE*)ids.data();
    auto spawn = [&](int index) {
        DummyEmitter& e = fl.emitters[index];
        e.inUse = 1; e.serial++; e.ox = 15.f * index; e.oz = .05f; e.floorHit = true;
        e.speed = index == 0 ? 540.f : 600.f; e.rate = 4000; e.life = 5;
        e.az = 1; e.randAngle = 1.56865f;
        e.rpos[0] = e.rpos[1] = e.rpos[2] = .898726f;
        int ok = 2;
        for (int i = 0; i < 24 && ok == 2; ++i) ok = Create28(&fl, &e);
        assert(ok == 1 && fl.nB28 == index + 1);
    };
    spawn(0);
    const unsigned peak = mode == POOL_DEFER ? 1999 : mode == POOL_DROP ? 2000 : 3600;
    const unsigned target = peak - 1800;
    unsigned maxLive = 0, resumed = 0, quota = 0;
    for (int tick = 0; tick <= hz * 11 / 2; ++tick) {
        if (tick == hz) spawn(1);
        if (tick == 2*hz && mode == POOL_DEFER) {
            spawn(2);
            assert(fl.b28[2]->emAdded28 == 0 && fl.b28[2]->emLeft28 == 1800);
        }
        if (tick == 3*hz && mode == POOL_DEFER) {
            if (cancel) fl.emitters[1].inUse = 0;
            // The waiting third emitter's pointer was reused.
            if (!keepThird) ++fl.emitters[2].serial;
        }
        unsigned live = 0;
        for (int i = 0; i < fl.nB28; ++i) TickBurst28(&fl, fl.b28[i], dt, &live);
        maxLive = (std::max)(live, maxLive);
        assert(live <= peak);
        if (tick == 2*hz) {
            assert(live == peak && fl.b28[1]->emAdded28 == target);
            assert(fl.b28[1]->emLeft28 == (mode == POOL_DEFER ? 1601u : 0u));
            DummyFluid other = {};
            other.effect.maxParticles = 2000;
            assert(DebrisPoolSlots28(&other,1800) == 1800);
        }
        if (tick > 2*hz && mode == POOL_DEFER) {
            if (!keepThird || tick < 5*hz) assert(fl.b28[2]->emAdded28 == 0);
            if (!keepThird && tick >= 3*hz) assert(fl.b28[2]->dead28);
            const auto& b = *fl.b28[1];
            if (tick < 5*hz || cancel) assert(b.emAdded28 == 199);
            if (tick == 4*hz) assert(b.poolLive28 == 199);
            if (tick > 2*hz+1) assert(b.emAdded28 - quota <= unsigned(4000/hz+1));
            quota = b.emAdded28;
            if (!resumed && quota > 199) resumed = tick;
        }
        if (tick == hz*11/2) {
            if (keepThird) {
                assert(cancel && fl.b28[2]->emAdded28 == 1800 && fl.b28[2]->poolResumed28);
                assert(live == 1999);
                puts("Empty third burst resumed and emitted all 1800");
            }
            const bool fill = mode == POOL_DEFER && !cancel;
            assert(fl.b28[1]->emAdded28 == (fill ? 1800 : target));
            if (fill) {
                assert(resumed >= 5u*hz && resumed <= 5u*hz+2);
                assert(live == 1800);
                unsigned fresh = 0;
                for (unsigned j = 0; j < live; ++j) fresh += life[j] > 4.f;
                assert(fresh == 1601);
            }
            break;
        }
        for (int i = 0; i < fl.nB28; ++i) {
            auto& b = *fl.b28[i];
            if (b.dead28) continue;
            ((PFN28_Sim)VT28(b.scene28,140))(b.scene28,nullptr,dt);
            DWORD err = 0;
            assert(((PFN28_Fetch)VT28(b.scene28,142))(b.scene28,nullptr,1,1,&err) && !err);
        }
    }
    printf("Pool %d at %d Hz, cancel %d: peak %u, second burst %u -> %u, resume %.3f s\n",
        mode,hz,cancel,maxLive,target,fl.b28[1]->emAdded28,resumed*dt);
    for (int i=0; i<fl.nB28; ++i) {
        Free28(fl.b28[i]);
        HeapFree(GetProcessHeap(),0,fl.b28[i]);
    }
    fl = {}; DrainMeshes28(); LmGridFree(&fixtureGrid);
}

// One recovery cell covers both a lower road and a raised pavement.
// Verify both heights, plus the game-ray fallback beyond the floor mesh.
static void checkKerbRecovery() {
    float ground[] = {
        0,0,-.125f,  .15f,0,-.125f, .15f,1,-.125f,
        0,0,-.125f,  .15f,1,-.125f, 0,1,-.125f,
        .15f,0,0, 1,0,0, 1,1,0,  .15f,0,0, 1,1,0, .15f,1,0
    };
    Burst28 f = {};
    f.o28z = -.14f;
    f.mDirectGround28 = true;
    f.mTri28 = ground;
    assert(LmGridBuild(&f.mGrid28, ground, 4, -1,-1,2,2,.5f));
    fixtureLevel = ground;
    assert(LmGridBuild(&fixtureGrid, ground, 4, -1,-1,2,2,.5f));
    std::vector<DrawFloorCell28> cells(F28_DRAW_FLOOR_GRID * F28_DRAW_FLOOR_GRID);
    f.drawFloor28 = cells.data();
    assert(fabsf(CardGroundDraw28(&f,.10f,.2f) + .125f) < .0001f);
    assert(fabsf(CardGroundDraw28(&f,.19f,.2f)) < .0001f);
    assert(f.snapRayN28 == 0);
    LmGridFree(&f.mGrid28);
    assert(LmGridBuild(&f.mGrid28, ground, 2, -1,-1,2,2,.5f));
    assert(fabsf(CardGroundDraw28(&f,.19f,.2f)) < .0001f);
    assert(f.snapRayN28 == 1);
    assert(fabsf(CardGroundDraw28(&f,.10f,.2f) + .125f) < .0001f);
    assert(CardGroundDraw28(&f,1.4f,.2f) == f.o28z);
    LmGridFree(&f.mGrid28);
    LmGridFree(&fixtureGrid);
    fixtureLevel = nullptr;
}

static void checkStaticRange() {
    const float remote[] = {168.848f,-295.933f,5.608f, -107.941f,-19.144f,5.608f, -107.941f,-19.144f,9.894f};
    assert(!CardFaceInRange28(remote,65.155f,-4.619f));
    const float tangent[] = {-40,15,0, 40,15,0, 40,15,4};
    assert(CardFaceInRange28(tangent,0,0));
    assert(!CardFaceInRange28(tangent,0,-.1f));
    const float roof[] = {-100,-100,3, 100,-100,3, 0,100,3};
    assert(CardFaceInRange28(roof,0,0));
    const float reverse[] = {0,100,3, 100,-100,3, -100,-100,3};
    assert(CardFaceInRange28(reverse,0,0));
    const float column[] = {1,1,0, 1,1,1, 1.1f,1,1};
    assert(CardFaceInRange28(column,0,0));
    assert(!CardFaceInRange28(column,30,1));
}

int main() {
    g_logFile = fopen("hg-shim.log", "w");
    g_cfgStyle = 2; g_cfgMesh = 0; g_cfgChunks = 0; g_cfgStepRate = 120;
    assert(Init28());
    setvbuf(stdout, nullptr, _IONBF, 0);
    checkGroundPlacement();
    checkKerbRecovery();
    checkStaticRange();
    checkLateNativeGround();
    checkPool(POOL_DEFER,120,false);
    checkPool(POOL_DEFER,60,false);
    checkPool(POOL_DEFER,120,true);
    checkPool(POOL_DEFER,120,true,true);
    checkPool(POOL_DROP,120,false);
    checkPool(POOL_INDEPENDENT,120,false);
    g_cfgSharedParticleCap = POOL_DEFER;
    char nm[64];
    for (int wall = 1; wall >= 0; wall--) {
        puts(wall ? "WALL BLAST (axis out of the wall, 1 m up)" : "OPEN GROUND (axis up)");
        for (float s : {0.37f, 0.45f, 0.50f, 0.55f, 0.60f, 0.70f}) {
            sprintf(nm, "lift, spread %.2f", s);
            run(nm, 540, 1, wall, wall ? 0.f : 1.f, wall ? 1.0f : 0.05f, s);
        }
        run("launcher setup", 540, 0, wall, wall ? 0.f : 1.f, wall ? 1.0f : 0.05f);
        run("launcher", 600, 0, wall, wall ? 0.f : 1.f, wall ? 1.0f : 0.05f);
        if (!wall) {
            run("tilted hand grenade", 540, 1, false, -.13f, .05f);
            run("60 Hz game frames", 540, 1, false, 1.f, .05f, .55f, 60);
        }
    }
}
