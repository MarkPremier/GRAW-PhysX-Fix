// Probe 16 (v50): two design checks against the real PhysX 2.8.3 runtime.
//
//  async  - debris scenes stepping on their own threads (NX_SF_SIMULATE_SEPARATE_THREAD):
//           six scenes like GRAW bursts (1500-particle SPH fluid + 300 boxes); compare
//           in-line stepping (simulate+fetch, what v49 does) with kicking all, doing
//           4 ms of "game work", then collecting. Then, while scenes are mid-step:
//           which SDK-level calls fail (createScene, createConvexMesh), and whether a
//           worker thread can release actors of an idle scene.
//  convex - slope pieces cooked as convex meshes (2.8.3 PhysXCooking.dll) and used as
//           KINEMATIC actors: cooking cost, and debris sliding over a bend in a slope
//           (20 deg -> 35 deg) on tilted boxes (v49) vs convex pieces that share
//           their corner points (seamless).
// Usage: probe16 async | probe16 convex [overlap margin m]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);
typedef void    (__fastcall *Rel_t)(void*, void*, void*);
typedef bool    (__cdecl    *CookInit_t)(void*, void*);
typedef bool    (__cdecl    *CookCvx_t)(const void*, void*);
static LONG g_errs = 0;
class Stream { public:
    virtual void reportError(int c, const char* m, const char*, int) { InterlockedIncrement(&g_errs); printf("    [err %d] %s\n", c, m ? m : ""); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("    [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("    [physx] %s\n", m ? m : ""); } };
#pragma pack(push, 4)
class ShapeBase { public:      // NxShapeDesc (2.8): vtable, type@4, localPose@8 .. ncct@0x68
    virtual ~ShapeBase() {} virtual void setToDefault() {} virtual bool isValid() const { return true; } virtual uint32_t checkValid() const { return 0; }
    uint32_t type; float localPose[12]; uint32_t shapeFlags; uint16_t group, materialIndex; void* ccdSkeleton;
    float density, mass, skinWidth; void* userData; const char* name; uint32_t groupsMask[4]; uint32_t ncct;
    void Init(uint32_t t, const float c[3], const float* rot) {
        type = t; memset(localPose, 0, sizeof localPose);
        if (rot) memcpy(localPose, rot, 36); else localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = c[0]; localPose[10] = c[1]; localPose[11] = c[2];
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; } };
class BoxDesc : public ShapeBase { public: float dims[3]; };           // NxBoxShapeDesc: dimensions@0x6C
class CvxDesc : public ShapeBase { public: void* mesh; uint32_t meshFlags; };   // NxConvexShapeDesc: meshData@0x6C, meshFlags@0x70
#pragma pack(pop)
// NxStream (2.8): virtual dtor, readByte, readWord, readDword, readFloat, readDouble, readBuffer,
// storeByte, storeWord, storeDword, storeFloat, storeDouble, storeBuffer
class MemStream { public:
    std::vector<uint8_t> d; mutable size_t rp; MemStream() : rp(0) {}
    virtual ~MemStream() {}
    virtual uint8_t readByte() const { uint8_t v; readBuffer(&v, 1); return v; }
    virtual uint16_t readWord() const { uint16_t v; readBuffer(&v, 2); return v; }
    virtual uint32_t readDword() const { uint32_t v; readBuffer(&v, 4); return v; }
    virtual float readFloat() const { float v; readBuffer(&v, 4); return v; }
    virtual double readDouble() const { double v; readBuffer(&v, 8); return v; }
    virtual void readBuffer(void* b, uint32_t n) const { if (rp + n <= d.size()) memcpy(b, &d[rp], n); else memset(b, 0, n); rp += n; }
    virtual MemStream& storeByte(uint8_t v) { return storeBuffer(&v, 1); }
    virtual MemStream& storeWord(uint16_t v) { return storeBuffer(&v, 2); }
    virtual MemStream& storeDword(uint32_t v) { return storeBuffer(&v, 4); }
    virtual MemStream& storeFloat(float v) { return storeBuffer(&v, 4); }
    virtual MemStream& storeDouble(double v) { return storeBuffer(&v, 8); }
    virtual MemStream& storeBuffer(const void* b, uint32_t n) { const uint8_t* p = (const uint8_t*)b; d.insert(d.end(), p, p + n); return *this; } };

static void* sdk; static Stream st;
static double Ms(LARGE_INTEGER a, LARGE_INTEGER b) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return (b.QuadPart - a.QuadPart) * 1000.0 / q.QuadPart; }
static LARGE_INTEGER Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t; }
static void* MakeScene(uint32_t flags) {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1; U(sd, 0x4C) = flags;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static uint8_t g_bd[0x88];
static void* AddShape(void* scene, ShapeBase* s, int kinematic) {
    void* shapes[1] = { s }; uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    if (kinematic) {
        memset(g_bd, 0, sizeof g_bd);
        F(g_bd, 0x00) = 1; F(g_bd, 0x10) = 1; F(g_bd, 0x20) = 1; F(g_bd, 0x30) = 1; F(g_bd, 0x34) = 1; F(g_bd, 0x38) = 1; F(g_bd, 0x3C) = 1;
        F(g_bd, 0x58) = 0.4f; F(g_bd, 0x60) = 0.05f; F(g_bd, 0x64) = -1; U(g_bd, 0x6C) = 0x80 | 0x100;
        F(g_bd, 0x70) = -1; F(g_bd, 0x74) = -1; U(g_bd, 0x78) = 4; F(g_bd, 0x7C) = -1; F(g_bd, 0x80) = 0; F(g_bd, 0x84) = 3.4e38f;
        U(ad, 0x30) = (uint32_t)g_bd;
    }
    return ((Create_t)VT(scene, 7))(scene, 0, ad);
}
static void* AddBox(void* scene, const float c[3], const float h[3], const float* rot, int kin) {
    BoxDesc b; b.Init(2, c, rot); memcpy(b.dims, h, 12); return AddShape(scene, &b, kin);
}
struct Fluid { uint32_t nIn, nOut; std::vector<float> ip, iv, op; void* f; };
static void* MakeFluid(void* scene, Fluid& fl, int N, float dynAdh) {
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    fl.nIn = (uint32_t)fl.ip.size() / 3; fl.op.assign(N * 3, 0.f);
    U(fd, 0) = (uint32_t)&fl.nIn; U(fd, 4) = (uint32_t)&fl.ip[0]; U(fd, 8) = (uint32_t)&fl.iv[0]; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = dynAdh;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&fl.nOut; U(fd, 0xD8) = (uint32_t)&fl.op[0]; U(fd, 0xF4) = 12; U(fd, 0x13C) = 0x09;
    fl.f = ((Create_t)VT(scene, 126))(scene, 0, fd);
    return fl.f;
}
static void Kick(void* sc) { ((Sim_t)VT(sc, 140))(sc, 0, 1.f / 60); }
static void Collect(void* sc) { uint32_t es = 0; ((Fetch_t)VT(sc, 142))(sc, 0, 1, 1, &es); }
static void Busy(double ms) { LARGE_INTEGER a = Now(); while (Ms(a, Now()) < ms) {} }

// ---------------------------------------------------------------- async
static const int NS = 6;
static void* g_sc[NS]; static Fluid g_fl[NS]; static std::vector<void*> g_act[NS];
static void BuildBurst(int i, uint32_t flags) {
    g_sc[i] = MakeScene(flags);
    g_act[i].clear();
    for (int x = -10; x < 10; x++) for (int z = -7; z < 8; z++) {       // 300 columns, like a mapped street
        float c[3] = { x * 0.5f, 0.25f + 0.02f * ((x * 7 + z * 3) % 5), z * 0.5f }, h[3] = { 0.25f, 0.25f, 0.25f };
        g_act[i].push_back(AddBox(g_sc[i], c, h, NULL, 0));
    }
    const int N = 1500; Fluid& fl = g_fl[i]; fl.ip.clear(); fl.iv.clear();
    for (int k = 0; k < N; k++) {
        float x = (k % 12 - 5.5f) * 0.05f, y = 1.0f + ((k / 12) % 12) * 0.05f, z = (k / 144 - 5) * 0.05f;
        fl.ip.push_back(x); fl.ip.push_back(y); fl.ip.push_back(z);
        fl.iv.push_back(x * 20); fl.iv.push_back(4.f); fl.iv.push_back(z * 20);
    }
    MakeFluid(g_sc[i], fl, N, 0.1f);
}
static DWORD WINAPI ReleaseWorker(void* p) {
    int i = (int)(intptr_t)p;
    for (size_t k = 0; k < g_act[i].size(); k++) ((Rel_t)VT(g_sc[i], 8))(g_sc[i], 0, g_act[i][k]);
    ((Rel_t)VT(g_sc[i], 127))(g_sc[i], 0, g_fl[i].f);
    return 0;
}
static int RunAsync() {
    for (int pass = 0; pass < 2; pass++) {
        uint32_t flags = pass ? 0x4 : 0x0;
        for (int i = 0; i < NS; i++) BuildBurst(i, flags);
        double total = 0, kick = 0, wait = 0, worst = 0;
        const int FR = 120;
        for (int fr = 0; fr < FR; fr++) {
            if (!pass) {                                   // v49: in-line step per burst
                LARGE_INTEGER a = Now();
                for (int i = 0; i < NS; i++) { Kick(g_sc[i]); Collect(g_sc[i]); }
                double ms = Ms(a, Now()); total += ms; if (ms > worst) worst = ms;
                Busy(4.0);
            } else {                                       // v50: kick all, game work, collect all
                LARGE_INTEGER a = Now();
                for (int i = 0; i < NS; i++) Kick(g_sc[i]);
                LARGE_INTEGER b = Now();
                Busy(4.0);
                LARGE_INTEGER c = Now();
                for (int i = 0; i < NS; i++) Collect(g_sc[i]);
                LARGE_INTEGER d = Now();
                kick += Ms(a, b); wait += Ms(c, d);
                double ms = Ms(a, b) + Ms(c, d); total += ms; if (ms > worst) worst = ms;
            }
        }
        unsigned parts = 0; for (int i = 0; i < NS; i++) parts += g_fl[i].nOut;
        if (!pass) printf("in-line (v49):   %d bursts, game thread busy %.2f ms/frame (worst %.2f), %u particles alive\n", NS, total / FR, worst, parts);
        else       printf("background (v50): %d bursts, game thread busy %.2f ms/frame (kick %.2f + wait %.2f; worst %.2f), %u particles alive\n",
                          NS, total / FR, kick / FR, wait / FR, worst, parts);
        if (pass) {
            // SDK-level calls while scenes 1..5 are mid-step
            for (int i = 1; i < NS; i++) Kick(g_sc[i]);
            LONG e0 = g_errs; void* s2 = MakeScene(0x4);
            printf("createScene while 5 scenes are mid-step -> %p (%ld errors)\n", s2, g_errs - e0);
            if (s2) ((Rel_t)VT(sdk, 5))(sdk, 0, s2);
            // worker releases scene 0's 300 boxes and fluid while 1..5 are mid-step
            e0 = g_errs; LARGE_INTEGER a = Now();
            HANDLE h = CreateThread(NULL, 0, ReleaseWorker, (void*)0, 0, NULL); WaitForSingleObject(h, INFINITE); CloseHandle(h);
            printf("worker released scene 0's fluid + 300 boxes while 5 scenes mid-step: %.2f ms, %ld errors\n", Ms(a, Now()), g_errs - e0);
            for (int i = 1; i < NS; i++) Collect(g_sc[i]);
            e0 = g_errs; s2 = MakeScene(0x4);
            printf("createScene after collecting all -> %p (%ld errors)\n", s2, g_errs - e0);
            if (s2) ((Rel_t)VT(sdk, 5))(sdk, 0, s2);
        }
        for (int i = 0; i < NS; i++) ((Rel_t)VT(sdk, 5))(sdk, 0, g_sc[i]);
    }
    return 0;
}

// ---------------------------------------------------------------- convex
static CookCvx_t g_cook;
static void* CookConvex(const float* pts, int n, double* ms) {
    uint8_t cd[0x1C]; memset(cd, 0, sizeof cd);
    U(cd, 0x00) = n; U(cd, 0x08) = 12; U(cd, 0x10) = (uint32_t)pts; U(cd, 0x18) = 0x4;   // COMPUTE_CONVEX
    MemStream s; LARGE_INTEGER a = Now();
    if (!g_cook(cd, &s)) return NULL;
    void* m = ((Create_t)VT(sdk, 18))(sdk, 0, &s);
    if (ms) *ms += Ms(a, Now());
    return m;
}
// Surface: height y(x) over x in [0, 3]: 20 deg down to x=1.5, then 35 deg (a bend)
static float Surf(float x) {
    const float t1 = tanf(20 * 3.14159265f / 180), t2 = tanf(35 * 3.14159265f / 180);
    return x < 1.5f ? 3.0f - x * t1 : 3.0f - 1.5f * t1 - (x - 1.5f) * t2;
}
static float SlopeOf(float x) { return x < 1.5f ? 20.f : 35.f; }
static float g_margin = 0.0f, g_h0, g_h1;
static int RunConvex() {
    HMODULE ck = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCooking.dll");
    CookInit_t ci = ck ? (CookInit_t)GetProcAddress(ck, "NxInitCooking") : NULL;
    g_cook = ck ? (CookCvx_t)GetProcAddress(ck, "NxCookConvexMesh") : NULL;
    if (!ci || !g_cook || !ci(NULL, &st)) { printf("cooking unavailable\n"); return 1; }
    const float cell = 0.5f, T = 0.15f;
    for (int mode = 0; mode < 2; mode++) {
        void* sc = MakeScene(0);
        double cookMs = 0; int pieces = 0; std::vector<void*> meshes, actors;
        for (int ix = 0; ix < 6; ix++) for (int iz = -2; iz < 2; iz++) {        // 0.5 m cells over x 0..3, z -1..1
            float x0 = ix * cell, x1 = x0 + cell, z0 = iz * cell, z1 = z0 + cell, xc = (x0 + x1) * 0.5f, zc = (z0 + z1) * 0.5f;
            if (mode) {   // overlap neighbours by g_margin; corner heights extrapolated along this cell's own top
                float hx0 = Surf(x0), hx1 = Surf(x1), g = (hx1 - hx0) / cell;
                x0 -= g_margin; x1 += g_margin; z0 -= g_margin; z1 += g_margin;
                g_h0 = hx0 - g * g_margin; g_h1 = hx1 + g * g_margin;
            }
            if (!mode) {   // v49: tilted box through the cell-centre surface point, 1.5x cell (covers the corners)
                float t = SlopeOf(xc) * 3.14159265f / 180, sn = sinf(t), cs = cosf(t);
                float rot[9] = { cs, sn, 0,   -sn, cs, 0,   0, 0, 1 };      // +Y face = surface, descending toward +x
                float hw = cell * 0.75f / cs; if (hw > cell * 1.5f) hw = cell * 1.5f;
                float c[3] = { xc - sn * T, Surf(xc) - cs * T, zc }, h[3] = { hw, T, hw };
                actors.push_back(AddBox(sc, c, h, rot, 1));
            } else {       // v50: convex piece whose 4 top corners are the surface at the cell corners
                float p[24] = { x0, g_h0, z0,  x1, g_h1, z0,  x1, g_h1, z1,  x0, g_h0, z1,
                                x0, g_h0 - 2 * T, z0,  x1, g_h1 - 2 * T, z0,  x1, g_h1 - 2 * T, z1,  x0, g_h0 - 2 * T, z1 };
                void* m = CookConvex(p, 8, &cookMs);
                if (!m) { printf("cook FAILED\n"); continue; }
                meshes.push_back(m); pieces++;
                CvxDesc cv; float zero[3] = { 0, 0, 0 }; cv.Init(5, zero, NULL); cv.mesh = m; cv.meshFlags = 0;
                actors.push_back(AddShape(sc, &cv, 1));
            }
        }
        int nullActors = 0; for (size_t i = 0; i < actors.size(); i++) if (!actors[i]) nullActors++;
        // 600 particles dropped onto the upper slope at rest
        Fluid fl; const int N = 600;
        for (int k = 0; k < N; k++) {
            float x = 0.2f + (k % 10) * 0.05f, z = ((k / 10) % 10 - 4.5f) * 0.05f, y = Surf(x) + 0.1f + (k / 100) * 0.05f;
            fl.ip.push_back(x); fl.ip.push_back(y); fl.ip.push_back(z); fl.iv.push_back(0); fl.iv.push_back(0); fl.iv.push_back(0);
        }
        MakeFluid(sc, fl, N, 0.1f);
        for (int s = 0; s < 150; s++) { Kick(sc); Collect(sc); }   // 2.5 s
        double meanX = 0; int stuckSeam = 0, past = 0, below = 0, sideSpill = 0;
        for (uint32_t i = 0; i < fl.nOut; i++) {
            float x = fl.op[i * 3], y = fl.op[i * 3 + 1], z = fl.op[i * 3 + 2]; meanX += x;
            if (fabsf(z) > 0.85f) { sideSpill++; continue; }       // ran off the sides of the test slope
            if (fabsf(x - 1.5f) < 0.2f) stuckSeam++;
            if (x > 1.7f) past++;
            if (x > 0 && x < 3 && y < Surf(x) - 0.3f) below++;
        }
        meanX /= fl.nOut ? fl.nOut : 1;
        printf("%s: %d actors (%d failed)%s | after 2.5 s: mean x %.2f m, %d at the bend, %d past it, %d under the surface, %d off the sides (of %u)\n",
               mode ? "convex pieces (v50)" : "tilted boxes (v49)", (int)actors.size(), nullActors,
               mode ? "" : "", meanX, stuckSeam, past, below, sideSpill, fl.nOut);
        if (mode) printf("  cooking + createConvexMesh: %.3f ms per piece (%d pieces)\n", cookMs / pieces, pieces);
        LONG e0 = g_errs;
        for (size_t i = 0; i < actors.size(); i++) if (actors[i]) ((Rel_t)VT(sc, 8))(sc, 0, actors[i]);
        for (size_t i = 0; i < meshes.size(); i++) ((Rel_t)VT(sdk, 19))(sdk, 0, meshes[i]);
        ((Rel_t)VT(sdk, 5))(sdk, 0, sc);
        if (mode) printf("  released %d actors + %d meshes + scene: %ld errors\n", (int)actors.size(), (int)meshes.size(), g_errs - e0);
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    if (!sdk) { printf("no SDK (%u)\n", err); return 1; }
    if (argc > 1 && !strcmp(argv[1], "convex")) { g_margin = argc > 2 ? (float)atof(argv[2]) : 0.0f; return RunConvex(); }
    return RunAsync();
}
