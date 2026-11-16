// Probe 4: how much does the landed fluid keep bouncing/jiggling?
// Same setup as the v45 shim (500 particles, ball burst, ground plane, Y-up).
// Args: restitution  damping  viscosity  stiffness  [simMethod]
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
static unsigned rng = 12345;
static float frand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (rng & 0xFFFFFF) / (float)0x1000000; }

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    float rest = argc > 1 ? (float)atof(argv[1]) : 0.3f, damp = argc > 2 ? (float)atof(argv[2]) : 0.f;
    float visc = argc > 3 ? (float)atof(argv[3]) : 6.f,  stiff = argc > 4 ? (float)atof(argv[4]) : 20.f;
    int meth = argc > 5 ? atoi(argv[5]) : 1;
    LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine\\v2.8.3\\PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);

    const int N = 500; const float sp = 0.05f;
    static float ip[N*3], iv[N*3], op[N*3], ov[N*3]; static uint32_t oid[N], nIn = 0, nOut = 0;
    float ballR = sp * powf(3.f * N / (4.f * 3.14159f), 1.f / 3.f);
    for (float rr = ballR; nIn < (uint32_t)N; rr += sp * 0.5f) {
        nIn = 0;
        for (int ix = -20; ix <= 20 && nIn < (uint32_t)N; ix++) for (int iy = -20; iy <= 20 && nIn < (uint32_t)N; iy++)
        for (int iz = -20; iz <= 20 && nIn < (uint32_t)N; iz++) {
            float lx = ix*sp, ly = iy*sp, lz = iz*sp; if (lx*lx+ly*ly+lz*lz > rr*rr) continue;
            ip[nIn*3] = lx; ip[nIn*3+1] = ballR + sp + 0.3f + ly; ip[nIn*3+2] = lz;
            float dx = (frand()*2-1)*1.8f, dy = (frand()*2-1)*1.8f, dz = 0.6f + frand()*0.9f, l = sqrtf(dx*dx+dy*dy+dz*dz);
            float s = 6.f * (0.5f + frand());
            iv[nIn*3] = dx/l*s; iv[nIn*3+1] = dz/l*s; iv[nIn*3+2] = dy/l*s;
            nIn++;
        }
    }
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = stiff; F(fd, 0x64) = visc; F(fd, 0x6C) = damp; F(fd, 0x84) = 1;
    F(fd, 0x90) = rest; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = rest; F(fd, 0xA4) = 0.9f; F(fd, 0xB0) = 0.2f;
    U(fd, 0xB4) = meth; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xDC) = (uint32_t)ov; U(fd, 0xE8) = (uint32_t)oid;
    U(fd, 0xF4) = 12; U(fd, 0xF8) = 12; U(fd, 0x104) = 4; U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    if (!fluid) { printf("FAIL fluid\n"); return 4; }

    // per-particle "bounce": count landings followed by leaving the ground again
    static int onGround[N]; static int rebounds[N]; memset(onGround, 0, sizeof onGround); memset(rebounds, 0, sizeof rebounds);
    double rmsLate = 0; int lateN = 0; float radius = 0;
    for (int s = 1; s <= 240; s++) {
        ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es);
        for (uint32_t i = 0; i < nOut; i++) {
            uint32_t id = oid[i]; if (id >= (uint32_t)N) continue;
            float y = op[i*3+1];
            if (y < 0.08f) onGround[id] = 1;
            else if (onGround[id] && y > 0.15f) { rebounds[id]++; onGround[id] = 0; }
            if (s > 150) { double v2 = ov[i*3]*ov[i*3] + ov[i*3+1]*ov[i*3+1] + ov[i*3+2]*ov[i*3+2]; rmsLate += v2; lateN++; }
            if (s == 240) { float r = sqrtf(op[i*3]*op[i*3] + op[i*3+2]*op[i*3+2]); if (r > radius) radius = r; }
        }
    }
    int bouncers = 0, totalReb = 0; for (int i = 0; i < N; i++) { if (rebounds[i]) bouncers++; totalReb += rebounds[i]; }
    printf("rest=%.2f damp=%.2f visc=%.1f stiff=%.1f meth=%d | particles that re-bounced >15cm: %3d/%d (total %4d) | jiggle rms speed after 2.5s: %.3f m/s | final radius %.1f m\n",
           rest, damp, visc, stiff, meth, bouncers, N, totalReb, lateN ? sqrt(rmsLate / lateN) : 0, radius);
    ((Rel_t)VT(sdk, 5))(sdk, 0, scene);
    return 0;
}
