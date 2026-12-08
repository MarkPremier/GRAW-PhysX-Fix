// Probe 18 (v69): can PhysX 2.8.3 fluid debris use a COOKED STATIC TRIANGLE MESH as its
// ground (the way GRAW's own level geometry would come across), instead of the fix's
// ray-built boxes? 600 particles are thrown out from a ball 0.6 m above a road made of
// big triangles (4 m quads like level geometry) with a 15 cm kerb (vertical face) 3 m
// out along +X. Reports how far they get, how many leak below the road, how many end up
// on the kerb / piled at its foot, and how high they bounce.
// Usage: probe18 method damping restitution friction ppm speed jitter flip(1 = reversed winding) quad(m)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);
typedef bool (__cdecl *CookInit_t)(void*, void*);
typedef bool (__cdecl *CookTri_t)(const void*, void*);
class Stream { public:
    virtual void reportError(int c, const char* m, const char*, int) { printf("  [err %d] %s\n", c, m ? m : ""); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };
class MemStream { public:                 // NxStream (2.8): dtor, read x6, store x6
    std::vector<uint8_t> d; mutable size_t rp = 0;
    virtual ~MemStream() {}
    virtual uint8_t  readByte()  const { uint8_t v;  readBuffer(&v, 1); return v; }
    virtual uint16_t readWord()  const { uint16_t v; readBuffer(&v, 2); return v; }
    virtual uint32_t readDword() const { uint32_t v; readBuffer(&v, 4); return v; }
    virtual float    readFloat() const { float v;    readBuffer(&v, 4); return v; }
    virtual double   readDouble() const { double v;  readBuffer(&v, 8); return v; }
    virtual void     readBuffer(void* b, uint32_t k) const { if (rp + k <= d.size()) memcpy(b, &d[rp], k); else memset(b, 0, k); rp += k; }
    virtual MemStream& storeByte(uint8_t v)   { return storeBuffer(&v, 1); }
    virtual MemStream& storeWord(uint16_t v)  { return storeBuffer(&v, 2); }
    virtual MemStream& storeDword(uint32_t v) { return storeBuffer(&v, 4); }
    virtual MemStream& storeFloat(float v)    { return storeBuffer(&v, 4); }
    virtual MemStream& storeDouble(double v)  { return storeBuffer(&v, 8); }
    virtual MemStream& storeBuffer(const void* b, uint32_t k) { d.insert(d.end(), (const uint8_t*)b, (const uint8_t*)b + k); return *this; } };
#pragma pack(push, 4)
class ShapeDesc { public:                 // NxShapeDesc 2.8 + 12 bytes (box dims / mesh data, flags, paging)
    virtual ~ShapeDesc() {} virtual void setToDefault() {} virtual bool isValid() const { return true; } virtual uint32_t checkValid() const { return 0; }
    uint32_t type; float localPose[12]; uint32_t shapeFlags; uint16_t group, materialIndex; void* ccdSkeleton;
    float density, mass, skinWidth; void* userData; const char* name; uint32_t groupsMask[4]; uint32_t ncct; uint32_t extra[3];
    ShapeDesc(uint32_t t) {
        type = t; memset(localPose, 0, sizeof localPose); localPose[0] = localPose[4] = localPose[8] = 1.f;
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memset(extra, 0, sizeof extra); } };
#pragma pack(pop)
static void* sdk;
static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 0;     // no ground plane: the mesh only
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static void AddStatic(void* scene, ShapeDesc* s) {
    void* shapes[1] = { s }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    if (!((Create_t)VT(scene, 7))(scene, 0, ad)) printf("  [createActor FAILED]\n");
}
static std::vector<float> V; static std::vector<uint32_t> T; static int g_flip;
static float g_mx, g_my;
static uint32_t Vert(float x, float y, float z) { V.push_back(x + g_mx); V.push_back(y + g_my); V.push_back(z); return (uint32_t)V.size() / 3 - 1; }
static void Tri(uint32_t a, uint32_t b, uint32_t c) { T.push_back(a); if (g_flip) { T.push_back(c); T.push_back(b); } else { T.push_back(b); T.push_back(c); } }
// horizontal quad facing +Y
static void QuadUp(float x0, float z0, float x1, float z1, float y) {
    uint32_t a = Vert(x0, y, z0), b = Vert(x0, y, z1), c = Vert(x1, y, z1), d = Vert(x1, y, z0);
    Tri(a, b, c); Tri(a, c, d);
}
// vertical quad at x facing -X (the kerb face)
static void QuadMinusX(float x, float z0, float z1, float y0, float y1) {
    uint32_t a = Vert(x, y0, z0), b = Vert(x, y1, z0), c = Vert(x, y1, z1), d = Vert(x, y0, z1);
    Tri(a, b, c); Tri(a, c, d);
}
const int N = 600; static float ip[N*3], iv[N*3], op[N*3], ov[N*3]; static uint32_t nIn, nOut, oid[N];
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int method = argc > 1 ? atoi(argv[1]) : 2; float damp = argc > 2 ? (float)atof(argv[2]) : 0.3f;
    float rest = argc > 3 ? (float)atof(argv[3]) : 0.0f, fric = argc > 4 ? (float)atof(argv[4]) : 0.008f;
    float ppm = argc > 5 ? (float)atof(argv[5]) : 20.f;
    float speed = argc > 6 ? (float)atof(argv[6]) : 6.f, jit = argc > 7 ? (float)atof(argv[7]) : 0.2f;
    g_flip = argc > 8 ? atoi(argv[8]) : 0; float q = argc > 9 ? (float)atof(argv[9]) : 4.f;
    float kh = argc > 10 ? (float)atof(argv[10]) : 0.15f;          // kerb height (0 = flat road)
    int pkt = argc > 11 ? atoi(argv[11]) : 16;                       // packetSizeMultiplier (fd+0x5C)
    float cdm = argc > 12 ? (float)atof(argv[12]) : 0.12f;          // collisionDistanceMultiplier (fd+0x58)
    float bx = argc > 13 ? (float)atof(argv[13]) : 0.f, bz = argc > 14 ? (float)atof(argv[14]) : 0.f;   // blast offset
    float mx = argc > 15 ? (float)atof(argv[15]) : 0.f;             // mesh shifted along X (vertices)
    float half = argc > 16 ? (float)atof(argv[16]) : 20.f;          // mesh half size
    uint32_t mflags = argc > 17 ? atoi(argv[17]) : 0;               // meshFlags (1 smooth sphere, 2 double-sided)
    uint32_t paging = argc > 18 ? atoi(argv[18]) : 0;               // meshPagingMode (0 manual, 1 fallback, 2 auto)
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    HMODULE hc = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCooking.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    CookInit_t ci = (CookInit_t)GetProcAddress(hc, "NxInitCooking");
    CookTri_t ct = (CookTri_t)GetProcAddress(hc, "NxCookTriangleMesh");
    if (!sdk || !ci || !ct || !ci(NULL, &st)) { printf("setup FAILED\n"); return 1; }
    void* sc = MakeScene();
    // road y = 0 for x < 3, kerb top y = 0.15 for x >= 3, 40 x 40 m, quads of q metres (the kerb edge split exactly)
    g_mx = mx; g_my = argc > 20 ? (float)atof(argv[20]) : 0.f;      // everything (mesh + blast) raised by my
    for (float x = -half; x < half - 1e-3f; x += q) for (float z = -half; z < half - 1e-3f; z += q) {
        float x1 = x + q;
        if (x1 <= 3 || x >= 3) QuadUp(x, z, x1, z + q, x >= 3 ? kh : 0.f);
        else { QuadUp(x, z, 3, z + q, 0.f); QuadUp(3, z, x1, z + q, kh); }
    }
    if (kh > 0) for (float z = -half; z < half - 1e-3f; z += q) QuadMinusX(3, z, z + q, 0.f, kh);
    uint8_t md[0x34]; memset(md, 0, sizeof md);
    U(md, 0x00) = (uint32_t)V.size() / 3; U(md, 0x04) = (uint32_t)T.size() / 3; U(md, 0x08) = 12; U(md, 0x0C) = 12;
    U(md, 0x10) = (uint32_t)V.data(); U(md, 0x14) = (uint32_t)T.data(); U(md, 0x18) = 0;
    U(md, 0x24) = 0xff;                                      // NX_NOT_HEIGHTFIELD
    F(md, 0x30) = 0.001f;                                    // convexEdgeThreshold (default)
    MemStream ms;
    LARGE_INTEGER f0, f1, fq; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&f0);
    bool cooked = ct(md, &ms);
    void* mesh = cooked ? ((Create_t)VT(sdk, 8))(sdk, 0, &ms) : NULL;        // createTriangleMesh
    QueryPerformanceCounter(&f1);
    printf("mesh: %u verts, %u tris, cooked %d (%u bytes), createTriangleMesh %p, %.2f ms\n", (uint32_t)V.size() / 3,
           (uint32_t)T.size() / 3, cooked, (uint32_t)ms.d.size(), mesh, (f1.QuadPart - f0.QuadPart) * 1000.0 / fq.QuadPart);
    if (!mesh) return 1;
    int ground = argc > 19 ? atoi(argv[19]) : 0;       // 0 triangle mesh, 1 a convex prism per triangle, 2 one box slab
    if (ground == 1) {
        typedef bool (__cdecl *CookCvx_t)(const void*, void*);
        CookCvx_t cc = (CookCvx_t)GetProcAddress(hc, "NxCookConvexMesh");
        int made = 0;
        QueryPerformanceCounter(&f0);
        for (size_t t = 0; t + 2 < T.size(); t += 3) {
            const float* a = &V[T[t] * 3]; const float* b = &V[T[t + 1] * 3]; const float* c = &V[T[t + 2] * 3];
            float e1[3] = { b[0]-a[0], b[1]-a[1], b[2]-a[2] }, e2[3] = { c[0]-a[0], c[1]-a[1], c[2]-a[2] };
            float n[3] = { e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0] };
            float l = sqrtf(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]); if (l < 1e-9f) continue;
            n[0] /= l; n[1] /= l; n[2] /= l;
            float p[18]; const float th = 0.3f;
            for (int k = 0; k < 3; k++) { const float* s = k == 0 ? a : k == 1 ? b : c;
                p[k*3] = s[0]; p[k*3+1] = s[1]; p[k*3+2] = s[2];
                p[9+k*3] = s[0] - n[0]*th; p[9+k*3+1] = s[1] - n[1]*th; p[9+k*3+2] = s[2] - n[2]*th; }
            uint8_t cd[0x1C]; memset(cd, 0, sizeof cd); U(cd, 0) = 6; U(cd, 8) = 12; U(cd, 0x10) = (uint32_t)p; U(cd, 0x18) = 4;
            MemStream cs; void* cm = cc(cd, &cs) ? ((Create_t)VT(sdk, 18))(sdk, 0, &cs) : NULL;
            if (!cm) continue;
            ShapeDesc cv(5); *(void**)&cv.extra[0] = cm; AddStatic(sc, &cv); made++;
        }
        QueryPerformanceCounter(&f1);
        printf("ground: %d convex prisms (one per triangle, 0.3 m thick), %.2f ms to cook and add\n", made,
               (f1.QuadPart - f0.QuadPart) * 1000.0 / fq.QuadPart);
    } else if (ground == 2) {
        ShapeDesc bx(2); bx.localPose[10] = -0.5f; F(&bx.extra[0], 0) = half; F(&bx.extra[1], 0) = 0.5f; F(&bx.extra[2], 0) = half;
        AddStatic(sc, &bx); printf("ground: one box slab\n");
    }
    if (ground == 0) {
    ShapeDesc ms6(6); *(void**)&ms6.extra[0] = mesh; ms6.extra[1] = mflags; ms6.extra[2] = paging;           // NX_SHAPE_MESH, meshData@0x6C, meshFlags@0x70 = 0, paging@0x74 = 0
    AddStatic(sc, &ms6);
    }
    srand(1);
    for (int i = 0; i < N; i++) {      // ball of r 0.35 m at 0.6 m, outward dome at speed*(1 +- jit/2), like the fix
        float x, y, z; do { x = rand() / (float)RAND_MAX * 2 - 1; y = rand() / (float)RAND_MAX * 2 - 1; z = rand() / (float)RAND_MAX * 2 - 1; } while (x*x+y*y+z*z > 1);
        ip[i*3] = bx + x * 0.35f; ip[i*3+1] = g_my + 0.6f + y * 0.35f; ip[i*3+2] = bz + z * 0.35f;
        float dx = x * 1.8f, dz = z * 1.8f, dy = 0.6f + 0.9f * (0.5f + 0.5f * y), l = sqrtf(dx*dx + dy*dy + dz*dz) + 1e-4f;
        float s = speed * (1.0f - jit * 0.5f + jit * rand() / (float)RAND_MAX);
        iv[i*3] = dx / l * s; iv[i*3+1] = dy / l * s; iv[i*3+2] = dz / l * s;
    }
    nIn = N;
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = ppm; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7 * 20 / ppm; F(fd, 0x58) = cdm; U(fd, 0x5C) = pkt;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x6C) = damp; F(fd, 0x84) = 1;
    F(fd, 0x90) = rest; F(fd, 0x94) = fric; F(fd, 0xA0) = 0.0f; F(fd, 0xA4) = 0.1f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = method; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xDC) = (uint32_t)ov; U(fd, 0xE8) = (uint32_t)oid;
    U(fd, 0xF4) = 12; U(fd, 0xF8) = 12; U(fd, 0x104) = 4; U(fd, 0x13C) = 0x09;
    if (!((Create_t)VT(sc, 126))(sc, 0, fd)) { printf("fluid FAILED\n"); return 1; }
    static float bounce[N]; static int landed[N];
    printf("method %d damping %.2f restitution %.2f friction %.3f ppm %.0f speed %.1f jitter %.2f %s winding, %.1f m quads\n",
           method, damp, rest, fric, ppm, speed, jit, g_flip ? "REVERSED" : "upward", q);
    printf("   t   r50   r90  rmax |  v50   v90 | below road | on kerb  at kerb foot | bounced>5cm max\n");
    for (int f = 1; f <= 300; f++) {
        ((Sim_t)VT(sc, 140))(sc, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(sc, 142))(sc, 0, 1, 1, &es);
        for (uint32_t i = 0; i < nOut; i++) { uint32_t id = oid[i] % N; float x = op[i*3], y = (op[i*3+1] - g_my);
            float g = x >= 3 ? kh : 0.f;
            if (!landed[id] && y < g + 0.06f) landed[id] = 1;
            else if (landed[id] && y - g > bounce[id]) bounce[id] = y - g;
            static int leakShown[N], nShown;     // the first leaks: where, how fast, previous height
            static float py[N] = { 0 };
            if (y < g - 0.05f && !leakShown[id] && nShown < 12) { leakShown[id] = 1; nShown++;
                printf("  leak id %3u at t %.3f: x %.3f z %.3f y %.3f (prev y %.3f) v (%.2f %.2f %.2f)\n", id, f / 60.f,
                       x, op[i*3+2], y, py[id], ov[i*3], ov[i*3+1], ov[i*3+2]); }
            py[id] = y; }
        if (f % 30 == 0) {
            static float r[N], v[N]; int n = nOut, nb = 0, below = 0, onKerb = 0, foot = 0; float bmax = 0;
            for (int i = 0; i < n; i++) { float x = op[i*3], y = (op[i*3+1] - g_my), z = op[i*3+2];
                r[i] = sqrtf(x*x + z*z); v[i] = sqrtf(ov[i*3]*ov[i*3] + ov[i*3+1]*ov[i*3+1] + ov[i*3+2]*ov[i*3+2]);
                if (y < (x >= 3 ? kh : 0.f) - 0.05f) below++;
                if (x >= 3 && y > 0.1f) onKerb++;
                if (x > 2.7f && x < 3.f && y < 0.15f) foot++; }
            for (int i = 0; i < N; i++) { if (bounce[i] > 0.05f) nb++; if (bounce[i] > bmax) bmax = bounce[i]; }
            auto cmp = [](const void* a, const void* b) { float d = *(float*)a - *(float*)b; return d < 0 ? -1 : d > 0; };
            if (f == 300) { int hx[10] = { 0 }, hy[4] = { 0 };          // where the leaked ones went through
                for (int i = 0; i < n; i++) { float x = op[i*3], y = (op[i*3+1] - g_my); if (y < (x >= 3 ? kh : 0.f) - 0.05f) {
                    float rr = sqrtf(x*x + op[i*3+2]*op[i*3+2]); hx[rr < 10 ? (int)rr : 9]++; hy[y > -1 ? 0 : y > -10 ? 1 : y > -50 ? 2 : 3]++; } }
                printf("  leaked by distance (m 0..9+):"); for (int k = 0; k < 10; k++) printf(" %d", hx[k]);
                printf("; depth 0-1/1-10/10-50/50+ m: %d %d %d %d\n", hy[0], hy[1], hy[2], hy[3]); }
            qsort(r, n, 4, cmp); qsort(v, n, 4, cmp);
            printf("  %3.1f %5.2f %5.2f %5.2f | %4.2f %5.2f | %5d      | %5d   %5d        | %4d %.2f m\n", f / 60.0f, r[n/2], r[n*9/10], r[n-1],
                   v[n/2], v[n*9/10], below, onKerb, foot, nb, bmax);
        }
    }
    return 0;
}
