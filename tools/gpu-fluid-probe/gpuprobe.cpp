// GPU fluid probe: the card-mode debris burst on the CPU and on the GPU (NX_FF_HARDWARE),
// same emission, same ground, side by side. Headerless 2.8 ABI as in PhysXLoader.cpp
// (see the "PhysX 2.8.3 real-fluid backend" comment there).
//
// Usage: gpuprobe [cpu|gpu|both] [hand|launcher|general] [flat|kerb|mesh] [particles] [bursts]
//   profile  hand     = hand grenade lift setup (v114: lift 5.8 m/s^2, sideways 0.55)
//            launcher = launcher contact (damping 0.6, bounce 0.1, friction 0.0025)
//            general  = the general card setup (damping 0.3, bounce 0, friction 0.008)
//   ground   flat = one static box, kerb = road box + 10 cm pavement box 2 m from the blast,
//            mesh = the same kerb as a cooked triangle mesh in 0.5 m cells (like GRAW's bake)
//   particles  per burst (default 1800, GRAW's emitter); emission stays 4000/s per 1800
//   bursts     scenes stepped together, like overlapping blasts (stats are from the first)
// Env: PROBE_HZ (default 120), PROBE_CORE (a PhysXCore.dll path; default the installed v2.8.3),
//      PROBE_SDKVER (hex, default 02080300), PROBE_SECONDS (default 5)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#include <algorithm>
#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);
typedef void    (__fastcall *Rel_t)(void*, void*, void*);
typedef uint32_t (__fastcall *Add_t)(void*, void*, const void*, uint32_t);
typedef bool    (__cdecl *CookInit_t)(void*, void*);
typedef bool    (__cdecl *Cook_t)(const void*, void*);

