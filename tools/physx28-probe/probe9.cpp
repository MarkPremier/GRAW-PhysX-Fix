// Probe 9 (v47h): fluid step cost vs particle count / sim method, ~700 boxes. Usage: probe9 N method boxes
// (was) Probe 7: cost of the v47 walls/objects mapping. Worst case: 1500 static boxes
// (one actor each: a 37x37 grid of columns + rotated wall boxes), then a 500-particle
// fluid burst. Reports box-creation time and per-frame step cost.
// (was) Probe 5: does a PhysX 2.8.3 CPU fluid collide with static BOX shapes?
// (needed for walls/objects). Builds one static actor holding two boxes:
//   platform: top at y=1.0 over x,z in [-1,1]
//   wall:     x in [2.8,3.2], 3 m tall
// then drops a fluid block onto the platform and fires another at the wall.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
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
    virtual void reportError(int c, const char* m, const char* f, int l) { printf("  [err %d] %s (%s:%d)\n", c, m ? m : "", f ? f : "", l); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };

// Stand-in for the SDK's NxBoxShapeDesc (2.8 layout; the SDK calls isValid via vtable [2]).
#pragma pack(push, 4)
class BoxDesc {
public:
    virtual ~BoxDesc() {}                         // [0]
    virtual void setToDefault() {}                // [1]
    virtual bool isValid() const { return true; } // [2]
    virtual uint32_t checkValid() const { return 0; } // [3]
    uint32_t type;            // +0x04  NX_SHAPE_BOX = 2
    float    localPose[12];   // +0x08  NxMat34: 3x3 rotation, then translation
    uint32_t shapeFlags;      // +0x38
    uint16_t group;           // +0x3C
    uint16_t materialIndex;   // +0x3E
    void*    ccdSkeleton;     // +0x40
    float    density;         // +0x44
    float    mass;            // +0x48
    float    skinWidth;       // +0x4C
    void*    userData;        // +0x50
    const char* name;         // +0x54
    uint32_t groupsMask[4];   // +0x58
    uint32_t nonInteractingCompartmentTypes; // +0x68
    float    dims[3];         // +0x6C  half extents
    BoxDesc(float cx, float cy, float cz, float hx, float hy, float hz) {
        type = 2; memset(localPose, 0, sizeof localPose);
        localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = cx; localPose[10] = cy; localPose[11] = cz;
        shapeFlags = 8 /* NX_SF_VISUALIZATION */; group = 0; materialIndex = 0; ccdSkeleton = NULL;
        density = 1.f; mass = -1.f; skinWidth = -1.f; userData = NULL; name = NULL;
        memset(groupsMask, 0, sizeof groupsMask); nonInteractingCompartmentTypes = 0;
        dims[0] = hx; dims[1] = hy; dims[2] = hz;
    }
};
#pragma pack(pop)

int main(int argc, char** argv) {
    int NP = argc > 1 ? atoi(argv[1]) : 500, METH = argc > 2 ? atoi(argv[2]) : 1, NB = argc > 3 ? atoi(argv[3]) : 700;
    setvbuf(stdout, NULL, _IONBF, 0);
    { BoxDesc t(0,0,0,1,1,1);
      printf("layout check: shapeFlags@0x%X (want 0x38) dims@0x%X (want 0x6C)\n",
             (unsigned)((char*)&t.shapeFlags - (char*)&t), (unsigned)((char*)t.dims - (char*)&t)); }

    LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine\\v2.8.3\\PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    printf("sdk=%p scene=%p\n", sdk, scene);

    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    int made = 0;
    static uint8_t ad[0x70];
    for (int b = 0; b < NB; b++) {
        float cx, cy, cz, hx, hy, hz;
        if (b < NB - 60) { int i = b % 37, j = b / 37; cx = (i - 18) * 0.5f; cz = (j - 18) * 0.5f; cy = 0.05f; hx = 0.25f; hy = 0.1f + (b % 7) * 0.02f; hz = 0.25f; }
        else { float a = (b - 1300) * 0.0314f; cx = 8.f * cosf(a); cz = 8.f * sinf(a); cy = 1.f; hx = 0.15f; hy = 0.45f; hz = 0.4f; }
        BoxDesc box(cx, cy, cz, hx, hy, hz);
        void* shapes[1] = { &box };
        memset(ad, 0, sizeof ad);
        F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
        U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
        if (((Create_t)VT(scene, 7))(scene, 0, ad)) made++;
    }
    QueryPerformanceCounter(&t1);
    printf("created %d static box actors in %.1f ms\n", made, (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);

    // fluid: block A above the platform (falls straight down), block B flying at the wall
    const int N = NP; static float ip[3000*3], iv[3000*3], op[3000*3]; static uint32_t oid[3000], nIn, nOut = 0; nIn = N;
    for (int i = 0; i < N; i++) {
        float a = i * 2.39996f, r = 0.35f * sqrtf((i % 100) / 100.f);
        ip[i*3] = r * cosf(a); ip[i*3+1] = 1.0f + (i / 100) * 0.05f; ip[i*3+2] = r * sinf(a);
        iv[i*3] = 5.f * cosf(a); iv[i*3+1] = 3.f; iv[i*3+2] = 5.f * sinf(a);
    }
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = 0.9f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = METH; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xE8) = (uint32_t)oid; U(fd, 0xF4) = 12; U(fd, 0x104) = 4;
    U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    printf("fluid=%p\n", fluid);
    if (!fluid) return 6;

    double tot = 0, worst = 0;
    for (int s = 1; s <= 180; s++) {
        QueryPerformanceCounter(&t0);
        ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es);
        QueryPerformanceCounter(&t1); double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart; tot += ms; if (ms > worst) worst = ms;
        if (s % 45 == 0) {
            double ya = 0, maxXb = -1e9; int na = 0, nb = 0, past = 0;
            for (uint32_t i = 0; i < nOut; i++) {
                if (1) { ya += op[i*3+1]; na++; }
                else { nb++; if (op[i*3] > maxXb) maxXb = op[i*3]; if (op[i*3] > 3.2f) past++; }
            }
            (void)past; (void)maxXb;
            printf("t=%.2fs  %u particles, avgY=%.3f\n", s / 60.0, nOut, (na + nb) ? ya / (na ? na : 1) : 0);
        }
    }
    printf("RESULT N=%d method=%d boxes=%d: step avg %.2f ms, worst %.2f ms\n", N, METH, NB, tot / 180, worst);
    QueryPerformanceCounter(&t0);
    ((Rel_t)VT(sdk, 5))(sdk, 0, scene);
    QueryPerformanceCounter(&t1);
    printf("released scene (with all boxes) in %.1f ms\n", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
    return 0;
}
