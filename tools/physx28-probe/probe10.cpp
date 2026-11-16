// Probe 10 (v47i): why does a wall blast leave a clump at the impact point?
// A 1000-particle burst (shim-like spawn ball + dome velocities) sits 0.35 m off a
// vertical wall at 9 m height. Measures how many particles are still stuck on the
// wall near the blast after 1 and 2 s, for static adhesion (desc +0x94) values and
// with/without reflecting the into-wall velocity components.
// Usage: probe10 adhesion reflect(0/1)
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
static uint32_t rs = 12345;
static float Rnd() { rs = rs * 1664525u + 1013904223u; return (rs >> 8) * (1.0f / 16777216.0f); }
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    float ADH = argc > 1 ? (float)atof(argv[1]) : 0.9f; int REFL = argc > 2 ? atoi(argv[2]) : 0;
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    // wall: face at x = 0 (solid for x < 0), 12 m tall, wide in z
    { float c[3] = { -0.5f, 6.0f, 0 }, hh[3] = { 0.5f, 6.0f, 6.0f }; BoxDesc box(c, hh); void* shapes[1] = { &box };
      static uint8_t ad[0x70]; memset(ad, 0, sizeof ad); F(ad, 0) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
      U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
      if (!((Create_t)VT(scene, 7))(scene, 0, ad)) { printf("wall failed\n"); return 2; } }
    // spawn ball (shim: radius ~0.31 m at 0.05 spacing), centre 0.66 m off the wall at y = 9
    const int N = 1000; static float ip[N*3], iv[N*3], op[N*3]; static uint32_t nIn, nOut;
    const float sp = 0.05f, ballR = sp * powf(3.f * N / (4.f * 3.14159265f), 1.f / 3.f), cx = ballR + 0.35f, cy = 9.0f;
    int k = 0, R = (int)(ballR / sp) + 2;
    for (float rr = ballR; k < N && rr < ballR * 3; rr += sp * 0.5f) { k = 0;
        for (int ix = -R*3; ix <= R*3 && k < N; ix++) for (int iy = -R*3; iy <= R*3 && k < N; iy++) for (int iz = -R*3; iz <= R*3 && k < N; iz++) {
            float lx = ix * sp, ly = iy * sp, lz = iz * sp; if (lx*lx + ly*ly + lz*lz > rr*rr) continue;
            ip[k*3] = cx + lx; ip[k*3+1] = cy + ly; ip[k*3+2] = lz;
            float dx = (Rnd() * 2 - 1) * 1.8f, dy = (Rnd() * 2 - 1) * 1.8f, dz = 0.6f + Rnd() * 0.9f;   // shim's dome (Z-up)
            float len = sqrtf(dx*dx + dy*dy + dz*dz), s = 6.0f * (0.5f + Rnd());
            float vx = dx / len * s, vy = dz / len * s, vz = dy / len * s;                            // -> Y-up
            if (REFL && vx < 0) vx = -vx;                       // wall normal = +X: reflect into-wall component
            iv[k*3] = vx; iv[k*3+1] = vy; iv[k*3+2] = vz; k++; } }
    nIn = k;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = ADH; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = ADH;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xF4) = 12; U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    if (!fluid) { printf("fluid failed\n"); return 3; }
    printf("adhesion=%.2f reflect=%d:", ADH, REFL);
    for (int s = 1; s <= 120; s++) {
        ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es);
        if (s == 30 || s == 60 || s == 120) {
            int stuck = 0, onWall = 0, ground = 0;
            for (uint32_t i = 0; i < nOut; i++) { float x = op[i*3], y = op[i*3+1];
                if (x < 0.15f && y > 7.5f) stuck++;           // pinned on the wall near the blast
                if (x < 0.15f && y > 0.3f) onWall++;
                if (y < 0.3f) ground++; }
            printf("  t=%.1fs stuck-at-blast=%d on-wall=%d on-ground=%d", s / 60.0, stuck, onWall, ground);
        }
    }
    printf("\n");
    return 0;
}
