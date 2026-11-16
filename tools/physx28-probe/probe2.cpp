// Probe 2: explosion-style burst in a PhysX 2.8.3 CPU fluid with the scene's
// built-in ground plane. Args: gravAxis(1=Y,2=Z)  sceneFlags  speed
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

class Stream {
public:
    virtual void reportError(int c, const char* m, const char* f, int l) { printf("  [err %d] %s (%s:%d)\n", c, m ? m : "", f ? f : "", l); }
    virtual int  reportAssertViolation(const char* m, const char* f, int l) { printf("  [assert] %s (%s:%d)\n", m ? m : "", f ? f : "", l); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); }
};

static unsigned rng = 12345;
static float frand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (rng & 0xFFFFFF) / (float)0x1000000; }

int main(int argc, char** argv) {
    int   gAxis  = argc > 1 ? atoi(argv[1]) : 1;
    uint32_t sflg = argc > 2 ? strtoul(argv[2], NULL, 0) : 0;
    float speed  = argc > 3 ? (float)atof(argv[3]) : 8.0f;
    float mlm = argc > 4 ? (float)atof(argv[4]) : 7.0f;
    float rppm = argc > 5 ? (float)atof(argv[5]) : 20.f;
    int useId = argc > 6 ? atoi(argv[6]) : 1;
    float fric = argc > 7 ? (float)atof(argv[7]) : 0.4f;
    printf("probe2: gravity axis=%s sceneFlags=0x%X speed=%.1f m/s\n", gAxis == 2 ? "Z" : "Y", sflg, speed);

    LoadLibraryW(L"C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\cudart32_65.dll");
    HMODULE h = LoadLibraryW(L"C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine\\v2.8.3\\PhysXCore.dll");
    if (!h) { printf("FAIL load %lu\n", GetLastError()); return 1; }
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    if (!sdk) { printf("FAIL sdk err=%u\n", err); return 2; }

    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, gAxis == 2 ? 0x08 : 0x04) = -9.81f;
    F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x40) = 0; U(sd, 0x44) = 1 /*groundPlane*/; U(sd, 0x4C) = sflg;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    if (!scene) { printf("FAIL scene\n"); return 3; }

    const int N = 500; const float restPPM = rppm, sp = 1.f / restPPM;
    static float ipos[N*3], ivel[N*3], opos[N*3]; static uint32_t oid[N]; static uint32_t nIn = N, nOut = 0;
    int up = (gAxis == 2) ? 2 : 1, a1 = 0, a2 = (gAxis == 2) ? 1 : 2;
    int k = 0;
    for (int ix = -6; ix <= 6 && k < N; ix++) for (int iy = -6; iy <= 6 && k < N; iy++) for (int iz = -6; iz <= 6 && k < N; iz++) {
        if (ix*ix + iy*iy + iz*iz > 36) continue;
        float p[3] = { ix * sp, iy * sp, iz * sp };
        ipos[k*3+a1] = p[0]; ipos[k*3+a2] = p[1]; ipos[k*3+up] = 1.0f + p[2];   // ball 1 m above ground
        float dx = frand()*2-1, dy = frand()*2-1, dz = 0.6f + frand()*0.9f, l = sqrtf(dx*dx+dy*dy+dz*dz);
        float s = speed * (0.5f + frand());
        ivel[k*3+a1] = dx/l*s; ivel[k*3+a2] = dy/l*s; ivel[k*3+up] = dz/l*s;
        k++;
    }
    nIn = k;

    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0x00) = (uint32_t)&nIn; U(fd, 0x04) = (uint32_t)ipos; U(fd, 0x08) = (uint32_t)ivel; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = restPPM; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f;
    F(fd, 0x54) = mlm;            // motion limit: 7/20 m per step = 21 m/s
    F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16; F(fd, 0x60) = 20; F(fd, 0x64) = 6;
    F(fd, 0x80 + 4*(up)) = 1.f;    // projection plane normal (unused, must be nonzero)
    F(fd, 0x90) = 0.3f; F(fd, 0x94) = fric; F(fd, 0xA0) = 0.3f; F(fd, 0xA4) = fric; F(fd, 0xB0) = 0.2f;
    U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)opos; if (useId) U(fd, 0xE8) = (uint32_t)oid; U(fd, 0xF4) = 12; if (useId) U(fd, 0x104) = 4;   /* id stride = 0xD4+0x30 */
    U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    if (!fluid) { printf("FAIL fluid\n"); return 4; }
    printf("fluid ok, %u particles, main thread id %lu\n", nIn, GetCurrentThreadId());

    Sim_t sim = (Sim_t)VT(scene, 140); Fetch_t fetch = (Fetch_t)VT(scene, 142);
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq); double worst = 0, total = 0;
    for (int step = 1; step <= 180; step++) {
        QueryPerformanceCounter(&t0);
        sim(scene, 0, 1.f / 60); uint32_t es = 0; fetch(scene, 0, 1, 1, &es);
        QueryPerformanceCounter(&t1);
        double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart; total += ms; if (ms > worst) worst = ms;
        if (step == 1 || step % 30 == 0) {
            double hs = 0, hmin = 1e9; float r = 0; uint32_t maxid = 0;
            for (uint32_t i = 0; i < nOut; i++) {
                float hgt = opos[i*3+up]; hs += hgt; if (hgt < hmin) hmin = hgt;
                float rr = sqrtf(opos[i*3+a1]*opos[i*3+a1] + opos[i*3+a2]*opos[i*3+a2]); if (rr > r) r = rr;
                if (oid[i] > maxid) maxid = oid[i];
            }
            printf("t=%.2fs  n=%u  avgH=%.3f  minH=%.3f  radius=%.2f  maxId=%u\n",
                   step / 60.0, nOut, nOut ? hs / nOut : 0, nOut ? hmin : 0, r, maxid);
        }
    }
    printf("step cost: avg %.2f ms, worst %.2f ms\n", total / 180, worst);
    return 0;
}
