/* GRAW PhysX recorder -- a pass-through PhysXLoader.dll that records what the
 * physics did, frame by frame, without changing anything.
 *
 * Made for a PC with a real AGEIA PhysX card: there the recording is the ground
 * truth for GRAW's debris (every particle's position, velocity and life each
 * frame), the emitter and fluid settings the game asked for, the game's flying
 * chunks and the level geometry the game copied into the PhysX scenes.
 * It also works on top of the GRAW PhysX fix (rename the fix's DLL to
 * PhysXLoader.real.dll), which gives a recording of the fix to compare against.
 *
 * Install: in the folder with graw.exe, the game's own PhysXLoader.dll is renamed
 * PhysXLoader.dll.original (or the next DLL is called PhysXLoader.real.dll), and this
 * DLL is copied in as PhysXLoader.dll. Output: PhysXRecord-<date>-<time>.bin and
 * PhysXRecord-<date>-<time>.log next to graw.exe. Read them with analyze.py.
 *
 * File format (little endian): 32-byte file header (magic "GRAWREC1", u32 version,
 * u32 0, i64 QPC frequency, u64 0), then records: u16 type, u16 0, u32 payload size,
 * double time (s since start), payload. See analyze.py for every payload layout.
 *
 * Interface slots are the PhysX 2.3.3 ABI (fixed by the SDK headers GRAW was built
 * against), the same ones the fix uses: SDK 4 createScene; scene 26..28 actors,
 * 69 createFluid, 70 releaseFluid, 81 simulate, 83 fetchResults; fluid 1
 * createEmitter, 2 releaseEmitter, 9 setParticlesWriteData; actor 9 getGlobalPose,
 * 19/20 shapes, 26 isDynamic; shape 10 getLocalPose. Shape kinds and sizes are read
 * only when the PhysXCore is the known 2.3.3 build (vtable RVAs match); otherwise
 * the shape's vtable RVA is recorded instead. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define REC_VERSION 2   /* v2: actors re-described on address re-use; R_TRIMESH */

enum {
    R_SDK = 1, R_SCENE = 2, R_SIMULATE = 3, R_FLUID = 4, R_FLUID_REL = 5, R_EMITTER = 6,
    R_EMITTER_REL = 7, R_WRITEDATA = 8, R_PARTICLES = 9, R_ACTORS = 10, R_ACTOR_INFO = 11,
    R_FETCH = 12, R_NOTE = 13, R_TRIMESH = 14
};

/* known 2.3.3 PhysXCore (NVIDIA's legacy copy of AGEIA's build) vtable RVAs */
#define RVA_SCENE_VT   0x12B190
#define RVA_ACTOR_VT   0x1277D0
#define RVA_SPHERE_VT  0x126F08
#define RVA_BOX_VT     0x126FB0
#define RVA_CAPSULE_VT 0x127058
#define RVA_CONVEX_VT  0x127108
#define RVA_PLANE_VT   0x126E68
#define RVA_TRIMESH_VT 0x1271A8
/* NxTriangleMesh (public wrapper): [2] getCount [3] getFormat [4] getBase [5] getStride
 * (submesh 0; array 0 = triangles, NX_FORMAT_INT = 4, stride 12; array 1 = vertices,
 * NX_FORMAT_FLOAT = 1, stride 12) -- same slots as NxConvexMesh; from the disassembly of
 * the internal mesh 0x125950 (tools/physx233-re/vt233n.py). Trimesh shape [34] getTriangleMesh. */
#define RVA_TRIMESHMESH_VT 0x12B800
#define MAX_TRI_VERTS  65536
#define MAX_TRIS       131072

#define ACTIVE_MS      12000   /* record actors this long after the last createEmitter */
#define MAX_PARTICLES  8192
#define MAX_ACTORS     4096
#define MAX_VERTS      256

/* ── output ─────────────────────────────────────────────────────────── */
static CRITICAL_SECTION g_lock;
static FILE* g_bin = NULL;
static FILE* g_log = NULL;
static LARGE_INTEGER g_qpcFreq, g_qpc0;
static DWORD g_lastFlush = 0;
static char g_dir[MAX_PATH];

