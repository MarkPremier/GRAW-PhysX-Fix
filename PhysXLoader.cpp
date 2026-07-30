/*
 * PhysXLoader.dll Shim for Ghost Recon Advanced Warfighter
 *
 *   1. Load PhysXCore.dll v2.3.3 (matching GRAW's SDK version)
 *   2. Fake PPU presence (getHWVersion -> 1)
 *   3. Redirect hardware scenes to software (simType HW -> SW)
 *   4. Stub fluids (no SW fluid solver in 2.3.x) with a lightweight CPU
 *      particle backend so explosion debris renders again.
 *   5. Land debris on the real floor via GRAW's own engine raycast.
 *   6. Guard against faults (VEH + abort handler), log to PhysXShim.log
 *
 * Build (32-bit only):
 *   cl /LD /O2 /MT PhysXLoader.cpp PhysXLoader.def /Fe:PhysXLoader.dll advapi32.lib
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <setjmp.h>
#include <math.h>

/* Master switch: 1 = simulate + render fluid debris particles,
 * 0 = stable crash-fix only (fluids stubbed inert; no particles drawn). */
#define ENABLE_PARTICLE_SIM 1

/* ── Globals ─────────────────────────────────────────────────────── */

static HMODULE       g_hPhysXCore    = NULL;
static FILE*         g_logFile       = NULL;
static PVOID         g_vehHandle     = NULL;
static DWORD         g_physxBase     = 0;
static DWORD         g_physxEnd      = 0;
static volatile LONG g_exceptionCount = 0;
static jmp_buf       g_abortJmp;
static volatile LONG g_inProtectedCall = 0;

typedef void* (__cdecl *PFN_Create)(unsigned int ver, void* alloc, void* out,
                                    const void* desc, void* err);
typedef void* (__cdecl *PFN_GetVoid)();
typedef void  (__cdecl *PFN_Release)(void* sdk);

static PFN_Create  g_NxCreate = NULL, g_NpCreate = NULL;
static PFN_GetVoid g_NxGetFoundation = NULL, g_NpGetFoundation = NULL;
static PFN_GetVoid g_NxGetSDK = NULL, g_NpGetSDK = NULL;
static PFN_GetVoid g_NxGetAllocator = NULL, g_NpGetAllocator = NULL;
static PFN_GetVoid g_NxGetUtilLib = NULL, g_NpGetUtilLib = NULL;
static PFN_Release g_NxRelease = NULL, g_NpRelease = NULL;

/* ── SDK / scene vtable constants ────────────────────────────────── */

#define VTABLE_IDX_CREATE_SCENE  4
#define VTABLE_IDX_GETHWVERSION  18
#define SCENEDESC_SIMTYPE_OFFSET 0x30

#define RVA_CREATE_FLUID    0x8D700
#define RVA_RELEASE_FLUID   0x8CC80
#define RVA_SIMULATE        0x89530
#define RVA_FETCHRESULTS    0x896B0
#define IDX_SIMULATE        81
#define IDX_FETCHRESULTS    83
#define SCENE_VTBL_SCAN_MAX 96

/* ── NxFluidDesc offsets (SDK 2.3.3, DLL-verified) ── */
#define FD_EXTERNAL_ACCEL     0x74

/* NxFluidEmitterDesc (relPose NxMat34: rot@0x00, translation@0x24) */
#define ED_ROT           0x00
#define ED_POS           0x24
#define ED_MAXPARTICLES  0x38
#define ED_RANDOMANGLE   0x54
#define ED_VELMAG        0x58
#define ED_RATE          0x5C
#define ED_LIFETIME      0x60

/* ── Tunables ────────────────────────────────────────────────────── */
#define BURST_PER_EMITTER   48
#define PARTICLE_LIFETIME   1.8f
#define INITIAL_SPEED       3.0f
#define PARTICLE_DRAG       0.2f    /* per-second air damping (lower = carry further) */
#define GROUND_FRICTION     1.5f    /* per-second horizontal damping once landed      */
#define DEFAULT_DT          (1.0f/60.0f)
#define EMIT_RATE_SCALE     4.0f
/* UNITS (RE-verified): fluid space is METERS; GRAW world is CENTIMETERS.
 * Renderer multiplies buffer positions x100; the game scales its own
 * authored velocities x0.01 into fluid space. velMag 540 = 5.4 m/s;
 * gravity is plain 9.8 m/s^2. */
#define SPEED_SCALE         0.01f   /* x desc speed -> ~5.4 m/s (half of prior throw) */
#define LIFETIME_SCALE      0.7f
#define LIFETIME_BONUS      0.0f    /* extra seconds added to every particle's life (v39: none) */
#define WORLD_GRAVITY       9.8f    /* m/s^2 along -Z (world is Z-up) */
#define HORIZONTAL_SPREAD   1.8f
#define BURST_COUNT         500     /* debris per explosion (collision applied to COLLIDE_BUDGET/frame) */

/* Per-particle world COLLISION (bounce/cascade down stairs & ledges).
 * Each moving particle sweeps an engine raycast along its path per frame;
 * on a hit it reflects off the surface normal. Budgeted per fluid per tick
 * to bound CPU cost (~COLLIDE_BUDGET rays/frame). Settled particles stop
 * casting. Set COLLIDE=0 to fall back to the cheap ballistic+floor model. */
#define ENABLE_COLLISION    1
#define COLLIDE_BUDGET      400     /* max collision raycasts per fluid per tick */
#define RESTITUTION         0.28f   /* bounce energy kept on the normal axis (v39 value) */
#define TANGENT_KEEP        0.72f   /* tangential velocity kept per bounce (friction) */
#define COLLISION_SKIN      0.03f   /* keep particles this far off the surface    */
#define SETTLE_SPEED2       0.35f   /* speed^2 below which a flat-surface hit rests */
#define FLAT_NORMAL_Z       0.80f   /* normal.z above this counts as "floor" (rest) */

/* Debris color: GRAW authors a color curve (rs+0x4C) that lightens debris
 * near end of life. We null just that curve for OUR effect -> constant color
 * (rs+0x3C) while the opacity curve (rs+0x48) still fades it. First run logs
 * the real base color; set OVERRIDE to force a specific RGB if the base is
 * bad (white/black). D3DCOLOR is 0xAARRGGBB; alpha byte is preserved. */
#define COLOR_OVERRIDE_ENABLE 1            /* base color rs+0x3C is white, so override */
#define COLOR_OVERRIDE_RGB    0x00201810   /* blackish brown (0xRRGGBB); tints the sprite */

/* ── vtable hook function-pointer types ──────────────────────────── */

typedef void* (__thiscall *PFN_VT_CreateScene)(void* thisPtr, const void* desc);
typedef unsigned int (__thiscall *PFN_VT_GetHWVersion)(void* thisPtr);
typedef void* (__thiscall *PFN_VT_CreateFluid)(void* thisPtr, const void* desc);
typedef void  (__thiscall *PFN_VT_ReleaseFluid)(void* thisPtr, void* fluid);
typedef void  (__thiscall *PFN_VT_Simulate)(void* thisPtr, float dt);
typedef int   (__thiscall *PFN_VT_FetchResults)(void* thisPtr, unsigned fetchType,
                                                unsigned block, void* errorState);

static PFN_VT_CreateScene   g_origCreateScene   = NULL;
static PFN_VT_GetHWVersion  g_origGetHWVersion  = NULL;
static PFN_VT_CreateFluid   g_origCreateFluid   = NULL;
static PFN_VT_ReleaseFluid  g_origReleaseFluid  = NULL;
static PFN_VT_Simulate      g_origSimulate      = NULL;
static PFN_VT_FetchResults  g_origFetchResults  = NULL;
static volatile LONG        g_sceneVtblPatched  = 0;