static int g_errors = 0;
class Stream { public:
    virtual void reportError(int c, const char* m, const char*, int) { g_errors++; printf("  [err %d] %s\n", c, m ? m : ""); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };
class MemStream {                 // NxStream (2.8): dtor, read x6, store x6
public:
    std::vector<uint8_t> d; mutable size_t rp = 0;
    virtual ~MemStream() {}
    virtual uint8_t  readByte()  const { uint8_t v;  readBuffer(&v, 1); return v; }
    virtual uint16_t readWord()  const { uint16_t v; readBuffer(&v, 2); return v; }
    virtual uint32_t readDword() const { uint32_t v; readBuffer(&v, 4); return v; }
    virtual float    readFloat() const { float v;    readBuffer(&v, 4); return v; }
    virtual double   readDouble() const { double v;  readBuffer(&v, 8); return v; }
    virtual void     readBuffer(void* b, uint32_t k) const { if (rp + k <= d.size()) memcpy(b, d.data() + rp, k); else memset(b, 0, k); rp += k; }
    virtual MemStream& storeByte(uint8_t b)   { return storeBuffer(&b, 1); }
    virtual MemStream& storeWord(uint16_t w)  { return storeBuffer(&w, 2); }
    virtual MemStream& storeDword(uint32_t w) { return storeBuffer(&w, 4); }
    virtual MemStream& storeFloat(float f)    { return storeBuffer(&f, 4); }
    virtual MemStream& storeDouble(double f)  { return storeBuffer(&f, 8); }
    virtual MemStream& storeBuffer(const void* b, uint32_t k) { d.insert(d.end(), (const uint8_t*)b, (const uint8_t*)b + k); return *this; }
};
#pragma pack(push, 4)
class ShapeDesc { public:          // NxBoxShapeDesc / NxTriangleMeshShapeDesc (2.8), as Box28Desc in the shim
    virtual ~ShapeDesc() {} virtual void setToDefault() {} virtual bool isValid() const { return true; } virtual uint32_t checkValid() const { return 0; }
    uint32_t type; float localPose[12]; uint32_t shapeFlags; uint16_t group, materialIndex; void* ccdSkeleton;
    float density, mass, skinWidth; void* userData; const char* name; uint32_t groupsMask[4]; uint32_t ncct; float dims[3];
    ShapeDesc() {
        type = 2; memset(localPose, 0, sizeof localPose); localPose[0] = localPose[4] = localPose[8] = 1.f;
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memset(dims, 0, sizeof dims); } };
#pragma pack(pop)

static void* sdk;
static Cook_t cookTri;
static int HZ = 120;
static float SECONDS = 5.f;

static bool AddShape(void* scene, ShapeDesc& s) {
    void* shapes[1] = { &s }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    return ((Create_t)VT(scene, 7))(scene, 0, ad) != NULL;
}
static bool AddBox(void* scene, float cx, float cy, float cz, float hx, float hy, float hz) {
    ShapeDesc b; b.localPose[9] = cx; b.localPose[10] = cy; b.localPose[11] = cz;
    b.dims[0] = hx; b.dims[1] = hy; b.dims[2] = hz; return AddShape(scene, b);
}
static void* g_mesh;
static bool BuildMesh() {      // 40 x 40 m of 0.5 m cells, pavement 10 cm up from x = 2 m, a riser facing the blast
    std::vector<float> v; std::vector<uint32_t> ix;
    auto tri = [&](float ax, float ay, float az, float bx, float by, float bz, float cx, float cy, float cz) {
        uint32_t b = (uint32_t)v.size() / 3;
        float p[9] = { ax, ay, az, bx, by, bz, cx, cy, cz }; v.insert(v.end(), p, p + 9);
        ix.push_back(b); ix.push_back(b + 1); ix.push_back(b + 2); };
    const float c = 0.5f, kx = 2.f, kh = 0.10f;
    for (float x = -20; x < 20 - 1e-3f; x += c) for (float z = -20; z < 20 - 1e-3f; z += c) {
        float h = x >= kx - 1e-3f ? kh : 0.f;      // up = +Y; (x0,z0),(x0,z1),(x1,z0) faces +Y
        tri(x, h, z, x, h, z + c, x + c, h, z); tri(x + c, h, z, x, h, z + c, x + c, h, z + c);
    }
    for (float z = -20; z < 20 - 1e-3f; z += c) {  // riser at x = kx, facing -X
        tri(kx, 0, z, kx, 0, z + c, kx, kh, z); tri(kx, kh, z, kx, 0, z + c, kx, kh, z + c);
    }
    uint8_t desc[0x34] = {};
    U(desc, 0x00) = (uint32_t)v.size() / 3; U(desc, 0x04) = (uint32_t)ix.size() / 3;
    U(desc, 0x08) = U(desc, 0x0C) = 12; U(desc, 0x10) = (uint32_t)v.data(); U(desc, 0x14) = (uint32_t)ix.data();
    U(desc, 0x24) = 0xff; F(desc, 0x30) = 0.001f;
    MemStream st;
    if (!cookTri || !cookTri(desc, &st)) { printf("triangle cooking failed\n"); return false; }
    g_mesh = ((Create_t)VT(sdk, 8))(sdk, 0, &st);
    printf("ground mesh: %u triangles, cooked %u bytes -> %p\n", (unsigned)ix.size() / 3, (unsigned)st.d.size(), g_mesh);
    return g_mesh != NULL;
}
static int g_ground = 0;   // 0 flat, 1 kerb, 2 mesh, 3 convex slab, 4 scene ground plane
static void* g_convex; static Cook_t cookCvx;
static float GroundAt(float x) { return (g_ground == 1 || g_ground == 2) && x >= 2.f ? 0.10f : 0.f; }
static bool MakeGround(void* sc) {
    if (g_ground == 0) return AddBox(sc, 0, -0.5f, 0, 30, 0.5f, 30);
    if (g_ground == 1) return AddBox(sc, 2.f - 30, -0.5f, 0, 30, 0.5f, 30) && AddBox(sc, 2.f + 30, 0.10f - 0.5f, 0, 30, 0.5f, 30);
    if (g_ground == 4) return true;                 // the scene's own ground plane (MakeScene)
    if (g_ground == 3) { ShapeDesc c; c.type = 5; *(void**)&c.dims[0] = g_convex; return AddShape(sc, c); }
    ShapeDesc m; m.type = 6; *(void**)&m.dims[0] = g_mesh; return AddShape(sc, m);
}
static bool BuildConvex() {      // a 60 x 1 x 60 m slab, top at y = 0, cooked as a convex like the shim's prisms
    float pts[24]; int k = 0;
    for (int y = 0; y < 2; y++) for (int i = 0; i < 4; i++) { pts[k++] = i & 1 ? 30.f : -30.f; pts[k++] = y ? -1.f : 0.f; pts[k++] = i & 2 ? 30.f : -30.f; }
    uint8_t cd[0x1C] = {}; U(cd, 0x00) = 8; U(cd, 0x08) = 12; U(cd, 0x10) = (uint32_t)pts; U(cd, 0x18) = 0x4;
    MemStream st; if (!cookCvx || !cookCvx(cd, &st)) { puts("convex cooking failed"); return false; }
    g_convex = ((Create_t)VT(sdk, 18))(sdk, 0, &st); printf("ground convex -> %p%c", g_convex, 10); return g_convex != NULL;
}

struct Profile { const char* name; float damping, bounce, friction, lift, side; };
static const Profile kProfiles[] = {
    { "hand",     0.30f, 0.00f, 0.008f,  5.8f, 0.55f },
    { "launcher", 0.60f, 0.10f, 0.0025f, 0.0f, 1.00f },
    { "general",  0.30f, 0.00f, 0.008f,  0.0f, 1.00f },
};

// The card emitter as StreamOne28 runs it: axis up, angle from the axis uniform up to 1.56865 rad,
// every fleck at the cap speed, spawn box +-0.899 m across and 0..0.899 m up, sideways scaled.
static int N = 1800;
static std::vector<float> ip, iv, il;
static void MakeEmission(const Profile& p, float speed) {
    ip.resize(N * 3); iv.resize(N * 3); il.assign(N, 5.f);
    srand(1);
    auto R = []() { return rand() / (float)RAND_MAX; };
    const float ang = 1.56865f, rp = 0.898726f;
    for (int i = 0; i < N; i++) {
        float c = cosf(R() * ang), sn = sqrtf(1 - c * c), ph = 6.2831853f * R();
        float a = (R() * 2 - 1) * rp, b = (R() * 2 - 1) * rp, up = R() * rp;
        ip[i*3] = p.side * a; ip[i*3+1] = 0.02f + up; ip[i*3+2] = p.side * b;
        iv[i*3] = p.side * speed * sn * cosf(ph); iv[i*3+1] = speed * c; iv[i*3+2] = p.side * speed * sn * sinf(ph);
        il[i] = 5.f * (0.95f + 0.05f * R());
    }
}

struct Burst {
    void* scene = 0; void* fluid = 0; int emitted = 0; float acc = 0;
    uint32_t n = 0; std::vector<float> pos, vel, life; std::vector<uint32_t> id, flag; std::vector<float> normal;
};
struct Row { float t, r50, r90, r95, rmax, up95, onGround, moving, contact; uint32_t n; };

static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / HZ; U(sd, 0x30) = (8 * HZ + 59) / 60; U(sd, 0x40) = 0; U(sd, 0x44) = g_ground == 4;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static bool MakeFluid(Burst& b, const Profile& p, bool gpu, float speed) {
    b.pos.assign(N * 3, 0); b.vel.assign(N * 3, 0); b.life.assign(N, 0); b.id.assign(N, 0); b.flag.assign(N, 0); b.normal.assign(N * 3, 0);
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f;
    F(fd, 0x54) = speed / HZ * 20.f; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x6C) = p.damping; F(fd, 0x78) = p.lift; F(fd, 0x84) = 1;
    F(fd, 0x90) = p.bounce; F(fd, 0x94) = HZ == 60 ? p.friction : 1.f - powf(1.f - p.friction, 60.f / HZ);
    F(fd, 0xA0) = 0.1f; F(fd, 0xA4) = 0.1f; F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 2; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&b.n; U(fd, 0xD8) = (uint32_t)b.pos.data(); U(fd, 0xDC) = (uint32_t)b.vel.data();
    U(fd, 0xE0) = (uint32_t)b.life.data(); U(fd, 0xE8) = (uint32_t)b.id.data();
    U(fd, 0xF4) = 12; U(fd, 0xF8) = 12; U(fd, 0xFC) = 4; U(fd, 0x104) = 4;
    U(fd, 0xEC) = (uint32_t)b.flag.data(); U(fd, 0xF0) = (uint32_t)b.normal.data(); U(fd, 0x108) = 4; U(fd, 0x10C) = 12;   // contact flags + normals, as the shim reads them
    U(fd, 0x13C) = gpu ? 0x19 : 0x09;           // ENABLED|VISUALIZATION (+ HARDWARE 0x10)
    __try { b.fluid = ((Create_t)VT(b.scene, 126))(b.scene, 0, fd); } __except (EXCEPTION_EXECUTE_HANDLER) { b.fluid = 0; printf("exception in createFluid\n"); }
    if (b.fluid) {      // NxFluid vt[57] getFlag (dtor at 0), vt[20] getSimulationMethod
        typedef int (__fastcall *Flag_t)(void*, void*, uint32_t); typedef uint32_t (__fastcall *Get_t)(void*, void*);
        static int said[2];
        if (!said[gpu]++) printf("%s fluid %p: HARDWARE flag %d, simulation method %u\n", gpu ? "GPU" : "CPU", b.fluid,
                                 ((Flag_t)VT(b.fluid, 57))(b.fluid, 0, 0x10), ((Get_t)VT(b.fluid, 20))(b.fluid, 0));
    }
    return b.fluid != NULL;
}
static void Emit(Burst& b) {
    const float rate = 4000.f * N / 1800.f;
    if (b.emitted >= N) return;
    b.acc += rate / HZ; uint32_t k = (uint32_t)b.acc; if (k > (uint32_t)(N - b.emitted)) k = N - b.emitted; b.acc -= k;
    if (!k) return;
    uint8_t pd[0x40]; memset(pd, 0, sizeof pd); uint32_t nk = k;
    U(pd, 0) = (uint32_t)&nk; U(pd, 4) = (uint32_t)&ip[b.emitted*3]; U(pd, 8) = (uint32_t)&iv[b.emitted*3];
    U(pd, 0x0C) = (uint32_t)&il[b.emitted]; U(pd, 0x20) = 12; U(pd, 0x24) = 12; U(pd, 0x28) = 4;
    ((Add_t)VT(b.fluid, 5))(b.fluid, 0, pd, 0); b.emitted += k;
}
static Row Stats(const Burst& b, float t) {
    Row r = {}; r.t = t; r.n = b.n; if (!b.n) return r;
    std::vector<float> rad(b.n), up(b.n); int on = 0, mov = 0, con = 0;
    for (uint32_t i = 0; i < b.n; i++) {
        const float* p = &b.pos[i*3]; const float* v = &b.vel[i*3];
        rad[i] = sqrtf(p[0]*p[0] + p[2]*p[2]); up[i] = p[1] - GroundAt(p[0]);
        on += fabsf(up[i]) < 0.025f; con += (b.flag[i] & 1) != 0;   /* NX_FP_COLLISION_WITH_STATIC, as the shim reads it */
        mov += sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]) > 0.1f;
    }
    std::sort(rad.begin(), rad.end()); std::sort(up.begin(), up.end());
    r.r50 = rad[b.n/2]; r.r90 = rad[b.n*9/10]; r.r95 = rad[b.n*95/100]; r.rmax = rad[b.n-1]; r.up95 = up[b.n*95/100];
    r.onGround = 100.f * on / b.n; r.moving = 100.f * mov / b.n; r.contact = 100.f * con / b.n; return r;
}
static double Now() { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart / f.QuadPart; }
static double ProcCpu() { FILETIME a, b, k, u; GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
    return ((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) * 1e-7; }

struct Result { bool ok; std::vector<Row> rows; double wallMs, wallMax, cpuMs, setupMs; uint32_t peak; };
static Result Run(const Profile& p, bool gpu, int bursts, float speed) {
    Result res = {}; std::vector<Burst> bs(bursts);
    double t0 = Now();
    for (auto& b : bs) {
        b.scene = MakeScene();
        if (!b.scene || !MakeGround(b.scene)) { printf("scene/ground failed\n"); return res; }
        if (!MakeFluid(b, p, gpu, speed)) { printf("%s fluid creation FAILED (errors %d)\n", gpu ? "GPU" : "CPU", g_errors); return res; }
    }
    res.setupMs = (Now() - t0) * 1e3;
    double wall = 0, wmax = 0, c0 = ProcCpu(); int steps = (int)(SECONDS * HZ);
    for (int f = 1; f <= steps; f++) {
        for (auto& b : bs) Emit(b);
        double s = Now();
        for (auto& b : bs) ((Sim_t)VT(b.scene, 140))(b.scene, 0, 1.f / HZ);
        for (auto& b : bs) { uint32_t es = 0; ((Fetch_t)VT(b.scene, 142))(b.scene, 0, 1, 1, &es); }
        double d = Now() - s; wall += d; wmax = std::max(wmax, d);
        res.peak = std::max(res.peak, bs[0].n);
        if (f % (HZ / 2) == 0) res.rows.push_back(Stats(bs[0], f / (float)HZ));
    }
    res.cpuMs = (ProcCpu() - c0) * 1e3 / steps; res.wallMs = wall * 1e3 / steps; res.wallMax = wmax * 1e3;
    for (auto& b : bs) ((Rel_t)VT(sdk, 5))(sdk, 0, b.scene);
    res.ok = true; return res;
}
static void Print(const char* tag, const Result& r) {
    printf("\n%s: setup %.1f ms; per step wall %.3f ms (max %.2f), process CPU %.3f ms; peak live %u\n",
           tag, r.setupMs, r.wallMs, r.wallMax, r.cpuMs, r.peak);
    printf("   t     n   r50   r90   r95  rmax | up95 cm | on ground | moving | contact\n");
    for (auto& w : r.rows)
        printf("  %3.1f %5u %5.2f %5.2f %5.2f %5.2f | %6.1f  |   %5.1f%%  | %5.1f%% | %5.1f%%\n",
               w.t, w.n, w.r50, w.r90, w.r95, w.rmax, w.up95 * 100, w.onGround, w.moving, w.contact);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "both";
    const char* prof = argc > 2 ? argv[2] : "hand";
    const char* gr = argc > 3 ? argv[3] : "kerb";
    if (argc > 4) N = atoi(argv[4]); if (N < 100) N = 100;
    int bursts = argc > 5 ? atoi(argv[5]) : 1; if (bursts < 1) bursts = 1;
    if (getenv("PROBE_HZ")) HZ = atoi(getenv("PROBE_HZ")); if (HZ < 30) HZ = 120;
    if (getenv("PROBE_SECONDS")) SECONDS = (float)atof(getenv("PROBE_SECONDS"));
    g_ground = !strcmp(gr, "flat") ? 0 : !strcmp(gr, "mesh") ? 2 : !strcmp(gr, "convex") ? 3 : !strcmp(gr, "plane") ? 4 : 1;
    const Profile* p = &kProfiles[0];
    for (auto& k : kProfiles) if (!strcmp(k.name, prof)) p = &k;
    const bool wantCpu = strcmp(mode, "gpu") != 0, wantGpu = strcmp(mode, "cpu") != 0;
    const float speed = 8.64f;

    const char* core = getenv("PROBE_CORE") ? getenv("PROBE_CORE") : "C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll";
    uint32_t ver = getenv("PROBE_SDKVER") ? strtoul(getenv("PROBE_SDKVER"), NULL, 16) : 0x02080300;
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA(core);
    if (!h) { printf("cannot load %s (%lu)\n", core, GetLastError()); return 1; }
    char vbuf[64] = "?"; { DWORD z; char path[MAX_PATH]; GetModuleFileNameA(h, path, MAX_PATH);
        DWORD sz = GetFileVersionInfoSizeA(path, &z); std::vector<char> vi(sz ? sz : 1);
        VS_FIXEDFILEINFO* fi; UINT fl;
        if (sz && GetFileVersionInfoA(path, 0, sz, vi.data()) && VerQueryValueA(vi.data(), "\\", (void**)&fi, &fl))
            sprintf(vbuf, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS)); }
    printf("core %s (%s), SDK version %08X, %d steps/s, %s profile, %s ground, %d flecks x %d bursts, %.1f s\n",
           core, vbuf, ver, HZ, p->name, gr, N, bursts, SECONDS);
    // NxPhysicsSDKDesc: hwPageSize, hwPageMax, hwConvexMax, cookerThreadMask, flags, gpuHeapSize (MB), meshCacheSize (MB)
    uint32_t heap = getenv("PROBE_GPUHEAP") ? atoi(getenv("PROBE_GPUHEAP")) : 32;
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, wantGpu ? 2u /* PER_SCENE_BATCHING */ : 1u /* NO_HARDWARE */, heap, 0xffffffffu }, err = 0;
    double tSdk = Now();
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(ver, NULL, &st, sdkd, &err);
    printf("SDK creation %.1f ms (%s)%c", (Now() - tSdk) * 1e3, wantGpu ? "hardware allowed" : "NO_HARDWARE", 10);
    if (!sdk) { printf("SDK creation failed (error %u)\n", err); return 1; }
    typedef int (__fastcall *Hw_t)(void*, void*);
    printf("SDK %p getHWVersion %d getNbPPUs %d; nvcuda.dll %s, PhysXDevice.dll %s\n", sdk,
           ((Hw_t)VT(sdk, 31))(sdk, 0), ((Hw_t)VT(sdk, 32))(sdk, 0),
           GetModuleHandleA("nvcuda.dll") ? "loaded" : "not loaded", GetModuleHandleA("PhysXDevice.dll") ? "loaded" : "not loaded");
    if (g_ground == 2 || g_ground == 3) {
        char ck[MAX_PATH]; strcpy(ck, core); char* s = strrchr(ck, '/'); if (!s) s = strrchr(ck, '\\');
        HMODULE hc = 0;
        if (s) { strcpy(s + 1, "PhysXCooking.dll"); hc = LoadLibraryA(ck); }
        if (!hc) hc = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCooking.dll");
        CookInit_t ci = hc ? (CookInit_t)GetProcAddress(hc, "NxInitCooking") : NULL;
        cookTri = hc ? (Cook_t)GetProcAddress(hc, "NxCookTriangleMesh") : NULL;
        cookCvx = hc ? (Cook_t)GetProcAddress(hc, "NxCookConvexMesh") : NULL;
        if (!ci || !ci(NULL, &st) || !(g_ground == 2 ? BuildMesh() : BuildConvex())) return 1;
    }
    MakeEmission(*p, speed);
    Result rc = {}, rg = {};
    if (wantCpu) { rc = Run(*p, false, bursts, speed); if (rc.ok) Print("CPU", rc); }
    if (wantGpu) {
        rg = Run(*p, true, bursts, speed);
        printf("\nafter the GPU run: nvcuda.dll %s, PhysXDevice.dll %s, PhysX errors %d\n",
               GetModuleHandleA("nvcuda.dll") ? "loaded" : "not loaded", GetModuleHandleA("PhysXDevice.dll") ? "loaded" : "not loaded", g_errors);
        if (rg.ok) Print("GPU", rg);
    }
    if (rc.ok && rg.ok) {
        printf("\nGPU - CPU:  t    r50    r90    r95 | up95 cm | moving\n");
        for (size_t i = 0; i < rc.rows.size() && i < rg.rows.size(); i++)
            printf("          %3.1f %+6.2f %+6.2f %+6.2f | %+6.1f  | %+5.1f%%\n", rc.rows[i].t,
                   rg.rows[i].r50 - rc.rows[i].r50, rg.rows[i].r90 - rc.rows[i].r90, rg.rows[i].r95 - rc.rows[i].r95,
                   (rg.rows[i].up95 - rc.rows[i].up95) * 100, rg.rows[i].moving - rc.rows[i].moving);
    }
    return 0;
}