static double Now() {
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - g_qpc0.QuadPart) / (double)g_qpcFreq.QuadPart;
}
static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap; va_start(ap, fmt);
    EnterCriticalSection(&g_lock);
    fprintf(g_log, "[%9.3f] ", Now());
    vfprintf(g_log, fmt, ap); fputc('\n', g_log); fflush(g_log);
    LeaveCriticalSection(&g_lock);
    va_end(ap);
}
static void OpenFiles() {
    if (g_bin) return;
    SYSTEMTIME st; GetLocalTime(&st);
    char base[MAX_PATH], p[MAX_PATH];
    _snprintf(base, sizeof(base), "%sPhysXRecord-%04d%02d%02d-%02d%02d%02d", g_dir,
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    base[MAX_PATH - 8] = 0;
    _snprintf(p, sizeof(p), "%s.bin", base); g_bin = fopen(p, "wb");
    if (g_bin) {
        setvbuf(g_bin, NULL, _IOFBF, 1 << 20);
        BYTE h[32] = { 'G','R','A','W','R','E','C','1' };
        *(DWORD*)(h + 8) = REC_VERSION;
        *(LONGLONG*)(h + 16) = g_qpcFreq.QuadPart;
        fwrite(h, 1, sizeof(h), g_bin);
    }
    _snprintf(p, sizeof(p), "%s.log", base); g_log = fopen(p, "w");
}
/* one record from up to 3 parts */
static void Rec(WORD type, const void* a, DWORD na, const void* b = NULL, DWORD nb = 0,
                const void* c = NULL, DWORD nc = 0) {
    if (!g_bin) return;
    EnterCriticalSection(&g_lock);
    WORD hdr[2] = { type, 0 }; DWORD size = na + nb + nc; double t = Now();
    fwrite(hdr, 4, 1, g_bin); fwrite(&size, 4, 1, g_bin); fwrite(&t, 8, 1, g_bin);
    if (na) fwrite(a, 1, na, g_bin);
    if (nb) fwrite(b, 1, nb, g_bin);
    if (nc) fwrite(c, 1, nc, g_bin);
    DWORD now = GetTickCount();
    if (now - g_lastFlush > 1000) { fflush(g_bin); g_lastFlush = now; }
    LeaveCriticalSection(&g_lock);
}
/* copy n bytes that may not be readable; zero-fill on failure */
static void SafeCopy(void* dst, const void* src, DWORD n) {
    __try { memcpy(dst, src, n); } __except (EXCEPTION_EXECUTE_HANDLER) { memset(dst, 0, n); }
}

/* ── the next PhysXLoader ───────────────────────────────────────────── */
typedef void* (__cdecl *PFN_Create)(unsigned, void*, void*, const void*, void*);
typedef void* (__cdecl *PFN_Get)();
typedef void  (__cdecl *PFN_Rel)(void*);
static HMODULE g_next = NULL;
static PFN_Create g_nxCreate, g_npCreate;
static PFN_Get g_nxFound, g_npFound, g_nxSdk, g_npSdk, g_nxAlloc, g_npAlloc, g_nxUtil, g_npUtil;
static PFN_Rel g_nxRel, g_npRel;

static BOOL LoadNext() {
    if (g_next) return TRUE;
    const char* names[] = { "PhysXLoader.real.dll", "PhysXLoader.dll.original" };
    for (int i = 0; i < 2 && !g_next; i++) {
        char p[MAX_PATH]; _snprintf(p, sizeof(p), "%s%s", g_dir, names[i]); p[MAX_PATH - 1] = 0;
        if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) continue;
        g_next = LoadLibraryExA(p, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        Log("next loader %s: %s (error %lu)", p, g_next ? "loaded" : "FAILED", g_next ? 0 : GetLastError());
    }
    if (!g_next) { Log("ERROR: no PhysXLoader.real.dll or PhysXLoader.dll.original next to graw.exe"); return FALSE; }
#define R(v, n) v = (decltype(v))GetProcAddress(g_next, n)
    R(g_nxCreate, "NxCreatePhysicsSDK"); R(g_npCreate, "NpCreatePhysicsSDK");
    R(g_nxFound, "NxGetFoundationSDK"); R(g_npFound, "NpGetFoundationSDK");
    R(g_nxSdk, "NxGetPhysicsSDK"); R(g_npSdk, "NpGetPhysicsSDK");
    R(g_nxAlloc, "NxGetPhysicsSDKAllocator"); R(g_npAlloc, "NpGetPhysicsSDKAllocator");
    R(g_nxUtil, "NxGetUtilLib"); R(g_npUtil, "NpGetUtilLib");
    R(g_nxRel, "NxReleasePhysicsSDK"); R(g_npRel, "NpReleasePhysicsSDK");
#undef R
    return TRUE;
}

/* ── vtable patching ────────────────────────────────────────────────── */
#define VT(o, i) ((*(void***)(o))[i])

static BOOL PatchSlot(void** vt, int idx, void* hook, void** saved) {
    if (vt[idx] == hook) return FALSE;
    DWORD old;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return FALSE;
    *saved = vt[idx]; vt[idx] = hook;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return TRUE;
}
static DWORD ModBase(const void* p) {
    HMODULE m = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)p, &m);
    return (DWORD)m;
}