/* ── Logging ─────────────────────────────────────────────────────── */

static void ShimLog(const char* fmt, ...) {
    if (!g_logFile) return;
    va_list ap;
    va_start(ap, fmt);
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_logFile, "[%02d:%02d:%02d.%03d] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    vfprintf(g_logFile, fmt, ap);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
    va_end(ap);
}

/* ── Software fluid backend ──────────────────────────────────────── */

#define MAX_FLUIDS             24
#define MAX_EMITTERS_PER_FLUID 8
#define FLUID_VTABLE_SLOTS     128
#define EMITTER_VTABLE_SLOTS   64
#define THUNK_SIZE             8

typedef struct {
    float px, py, pz;
    float vx, vy, vz;
    float life;      /* remaining seconds */
    float maxLife;
    float groundZ;   /* emitter floor estimate (ballistic fallback) */
    int   settled;   /* came to rest on a near-flat surface */
    int   alive;
} SimParticle;

typedef struct DummyFluid DummyFluid;

typedef struct {
    DWORD*      vtable;   /* MUST be first -- emitter vtable */
    int         inUse;
    DummyFluid* owner;
    float       ox, oy, oz;   /* world spawn position */
    float       speed;
    float       life;
    float       rate;
    float       accum;
    int         emitted;      /* one-shot burst latch */
    float       floorZ;       /* real ground below blast (engine raycast) */
} DummyEmitter;

struct DummyFluid {
    DWORD*      vtable;   /* MUST be first -- fluid vtable */
    int         inUse;
    int         simEnabled;
    void*       ownerScene;
    BYTE*       bufPos;     unsigned posStride;
    BYTE*       bufVel;     unsigned velStride;
    BYTE*       bufLife;    unsigned lifeStride;
    BYTE*       bufDensity; unsigned densStride;
    BYTE*       bufId;      unsigned idStride;
    unsigned*   numOut;
    unsigned    cap;
    float       gameB;           /* effect's particle_life_time (curve time base) */
    float       gx, gy, gz;      /* gravity from desc (negligible) */
    SimParticle* parts;
    unsigned    nParts;
    DummyEmitter emitters[MAX_EMITTERS_PER_FLUID];
    int         emitterCount;
};

static DWORD  g_fluidVtable[FLUID_VTABLE_SLOTS];
static DWORD  g_emitterVtable[EMITTER_VTABLE_SLOTS];
static BYTE*  g_fluidThunks   = NULL;
static BYTE*  g_emitterThunks = NULL;
static DummyFluid g_fluids[MAX_FLUIDS];

/* Every scene the game creates. World collision is NOT in PhysX (verified),
 * so these are only tracked for validity checks / diagnostics. */
#define MAX_SCENES 32
static void*  g_scenes[MAX_SCENES];
static int    g_sceneCount = 0;
static DWORD* g_sceneVtblAddr = NULL;

static CRITICAL_SECTION g_fluidLock;
static float  g_lastDt = DEFAULT_DT;
static unsigned g_rngState = 0x1234abcd;

