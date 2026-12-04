// Probe 19 (v71): debris in a road's drainage valley. Two static boxes make a V along z
// (each side rising `slope` per metre, like GRAW's road at 126,-381); 600 particles are
// thrown out from a blast at x = bx. Prints spread, speed and how many sit in the
// valley bottom, for sliding friction (fd 0x94), static friction (fd 0x98) and damping.
// Usage: probe19 friction staticFriction damping slope bx
//                [fdOffsetHex value [settleSpeed creepSpeed [mode launchSpeed [kerbHeight [kerbDistance]]]]]
// PROBE_HZ controls steps/s. Providing kerbHeight puts a step to the right of the blast (default distance 2 m).
// Use height 0 for a coplanar control with the same seam, or 0.10 for a 10 cm kerb.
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
    BoxDesc(const float c[3], const float h[3], float ang = 0.f) {
        type = 2; memset(localPose, 0, sizeof localPose); localPose[8] = 1.f;
        localPose[0] = cosf(ang); localPose[1] = -sinf(ang); localPose[3] = sinf(ang); localPose[4] = cosf(ang);
        localPose[9] = c[0]; localPose[10] = c[1]; localPose[11] = c[2];
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memcpy(dims, h, 12); } };
#pragma pack(pop)
static void* sdk;
static int HZ = 60;   // v76: steps per second (env PROBE_HZ=120)
static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / HZ; U(sd, 0x30) = 16; U(sd, 0x44) = 0;     // no ground plane: boxes only
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static bool AddBox(void* scene, const float c[3], const float h[3], float ang) {      // static, turned about z
    BoxDesc box(c, h, ang); void* shapes[1] = { &box }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    return ((Create_t)VT(scene, 7))(scene, 0, ad) != NULL;
}
const int N = 600; static float ip[N*3], iv[N*3], op[N*3], ov[N*3]; static uint32_t nIn, nOut, oid[N];
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("PROBE_HZ")) HZ = atoi(getenv("PROBE_HZ")); if (HZ < 30) HZ = 60;
    printf("%d steps/s\n", HZ);
    float fric = argc > 1 ? (float)atof(argv[1]) : 0.008f, sfric = argc > 2 ? (float)atof(argv[2]) : 0.f;
    float damp = argc > 3 ? (float)atof(argv[3]) : 0.3f, slope = argc > 4 ? (float)atof(argv[4]) : 0.055f;
    float bx = argc > 5 ? (float)atof(argv[5]) : 0.f;
    int xo = argc > 6 ? (int)strtol(argv[6], NULL, 16) : 0; float xv = argc > 7 ? (float)atof(argv[7]) : 0.f;   // extra fd float
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    void* sc = MakeScene();
    if (!sc) return 1;
    const bool kerbTest = argc > 12;
    const float kerbHeight = kerbTest ? (float)atof(argv[12]) : 0.f;
    const float kerbDistance = argc > 13 ? (float)atof(argv[13]) : 2.f;
    const float kerbX = bx + kerbDistance;
    bool groundCreated;
    if (kerbTest) {
        slope = 0.f;
        const float halfSize[] = {20.f + 0.5f * fabsf(kerbDistance), 0.5f, 20.f};
        const float road[] = {kerbX - halfSize[0], -halfSize[1], 0.f};
        const float pavement[] = {kerbX + halfSize[0], kerbHeight - halfSize[1], 0.f};
        groundCreated = AddBox(sc, road, halfSize, 0.f) && AddBox(sc, pavement, halfSize, 0.f);
        printf("Kerb %.2f m at x=%.2f m\n", kerbHeight, kerbX);
    } else {
        const float a = atanf(slope), ca = cosf(a), sa = sinf(a), halfSize[] = {10.f, 0.5f, 20.f};
        const float left[] = {-10 * ca - 0.5f * sa, 10 * sa - 0.5f * ca, 0};
        const float right[] = {10 * ca + 0.5f * sa, 10 * sa - 0.5f * ca, 0};
        groundCreated = AddBox(sc, left, halfSize, -a) && AddBox(sc, right, halfSize, a);
    }
    if (!groundCreated) {
        fprintf(stderr, "Could not create the ground boxes\n");
        return 1;
    }
    srand(1);
    for (int i = 0; i < N; i++) {
        float x, y, z; do { x = rand() / (float)RAND_MAX * 2 - 1; y = rand() / (float)RAND_MAX * 2 - 1; z = rand() / (float)RAND_MAX * 2 - 1; } while (x*x+y*y+z*z > 1);
        ip[i*3] = bx + x * 0.35f; ip[i*3+1] = 0.6f + slope * fabsf(bx) + y * 0.35f; ip[i*3+2] = z * 0.35f;
        float dx = x * 1.8f, dz = z * 1.8f, dy = 0.6f + 0.9f * (0.5f + 0.5f * y), l = sqrtf(dx*dx + dy*dy + dz*dz) + 1e-4f;
        float s = 6.f * (0.9f + 0.2f * rand() / (float)RAND_MAX);
        iv[i*3] = dx / l * s; iv[i*3+1] = dy / l * s; iv[i*3+2] = dz / l * s;
    }
    // mode 1 (arg 10): GRAW's own emitter as the card ran it -- constant flow (4000/s for 1800,
    // scaled to N), hemisphere around up, every particle at the cap speed (arg 11), start
    // within +-0.9 m sideways and 0..0.9 m up of a point 0.15 m above the ground
    const int mode = argc > 10 ? atoi(argv[10]) : 0; const float cap = argc > 11 ? (float)atof(argv[11]) : 4.32f;
    const float rate = 4000.f * N / 1800.f;
    if (mode >= 1) for (int i = 0; i < N; i++) {       // mode 2: the angle from the axis uniform (not the solid angle)
        auto R = []() { return rand() / (float)RAND_MAX; };
        ip[i*3] = bx + (R() * 2 - 1) * 0.9f; ip[i*3+1] = 0.15f + slope * fabsf(bx) + R() * 0.9f; ip[i*3+2] = (R() * 2 - 1) * 0.9f;
        float c = mode == 2 ? cosf(R() * 1.5708f) : R(), sn = sqrtf(1 - c * c), ph = 6.2831853f * R();
        iv[i*3] = cap * sn * cosf(ph); iv[i*3+1] = cap * c; iv[i*3+2] = cap * sn * sinf(ph);
    }
    int emitted = mode >= 1 ? (int)(rate / HZ) + 1 : N;
    nIn = emitted;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x6C) = damp; F(fd, 0x84) = 1;
    F(fd, 0x90) = 0; F(fd, 0x94) = fric; F(fd, 0x98) = sfric; F(fd, 0xA0) = 0; F(fd, 0xA4) = 0.02f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 2; U(fd, 0xB8) = 3;
    if (xo) F(fd, xo) = xv;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xDC) = (uint32_t)ov; U(fd, 0xE8) = (uint32_t)oid;
    U(fd, 0xF4) = 12; U(fd, 0xF8) = 12; U(fd, 0x104) = 4; U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(sc, 126))(sc, 0, fd);
    if (!fluid) { printf("fluid FAILED\n"); return 1; }
    if (mode >= 1) printf("card emitter (%s)", mode == 2 ? "angle uniform" : "solid angle uniform"), printf(" : %.0f/s, hemisphere, all at %.2f m/s, start +-0.9 m\n", rate, cap);
    float vslow = argc > 8 ? (float)atof(argv[8]) : 0.f, vdrift = argc > 9 ? (float)atof(argv[9]) : 0.f;   // settle rule (0 = off)
    static int frz[N]; static float fp[N*3], slowT[N], vRef[N];
    printf("friction %.3f static %.3f damping %.2f slope %.3f blast x %.1f; settle below %.2f m/s, or creeping below %.2f m/s\n", fric, sfric, damp, slope, bx, vslow, vdrift);
    printf("   t   r50   r90 |  v50 | in valley (|x|<0.15)  y-slope*|x| median\n");
    for (int f = 1; f <= 5 * HZ; f++) {
        if (emitted < N) {                                            // this step's share of the stream
            static float acc = 0; acc += rate / HZ; uint32_t k = (uint32_t)acc; if (k > (uint32_t)(N - emitted)) k = N - emitted; acc -= k;
            if (k) { uint8_t pd[0x40]; memset(pd, 0, sizeof pd); uint32_t nk = k;
                U(pd, 0) = (uint32_t)&nk; U(pd, 4) = (uint32_t)&ip[emitted*3]; U(pd, 8) = (uint32_t)&iv[emitted*3]; U(pd, 0x20) = 12; U(pd, 0x24) = 12;
                typedef uint32_t (__fastcall *Add_t)(void*, void*, const void*, uint32_t);
                ((Add_t)VT(fluid, 5))(fluid, 0, pd, 0); emitted += k; }
        }
        ((Sim_t)VT(sc, 140))(sc, 0, 1.f / HZ); uint32_t es = 0; ((Fetch_t)VT(sc, 142))(sc, 0, 1, 1, &es);
        for (uint32_t i = 0; i < nOut && vslow > 0; i++) {           // the shim's settle rule; frozen ones drawn where they stopped
            uint32_t id = oid[i] % N; float* p = &op[i*3]; float* v = &ov[i*3];
            float sp = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
            if (frz[id]) { p[0] = fp[id*3]; p[1] = fp[id*3+1]; p[2] = fp[id*3+2]; v[0] = v[1] = v[2] = 0; continue; }
            if (f > HZ * 3 / 10 && fabsf(v[1]) < 0.15f && sp < vdrift) {
                if (slowT[id] == 0) vRef[id] = sp;
                slowT[id] += 1.f / HZ;
                if ((slowT[id] >= 0.1f && sp < vslow) || (slowT[id] >= 0.25f && sp >= 0.9f * vRef[id])) {
                    frz[id] = 1; memcpy(&fp[id*3], p, 12); }
                else if (slowT[id] >= 0.25f) { slowT[id] = 1e-6f; vRef[id] = sp; }
            } else slowT[id] = 0;
        }
        if (f % (HZ / 2) == 0) {
            static float r[N], v[N], dy[N]; int n = nOut, nv = 0, nmov = 0;
            int road = 0, roadMoving = 0, footStopped = 0, pavement = 0, pavementMoving = 0;
            for (int i = 0; i < n; i++) { float x = op[i*3] - bx, z = op[i*3+2]; r[i] = sqrtf(x*x + z*z);
                v[i] = sqrtf(ov[i*3]*ov[i*3] + ov[i*3+1]*ov[i*3+1] + ov[i*3+2]*ov[i*3+2]);
                const bool moving = v[i] > 0.1f;
                const bool onPavement = kerbTest && op[i*3] >= kerbX;
                const float ground = onPavement ? kerbHeight : slope * fabsf(op[i*3]);
                dy[i] = op[i*3+1] - ground;
                if (fabsf(op[i*3]) < 0.15f) nv++;
                if (moving) nmov++;
                if (kerbTest && fabsf(dy[i]) < 0.025f && fabsf(ov[i*3+1]) < 0.15f) {
                    if (onPavement) {
                        pavement++;
                        pavementMoving += moving;
                    } else {
                        road++;
                        roadMoving += moving;
                        footStopped += !moving && op[i*3] >= kerbX - 0.25f;
                    }
                }
            }
            auto cmp = [](const void* a, const void* b) { float d = *(float*)a - *(float*)b; return d < 0 ? -1 : d > 0; };
            qsort(r, n, 4, cmp); qsort(v, n, 4, cmp); qsort(dy, n, 4, cmp);
            printf("  %3.1f %5.2f %5.2f | %4.2f | %4d (%2.0f%%)  %+.3f | moving >0.1 m/s %3.0f%%\n", f / (float)HZ, r[n/2], r[n*9/10], v[n/2], nv, 100.f * nv / n, dy[n/2], 100.f * nmov / n);
            if (kerbTest) {
                printf("      ground: road %d/%d moving, foot %d stopped, pavement %d/%d moving\n",
                       roadMoving, road, footStopped, pavementMoving, pavement);
            }
        }
    }
    return 0;
}
