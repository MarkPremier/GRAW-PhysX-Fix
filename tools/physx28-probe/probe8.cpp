// Probe 8 (v47g): (A) does a 2.8.3 fluid collide with a static box created AFTER
// the fluid is already simulating (progressive mapping)? (B) does a TILTED box
// work as a slope (rotation convention: row-major 3x3, columns = box axes)?
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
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
    virtual void reportError(int c, const char* m, const char* f, int l) { printf("  [err %d] %s\n", c, m ? m : ""); }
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
static int AddBox(void* scene, const float c[3], const float h[3], const float* rot) {
    BoxDesc box(c, h, rot); void* shapes[1] = { &box }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    return ((Create_t)VT(scene, 7))(scene, 0, ad) != NULL;
}
const int N = 300; static float ip[N*3], iv[N*3], op[N*3]; static uint32_t oid[N], nIn, nOut;
static void* MakeFluid(void* scene, float y0) {
    int k = 0; for (int x = 0; x < 10 && k < N; x++) for (int y = 0; y < 3 && k < N; y++) for (int z = 0; z < 10 && k < N; z++) {
        ip[k*3] = (x - 4.5f) * 0.05f; ip[k*3+1] = y0 + y * 0.05f; ip[k*3+2] = (z - 4.5f) * 0.05f; iv[k*3] = iv[k*3+1] = iv[k*3+2] = 0; k++; }
    nIn = k;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = 0.9f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xE8) = (uint32_t)oid; U(fd, 0xF4) = 12; U(fd, 0x104) = 4;
    U(fd, 0x13C) = 0x09;
    return ((Create_t)VT(scene, 126))(scene, 0, fd);
}
static void Step(void* scene) { ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es); }
int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);

    // (A) late box: fluid falls from y=3; at frame 10 add a platform with top at y=1.5
    { void* sc = MakeScene(); void* fl = MakeFluid(sc, 3.0f); printf("A: scene=%p fluid=%p\n", sc, fl);
      for (int s = 1; s <= 150; s++) {
          if (s == 10) { float c[3] = { 0, 1.0f, 0 }, hh[3] = { 2, 0.5f, 2 }; printf("A: frame 10 add platform (top y=1.5): %d\n", AddBox(sc, c, hh, NULL)); }
          Step(sc);
          if (s == 10 || s % 50 == 0) { double ya = 0; for (uint32_t i = 0; i < nOut; i++) ya += op[i*3+1]; printf("A: t=%.2fs avgY=%.3f (%u)\n", s / 60.0, nOut ? ya / nOut : 0, nOut); }
      }
      ((Rel_t)VT(sdk, 5))(sdk, 0, sc); }

    // (B) slope: normal n=(sin30,cos30,0) -> surface y = 1 - tan30 * x (descends toward +x)
    { void* sc = MakeScene(); const float s30 = 0.5f, c30 = 0.8660254f, T = 0.2f;
      float rot[9] = { c30, s30, 0,   -s30, c30, 0,   0, 0, 1 };   // columns: ex, ey(=n), ez
      float c[3] = { -s30 * T, 1.0f - c30 * T, 0 }, hh[3] = { 3.0f, T, 1.5f };
      printf("B: slope box %d\n", AddBox(sc, c, hh, rot));
      void* fl = MakeFluid(sc, 1.6f); printf("B: fluid=%p\n", fl);
      for (int s = 1; s <= 180; s++) {
          Step(sc);
          if (s % 30 == 0) {
              double dA = 0, dB = 0, mx = 0; int n = 0;
              for (uint32_t i = 0; i < nOut; i++) { float x = op[i*3], y = op[i*3+1]; if (fabsf(x) > 2.4f) continue;
                  dA += y - (1.0f - 0.57735f * x); dB += y - (1.0f + 0.57735f * x); mx += x; n++; }
              printf("B: t=%.2fs on-slope=%d/%u meanX=%.2f  height above surface: if-row-major %.3f  if-transposed %.3f\n",
                     s / 60.0, n, nOut, n ? mx / n : 0, n ? dA / n : 0, n ? dB / n : 0);
          }
      }
      ((Rel_t)VT(sdk, 5))(sdk, 0, sc); }
    return 0;
}