/* Per-slot stack-cleanup (ret N) for the real NpFluid vtable, slots 0..24. */
static const int g_fluidRetN[25] = {
    4, 4, 4, 0, 0, 4, 0, 0, 4, 4, 4, 0, 4,
    0, 4, 0, 4, 4, 4, 0, 4, 0, 4, 0, 4
};
static const int g_emitterRetN[17] = {
    4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

static float FastRand() {
    g_rngState ^= g_rngState << 13;
    g_rngState ^= g_rngState >> 17;
    g_rngState ^= g_rngState << 5;
    return (g_rngState & 0xFFFFFF) / (float)0x1000000;
}

static void WriteThunk(BYTE* t, int retN) {
    t[0] = 0x31; t[1] = 0xC0;   /* xor eax,eax */
    if (retN == 0) {
        t[2] = 0xC3;
    } else {
        t[2] = 0xC2;
        t[3] = (BYTE)(retN & 0xFF);
        t[4] = (BYTE)((retN >> 8) & 0xFF);
    }
}

static BOOL IsOurFluid(void* p) {
    for (int i = 0; i < MAX_FLUIDS; i++)
        if (p == (void*)&g_fluids[i]) return TRUE;
    return FALSE;
}

/* Is `buf` the render buffer of one of our live fluids? Used by the render
 * detour to scope the color-curve override to our debris only. */
static BOOL IsOurFluidBuffer(void* buf) {
    if (!buf) return FALSE;
    for (int i = 0; i < MAX_FLUIDS; i++)
        if (g_fluids[i].inUse && (void*)g_fluids[i].bufPos == buf) return TRUE;
    return FALSE;
}

/* forward decls for hooks installed into the fluid vtable */
static void* __fastcall Hook_CreateEmitter(void* thisPtr, void* edx, const void* desc);
static void  __fastcall Hook_ReleaseEmitter(void* thisPtr, void* edx, void* emitter);
static int   __fastcall Hook_SetParticlesWriteData(void* thisPtr, void* edx, const void* pData);

static void InitFluidBackend() {
    InitializeCriticalSection(&g_fluidLock);
    ZeroMemory(g_fluids, sizeof(g_fluids));

    g_fluidThunks = (BYTE*)VirtualAlloc(NULL, FLUID_VTABLE_SLOTS * THUNK_SIZE,
                                        MEM_COMMIT | MEM_RESERVE,
                                        PAGE_EXECUTE_READWRITE);
    for (int i = 0; i < FLUID_VTABLE_SLOTS; i++) {
        int retN = (i < 25) ? g_fluidRetN[i] : 4;
        WriteThunk(g_fluidThunks + i * THUNK_SIZE, retN);
        g_fluidVtable[i] = (DWORD)(g_fluidThunks + i * THUNK_SIZE);
    }
    g_fluidVtable[1] = (DWORD)Hook_CreateEmitter;
    g_fluidVtable[2] = (DWORD)Hook_ReleaseEmitter;
    g_fluidVtable[9] = (DWORD)Hook_SetParticlesWriteData;

    g_emitterThunks = (BYTE*)VirtualAlloc(NULL, EMITTER_VTABLE_SLOTS * THUNK_SIZE,
                                          MEM_COMMIT | MEM_RESERVE,
                                          PAGE_EXECUTE_READWRITE);
    for (int i = 0; i < EMITTER_VTABLE_SLOTS; i++) {
        int retN = (i < 17) ? g_emitterRetN[i] : 0;
        WriteThunk(g_emitterThunks + i * THUNK_SIZE, retN);
        g_emitterVtable[i] = (DWORD)(g_emitterThunks + i * THUNK_SIZE);
    }
}

static float SafeReadF(const void* p) {
    float v = 0.0f;
    __try { v = *(const float*)p; } __except(EXCEPTION_EXECUTE_HANDLER) { v = 0.0f; }
    return v;
}
static DWORD SafeReadU(const void* p) {
    DWORD v = 0;
    __try { v = *(const DWORD*)p; } __except(EXCEPTION_EXECUTE_HANDLER) { v = 0; }
    return v;
}

/* ── GRAW engine raycast (Diesel RayQuery) ───────────────────────────
 * PhysX scenes contain NO level geometry in this game (verified: all PhysX
 * raycasts miss) -- world collision lives in the game's own engine.
 * RE-verified entry points in graw.exe (used by AI/LOS, projectiles,
 * decals, and the script `raycast` binding):
 *   RVA 0x1AEA80  RayQuery::ctor(this)         -- inits 0x78-byte POD
 *   RVA 0x1B1570  RayQuery::execute(this, out) -- ret 4, returns out
 * Query obj: ray_type mask @+0x08 (~0 = "all"), from vec3 @+0x48,
 * to vec3 @+0x54, mode @+0x70 (0 = straight ray, ctor default), radius
 * @+0x20 (0 = plain ray, ctor default).
 * HitResult (0x4C bytes): hit byte @+0x00, impact vec3 @+0x34 (z @+0x3C).
 * Self-contained: no world pointer needed; returns a clean miss when no
 * level is loaded. MAIN THREAD ONLY (our fetchResults hook qualifies). */
#define GRAW_RVA_RAYQ_CTOR 0x1AEA80
#define GRAW_RVA_RAYQ_EXEC 0x1B1570

typedef void  (__fastcall *PFN_RayQCtor)(void* self, void* edx);
typedef void* (__fastcall *PFN_RayQExec)(void* self, void* edx, void* out);

static DWORD g_grawBase = 0;   /* graw.exe image base (0x400000) */

/* Cast an arbitrary segment (fx,fy,fz)->(tx,ty,tz) through the game's own
 * collision world. On hit, fills outP[3] = impact point and outN[3] =
 * surface normal (either may be NULL). Returns 1 on hit. Never throws.
 * ray_type stays at the ctor default of 1 (matches the game's own probes;
 * a ~0 mask filters out all geometry). */
static int GrawRaySeg(float fx, float fy, float fz, float tx, float ty, float tz,
                      float* outP, float* outN) {
    int ok = 0;
    if (!g_grawBase) return 0;
    __try {
        PFN_RayQCtor ctor = (PFN_RayQCtor)(g_grawBase + GRAW_RVA_RAYQ_CTOR);
        PFN_RayQExec exec = (PFN_RayQExec)(g_grawBase + GRAW_RVA_RAYQ_EXEC);

        __declspec(align(16)) BYTE q[0x78];
        ZeroMemory(q, sizeof(q));
        ctor(q, NULL);
        float* from = (float*)(q + 0x48);
        float* to   = (float*)(q + 0x54);
        from[0] = fx; from[1] = fy; from[2] = fz;
        to[0]   = tx; to[1]   = ty; to[2]   = tz;

        BYTE hit[0x4C];
        ZeroMemory(hit, sizeof(hit));
        exec(q, NULL, hit);
        if (hit[0]) {                               /* hit byte @+0x00 */
            if (outP) { outP[0] = *(float*)(hit + 0x34); outP[1] = *(float*)(hit + 0x38);
                        outP[2] = *(float*)(hit + 0x3C); }
            if (outN) { outN[0] = *(float*)(hit + 0x40); outN[1] = *(float*)(hit + 0x44);
                        outN[2] = *(float*)(hit + 0x48); }
            ok = 1;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ok = 0;
    }
    return ok;
}

/* Vertical floor probe (used for the emitter's initial estimate). */
static int GrawFindGround(float x, float y, float zTop, float zBottom, float* outZ) {
    float p[3];
    if (GrawRaySeg(x, y, zTop, x, y, zBottom, p, NULL)) { *outZ = p[2]; return 1; }
    return 0;
}

/* ── Particle render color hook (Diesel effect renderer) ─────────────
 * GRAW's particle render fn (VA 0x626CB0 = graw+0x226CB0) is __thiscall:
 * rs (render-state) in ECX, FE (effect) at [esp+4], ret 4. It has ONE
 * caller and no vtable pointer, so an inline detour is safe/unbypassable.
 * The color curve @rs+0x4C lightens debris near end of life; nulling it
 * (RE-verified: cmp [rs+0x4C],0 / je -> constant-color branch, no deref)
 * holds a constant color (rs+0x3C) while opacity (rs+0x48) still fades.
 * We save/null/restore around the call, scoped to OUR debris only, so no
 * other effect sharing rs is touched. */
#define GRAW_RVA_RENDER 0x226CB0

typedef void (__fastcall *PFN_Render)(void* rs, void* edx, void* FE);
static PFN_Render g_realRender = NULL;   /* -> trampoline (resumes at target+6) */
static int g_renderColorLogged = 0;

static void __fastcall Hook_Render(void* rs, void* edx, void* FE) {
    int ours = 0;
    DWORD* pCurve = NULL; DWORD* pRGB = NULL;
    DWORD sCurve = 0, sRGB = 0;
    __try {
        void* buf = *(void**)((char*)FE + 0x0C);   /* effect+0x0C = particle buffer */
        if (IsOurFluidBuffer(buf)) {
            ours   = 1;
            pCurve = (DWORD*)((char*)rs + 0x4C);    /* color curve ptr */
            pRGB   = (DWORD*)((char*)rs + 0x3C);    /* constant color (RGB) */
            sCurve = *pCurve; sRGB = *pRGB;
            if (!g_renderColorLogged) {
                g_renderColorLogged = 1;
                ShimLog("render: our debris base color rs+0x3C=0x%08X (curve nulled)", sRGB);
            }
            *pCurve = 0;                            /* -> constant-color branch */
#if COLOR_OVERRIDE_ENABLE
            *pRGB = (sRGB & 0xFF000000) | (COLOR_OVERRIDE_RGB & 0x00FFFFFF);
#endif
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { ours = 0; }

    g_realRender(rs, edx, FE);                       /* original render (outside SEH) */

    if (ours) {
        __try { *pRGB = sRGB; *pCurve = sCurve; }    /* restore for other effects */
        __except(EXCEPTION_EXECUTE_HANDLER) {}
    }
}

/* Inline-detour the render fn: steal its 6-byte prologue into a trampoline,
 * write a jmp to Hook_Render. Verifies the expected prologue first. */
static BOOL InstallRenderHook() {
    if (!g_grawBase) return FALSE;
    BYTE* target = (BYTE*)(g_grawBase + GRAW_RVA_RENDER);
    static const BYTE expect[6] = { 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00 };  /* sub esp,0x90 */
    for (int i = 0; i < 6; i++) {
        if (target[i] != expect[i]) {
            ShimLog("render hook: unexpected prologue at 0x%08X (%02X %02X %02X %02X %02X %02X) -- skipped",
                    (DWORD)target, target[0], target[1], target[2], target[3], target[4], target[5]);
            return FALSE;
        }
    }
    BYTE* tramp = (BYTE*)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return FALSE;
    memcpy(tramp, target, 6);
    tramp[6] = 0xE9;                                       /* jmp rel32 -> target+6 */
    *(DWORD*)(tramp + 7) = (DWORD)(target + 6) - (DWORD)(tramp + 11);
    g_realRender = (PFN_Render)tramp;

    DWORD oldProtect;
    if (!VirtualProtect(target, 6, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        ShimLog("render hook: VirtualProtect failed (%d)", GetLastError());
        g_realRender = NULL;
        return FALSE;
    }
    target[0] = 0xE9;                                      /* jmp rel32 -> Hook_Render */
    *(DWORD*)(target + 1) = (DWORD)Hook_Render - (DWORD)(target + 5);
    target[5] = 0x90;                                      /* NOP pad (6th byte) */
    VirtualProtect(target, 6, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), target, 6);
    ShimLog("render hook installed at 0x%08X (trampoline 0x%08X)", (DWORD)target, (DWORD)tramp);
    return TRUE;
}

/* Find the floor under (x,y,z). Returns `fallback` on miss; sets *hitOut. */
static float RaycastFloorZ(void* scene, float x, float y, float z,
                           float fallback, int* hitOut) {
    float fz;
    (void)scene;   /* engine query is global; PhysX scenes are irrelevant */
    if (GrawFindGround(x, y, z + 0.5f, z - 1000.0f, &fz)) {
        if (hitOut) *hitOut = 1;
        return fz;
    }
    if (hitOut) *hitOut = 0;
    return fallback;
}

/* Acquire a fluid slot. The game leaves particlesWriteData empty in the
 * desc and registers the real render buffer AFTER creation via
 * setParticlesWriteData (fluid vtable idx 9). We only read gravity here. */
static DummyFluid* AcquireFluid(const void* desc, void* scene) {
    DummyFluid* f = NULL;
    EnterCriticalSection(&g_fluidLock);
    for (int i = 0; i < MAX_FLUIDS; i++) {
        if (!g_fluids[i].inUse) { f = &g_fluids[i]; break; }
    }
    if (!f) { LeaveCriticalSection(&g_fluidLock); return NULL; }

    ZeroMemory(f, sizeof(*f));
    f->vtable = g_fluidVtable;
    f->inUse  = 1;
    f->ownerScene = scene;
    f->simEnabled = 0;

    const BYTE* d = (const BYTE*)desc;
    f->gx = SafeReadF(d + FD_EXTERNAL_ACCEL + 0);
    f->gy = SafeReadF(d + FD_EXTERNAL_ACCEL + 4);
    f->gz = SafeReadF(d + FD_EXTERNAL_ACCEL + 8);

    ShimLog("  fluid[%d] acquired (scene 0x%08X) grav=(%.2f,%.2f,%.2f) "
            "-- awaiting setParticlesWriteData",
            (int)(f - g_fluids), (DWORD)scene, f->gx, f->gy, f->gz);

    LeaveCriticalSection(&g_fluidLock);
    return f;
}

/* Grow the sim array to at least `cap`. Caller holds g_fluidLock. */
static BOOL EnsureParts(DummyFluid* f, unsigned cap) {
    if (cap == 0) return FALSE;
    if (f->parts && f->nParts >= cap) return TRUE;
    SimParticle* np = (SimParticle*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                              sizeof(SimParticle) * cap);
    if (!np) return FALSE;
    if (f->parts) {
        memcpy(np, f->parts, sizeof(SimParticle) * f->nParts);
        HeapFree(GetProcessHeap(), 0, f->parts);
    }
    f->parts  = np;
    f->nParts = cap;
    return TRUE;
}

static void ReleaseFluidState(DummyFluid* f) {
    EnterCriticalSection(&g_fluidLock);
    if (f->inUse) {
        if (f->parts) HeapFree(GetProcessHeap(), 0, f->parts);
        ZeroMemory(f, sizeof(*f));
    }
    LeaveCriticalSection(&g_fluidLock);
}

/* Spawn `count` particles at a world position with outward velocity.
 * Returns the number actually spawned. */
static int EmitBurst(DummyFluid* f, float ox, float oy, float oz,
                     float groundZ, int count, float speed, float life) {
    if (!f->simEnabled || !f->parts || count <= 0) return 0;
    if (speed <= 0.0f) speed = INITIAL_SPEED;
    if (life  <= 0.0f) life  = PARTICLE_LIFETIME;
    int spawned = 0;
    for (unsigned i = 0; i < f->nParts && spawned < count; i++) {
        if (f->parts[i].alive) continue;
        SimParticle* p = &f->parts[i];
        /* Wide, flattened dome (Z is up in GRAW). */
        float dx = (FastRand() * 2.0f - 1.0f) * HORIZONTAL_SPREAD;
        float dy = (FastRand() * 2.0f - 1.0f) * HORIZONTAL_SPREAD;
        float dz = 0.6f + FastRand() * 0.9f;   /* upward (+Z) pop */
        float len = (float)sqrt(dx*dx + dy*dy + dz*dz);
        if (len < 1e-4f) len = 1.0f;
        float s = speed * (0.5f + FastRand());
        p->px = ox; p->py = oy; p->pz = oz;
        p->vx = dx/len * s; p->vy = dy/len * s; p->vz = dz/len * s;
        p->groundZ = groundZ;   /* ballistic-fallback floor estimate */
        p->settled = 0;
        p->maxLife = life * (0.6f + 0.8f * FastRand()) + LIFETIME_BONUS;
        p->life = p->maxLife;
        p->alive = 1;
        spawned++;
    }
    return spawned;
}

/* Integrate one fluid's particles and write the render buffer. */
static void TickFluid(DummyFluid* f, float dt) {
    if (!f->simEnabled || !f->parts) {
        if (f->numOut) __try { *f->numOut = 0; } __except(EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    if (dt <= 0.0f || dt > 0.25f) dt = DEFAULT_DT;

    unsigned target = BURST_COUNT;

    /* Emission pass: ONE burst per emitter (a single debris shower, not a
     * sustained fountain). We still integrate + write every frame, so the
     * burst keeps rendering across the game's buffer growth. Latch `emitted`
     * only once particles actually spawn. */
    unsigned aliveNow = 0;
    for (unsigned i = 0; i < f->nParts; i++) if (f->parts[i].alive) aliveNow++;
    for (int e = 0; e < MAX_EMITTERS_PER_FLUID; e++) {
        DummyEmitter* em = &f->emitters[e];
        if (!em->inUse || em->emitted) continue;
        int n = (int)target - (int)aliveNow;
        if (n <= 0) continue;
        int sp = EmitBurst(f, em->ox, em->oy, em->oz, em->floorZ, n,
                           em->speed * SPEED_SCALE, em->life * LIFETIME_SCALE);
        aliveNow += sp;
        if (sp > 0) em->emitted = 1;
    }

    float damp = 1.0f - PARTICLE_DRAG * dt;
    if (damp < 0.0f) damp = 0.0f;

    unsigned live = 0;
    int rcBudget = COLLIDE_BUDGET;   /* collision raycasts allowed this tick */
    float spZ = 0, minZ = 1e30f, maxZ = -1e30f;
    float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
    __try {
        for (unsigned i = 0; i < f->nParts; i++) {
            SimParticle* p = &f->parts[i];
            if (!p->alive) continue;

            if (!p->settled) {
                /* gravity + air drag */
                p->vx += f->gx * dt; p->vy += f->gy * dt; p->vz += f->gz * dt;
                p->vz -= WORLD_GRAVITY * dt;
                p->vx *= damp; p->vy *= damp; p->vz *= damp;

                float nx = p->px + p->vx * dt;
                float ny = p->py + p->vy * dt;
                float nz = p->pz + p->vz * dt;

#if ENABLE_COLLISION
                int collided = 0;
                if (rcBudget > 0) {
                    rcBudget--;
                    float hp[3], hn[3];
                    /* sweep from current position to the intended one */
                    if (GrawRaySeg(p->px, p->py, p->pz, nx, ny, nz, hp, hn)) {
                        collided = 1;
                        /* normalize the surface normal */
                        float nl = (float)sqrt(hn[0]*hn[0] + hn[1]*hn[1] + hn[2]*hn[2]);
                        if (nl < 1e-4f) { hn[0]=0; hn[1]=0; hn[2]=1; nl=1; }
                        hn[0]/=nl; hn[1]/=nl; hn[2]/=nl;
                        /* rest just above the surface */
                        p->px = hp[0] + hn[0]*COLLISION_SKIN;
                        p->py = hp[1] + hn[1]*COLLISION_SKIN;
                        p->pz = hp[2] + hn[2]*COLLISION_SKIN;
                        /* reflect: kill/reverse normal component, damp tangential */
                        float vn = p->vx*hn[0] + p->vy*hn[1] + p->vz*hn[2];
                        if (vn < 0.0f) {
                            float tvx = p->vx - vn*hn[0];
                            float tvy = p->vy - vn*hn[1];
                            float tvz = p->vz - vn*hn[2];
                            p->vx = tvx*TANGENT_KEEP - RESTITUTION*vn*hn[0];
                            p->vy = tvy*TANGENT_KEEP - RESTITUTION*vn*hn[1];
                            p->vz = tvz*TANGENT_KEEP - RESTITUTION*vn*hn[2];
                        }
                        /* rest only on near-flat ground at low speed; on slopes
                         * and edges it keeps moving so it cascades down steps */
                        float sp2 = p->vx*p->vx + p->vy*p->vy + p->vz*p->vz;
                        if (hn[2] > FLAT_NORMAL_Z && sp2 < SETTLE_SPEED2) {
                            p->vx = p->vy = p->vz = 0.0f;
                            p->settled = 1;
                        }
                    }
                }
                if (!collided) {
                    p->px = nx; p->py = ny; p->pz = nz;
                    /* cheap fallback for particles that didn't get a ray this
                     * frame: don't let them sink past the blast's floor est. */
                    if (p->pz <= p->groundZ) {
                        p->pz = p->groundZ; p->vz = 0.0f;
                        float gf = 1.0f - GROUND_FRICTION * dt;
                        if (gf < 0.0f) gf = 0.0f;
                        p->vx *= gf; p->vy *= gf;
                    }
                }
#else
                p->px = nx; p->py = ny; p->pz = nz;
                if (p->pz <= p->groundZ) {
                    p->pz = p->groundZ; p->vz = 0.0f;
                    float gf = 1.0f - GROUND_FRICTION * dt;
                    if (gf < 0.0f) gf = 0.0f;
                    p->vx *= gf; p->vy *= gf;
                }
#endif
            }

            p->life -= dt;
            if (p->life <= 0.0f) { p->alive = 0; continue; }

            if (live < f->cap) {   /* clamp writes to the game's CURRENT buffer */
                BYTE* dst = f->bufPos + (size_t)live * f->posStride;
                ((float*)dst)[0] = p->px;
                ((float*)dst)[1] = p->py;
                ((float*)dst)[2] = p->pz;
                spZ = p->groundZ;
                if (p->pz < minZ) minZ = p->pz;
                if (p->pz > maxZ) maxZ = p->pz;
                if (p->px < minX) minX = p->px;
                if (p->px > maxX) maxX = p->px;
                if (p->py < minY) minY = p->py;
                if (p->py > maxY) maxY = p->py;
                if (f->bufVel && f->velStride >= 12) {
                    BYTE* v = f->bufVel + (size_t)live * f->velStride;
                    ((float*)v)[0] = p->vx;
                    ((float*)v)[1] = p->vy;
                    ((float*)v)[2] = p->vz;
                }
                if (f->bufLife && f->lifeStride >= 4) {
                    /* GRAW wants ELAPSED AGE scaled to B: t=(B-age)/B drives
                     * the size/opacity curves. Map progress onto [0, B]. */
                    float frac = (p->maxLife > 0.0f) ? (1.0f - p->life / p->maxLife) : 1.0f;
                    if (frac < 0.0f) frac = 0.0f; else if (frac > 1.0f) frac = 1.0f;
                    *(float*)(f->bufLife + (size_t)live * f->lifeStride) = f->gameB * frac;
                }
                if (f->bufDensity && f->densStride >= 4) {
                    *(float*)(f->bufDensity + (size_t)live * f->densStride) = 1.0f;
                }
                if (f->bufId && f->idStride >= 4) {
                    *(unsigned*)(f->bufId + (size_t)live * f->idStride) = i;
                }
                live++;
            }
        }
        if (f->numOut) *f->numOut = live;
        {
            static int diagN = 0;
            if (live > 0 && diagN < 12) {
                diagN++;
                ShimLog("  write live=%u origin=(%.1f,%.1f,%.1f) "
                        "Xspan=%.1f Yspan=%.1f Zspan=%.1f",
                        live, (minX+maxX)*0.5f, (minY+maxY)*0.5f, spZ,
                        maxX-minX, maxY-minY, maxZ-minZ);
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  TickFluid: exception writing buffer -> disabling this fluid");
        f->simEnabled = 0;
        if (f->numOut) __try { *f->numOut = 0; } __except(EXCEPTION_EXECUTE_HANDLER) {}
    }
    (void)live;
}

static void TickFluidsForScene(void* scene, float dt) {
    EnterCriticalSection(&g_fluidLock);
    for (int i = 0; i < MAX_FLUIDS; i++)
        if (g_fluids[i].inUse && g_fluids[i].ownerScene == scene)
            TickFluid(&g_fluids[i], dt);
    LeaveCriticalSection(&g_fluidLock);
}

/* ── Abort guard ─────────────────────────────────────────────────── */

static void AbortHandler(int sig) {
    (void)sig;
    if (g_inProtectedCall) {
        ShimLog("CAUGHT SIGABRT inside PhysX call");
        longjmp(g_abortJmp, 1);
    }
}

static void InstallAbortGuard() {
    signal(SIGABRT, AbortHandler);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}

/* ── Crash diagnostics + VEH ─────────────────────────────────────── */

static void DescribeAddress(DWORD addr, char* buf, size_t bufSize) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) && mbi.AllocationBase) {
        char modName[MAX_PATH] = {0};
        if (GetModuleFileNameA((HMODULE)mbi.AllocationBase, modName, sizeof(modName))) {
            const char* base = strrchr(modName, '\\');
            base = base ? base + 1 : modName;
            _snprintf(buf, bufSize, "%s+0x%X", base, addr - (DWORD)mbi.AllocationBase);
            return;
        }
    }
    _snprintf(buf, bufSize, "0x%08X (unknown module)", addr);
}

static LONG CALLBACK PhysXVEH(PEXCEPTION_POINTERS ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD eip  = (DWORD)(ep->ContextRecord->Eip);

    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_FLT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_FLT_INVALID_OPERATION)
        return EXCEPTION_CONTINUE_SEARCH;

    if (eip < g_physxBase || eip >= g_physxEnd) {
        char where[MAX_PATH + 32];
        DescribeAddress(eip, where, sizeof(where));
        ShimLog("FAULT (not recovered) 0x%08X at %s", code, where);
        if (code == EXCEPTION_ACCESS_VIOLATION &&
            ep->ExceptionRecord->NumberParameters >= 2) {
            ShimLog("  AV %s 0x%08X",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (DWORD)ep->ExceptionRecord->ExceptionInformation[1]);
        }
        ShimLog("  EAX=%08X EBX=%08X ECX=%08X EDX=%08X ESI=%08X EDI=%08X EBP=%08X ESP=%08X",
                ep->ContextRecord->Eax, ep->ContextRecord->Ebx,
                ep->ContextRecord->Ecx, ep->ContextRecord->Edx,
                ep->ContextRecord->Esi, ep->ContextRecord->Edi,
                ep->ContextRecord->Ebp, ep->ContextRecord->Esp);
        __try {
            DWORD* sp = (DWORD*)(ep->ContextRecord->Esp);
            int found = 0;
            for (int i = 0; i < 256 && found < 12; i++) {
                DWORD v = sp[i];
                MEMORY_BASIC_INFORMATION mbi;
                if (v > 0x10000 && VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) &&
                    (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                                    PAGE_EXECUTE_READWRITE))) {
                    char frame[MAX_PATH + 32];
                    DescribeAddress(v, frame, sizeof(frame));
                    ShimLog("  stack[%3d]: %s", i, frame);
                    found++;
                }
            }
        } __except(EXCEPTION_EXECUTE_HANDLER) {}
        return EXCEPTION_CONTINUE_SEARCH;
    }

    LONG n = InterlockedIncrement(&g_exceptionCount);
    ShimLog("VEH caught 0x%08X at PhysXCore+0x%X [#%d]", code, eip - g_physxBase, (int)n);
    ep->ContextRecord->Eax = 0;
    __try {
        DWORD* esp = (DWORD*)(ep->ContextRecord->Esp);
        DWORD retAddr = *esp;
        ep->ContextRecord->Eip = retAddr;
        ep->ContextRecord->Esp += 4;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* ── SDK vtable hooks ────────────────────────────────────────────── */

static unsigned int __fastcall Hook_GetHWVersion(void* thisPtr, void* edx) {
    (void)thisPtr; (void)edx;
    return 1;   /* fake ATHENA PPU present */
}

/* ── Fluid vtable hooks ──────────────────────────────────────────── */

/* NxParticleData offsets (the struct the game passes to setParticlesWriteData). */
#define PD_MAXPARTICLES 0x00
#define PD_NUMPTR       0x04
#define PD_BUFPOS       0x08
#define PD_BUFVEL       0x0C
#define PD_BUFLIFE      0x10
#define PD_BUFDENSITY   0x14
#define PD_BUFID        0x18
#define PD_POSSTRIDE    0x1C
#define PD_VELSTRIDE    0x20
#define PD_LIFESTRIDE   0x24
#define PD_DENSTRIDE    0x28
#define PD_IDSTRIDE     0x2C

static int __fastcall Hook_SetParticlesWriteData(void* thisPtr, void* edx, const void* pData) {
    (void)edx;
    DummyFluid* f = (DummyFluid*)thisPtr;
    if (!f || !IsOurFluid(f) || !pData) return 1;

    const BYTE* d = (const BYTE*)pData;
    EnterCriticalSection(&g_fluidLock);
    f->bufPos     = (BYTE*)SafeReadU(d + PD_BUFPOS);
    f->bufVel     = (BYTE*)SafeReadU(d + PD_BUFVEL);
    f->bufLife    = (BYTE*)SafeReadU(d + PD_BUFLIFE);
    f->bufDensity = (BYTE*)SafeReadU(d + PD_BUFDENSITY);
    f->bufId      = (BYTE*)SafeReadU(d + PD_BUFID);
    f->numOut     = (unsigned*)SafeReadU(d + PD_NUMPTR);
    f->cap        = SafeReadU(d + PD_MAXPARTICLES);
    f->posStride  = SafeReadU(d + PD_POSSTRIDE);
    f->velStride  = SafeReadU(d + PD_VELSTRIDE);
    f->lifeStride = SafeReadU(d + PD_LIFESTRIDE);
    f->densStride = SafeReadU(d + PD_DENSTRIDE);
    f->idStride   = SafeReadU(d + PD_IDSTRIDE);
    ShimLog("  buffers: pos=0x%08X vel=0x%08X life=0x%08X dens=0x%08X id=0x%08X",
            (DWORD)f->bufPos, (DWORD)f->bufVel, (DWORD)f->bufLife,
            (DWORD)f->bufDensity, (DWORD)f->bufId);

    /* Recover the effect's particle_life_time B (curve time base):
     * numParticlesPtr == effect+0x08, so effect = numOut - 8, and
     * B = *(float*)(*(u32*)(effect+0x18)). */
    f->gameB = 0.0f;
    if (f->numOut) {
        BYTE* effect = (BYTE*)f->numOut - 0x08;
        DWORD descPtr = SafeReadU(effect + 0x18);
        if (descPtr) f->gameB = SafeReadF((const void*)descPtr);
    }
    if (f->gameB <= 0.01f || f->gameB > 1000.0f) f->gameB = 2.0f;

    int ok = 1;
    if (!f->bufPos || !f->numOut || f->cap == 0 || f->cap > 1000000 ||
        f->posStride < 12 || f->posStride > 4096) {
        ok = 0;
    }
    if (ok) {
        unsigned simCap = f->cap > BURST_COUNT ? f->cap : BURST_COUNT;
        ok = EnsureParts(f, simCap);
    }
#if ENABLE_PARTICLE_SIM
    f->simEnabled = ok ? 1 : 0;
#else
    f->simEnabled = 0;   /* stable mode: fluid stays inert, nothing drawn */
    (void)ok;
#endif
    LeaveCriticalSection(&g_fluidLock);

    ShimLog("  curve time base B=%.3f (effect particle_life_time)", f->gameB);
    ShimLog("setParticlesWriteData fluid[%d]: bufPos=0x%08X stride=%u cap=%u "
            "numPtr=0x%08X sim=%s",
            (int)(f - g_fluids), (DWORD)f->bufPos, f->posStride, f->cap,
            (DWORD)f->numOut, f->simEnabled ? "ON" : "OFF");
    return 1;
}

static void* __fastcall Hook_CreateEmitter(void* thisPtr, void* edx, const void* desc) {
    (void)edx;
    DummyFluid* f = (DummyFluid*)thisPtr;
    if (!f || !IsOurFluid(f)) return NULL;

    float ox = 0, oy = 0, oz = 0, speed = 0, life = 0, rate = 0;
    if (desc) {
        const BYTE* d = (const BYTE*)desc;
        ox    = SafeReadF(d + ED_POS + 0);
        oy    = SafeReadF(d + ED_POS + 4);
        oz    = SafeReadF(d + ED_POS + 8);
        speed = SafeReadF(d + ED_VELMAG);
        life  = SafeReadF(d + ED_LIFETIME);
        rate  = SafeReadF(d + ED_RATE);
    }

    DummyEmitter* e = NULL;
    EnterCriticalSection(&g_fluidLock);
    for (int i = 0; i < MAX_EMITTERS_PER_FLUID; i++) {
        if (!f->emitters[i].inUse) { e = &f->emitters[i]; break; }
    }
    if (e) {
        e->vtable = g_emitterVtable;
        e->inUse  = 1;
        e->owner  = f;
        e->ox = ox; e->oy = oy; e->oz = oz;
        e->speed = speed; e->life = life; e->rate = rate;
        e->accum   = 0.0f;
        e->emitted = 0;
        /* Find the real floor under the blast so debris falls to the ground
         * (past ledges etc.), not to the explosion's own height. */
        {
            int hit = 0;
            e->floorZ = RaycastFloorZ(f->ownerScene, ox, oy, oz, oz, &hit);
            ShimLog("  floor raycast @(%.1f,%.1f,%.1f): %s z=%.2f",
                    ox, oy, oz, hit ? "HIT" : "MISS", e->floorZ);
        }
        f->emitterCount++;
    }
    LeaveCriticalSection(&g_fluidLock);

    ShimLog("createEmitter @ (%.1f,%.1f,%.1f) rate=%.1f speed=%.1f life=%.2f floorZ=%.2f -> 0x%08X",
            ox, oy, oz, rate, speed, life, e ? e->floorZ : 0.0f, (DWORD)e);
    return e;
}

static void __fastcall Hook_ReleaseEmitter(void* thisPtr, void* edx, void* emitter) {
    (void)edx;
    DummyFluid* f = (DummyFluid*)thisPtr;
    if (!f || !IsOurFluid(f) || !emitter) return;
    EnterCriticalSection(&g_fluidLock);
    for (int i = 0; i < MAX_EMITTERS_PER_FLUID; i++) {
        if (&f->emitters[i] == emitter && f->emitters[i].inUse) {
            f->emitters[i].inUse = 0;
            f->emitterCount--;
            break;
        }
    }
    LeaveCriticalSection(&g_fluidLock);
}

/* ── Scene vtable hooks ──────────────────────────────────────────── */

static void* __fastcall Hook_CreateFluid(void* thisPtr, void* edx, const void* desc) {
    (void)edx;
    ShimLog("createFluid() hooked (scene 0x%08X)", (DWORD)thisPtr);
    DummyFluid* f = AcquireFluid(desc, thisPtr);
    if (!f) {
        ShimLog("  no free fluid slot -- returning inert dummy (fluid[0] shared)");
        return &g_fluids[0];
    }
    return f;
}

static void __fastcall Hook_ReleaseFluid(void* thisPtr, void* edx, void* fluid) {
    (void)edx;
    if (IsOurFluid(fluid)) {
        ShimLog("releaseFluid(dummy[%d])", (int)((DummyFluid*)fluid - g_fluids));
        ReleaseFluidState((DummyFluid*)fluid);
        return;
    }
    if (g_origReleaseFluid) {
        __try { g_origReleaseFluid(thisPtr, fluid); }
        __except(EXCEPTION_EXECUTE_HANDLER) {}
    }
}

static void __fastcall Hook_Simulate(void* thisPtr, void* edx, float dt) {
    (void)edx;
    g_lastDt = dt;
    if (g_origSimulate) g_origSimulate(thisPtr, dt);
}

static int __fastcall Hook_FetchResults(void* thisPtr, void* edx,
                                        unsigned fetchType, unsigned block,
                                        void* errorState) {
    (void)edx;
    int r = 1;
    if (g_origFetchResults)
        r = g_origFetchResults(thisPtr, fetchType, block, errorState);
    TickFluidsForScene(thisPtr, g_lastDt);
    return r;
}

static void* __fastcall Hook_CreateScene(void* thisPtr, void* edx, const void* desc);

/* ── Vtable patching ─────────────────────────────────────────────── */

static int FindVtableSlot(DWORD* vt, DWORD target) {
    if (!target) return -1;
    for (int i = 0; i < SCENE_VTBL_SCAN_MAX; i++) {
        __try { if (vt[i] == target) return i; }
        __except(EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    return -1;
}

static void PatchSceneVtable(void* scene) {
    if (!scene) return;
    if (InterlockedExchange(&g_sceneVtblPatched, 1)) return;

    DWORD* vt = *(DWORD**)scene;
    g_sceneVtblAddr = vt;

    int createIdx  = FindVtableSlot(vt, g_physxBase + RVA_CREATE_FLUID);
    int releaseIdx = FindVtableSlot(vt, g_physxBase + RVA_RELEASE_FLUID);
    int simIdx     = RVA_SIMULATE     ? FindVtableSlot(vt, g_physxBase + RVA_SIMULATE)
                                      : IDX_SIMULATE;
    int fetchIdx   = RVA_FETCHRESULTS ? FindVtableSlot(vt, g_physxBase + RVA_FETCHRESULTS)
                                      : IDX_FETCHRESULTS;

    ShimLog("Scene vtable 0x%08X: createFluid@%d releaseFluid@%d simulate@%d fetchResults@%d",
            (DWORD)vt, createIdx, releaseIdx, simIdx, fetchIdx);

    if (createIdx < 0) {
        ShimLog("  ERROR: createFluid not found -- fluids not stubbed");
        g_sceneVtblPatched = 0;
        return;
    }

    g_origCreateFluid = (PFN_VT_CreateFluid)vt[createIdx];
    if (releaseIdx >= 0) g_origReleaseFluid = (PFN_VT_ReleaseFluid)vt[releaseIdx];
    if (simIdx   >= 0)   g_origSimulate     = (PFN_VT_Simulate)vt[simIdx];
    if (fetchIdx >= 0)   g_origFetchResults = (PFN_VT_FetchResults)vt[fetchIdx];

    DWORD oldProtect;
    DWORD size = SCENE_VTBL_SCAN_MAX * sizeof(DWORD);
    if (!VirtualProtect(vt, size, PAGE_READWRITE, &oldProtect)) {
        ShimLog("  ERROR: VirtualProtect(scene vtable) failed (%d)", GetLastError());
        g_sceneVtblPatched = 0;
        return;
    }
    vt[createIdx] = (DWORD)Hook_CreateFluid;
    if (releaseIdx >= 0) vt[releaseIdx] = (DWORD)Hook_ReleaseFluid;
    if (simIdx   >= 0)   vt[simIdx]     = (DWORD)Hook_Simulate;
    if (fetchIdx >= 0)   vt[fetchIdx]   = (DWORD)Hook_FetchResults;
    VirtualProtect(vt, size, oldProtect, &oldProtect);

    ShimLog("  Scene vtable patched (createFluid+backend%s%s)",
            simIdx >= 0 ? "+simulate" : "",
            fetchIdx >= 0 ? "+fetchResults" : "");
}

static void PatchSDKVtable(void* sdk) {
    if (!sdk) return;
    DWORD* vt = *(DWORD**)sdk;
    ShimLog("SDK object 0x%08X, vtable 0x%08X", (DWORD)sdk, (DWORD)vt);

    g_origCreateScene  = (PFN_VT_CreateScene)vt[VTABLE_IDX_CREATE_SCENE];
    g_origGetHWVersion = (PFN_VT_GetHWVersion)vt[VTABLE_IDX_GETHWVERSION];

    DWORD oldProtect;
    DWORD size = 20 * sizeof(DWORD);
    if (!VirtualProtect(vt, size, PAGE_READWRITE, &oldProtect)) {
        ShimLog("  ERROR: VirtualProtect(SDK vtable) failed (%d)", GetLastError());
        return;
    }
    vt[VTABLE_IDX_GETHWVERSION] = (DWORD)Hook_GetHWVersion;
    vt[VTABLE_IDX_CREATE_SCENE] = (DWORD)Hook_CreateScene;
    VirtualProtect(vt, size, oldProtect, &oldProtect);
    ShimLog("  SDK vtable patched (getHWVersion + createScene)");
}

static void* __fastcall Hook_CreateScene(void* thisPtr, void* edx, const void* desc) {
    (void)edx;
    if (!desc) return NULL;

    unsigned int* simTypePtr = (unsigned int*)((char*)desc + SCENEDESC_SIMTYPE_OFFSET);
    unsigned int simType = *simTypePtr;
    void* result = NULL;

    if (simType == 1) {
        *simTypePtr = 0;
        __try { result = g_origCreateScene(thisPtr, desc); }
        __except(EXCEPTION_EXECUTE_HANDLER) { result = NULL; }
        *simTypePtr = 1;
    } else {
        __try { result = g_origCreateScene(thisPtr, desc); }
        __except(EXCEPTION_EXECUTE_HANDLER) { result = NULL; }
    }

    ShimLog("createScene(simType=%u) -> 0x%08X", simType, (DWORD)result);
    if (result) {
        int known = 0;
        for (int i = 0; i < g_sceneCount; i++)
            if (g_scenes[i] == result) { known = 1; break; }
        if (!known && g_sceneCount < MAX_SCENES)
            g_scenes[g_sceneCount++] = result;
    }
    if (result) PatchSceneVtable(result);
    return result;
}

/* ── PhysXCore.dll loading ───────────────────────────────────────── */

static BOOL LoadPhysXCore() {
    char corePath[MAX_PATH] = {0};
    HKEY hKey = NULL;

    LONG result = RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\AGEIA Technologies",
                                0, KEY_READ | KEY_WOW64_32KEY, &hKey);
    if (result != ERROR_SUCCESS) {
        ShimLog("ERROR: cannot open AGEIA registry key (%d)", result);
        return FALSE;
    }
    DWORD pathSize = sizeof(corePath) - 1, pathType = 0;
    result = RegQueryValueExA(hKey, "PhysXCore Path", NULL, &pathType,
                              (LPBYTE)corePath, &pathSize);
    RegCloseKey(hKey);
    if (result != ERROR_SUCCESS) {
        ShimLog("ERROR: cannot read PhysXCore Path (%d)", result);
        return FALSE;
    }
    ShimLog("Registry path: %s", corePath);

    char fullPath[MAX_PATH];
    const char* versions[] = { "v2.3.3", "v2.3.2", "v2.3.1", "v2.4.0", NULL };
    for (int i = 0; versions[i]; i++) {
        _snprintf(fullPath, sizeof(fullPath), "%s\\%s\\PhysXCore.dll", corePath, versions[i]);
        if (GetFileAttributesA(fullPath) != INVALID_FILE_ATTRIBUTES) {
            g_hPhysXCore = LoadLibraryA(fullPath);
            if (g_hPhysXCore) { ShimLog("Loaded PhysXCore.dll from %s", versions[i]); break; }
        }
    }
    if (!g_hPhysXCore) { ShimLog("ERROR: could not load PhysXCore.dll"); return FALSE; }

    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)g_hPhysXCore;
    IMAGE_NT_HEADERS* nt  = (IMAGE_NT_HEADERS*)((BYTE*)dos + dos->e_lfanew);
    g_physxBase = (DWORD)g_hPhysXCore;
    g_physxEnd  = g_physxBase + nt->OptionalHeader.SizeOfImage;
    ShimLog("PhysXCore range: 0x%08X - 0x%08X", g_physxBase, g_physxEnd);

    #define R(var, name) var = (decltype(var))GetProcAddress(g_hPhysXCore, name)
    R(g_NxCreate, "NxCreatePhysicsSDK");   R(g_NpCreate, "NpCreatePhysicsSDK");
    R(g_NxGetFoundation, "NxGetFoundationSDK"); R(g_NpGetFoundation, "NpGetFoundationSDK");
    R(g_NxGetSDK, "NxGetPhysicsSDK");       R(g_NpGetSDK, "NpGetPhysicsSDK");
    R(g_NxGetAllocator, "NxGetPhysicsSDKAllocator"); R(g_NpGetAllocator, "NpGetPhysicsSDKAllocator");
    R(g_NxGetUtilLib, "NxGetUtilLib");      R(g_NpGetUtilLib, "NpGetUtilLib");
    R(g_NxRelease, "NxReleasePhysicsSDK");  R(g_NpRelease, "NpReleasePhysicsSDK");
    #undef R

    if (!g_NxCreate && !g_NpCreate) { ShimLog("ERROR: no SDK creation function"); return FALSE; }
    return TRUE;
}

static inline PFN_GetVoid Pick(PFN_GetVoid a, PFN_GetVoid b) { return a ? a : b; }

/* ── Exported functions ──────────────────────────────────────────── */

extern "C" {

__declspec(dllexport) void* __cdecl NxCreatePhysicsSDK(
    unsigned int sdkVersion, void* allocator, void* outputStream,
    const void* desc, void* errorCode
) {
    ShimLog("NxCreatePhysicsSDK(version=0x%08X)", sdkVersion);
    PFN_Create fn = g_NxCreate ? g_NxCreate : g_NpCreate;
    if (!fn) return NULL;

    void* sdk = NULL;
    InstallAbortGuard();
    InterlockedExchange(&g_inProtectedCall, 1);
    if (setjmp(g_abortJmp) == 0) {
        __try { sdk = fn(sdkVersion, allocator, outputStream, desc, errorCode); }
        __except(EXCEPTION_EXECUTE_HANDLER) { sdk = NULL; }
    } else sdk = NULL;

    if (!sdk && sdkVersion != 0x02030200) {
        ShimLog("  retrying with version 0x02030200");
        if (setjmp(g_abortJmp) == 0) {
            __try { sdk = fn(0x02030200, allocator, outputStream, desc, errorCode); }
            __except(EXCEPTION_EXECUTE_HANDLER) { sdk = NULL; }
        } else sdk = NULL;
    }
    InterlockedExchange(&g_inProtectedCall, 0);

    if (sdk) { ShimLog("  SDK created 0x%08X", (DWORD)sdk); PatchSDKVtable(sdk); }
    else ShimLog("  SDK creation FAILED");
    return sdk;
}

__declspec(dllexport) void* __cdecl NxGetFoundationSDK() {
    PFN_GetVoid fn = Pick(g_NxGetFoundation, g_NpGetFoundation); return fn ? fn() : NULL;
}
__declspec(dllexport) void* __cdecl NxGetPhysicsSDK() {
    PFN_GetVoid fn = Pick(g_NxGetSDK, g_NpGetSDK); return fn ? fn() : NULL;
}
__declspec(dllexport) void* __cdecl NxGetPhysicsSDKAllocator() {
    PFN_GetVoid fn = Pick(g_NxGetAllocator, g_NpGetAllocator); return fn ? fn() : NULL;
}
__declspec(dllexport) void* __cdecl NxGetUtilLib() {
    PFN_GetVoid fn = Pick(g_NxGetUtilLib, g_NpGetUtilLib); return fn ? fn() : NULL;
}
__declspec(dllexport) void __cdecl NxReleasePhysicsSDK(void* sdk) {
    PFN_Release fn = g_NxRelease ? g_NxRelease : g_NpRelease;
    if (fn && sdk) { __try { fn(sdk); } __except(EXCEPTION_EXECUTE_HANDLER) {} }
}

__declspec(dllexport) void* __cdecl NpCreatePhysicsSDK(
    unsigned int v, void* a, void* o, const void* d, void* e) {
    return NxCreatePhysicsSDK(v, a, o, d, e);
}
__declspec(dllexport) void* __cdecl NpGetFoundationSDK()       { return NxGetFoundationSDK(); }
__declspec(dllexport) void* __cdecl NpGetPhysicsSDK()          { return NxGetPhysicsSDK(); }
__declspec(dllexport) void* __cdecl NpGetPhysicsSDKAllocator() { return NxGetPhysicsSDKAllocator(); }
__declspec(dllexport) void* __cdecl NpGetUtilLib()             { return NxGetUtilLib(); }
__declspec(dllexport) void  __cdecl NpReleasePhysicsSDK(void* s) { NxReleasePhysicsSDK(s); }

} /* extern "C" */

/* ── DLL entry point ─────────────────────────────────────────────── */

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        DisableThreadLibraryCalls(hModule);
        char logPath[MAX_PATH];
        GetModuleFileNameA(NULL, logPath, sizeof(logPath));
        char* s = strrchr(logPath, '\\');
        if (s) strcpy(s + 1, "PhysXShim.log"); else strcpy(logPath, "PhysXShim.log");
        g_logFile = fopen(logPath, "w");

#if ENABLE_PARTICLE_SIM
        ShimLog("=== PhysX Shim v44 for GRAW (500 debris) ===");
#else
        ShimLog("=== PhysX Shim v36-stable for GRAW (crash fix only, sim OFF) ===");
#endif
        g_grawBase = (DWORD)GetModuleHandleA(NULL);
        ShimLog("graw.exe base = 0x%08X", g_grawBase);
        InitFluidBackend();
#if ENABLE_PARTICLE_SIM
        /* Patch the particle renderer to hold debris color constant (no
         * end-of-life lightening) while keeping the opacity fade. Safe at
         * attach: the render loop hasn't started yet. */
        InstallRenderHook();
#endif
        ShimLog("Fluid backend ready (fluid vtable 0x%08X, emitter vtable 0x%08X)",
                (DWORD)g_fluidVtable, (DWORD)g_emitterVtable);

        g_vehHandle = AddVectoredExceptionHandler(1, PhysXVEH);
        InstallAbortGuard();
        if (!LoadPhysXCore()) ShimLog("FATAL: cannot load PhysXCore.dll");
        ShimLog("Init complete");
        break;
    }
    case DLL_PROCESS_DETACH:
        ShimLog("=== Shutdown === (VEH exceptions: %d)", (int)g_exceptionCount);
        if (g_vehHandle) RemoveVectoredExceptionHandler(g_vehHandle);
        if (g_hPhysXCore) FreeLibrary(g_hPhysXCore);
        if (g_logFile) fclose(g_logFile);
        break;
    }
    return TRUE;
}
