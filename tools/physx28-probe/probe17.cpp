// Probe 17 (v65): why does debris stop sliding so soon? 600 particles are thrown out
// sideways from a small ball 0.6 m above flat ground made of static boxes (one big slab,
// or a grid of 0.5 m columns like the fix's scan), then timed: how far they get, how
// fast they still are, and how high they bounce after first touching the ground.
// Usage: probe17 method(1 SPH, 2 none) damping restitution friction grid(0/1) restPPM speed jitter(1 = 0.5..1.5x)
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
    BoxDesc(const float c[3], const float h[3]) {
        type = 2; memset(localPose, 0, sizeof localPose); localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = c[0]; localPose[10] = c[1]; localPose[11] = c[2];
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memcpy(dims, h, 12); } };
#pragma pack(pop)
static void* sdk;
static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 0;     // no ground plane: boxes only
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static void AddBox(void* scene, const float c[3], const float h[3]) {      // static
    BoxDesc box(c, h); void* shapes[1] = { &box }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    if (!((Create_t)VT(scene, 7))(scene, 0, ad)) printf("  [createActor FAILED]");
}
const int N = 600; static float ip[N*3], iv[N*3], op[N*3], ov[N*3]; static uint32_t nIn, nOut, oid[N];
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int method = argc > 1 ? atoi(argv[1]) : 1; float damp = argc > 2 ? (float)atof(argv[2]) : 0.6f;
    float rest = argc > 3 ? (float)atof(argv[3]) : 0.3f, fric = argc > 4 ? (float)atof(argv[4]) : 0.02f;
    int grid = argc > 5 ? atoi(argv[5]) : 1; float ppm = argc > 6 ? (float)atof(argv[6]) : 20.f;
    float speed = argc > 7 ? (float)atof(argv[7]) : 6.f, jit = argc > 8 ? (float)atof(argv[8]) : 1.0f;   // speed x (1-jit/2 .. 1+jit/2)
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    void* sc = MakeScene();
    if (grid) { for (int x = -40; x < 40; x++) for (int z = -40; z < 40; z++) {      // 0.5 m columns, 40 x 40 m, top y = 0
        float c[3] = { x * 0.5f + 0.25f, -0.5f, z * 0.5f + 0.25f }, hh[3] = { 0.25f, 0.5f, 0.25f }; AddBox(sc, c, hh); } }
    else { float c[3] = { 0, -0.5f, 0 }, hh[3] = { 20, 0.5f, 20 }; AddBox(sc, c, hh); }
    srand(1);
    for (int i = 0; i < N; i++) {      // ball of r 0.35 m at 0.6 m, outward dome at speed*(0.5..1.5), like the fix
        float x, y, z; do { x = rand() / (float)RAND_MAX * 2 - 1; y = rand() / (float)RAND_MAX * 2 - 1; z = rand() / (float)RAND_MAX * 2 - 1; } while (x*x+y*y+z*z > 1);
        ip[i*3] = x * 0.35f; ip[i*3+1] = 0.6f + y * 0.35f; ip[i*3+2] = z * 0.35f;
        float dx = x * 1.8f, dz = z * 1.8f, dy = 0.6f + 0.9f * (0.5f + 0.5f * y), l = sqrtf(dx*dx + dy*dy + dz*dz) + 1e-4f;
        float s = speed * (1.0f - jit * 0.5f + jit * rand() / (float)RAND_MAX);
        iv[i*3] = dx / l * s; iv[i*3+1] = dy / l * s; iv[i*3+2] = dz / l * s;
    }
    nIn = N;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = ppm; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7 * 20 / ppm; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x6C) = damp; F(fd, 0x84) = 1;
    F(fd, 0x90) = rest; F(fd, 0x94) = fric; F(fd, 0xA0) = 0.1f; F(fd, 0xA4) = 0.1f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = method; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xDC) = (uint32_t)ov; U(fd, 0xE8) = (uint32_t)oid;
    U(fd, 0xF4) = 12; U(fd, 0xF8) = 12; U(fd, 0x104) = 4; U(fd, 0x13C) = 0x09;
    if (!((Create_t)VT(sc, 126))(sc, 0, fd)) { printf("fluid FAILED\n"); return 1; }
    static float touched[N], bounce[N]; static int landed[N];
    printf("method %d damping %.2f restitution %.2f friction %.2f %s ppm %.0f speed %.1f\n", method, damp, rest, fric,
           grid ? "grid" : "slab", ppm, speed);
    printf("   t   r50   r90  rmax |  v50   v90 | bounced>5cm  max bounce\n");
    for (int f = 1; f <= 300; f++) {
        ((Sim_t)VT(sc, 140))(sc, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(sc, 142))(sc, 0, 1, 1, &es);
        for (uint32_t i = 0; i < nOut; i++) { uint32_t id = oid[i] % N; float y = op[i*3+1];
            if (!landed[id] && y < 0.06f) landed[id] = 1;
            else if (landed[id] && y > bounce[id]) bounce[id] = y; }
        if (f % 30 == 0) {
            static float r[N], v[N]; int n = nOut, nb = 0; float bmax = 0;
            for (int i = 0; i < n; i++) { r[i] = sqrtf(op[i*3]*op[i*3] + op[i*3+2]*op[i*3+2]);
                v[i] = sqrtf(ov[i*3]*ov[i*3] + ov[i*3+1]*ov[i*3+1] + ov[i*3+2]*ov[i*3+2]); }
            for (int i = 0; i < N; i++) { if (bounce[i] > 0.05f) nb++; if (bounce[i] > bmax) bmax = bounce[i]; }
            auto cmp = [](const void* a, const void* b) { float d = *(float*)a - *(float*)b; return d < 0 ? -1 : d > 0; };
            qsort(r, n, 4, cmp); qsort(v, n, 4, cmp);
            printf("  %3.1f %5.2f %5.2f %5.2f | %4.2f %5.2f | %4d        %.2f m\n", f / 60.0f, r[n/2], r[n*9/10], r[n-1],
                   v[n/2], v[n*9/10], nb, bmax);
        }
    }
    return 0;
}
