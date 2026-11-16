// Probe 3: PhysX 2.3.3 (GRAW's core) and 2.8.3 loaded + both SDKs alive in ONE process,
// then a 2.8.3 CPU fluid created and stepped -- mirrors the v45 shim's situation.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);

class Stream {
public:
    virtual void reportError(int c, const char* m, const char* f, int l) { printf("  [28 err %d] %s (%s:%d)\n", c, m ? m : "", f ? f : "", l); }
    virtual int  reportAssertViolation(const char* m, const char* f, int l) { printf("  [28 assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [28] %s\n", m ? m : ""); }
};

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int make23 = argc > 1 ? atoi(argv[1]) : 1;
    const char* eng = "C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine";
    char p[MAX_PATH];
    sprintf(p, "%s\\v2.3.3\\PhysXCore.dll", eng);
    HMODULE h23 = LoadLibraryA(p);
    printf("2.3.3 core: %p\n", h23);
    if (!h23) return 1;
    uint32_t e23 = 0; void* sdk23 = NULL;
    static uint32_t d23[16] = { 0x10000, 256, 2048, 0, 0 };
    if (make23) sdk23 = ((NpCreate_t)GetProcAddress(h23, "NpCreatePhysicsSDK"))(0x02030300, NULL, NULL, d23, &e23);
    printf("2.3.3 SDK: %p (err %u)\n", sdk23, e23);

    LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\cudart32_65.dll");
    sprintf(p, "%s\\v2.8.3\\PhysXCore.dll", eng);
    HMODULE h28 = LoadLibraryA(p);
    printf("2.8.3 core: %p  (%s)\n", h28, h28 && h28 != h23 ? "separate module - good" : "SAME/NULL - BAD");
    if (!h28 || h28 == h23) return 2;

    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h28, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    printf("2.8.3 SDK: %p (err %u)\n", sdk, err);
    if (!sdk) return 3;

    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 0x04) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1; U(sd, 0x4C) = 0;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    printf("2.8.3 scene: %p\n", scene);
    if (!scene) return 4;

    const int N = 500; static float ip[N*3], iv[N*3], op[N*3]; static uint32_t oid[N], nIn = N, nOut = 0;
    for (int i = 0; i < N; i++) { ip[i*3] = (i % 8) * 0.05f; ip[i*3+1] = 0.5f + ((i / 8) % 8) * 0.05f; ip[i*3+2] = (i / 64) * 0.05f; iv[i*3] = 3; iv[i*3+1] = 4; }
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.3f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.3f; F(fd, 0xA4) = 0.9f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xE8) = (uint32_t)oid; U(fd, 0xF4) = 12; U(fd, 0x104) = 4;
    U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    printf("2.8.3 fluid: %p\n", fluid);
    if (!fluid) return 5;
    for (int s = 1; s <= 120; s++) {
        ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es);
        if (s % 40 == 0) { double y = 0; for (uint32_t i = 0; i < nOut; i++) y += op[i*3+1]; printf("  step %d: %u particles, avgY=%.3f\n", s, nOut, nOut ? y / nOut : 0); }
    }
    // release fluid + scene (what the shim does on releaseFluid)
    typedef void (__fastcall *Rel_t)(void*, void*, void*);
    ((Rel_t)VT(scene, 127))(scene, 0, fluid);
    ((Rel_t)VT(sdk, 5))(sdk, 0, scene);
    printf("released fluid + scene OK; 2.3.3 SDK still %p\n", sdk23);
    printf("PASS\n");
    return 0;
}
