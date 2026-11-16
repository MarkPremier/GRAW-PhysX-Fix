// Standalone feasibility probe: can PhysX 2.8.3 create + simulate a CPU fluid?
// Not part of the shim; touches nothing in the game folder.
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

// NxUserOutputStream: vtable [0] reportError, [1] reportAssertViolation, [2] print
class Stream {
public:
    virtual void reportError(int code, const char* msg, const char* file, int line) {
        printf("  [physx err %d] %s (%s:%d)\n", code, msg ? msg : "", file ? file : "", line);
    }
    virtual int reportAssertViolation(const char* msg, const char* file, int line) {
        printf("  [physx assert] %s (%s:%d)\n", msg ? msg : "", file ? file : "", line);
        return 0;   // continue
    }
    virtual void print(const char* msg) { printf("  [physx] %s\n", msg ? msg : ""); }
};

int main(int argc, char** argv) {
    uint32_t fetchStatus = (argc > 1) ? strtoul(argv[1], NULL, 0) : 1;
    float spacing = (argc > 2) ? (float)atof(argv[2]) : 0.05f;
    printf("probe: PhysX 2.8.3 CPU fluid (fetch status=0x%X, spacing=%.3f m)\n", fetchStatus, spacing);

    SetDllDirectoryW(L"C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common");
    HMODULE h = LoadLibraryW(L"C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine\\v2.8.3\\PhysXCore.dll");
    SetDllDirectoryW(NULL);
    if (!h) { printf("FAIL: LoadLibrary error %lu\n", GetLastError()); return 1; }
    printf("loaded PhysXCore 2.8.3 at %p\n", h);

    NpCreate_t create = (NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK");
    Stream stream;
    uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 /*NO_HARDWARE*/ };
    uint32_t err = 0;
    void* sdk = create(0x02080300, NULL, &stream, sdkd, &err);
    printf("sdk=%p err=%u\n", sdk, err);
    if (!sdk) { printf("FAIL: SDK creation\n"); return 2; }

    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 0x08) = -9.81f;                 // gravity along -Z (GRAW is Z-up)
    F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x40) = 0 /*SW*/; U(sd, 0x4C) = 0x44;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2;
    U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    printf("scene=%p\n", scene);
    if (!scene) { printf("FAIL: scene creation\n"); return 3; }

    const int N = 1000;
    static float ipos[N * 3], ivel[N * 3], opos[N * 3];
    static uint32_t nIn = N, nOut = 0;
    for (int i = 0; i < N; i++) {           // 10x10x10 block, 5 cm spacing, at z=5
        ipos[i*3+0] = (i % 10) * spacing;
        ipos[i*3+1] = ((i / 10) % 10) * spacing;
        ipos[i*3+2] = 5.0f + (i / 100) * spacing;
        ivel[i*3+0] = ivel[i*3+1] = 0; ivel[i*3+2] = 0;
    }

    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0x00) = (uint32_t)&nIn; U(fd, 0x04) = (uint32_t)ipos; U(fd, 0x20) = 12;  // initialParticleData pos
    U(fd, 0x08) = (uint32_t)ivel; U(fd, 0x24) = 12;                                // ...and vel
    U(fd, 0x40) = N; F(fd, 0x48) = 50; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 3.6f;
    F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16; F(fd, 0x60) = 20; F(fd, 0x64) = 6;
    F(fd, 0x88) = 1.f;                                    // projection plane normal.z
    F(fd, 0x90) = 0.5f; F(fd, 0x94) = 0.05f; F(fd, 0xA0) = 0.5f; F(fd, 0xA4) = 0.5f; F(fd, 0xB0) = 0.2f;
    U(fd, 0xB4) = 1 /*SPH*/; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)opos; U(fd, 0xF4) = 12; // particlesWriteData
    U(fd, 0x13C) = 0x09;                                  // ENABLED|VISUALIZATION, no HARDWARE bit
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    printf("fluid=%p\n", fluid);
    if (!fluid) { printf("FAIL: fluid creation (CPU fluids not available?)\n"); return 4; }

    Sim_t   sim   = (Sim_t)VT(scene, 140);
    Fetch_t fetch = (Fetch_t)VT(scene, 142);
    for (int step = 1; step <= 120; step++) {
        sim(scene, 0, 1.f / 60);
        uint32_t es = 0;
        uint8_t ok = fetch(scene, 0, fetchStatus, 1, &es);
        if (step == 1 || step % 20 == 0) {
            double zs = 0, xmin = 1e9, xmax = -1e9;
            for (uint32_t i = 0; i < nOut; i++) {
                zs += opos[i*3+2];
                if (opos[i*3] < xmin) xmin = opos[i*3];
                if (opos[i*3] > xmax) xmax = opos[i*3];
            }
            printf("step %3d  fetch=%u err=%u  particles=%u  avgZ=%.3f  xSpan=%.3f\n",
                   step, ok, es, nOut, nOut ? zs / nOut : 0.0, nOut ? xmax - xmin : 0.0);
        }
    }
    printf("DONE: %s\n", nOut > 0 ? "CPU fluid simulated" : "no particles written back");
    return nOut > 0 ? 0 : 5;
}
