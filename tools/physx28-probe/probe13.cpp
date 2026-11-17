// Probe 13 (v47l): slope pieces as KINEMATIC actors -> fluid uses its DYNAMIC collision params
// (static adhesion 0.9 for floors, dynamic adhesion for slopes). Usage: probe13 dynAdhesion kinematic(0/1)
// (was) Probe 12: static adhesion (fluid desc +0x94) vs sliding.
//  slope: 300 particles dropped onto a tilted box (deg) -> how far they move downhill in 2 s
//  flat:  300 particles thrown sideways at 4 m/s onto flat ground -> how far they slide after landing
// Usage: probe12 adhesion
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);
typedef void    (__fastcall *Rel_t)(void*, void*, void*);
class Stream { public:
    virtual void reportError(int c, const char* m, const char*, int) { printf("  [err %d] %s\n", c, m ? m : ""); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };
#pragma pack(push, 4)
class BoxDesc { public:
    virtual ~BoxDesc() {} virtual void setToDefault() {} virtual bool isValid() const { return true; } virtual uint32_t checkValid() const { return 0; }
    uint32_t type; float localPose[12]; uint32_t shapeFlags; uint16_t group, materialIndex; void* ccdSkeleton;
    float density, mass, skinWidth; void* userData; const char* name; uint32_t groupsMask[4]; uint32_t ncct; float dims[3];
    BoxDesc(const float c[3], const float h[3], const float* rot) {
        type = 2; memset(localPose, 0, sizeof localPose);
        if (rot) memcpy(localPose, rot, 36); else localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = c[0]; localPose[10] = c[1]; localPose[11] = c[2];
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memcpy(dims, h, 12); } };
#pragma pack(pop)
static void* sdk;
static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static int KIN = 1;
static void* AddBox(void* scene, const float c[3], const float h[3], const float* rot) {
    BoxDesc box(c, h, rot); void* shapes[1] = { &box }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    static uint8_t bd[0x88];
    if (KIN) {   // NxBodyDesc (2.8): massLocalPose@0 inertia@30 mass@3C linVel@40 angVel@4C wakeUp@58 linDamp@5C angDamp@60
                 // maxAngVel@64 CCD@68 flags@6C sleepLin@70 sleepAng@74 solverIter@78 sleepEnergy@7C sleepDamp@80 contactRep@84
        memset(bd, 0, sizeof bd);
        F(bd, 0x00) = 1; F(bd, 0x10) = 1; F(bd, 0x20) = 1;
        F(bd, 0x3C) = 1.0f; F(bd, 0x30) = 1; F(bd, 0x34) = 1; F(bd, 0x38) = 1;
        F(bd, 0x58) = 0.4f; F(bd, 0x60) = 0.05f; F(bd, 0x64) = -1; F(bd, 0x6C) = 0;
        U(bd, 0x6C) = 0x80 | 0x100;                   // KINEMATIC | VISUALIZATION
        F(bd, 0x70) = -1; F(bd, 0x74) = -1; U(bd, 0x78) = 4; F(bd, 0x7C) = -1; F(bd, 0x80) = 0; F(bd, 0x84) = 3.4e38f;
        U(ad, 0x30) = (uint32_t)bd;
    }
    void* a = ((Create_t)VT(scene, 7))(scene, 0, ad);
    if (!a) printf("  [createActor FAILED kin=%d]", KIN);
    return a;
}
const int N = 300; static float ip[N*3], iv[N*3], op[N*3]; static uint32_t nIn, nOut;
static float DYN = 0.1f;
static void* MakeFluid(void* scene, float adh) {
    nIn = N;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = adh; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = DYN;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xF4) = 12; U(fd, 0x13C) = 0x09;
    return ((Create_t)VT(scene, 126))(scene, 0, fd);
}
static void Step(void* sc, int n) { for (int i = 0; i < n; i++) { ((Sim_t)VT(sc, 140))(sc, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(sc, 142))(sc, 0, 1, 1, &es); } }
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    float adh = 0.9f; DYN = argc > 1 ? (float)atof(argv[1]) : 0.1f; KIN = argc > 2 ? atoi(argv[2]) : 1;
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    printf("static 0.90, dynamic %.2f, slope kinematic=%d:", DYN, KIN);
    const float degs[3] = { 20, 30, 45 };
    for (int d = 0; d < 3; d++) {           // slope descending toward +x, surface through (0, 3, 0)
        float t = degs[d] * 3.14159265f / 180, sn = sinf(t), cs = cosf(t), T = 0.3f;
        float rot[9] = { cs, sn, 0,   -sn, cs, 0,   0, 0, 1 };
        float c[3] = { -sn * T, 3.0f - cs * T, 0 }, hh[3] = { 6.0f, T, 2.0f };
        void* sc = MakeScene(); AddBox(sc, c, hh, rot);
        for (int i = 0; i < N; i++) { float x = (i % 10 - 4.5f) * 0.05f, z = ((i / 10) % 10 - 4.5f) * 0.05f, y = (i / 100) * 0.05f;
            ip[i*3] = x; ip[i*3+1] = 3.0f - x * tanf(t) + 0.15f + y; ip[i*3+2] = z; iv[i*3] = iv[i*3+1] = iv[i*3+2] = 0; }
        MakeFluid(sc, adh); { LARGE_INTEGER a,b,q; QueryPerformanceFrequency(&q); QueryPerformanceCounter(&a); Step(sc, 30); QueryPerformanceCounter(&b); if (d==1) printf(" [step %.2f ms]", (b.QuadPart-a.QuadPart)*1000.0/q.QuadPart/30); }
        double x0 = 0; for (uint32_t i = 0; i < nOut; i++) x0 += op[i*3]; x0 /= nOut;
        Step(sc, 120);
        double x1 = 0; for (uint32_t i = 0; i < nOut; i++) x1 += op[i*3]; x1 /= nOut;
        printf("  %2.0f deg slide %.2f m/2s", degs[d], (x1 - x0) / cs);
        ((Rel_t)VT(sdk, 5))(sdk, 0, sc);
    }
    {   // flat: thrown sideways at 4 m/s from 0.5 m up onto the ground plane
        void* sc = MakeScene();
        for (int i = 0; i < N; i++) { ip[i*3] = (i % 10) * 0.05f; ip[i*3+1] = 0.5f + (i / 100) * 0.05f; ip[i*3+2] = ((i / 10) % 10) * 0.05f;
            iv[i*3] = 4.0f; iv[i*3+1] = 0; iv[i*3+2] = 0; }
        MakeFluid(sc, adh);
        Step(sc, 20);                        // ~landed (0.32 s fall)
        double x0 = 0; for (uint32_t i = 0; i < nOut; i++) x0 += op[i*3]; x0 /= nOut;
        Step(sc, 120);
        double x1 = 0, ymax = 0; for (uint32_t i = 0; i < nOut; i++) { x1 += op[i*3]; if (op[i*3+1] > ymax) ymax = op[i*3+1]; } x1 /= nOut;
        printf("  | flat: slides %.2f m after landing", x1 - x0);
        ((Rel_t)VT(sdk, 5))(sdk, 0, sc);
    }
    printf("\n");
    return 0;
}