/* saved originals per patched vtable (scenes and fluids may come from more than one) */
typedef struct { void** vt; void* o[4]; } VtSave;
static VtSave g_sdkVt[4], g_sceneVt[8], g_fluidVt[8];
static int g_nSdkVt, g_nSceneVt, g_nFluidVt;
static VtSave* FindVt(VtSave* t, int n, void* obj) {
    void** vt = *(void***)obj;
    for (int i = 0; i < n; i++) if (t[i].vt == vt) return &t[i];
    return NULL;
}

typedef void* (__fastcall *PFN_P1)(void*, void*, const void*);
typedef void  (__fastcall *PFN_V1)(void*, void*, void*);
typedef void  (__fastcall *PFN_F1)(void*, void*, float);
typedef int   (__fastcall *PFN_Fetch)(void*, void*, unsigned, unsigned, void*);
typedef DWORD (__fastcall *PFN_U0)(void*, void*);
typedef void** (__fastcall *PFN_PP)(void*, void*);
typedef BYTE  (__fastcall *PFN_B0)(void*, void*);
typedef void* (__fastcall *PFN_Out)(void*, void*, void*);
typedef float (__fastcall *PFN_F0)(void*, void*);
typedef void* (__fastcall *PFN_P0)(void*, void*);
typedef DWORD (__fastcall *PFN_U2)(void*, void*, DWORD, DWORD);
typedef const void* (__fastcall *PFN_P2)(void*, void*, DWORD, DWORD);

/* ── state ──────────────────────────────────────────────────────────── */
typedef struct { void* fluid; void* scene; BYTE pd[0x30]; int hasPd; DWORD lastN; } FluidRec;
static FluidRec g_fl[64];
static int g_nFl;
static DWORD g_activeUntil = 0;            /* GetTickCount: record actors until then */
static DWORD g_coreBase = 0;
static int   g_coreKnown = 0;
static long  g_nParticleRecs = 0, g_nActorRecs = 0, g_nEmitters = 0, g_nFluids = 0;

static FluidRec* FindFluid(void* f) {
    for (int i = 0; i < g_nFl; i++) if (g_fl[i].fluid == f) return &g_fl[i];
    return NULL;
}

/* seen actors (static ones are described once; dynamic ones once, then poses).
 * v2: keyed by (scene, actor) and a signature (shape count + first shape pointer): GRAW
 * releases and re-creates actors all the time and the allocator hands out the same
 * addresses, so v1 (actor pointer only) never described a re-used address again and
 * recordings missed most of the geometry the game copied into the debris scenes. */
#define SEEN_N 16384
static void* g_seen[SEEN_N];
static void* g_seenScene[SEEN_N];
static DWORD g_seenSig[SEEN_N];
static float g_lastPos[SEEN_N][3];
static int SeenSlot(void* scene, void* a, DWORD sig, int* isNew) {
    DWORD h = (((DWORD)a >> 4) ^ ((DWORD)scene >> 6)) * 2654435761u;
    for (int k = 0; k < 64; k++) {
        int i = (h + k) & (SEEN_N - 1);
        if (g_seen[i] == a && g_seenScene[i] == scene) {
            if (g_seenSig[i] != sig) { g_seenSig[i] = sig; *isNew = 1; g_lastPos[i][0] = 1e30f; }
            else *isNew = 0;
            return i;
        }
        if (!g_seen[i]) { g_seen[i] = a; g_seenScene[i] = scene; g_seenSig[i] = sig; *isNew = 1; g_lastPos[i][0] = 1e30f; return i; }
    }
    *isNew = 0; return -1;
}

/* triangle meshes recorded so far (mesh pointer + counts: a re-used address with other
 * counts is recorded again) */
#define MESH_N 4096
static struct { void* m; DWORD nv, nt; } g_meshSeen[MESH_N];
static int g_nMeshSeen = 0;
static long g_nTrimeshRecs = 0;
static BYTE* g_meshBuf = NULL;
/* R_TRIMESH: mesh ptr, nVerts, nTris, triFormat (4 int / 3 short), then nVerts * 3 floats
 * (mesh-local, game units), then nTris * 3 u32 indices. */
static void RecordTriMesh(void* mm, DWORD* nvOut, DWORD* ntOut) {
    *nvOut = *ntOut = 0;
    if (!mm || !g_coreKnown || (DWORD)*(void**)mm - g_coreBase != RVA_TRIMESHMESH_VT) return;
    DWORD nv = ((PFN_U2)VT(mm, 2))(mm, NULL, 0, 1), nt = ((PFN_U2)VT(mm, 2))(mm, NULL, 0, 0);
    DWORD vf = ((PFN_U2)VT(mm, 3))(mm, NULL, 0, 1), tf = ((PFN_U2)VT(mm, 3))(mm, NULL, 0, 0);
    DWORD vs = ((PFN_U2)VT(mm, 5))(mm, NULL, 0, 1), ts = ((PFN_U2)VT(mm, 5))(mm, NULL, 0, 0);
    const BYTE* v = (const BYTE*)((PFN_P2)VT(mm, 4))(mm, NULL, 0, 1);
    const BYTE* t = (const BYTE*)((PFN_P2)VT(mm, 4))(mm, NULL, 0, 0);
    *nvOut = nv; *ntOut = nt;
    for (int i = 0; i < g_nMeshSeen; i++)
        if (g_meshSeen[i].m == mm && g_meshSeen[i].nv == nv && g_meshSeen[i].nt == nt) return;
    if (!v || !t || vf != 1 || vs < 12 || (tf != 4 && tf != 3) || ts < (tf == 4 ? 12u : 6u)) return;
    if (nv > MAX_TRI_VERTS || nt > MAX_TRIS) { Log("triangle mesh %08X too big to record: %u verts, %u tris", (DWORD)mm, nv, nt); return; }
    if (!g_meshBuf) g_meshBuf = (BYTE*)malloc(16 + MAX_TRI_VERTS * 12 + MAX_TRIS * 12);
    if (!g_meshBuf) return;
    DWORD n = 0;
    *(DWORD*)(g_meshBuf + n) = (DWORD)mm; n += 4;
    *(DWORD*)(g_meshBuf + n) = nv; n += 4;
    *(DWORD*)(g_meshBuf + n) = nt; n += 4;
    *(DWORD*)(g_meshBuf + n) = tf; n += 4;
    for (DWORD k = 0; k < nv; k++) { memcpy(g_meshBuf + n, v + k * vs, 12); n += 12; }
    for (DWORD k = 0; k < nt; k++) {
        DWORD* o = (DWORD*)(g_meshBuf + n);
        if (tf == 4) memcpy(o, t + k * ts, 12);
        else { const WORD* w = (const WORD*)(t + k * ts); o[0] = w[0]; o[1] = w[1]; o[2] = w[2]; }
        n += 12;
    }
    Rec(R_TRIMESH, g_meshBuf, n);
    g_nTrimeshRecs++;
    int slot = g_nMeshSeen < MESH_N ? g_nMeshSeen++ : (int)(g_nTrimeshRecs % MESH_N);
    g_meshSeen[slot].m = mm; g_meshSeen[slot].nv = nv; g_meshSeen[slot].nt = nt;
}

static void HookFluidVtable(void* fluid);

/* ── shapes ─────────────────────────────────────────────────────────── */
static int ShapeKind(void* s, DWORD* rva) {
    DWORD vt = (DWORD)*(void**)s; *rva = vt - ModBase((void*)vt);
    if (!g_coreKnown || vt - g_coreBase != *rva) return 0;
    switch (*rva) {
    case RVA_SPHERE_VT: return 1; case RVA_BOX_VT: return 2; case RVA_CAPSULE_VT: return 3;
    case RVA_CONVEX_VT: return 4; case RVA_PLANE_VT: return 5; case RVA_TRIMESH_VT: return 6;
    }
    return 0;
}
static void DescribeActor(void* scene, void* a, int dyn) {
    BYTE buf[16 + 48 + 4 + 16 * (4 + 4 + 48 + 12 + 4 + MAX_VERTS * 12)];
    DWORD n = 0;
    *(DWORD*)(buf + n) = (DWORD)scene; n += 4;
    *(DWORD*)(buf + n) = (DWORD)a; n += 4;
    *(DWORD*)(buf + n) = dyn; n += 4;
    float m[12] = { 0 };
    __try { ((PFN_Out)VT(a, 9))(a, NULL, m); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    memcpy(buf + n, m, 48); n += 48;
    DWORD ns = 0; void** sh = NULL;
    __try { ns = ((PFN_U0)VT(a, 19))(a, NULL); sh = ((PFN_PP)VT(a, 20))(a, NULL); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ns = 0; }
    if (!sh) ns = 0;
    if (ns > 16) ns = 16;
    *(DWORD*)(buf + n) = ns; n += 4;
    for (DWORD i = 0; i < ns; i++) {
        void* s = sh[i]; DWORD rva = 0; int kind = 0;
        float lp[12] = { 0 }, d[3] = { 0 }; DWORD nv = 0; float verts[MAX_VERTS * 3];
        __try {
            kind = ShapeKind(s, &rva);
            ((PFN_Out)VT(s, 10))(s, NULL, lp);
            if (kind == 2) ((PFN_Out)VT(s, 34))(s, NULL, d);
            else if (kind == 1) d[0] = ((PFN_F0)VT(s, 34))(s, NULL);
            else if (kind == 3) { d[0] = ((PFN_F0)VT(s, 35))(s, NULL); d[1] = ((PFN_F0)VT(s, 37))(s, NULL); }
            else if (kind == 6) {      /* v2: d = mesh pointer, vertex count, triangle count (as u32) */
                void* mm = ((PFN_P0)VT(s, 34))(s, NULL);
                DWORD cv = 0, ct = 0;
                RecordTriMesh(mm, &cv, &ct);
                ((DWORD*)d)[0] = (DWORD)mm; ((DWORD*)d)[1] = cv; ((DWORD*)d)[2] = ct;
            }
            else if (kind == 4) {
                void* mm = ((PFN_P0)VT(s, 34))(s, NULL);
                if (mm) {
                    DWORD cnt = ((PFN_U2)VT(mm, 2))(mm, NULL, 0, 1), st = ((PFN_U2)VT(mm, 5))(mm, NULL, 0, 1);
                    DWORD fmt = ((PFN_U2)VT(mm, 3))(mm, NULL, 0, 1);
                    const BYTE* v = (const BYTE*)((PFN_P2)VT(mm, 4))(mm, NULL, 0, 1);
                    if (v && fmt == 1 && st >= 12) {
                        if (cnt > MAX_VERTS) cnt = MAX_VERTS;
                        for (DWORD k = 0; k < cnt; k++) memcpy(&verts[k * 3], v + k * st, 12);
                        nv = cnt;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { nv = 0; }
        *(DWORD*)(buf + n) = rva; n += 4;
        *(DWORD*)(buf + n) = kind; n += 4;
        memcpy(buf + n, lp, 48); n += 48;
        memcpy(buf + n, d, 12); n += 12;
        *(DWORD*)(buf + n) = nv; n += 4;
        memcpy(buf + n, verts, nv * 12); n += nv * 12;
    }
    Rec(R_ACTOR_INFO, buf, n);
}

/* dynamic actors that moved since they were last recorded, and every new actor */
static BYTE g_actBuf[8 + MAX_ACTORS * 52];
static void RecordActors(void* scene) {
    DWORD na = 0; void** acts = NULL;
    __try { na = ((PFN_U0)VT(scene, 27))(scene, NULL); acts = ((PFN_PP)VT(scene, 28))(scene, NULL); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!acts) return;
    if (na > MAX_ACTORS) na = MAX_ACTORS;
    DWORD n = 8, cnt = 0;
    for (DWORD i = 0; i < na; i++) {
        void* a = NULL; int dyn = 0; DWORD sig = 0;
        __try {
            a = acts[i]; dyn = ((PFN_B0)VT(a, 26))(a, NULL) ? 1 : 0;
            DWORD ns = ((PFN_U0)VT(a, 19))(a, NULL); void** sh = ((PFN_PP)VT(a, 20))(a, NULL);
            sig = (ns << 24) ^ (ns && sh ? (DWORD)sh[0] : 0);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        int isNew = 0, si = SeenSlot(scene, a, sig, &isNew);
        if (isNew) DescribeActor(scene, a, dyn);
        if (!dyn || si < 0) continue;
        float m[12];
        __try { ((PFN_Out)VT(a, 9))(a, NULL, m); } __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        float dx = m[9] - g_lastPos[si][0], dy = m[10] - g_lastPos[si][1], dz = m[11] - g_lastPos[si][2];
        if (!isNew && dx * dx + dy * dy + dz * dz < 1e-6f) continue;     /* hasn't moved 1 mm (or cm) */
        g_lastPos[si][0] = m[9]; g_lastPos[si][1] = m[10]; g_lastPos[si][2] = m[11];
        *(DWORD*)(g_actBuf + n) = (DWORD)a; memcpy(g_actBuf + n + 4, m, 48); n += 52; cnt++;
    }
    if (!cnt) return;
    *(DWORD*)(g_actBuf + 0) = (DWORD)scene; *(DWORD*)(g_actBuf + 4) = cnt;
    Rec(R_ACTORS, g_actBuf, n);
    g_nActorRecs++;
}

/* the game's particle buffers after the step (NxParticleData 2.3.3: max@0, numPtr@4,
 * pos@8, vel@0xC, life@0x10, density@0x14, ?@0x18; strides @0x1C..0x2C) */
static BYTE g_pBuf[16 + MAX_PARTICLES * 32];
static void RecordParticles(void* scene) {
    for (int i = 0; i < g_nFl; i++) {
        FluidRec* f = &g_fl[i];
        if (f->scene != scene || !f->hasPd) continue;
        const BYTE* pd = f->pd;
        DWORD* numPtr = *(DWORD**)(pd + 4);
        BYTE* bp[4] = { *(BYTE**)(pd + 8), *(BYTE**)(pd + 0xC), *(BYTE**)(pd + 0x10), *(BYTE**)(pd + 0x14) };
        DWORD bs[4] = { *(DWORD*)(pd + 0x1C), *(DWORD*)(pd + 0x20), *(DWORD*)(pd + 0x24), *(DWORD*)(pd + 0x28) };
        const DWORD sz[4] = { 12, 12, 4, 4 };
        DWORD np = 0, mask = 0, maxp = *(DWORD*)(pd + 0);
        __try { np = numPtr ? *numPtr : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { np = 0; }
        if (maxp && np > maxp) np = maxp;
        if (np > MAX_PARTICLES) np = MAX_PARTICLES;
        if (!np && !f->lastN) continue;
        f->lastN = np;
        for (int k = 0; k < 4; k++) if (bp[k] && bs[k] >= sz[k]) mask |= 1u << k;
        DWORD n = 16;
        __try {
            for (DWORD p = 0; p < np; p++)
                for (int k = 0; k < 4; k++)
                    if (mask & (1u << k)) { memcpy(g_pBuf + n, bp[k] + p * bs[k], sz[k]); n += sz[k]; }
        } __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        *(DWORD*)(g_pBuf + 0) = (DWORD)scene; *(DWORD*)(g_pBuf + 4) = (DWORD)f->fluid;
        *(DWORD*)(g_pBuf + 8) = np; *(DWORD*)(g_pBuf + 12) = mask;
        Rec(R_PARTICLES, g_pBuf, n);
        g_nParticleRecs++;
    }
}

/* ── hooks ──────────────────────────────────────────────────────────── */
static void* __fastcall H_CreateEmitter(void* fluid, void* edx, const void* desc) {
    VtSave* s = FindVt(g_fluidVt, g_nFluidVt, fluid);
    void* em = s ? ((PFN_P1)s->o[0])(fluid, edx, desc) : NULL;
    BYTE d[0x80]; SafeCopy(d, desc, sizeof(d));
    DWORD h[2] = { (DWORD)fluid, (DWORD)em };
    Rec(R_EMITTER, h, 8, d, sizeof(d));
    g_activeUntil = GetTickCount() + ACTIVE_MS; g_nEmitters++;
    const float* pos = (const float*)(d + 0x24);
    Log("createEmitter fluid=%08X -> %08X pos=(%.2f %.2f %.2f) maxParticles=%u randomAngle=%.3f velocity=%.2f rate=%.1f lifetime=%.2f",
        (DWORD)fluid, (DWORD)em, pos[0], pos[1], pos[2], *(DWORD*)(d + 0x38), *(float*)(d + 0x54),
        *(float*)(d + 0x58), *(float*)(d + 0x5C), *(float*)(d + 0x60));
    return em;
}
static void __fastcall H_ReleaseEmitter(void* fluid, void* edx, void* em) {
    DWORD h[2] = { (DWORD)fluid, (DWORD)em };
    Rec(R_EMITTER_REL, h, 8);
    VtSave* s = FindVt(g_fluidVt, g_nFluidVt, fluid);
    if (s) ((PFN_V1)s->o[1])(fluid, edx, em);
}
static void __fastcall H_SetWriteData(void* fluid, void* edx, void* pd) {
    FluidRec* f = FindFluid(fluid);
    BYTE d[0x30]; SafeCopy(d, pd, sizeof(d));
    if (f) { memcpy(f->pd, d, sizeof(d)); f->hasPd = 1; }
    DWORD h = (DWORD)fluid;
    Rec(R_WRITEDATA, &h, 4, d, sizeof(d));
    VtSave* s = FindVt(g_fluidVt, g_nFluidVt, fluid);
    if (s) ((PFN_V1)s->o[2])(fluid, edx, pd);
}
static void HookFluidVtable(void* fluid) {
    if (!fluid || FindVt(g_fluidVt, g_nFluidVt, fluid) || g_nFluidVt >= 8) return;
    VtSave* s = &g_fluidVt[g_nFluidVt];
    s->vt = *(void***)fluid;
    PatchSlot(s->vt, 1, (void*)H_CreateEmitter, &s->o[0]);
    PatchSlot(s->vt, 2, (void*)H_ReleaseEmitter, &s->o[1]);
    PatchSlot(s->vt, 9, (void*)H_SetWriteData, &s->o[2]);
    g_nFluidVt++;
    DWORD vt = (DWORD)s->vt, mb = ModBase((void*)vt);
    Log("fluid vtable %08X (module %08X + 0x%X) hooked: createEmitter, releaseEmitter, setParticlesWriteData",
        vt, mb, vt - mb);
}

static void* __fastcall H_CreateFluid(void* scene, void* edx, const void* desc) {
    VtSave* s = FindVt(g_sceneVt, g_nSceneVt, scene);
    void* fl = s ? ((PFN_P1)s->o[0])(scene, edx, desc) : NULL;
    BYTE d[0x100]; SafeCopy(d, desc, sizeof(d));
    DWORD h[2] = { (DWORD)scene, (DWORD)fl };
    Rec(R_FLUID, h, 8, d, sizeof(d));
    g_nFluids++;
    Log("createFluid scene=%08X -> %08X maxParticles=%u externalAcceleration=(%.1f %.1f %.1f)",
        (DWORD)scene, (DWORD)fl, *(DWORD*)(d + 0xA4), *(float*)(d + 0x74), *(float*)(d + 0x78), *(float*)(d + 0x7C));
    if (fl) {
        FluidRec* f = FindFluid(fl);
        if (!f && g_nFl < 64) f = &g_fl[g_nFl++];
        else if (!f) f = &g_fl[0];
        memset(f, 0, sizeof(*f)); f->fluid = fl; f->scene = scene;
        HookFluidVtable(fl);
    }
    return fl;
}
static void __fastcall H_ReleaseFluid(void* scene, void* edx, void* fluid) {
    DWORD h[2] = { (DWORD)scene, (DWORD)fluid };
    Rec(R_FLUID_REL, h, 8);
    FluidRec* f = FindFluid(fluid);
    if (f) { *f = g_fl[--g_nFl]; }
    VtSave* s = FindVt(g_sceneVt, g_nSceneVt, scene);
    if (s) ((PFN_V1)s->o[1])(scene, edx, fluid);
}
static void __fastcall H_Simulate(void* scene, void* edx, float dt) {
    DWORD h = (DWORD)scene;
    Rec(R_SIMULATE, &h, 4, &dt, 4);
    VtSave* s = FindVt(g_sceneVt, g_nSceneVt, scene);
    if (s) ((PFN_F1)s->o[2])(scene, edx, dt);
}
static int __fastcall H_Fetch(void* scene, void* edx, unsigned type, unsigned block, void* err) {
    VtSave* s = FindVt(g_sceneVt, g_nSceneVt, scene);
    int r = s ? ((PFN_Fetch)s->o[3])(scene, edx, type, block, err) : 0;
    if (r) {
        RecordParticles(scene);
        if ((int)(g_activeUntil - GetTickCount()) > 0) RecordActors(scene);
        DWORD h = (DWORD)scene; Rec(R_FETCH, &h, 4);
    }
    static DWORD lastSum = 0; DWORD now = GetTickCount();
    if (now - lastSum > 10000) {
        lastSum = now;
        Log("so far: %ld fluids, %ld emitters, %ld particle frames, %ld actor frames, %ld triangle meshes", g_nFluids, g_nEmitters,
            g_nParticleRecs, g_nActorRecs, g_nTrimeshRecs);
    }
    return r;
}
static void HookSceneVtable(void* scene) {
    if (!scene || FindVt(g_sceneVt, g_nSceneVt, scene) || g_nSceneVt >= 8) return;
    VtSave* s = &g_sceneVt[g_nSceneVt];
    s->vt = *(void***)scene;
    DWORD vt = (DWORD)s->vt, mb = ModBase((void*)vt);
    if (!g_coreBase) {
        g_coreBase = mb; g_coreKnown = (vt - mb == RVA_SCENE_VT);
        char name[MAX_PATH] = { 0 }; GetModuleFileNameA((HMODULE)mb, name, sizeof(name));
        Log("PhysXCore: %s at %08X; %s", name, mb,
            g_coreKnown ? "the known 2.3.3 build (shape kinds and sizes recorded)"
                        : "an unknown build (shape vtable RVAs recorded instead of kinds)");
        BYTE n[MAX_PATH + 8] = { 0 }; *(DWORD*)n = mb; *(DWORD*)(n + 4) = g_coreKnown;
        memcpy(n + 8, name, strlen(name));
        Rec(R_NOTE, n, 8 + (DWORD)strlen(name));
    }
    PatchSlot(s->vt, 69, (void*)H_CreateFluid, &s->o[0]);
    PatchSlot(s->vt, 70, (void*)H_ReleaseFluid, &s->o[1]);
    PatchSlot(s->vt, 81, (void*)H_Simulate, &s->o[2]);
    PatchSlot(s->vt, 83, (void*)H_Fetch, &s->o[3]);
    g_nSceneVt++;
    Log("scene vtable %08X (module %08X + 0x%X) hooked: createFluid, releaseFluid, simulate, fetchResults",
        vt, mb, vt - mb);
}
static void* __fastcall H_CreateScene(void* sdk, void* edx, const void* desc) {
    VtSave* s = FindVt(g_sdkVt, g_nSdkVt, sdk);
    BYTE d[0x60]; SafeCopy(d, desc, sizeof(d));     /* before the call: what the game asked for */
    void* sc = s ? ((PFN_P1)s->o[0])(sdk, edx, desc) : NULL;
    DWORD h[2] = { (DWORD)sdk, (DWORD)sc };
    Rec(R_SCENE, h, 8, d, sizeof(d));
    Log("createScene simType=%u gravity=(%.2f %.2f %.2f) -> %08X", *(DWORD*)(d + 0x30),
        *(float*)(d + 0), *(float*)(d + 4), *(float*)(d + 8), (DWORD)sc);
    if (sc) HookSceneVtable(sc);
    return sc;
}
static void HookSdk(void* sdk, unsigned version) {
    if (!sdk || FindVt(g_sdkVt, g_nSdkVt, sdk) || g_nSdkVt >= 4) return;
    VtSave* s = &g_sdkVt[g_nSdkVt];
    s->vt = *(void***)sdk;
    PatchSlot(s->vt, 4, (void*)H_CreateScene, &s->o[0]);
    g_nSdkVt++;
    DWORD vt = (DWORD)s->vt, mb = ModBase((void*)vt);
    DWORD h[4] = { (DWORD)sdk, version, mb, vt - mb };
    Rec(R_SDK, h, sizeof(h));
    Log("SDK %08X version 0x%08X, vtable %08X (module %08X + 0x%X) hooked: createScene",
        (DWORD)sdk, version, vt, mb, vt - mb);
}

/* ── exports ────────────────────────────────────────────────────────── */
extern "C" {
__declspec(dllexport) void* __cdecl NxCreatePhysicsSDK(unsigned v, void* a, void* o, const void* d, void* e) {
    OpenFiles();
    if (!LoadNext()) return NULL;
    PFN_Create fn = g_nxCreate ? g_nxCreate : g_npCreate;
    void* sdk = fn ? fn(v, a, o, d, e) : NULL;
    Log("NxCreatePhysicsSDK(0x%08X) -> %08X", v, (DWORD)sdk);
    if (sdk) HookSdk(sdk, v);
    return sdk;
}
__declspec(dllexport) void* __cdecl NpCreatePhysicsSDK(unsigned v, void* a, void* o, const void* d, void* e) {
    return NxCreatePhysicsSDK(v, a, o, d, e);
}
#define FWD(name, nx, np) \
    __declspec(dllexport) void* __cdecl name() { if (!LoadNext()) return NULL; PFN_Get f = nx ? nx : np; return f ? f() : NULL; }
FWD(NxGetFoundationSDK, g_nxFound, g_npFound)
FWD(NxGetPhysicsSDK, g_nxSdk, g_npSdk)
FWD(NxGetPhysicsSDKAllocator, g_nxAlloc, g_npAlloc)
FWD(NxGetUtilLib, g_nxUtil, g_npUtil)
FWD(NpGetFoundationSDK, g_npFound, g_nxFound)
FWD(NpGetPhysicsSDK, g_npSdk, g_nxSdk)
FWD(NpGetPhysicsSDKAllocator, g_npAlloc, g_nxAlloc)
FWD(NpGetUtilLib, g_npUtil, g_nxUtil)
#undef FWD
__declspec(dllexport) void __cdecl NxReleasePhysicsSDK(void* s) {
    if (g_bin) { EnterCriticalSection(&g_lock); fflush(g_bin); LeaveCriticalSection(&g_lock); }
    PFN_Rel f = g_nxRel ? g_nxRel : g_npRel; if (f) f(s);
}
__declspec(dllexport) void __cdecl NpReleasePhysicsSDK(void* s) { NxReleasePhysicsSDK(s); }
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_lock);
        QueryPerformanceFrequency(&g_qpcFreq); QueryPerformanceCounter(&g_qpc0);
        GetModuleFileNameA(NULL, g_dir, sizeof(g_dir));
        char* s = strrchr(g_dir, '\\'); if (s) s[1] = 0; else g_dir[0] = 0;
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_bin) { fflush(g_bin); fclose(g_bin); g_bin = NULL; }
        if (g_log) { fclose(g_log); g_log = NULL; }
    }
    return TRUE;
}
