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
#include <tlhelp32.h>   /* v51: profiler thread list */
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <setjmp.h>
#include <math.h>
#include <float.h>
#include "LevelMesh.h"  /* v69: the game's level triangles as the debris ground (shared with tools/levelmesh-test) */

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
#define FD_MAXPARTICLES       0x44
#define FD_REST_PPM           0x48
#define FD_REST_DENSITY       0x4C
#define FD_KERNEL_RADIUS      0x50
#define FD_STIFFNESS          0x5C
#define FD_VISCOSITY          0x60
#define FD_DAMPING            0x64
#define FD_STATIC_ADHESION    0x78
#define FD_DYNAMIC_ADHESION   0x80
#define FD_STATIC_RESTITUTION 0x74 /* v89k: recorded sandbag 0.1, dust fall 0.3 */
#define FD_DYNAMIC_RESTITUTION 0x7C /* v89k: recorded sandbag 0.5, dust fall 1.0 */
#define FD_SIM_METHOD         0x8C
#define FD_LEGACY_ACCEL       0x74 /* historical ballistic fallback values */

/* NxFluidEmitterDesc (relPose NxMat34: rot@0x00, translation@0x24) */
#define ED_ROT           0x00
#define ED_POS           0x24
#define ED_TYPE          0x34
#define ED_MAXPARTICLES  0x38
#define ED_SHAPE         0x3C
#define ED_DIMENSION     0x40
#define ED_RANDOMPOS     0x48
#define ED_RANDOMANGLE   0x54
#define ED_VELMAG        0x58
#define ED_RATE          0x5C
#define ED_LIFETIME      0x60
#define ED_FLAGS         0x64  /* 2.8.3 inserts repulsion before flags */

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
#define SPEED_SCALE         0.01f   /* x desc speed: 600 -> ~6 m/s (v48b: user prefers the shorter throw over the PPU footage) */
#define LIFETIME_SCALE      0.7f
#define LIFETIME_BONUS      0.0f    /* extra seconds added to every particle's life (v39: none) */
#define WORLD_GRAVITY       9.8f    /* m/s^2 along -Z (world is Z-up) */
#define HORIZONTAL_SPREAD   1.8f
#define BURST_COUNT         1800    /* debris per explosion (collision applied to COLLIDE_BUDGET/frame) */
#define F28_NOBAKE_RETRY    40      /* v88: ticks to wait for a bake-less blast's level triangles */
#define F28_EMPTY_BAKE_RETRY_S 1.5f /* allow one fresh collision lookup while the burst is young */
#define F28_NATIVE_FLOOR_RETRY_S 4.0f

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
#define COLOR_OVERRIDE_RGB    0x00201810   /* blackish brown (0xRRGGBB): fallback when the effect has no usable colour */
#define COLOR_FROM_EFFECT     1            /* v48: hold each effect's own birth colour (per surface material) */
/* DIAGNOSTIC: tint OUR particles bright red so they can be told apart from the
 * game's own debris (rigid-body slabs, conventional particle effects). */
#define DIAG_TINT_RED         0   /* v49 OFF (PhysXShim.ini Color=red turns it on). Was ON (v48e test: point-source look). Was OFF (v47n): blackish brown again. Was ON while testing walls/objects. v46-diag test confirmed: red = ours (small specks);
                                   * large chunks/slabs are the game's rigid-body debris */
/* Debris sprite size: the render hook scales the effect's width/height (rs+0x24 /
 * rs+0x28, multiplied by the size curve) for our debris only, then restores them. */
/* v48f: the life field is the REMAINING life (PhysX lifeBuffer semantics). The renderer's
 * sampler t = (B - life) / B then runs 0 at birth -> 1 at death, as the effect XML is
 * authored (GrenadeLauncherExplo_physx opacity: 220 from t=0, fading out at t=0.88-0.97;
 * colour 68 grey -> 26 by t=0.14). v21-v48e wrote ELAPSED age, which ran every curve
 * backwards: debris faded IN after launch and its colour lightened at the end.
 * frac = share of the particle's life used (0 birth .. 1 death). */
#define LIFE_REMAINING        1
#if LIFE_REMAINING
#define LIFE_VALUE(B, frac)   ((B) * (1.0f - (frac)))
#else
#define LIFE_VALUE(B, frac)   ((B) * (frac))
#endif
#define PARTICLE_SIZE_SCALE   1.0f   /* 1.0 = the game's authored size (9 cm sprites; v47o back to authentic) */

/* ── v49: user settings (PhysXShim.ini next to graw.exe; written with defaults if missing) ──
 * Defaults are the compiled values above; LoadConfig() logs what is in effect. */
static unsigned g_cfgCount     = BURST_COUNT;        /* DebrisCount       */
enum { POOL_INDEPENDENT = 0, POOL_DROP = 1, POOL_DEFER = 2 };
static int      g_cfgSharedParticleCap = POOL_INDEPENDENT; /* card debris only */
static bool     g_cfgLauncherContact = false;        /* LauncherContact in card mode */
static int      g_cfgHandGrenade = 1;                /* v114 HandGrenade: 0 launcher, 1 lift (v110 arc), 2 general */
static float    g_cfgHandSpread  = 0.55f;            /* v114 HandGrenadeSpread: sideways throw with lift (v111 0.37) */
static float    g_cfgSize      = PARTICLE_SIZE_SCALE;/* SizeScale         */
static float    g_cfgThrow     = 1.0f;               /* ThrowScale (x SPEED_SCALE) */
static int      g_cfgColorMode = DIAG_TINT_RED ? 2 : 0; /* Color: 0 game, 1 fixed RRGGBB, 2 red */
static DWORD    g_cfgColorRGB  = COLOR_OVERRIDE_RGB;
static float    g_cfgGroundStick = -1.0f;            /* GroundStickiness (-1 = compiled F28_FRICTION) */
static float    g_cfgSlideStick  = -1.0f;            /* SlideStickiness (-1 = compiled F28_DYN_FRICTION) */
static float    g_cfgBounce      = -1.0f;            /* v64 Bounce  (-1 = compiled F28_RESTITUTION) */
static float    g_cfgDamping     = -1.0f;            /* v64 Damping (-1 = compiled F28_DAMPING) */
/* v72 settle: PhysX 2.8's fluid has no static friction (probe19: no fd field holds a slow
 * fleck on a slope), so on GRAW's 5-8 cm road drainage dips the debris kept creeping
 * downhill at ~0.5 m/s and lay in lines along their bottoms. A fleck on the ground that
 * is slower than SettleSpeed, or slower than CreepSpeed and not slowing down (a slope is
 * driving it), stops and is drawn where it stopped. */
static float    g_cfgSettle      = 0.3f;             /* SettleSpeed, m/s (0 = off) */
static float    g_cfgCreep       = 1.0f;             /* CreepSpeed, m/s (0 = off) */
/* v73: the card's speed limit. GRAW's fluid desc asks for motionLimitMultiplier 3.6 at
 * restParticlesPerMeter 50 in scenes stepped at a fixed 1/60 s, so no fleck moved more
 * than 3.6 x 2 cm = 7.2 cm a step: 4.32 m/s -- the emitter's 6 m/s throw was cut to that
 * on the first step, and falls too. probe19 (flat): r50 7.5 -> 4.7 m, r90 8.9 -> 5.5 m. */
static float    g_cfgSpeedCap    = 8.64f;            /* SpeedCap, m/s (0 = v72's ~21 m/s). v75: 8.64 -- the owner's PPU
                                                      * video measures the card's flecks at ~8.6 m/s (7.2 cm a step at
                                                      * 120 steps/s); 4.32 clumped too close, 6 = v74b */
static int      g_cfgChunks      = 1;                /* v51 ChunkCollision: debris collides with the game's flying chunks */
static int      g_cfgStepRate    = 120;              /* v76 StepRate: debris steps per second (60-240).
                                                      * The card's measured speed is consistent with 120 Hz. */
static float    g_cfgChunkBounce = 0.1f;             /* ChunkBounce: bounce off the game's mirrored moving chunks */
/* Keep ground friction's velocity retention per second equal to its 60 Hz value. */
static float GroundFriction28(float friction) {
    return g_cfgStepRate == 60 ? friction : 1.0f - powf(1.0f - friction, 60.0f / g_cfgStepRate);
}
static int      g_cfgProfile     = 0;                /* v51 [Diagnostics] Profile: sample where the time goes */
static int      g_cfgTrace       = 0;                /* v51 [Diagnostics] PhysXTrace: count the game's PhysX calls */
static int      g_cfgStyle       = 2;                /* Style: 0 ball (v48-v73), 1 stream (v58), 2 card (v74 default: GRAW's emitter as the card ran it) */
static int      g_cfgHandUpright = 0;                /* v124 [Debris] HandGrenadeUpright: floor-level hand grenades throw up, not into the ground */
static int      g_cfgRaised      = 0;                /* v121 [Debris] RaisedColliders: car tops etc. the game's rays see */
static int      g_cfgSurvey      = 0;                /* v120c [Debris] RaisedSurvey: log raised surfaces per burst */
static bool     g_cfgGpu         = false;            /* [Debris] Gpu: opt in to hardware fluids on verified triangle ground */
static int      g_cfgMesh        = 1;                /* v69 LevelMesh: the ground is the game's own level triangles (0 = v68 ray map) */
static int      g_cfgCardFill    = 1;                /* v86 CardFill: card mode fills the bake's holes with level ground */
static int      g_cfgStairs      = 1;                /* v89 Stairs: card mode steps the ramps GRAW's physics has for stairs */
static float    g_cfgStairRise   = 0.25f;            /* v89 StairRise: wanted step height (m); the ramp's height is split evenly */
static float    g_cfgDustFallSize = 1.5f;            /* v89k [Effects] DustFallSize: x the dust fall's sprite size; v89q default 1.5 (owner's choice) */
static int      g_cfgDustFall    = 1;                /* v89i [Effects] DustFall: 0 = no embassy dust fall (as without a PhysX card) */
static int      g_cfgHitRange    = -1;               /* v89f [Effects] PhysXHitRange: bullet hits' PhysX effects up to N m (-1 game's 30 m, 0 any distance) */
static int      g_cfgGroundDebrisRange = 0;          /* [Effects] GroundDebrisRange: minimum spawn distance for placed rubble and litter, in metres */

/* ── Experimental (v45): REAL fluid via NVIDIA PhysX 2.8.3 CPU solver ──
 * PhysX 2.3.3 (GRAW's SDK) only had fluids on the AGEIA PPU. 2.8.3 has a
 * genuine software fluid solver. When enabled, each explosion's debris is
 * simulated as a real 2.8.3 fluid (SPH) in its own small scene, with a
 * ground plane at the floor height found by engine raycasts. If 2.8.3 can't
 * load or a fluid can't be created, that explosion falls back to the v44
 * built-in debris sim. Verified in a standalone probe 2026-11-16. */
#define ENABLE_PHYSX28_FLUID 1
#define F28_SLOPE_CONVEX     1   /* v50: ground slopes as cooked convex pieces (probe16), else tilted boxes */
#define F28_REST_PPM         20.0f   /* particles per metre (5 cm spacing)          */
#define F28_MOTION_LIMIT     7.0f    /* x spacing per step -> ~21 m/s speed cap     */
#define F28_STIFFNESS        20.0f
#define F28_VISCOSITY        6.0f
/* v64: the game's own debris settings (GrenadeExplo_physx / GrenadeLauncherExplo_physx
 * <fluid_properties> in patch.bundle) -- what the AGEIA card was told to simulate:
 * damping 0.6, static restitution 0.3 / adhesion 0.02, dynamic 0.1 / 0.1, 1800 per
 * emitter. Low adhesion + damping = debris slides out across the ground and slows.
 * v63 look: GroundStickiness=0.9 Bounce=0.05 Damping=0.
 * v65: the same numbers don't mean the same thing in 2.8.3 (probe17, 600 particles thrown
 * out at 6 m/s onto 0.5 m columns): 2.8 applies friction every sub-step, so 0.02 stopped
 * sliding debris within ~1 s of landing (r90 7 m), and restitution 0.3 made 90% of it hop
 * up to 18 cm -- neither happens on the card (user, PPU video). Friction 0.01 + damping 0.3
 * + restitution 0: r90 ~10 m, furthest ~14 m, still sliding at 1.9 m/s 0.5 s after landing,
 * at rest by ~4.5 s, no bounce. */
#define F28_RESTITUTION      0.00f   /* bounce on static ground (game 0.3; v64 0.3; v63 0.05) */
#define F28_FRICTION         0.008f  /* sliding friction (game adhesion 0.02; v66 0.005; v65 0.01; v64 0.02; v63 0.9) */
#define F28_DAMPING          0.30f   /* damping, per second (game 0.6; v66 0.2; v65 0.3; v64 0.6; v63 0) */
/* v67 (user: v66 debris mills around like ants and leaves squares where it stops): the
 * SPH pushing between particles made them swarm once friction was low -- the game asks
 * for no interaction (simulationMethod 2). probe17, method 2, damping 0.3, friction
 * 0.008: r50 ~7 m at 3 s, ~7.6 m at 5 s, speed 0.6 m/s at 3 s, 0.13 m/s at 5 s. */
#define F28_FLAT_SNAP        0.04f   /* v67: ground columns within this of a level already used
                                      * by this burst take that level's height exactly -- 1-2 cm
                                      * steps between cells stopped sliding debris in squares */
/* v66 (user: still not far enough, not dense enough; v65 recording): particles died at
 * 0.42-0.98 x 5 s (LIFETIME_SCALE 0.7 x 0.6..1.4), so only ~1050 of 1800 were left at 3 s
 * and ~400 at 4 s -- the card gives every particle the emitter's own life (5 s). Launch
 * speed was 0.5..1.5 x 6 m/s; the card's emitter throws all at its velocity. probe17 with
 * speed +-10%, damping 0.2, friction 0.005: r50 ~10 m, r90 ~12 m, max ~16 m at 5 s. */
#define F28_LIFE_SCALE       1.0f    /* x the emitter's life (v65: 0.7)                       */
#define F28_LIFE_MIN         0.95f   /* each particle lives 0.95..1.0 x that (v65: 0.6..1.4)  */
#define F28_SPEED_JITTER     0.2f    /* launch speed 0.9..1.1 x (v65: 0.5..1.5)               */
#define F28_HAND_GRENADE_SPEED 540.0f /* emitter speed captured from GrenadeExplo_physx */
#define F28_HAND_GRENADE_SPREAD 0.55f /* v114 default HandGrenadeSpread (v111 0.37: ~1.5x too short vs the original) */
#define F28_HAND_GRENADE_LIFT  5.8f   /* upward fluid acceleration fitted to the reference, m/s^2 */
#define F28_LAUNCHER_SPEED   600.0f  /* emitter speed captured from GrenadeLauncherExplo_physx */
#define F28_LAUNCHER_DAMPING   0.60f /* GRAW's launcher damping */
#define F28_LAUNCHER_BOUNCE    0.10f /* small rebound in the 2.8.3 solver */
#define F28_LAUNCHER_FRICTION  0.0025f /* match the card's ground spread with the higher damping */
#define F28_SIM_METHOD       2       /* 1 = SPH, 2 = no interaction (the game asks for 2; v67) */
#define F28_SETTLE_KICK      2.0f    /* speed at which a settled fleck can move again */
#define F28_SETTLE_KICK_RANGE2 0.09f /* within 30 cm of the settled draw position */
#define F28_SETTLE_KICK_MARGIN 0.5f  /* speed gain beyond gravity for a hit crossing that range */
#define F28_SETTLE_PUSH_MIN  0.02f  /* ignore small contact corrections when only position changes */
#define F28_SETTLE_DRAW_TOL  0.025f /* no pinning while the displayed fleck is off its physics surface */
/* The card path can lose floor support where the source bake has a gap.
 * Restore the draw height using a local ground ray under the burst's floor
 * elevation. Legacy modes still only correct flecks on the safety plane. */
#define F28_SNAP_HEIGHT      0.015f
#define F28_SNAP_MAX         0.045f
#define F28_FILL_DRAW        0.03f   /* v86: with the card's holes filled, only flecks this close to the plane are lifted */
#define F28_CARD_SNAP_MAX    0.70f   /* cap above safety plane; Guardrail 9 gaps reach 0.53 m */
#define F28_CARD_SNAP_ABOVE  0.08f   /* search at most this far above the measured blast floor */
#define F28_SNAP_REQUERY     0.10f
#define F28_SNAP_BUDGET      32      /* legacy per-particle ray budget */
#define F28_DRAW_FLOOR_CELL  0.40f   /* shared samples over the walkable surface */
#define F28_DRAW_FLOOR_GRID  120     /* 48 m square centered on the burst */
/* v48e: the burst is simulated as a ~0.7 m ball (SPH needs rest spacing) pushed off
 * any wall, but it should LOOK like it comes out of the impact point. For the first
 * F28_SRC_RAMP s each particle is drawn between the exact impact point and its real
 * position (ease-out), then exactly where it is. Drawing only: physics untouched. */
#define F28_SRC_RAMP         0.15f
#define F28_RADIAL           0.7f    /* share of each launch direction taken from its spot in the
                                        ball (outward from the centre); the rest stays random */
#define F28_SNAP_LIFT        0.01f   /* draw this far above the real surface        */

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

static SRWLOCK g_logLock = SRWLOCK_INIT;   /* v48c: the 2.8 release worker logs too */
static void ShimLog(const char* fmt, ...) {
    if (!g_logFile) return;
    va_list ap;
    va_start(ap, fmt);
    AcquireSRWLockExclusive(&g_logLock);
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_logFile, "[%02d:%02d:%02d.%03d] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    vfprintf(g_logFile, fmt, ap);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
    ReleaseSRWLockExclusive(&g_logLock);
    va_end(ap);
}

/* ── Software fluid backend ──────────────────────────────────────── */

#define MAX_FLUIDS             24
#define MAX_EMITTERS_PER_FLUID 32   /* rapid rockets add emitters to the live fluid without releasing (v47j) */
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
#define MAX_BURSTS28 8        /* simultaneous 2.8 bursts per game fluid (rapid rockets add emitters) */
#define F28_EFFECT_CAP 65535u /* NxFluidDesc requires fewer than 65536 particles */
struct Burst28;
struct CardGroundWork28;
struct CardWallWork28;
/* a box actor (local Y-up). v50: or a cooked convex slope piece -- then c/h/r is its
 * bounding box (spawn checks), mesh the 2.8 convex mesh (released once the actor is
 * gone) and cv/thick its top corners and thickness (to replay it from the scan cache). */
typedef struct { float c[3], h[3], r[9]; int kind; void* actor; int cell; void* mesh; int cvx; float cv[12], thick; bool triangleMesh; } SBox28;
#define WHIT28_MAX 64
typedef struct { float px, py, nx, ny, d; } WallHit28;                     /* wall at blast height (world) */
#define F28_TWINS       256   /* v58: chunk twins per burst -- the nearest ones */
#define F28_TWINS_KEEP  288   /* ...an existing twin stays until it drops below this rank (no churn at the edge) */

struct EffectFluid233 {
    unsigned maxParticles, method;
    float restPpm, density, kernelRadius, stiffness, viscosity, damping;
    float staticAdhesion, dynamicAdhesion;
    float staticRestitution, dynamicRestitution;   /* v89k */
};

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
    bool        floorHit;
    float       ax, ay, az;   /* v58: emission axis (the emitter's local Z, world Z-up) */
    float       randAngle;    /* v58: cone half-angle (radians) around it */
    float       rpos[3];      /* v74: randomPos (emitter frame: x, y across, z along the axis), m */
    unsigned    serial, maxParticles, type, shape, flags;
    float       rot[9], dimensions[2], randomPos[3], randomAngle;
    bool        authored;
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
    EffectFluid233 effect;
    bool        hasDebrisEmitter;
    bool        dustFall;       /* v89k: the embassy dust fall's fluid (DustFallSize) */
    SimParticle* parts;
    unsigned    nParts;
    DummyEmitter emitters[MAX_EMITTERS_PER_FLUID];
    int         emitterCount;
    /* PhysX 2.8.3 real-fluid backend (v45) */
    int         tried28;         /* attempted 2.8 creation for this fluid */
    int         use28;           /* 1 = this fluid is simulated by 2.8.3  */
    struct Burst28* b28[MAX_BURSTS28];  /* one real 2.8.3 fluid per explosion (v47j) */
    int         nB28;
    unsigned    burstSeq28;
};

static DWORD  g_fluidVtable[FLUID_VTABLE_SLOTS];
static DWORD  g_emitterVtable[EMITTER_VTABLE_SLOTS];
static BYTE*  g_fluidThunks   = NULL;
static BYTE*  g_emitterThunks = NULL;
struct DrawFloorCell28 {
    float z, dzdx, dzdy;
    BYTE state;                         /* 0 unchecked, 1 no floor, 2 ground hit */
};
struct DrawFall28 {
    float z, speed;
    bool active;                        /* this fleck is lifted or falling from a lift */
};
struct SettledMotion28 {
    float dx, dy, dz, speed;           /* previous simulated offset from the settled draw position */
};
/* One explosion's real 2.8.3 fluid (v47j: a game fluid can carry several --
 * rapid rockets reuse the live fluid and just add emitters). */
/* v120d: the raised-surface survey, one row of game rays per frame */
#define SURVEY28_R 8
#define SURVEY28_N (2 * SURVEY28_R + 1)
struct Survey28 {
    int row;                         /* next row (0..N-1); -1 idle */
    unsigned startFrame;
    char map[SURVEY28_N * (SURVEY28_N + 1) + 1]; int m;
    int raised, tri, shp, rec, bakeOnly, lvlOnly, none, miss, rayN, bakeN, lvlN;
    float hiZ; double ms;
    char note[6][120]; int nNote;
    char cells[160]; int nCells;     /* v120f: the first raised cells the burst lacks: (dx,dy) height */
    int added;                       /* v121: raised columns added by this pass */
};
typedef struct Burst28 {
    int         fidx, bidx;      /* for the log: game fluid index, burst number */
    unsigned    idBase;          /* particle IDs written to GRAW are offset by this */
    unsigned    idBlock28;
    int         dead28;          /* all particles expired: stop stepping  */
    void*       scene28;
    void*       fluid28;
    bool        gpu28;
    int         mGpuBoxHulls28;  /* v120b: boxes added as convex hulls for GPU contact */
    DWORD       mSurveyT028;     /* v120c: when the raised-surface survey first ran */
    int         mRaisedCols28;
    bool        faulted28;       /* v122: its scene faulted in simulate: never touched or reused again */   /* v121: 0.5 m columns added under raised surfaces the burst lacked */
    Survey28    mSurvey28;       /* v120d: spread over frames */
    void*       nativeEmitter28;
    const DummyEmitter* sourceEmitter28;
    unsigned    sourceSerial28;
    bool        authored28;
    float       lifeSeconds28;
    float       o28x, o28y, o28z;  /* local frame origin = (blastX, blastY, floorZ) */
    unsigned    max28;
    unsigned    n28;             /* particle count written by 2.8 fetchResults */
    float*      pos28;           /* local Y-up positions (2.8 write buffer)    */
    float*      vel28;
    float*      lifeOut28;       /* native per-particle remaining time and density */
    float*      densityOut28;
    unsigned*   id28;
    DWORD*      contactFlags28; /* write buffers in particle output order */
    float*      contactNormals28;
    float*      age28;           /* per particle ID                            */
    float*      maxLife28;
    float*      gz28;            /* ground-snap cache per ID: real ground Z     */
    float*      gq28;            /* ... and the X,Y where it was queried (2/ID) */
    BYTE*       gok28;           /* 0 = not queried, 1 = use gz28, 2 = keep plane */
    BYTE*       frz28;           /* per ID: 1 = stopped at fp28, 2 = recheck support after ground changed */
    float*      fp28;            /* ... where it stopped (world, 3/ID)           */
    float*      slowT28;         /* ... how long it has been slow on the ground  */
    float*      vRef28;          /* ... its speed when that window began         */
    SettledMotion28* settledMotion28;
    int         settleSlow28, settleCreep28, settleKick28, settleKickCross28;
    int         settleNoContact28, settleDrawGap28;
    DrawFloorCell28* drawFloor28; /* card draw-height cache, never used for physics */
    DrawFall28* drawFall28;      /* per-particle height history for card draw correction */
    unsigned    snapRayN28;
    unsigned    snapN28;         /* stats over the first 300 frames             */
    double      snapSum28;
    float       snapMax28;
    unsigned    frames28;
    double      ms28;
    /* progressive walls/objects/incline mapping (v47g) */
    int         mCell28, mWall28, mDone28;
    float       mFloor28, mTop28, mBlastZ28, mSurf28;
    float       mPushX28, mPushY28, mNearest28;
    float       mWallNX28, mWallNY28;       /* outward normal of the nearest wall at blast height */
    float       mBands28[8];                /* wall ray heights (world Z), ascending */
    int         mNBands28;
    int         mRays28, mFrames28, mBoxes28, mFail28;
    int         mCols28, mSlopes28, mOver28, mWalls28, mMiss28;
    float       lvl28[64];              /* v67: ground heights used so far (flat snap; v68: 64, + slope corners) */
    int         nLvl28, mSnap28;
    int         mLow28, mHigh28;        /* v48g: missed cells recovered by the low / high retry */
    float       rayBot28;               /* v48h: downward rays end here (the plane is o28z) */
    int         mSplit28;               /* v48i: object cells scanned at half size */
    int         planeLow28;             /* v48h: ring rays that found ground below the floor */
    bool        noSafetyPlane28;
    int         noPlaneHarvest28;
    double      mMs28, mMaxMs28, mSyncMs28;
    /* v47l */
    int         mSyncCells28;
    SBox28*     rec28;                  /* every box made: scan cache + staged release */
    int         nRec28, capRec28;
    BYTE        cellDone28[1024];
    int         fromCache28, cacheFrom28;
    float       covX28, covY28, covR28; /* cells within covR of (covX,covY) came with the cache */
    WallHit28   whit28[WHIT28_MAX];     /* walls at blast height, for this map's cache entry */
    float       cellTop28[1024];        /* first surface hit per cell (v47m recheck) */
    BYTE        cellHas28[1024];        /* 1 = cell mapped by this burst (2 = and its ray missed) */
    int         rcPass28, rcCur28, rcFixed28, rcRays28, rcAt28;
    int         gmDiff28, gmCells28;    /* up-front cells disagreeing with the ground mask (diag) */
    float       wallD28[48][8];         /* first-pass wall distance per direction/height (0 = not cast, -1 = miss) */
    int         wrFixed28, losDiff28, losRays28;
    float       gmMax28;
    int         nWhit28;
    int         relCur28, relFrames28;  /* staged release */
    double      relMs28, relMaxMs28;
    float       t28, srcX28, srcY28, srcZ28; /* v48e: burst age, impact point (world) */
    int         diag28;                 /* v48f: log early-flight stats for this burst */
    /* v50: background stepping -- a step is started at the end of the tick and collected
     * at the start of the next one, so it runs during the rest of the game's frame */
    int         fly28;                  /* a step is in flight */
    int         kick28;  float kickDt28; /* start a step at the end of this tick */
    double      waitMs28, waitMax28;    /* game thread waiting for the step (stats) */
    double      stMs28[5], stMax28;     /* v59: start-up stages (setup, walls, cells, spawn, v61 replay), worst frame */
    int         stFrames28;             /* v59: frames the start-up was spread over */
    int         late28, forced28;       /* v60: frames drawn from the previous step; blocking waits for SDK work */
    /* v50: cooked convex slope pieces -- surface samples at cell corners, shared with
     * the neighbouring cells (world X, Y, Z) */
    float       corner28[256][3];
    int         nCorner28, mCvx28, mCornerRays28, mCvxFail28;
    int         mRoofCvx28;             /* v51: of them on sloped roofs / balconies */
    /* v51: the game's own flying chunks near this burst, as kinematic twins */
    struct { void* game; void* twin; DWORD seen; float lp[12]; } chunk28[F28_TWINS_KEEP];   /* v56: lp = last pose sent */
    int         nChunk28, chunkMade28, chunkFail28, mChunkSkip28;
    int         chunkMoved28, chunkStill28, chunkCaps28;   /* v56: twin moves sent / skipped (at rest), capsule shapes copied */
    int         chunkCandMax28, chunkDropped28;            /* v58: most chunks in range at once; twins dropped for nearer ones */
    float       srcLY28;                /* v58: spawn height, local Y (chunk ranking) */
    /* v58: Style=stream -- the effect's own emitter: a point at the impact streaming
     * emRate28 particles/s into a cone around the emitter axis, no particle interaction */
    int         stream28;
    unsigned    emLeft28, emAdded28;
    unsigned    poolLive28, emPoolSkipped28;
    bool        poolWaited28, poolResumed28; /* one log entry per transition per burst */
    float       emRate28, emAcc28, emSpeed28, emCos28, emT28;
    SBox28*     emBoxes28; int nEmBoxes28;  /* local spawn obstacles owned by this burst */
    bool        emForwardOnly28;        /* game wall missing from the local mesh */
    float       emRight28[3];           /* GRAW's first rotation column, if valid */
    float       emPos28[3];             /* local Y-up */
    float       emAx28[3];              /* world Z-up, unit */
    int         card28;                 /* v74 Style=card: GRAW's emitter as the card ran it */
    bool        handGrenade28;
    float       emAngle28, emRP28[3];   /* ... its randomAngle and randomPos              */
    float       aim28[WHIT28_MAX][2]; int nAim28;   /* walls to spray away from */
    /* v69: the game's own level triangles as the ground (see "v69" below) */
    int         mesh28, meshScene28, meshHow28;     /* 1 = on; the game scene they came from; how its offset is known */
    float       meshOff28[2];                       /* that scene's offset (world = local + offset) */
    float*      mTri28; int mNTri28, mTriCut28;     /* the triangles near the blast (world, Z-up) */
    LmGrid      mGrid28;                            /* ...bucketed, for the ray checks */
    LmMerged    mMerged28;                          /* ...merged into convex polygons */
    int*        mOrd28; float* mPolyD28;            /* polygons nearest first, and their distance */
    int         mNPoly28, mPolyCur28, mPrisms28, mPrismFail28, mPrismFrames28, mPrismDone28;
    bool        mDirectGround28;
    bool        mNativeBakeFloor28;
    bool        mNativeFluidRefresh28;            /* PhysX caches triangle collision at fluid creation */
    BYTE        fluidDesc28[0x160];              /* card debris parameters and output buffers */
    bool        mNativeLate28, scored28;            /* v113 scorecard: native ground came late; already counted */
    int         mNativeFloorHarv28;
    bool        mRequestedGroundRead28;            /* v123: one early reread per burst on contradictory samples */
    int         mReplacePrismEnd28, mReplacePrismCur28, mReplacePrismFailures28;
    double      mPrismMs28, mMeshSetupMs28;
    int         mMeshCells28, mMeshMiss28, mMeshWalls28, mMeshWallMiss28;
    /* v70: the scene's static boxes, spheres, capsules and convexes (cars, posts, kerb stones) */
    struct LvlShape28* mShp28; int mNShp28; float* mShpV28;   /* world, Z-up; convex points pooled */
    int         mShpAdded28, mShpFail28, mShpCells28, mShpWalls28, mShpCount28[6];
    /* v71: the triangles the game baked for the AGEIA card (world, no offset) */
    int         mSoup28, mSoupAll28, mSoupSwap28, mDup28, mSoupBake28;
    unsigned __int64 mSoupTerrainKey28;
    /* v86: level ground in the bake's holes (card mode) */
    int         mFill28, mFillConf28, mFillOn28, mFillSnap28, mFillWeld28, mFillHoles28, mFillCells28;
    /* v88: no bake at all here -- the level's own triangles, tried again for a few ticks */
    int         mNoBake28;
    void*       mOwner28;                                     /* source scene for late ground */
    CardGroundWork28* mGroundWork28;
    CardWallWork28* mWallWork28;
    int         mRayGround28;                                 /* v89e: triangles built from the game's ground rays */
    float       mSoupOrigin28[3];
    float*      mFilteredBake28;             /* confirmed strip cuts, reused when the fill arrives */
    int         mFilteredBakeN28;
    bool        mCheckedBakeStrips28;
    int         mSoupWallSkip28;
    bool        mOpenWalkway28;
} Burst28;

static DummyFluid g_fluids[MAX_FLUIDS];
static int ChunkHit28(float wx, float wy, float wz, float* bottomZ);   /* v51 */
static int  MeshBegin28(Burst28* f, const CardGroundWork28* result = NULL);
static void CardGroundFree28(CardGroundWork28* work);
static void CardWallFree28(Burst28* f);
static bool CardWallPending28(const Burst28* f, float maxDist);
static void CardGroundStep28(Burst28* f);
static void CaptureCardShapes28(Burst28* f, void* owner);
static bool CardBakeIsEmpty28(void* scene);
static void StairProbe28(Burst28* f);                                 /* v88c */
static int  MeshCellCovered28(Burst28* f, float dx, float dy, int idx, int hit, float hz);
static int  MeshHasSurface28(Burst28* f, float wx, float wy, float z);
static int  MeshCoversWall28(Burst28* f, float px, float py, float z, float ux, float uy);
static void MeshStep28(Burst28* f, double budgetMs, float maxDist);
static void MeshAfterMap28(Burst28* f);
static void ChunkUnits28(float ox, float oy, float oz);               /* v51 */
static void TraceActors();                                            /* v51 */
static void ChunkDiagBlast(float x, float y, float z, void* owner);   /* v53b */
static void ChunkBlast(float x, float y, float z);                    /* v54 */
static void ChunkDiagScene(int si, void* scene);                     /* v53b */
static int  g_sceneFly[32];           /* v51: game scene is mid-step (its actors are not read then); = MAX_SCENES */
static DWORD g_sceneSimAt[32];        /* v51: when it last stepped (released scenes stop stepping) */
static DWORD g_sceneBorn[32];         /* v57: when the game created it (a new scene's first actors are not a blast's chunks) */
static void ChunkReleaseAll28(Burst28* f);                            /* v51 */

/* Every scene the game creates. World collision is NOT in PhysX (verified),
 * so these are only tracked for validity checks / diagnostics. */
#define MAX_SCENES 32
static void*  g_scenes[MAX_SCENES];
static int    g_sceneCount = 0;
static DWORD* g_sceneVtblAddr = NULL;

static CRITICAL_SECTION g_fluidLock;
static char   g_enginePath[MAX_PATH] = "C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine";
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
        if (g_fluids[i].inUse && g_fluids[i].hasDebrisEmitter && (void*)g_fluids[i].bufPos == buf) return TRUE;
    return FALSE;
}

/* v89k: is `buf` the embassy dust fall's render buffer? (DustFallSize) */
static BOOL IsDustFallBuffer(void* buf) {
    if (!buf) return FALSE;
    for (int i = 0; i < MAX_FLUIDS; i++)
        if (g_fluids[i].inUse && g_fluids[i].dustFall && (void*)g_fluids[i].bufPos == buf) return TRUE;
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

/* Ray-type filter for the next GrawRaySeg calls (query object +0x08, u64).
 * 0 = leave the ctor default (1), which only hits the flat ground -- v47
 * logs showed every floor ray at 0.00 and no wall hits. The game resolves
 * ray types by NAME at runtime ("camera", "body", "sound", ...), so the
 * right bits are found by an in-game survey (SurveyRayTypes28). */
#define GRAW_WORLD_SCALE 100.0f   /* engine RayQuery units (cm) per metre */
#define RAYLEARN_ENABLE  0        /* v47e diagnostic hook on the game's raycasts (off: units were the bug) */
static unsigned __int64 g_rayType = 0;
static unsigned __int64 g_slotMask = 0;   /* query +0x00 override; 0 = ctor default */
static volatile LONG    g_inOurRay = 0;   /* set during our own queries: the learning hook skips them */

/* Cast an arbitrary segment (fx,fy,fz)->(tx,ty,tz) through the game's own
 * collision world. On hit, fills outP[3] = impact point and outN[3] =
 * surface normal (either may be NULL). Returns 1 on hit. Never throws.
 * A ~0 ray_type mask filters out all geometry (v33). */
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
        if (g_slotMask) *(unsigned __int64*)(q + 0x00) = g_slotMask;
        if (g_rayType)  *(unsigned __int64*)(q + 0x08) = g_rayType;
        /* The engine's collision world is in centimetres (v47e learning log:
         * game rays like (16316.5,-35391.3,31.2)); our callers work in metres. */
        float* from = (float*)(q + 0x48);
        float* to   = (float*)(q + 0x54);
        from[0] = fx * GRAW_WORLD_SCALE; from[1] = fy * GRAW_WORLD_SCALE; from[2] = fz * GRAW_WORLD_SCALE;
        to[0]   = tx * GRAW_WORLD_SCALE; to[1]   = ty * GRAW_WORLD_SCALE; to[2]   = tz * GRAW_WORLD_SCALE;

        BYTE hit[0x4C];
        ZeroMemory(hit, sizeof(hit));
        g_inOurRay = 1;
        exec(q, NULL, hit);
        g_inOurRay = 0;
        if (hit[0]) {                               /* hit byte @+0x00 */
            if (outP) { outP[0] = *(float*)(hit + 0x34) / GRAW_WORLD_SCALE; outP[1] = *(float*)(hit + 0x38) / GRAW_WORLD_SCALE;
                        outP[2] = *(float*)(hit + 0x3C) / GRAW_WORLD_SCALE; }
            if (outN) { outN[0] = *(float*)(hit + 0x40); outN[1] = *(float*)(hit + 0x44);
                        outN[2] = *(float*)(hit + 0x48); }
            ok = 1;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        g_inOurRay = 0;
        ok = 0;
    }
    return ok;
}

/* ── Learning hook on the game's own RayQuery::execute (v47e) ─────────
 * Our queries only ever see the flat ground at z=0, whatever ray type we
 * set (v47c/d). The game's own queries (bullets, AI line of sight, sound)
 * do hit walls, so we watch them: a detour on execute (VA 0x5B1570,
 * __thiscall this=query, [esp+4]=HitResult*, ret 4; prologue
 * 83 EC 4C 33 C0 = sub esp,0x4c / xor eax,eax, no relative branches) lets
 * each call run, then records the query's filter fields whenever the
 * result is a REAL surface (impact off z=0, or a non-floor normal). The
 * first such setup is adopted for wall/object mapping. */
#define GRAW_RVA_RAYQ_EXEC_HOOK 0x1B1570
#define RAYLEARN_MAX 32
typedef void* (__fastcall *PFN_RayExecT)(void* q, void* edx, void* out);
static PFN_RayExecT g_realRayExec = NULL;
typedef struct {
    unsigned __int64 slot, type;
    DWORD mode, filt;
    float radius;
    volatile LONG calls, hits, real;
    LONG  logged;
} RayCfg28;
static RayCfg28 g_rayCfg[RAYLEARN_MAX];
static volatile LONG g_nRayCfg = 0;
static CRITICAL_SECTION g_rayCfgLock;
static volatile LONG g_learned = 0;
static unsigned __int64 g_learnSlot = 0, g_learnType = 0;

static void LogHex28(const char* tag, const BYTE* p, int n) {
    char line[160];
    for (int o = 0; o < n; o += 32) {
        int pos = _snprintf(line, sizeof(line), "      %s+%02X:", tag, o);
        for (int i = o; i < o + 32 && i < n; i += 4)
            pos += _snprintf(line + pos, sizeof(line) - pos, " %08X", *(const DWORD*)(p + i));
        ShimLog("%s", line);
    }
}

static void* __fastcall Hook_RayExec(void* q, void* edx, void* out) {
    void* r = g_realRayExec(q, edx, out);
    if (g_inOurRay) return r;
    __try {
        const BYTE* Q = (const BYTE*)q;
        const BYTE* H = (const BYTE*)out;
        unsigned __int64 slot = *(const unsigned __int64*)(Q + 0x00);
        unsigned __int64 type = *(const unsigned __int64*)(Q + 0x08);
        DWORD mode = *(const DWORD*)(Q + 0x70);
        int hit = H && H[0];
        float iz = hit ? *(const float*)(H + 0x3C) : 0.0f;
        float nz = hit ? *(const float*)(H + 0x48) : 1.0f;
        int real = hit && (fabsf(iz) > 0.05f || fabsf(nz) < 0.7f);

        int idx = -1, n = g_nRayCfg;
        for (int i = 0; i < n; i++)
            if (g_rayCfg[i].slot == slot && g_rayCfg[i].type == type && g_rayCfg[i].mode == mode) { idx = i; break; }
        if (idx < 0) {
            EnterCriticalSection(&g_rayCfgLock);
            n = g_nRayCfg;
            for (int i = 0; i < n; i++)
                if (g_rayCfg[i].slot == slot && g_rayCfg[i].type == type && g_rayCfg[i].mode == mode) { idx = i; break; }
            if (idx < 0 && n < RAYLEARN_MAX) {
                RayCfg28* c = &g_rayCfg[n];
                ZeroMemory(c, sizeof(*c));
                c->slot = slot; c->type = type; c->mode = mode;
                c->filt = *(const DWORD*)(Q + 0x24); c->radius = *(const float*)(Q + 0x20);
                idx = n; g_nRayCfg = n + 1;
            }
            LeaveCriticalSection(&g_rayCfgLock);
        }
        if (idx >= 0) {
            RayCfg28* c = &g_rayCfg[idx];
            InterlockedIncrement(&c->calls);
            if (hit)  InterlockedIncrement(&c->hits);
            if (real) InterlockedIncrement(&c->real);
            if (real && InterlockedExchange(&c->logged, 1) == 0) {
                const float* fr = (const float*)(Q + 0x48); const float* to = (const float*)(Q + 0x54);
                ShimLog("  raylearn: game query hit a REAL surface: slot=0x%016I64X type=0x%016I64X mode=%u "
                        "radius=%.3f filt=0x%08X  ray (%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) impact z=%.2f normal z=%.2f",
                        slot, type, mode, c->radius, c->filt, fr[0], fr[1], fr[2], to[0], to[1], to[2], iz, nz);
                LogHex28("query", Q, 0x78);
                if (InterlockedExchange(&g_learned, 1) == 0) {
                    g_learnSlot = slot; g_learnType = type;
                    ShimLog("  raylearn: ADOPTED slot=0x%016I64X type=0x%016I64X for wall/object mapping", slot, type);
                }
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {}
    return r;
}

static void RayLearnReport28() {
    int n = g_nRayCfg;
    ShimLog("raylearn summary: %d distinct game query setups seen", n);
    for (int i = 0; i < n; i++)
        ShimLog("  [%2d] slot=0x%016I64X type=0x%016I64X mode=%u radius=%.3f: %ld calls, %ld hits, %ld real-surface hits",
                i, g_rayCfg[i].slot, g_rayCfg[i].type, g_rayCfg[i].mode, g_rayCfg[i].radius,
                g_rayCfg[i].calls, g_rayCfg[i].hits, g_rayCfg[i].real);
}

static BOOL InstallRayLearnHook() {
    if (!g_grawBase) return FALSE;
    InitializeCriticalSection(&g_rayCfgLock);
    BYTE* target = (BYTE*)(g_grawBase + GRAW_RVA_RAYQ_EXEC_HOOK);
    static const BYTE expect[5] = { 0x83, 0xEC, 0x4C, 0x33, 0xC0 };   /* sub esp,0x4c / xor eax,eax */
    for (int i = 0; i < 5; i++)
        if (target[i] != expect[i]) {
            ShimLog("raylearn hook: unexpected prologue at 0x%08X -- skipped", (DWORD)target);
            return FALSE;
        }
    BYTE* tramp = (BYTE*)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return FALSE;
    memcpy(tramp, target, 5);
    tramp[5] = 0xE9;                                        /* jmp rel32 -> target+5 */
    *(DWORD*)(tramp + 6) = (DWORD)(target + 5) - (DWORD)(tramp + 10);
    g_realRayExec = (PFN_RayExecT)tramp;
    DWORD oldProtect;
    if (!VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) { g_realRayExec = NULL; return FALSE; }
    target[0] = 0xE9;
    *(DWORD*)(target + 1) = (DWORD)Hook_RayExec - (DWORD)(target + 5);
    VirtualProtect(target, 5, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), target, 5);
    ShimLog("raylearn hook installed at 0x%08X (trampoline 0x%08X)", (DWORD)target, (DWORD)tramp);
    return TRUE;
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

/* the effect's curve vt[0x44/4]: __thiscall eval(const float* t, float* out) (RE'd at 0x627096) */
typedef void (__fastcall *PFN_CurveEval)(void* curve, void* edx, const float* t, float* rgb);

/* v48f diag: an effect's curves are driven by an input (sampler 0x619DC0 on the
 * descriptor {mode, lo, hi}): 0 = age, 1 = density (+0x1C), 2 = speed (|vel +0x0C|),
 * 3 = height (pos z x100). Debris invisible in flight but visible once landed would
 * mean the opacity curve is speed- or height-driven. Logs each distinct effect once. */
#define MAX_RS_LOG 8
static void* g_rsSeen[MAX_RS_LOG]; static int g_nRsSeen = 0;
static void LogEffectCurves(void* rs) {
    for (int i = 0; i < g_nRsSeen; i++) if (g_rsSeen[i] == rs) return;
    if (g_nRsSeen >= MAX_RS_LOG) return;
    g_rsSeen[g_nRsSeen++] = rs;
    static const char* nm[4] = { "rotation", "opacity", "colour", "size" };
    static const char* md[5] = { "age", "density", "speed", "height", "?" };
    char line[700]; int pos = 0;
    for (int c = 0; c < 4; c++) {
        DWORD cv = *(DWORD*)((char*)rs + 0x44 + 4 * c);
        const int* in = (const int*)((char*)rs + 0x54 + 12 * c);
        int m = in[0]; if (m < 0 || m > 3) m = 4;
        pos += _snprintf(line + pos, sizeof(line) - pos, "%s%s=%s", c ? ", " : "", nm[c],
                         cv ? md[m] : "none");
        if (cv && in[0] != 0)
            pos += _snprintf(line + pos, sizeof(line) - pos, "[%.2f..%.2f]",
                             ((const float*)in)[1], ((const float*)in)[2]);
        if (pos > 600) break;
    }
    char op[200] = "";
    DWORD oc = *(DWORD*)((char*)rs + 0x48);
    if (oc) {
        int q = _snprintf(op, sizeof(op), "; opacity at u=0/.25/.5/.75/1:");
        for (int k = 0; k <= 4; k++) {
            float u = k * 0.25f, out[4] = { -1, -1, -1, -1 };
            __try { ((PFN_CurveEval)((*(void***)oc)[0x44 / 4]))((void*)oc, NULL, &u, out); }
            __except(EXCEPTION_EXECUTE_HANDLER) {}
            q += _snprintf(op + q, sizeof(op) - q, " %.0f", out[0]);
        }
    }
    ShimLog("render diag: debris effect rs=0x%08X curves: %s; const alpha %u%s",
            (DWORD)rs, line, *(DWORD*)((char*)rs + 0x34) & 0xFF, op);
}


static void __fastcall Hook_Render(void* rs, void* edx, void* FE) {
    int ours = 0, sized = 0;
    DWORD* pCurve = NULL; DWORD* pRGB = NULL;
    DWORD sCurve = 0, sRGB = 0;
    float* pW = NULL; float* pH = NULL;
    float sW = 0.0f, sH = 0.0f;
    __try {
        void* buf = *(void**)((char*)FE + 0x0C);   /* effect+0x0C = particle buffer */
        if (IsOurFluidBuffer(buf)) {
            ours   = 1;
            pCurve = (DWORD*)((char*)rs + 0x4C);    /* color curve ptr */
            pRGB   = (DWORD*)((char*)rs + 0x3C);    /* constant color (RGB) */
            pW     = (float*)((char*)rs + 0x24);    /* sprite width  (x size curve) */
            pH     = (float*)((char*)rs + 0x28);    /* sprite height (x size curve) */
            sCurve = *pCurve; sRGB = *pRGB; sW = *pW; sH = *pH;
            LogEffectCurves(rs);
            if (!g_renderColorLogged) {
                g_renderColorLogged = 1;
                ShimLog("render: our debris colour = %s (base rs+0x3C=0x%08X), "
                        "sprite size w=%.4f h=%.4f size-curve=%s -> x%.2f",
                        g_cfgColorMode == 0 ? "the effect's own colour curve" : g_cfgColorMode == 2 ? "RED (test)" : "fixed",
                        sRGB, sW, sH, *(DWORD*)((char*)rs + 0x50) ? "yes" : "no", g_cfgSize);
            }
            /* v49: the colour curve runs forwards since v48f (remaining life), so the
             * game's own curve (grey 68 -> dark 26 early in life) is used as authored.
             * Color=RRGGBB or Color=red in PhysXShim.ini holds a fixed colour instead. */
            if (g_cfgColorMode != 0) {
                DWORD rgb = g_cfgColorMode == 2 ? 0x00FF0000 : (g_cfgColorRGB & 0x00FFFFFF);
                *pRGB = (sRGB & 0xFF000000) | rgb;
                *pCurve = 0;                        /* -> constant-color branch */
            }
            /* only scale sane float sizes, so a wrong guess can't blow up */
            if (sW > 0.0f && sW < 1000.0f && sH > 0.0f && sH < 1000.0f) {
                *pW = sW * g_cfgSize;
                *pH = sH * g_cfgSize;
                sized = 1;
            }
        } else if (g_cfgDustFallSize != 1.0f && IsDustFallBuffer(buf)) {   /* v89k: DustFallSize */
            pW = (float*)((char*)rs + 0x24); pH = (float*)((char*)rs + 0x28);
            sW = *pW; sH = *pH;
            static int logged = 0;
            if (!logged) { logged = 1; ShimLog("render: the embassy dust fall's sprites w=%.4f h=%.4f -> x%.1f (DustFallSize)", sW, sH, g_cfgDustFallSize); }
            if (sW > 0.0f && sW < 1000.0f && sH > 0.0f && sH < 1000.0f) {
                *pW = sW * g_cfgDustFallSize; *pH = sH * g_cfgDustFallSize; sized = 1;
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { ours = 0; sized = 0; }

    g_realRender(rs, edx, FE);                       /* original render (outside SEH) */

    if (ours || sized) {
        __try {                                      /* restore for other effects */
            if (ours) { *pRGB = sRGB; *pCurve = sCurve; }
            if (sized) { *pW = sW; *pH = sH; }
        } __except(EXCEPTION_EXECUTE_HANDLER) {}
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

/* ── v89f: GRAW's effect_selector (bullet-hit PhysX effects) ─────────
 * An <effect_selector> (vtable 0x9C5474; create = VA 0x57EDD0, __thiscall, 5 args, ret 0x14)
 * holds 0x1C-byte choices {effect id, physx (byte at +4), max_dist (float at +8, cm, -1 =
 * none), rules}. The first choice that passes is spawned. A physx choice fails when the
 * PhysX check (VA 0x570D40) fails, or when arg 5 is set and the hit (arg 1 +8) is more than
 * max_dist from the point at +0xB0 of what arg 5's vfunc 6 returns. The grenade's physx
 * choice has no max_dist; every bullet hit's has 3000 (30 m), and the sandbag fluid
 * (heavy_bullet_sandbag_physx) never reached PhysX. This logs what the check sees and,
 * with [Effects] PhysXHitRange, widens it. */
#define GRAW_RVA_EFFSEL   0x17EDD0
#define GRAW_RVA_PHYSXON  0x170D40
typedef void* (__fastcall *PFN_EffSel)(void* self, void* edx, void* a1, void* a2, void* a3, void* a4, void* a5);
typedef unsigned char (__cdecl *PFN_PhysXOn)(void);
typedef void* (__fastcall *PFN_Get6)(void* self, void* edx);
static PFN_EffSel g_realEffSel = NULL;
static volatile LONG g_effSelN = 0;

static void* __fastcall Hook_EffSel(void* self, void* edx, void* a1, void* a2, void* a3, void* a4, void* a5) {
    float maxd = -1.0f, used = -1.0f, dist = 0.0f, hit[3] = { 0, 0, 0 }, from[3] = { 0, 0, 0 };
    float* slot = NULL;
    int has = 0, on = -1, fromOk = 0;
    __try {
        BYTE* b = *(BYTE**)((BYTE*)self + 0x40);
        BYTE* e = *(BYTE**)((BYTE*)self + 0x44);
        for (; b && b < e; b += 0x1C)
            if (b[4] && *(float*)(b + 8) >= 0.0f) { has = 1; slot = (float*)(b + 8); maxd = *slot; break; }
        if (has) {
            on = ((PFN_PhysXOn)(g_grawBase + GRAW_RVA_PHYSXON))();
            const float* h = (const float*)((BYTE*)a1 + 8);
            hit[0] = h[0]; hit[1] = h[1]; hit[2] = h[2];
            if (a5) {
                void* o = ((PFN_Get6)(*(void***)a5)[6])(a5, NULL);
                if (o) {
                    const float* f = (const float*)((BYTE*)o + 0xB0);
                    from[0] = f[0]; from[1] = f[1]; from[2] = f[2]; fromOk = 1;
                    const float dx = from[0] - hit[0], dy = from[1] - hit[1], dz = from[2] - hit[2];
                    dist = sqrtf(dx * dx + dy * dy + dz * dz);
                }
            }
            used = maxd;
            if (g_cfgHitRange >= 0) { used = g_cfgHitRange ? g_cfgHitRange * 100.0f : -1.0f; *slot = used; }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { has = 0; slot = NULL; }

    void* r = g_realEffSel(self, edx, a1, a2, a3, a4, a5);

    if (slot && g_cfgHitRange >= 0) { __try { *slot = maxd; } __except(EXCEPTION_EXECUTE_HANDLER) {} }
    if (has) {
        const LONG n = InterlockedIncrement(&g_effSelN);
        const int pass = on > 0 && (used < 0.0f || dist <= used);
        if (n <= 40 || n % 25 == 0)
            ShimLog("effect selector #%ld (%p): physx choice max_dist %.0f cm%s, PhysX on %d, measured from %s(%.0f %.0f %.0f) "
                    "to the hit (%.0f %.0f %.0f) = %.0f cm -> %s", n, self, maxd,
                    g_cfgHitRange >= 0 ? (g_cfgHitRange ? " (PhysXHitRange: as set)" : " (PhysXHitRange 0: any distance)") : "",
                    on, a5 ? (fromOk ? "" : "nothing ") : "no point given ", from[0], from[1], from[2],
                    hit[0], hit[1], hit[2], dist, pass ? "PHYSX EFFECT" : "the plain effect");
    }
    return r;
}

static BOOL InstallEffSelHook() {
    if (!g_grawBase) return FALSE;
    BYTE* target = (BYTE*)(g_grawBase + GRAW_RVA_EFFSEL);
    static const BYTE expect[7] = { 0x83, 0xEC, 0x10, 0x53, 0x8B, 0x59, 0x44 };   /* sub esp,10 / push ebx / mov ebx,[ecx+44] */
    for (int i = 0; i < 7; i++)
        if (target[i] != expect[i]) {
            ShimLog("effect selector hook: unexpected code at 0x%08X -- skipped", (DWORD)target);
            return FALSE;
        }
    BYTE* tramp = (BYTE*)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return FALSE;
    memcpy(tramp, target, 7);
    tramp[7] = 0xE9;
    *(DWORD*)(tramp + 8) = (DWORD)(target + 7) - (DWORD)(tramp + 12);
    g_realEffSel = (PFN_EffSel)tramp;
    DWORD oldProtect;
    if (!VirtualProtect(target, 7, PAGE_EXECUTE_READWRITE, &oldProtect)) { g_realEffSel = NULL; return FALSE; }
    target[0] = 0xE9;
    *(DWORD*)(target + 1) = (DWORD)Hook_EffSel - (DWORD)(target + 5);
    target[5] = 0x90; target[6] = 0x90;
    VirtualProtect(target, 7, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), target, 7);
    ShimLog("effect selector hook installed at 0x%08X (PhysXHitRange %d%s; DustFall %d, DustFallSize x%.1f)", (DWORD)target, g_cfgHitRange,
            g_cfgHitRange < 0 ? ": the game's own" : g_cfgHitRange ? " m" : ": any distance", g_cfgDustFall, g_cfgDustFallSize);
    return TRUE;
}

/* GRAW 1.35 pools these placed rubble and litter units. Their records contain
 * linear spawn/despawn radii in cm. The pooled update squares or compares these
 * values itself. The non-pooled spawner has a different layout and is left alone. */
static const char* const GroundDebrisBrushes[] = {
    "b_debris_bricks", "b_debris_half_brick", "b_debris_pipe", "b_debris_stone", "b_debris_stone2",
    "b_trash_coffemug", "b_trash_colacan", "b_trash_crushed_colacan", "b_trash_crushed_soda",
    "b_trash_soda", "b_trash_take_away",
    "flyer_00_var00", "flyer_00_var01", "flyer_00_var02", "flyer_01_var00", "flyer_01_var01", "flyer_01_var02"
};
static const DWORD GRAW_RVA_POOL_TYPE = 0x1502A0;
static const DWORD GRAW_RVA_IDSTRING_TEXT = 0x00A000;
typedef float* (__thiscall *PFN_PoolType)(void* types, const DWORD* id);
typedef const BYTE* (__thiscall *PFN_IdStringText)(const DWORD* id);

static int GroundDebrisBrushIndex(const BYTE* stringObject) {
    const DWORD length = *(const DWORD*)(stringObject + 20);
    const DWORD capacity = *(const DWORD*)(stringObject + 24);
    if (length < 12 || length > 24 || capacity < length) return -1;
    const char* name = capacity < 16 ? (const char*)stringObject + 4 : *(const char* const*)(stringObject + 4);
    if (!name || (memcmp(name, "b_debris_", 9) != 0 && memcmp(name, "b_trash_", 8) != 0 && memcmp(name, "flyer_", 6) != 0))
        return -1;
    for (int i = 0; i < _countof(GroundDebrisBrushes); i++)
        if (strlen(GroundDebrisBrushes[i]) == length && memcmp(name, GroundDebrisBrushes[i], length) == 0) return i;
    return -1;
}

static void RaiseGroundDebrisRange(float* radii, int brush) {
    const float in = radii[0], out = radii[1];
    const float target = 100.0f * g_cfgGroundDebrisRange;
    static bool reported[_countof(GroundDebrisBrushes)] = {};
    const bool valid = in > 0.0f && out >= in && out <= 100000.0f;
    if (valid && in < target) {
        radii[0] = target;
        radii[1] = fmaxf(out, target + 300.0f);
    }
    if (!reported[brush] || (valid && in != radii[0])) {
        reported[brush] = true;
        ShimLog("ground debris pool: %s %.1f/%.1f m -> %.1f/%.1f m%s", GroundDebrisBrushes[brush],
                in / 100.0f, out / 100.0f, radii[0] / 100.0f, radii[1] / 100.0f,
                valid ? "" : " (missing or invalid stock distances)");
    }
}

static float* __fastcall Hook_GroundDebrisType(void* types, void*, const DWORD* id) {
    auto getType = (PFN_PoolType)(g_grawBase + GRAW_RVA_POOL_TYPE);
    float* radii = getType(types, id);
    __try {
        auto getText = (PFN_IdStringText)(g_grawBase + GRAW_RVA_IDSTRING_TEXT);
        const int brush = GroundDebrisBrushIndex(getText(id));
        if (brush >= 0) RaiseGroundDebrisRange(radii, brush);
    } __except(EXCEPTION_EXECUTE_HANDLER) { }
    return radii;
}

static void InstallGroundDebrisRange() {
    if (!g_cfgGroundDebrisRange || !g_grawBase) return;
    const DWORD sites[] = {0x1503A3, 0x150D87, 0x151137, 0x151B8D};  /* add, single viewer, multiple viewers, despawn */
    const BYTE stringCode[] = {0x8B, 0x01, 0x8B, 0x15, 0x44, 0x40, 0xBC, 0};
    BYTE* text = (BYTE*)(g_grawBase + GRAW_RVA_IDSTRING_TEXT);
    DWORD protect[_countof(sites)];
    int ready = 0;
    __try {
        if (memcmp(text, stringCode, sizeof(stringCode)) == 0) {
            for (; ready < _countof(sites); ready++) {
                BYTE* call = (BYTE*)(g_grawBase + sites[ready]);
                if (call[0] != 0xE8 || sites[ready] + 5 + *(DWORD*)(call + 1) != GRAW_RVA_POOL_TYPE ||
                    !VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, protect + ready)) break;
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { }
    if (ready == _countof(sites)) for (DWORD site : sites) {
        BYTE* call = (BYTE*)(g_grawBase + site);
        *(DWORD*)(call + 1) = (DWORD)Hook_GroundDebrisType - (DWORD)(call + 5);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
    }
    /* Several sites share a page. Restore protection in reverse acquisition order. */
    const bool installed = ready == _countof(sites);
    while (ready > 0) {
        --ready;
        DWORD unused;
        VirtualProtect((void*)(g_grawBase + sites[ready]), 5, protect[ready], &unused);
    }
    if (installed) ShimLog("ground debris pool: minimum range %d m (GRAW 1.35)", g_cfgGroundDebrisRange);
    else ShimLog("ground debris pool: executable checks failed, keeping stock distances");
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
 * setParticlesWriteData (fluid vtable idx 9). Snapshot the authored settings here. */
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
    if (d) {
        f->gx = SafeReadF(d + FD_LEGACY_ACCEL + 0);
        f->gy = SafeReadF(d + FD_LEGACY_ACCEL + 4);
        f->gz = SafeReadF(d + FD_LEGACY_ACCEL + 8);
        f->effect = {
            SafeReadU(d + FD_MAXPARTICLES), SafeReadU(d + FD_SIM_METHOD),
            SafeReadF(d + FD_REST_PPM), SafeReadF(d + FD_REST_DENSITY), SafeReadF(d + FD_KERNEL_RADIUS),
            SafeReadF(d + FD_STIFFNESS), SafeReadF(d + FD_VISCOSITY), SafeReadF(d + FD_DAMPING),
            SafeReadF(d + FD_STATIC_ADHESION), SafeReadF(d + FD_DYNAMIC_ADHESION),
            SafeReadF(d + FD_STATIC_RESTITUTION), SafeReadF(d + FD_DYNAMIC_RESTITUTION)
        };
    }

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

/* ── PhysX 2.8.3 real-fluid backend (v45) ───────────────────────────
 * Verified in a standalone probe: 2.8.3 creates and steps CPU fluids.
 * ABI (no SDK headers; RE + probe verified):
 *   NpCreatePhysicsSDK(0x02080300, alloc, stream, desc!=NULL, err!=NULL)
 *   SDK vt[4] createScene, vt[5] releaseScene
 *   Scene vt[126] createFluid, [127] releaseFluid, [140] simulate, [142] fetchResults
 *   NxSceneDesc 0xA4: gravity@0, maxTimestep@0x2C, maxIter@0x30, simType@0x40,
 *     groundPlane@0x44 (plane y=0, normal +Y), flags@0x4C (0 = synchronous)
 *   NxFluidDesc 0x15C: initialParticleData@0, maxParticles@0x40, ..., flags@0x13C
 *   NxParticleData 0x40 (no maxParticles): numPtr@0 pos@4 vel@8 life@0xC dens@0x10
 *     id@0x14 flag@0x18 normal@0x1C, strides @0x20.. in the same order.
 * The 2.8 scene is Y-up (its ground plane is y=0); GRAW is Z-up. Local frame:
 *   local = (worldX - blastX, worldZ - floorZ, worldY - blastY). */
#define VT28(o,i) ((*(void***)(o))[i])
#define U28(p,o)  (*(DWORD*)((BYTE*)(p)+(o)))
#define F28(p,o)  (*(float*)((BYTE*)(p)+(o)))
typedef void*   (__cdecl    *PFN28_Create)(DWORD, void*, void*, const void*, DWORD*);
typedef void*   (__fastcall *PFN28_Make)(void*, void*, const void*);
typedef void    (__fastcall *PFN28_Release)(void*, void*, void*);
typedef void    (__fastcall *PFN28_Sim)(void*, void*, float);
typedef BYTE    (__fastcall *PFN28_Fetch)(void*, void*, DWORD, DWORD, DWORD*);

/* NxUserOutputStream for 2.8: routes PhysX messages into PhysXShim.log */
class Shim28Stream {
public:
    virtual void reportError(int code, const char* msg, const char* file, int line) {
        ShimLog("  [physx28 err %d] %s (%s:%d)", code, msg ? msg : "", file ? file : "", line);
    }
    virtual int reportAssertViolation(const char* msg, const char* file, int line) {
        ShimLog("  [physx28 assert] %s (%s:%d)", msg ? msg : "", file ? file : "", line);
        return 0;   /* continue */
    }
    virtual void print(const char* msg) { ShimLog("  [physx28] %s", msg ? msg : ""); }
};
static Shim28Stream g28Stream;
static HMODULE g28Core  = NULL;
static void*   g28Sdk   = NULL;
static int     g28State = 0;    /* 0 untried, 1 ready, -1 unavailable */
static bool    g28GpuAvailable = false;
static const DWORD F28_FLUID_HARDWARE = 0x10;         /* NX_FF_HARDWARE */

/* Load PhysX 2.8.3 alongside GRAW's 2.3.3 core. Called lazily from the game
 * thread (never from DllMain). */
/* v48c (probe14/15): the end-of-burst clean-up (fluid release ~1.9 ms, empty scene
 * ~1.4 ms) runs on a worker thread. PhysX 2.8 lets threads use DIFFERENT scenes at
 * once, but refuses SDK-level calls (create/releaseScene: "WriteLock is still
 * acquired") while any scene is busy on another thread. So the worker only releases
 * the fluid and box actors (holding g28SdkLock, which createScene also takes), and
 * the empty scene goes into a pool for the next blast instead of being released. */
#define F28_POOL_MAX   32
#define F28_RELQ       64
static CRITICAL_SECTION g28SdkLock, g28PoolLock;
static void*  g28Pool[F28_POOL_MAX];  static int g28nPool = 0;
static void*  g28Orphan[F28_POOL_MAX]; static int g28nOrphan = 0;   /* pool full: main releases */
static struct Burst28* volatile g28Q[F28_RELQ];
static volatile LONG g28Qh = 0, g28Qt = 0;
static HANDLE g28Worker = NULL, g28Evt = NULL;
static volatile LONG g28Created = 0, g28Reused = 0, g28Cleaned = 0;
static DWORD WINAPI Release28Worker(void*);
static void Sdk28Ready();               /* v60: finish every step in flight before an SDK-level call */
static int  AnyFly28();

/* v50: cooked convex slope pieces. Cooking uses the installed 2.8.3 PhysXCooking.dll
 * (probe16: 0.06 ms per 8-point piece). Creating and releasing a convex mesh are
 * SDK-level calls, so -- like createScene -- they only happen while no burst is
 * mid-step (the tick collects every step first) and under g28SdkLock (the clean-up
 * worker). Meshes of released pieces wait in g28MeshQ for the next tick. */
typedef bool (__cdecl *PFN28_CookInit)(void*, void*);
typedef bool (__cdecl *PFN28_CookCvx)(const void*, void*);
static PFN28_CookCvx g28Cook = NULL, g28CookTriangles = NULL;
#define F28_MESHQ 8192   /* v69: 4096 -> 8192 (a level-triangle burst frees 300-400 prisms) */
struct ReleasedMesh28 { void* mesh; bool triangle; };
static ReleasedMesh28 g28MeshQ[F28_MESHQ];
static int g28nMeshQ = 0; static LONG g28MeshLost = 0;
static CRITICAL_SECTION g28MeshLock;
class Mem28Stream {                 /* NxStream (2.8): dtor, read x6, store x6 */
public:
    BYTE* d; DWORD n, cap; mutable DWORD rp;
    Mem28Stream() : d(NULL), n(0), cap(0), rp(0) {}
    virtual ~Mem28Stream() { if (d) HeapFree(GetProcessHeap(), 0, d); }
    virtual BYTE  readByte()  const { BYTE v;  readBuffer(&v, 1); return v; }
    virtual WORD  readWord()  const { WORD v;  readBuffer(&v, 2); return v; }
    virtual DWORD readDword() const { DWORD v; readBuffer(&v, 4); return v; }
    virtual float readFloat() const { float v; readBuffer(&v, 4); return v; }
    virtual double readDouble() const { double v; readBuffer(&v, 8); return v; }
    virtual void  readBuffer(void* b, DWORD k) const { if (rp + k <= n) memcpy(b, d + rp, k); else memset(b, 0, k); rp += k; }
    virtual Mem28Stream& storeByte(BYTE v)    { return storeBuffer(&v, 1); }
    virtual Mem28Stream& storeWord(WORD v)    { return storeBuffer(&v, 2); }
    virtual Mem28Stream& storeDword(DWORD v)  { return storeBuffer(&v, 4); }
    virtual Mem28Stream& storeFloat(float v)  { return storeBuffer(&v, 4); }
    virtual Mem28Stream& storeDouble(double v){ return storeBuffer(&v, 8); }
    virtual Mem28Stream& storeBuffer(const void* b, DWORD k) {
        if (n + k > cap) {
            DWORD nc = cap ? cap * 2 : 1024; while (nc < n + k) nc *= 2;
            BYTE* nd = d ? (BYTE*)HeapReAlloc(GetProcessHeap(), 0, d, nc) : (BYTE*)HeapAlloc(GetProcessHeap(), 0, nc);
            if (!nd) return *this;
            d = nd; cap = nc;
        }
        memcpy(d + n, b, k); n += k; return *this;
    }
};
static void QueueMesh28(void* m, bool triangle = false) {
    if (!m) return;
    EnterCriticalSection(&g28MeshLock);
    if (g28nMeshQ < F28_MESHQ) g28MeshQ[g28nMeshQ++] = {m, triangle};
    else InterlockedIncrement(&g28MeshLost);
    LeaveCriticalSection(&g28MeshLock);
}
/* Game thread, no burst mid-step: release the meshes of released pieces. */
static void DrainMeshes28() {
    if (!g28Cook || !g28nMeshQ) return;
    if (AnyFly28() && g28nMeshQ < F28_MESHQ / 2) return;    /* v60: a step is still running -- next tick */
    Sdk28Ready();
    ReleasedMesh28 list[F28_MESHQ]; int n;
    EnterCriticalSection(&g28MeshLock);
    n = g28nMeshQ; memcpy(list, g28MeshQ, n * sizeof(list[0])); g28nMeshQ = 0;
    LeaveCriticalSection(&g28MeshLock);
    EnterCriticalSection(&g28SdkLock);
    __try {
        for (int i = 0; i < n; i++) {
            const int slot = list[i].triangle ? 9 : 19;  /* releaseTriangleMesh / releaseConvexMesh */
            ((PFN28_Release)VT28(g28Sdk, slot))(g28Sdk, NULL, list[i].mesh);
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { ShimLog("  PhysX 2.8.3: exception releasing collision meshes"); }
    LeaveCriticalSection(&g28SdkLock);
}
static void Scene28Desc(BYTE* sd) {           /* every burst scene is identical (so they pool) */
    ZeroMemory(sd, 0xA4);
    F28(sd, 0x04) = -WORLD_GRAVITY;          /* local -Y = world -Z */
    F28(sd, 0x2C) = 1.0f / g_cfgStepRate;    /* fixed substep duration */
    U28(sd, 0x30) = (8 * g_cfgStepRate + 59) / 60;  /* retain the v75 catch-up window */
    U28(sd, 0x40) = 0 /* SW */;
    U28(sd, 0x44) = 1 /* ground plane at local y=0 (safety net) */;
    U28(sd, 0x4C) = 0x4 /* v50: NX_SF_SIMULATE_SEPARATE_THREAD -- steps run during the game's frame */;
    U28(sd, 0x58) = 2; U28(sd, 0x68) = 2; U28(sd, 0x74) = 2;
    U28(sd, 0x80) = 5; U28(sd, 0x84) = 4; U28(sd, 0x8C) = 100; U28(sd, 0xA0) = 32;
}

static void* OpenSdk28(PFN28_Create create, bool gpu, DWORD* err) {
    const DWORD desc[16] = {0x10000, 256, 2048, 0,
        gpu ? 2u /* PER_SCENE_BATCHING */ : 1u /* NO_HARDWARE */,
        gpu ? 32u : 0u, gpu ? 0xffffffffu : 0u};
    __try { return create(0x02080300, NULL, &g28Stream, desc, err); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

static BOOL Init28() {
    if (g28State) return g28State > 0;
    g28State = -1;
    char common[MAX_PATH], core[MAX_PATH];
    strncpy(common, g_enginePath, MAX_PATH - 1); common[MAX_PATH - 1] = 0;
    char* slash = strrchr(common, '\\');
    if (slash) *slash = 0;                                    /* ...\PhysX */
    strncat(common, "\\Common\\cudart32_65.dll", MAX_PATH - strlen(common) - 1);
    _snprintf(core, MAX_PATH, "%s\\v2.8.3\\PhysXCore.dll", g_enginePath);
    core[MAX_PATH - 1] = 0;

    /* 2.8.3 statically imports cudart32_65.dll (even for CPU use); pre-load
     * it by full path so we don't have to change the process DLL search path. */
    if (!LoadLibraryA(common))
        ShimLog("PhysX 2.8.3: could not pre-load %s (%lu)", common, GetLastError());
    g28Core = LoadLibraryA(core);
    if (!g28Core || g28Core == g_hPhysXCore) {
        ShimLog("PhysX 2.8.3: load failed (%lu) -- using built-in debris sim", GetLastError());
        g28Core = NULL;
        return FALSE;
    }
    PFN28_Create create = (PFN28_Create)GetProcAddress(g28Core, "NpCreatePhysicsSDK");
    if (!create) { ShimLog("PhysX 2.8.3: no NpCreatePhysicsSDK export"); return FALSE; }
    DWORD err = 0;
    if (g_cfgGpu) {
        g28Sdk = OpenSdk28(create, true, &err);
        if (g28Sdk) {
            typedef DWORD (__fastcall *GetHardwareVersion)(void*, void*);
            __try { g28GpuAvailable = ((GetHardwareVersion)VT28(g28Sdk, 31))(g28Sdk, NULL) != 0; }
            __except(EXCEPTION_EXECUTE_HANDLER) {}
        }
        ShimLog("PhysX 2.8.3 GPU fluids: %s", g28GpuAvailable ? "hardware available" : "unavailable, using CPU");
    }
    if (!g28Sdk) g28Sdk = OpenSdk28(create, false, &err);
    if (!g28Sdk) { ShimLog("PhysX 2.8.3: SDK creation failed (err=%lu)", err); return FALSE; }
    ShimLog("PhysX 2.8.3 loaded at 0x%08X (2.3.3 core at 0x%08X), SDK 0x%08X",
            (DWORD)g28Core, (DWORD)g_hPhysXCore, (DWORD)g28Sdk);
    g28State = 1;
    InitializeCriticalSection(&g28SdkLock); InitializeCriticalSection(&g28PoolLock);
    InitializeCriticalSection(&g28MeshLock);
#if F28_SLOPE_CONVEX
    {   /* v50: cooking for convex slope pieces (else slopes stay tilted boxes) */
        char ck[MAX_PATH];
        _snprintf(ck, MAX_PATH, "%s\\v2.8.3\\PhysXCooking.dll", g_enginePath); ck[MAX_PATH - 1] = 0;
        HMODULE hc = LoadLibraryA(ck);
        PFN28_CookInit ci = hc ? (PFN28_CookInit)GetProcAddress(hc, "NxInitCooking") : NULL;
        PFN28_CookCvx cc = hc ? (PFN28_CookCvx)GetProcAddress(hc, "NxCookConvexMesh") : NULL;
        BOOL ok = FALSE;
        __try { ok = ci && cc && ci(NULL, &g28Stream); } __except(EXCEPTION_EXECUTE_HANDLER) { ok = FALSE; }
        if (ok) {
            g28Cook = cc;
            g28CookTriangles = (PFN28_CookCvx)GetProcAddress(hc, "NxCookTriangleMesh");
        }
        ShimLog("PhysX 2.8.3 cooking %s: %s", ck, ok ? "ready -- slopes become cooked convex pieces" : "UNAVAILABLE -- slopes stay tilted boxes");
    }
#endif
    g28Evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    g28Worker = g28Evt ? CreateThread(NULL, 0, Release28Worker, NULL, 0, NULL) : NULL;
    if (g28Worker) SetThreadPriority(g28Worker, THREAD_PRIORITY_BELOW_NORMAL);
    {   /* pre-warm the pool: the first blasts never wait on the worker for createScene */
        BYTE sd[0xA4];
        for (int i = 0; i < 3; i++) {
            Scene28Desc(sd);
            void* sc = NULL;
            __try { sc = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, NULL, sd); } __except(EXCEPTION_EXECUTE_HANDLER) { sc = NULL; }
            if (sc) g28Pool[g28nPool++] = sc;
        }
    }
    ShimLog("PhysX 2.8.3: clean-up worker %s, scene pool up to %d", g28Worker ? "started" : "FAILED (staged release on the game thread)", F28_POOL_MAX);
    return TRUE;
}

/* Floor height for the 2.8 ground plane: five vertical engine raycasts
 * (centre + 4 offsets) and a majority vote, so a blast on a wall (whose
 * centre ray can report the impact height) still finds the real floor. */
static char g_floorRays[128];   /* raw ray results of the last Floor28 call, for the log */

/* v47m: the game's own vertical ground probes use this slot mask (raylearn log,
 * v47e); with the all-slots default, the floor rays hit the explosion's flying
 * rigid chunks (v47l log: 0.95 0.35 0.20 1.03 1.54 on a road at -0.1). */
#define F28_GROUND_SLOT 0x0000000800208002ui64
#define F28_LOS_SLOT    0x000000080333A000ui64   /* the game's horizontal (AI sight) rays */
static int g_floorMask28 = 0;     /* 1 = the last Floor28 used the ground mask */
static float Floor28Mask(float ox, float oy, float oz, float fallback, int* nHits, unsigned __int64 mask);
static float Floor28(float ox, float oy, float oz, float fallback, int* nHits) {
    float z = Floor28Mask(ox, oy, oz, fallback, nHits, F28_GROUND_SLOT);
    g_floorMask28 = 1;
    if (*nHits >= 3) return z;
    g_floorMask28 = 0;
    return Floor28Mask(ox, oy, oz, fallback, nHits, 0);
}
static float Floor28Mask(float ox, float oy, float oz, float fallback, int* nHits, unsigned __int64 mask) {
    static const float off[5][2] = { {0,0}, {0.75f,0}, {-0.75f,0}, {0,0.75f}, {0,-0.75f} };
    float z[5]; int n = 0, pos = 0;
    g_floorRays[0] = 0;
    for (int i = 0; i < 5; i++) {
        /* v47h: a blast reported slightly INSIDE a roof/floor (v47g log: blast 10.7 m,
         * roof 11.17 m) still counts that surface, if it faces up -- otherwise
         * the debris dropped to the street 10 m below. */
        float hp[3], hn[3], hz = 0.0f;
        g_slotMask = mask;
        int hit = GrawRaySeg(ox + off[i][0], oy + off[i][1], oz + 0.6f,
                             ox + off[i][0], oy + off[i][1], oz - 1000.0f, hp, hn);
        g_slotMask = 0;
        if (hit) hz = hp[2];
        if (pos < 100)
            pos += _snprintf(g_floorRays + pos, sizeof(g_floorRays) - pos,
                             hit ? "%.2f " : "miss ", hz);
        if (hit && (hz <= oz + 0.05f || (hz <= oz + 0.55f && hn[2] > 0.5f)))
            z[n++] = hz;
    }
    *nHits = n;
    if (n == 0) return fallback;
    int best = 0, bestCount = 0;
    for (int i = 0; i < n; i++) {
        int c = 0;
        for (int j = 0; j < n; j++) if (fabsf(z[j] - z[i]) < 0.25f) c++;
        if (c > bestCount || (c == bestCount && z[i] > z[best])) { best = i; bestCount = c; }
    }
    return z[best];
}

static void Free28(Burst28* f) {
    CardWallFree28(f);
    free(f->emBoxes28); f->emBoxes28 = NULL; f->nEmBoxes28 = 0;
    free(f->mFilteredBake28); f->mFilteredBake28 = NULL;
    CardGroundFree28(f->mGroundWork28);
    f->mGroundWork28 = NULL;
    if (f->fluid28 || f->scene28) EnterCriticalSection(&g28SdkLock);
    __try {
        if (f->fluid28 && f->scene28)
            ((PFN28_Release)VT28(f->scene28, 127))(f->scene28, NULL, f->fluid28);
        if (f->scene28 && g28Sdk)
            ((PFN28_Release)VT28(g28Sdk, 5))(g28Sdk, NULL, f->scene28);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  PhysX 2.8.3: exception releasing fluid/scene");
    }
    if (f->fluid28 || f->scene28) LeaveCriticalSection(&g28SdkLock);
    f->fluid28 = NULL; f->scene28 = NULL;
    f->nChunk28 = 0;                                   /* v51: twins went with the scene */
    for (int i = 0; i < f->nRec28 && f->rec28; i++) { QueueMesh28(f->rec28[i].mesh, f->rec28[i].triangleMesh); f->rec28[i].mesh = NULL; }   /* v50 */
    void* bufs[] = { f->pos28, f->vel28, f->lifeOut28, f->densityOut28, f->id28, f->contactFlags28, f->contactNormals28,
                     f->age28, f->maxLife28, f->gz28, f->gq28, f->gok28,
                     f->frz28, f->fp28, f->slowT28, f->vRef28, f->settledMotion28, f->drawFloor28, f->drawFall28 };
    for (void* buf : bufs) if (buf) HeapFree(GetProcessHeap(), 0, buf);
    f->drawFloor28 = NULL;
    f->drawFall28 = NULL;
    f->lifeOut28 = f->densityOut28 = NULL;
    f->contactFlags28 = NULL; f->contactNormals28 = NULL;
    f->pos28 = f->vel28 = f->age28 = f->maxLife28 = f->gz28 = f->gq28 = NULL;
    f->id28 = NULL; f->gok28 = NULL;
    f->frz28 = NULL; f->fp28 = f->slowT28 = f->vRef28 = NULL;          /* v72 */
    f->settledMotion28 = NULL;
    if (f->rec28) HeapFree(GetProcessHeap(), 0, f->rec28);
    f->rec28 = NULL; f->nRec28 = f->capRec28 = 0;
    free(f->mTri28); f->mTri28 = NULL; f->mNTri28 = 0;               /* v69 */
    free(f->mOrd28); f->mOrd28 = NULL; free(f->mPolyD28); f->mPolyD28 = NULL;
    LmGridFree(&f->mGrid28); LmMergedFree(&f->mMerged28); f->mNPoly28 = 0;
    free(f->mShp28); f->mShp28 = NULL; free(f->mShpV28); f->mShpV28 = NULL; f->mNShp28 = 0;   /* v70 */
}

static void* Alloc28(size_t bytes) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes); }

/* ── Walls & objects for the 2.8 fluid (v47) ─────────────────────────
 * GRAW's level geometry isn't in any PhysX scene, so each explosion maps
 * its surroundings with engine raycasts and builds invisible static boxes
 * in the fluid's scene (probe5/probe6 verified: the fluid collides with
 * static boxes, and box rotations are stored row-major):
 *   - floor & objects: downward rays on a grid; the ground plane drops to
 *     the lowest ground found, everything higher becomes solid columns
 *     (kerbs, steps, cars, crates), merged along rows;
 *   - walls: horizontal rays in many directions at several heights; each
 *     hit becomes a thin box aligned with the surface (also covers tall
 *     buildings whose tops the downward rays start inside).
 * 2.8.3 ABI: Scene vt[7] createActor(const NxActorDesc&) ret 4.
 *   NxActorDesc (no vtable): globalPose NxMat34 @0, body @0x30 (NULL =
 *   static), density @0x34, dominanceGroup u16 @0x3E (0 for static),
 *   compartment @0x50, type @0x54 (1 = shape list), shapes NxArray @0x58.
 *   NxShapeDesc is a C++ object (SDK calls isValid via vtable [2]). */
#define F28_WALLS            1
#define F28_MAP_MID_R        7.0f    /* v48g: 1 m cells to here, then 2 m cells out to the radius */
#define F28_MAP_RADIUS      14.0f    /* map this far around the blast (m)          */
#define F28_MAP_CELL         0.5f    /* fine grid spacing near the blast (m)       */
#define F28_MAP_FINE_R       3.0f    /* beyond this, 1 m cells (2x2 fine) -- half the boxes (probe9) */
#define F28_MAP_UP           6.0f    /* downward rays start this far above blast (balconies up to ~6 m) */
#define F28_MAP_DOWN        12.0f    /* ...down to here; the 2.8 ground plane (a safety net) sits
                                        there, deep enough for debris falling off a roof to the street */
#define F28_WALL_DIRS        48      /* horizontal ray directions                  */
#define F28_WALL_BANDS       4       /* heights 0.3/1.1/2.0/3.0 m, each +-0.5 m -> walls to 3.5 m */
#define F28_WALL_BANDS_MAX   7       /* + blast height -1/0/+1 m for blasts high on a wall (v47i) */
#define F28_WALL_REFLECT_D   1.5f    /* burst aimed away from a wall closer than this (probe10) */
#define F28_WALL_RANGE      13.0f
#define F28_MAP_SYNC_PAD     0.8f    /* up front: cells within ballR + this of the spawn ball (v47l) */
#define F28_PLANE_BELOW      0.03f   /* v48h: 2.8 plane this far under the lowest ground nearby */
/* v48i: objects (car, crate: top F28_OBJ_MIN..F28_OBJ_MAX above the floor, within
 * F28_OBJ_R of the blast) are scanned at half the cell size, so their boxes follow the
 * body instead of sticking out past a sloped bonnet. Ray-built collision uses the
 * static fluid response, like the fixed geometry in the bake. */
#define F28_OBJ_MIN          0.30f
#define F28_OBJ_MAX          3.00f
#define F28_OBJ_R            6.0f
#define F28_MAP_RAYS_FRAME   48      /* engine rays per frame for the rest (~3 ms) */
#define F28_SLOPE_NZ         0.985f  /* ground tilted more than ~10 deg -> tilted slab */
#define F28_SLOPE_MIN_NZ     0.5f    /* ...up to 60 deg (steeper = a step/column)  */
#define F28_OVERHANG_CHECK   0.25f   /* raised surfaces get checked for open space beneath */
#define F28_OVERHANG_GAP     1.2f    /* clearance under it that makes it a balcony/overhang */
#define F28_MAX_LAYERS       4       /* stacked layers walked per cell (roof, hanging block, balcony...) */
#define F28_DYN_FRICTION     0.10f   /* the game's adhesion on moving chunk contacts */
#define F28_CACHE_SLOTS      4       /* recent scans kept for repeat hits (v47l)                    */
#define F28_CACHE_SECS       20.0f
#define F28_CACHE_DIST       2.0f    /* reuse a scan for a blast this close to it (m)               */
#define F28_RELEASE_PER_FRAME 100    /* box actors released per frame when a burst ends             */
#define F28_RECHECK_PASSES   2       /* re-ray cells near the blast at ~0.3 s / ~0.75 s (v47m)        */
#define F28_RECHECK_R        3.5f

#pragma pack(push, 4)
class Box28Desc {                      /* stand-in for the SDK's NxBoxShapeDesc */
public:
    virtual ~Box28Desc() {}                            /* [0] */
    virtual void setToDefault() {}                     /* [1] */
    virtual bool isValid() const { return true; }      /* [2] */
    virtual DWORD checkValid() const { return 0; }     /* [3] */
    DWORD type;               /* +0x04 NX_SHAPE_BOX = 2 */
    float localPose[12];      /* +0x08 3x3 rotation (row-major), then translation */
    DWORD shapeFlags;         /* +0x38 */
    WORD  group, materialIndex;  /* +0x3C, +0x3E */
    void* ccdSkeleton;        /* +0x40 */
    float density, mass, skinWidth;  /* +0x44.. */
    void* userData;           /* +0x50 */
    const char* name;         /* +0x54 */
    DWORD groupsMask[4];      /* +0x58 */
    DWORD nonInteractingCompartmentTypes;  /* +0x68 */
    float dims[3];            /* +0x6C half extents */
};
#pragma pack(pop)
static Box28Desc g_box28;     /* reused for every box: createActor copies it */


/* Ray type / slot mask used for walls/objects (0 = not found -> ctor default). */
static unsigned __int64 g_mapType = 0;
static unsigned __int64 g_mapSlot = 0;
static int g_surveyDone = 0;

/* Ray-type masks the game itself resolves by name and keeps in globals
 * (graw.exe, found from the resolver call sites of 0x58A950):
 *   0xB75768 / 0xB75770 = "camera", 0xB7D864 = "body", 0xBE0E1C = "sound".
 * The query's 64-bit ray_type is filled from two separately resolved
 * 32-bit masks (low dword +0x08, high dword +0x0C; see 0x58F7F0/0x58FCB2),
 * so a single bit can't express what the game uses: v47c's sweep over all
 * 64 single bits hit nothing horizontally. */
#define GRAW_VA_MASK_CAMERA  0xB75768
#define GRAW_VA_MASK_CAMERA2 0xB75770
#define GRAW_VA_MASK_BODY    0xB7D864
#define GRAW_VA_MASK_SOUND   0xBE0E1C

static DWORD ReadGameMask(DWORD va) {
    if (!g_grawBase) return 0;
    return SafeReadU((const void*)(g_grawBase - 0x400000 + va));   /* VAs assume base 0x400000 */
}

/* One-off survey (first explosion of the session): try the game's own
 * named ray-type masks (and combinations, in both halves of the field)
 * with 36 horizontal rays at 1.1 m; log what each hits, and use the best
 * one for walls/objects. */
static void SurveyRayTypes28(float ox, float oy, float floorZ) {
    g_surveyDone = 1;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    DWORD cam = ReadGameMask(GRAW_VA_MASK_CAMERA), cam2 = ReadGameMask(GRAW_VA_MASK_CAMERA2);
    DWORD body = ReadGameMask(GRAW_VA_MASK_BODY), snd = ReadGameMask(GRAW_VA_MASK_SOUND);
    ShimLog("  raytype masks from the game: camera=0x%08X camera2=0x%08X body=0x%08X sound=0x%08X",
            cam, cam2, body, snd);
    DWORD any = cam | cam2 | body | snd;
    struct { const char* name; unsigned __int64 v; } cand[] = {
        { "default",               0 },
        { "camera",                cam },
        { "camera2",               cam2 },
        { "body",                  body },
        { "sound",                 snd },
        { "camera|body|sound",     any },
        { "camera (high)",         (unsigned __int64)cam  << 32 },
        { "body (high)",           (unsigned __int64)body << 32 },
        { "sound (high)",          (unsigned __int64)snd  << 32 },
        { "all (both halves)",     ((unsigned __int64)any << 32) | any },
        { "sound low|camera high", ((unsigned __int64)cam << 32) | snd },
        { "camera low|sound high", ((unsigned __int64)snd << 32) | cam },
        { "0xFFFFFFFF low",        0xFFFFFFFFui64 },
        { "0xFFFFFFFF high",       0xFFFFFFFF00000000ui64 },
    };
    const float z = floorZ + 1.1f;
    int best = -1, bestHits = 0, defHits = 0; float bestAvg = 1e30f, bestNear = 0;
    for (int c = 0; c < (int)(sizeof(cand) / sizeof(cand[0])); c++) {
        if (c > 0 && cand[c].v == 0) continue;          /* mask not available */
        g_rayType = cand[c].v;
        int hits = 0; float sum = 0, mn = 1e30f;
        for (int k = 0; k < 36; k++) {
            float a = k * (6.2831853f / 36), p[3];
            if (GrawRaySeg(ox, oy, z, ox + cosf(a) * F28_WALL_RANGE, oy + sinf(a) * F28_WALL_RANGE, z, p, NULL)) {
                float d = sqrtf((p[0] - ox) * (p[0] - ox) + (p[1] - oy) * (p[1] - oy));
                hits++; sum += d; if (d < mn) mn = d;
            }
        }
        if (c == 0) defHits = hits;
        if (hits) ShimLog("  raytype survey: %-22s 0x%016I64X -> %2d/36 hits, nearest %.2f m, avg %.2f m",
                          cand[c].name, cand[c].v, hits, mn, sum / hits);
        else      ShimLog("  raytype survey: %-22s 0x%016I64X -> no hits", cand[c].name, cand[c].v);
        if (c > 0 && (hits > bestHits || (hits == bestHits && hits > 0 && sum / hits < bestAvg))) {
            best = c; bestHits = hits; bestAvg = hits ? sum / hits : 1e30f; bestNear = mn;
        }
    }
    g_rayType = 0;
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    if (best > 0 && bestHits > defHits) g_mapType = cand[best].v;
    ShimLog("  raytype survey done in %.0f ms: default %d/36; best \"%s\" %d/36 (nearest %.2f m) -> walls/objects use %s",
            (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, defHits,
            best > 0 ? cand[best].name : "-", bestHits, bestNear,
            g_mapType ? "it" : "the default (nothing better found)");
}

/* ── Progressive walls/objects/incline mapping (v47g) ────────────────
 * Cells are mapped nearest-first: those around the spawn ball at creation,
 * the rest F28_MAP_RAYS_FRAME engine rays per frame (probe8: static boxes
 * added while the fluid is already simulating still collide). Each cell:
 *   - downward ray -> first surface;
 *   - if that surface is raised (> F28_OVERHANG_CHECK above the blast floor),
 *     ray again from just under it; if there's real ground well below and an
 *     upward ray finds the surface's UNDERSIDE (normal pointing down), it's a
 *     balcony/overhang: keep it as a floating slab, the ground goes below it;
 *   - inclined ground (normal tilted > ~10 deg) gets a TILTED slab whose top
 *     face is the surface plane (probe8: particles rest ~2 mm above it), with
 *     a flat column underneath; flat ground gets a flat-topped column.
 * The 2.8 ground plane is only a safety net, F28_MAP_DOWN below the floor. */
/* Cell layout (v47h): 0.5 m cells within F28_MAP_FINE_R, 1 m cells (aligned
 * 2x2 blocks of the fine grid, so no gaps/overlaps) further out; all sorted
 * nearest-first. */
#define F28_MAP_RC   ((int)(F28_MAP_RADIUS / F28_MAP_CELL))
typedef struct { float dx, dy, size; } Cell28;
static Cell28 g_cells28[(2 * F28_MAP_RC + 4) * (2 * F28_MAP_RC + 4)];
static int    g_nCells28 = 0;

static void BuildCellOrder28() {
    if (g_nCells28) return;
    const float R = F28_MAP_RADIUS, c = F28_MAP_CELL;
    const int MS = F28_MAP_RC / 4 + 1;
    int n = 0;
    /* v48g: 2 m cells (4x4 fine, aligned) beyond F28_MAP_MID_R out to F28_MAP_RADIUS */
    for (int Mj = -MS; Mj <= MS; Mj++) for (int Mi = -MS; Mi <= MS; Mi++) {
        float Bx = (4 * Mi + 1.5f) * c, By = (4 * Mj + 1.5f) * c;
        if (Bx * Bx + By * By > F28_MAP_MID_R * F28_MAP_MID_R) {
            if (Bx * Bx + By * By > R * R) continue;
            g_cells28[n].dx = Bx; g_cells28[n].dy = By; g_cells28[n].size = 4.0f * c; n++;
            continue;
        }
        for (int bj = 0; bj < 2; bj++) for (int bi = 0; bi < 2; bi++) {
            const int mi = 2 * Mi + bi, mj = 2 * Mj + bj;
            /* block = fine cells i in {2mi, 2mi+1}, j in {2mj, 2mj+1} */
            float bx = (2 * mi + 0.5f) * c, by = (2 * mj + 0.5f) * c;
            if (bx * bx + by * by > F28_MAP_FINE_R * F28_MAP_FINE_R) {
                g_cells28[n].dx = bx; g_cells28[n].dy = by; g_cells28[n].size = 2.0f * c; n++;
            } else {
                for (int sj = 0; sj < 2; sj++) for (int si = 0; si < 2; si++) {
                    float x = (2 * mi + si) * c, y = (2 * mj + sj) * c;
                    g_cells28[n].dx = x; g_cells28[n].dy = y; g_cells28[n].size = c; n++;
                }
            }
        }
    }
    for (int a = 1; a < n; a++) {                      /* insertion sort by distance */
        Cell28 t = g_cells28[a];
        float d = t.dx * t.dx + t.dy * t.dy;
        int b = a - 1;
        while (b >= 0 && g_cells28[b].dx * g_cells28[b].dx + g_cells28[b].dy * g_cells28[b].dy > d) {
            g_cells28[b + 1] = g_cells28[b]; b--;
        }
        g_cells28[b + 1] = t;
    }
    g_nCells28 = n;
}

/* Boxes near the blast made during Create28 (spawn checks), and walls found
 * at the blast height (spawn push / burst aim). */
#define SBOX28_MAX 256
static int    g_kind28 = 0;                /* 0 column, 1 slope (kinematic), 2 slab, 3 wall */
static int    g_cell28 = -1;               /* cell index of the boxes being made (-1 = walls/replay) */
static SBox28 g_sbox28[SBOX28_MAX];
static int    g_nSBox28 = 0, g_recSBox28 = 0;
static WallHit28 g_whit28[WHIT28_MAX];
static int       g_nWHit28 = 0;

/* v47l: slope pieces are KINEMATIC actors, so the fluid uses its *dynamic*
 * collision parameters on them (low adhesion: debris slides down roofs and
 * ramps) and its static ones everywhere else (high adhesion: settles on
 * flat ground). probe13: 30 deg slide 0.18 -> 1.44 m in 2 s, flat unchanged.
 * NxBodyDesc (2.8): massLocalPose@0 inertia@30 mass@3C linVel@40 angVel@4C
 * wakeUp@58 linDamp@5C angDamp@60 maxAngVel@64 CCD@68 flags@6C sleepLin@70
 * sleepAng@74 solverIter@78 sleepEnergy@7C sleepDamp@80 contactReport@84. */
static BYTE g_body28[0x88];
static int  g_body28Init = 0;
static void InitBody28() {
    if (g_body28Init) return;
    ZeroMemory(g_body28, sizeof(g_body28));
    F28(g_body28, 0x00) = 1.0f; F28(g_body28, 0x10) = 1.0f; F28(g_body28, 0x20) = 1.0f;
    F28(g_body28, 0x30) = 1.0f; F28(g_body28, 0x34) = 1.0f; F28(g_body28, 0x38) = 1.0f; F28(g_body28, 0x3C) = 1.0f;
    F28(g_body28, 0x58) = 0.4f; F28(g_body28, 0x60) = 0.05f; F28(g_body28, 0x64) = -1.0f;
    U28(g_body28, 0x6C) = 0x80 | 0x100;                       /* KINEMATIC | VISUALIZATION */
    F28(g_body28, 0x70) = -1.0f; F28(g_body28, 0x74) = -1.0f; U28(g_body28, 0x78) = 4;
    F28(g_body28, 0x7C) = -1.0f; F28(g_body28, 0x80) = 0.0f; F28(g_body28, 0x84) = 3.4e38f;
    g_body28Init = 1;
}

/* One actor in this burst's scene (local Y-up frame); kind = g_kind28. `shape` is a
 * filled-in shape desc; c/h/rot are recorded (for a convex piece: its bounding box). */
static int g_noSBox28 = 0;   /* v69: a level-triangle prism no spawn point can be in (flat ground at/below the floor) */
static int AddActor28(Burst28* f, void* shape, const float c[3], const float h[3], const float* rot,
                      void* mesh, const float* cvTop, float thick, bool triangleMesh = false,
                      bool kinematic = false) {
    static const float I[9] = { 1,0,0, 0,1,0, 0,0,1 };
    BYTE ad[0x70];
    void* shapes[1] = { shape };
    ZeroMemory(ad, sizeof(ad));
    F28(ad, 0x00) = 1.0f; F28(ad, 0x10) = 1.0f; F28(ad, 0x20) = 1.0f;   /* identity pose */
    U28(ad, 0x54) = 1;                                                /* shape-list desc */
    U28(ad, 0x58) = (DWORD)&shapes[0]; U28(ad, 0x5C) = (DWORD)&shapes[1]; U28(ad, 0x60) = (DWORD)&shapes[1];
    if (kinematic) { InitBody28(); U28(ad, 0x30) = (DWORD)g_body28; }
    void* a = NULL;
    __try { a = ((PFN28_Make)VT28(f->scene28, 7))(f->scene28, NULL, ad); }
    __except(EXCEPTION_EXECUTE_HANDLER) { a = NULL; }
    if (!a && kinematic) {
        U28(ad, 0x30) = 0;
        __try { a = ((PFN28_Make)VT28(f->scene28, 7))(f->scene28, NULL, ad); }
        __except(EXCEPTION_EXECUTE_HANDLER) { a = NULL; }
    }
    if (!a) { f->mFail28++; QueueMesh28(mesh, triangleMesh); return 0; }
    f->mBoxes28++;
    SBox28 r;
    memcpy(r.c, c, 12); memcpy(r.h, h, 12); memcpy(r.r, rot ? rot : I, 36);
    r.kind = g_kind28; r.actor = a; r.cell = g_cell28;
    r.mesh = mesh; r.cvx = cvTop != NULL; r.thick = thick; r.triangleMesh = triangleMesh;
    if (cvTop) memcpy(r.cv, cvTop, sizeof(r.cv)); else ZeroMemory(r.cv, sizeof(r.cv));
    if (f->nRec28 >= f->capRec28) {                  /* every box: scan cache + staged release */
        int nc = f->capRec28 ? f->capRec28 * 2 : 512;
        SBox28* nr = f->rec28 ? (SBox28*)HeapReAlloc(GetProcessHeap(), 0, f->rec28, nc * sizeof(SBox28))
                              : (SBox28*)HeapAlloc(GetProcessHeap(), 0, nc * sizeof(SBox28));
        if (nr) { f->rec28 = nr; f->capRec28 = nc; }
    }
    if (f->nRec28 < f->capRec28) f->rec28[f->nRec28++] = r;
    else QueueMesh28(mesh, triangleMesh);             /* can't track it: never leak the mesh */
    if (g_recSBox28 && !g_noSBox28 && g_nSBox28 < SBOX28_MAX) {
        float hm = h[0] > h[1] ? h[0] : h[1]; if (h[2] > hm) hm = h[2];
        if (sqrtf(c[0] * c[0] + c[2] * c[2]) - hm < 3.5f) g_sbox28[g_nSBox28++] = r;   /* near the blast */
    }
    return 1;
}

/* v120b: GPU fluids report no static contact on box shapes (gpu-fluid-probe: 0% on a box,
 * full contact on convexes, triangle meshes and the ground plane), and the settle code needs
 * that contact. With [Debris] Gpu on, a box is cooked as a convex of its 8 corners, posed
 * exactly like the box. NULL mesh = not available (the caller adds the plain box). */
static void* BoxConvex28(const float h[3]) {
    if (!g_cfgGpu || !g28GpuAvailable || !g28Cook || g_cfgStyle != 2) return NULL;
    float p[24];
    for (int k = 0; k < 8; k++) {
        p[k * 3] = k & 1 ? h[0] : -h[0]; p[k * 3 + 1] = k & 2 ? h[1] : -h[1]; p[k * 3 + 2] = k & 4 ? h[2] : -h[2];
    }
    BYTE cd[0x1C]; ZeroMemory(cd, sizeof(cd));
    U28(cd, 0x00) = 8; U28(cd, 0x08) = 12; U28(cd, 0x10) = (DWORD)p; U28(cd, 0x18) = 0x4;   /* NX_CF_COMPUTE_CONVEX */
    void* mesh = NULL;
    Mem28Stream st;
    Sdk28Ready();
    EnterCriticalSection(&g28SdkLock);
    __try {
        if (g28Cook(cd, &st)) mesh = ((PFN28_Make)VT28(g28Sdk, 18))(g28Sdk, NULL, &st);   /* createConvexMesh */
    } __except(EXCEPTION_EXECUTE_HANDLER) { mesh = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    return mesh;
}

static int AddBox28(Burst28* f, const float c[3], const float h[3], const float* rot) {
    static const float I[9] = { 1,0,0, 0,1,0, 0,0,1 };
    Box28Desc* s = &g_box28;
    if (void* hull = BoxConvex28(h)) {
        s->type = 5;                                  /* NX_SHAPE_CONVEX, posed like the box */
        memcpy(s->localPose, rot ? rot : I, 36);
        s->localPose[9] = c[0]; s->localPose[10] = c[1]; s->localPose[11] = c[2];
        s->shapeFlags = 8; s->group = 0; s->materialIndex = 0; s->ccdSkeleton = NULL;
        s->density = 1.0f; s->mass = -1.0f; s->skinWidth = -1.0f; s->userData = NULL; s->name = NULL;
        ZeroMemory(s->groupsMask, sizeof(s->groupsMask)); s->nonInteractingCompartmentTypes = 0;
        *(void**)&s->dims[0] = hull; *(DWORD*)&s->dims[1] = 0; s->dims[2] = 0.0f;
        if (AddActor28(f, s, c, h, rot, hull, NULL, 0.0f)) { f->mGpuBoxHulls28++; return 1; }
        return 0;                                     /* AddActor28 queued the hull for release */
    }
    s->type = 2;
    memcpy(s->localPose, rot ? rot : I, 36);
    s->localPose[9] = c[0]; s->localPose[10] = c[1]; s->localPose[11] = c[2];
    s->shapeFlags = 8; s->group = 0; s->materialIndex = 0; s->ccdSkeleton = NULL;
    s->density = 1.0f; s->mass = -1.0f; s->skinWidth = -1.0f; s->userData = NULL; s->name = NULL;
    ZeroMemory(s->groupsMask, sizeof(s->groupsMask)); s->nonInteractingCompartmentTypes = 0;
    s->dims[0] = h[0]; s->dims[1] = h[1]; s->dims[2] = h[2];
    return AddActor28(f, s, c, h, rot, NULL, NULL, 0.0f);
}

/* v50: a cooked convex slope piece. top = its 4 top corners (local Y-up), the bottom
 * the same `thick` lower; c/h/rot = its bounding box for the spawn checks. 0 = failed
 * (the caller then makes the v49 tilted box). NxConvexShapeDesc (2.8): the shape-desc
 * base as for a box, meshData@0x6C, meshFlags@0x70. */
static int AddConvex28(Burst28* f, const float top[12], float thick, const float c[3], const float h[3], const float* rot) {
    if (!g28Cook) return 0;
    float p[24];
    for (int k = 0; k < 4; k++) {
        p[k * 3] = top[k * 3]; p[k * 3 + 1] = top[k * 3 + 1]; p[k * 3 + 2] = top[k * 3 + 2];
        p[12 + k * 3] = top[k * 3]; p[12 + k * 3 + 1] = top[k * 3 + 1] - thick; p[12 + k * 3 + 2] = top[k * 3 + 2];
    }
    BYTE cd[0x1C]; ZeroMemory(cd, sizeof(cd));
    U28(cd, 0x00) = 8; U28(cd, 0x08) = 12; U28(cd, 0x10) = (DWORD)p; U28(cd, 0x18) = 0x4;   /* NX_CF_COMPUTE_CONVEX */
    void* mesh = NULL;
    Mem28Stream st;
    Sdk28Ready();                                                                 /* v60 */
    EnterCriticalSection(&g28SdkLock);
    __try {
        if (g28Cook(cd, &st)) mesh = ((PFN28_Make)VT28(g28Sdk, 18))(g28Sdk, NULL, &st);   /* createConvexMesh */
    } __except(EXCEPTION_EXECUTE_HANDLER) { mesh = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    if (!mesh) { f->mCvxFail28++; return 0; }
    static Box28Desc d;                              /* reused as the convex shape desc */
    static const float I[9] = { 1,0,0, 0,1,0, 0,0,1 };
    d.type = 5;                                       /* NX_SHAPE_CONVEX */
    memcpy(d.localPose, I, 36); d.localPose[9] = d.localPose[10] = d.localPose[11] = 0.0f;
    d.shapeFlags = 8; d.group = 0; d.materialIndex = 0; d.ccdSkeleton = NULL;
    d.density = 1.0f; d.mass = -1.0f; d.skinWidth = -1.0f; d.userData = NULL; d.name = NULL;
    ZeroMemory(d.groupsMask, sizeof(d.groupsMask)); d.nonInteractingCompartmentTypes = 0;
    *(void**)&d.dims[0] = mesh;                       /* meshData  @0x6C */
    *(DWORD*)&d.dims[1] = 0;                          /* meshFlags @0x70 */
    if (!AddActor28(f, &d, c, h, rot, mesh, top, thick)) return 0;
    f->mCvx28++;
    return 1;
}

/* v67/v68: a ground height snapped onto the levels this burst already uses (within
 * F28_FLAT_SNAP), else added as a new level. Flat column tops AND slope-piece corners go
 * through it, so a kerb ramp's foot meets the road boxes beside it exactly (v67 left a
 * lip of up to 4 cm there: debris sliding down piled up in a line at the kerb base). */
static float SnapLevel28(Burst28* f, float z) {
    int best = -1; float bd = F28_FLAT_SNAP;
    for (int i = 0; i < f->nLvl28; i++) { float d = fabsf(z - f->lvl28[i]); if (d <= bd) { bd = d; best = i; } }
    if (best >= 0) { if (z != f->lvl28[best]) f->mSnap28++; return f->lvl28[best]; }
    if (f->nLvl28 < 64) f->lvl28[f->nLvl28++] = z;
    return z;
}

/* v50: surface height at a cell corner (world X,Y), near `pred` (the cell's own
 * plane there). Neighbouring cells share corners, so their pieces meet without steps.
 * Returns rays used. */
static int SlopeCorner28(Burst28* f, float wx, float wy, float pred, float* z) {
    for (int i = 0; i < f->nCorner28; i++)
        if (fabsf(f->corner28[i][0] - wx) < 0.01f && fabsf(f->corner28[i][1] - wy) < 0.01f &&
            fabsf(f->corner28[i][2] - pred) < 0.6f) { *z = f->corner28[i][2]; return 0; }   /* v51: same layer only */
    float p[3], n[3];
    *z = pred;
    if (GrawRaySeg(wx, wy, pred + 0.5f, wx, wy, pred - 0.5f, p, n) && n[2] > 0.3f && fabsf(p[2] - pred) < 0.35f) *z = p[2];
    *z = SnapLevel28(f, *z);                                                       /* v68 */
    if (f->nCorner28 < 256) {
        f->corner28[f->nCorner28][0] = wx; f->corner28[f->nCorner28][1] = wy; f->corner28[f->nCorner28][2] = *z;
        f->nCorner28++;
    }
    f->mCornerRays28++;
    return 1;
}

/* v50/v51: a cooked convex piece for the sloped surface of cell (dx,dy) at height gz
 * (world) with normal gn: its 4 top corners are the surface sampled at the cell
 * corners (shared with neighbouring cells on the same layer), `thick` deep. c/h/rot
 * = the v49 tilted box, kept as its bounding box. Returns 1 if made; *zmin = the
 * lowest top corner (world). */
static int ConvexSlope28(Burst28* f, float dx, float dy, float cell, float gz, const float gn[3], float thick,
                         const float c[3], const float h[3], const float* rot, int* rays, float* zmin) {
    if (!g28Cook || gn[2] <= 0.3f) return 0;
    const float wx = f->o28x + dx, wy = f->o28y + dy, hc = cell * 0.5f;
    float top[12]; *zmin = 1e30f;
    for (int k = 0; k < 4; k++) {
        const float ox = (k == 1 || k == 2) ? hc : -hc, oy = (k >= 2) ? hc : -hc;
        const float pred = gz - (gn[0] * ox + gn[1] * oy) / gn[2];
        float cz;
        *rays += SlopeCorner28(f, wx + ox, wy + oy, pred, &cz);
        top[k * 3] = dx + ox; top[k * 3 + 1] = cz - f->o28z; top[k * 3 + 2] = dy + oy;
        if (cz < *zmin) *zmin = cz;
    }
    return AddConvex28(f, top, thick, c, h, rot);
}

/* Axes for a box whose +Y face is the surface with world normal gn, if that
 * surface is an incline (else 0). */
static int SlopeFrame28(const float gn[3], float cell, float rot[9], float u[3], float* drop, float* hw) {
    float nl = sqrtf(gn[0] * gn[0] + gn[1] * gn[1] + gn[2] * gn[2]);
    if (nl < 0.5f) return 0;
    u[0] = gn[0] / nl; u[1] = gn[2] / nl; u[2] = gn[1] / nl;          /* world Z-up -> local Y-up */
    if (u[1] >= F28_SLOPE_NZ || u[1] < F28_SLOPE_MIN_NZ) return 0;
    /* ex = local +X projected onto the surface, ey = normal, ez = ex x ey */
    float ex[3] = { 1.0f - u[0] * u[0], -u[0] * u[1], -u[0] * u[2] };
    float el = sqrtf(ex[0] * ex[0] + ex[1] * ex[1] + ex[2] * ex[2]);
    ex[0] /= el; ex[1] /= el; ex[2] /= el;
    float ez[3] = { ex[1] * u[2] - ex[2] * u[1], ex[2] * u[0] - ex[0] * u[2], ex[0] * u[1] - ex[1] * u[0] };
    float tanT = sqrtf(1.0f - u[1] * u[1]) / u[1];
    *drop = cell * 0.71f * tanT;                                      /* surface drop to the cell corner */
    *hw = cell * 0.75f / u[1]; if (*hw > cell * 1.5f) *hw = cell * 1.5f;   /* covers the corners up to 60 deg */
    rot[0] = ex[0]; rot[1] = u[0]; rot[2] = ez[0];
    rot[3] = ex[1]; rot[4] = u[1]; rot[5] = ez[1];
    rot[6] = ex[2]; rot[7] = u[2]; rot[8] = ez[2];
    return 1;
}

/* Map one grid cell centred (dx,dy) from the blast, `cell` metres wide.
 * Returns rays used. */
static int MapCellOne28(Burst28* f, float dx, float dy, float cell, int idx, int allowSplit);
static int MapCell28(Burst28* f, float dx, float dy, float cell, int idx) {
    return MapCellOne28(f, dx, dy, cell, idx, 1);
}
static int MapCellOne28(Burst28* f, float dx, float dy, float cell, int idx, int allowSplit) {
    const float wx = f->o28x + dx, wy = f->o28y + dy;
    float p1[3], n1[3];
    int rays = 1, meshSurface = 0;
    g_cell28 = idx;
    if (!GrawRaySeg(wx, wy, f->mTop28, wx, wy, f->rayBot28, p1, n1)) {
        if (MeshCellCovered28(f, dx, dy, idx, 0, 0.0f)) return rays;     /* v69: the triangles have ground here */
        /* v48g: a miss left a HOLE the debris fell through (v48f log: 33-36 of 238 cells
         * for street-level blasts, whose rays start only F28_MAP_UP above the street --
         * inside buildings / thick overhead structures, which report nothing). Retry:
         * (1) a short ray from just above the floor (the street under an overhead
         * structure), (2) one from far above (a roof: the cell is inside a building),
         * (3) else fill the hole with ground at the floor height. Never rechecked. */
        f->cellHas28[idx] = 3;
        rays++;
        if (GrawRaySeg(wx, wy, f->mFloor28 + 1.0f, wx, wy, f->mFloor28 - 3.0f, p1, n1)) {
            f->mLow28++;
        } else {
            /* v48h: NOT a ray from far above -- in v48g that found overhead structures
             * (29-46 cells a blast) whose space the game's rays treat as solid down to
             * the street, and built tall columns there: the band debris fell through.
             * The game's own chunks land there, so there IS a floor: put it at the
             * blast's floor height. */
            f->mMiss28++;
            p1[0] = wx; p1[1] = wy; p1[2] = f->mFloor28; n1[0] = 0.0f; n1[1] = 0.0f; n1[2] = 1.0f;
        }
        f->cellTop28[idx] = p1[2];
    } else {
        {   /* v51: the first surface is one of the game's flying chunks (moving: it was turned
             * into a phantom column until the recheck) -- ray again from under it */
            float cb;
            if (ChunkHit28(p1[0], p1[1], p1[2], &cb)) {
                float p2[3], n2[3];
                rays++; f->mChunkSkip28++;
                if (GrawRaySeg(wx, wy, cb - 0.05f, wx, wy, f->rayBot28, p2, n2)) { memcpy(p1, p2, 12); memcpy(n1, n2, 12); }
            }
        }
        meshSurface = MeshCellCovered28(f, dx, dy, idx, 1, p1[2]);
        const float rise = p1[2] - f->mFloor28;
        if (meshSurface && rise <= F28_OVERHANG_CHECK) return rays;
        if (!meshSurface) { f->cellHas28[idx] = 1; f->cellTop28[idx] = p1[2]; }
        /* v48i: an object (car, crate...) near the blast: four half-size cells instead */
        if (!meshSurface && allowSplit && rise > F28_OBJ_MIN && rise < F28_OBJ_MAX && dx * dx + dy * dy < F28_OBJ_R * F28_OBJ_R) {
            const BYTE has = f->cellHas28[idx]; const float topSave = f->cellTop28[idx];
            const float q = cell * 0.25f;
            for (int k = 0; k < 4; k++)
                rays += MapCellOne28(f, dx + ((k & 1) ? q : -q), dy + ((k & 2) ? q : -q), cell * 0.5f, idx, 0);
            f->cellHas28[idx] = has; f->cellTop28[idx] = topSave;   /* recheck keeps the centre ray */
            f->mSplit28++;
            g_cell28 = -1;
            return rays;
        }
    }
    float gz = p1[2], gn[3] = { n1[0], n1[1], n1[2] };
    /* v47k: walk down through STACKED layers (roof, a block hanging under it,
     * balconies...). Every layer with open space beneath becomes a floating
     * slab (tilted, like a slope, if its top is inclined -- sloped roofs);
     * only the bottom surface gets a ground column. The layer's underside is
     * found either directly (the ray from inside reports it, normal down) or
     * by an upward ray from the next surface. */
    for (int layer = 0; layer < F28_MAX_LAYERS && gz > f->mFloor28 + F28_OVERHANG_CHECK; layer++) {
        const float top = gz;
        float p2[3], n2[3], under = 0.0f, nextZ = 0.0f, nn[3] = { 0, 0, 1 };
        int haveUnder = 0, haveNext = 0;
        rays++;
        if (!GrawRaySeg(wx, wy, top - 0.05f, wx, wy, f->rayBot28, p2, n2)) break;      /* nothing below */
        if (n2[2] < -0.3f) {                         /* this layer's underside, from inside */
            under = p2[2]; haveUnder = 1;
            float p3[3], n3[3];
            rays++;
            if (GrawRaySeg(wx, wy, under - 0.05f, wx, wy, f->rayBot28, p3, n3) && n3[2] > 0.3f) {
                nextZ = p3[2]; nn[0] = n3[0]; nn[1] = n3[1]; nn[2] = n3[2]; haveNext = 1;
            }
        } else if (n2[2] > 0.3f) {                   /* the next surface down */
            nextZ = p2[2]; nn[0] = n2[0]; nn[1] = n2[1]; nn[2] = n2[2]; haveNext = 1;
            float p3[3], n3[3];
            rays++;
            if (GrawRaySeg(wx, wy, nextZ + 0.05f, wx, wy, top + 0.01f, p3, n3) && n3[2] < -0.3f) {
                under = p3[2]; haveUnder = 1;
            }
        }
        if (!haveUnder || !haveNext || under - nextZ < F28_OVERHANG_GAP) break;    /* solid down to it */
        if (meshSurface) {   /* the upper surface is covered, but the street below may not be */
            gz = nextZ; memcpy(gn, nn, sizeof(gn));
            meshSurface = MeshHasSurface28(f, wx, wy, gz);
            continue;
        }
        g_cell28 = idx;
        if (under > top - 0.05f) under = top - 0.05f;
        float rot[9], u[3], drop, hw;
        if (SlopeFrame28(gn, cell, rot, u, &drop, &hw)) {
            float T = 0.5f * (top - under); if (T < 0.05f) T = 0.05f; if (T > 0.5f) T = 0.5f;
            float c[3] = { dx - u[0] * T, top - f->o28z - u[1] * T, dy - u[2] * T };
            float h[3] = { hw, T, hw };
            g_kind28 = 1;
            float zmin;
            int made = 0;
#if F28_SLOPE_CONVEX
            made = ConvexSlope28(f, dx, dy, cell, top, gn, 2.0f * T, c, h, rot, &rays, &zmin);   /* v51: sloped roofs too */
            if (made) f->mRoofCvx28++;
#endif
            if (!made) AddBox28(f, c, h, rot);
        } else {
            float c[3] = { dx, (top + under) * 0.5f - f->o28z, dy };
            float h[3] = { cell * 0.5f, (top - under) * 0.5f, cell * 0.5f };
            g_kind28 = 2; AddBox28(f, c, h, NULL);
        }
        f->mOver28++;
        gz = nextZ; memcpy(gn, nn, sizeof(gn));
        meshSurface = MeshHasSurface28(f, wx, wy, gz);
    }
    if (dx == 0.0f && dy == 0.0f) f->mSurf28 = gz <= f->mBlastZ28 + 0.55f ? gz : f->mFloor28;
    if (meshSurface) { g_cell28 = -1; return rays; }

    g_cell28 = idx;
    float colTop = gz;
    {
        float rot[9], u[3], drop, hw;
        if (SlopeFrame28(gn, cell, rot, u, &drop, &hw)) {
            /* incline: tilted slab whose top face is the surface plane, column below */
            float T = 0.5f * (drop + 0.15f);
            float c[3] = { dx - u[0] * T, gz - f->o28z - u[1] * T, dy - u[2] * T };
            float h[3] = { hw, T, hw };
            g_kind28 = 1;
            int made = 0;
#if F28_SLOPE_CONVEX
            /* v50: a convex piece whose top corners are the surface sampled at this cell's
             * corners, shared with its neighbours: no steps or ridges between pieces
             * (probe16: 2.5x more debris slides past a bend in a slope) */
            float zmin;
            if (ConvexSlope28(f, dx, dy, cell, gz, gn, drop + 0.15f, c, h, rot, &rays, &zmin)) { made = 1; colTop = zmin - 0.05f; }
#endif
            if (!made) { AddBox28(f, c, h, rot); colTop = gz - drop - 0.05f; }
            f->mSlopes28++;
        }
    }
    if (colTop == gz) colTop = SnapLevel28(f, colTop);   /* v67: a flat top (not under a slope piece) */
    float topL = colTop - f->o28z;
    if (topL > 0.5f * F28_PLANE_BELOW) {  /* includes a flat floor 3 cm above the safety plane */
        float c[3] = { dx, (topL - 0.5f) * 0.5f, dy };
        float h[3] = { cell * 0.5f, (topL + 0.5f) * 0.5f, cell * 0.5f };
        g_kind28 = 0; AddBox28(f, c, h, NULL);
        f->mCols28++;
    }
    g_cell28 = -1;
    return rays;
}

/* Wall ray heights within 1.1 m of the blast (bit mask over mBands28). */
static unsigned NearBands28(const Burst28* f) {
    const float refZ = f->mBlastZ28 > f->mFloor28 ? f->mBlastZ28 : f->mFloor28;
    unsigned m = 0;
    for (int b = 0; b < f->mNBands28; b++) if (fabsf(f->mBands28[b] - refZ) <= 1.1f) m |= 1u << b;
    return m;
}

/* One wall direction k, the heights in `mask`: hits on the same face (similar
 * distance and normal) at neighbouring heights merge into one tall box.
 * Directions k % 4 == 0 at the near-blast heights are mapped up front (they
 * give the spawn push and burst aim). Returns rays used. */
static int IsSyncWall28(int k) { return (k & 3) == 0; }
/* A ray-only wall must block the game's own horizontal sight queries. The
 * broad default query also sees collision used for other purposes. */
static int WallRay28(float x0, float y0, float x1, float y1, float z, float* p, float* n) {
    const unsigned __int64 savedMask = g_slotMask;
    g_slotMask = F28_LOS_SLOT;
    const int hit = GrawRaySeg(x0, y0, z, x1, y1, z, p, n);
    g_slotMask = savedMask;
    return hit;
}
/* Confirm the same face near a fallback box's proposed edge. A single ray can hit
 * the end of a post or overhang and does not establish a solid wall beyond it. */
static bool WallFace28(float x, float y, float z, float nx, float ny) {
    float p[3], n[3];
    return WallRay28(x + nx * 0.20f, y + ny * 0.20f,
                     x - nx * 0.20f, y - ny * 0.20f, z, p, n)
        && n[0] * nx + n[1] * ny > 0.85f
        && fabsf((p[0] - x) * nx + (p[1] - y) * ny) < 0.08f;
}
/* The colonnade bake contains a pair of vertical faces across the open paving.
 * World bounds are from the matching captured bake. The face pair below is
 * required before any correction applies, so other maps keep their geometry. */
static const float kWalkwayFaceX28[] = { -105.25f, -104.75f };
static const float kWalkwayFaceMinY28 = -260.50f;
static const float kWalkwayOpenY28 = -259.90f;
static const float kWalkwayFaceMaxY28 = -255.75f;
static const float kWalkwayTolerance28 = 0.025f;
static bool WalkwayWallRay28(const Burst28* f, float x, float y, float nx) {
    return f->mesh28 && f->mOpenWalkway28 && fabsf(nx) > 0.95f
        && y >= kWalkwayOpenY28 && y <= kWalkwayFaceMaxY28 + kWalkwayTolerance28
        && (fabsf(x - kWalkwayFaceX28[0]) < 0.06f || fabsf(x - kWalkwayFaceX28[1]) < 0.06f);
}
static float WallHalfWidth28(float distance) {
    return fmaxf(0.2f, distance * (3.14159265f / F28_WALL_DIRS) * 1.15f + 0.05f);
}

/* The game's debris effect bakes its own collision within its 6 m mirror radius.
 * The shim supplements the floor there, but a ray-only wall could seal an opening
 * the bake leaves clear. Check the full proposed proxy, including its thickness. */
static bool WallOverlapsBake28(const Burst28* f, float x, float y, float z, float nx, float ny,
                               float halfWidth, float halfHeight) {
    if (!f->mesh28 || !f->mSoup28) return false;
    const float dx = x - f->mSoupOrigin28[0], dy = y - f->mSoupOrigin28[1];
    const float along = fmaxf(0.0f, fabsf(-dx * ny + dy * nx) - halfWidth);
    const float normal = fmaxf(0.0f, fabsf(dx * nx + dy * ny) - 0.30f);
    const float vertical = fmaxf(0.0f, fabsf(z - f->mSoupOrigin28[2]) - halfHeight);
    const float mirrorRadius = 6.0f;
    return along * along + normal * normal + vertical * vertical <= mirrorRadius * mirrorRadius;
}
static int MapWallDir28(Burst28* f, int k, unsigned mask) {
    g_cell28 = -(100 + k);
    float a = k * (6.2831853f / F28_WALL_DIRS);
    float ux = cosf(a), uy = sinf(a), ox = f->o28x, oy = f->o28y;
    const int nb = f->mNBands28;
    const unsigned nearM = NearBands28(f);
    int   hit[F28_WALL_BANDS_MAX], rays = 0;
    float P[F28_WALL_BANDS_MAX][3], N[F28_WALL_BANDS_MAX][2], D[F28_WALL_BANDS_MAX];
    for (int b = 0; b < nb; b++) {
        hit[b] = 0;
        if (!(mask & (1u << b))) continue;
        float z = f->mBands28[b], p[3], n[3];
        rays++;
        if (k < 48 && b < 8) f->wallD28[k][b] = -1.0f;
        if (!WallRay28(ox, oy, ox + ux * F28_WALL_RANGE, oy + uy * F28_WALL_RANGE, z, p, n)) continue;
        float nl = sqrtf(n[0] * n[0] + n[1] * n[1]);
        if (nl < 0.5f) continue;                              /* floor/ceiling, not a wall */
        P[b][0] = p[0]; P[b][1] = p[1]; P[b][2] = z;
        N[b][0] = n[0] / nl; N[b][1] = n[1] / nl;
        D[b] = sqrtf((p[0] - ox) * (p[0] - ox) + (p[1] - oy) * (p[1] - oy));
        if (WalkwayWallRay28(f, p[0], p[1], N[b][0])
            || WallOverlapsBake28(f, p[0], p[1], z, N[b][0], N[b][1], WallHalfWidth28(D[b]), 0.5f)) {
            f->mSoupWallSkip28++;
            continue;
        }
        hit[b] = 1;
        if (k < 48 && b < 8 && f->wallD28[k][b] <= 0.0f) f->wallD28[k][b] = D[b] > 0.01f ? D[b] : 0.01f;
        if (nearM & (1u << b)) {                               /* a wall at the blast height */
            if (D[b] < f->mNearest28) { f->mNearest28 = D[b]; f->mWallNX28 = N[b][0]; f->mWallNY28 = N[b][1]; }
            if (g_recSBox28 && g_nWHit28 < WHIT28_MAX) {
                WallHit28* w = &g_whit28[g_nWHit28++];
                w->px = p[0]; w->py = p[1]; w->nx = N[b][0]; w->ny = N[b][1]; w->d = D[b];
            }
        }
    }
    for (int b0 = 0; b0 < nb; ) {
        if (!hit[b0]) { b0++; continue; }
        int b1 = b0;
        while (b1 + 1 < nb && hit[b1 + 1] && fabsf(D[b1 + 1] - D[b0]) < 0.2f
               && N[b1 + 1][0] * N[b0][0] + N[b1 + 1][1] * N[b0][1] > 0.9f) b1++;
        float px = 0, py = 0, d = 0;
        for (int b = b0; b <= b1; b++) { px += P[b][0]; py += P[b][1]; d += D[b]; }
        float m = 1.0f / (b1 - b0 + 1);
        px *= m; py *= m; d *= m;
        float nx = N[b0][0], ny = N[b0][1];
        if (f->mesh28) {                                     /* v69: a wall in the triangles needs no box */
            int cov = 1;
            for (int b = b0; b <= b1 && cov; b++) cov = MeshCoversWall28(f, P[b][0], P[b][1], P[b][2], ux, uy);
            if (cov) { f->mMeshWalls28++; b0 = b1 + 1; continue; }
            f->mMeshWallMiss28++;
        }
        float zlo = P[b0][2] - 0.5f, zhi = P[b1][2] + 0.5f;
        const float wd = WallHalfWidth28(d);
        if (WallOverlapsBake28(f, px, py, (zlo + zhi) * 0.5f, nx, ny, wd, (zhi - zlo) * 0.5f)) {
            f->mSoupWallSkip28 += b1 - b0 + 1;
            b0 = b1 + 1;
            continue;
        }
        const float bandZ = P[b0][2], nearFloor = f->mFloor28 + 0.07f;
        /* A confirmed band can hang over an opening. Give the ground-level
         * box only the width that can be verified at the height it would block. */
        float spanZ = bandZ;
        if (zlo < nearFloor) {
            rays++;
            if (WallFace28(px, py, nearFloor, nx, ny)) spanZ = nearFloor;
            else zlo = bandZ - 0.10f;
        }
        const float sideNeg = WallFace28(px + ny * wd, py - nx * wd, spanZ, nx, ny) ? wd : 0.08f;
        const float sidePos = WallFace28(px - ny * wd, py + nx * wd, spanZ, nx, ny) ? wd : 0.08f;
        rays += 2;
        const float mid = (sidePos - sideNeg) * 0.5f;
        /* box axes in the local Y-up frame: a0 = wall normal, a1 = up, a2 = along the wall */
        float rot[9] = { nx, 0, -ny,   0, 1, 0,   ny, 0, nx };
        float c[3] = { px - nx * 0.15f - ny * mid - ox, (zlo + zhi) * 0.5f - f->o28z,
                       py - ny * 0.15f + nx * mid - oy };
        float h[3] = { 0.15f, (zhi - zlo) * 0.5f, (sideNeg + sidePos) * 0.5f };
        g_kind28 = 3; AddBox28(f, c, h, rot);
        f->mWalls28++;
        b0 = b1 + 1;
    }
    g_cell28 = -1;
    return rays;
}

/* ── Scan cache (v47l) ───────────────────────────────────────────────
 * Rapid rockets at the same spot re-mapped it from scratch (700-1000 engine
 * rays each). A finished map is kept for F28_CACHE_SECS; a blast within
 * F28_CACHE_DIST of it (same floor, similar height) replays its boxes
 * (~1.6 us each, probe7) instead, and only maps the cells the old map
 * didn't cover. */
typedef struct {
    DWORD tick; int used, bidx;
    float ox, oy, o28z, floorZ, blastZ;
    SBox28* box; int n;
    WallHit28 wh[WHIT28_MAX]; int nwh;
} MapCache28;
static MapCache28 g_mcache28[F28_CACHE_SLOTS];
static MapCache28* g_replayC28 = NULL;      /* being replayed: CacheStore28 leaves it alone */

static void CacheStore28(const Burst28* f) {
    if (f->fromCache28 || !f->nRec28 || f->mesh28) return;   /* v69: a triangle-ground burst rebuilds its prisms anyway */
    int slot = 0;
    if (&g_mcache28[0] == g_replayC28) slot = 1;           /* v61: never the one being replayed */
    for (int i = 0; i < F28_CACHE_SLOTS; i++) {            /* free slot, else the oldest */
        if (&g_mcache28[i] == g_replayC28) continue;
        if (!g_mcache28[i].used) { slot = i; break; }
        if (g_mcache28[i].tick < g_mcache28[slot].tick) slot = i;
    }
    MapCache28* c = &g_mcache28[slot];
    SBox28* nb = (SBox28*)HeapAlloc(GetProcessHeap(), 0, f->nRec28 * sizeof(SBox28));
    if (!nb) return;
    if (c->box) HeapFree(GetProcessHeap(), 0, c->box);
    int n = 0;
    for (int i = 0; i < f->nRec28; i++) {
        if (f->rec28[i].cell == -2 || !f->rec28[i].actor) continue;  /* removed / rebuilt */
        nb[n] = f->rec28[i]; nb[n].actor = NULL; nb[n].mesh = NULL; nb[n].cell = -1; n++;
    }
    c->box = nb; c->n = n;
    memcpy(c->wh, f->whit28, sizeof(c->wh)); c->nwh = f->nWhit28;
    c->ox = f->o28x; c->oy = f->o28y; c->o28z = f->o28z; c->floorZ = f->mFloor28; c->blastZ = f->mBlastZ28;
    c->bidx = f->bidx; c->tick = GetTickCount(); c->used = 1;
}

static MapCache28* CacheFind28(float ox, float oy, float floorZ, float blastZ) {
    MapCache28* best = NULL; float bestD = 1e30f;
    DWORD now = GetTickCount();
    for (int i = 0; i < F28_CACHE_SLOTS; i++) {
        MapCache28* c = &g_mcache28[i];
        if (!c->used || now - c->tick > (DWORD)(F28_CACHE_SECS * 1000)) continue;
        float d = sqrtf((c->ox - ox) * (c->ox - ox) + (c->oy - oy) * (c->oy - oy));
        if (d > F28_CACHE_DIST || fabsf(c->floorZ - floorZ) > 0.3f || fabsf(c->blastZ - blastZ) > 1.0f) continue;
        if (d < bestD) { bestD = d; best = c; }
    }
    return best;
}

/* Replay a cached map into this burst's scene (shifted to its local frame).
 * v61: in two parts -- the wall hits and coverage now (the spawn push needs them), the
 * boxes over the next frames (526 boxes with cooked slopes took 7-9 ms in one frame). */
static void CacheReplayBegin28(Burst28* f, MapCache28* c) {
    const float sx = c->ox - f->o28x, sz = c->oy - f->o28y;
    for (int i = 0; i < c->nwh && g_nWHit28 < WHIT28_MAX; i++) {
        g_whit28[g_nWHit28] = c->wh[i];
        WallHit28* w = &g_whit28[g_nWHit28++];
        w->d = sqrtf((w->px - f->o28x) * (w->px - f->o28x) + (w->py - f->o28y) * (w->py - f->o28y));
        if (w->d < f->mNearest28) { f->mNearest28 = w->d; f->mWallNX28 = w->nx; f->mWallNY28 = w->ny; }
    }
    f->fromCache28 = 1; f->cacheFrom28 = c->bidx;
    f->covX28 = sx; f->covY28 = sz; f->covR28 = F28_MAP_RADIUS - 0.75f;
    f->mWall28 = F28_WALL_DIRS;                    /* walls came with the cache */
    f->rcPass28 = 99;                              /* cached maps are already rechecked */
    c->tick = GetTickCount();                      /* a barrage keeps it alive */
    g_replayC28 = c;
}
/* Boxes from *idx on, until F28_START_MS of this frame (from t0) is used; 1 = all in. */
static int CacheReplayBoxes28(Burst28* f, MapCache28* c, int* idx, LARGE_INTEGER t0, LARGE_INTEGER fq) {
    g_cell28 = -1;
    const float sx = c->ox - f->o28x, sy = c->o28z - f->o28z, sz = c->oy - f->o28y;
    int did = 0;
    for (int i = *idx; i < c->n; i = ++*idx) {
        if (did) {
            LARGE_INTEGER t; QueryPerformanceCounter(&t);
            if ((t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart >= 2.0) return 0;
        }
        did = 1;
        const SBox28* b = &c->box[i];
        float cc[3] = { b->c[0] + sx, b->c[1] + sy, b->c[2] + sz };
        g_kind28 = b->kind;
        int made = 0;
        if (b->cvx) {                                /* v50: a convex slope piece */
            float top[12];
            for (int k = 0; k < 4; k++) { top[k * 3] = b->cv[k * 3] + sx; top[k * 3 + 1] = b->cv[k * 3 + 1] + sy; top[k * 3 + 2] = b->cv[k * 3 + 2] + sz; }
            made = AddConvex28(f, top, b->thick, cc, b->h, b->r);
        }
        if (!made) AddBox28(f, cc, b->h, b->r);
        if (b->kind == 0) f->mCols28++; else if (b->kind == 1) f->mSlopes28++;
        else if (b->kind == 2) f->mOver28++; else f->mWalls28++;
    }
    c->tick = GetTickCount();
    g_replayC28 = NULL;
    return 1;
}

/* Up front, part 1: the walls at the blast height (or a cached map). */
static void MapBeginWalls28(Burst28* f) {
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    unsigned nearM = NearBands28(f);
#if F28_WALLS
    for (int k = 0; k < F28_WALL_DIRS; k++)          /* (v49: sight-mask diag rays removed) */
        if (IsSyncWall28(k)) f->mRays28 += MapWallDir28(f, k, nearM);
#endif
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    f->mSyncMs28 += (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
}

/* Up front, part 2: the cells around the (pushed) spawn ball, and the one
 * under the blast. Everything else is mapped per frame. */
static void MapBeginCells28(Burst28* f, float bx, float bz, float r) {
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    for (int i = 0; i < g_nCells28; i++) {
        const Cell28* c = &g_cells28[i];
        float ddx = c->dx - bx, ddz = c->dy - bz;
        if ((c->dx == 0.0f && c->dy == 0.0f) || ddx * ddx + ddz * ddz <= (r + c->size * 0.5f) * (r + c->size * 0.5f)) {
            f->mRays28 += MapCell28(f, c->dx, c->dy, c->size, i);
            f->cellDone28[i] = 1; f->mSyncCells28++;
        }
    }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    f->mSyncMs28 += (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
}

/* Spread part: called each frame before stepping until everything is mapped. */
static void MapStep28(Burst28* f, int budget) {
    if (f->mDone28) return;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    const int nW = F28_WALLS ? F28_WALL_DIRS : 0;
    const unsigned all = (1u << f->mNBands28) - 1, nearM = NearBands28(f);
    while (budget > 0 && f->mWall28 < nW) {
        int k = f->mWall28++;
        unsigned mask = IsSyncWall28(k) ? (all & ~nearM) : all;
        if (!mask) continue;
        int r = MapWallDir28(f, k, mask); budget -= r; f->mRays28 += r;
    }
    while (budget > 0 && f->mCell28 < g_nCells28) {
        int i = f->mCell28++;
        const Cell28* c = &g_cells28[i];
        if (f->cellDone28[i]) continue;
        if (f->fromCache28) {                       /* already covered by the replayed map? */
            float ddx = c->dx - f->covX28, ddz = c->dy - f->covY28;
            if (ddx * ddx + ddz * ddz <= f->covR28 * f->covR28) continue;
        }
        int r = MapCell28(f, c->dx, c->dy, c->size, i);
        budget -= r; f->mRays28 += r;
    }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    f->mMs28 += ms; if (ms > f->mMaxMs28) f->mMaxMs28 = ms;
    f->mFrames28++;
    if (f->mWall28 >= nW && f->mCell28 >= g_nCells28) {
        f->mDone28 = 1;
        ShimLog("  fluid[%d] burst %d: map done%s: %.1f ms up front + %.1f ms over %d frames (max %.1f ms/frame), %d rays; "
                "%d cells (%d objects scanned finer; first ray missed: %d found the street lower down, %d filled at floor height%s): "
                "%d columns (%d heights snapped onto %d levels, corners included), %d slopes (%d cooked convex, %d of them on roofs; %d corner rays%s), %d overhangs, %d wall boxes -> %d boxes%s",
                f->fidx, f->bidx, f->fromCache28 ? " (reused scan)" : "", f->mSyncMs28, f->mMs28, f->mFrames28,
                f->mMaxMs28, f->mRays28, g_nCells28, f->mSplit28, f->mLow28, f->mMiss28, f->mHigh28 ? " (!)" : "", f->mCols28, f->mSnap28, f->nLvl28, f->mSlopes28,
                f->mCvx28, f->mRoofCvx28, f->mCornerRays28, f->mCvxFail28 ? ", some cooking FAILED" : "", f->mOver28,
                f->mWalls28, f->mBoxes28, f->mFail28 ? " (some FAILED)" : "");
        if (f->mesh28)
            ShimLog("  fluid[%d] burst %d: level triangles: %d cells had their first ray hit on them (no box; %d of them on "
                    "a copied car/post/box shape), %d didn't (something not in the game's PhysX, a chunk or a gap: v68 boxes); "
                    "walls: %d on them (%d bands on copied shapes), %d candidates outside meshes, %d ray bands ignored in PPU bake area",
                    f->fidx, f->bidx, f->mMeshCells28, f->mShpCells28, f->mMeshMiss28, f->mMeshWalls28, f->mShpWalls28,
                    f->mMeshWallMiss28, f->mSoupWallSkip28);
        MeshAfterMap28(f);                                                    /* v69: fit a scene's offset to these rays */
        if (f->rcPass28 >= F28_RECHECK_PASSES && f->rcPass28 != 99) CacheStore28(f);
    }
}

/* v47m: the explosion's own rigid chunks are in the air while the area is
 * mapped, and every chunk above a cell became a solid column (the "square
 * of ground the debris won't go to"). Chunks move, the world doesn't: after
 * F28_RECHECK_AT frames, cells near the blast are rayed again, and a cell
 * whose first surface DROPPED (or vanished) is remapped. Only ever lowers. */
static void RecheckStep28(Burst28* f, int budget) {
    if (f->rcPass28 >= F28_RECHECK_PASSES || !f->mDone28) return;
    static const int at[3] = { 18, 45, 90 };
    if ((int)f->frames28 < at[f->rcPass28]) return;
    while (budget > 0 && f->rcCur28 < g_nCells28) {
        int i = f->rcCur28++;
        const Cell28* c = &g_cells28[i];
        if (f->cellHas28[i] != 1) continue;
        if (c->dx * c->dx + c->dy * c->dy > F28_RECHECK_R * F28_RECHECK_R) continue;
        float wx = f->o28x + c->dx, wy = f->o28y + c->dy, p[3], n[3];
        int hit = GrawRaySeg(wx, wy, f->mTop28, wx, wy, f->rayBot28, p, n);
        budget--; f->rcRays28++;
        if (hit && p[2] >= f->cellTop28[i] - 0.1f) continue;          /* unchanged (or higher) */
        /* something that was there has moved: rebuild this cell */
        for (int r = 0; r < f->nRec28; r++) {
            SBox28* b = &f->rec28[r];
            if (b->cell == i && b->actor) {
                __try { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, b->actor); f->mBoxes28--; }
                __except(EXCEPTION_EXECUTE_HANDLER) {}
                b->actor = NULL; b->cell = -2;                      /* dropped from the map */
                QueueMesh28(b->mesh, b->triangleMesh); b->mesh = NULL;               /* v50: its convex mesh */
            }
        }
        int rr = MapCell28(f, c->dx, c->dy, c->size, i);
        budget -= rr; f->rcRays28 += rr; f->rcFixed28++;
    }
    if (f->rcCur28 >= g_nCells28 && budget > 0) {
        /* walls: an up-front direction whose hit moved AWAY (or vanished) hit a
         * moving chunk -- drop its boxes and ray it again */
        const unsigned nearM = NearBands28(f), all = (1u << f->mNBands28) - 1;
        for (int k = 0; k < F28_WALL_DIRS && k < 48; k++) {
            if (!IsSyncWall28(k)) continue;
            float a = k * (6.2831853f / F28_WALL_DIRS), ux = cosf(a), uy = sinf(a);
            int moved = 0;
            for (int b = 0; b < f->mNBands28 && b < 8 && !moved; b++) {
                if (!(nearM & (1u << b)) || f->wallD28[k][b] <= 0.0f || f->wallD28[k][b] > F28_RECHECK_R) continue;
                float z = f->mBands28[b], p[3], n[3];
                int h = WallRay28(f->o28x, f->o28y, f->o28x + ux * F28_WALL_RANGE, f->o28y + uy * F28_WALL_RANGE, z, p, n);
                f->rcRays28++;
                float d = h ? sqrtf((p[0] - f->o28x) * (p[0] - f->o28x) + (p[1] - f->o28y) * (p[1] - f->o28y)) : 99.0f;
                if (d > f->wallD28[k][b] + 0.2f) moved = 1;
            }
            if (!moved) continue;
            for (int r = 0; r < f->nRec28; r++) {
                SBox28* bx = &f->rec28[r];
                if (bx->cell == -(100 + k) && bx->actor) {
                    __try { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, bx->actor); f->mBoxes28--; }
                    __except(EXCEPTION_EXECUTE_HANDLER) {}
                    bx->actor = NULL; bx->cell = -2;
                    QueueMesh28(bx->mesh, bx->triangleMesh); bx->mesh = NULL;
                }
            }
            for (int b = 0; b < 8; b++) f->wallD28[k][b] = 0.0f;
            f->rcRays28 += MapWallDir28(f, k, all);
            f->wrFixed28++;
        }
        f->rcPass28++; f->rcCur28 = 0;
        if (f->rcPass28 >= F28_RECHECK_PASSES) {
            ShimLog("  fluid[%d] burst %d: recheck done: %d cells + %d wall directions rebuilt (moving objects, "
                    "e.g. the blast's own chunks), %d rays",
                    f->fidx, f->bidx, f->rcFixed28, f->wrFixed28, f->rcRays28);
            CacheStore28(f);
        }
    }
}

/* Inside one of the boxes near the blast? (local Y-up frame) */
static int InSBox28(const float p[3], float margin) {
    for (int i = 0; i < g_nSBox28; i++) {
        const SBox28* b = &g_sbox28[i];
        float d[3] = { p[0] - b->c[0], p[1] - b->c[1], p[2] - b->c[2] };
        int in = 1;
        for (int a = 0; a < 3 && in; a++) {            /* project on box axis a (column a of r) */
            float l = d[0] * b->r[a] + d[1] * b->r[3 + a] + d[2] * b->r[6 + a];
            if (fabsf(l) > b->h[a] + margin) in = 0;
        }
        if (in) return i + 1;
    }
    return 0;
}

/* Staged release (v47l): a finished burst lets go of its fluid, then its box
 * actors F28_RELEASE_PER_FRAME at a time, then the empty scene. Returns 1
 * when everything is gone. */
static int StepRelease28(Burst28* f) {
    if (f->faulted28) return 1;                          /* v122: leave a faulted scene alone */
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    __try {
        int budget = F28_RELEASE_PER_FRAME;
        ChunkReleaseAll28(f);                            /* v51 */
        if (f->fluid28 && f->scene28) {                  /* the fluid gets a frame of its own */
            ((PFN28_Release)VT28(f->scene28, 127))(f->scene28, NULL, f->fluid28);
            f->fluid28 = NULL; budget = 0;
        }
        while (budget > 0 && f->relCur28 < f->nRec28) {
            SBox28* rb = &f->rec28[f->relCur28++];
            if (rb->actor && f->scene28) { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, rb->actor); budget--; }
            rb->actor = NULL; QueueMesh28(rb->mesh, rb->triangleMesh); rb->mesh = NULL;   /* v50 */
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  fluid[%d] burst %d: exception during staged release -- releasing the scene", f->fidx, f->bidx);
        f->relCur28 = f->nRec28;
    }
    int done = f->relCur28 >= f->nRec28;
    if (done) {
        for (int i = 0; i < f->nRec28; i++) f->rec28[i].actor = NULL;
        Sdk28Ready();                                /* v60: releasing a scene is SDK-level */
        Free28(f);                                   /* the (now empty) scene + buffers */
    }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    f->relMs28 += ms; if (ms > f->relMaxMs28) f->relMaxMs28 = ms;
    f->relFrames28++;
    if (done)
        ShimLog("  fluid[%d] burst %d: released over %d frames, %.2f ms total (max %.2f ms/frame)",
                f->fidx, f->bidx, f->relFrames28, f->relMs28, f->relMaxMs28);
    return done;
}

/* v48c: background clean-up of a finished burst (see g28SdkLock). */
static DWORD WINAPI Release28Worker(void*) {
    for (;;) {
        WaitForSingleObject(g28Evt, 100);
        while (g28Qh != g28Qt) {
            Burst28* f = g28Q[g28Qh % F28_RELQ];
            LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
            int ok = 1, nAct = 0;
            if (f->faulted28) {                              /* v122: leave a faulted scene and its buffers alone */
                ShimLog("  fluid[%d] burst %d: its scene faulted: left unreleased (and never reused)", f->fidx, f->bidx);
                InterlockedIncrement(&g28Qh);
                continue;
            }
            EnterCriticalSection(&g28SdkLock);
            __try {
                if (f->fluid28) ((PFN28_Release)VT28(f->scene28, 127))(f->scene28, NULL, f->fluid28);
                f->fluid28 = NULL;
                for (int i = 0; i < f->nChunk28; i++)                 /* v51: chunk twins */
                    if (f->chunk28[i].twin) { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, f->chunk28[i].twin); nAct++; }
                f->nChunk28 = 0;
                for (int i = 0; i < f->nRec28; i++) {
                    void* a = f->rec28[i].actor;
                    if (a) { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, a); nAct++; }
                    f->rec28[i].actor = NULL;
                    QueueMesh28(f->rec28[i].mesh, f->rec28[i].triangleMesh); f->rec28[i].mesh = NULL;   /* v50: released on the game thread */
                }
            } __except(EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
            LeaveCriticalSection(&g28SdkLock);
            void* scene = f->scene28; f->scene28 = NULL; f->fluid28 = NULL;
            Free28(f);                                       /* buffers only now */
            EnterCriticalSection(&g28PoolLock);
            const char* where = "pooled";
            if (ok && !f->noSafetyPlane28 && g28nPool < F28_POOL_MAX) g28Pool[g28nPool++] = scene;
            else if (g28nOrphan < F28_POOL_MAX) {
                g28Orphan[g28nOrphan++] = scene;
                where = !ok ? "after an EXCEPTION" : f->noSafetyPlane28 ? "without safety plane" : "pool full";
            }
            else where = "LEAKED (pool and orphan list full)";
            LeaveCriticalSection(&g28PoolLock);
            QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
            LONG n = InterlockedIncrement(&g28Cleaned);
            if (n <= 5 || strcmp(where, "pooled") != 0)
                ShimLog("  fluid[%d] burst %d: cleaned up in the background: fluid + %d boxes in %.2f ms, scene %s",
                        f->fidx, f->bidx, nAct, (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, where);
            HeapFree(GetProcessHeap(), 0, f);
            InterlockedIncrement(&g28Qh);
        }
    }
#pragma warning(suppress: 4702)
    return 0;
}

/* Game thread: hand a finished burst to the worker. 0 = queue full / no worker. */
static int Handoff28(Burst28* f) {
    if (!g28Worker || g28Qt - g28Qh >= F28_RELQ - 1 || !f->scene28) return 0;
    g28Q[g28Qt % F28_RELQ] = f;
    InterlockedIncrement(&g28Qt);
    SetEvent(g28Evt);
    return 1;
}

/* Game thread: a scene from the pool, else a new one. */
static void* GetScene28(const void* sd, int* reused) {
    void* sc = NULL, *orphan = NULL;
    EnterCriticalSection(&g28PoolLock);
    if (U28(sd, 0x44) && g28nPool) sc = g28Pool[--g28nPool];
    if (g28nOrphan) orphan = g28Orphan[--g28nOrphan];
    LeaveCriticalSection(&g28PoolLock);
    *reused = sc != NULL;
    if (sc && !orphan) { InterlockedIncrement(&g28Reused); return sc; }
    Sdk28Ready();                                               /* v60 */
    EnterCriticalSection(&g28SdkLock);
    __try {
        if (orphan) ((PFN28_Release)VT28(g28Sdk, 5))(g28Sdk, NULL, orphan);   /* rare: pool overflow */
        if (!sc) sc = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, NULL, sd);
    } __except(EXCEPTION_EXECUTE_HANDLER) { if (!*reused) sc = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    if (sc) InterlockedIncrement(*reused ? &g28Reused : &g28Created);
    return sc;
}

/* Create this explosion's debris as a real 2.8.3 fluid. Caller holds g_fluidLock. */
/* v58: one streamed particle -- at the emit point (1 cm jitter), in a uniform cone
 * around the emitter axis, at the effect's speed +-25%; into-wall parts reflected. */
#define F28_STREAM_WALL 0.15f   /* emit point kept this far off a wall the blast touches */
#define F28_STREAM_BATCH 512    /* most particles added per tick */
typedef DWORD (__fastcall *PFN28_Add)(void*, void*, const void*, DWORD);

static const char* GpuGroundFallback28(const Burst28* f) {
    if (!g28GpuAvailable) return "GPU unavailable";
    if (!f->card28 || f->authored28) return "not card grenade debris";
    /* v120b: triangle meshes, convexes (prisms, and boxes cooked as hulls) and the ground
     * plane all report static contact on the GPU; spheres and capsules are not checked yet. */
    if (f->mShpCount28[1] || f->mShpCount28[3]) return "mirrored spheres or capsules (GPU contact not checked)";
    return NULL;
}

static void* TryFluid28(void* scene, const BYTE* desc) {
    __try { return ((PFN28_Make)VT28(scene, 126))(scene, NULL, desc); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

static bool ReleaseFluid28(void* scene, void* fluid) {
    __try { ((PFN28_Release)VT28(scene, 127))(scene, NULL, fluid); return true; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

/* Read the actual GPU flag back. A valid CPU fluid returned by the SDK is
 * already the fallback. Keep its saved descriptor consistent for refreshes. */
static void* CreateFluidWithFallback28(void* scene, BYTE* desc) {
    void* fluid = TryFluid28(scene, desc);
    if (!(U28(desc, 0x13C) & F28_FLUID_HARDWARE)) return fluid;
    if (fluid) {
        typedef bool (__fastcall *GetFluidFlag)(void*, void*, DWORD);
        __try {
            if (!((GetFluidFlag)VT28(fluid, 57))(fluid, NULL, F28_FLUID_HARDWARE))
                U28(desc, 0x13C) &= ~F28_FLUID_HARDWARE;
            return fluid;
        } __except(EXCEPTION_EXECUTE_HANDLER) {}
        if (!ReleaseFluid28(scene, fluid)) return NULL;
    }
    U28(desc, 0x13C) &= ~F28_FLUID_HARDWARE;
    return TryFluid28(scene, desc);
}

static float EffectSpeedLimit28() {
    return g_cfgSpeedCap > 0.0f ? g_cfgSpeedCap : F28_MOTION_LIMIT * 60.0f / F28_REST_PPM;
}

static float EffectNonnegative28(float value, float fallback) {
    return _finite(value) && value >= 0.0f ? value : fallback;
}

static void EffectFluidDesc28(BYTE* fd, const EffectFluid233& effect, Burst28* f) {
    if (effect.restPpm > 0.0f && _finite(effect.restPpm)) F28(fd, 0x48) = effect.restPpm;
    if (effect.density > 0.0f && _finite(effect.density)) F28(fd, 0x4C) = effect.density;
    if (effect.kernelRadius >= 1.0f && _finite(effect.kernelRadius)) F28(fd, 0x50) = effect.kernelRadius;
    const float stepLimit = EffectSpeedLimit28() * F28(fd, 0x48) / (float)g_cfgStepRate;
    F28(fd, 0x54) = fminf(stepLimit, U28(fd, 0x5C) * F28(fd, 0x50));
    if (effect.stiffness > 0.0f && _finite(effect.stiffness)) F28(fd, 0x60) = effect.stiffness;
    if (effect.viscosity > 0.0f && _finite(effect.viscosity)) F28(fd, 0x64) = effect.viscosity;
    F28(fd, 0x6C) = EffectNonnegative28(effect.damping, F28(fd, 0x6C));
    if (effect.staticAdhesion >= 0.0f && effect.staticAdhesion <= 1.0f)
        F28(fd, 0x94) = GroundFriction28(effect.staticAdhesion);
    if (effect.dynamicAdhesion >= 0.0f && effect.dynamicAdhesion <= 1.0f)
        F28(fd, 0xA4) = GroundFriction28(effect.dynamicAdhesion);
    /* v89k: their own bounce, not the grenade-tuned Bounce / ChunkBounce */
    if (effect.staticRestitution >= 0.0f && effect.staticRestitution <= 1.0f) F28(fd, 0x90) = effect.staticRestitution;
    if (effect.dynamicRestitution >= 0.0f && effect.dynamicRestitution <= 1.0f) F28(fd, 0xA0) = effect.dynamicRestitution;
    U28(fd, 0xB4) = effect.method == 1 || effect.method == 4 ? effect.method : 2;
    U28(fd, 0xE0) = (DWORD)f->lifeOut28; U28(fd, 0xE4) = (DWORD)f->densityOut28;
    U28(fd, 0xFC) = 4; U28(fd, 0x100) = 4;
}

static void* MakeEffectEmitter28(Burst28* f, const DummyEmitter& em) {
    BYTE ed[0x74] = {};
    // Swap the world rows into Y-up and flip the symmetric emitter's Y axis to retain handedness.
    for (int row = 0; row < 3; row++) {
        const int src = row == 0 ? 0 : 3 - row;
        F28(ed, row * 12) = em.rot[src * 3];
        F28(ed, row * 12 + 4) = -em.rot[src * 3 + 1];
        F28(ed, row * 12 + 8) = em.rot[src * 3 + 2];
    }
    F28(ed, ED_POS) = em.ox - f->o28x;
    F28(ed, ED_POS + 4) = em.oz - f->o28z;
    F28(ed, ED_POS + 8) = em.oy - f->o28y;
    U28(ed, ED_TYPE) = em.type == 1 ? 1u : 2u;
    U28(ed, ED_MAXPARTICLES) = em.maxParticles; /* zero means no emitter quota */
    U28(ed, ED_SHAPE) = em.shape == 1 ? 1u : 2u;
    for (int i = 0; i < 2; i++) F28(ed, ED_DIMENSION + i * 4) = EffectNonnegative28(em.dimensions[i], 0.0f);
    for (int i = 0; i < 3; i++) F28(ed, ED_RANDOMPOS + i * 4) = EffectNonnegative28(em.randomPos[i], 0.0f);
    F28(ed, ED_RANDOMANGLE) = fminf(3.1415927f, EffectNonnegative28(em.randomAngle, 0.0f));
    /* v89g: the game hands authored emitters their speed in m/s already (the sandbag's
     * velocity="400" cm/s arrives as 4.0); v87's x0.01 made the sandbag spray 0.04 m/s.
     * v89j: the embassy dust fall's 600 is capped too (8.64 m/s), as the card's motion limit
     * capped it -- the owner asked for the original PPU settings (v89h had kept v87's 6 m/s). */
    f->emSpeed28 = fminf(EffectSpeedLimit28(), EffectNonnegative28(em.speed, 0.0f));
    F28(ed, ED_VELMAG) = f->emSpeed28;
    F28(ed, ED_RATE) = EffectNonnegative28(em.rate, 0.0f);
    f->lifeSeconds28 = EffectNonnegative28(em.life, PARTICLE_LIFETIME);
    F28(ed, ED_LIFETIME) = f->lifeSeconds28;
    F28(ed, 0x64) = 1.0f;                          /* no attached body to push */
    U28(ed, 0x68) = em.flags & 0x10u;              /* NX_FEF_ENABLED, no game-scene pointers */
    return ((PFN28_Make)VT28(f->fluid28, 1))(f->fluid28, NULL, ed);
}

/* v125: the native constant-flow emitter staggers each step's births along
 * its axis by i/(count+1) of one step. Use the absolute emission slot so
 * grouping multiple steps into one game frame doesn't stretch the offsets. */
static float BirthLead28(const Burst28* f, unsigned slot) {
    const double perStep = (double)f->emRate28 / g_cfgStepRate;
    if (perStep <= 1.0) return 0.0f;
    const double step = ceil((slot + 1.0) * g_cfgStepRate / f->emRate28);
    const unsigned begin = (unsigned)floor((step - 1) * perStep + 1e-8);
    const unsigned end = (unsigned)floor(step * perStep + 1e-8);
    return (f->emSpeed28 / g_cfgStepRate) * (slot - begin) / (end - begin + 1);
}

static bool ClearBirth28(const Burst28* f, const float q[3]) {
    const float* src = f->emPos28;
    if (!f->noSafetyPlane28 && q[1] < 0.0f) return false;
    if (f->mesh28 && f->mTri28) {
        const float a[3] = {src[0]+f->o28x, src[2]+f->o28y, src[1]+f->o28z};
        const float b[3] = {q[0]+f->o28x, q[2]+f->o28y, q[1]+f->o28z};
        float t;
        if (LmRaySeg(&f->mGrid28, f->mTri28, a, b, 0.0f, &t) >= 0) return false;
    } else if (!f->noSafetyPlane28 && q[1] + f->o28z < f->mSurf28) return false;
    // Test the segment through a thin box too. For convex proxies keep the
    // previous endpoint test: their enclosing boxes can include empty space.
    for (int i = 0; i < f->nEmBoxes28; ++i) {
        const SBox28& b = f->emBoxes28[i];
        float lo = b.mesh ? 1.0f : 0.0f, hi = 1.0f;
        for (int k = 0; k < 3 && lo <= hi; ++k) {
            float start = 0, delta = 0;
            for (int j = 0; j < 3; ++j) {
                start += (src[j] - b.c[j]) * b.r[3*j+k];
                delta += (q[j] - src[j]) * b.r[3*j+k];
            }
            const float h = b.h[k] + .02f;
            if (fabsf(delta) < 1e-7f) {
                if (fabsf(start) > h) lo = 2.0f;
            } else {
                const float a = (-h - start) / delta, z = (h - start) / delta;
                lo = fmaxf(lo, fminf(a,z)); hi = fminf(hi, fmaxf(a,z));
            }
        }
        if (lo <= hi) return false;
    }
    return true;
}

// A wall impact sometimes has no wall in the bake. Only in that case
// keep the old forward-only spawn on this side of the game ray hit.
// This does not add a collider or affect flecks after emission.
static bool MissingRearWall28(const Burst28* f) {
    const float* axis = f->emAx28;
    if (fabsf(axis[2]) > .5f || f->emRP28[2] <= 0) return false;
    const float a[3] = {f->emPos28[0]+f->o28x, f->emPos28[2]+f->o28y, f->emPos28[1]+f->o28z};
    float b[3], n[3], t;
    for (int j = 0; j < 3; ++j) b[j] = a[j] - axis[j]*f->emRP28[2];
    if (f->mesh28 && f->mTri28 && LmRaySeg(&f->mGrid28, f->mTri28, a, b, 0.0f, &t) >= 0) return false;
    return GrawRaySeg(a[0],a[1],a[2],b[0],b[1],b[2],NULL,n) && fabsf(n[2]) < .5f &&
           fabsf(n[0]*axis[0] + n[1]*axis[1] + n[2]*axis[2]) > .8f;
}

static void StreamOne28(const Burst28* f, float* pos, float* vel, unsigned slot) {
    const float ax = f->emAx28[0], ay = f->emAx28[1], az = f->emAx28[2];
    const float horizontal = f->handGrenade28 ? g_cfgHandSpread : 1.0f;
    float ux, uy, uz;                                       /* u, w: perpendicular to the axis */
    if (f->card28 && (f->emRight28[0] || f->emRight28[1] || f->emRight28[2])) {
        ux = f->emRight28[0]; uy = f->emRight28[1]; uz = f->emRight28[2];
    } else if (fabsf(az) < 0.9f) { ux = ay; uy = -ax; uz = 0.0f; } else { ux = 0.0f; uy = az; uz = -ay; }
    float ul = sqrtf(ux * ux + uy * uy + uz * uz); ux /= ul; uy /= ul; uz /= ul;
    const float wx = ay * uz - az * uy, wy = az * ux - ax * uz, wz = ax * uy - ay * ux;
    /* v58 stream: uniform over the cone's solid angle. v74 card: the angle from the axis
     * uniform (probe19: a third leave within 30 deg of the axis, land near the blast and stop
     * early, flat ones slide far -- the card's debris stopped gradually, 1.5-4 s) */
    const float c = f->card28 ? cosf(FastRand() * f->emAngle28) : 1.0f - FastRand() * (1.0f - f->emCos28);
    const float sn = sqrtf(c < 1.0f ? 1.0f - c * c : 0.0f);
    const float ph = 6.2831853f * FastRand(), cp = cosf(ph), sp = sinf(ph);
    float dx = ax * c + (ux * cp + wx * sp) * sn, dy = ay * c + (uy * cp + wy * sp) * sn, dz = az * c + (uz * cp + wz * sp) * sn;
    const float s = f->card28 ? f->emSpeed28 : f->emSpeed28 * (0.75f + 0.5f * FastRand());
    float vx = dx * s, vy = dy * s, vz = dz * s;            /* world Z-up */
    for (int w = 0; w < f->nAim28; w++) {
        float vn = vx * f->aim28[w][0] + vy * f->aim28[w][1];
        if (vn < 0.0f) { vx -= 2.0f * vn * f->aim28[w][0]; vy -= 2.0f * vn * f->aim28[w][1]; }
    }
    vel[0] = horizontal * vx; vel[1] = vz; vel[2] = horizontal * vy; /* Z-up -> local Y-up */
    if (!f->card28) {
        pos[0] = f->emPos28[0] + 0.01f * (FastRand() * 2.0f - 1.0f);
        pos[1] = f->emPos28[1] + 0.01f * FastRand();
        pos[2] = f->emPos28[2] + 0.01f * (FastRand() * 2.0f - 1.0f);
    } else {
        // Native randomPos is symmetric on ALL three local axes. Preserve
        // the velocity sample if geometry rules out its starting position.
        const float lead = BirthLead28(f, slot);
        memcpy(pos, f->emPos28, 12);
        for (int attempt = 0; attempt < 3; ++attempt) {
            const float a = (FastRand()*2-1)*f->emRP28[0], b = (FastRand()*2-1)*f->emRP28[1];
            const float z = (FastRand()*2-1)*f->emRP28[2] + lead;
            const float offset[3] = {ux*a + wx*b + ax*z, uz*a + wz*b + az*z, uy*a + wy*b + ay*z};
            for (int sign = 1; sign >= -1; sign -= 2) {
                if (f->emForwardOnly28 && sign*z < 0) continue;
                float q[3];
                for (int j = 0; j < 3; ++j) q[j] = f->emPos28[j] + sign*offset[j];
                if (ClearBirth28(f, q)) { memcpy(pos, q, 12); return; }
            }
        }
    }
}
/* Called under g_fluidLock. Each burst has its own solver; the game's
 * descriptor supplies one emission budget across the debris in this fluid. */
static unsigned DebrisPoolSlots28(const DummyFluid* fl, unsigned requested) {
    unsigned cap = fl->effect.maxParticles;
    if (!g_cfgSharedParticleCap || g_cfgStyle != 2 || !cap) return requested;
    // Both 2.6.4 and 2.8.3 peaked at 1,999 in GRAW's 2,000-slot test.
    if (g_cfgSharedParticleCap == POOL_DEFER && cap > 1) --cap;
    unsigned used = 0;
    for (int i = 0; i < fl->nB28; i++) {
        const Burst28* burst = fl->b28[i];
        if (!burst->dead28 && !burst->authored28) used += burst->poolLive28;
    }
    return min(requested, cap - min(used, cap));
}

static bool DeferredPool28(const Burst28* f) {
    return f->card28 && g_cfgSharedParticleCap == POOL_DEFER;
}

static void PoolWait28(Burst28* f) {
    if (f->poolWaited28) return;
    f->poolWaited28 = true;
    ShimLog("  fluid[%d] burst %d: shared pool waiting after %u flecks, %u pending",
            f->fidx, f->bidx, f->emAdded28, f->emLeft28);
}

/* Each tick (scene collected, before the next step starts): add this tick's share. */
static void StreamEmit28(DummyFluid* fl, Burst28* f, float dt) {
    if (!f->emLeft28 || !f->fluid28) return;
    f->emT28 += dt;
    f->emAcc28 += f->emRate28 * dt;
    if (f->emAcc28 < 1.0f) return;  /* first step already seeded at creation */
    DWORD cnt = (DWORD)f->emAcc28;
    if (cnt > f->emLeft28) cnt = f->emLeft28;
    if (cnt > F28_STREAM_BATCH) cnt = F28_STREAM_BATCH;
    if (!cnt) return;
    f->emAcc28 -= (float)cnt;
    const bool defer = DeferredPool28(f);
    const DWORD admitted = DebrisPoolSlots28(fl, cnt);
    if (!defer) f->emPoolSkipped28 += cnt - admitted;
    DWORD added = 0;
    if (admitted) {
        static float p[F28_STREAM_BATCH * 3], v[F28_STREAM_BATCH * 3];
        static float life[F28_STREAM_BATCH];
        for (DWORD i = 0; i < admitted; i++) StreamOne28(f, &p[i * 3], &v[i * 3], f->max28 - f->emLeft28 + i);
        BYTE pd[0x40]; ZeroMemory(pd, sizeof(pd));
        DWORD n = admitted;
        U28(pd, 0x00) = (DWORD)&n; U28(pd, 0x04) = (DWORD)p; U28(pd, 0x08) = (DWORD)v;
        U28(pd, 0x20) = 12; U28(pd, 0x24) = 12;
        if (f->card28 && f->lifeOut28) {
            for (DWORD i = 0; i < admitted; i++) life[i] = f->lifeSeconds28;
            U28(pd, 0x0C) = (DWORD)life; U28(pd, 0x28) = sizeof(float);
        }
        __try { added = ((PFN28_Add)VT28(f->fluid28, 5))(f->fluid28, NULL, pd, 0); }    /* addParticles(pd, appendIds=false) */
        __except(EXCEPTION_EXECUTE_HANDLER) {
            ShimLog("  fluid[%d] burst %d: exception adding streamed particles -- stream stopped", f->fidx, f->bidx);
            f->emLeft28 = 0; return;
        }
        f->emAdded28 += added;
        f->poolLive28 += added;
    }
    // Consume elapsed time even when full. Keep the unserved quota, not
    // the elapsed credit, so resumed emission never dumps a backlog at once.
    f->emLeft28 -= defer ? added : cnt;
    if (defer) {
        if (f->poolWaited28 && added && !f->poolResumed28) {
            f->poolResumed28 = true;
            ShimLog("  fluid[%d] burst %d: shared pool resumed at %.3f s, %u pending",
                    f->fidx, f->bidx, f->emT28, f->emLeft28);
        }
        if (admitted < cnt) PoolWait28(f);
    }
    if (!f->emLeft28 && f->emPoolSkipped28)
        ShimLog("  fluid[%d] burst %d: shared particle cap %u skipped %u emission slots",
                f->fidx, f->bidx, fl->effect.maxParticles, f->emPoolSkipped28);
    if (!f->emLeft28)
        ShimLog("  fluid[%d] burst %d: stream done: %u particles in %.2f s along (%.2f, %.2f, %.2f), cone %.0f deg",
                f->fidx, f->bidx, f->emAdded28, f->emT28, f->emAx28[0], f->emAx28[1], f->emAx28[2],
                acosf(f->emCos28) * 57.29578f);
}

/* v59: a blast's start-up (floor and plane rays, scene, the wall and cell scans around the
 * spawn, then the fluid) used to run in one go on the explosion's frame: 3-7 ms of engine
 * rays plus the rest (v58 log). It now runs in stages over the next frames -- setup, walls,
 * cells (time-boxed), spawn -- moving on within a frame only while that frame has used less
 * than F28_START_MS. The debris appears a frame or a few later, inside the explosion's
 * flash. The scan scratch lists (g_sbox28, g_whit28) are shared, so one blast starts at a
 * time and any other waits for its turn. */
#define F28_START_MS 2.0
#define F28_CARD_START_MS 4.0
static double StartBudget28() { return g_cfgStyle == 2 ? F28_CARD_START_MS : F28_START_MS; }
static struct {
    Burst28* f; DummyFluid* fl; DummyEmitter* em; DummyEmitter e0;
    int stage, nHits, floorMask, usedCache, stream;
    float floorZ, ballR, spawnR, speed, life, sx, sz, bcx, bcy;
    int cellI;
    MapCache28* mc; int boxI;               /* v61: the scan being replayed, next box */
    char floorRays[128];
} g_pc28;

static void Start28Abort(const char* why) {
    if (!g_pc28.f) return;
    ShimLog("  fluid[%d] burst %d: start abandoned (%s)", g_pc28.f->fidx, g_pc28.f->bidx, why);
    Sdk28Ready();                                    /* v60 */
    Free28(g_pc28.f); HeapFree(GetProcessHeap(), 0, g_pc28.f);
    g_recSBox28 = 0; g_replayC28 = NULL;
    ZeroMemory(&g_pc28, sizeof(g_pc28));
}

/* After the walls: push the spawn off any wall it touches (at most 1.2 m). */
static void Start28Push() {
    Burst28* f = g_pc28.f; const DummyEmitter* em = &g_pc28.e0;
    const int stream = g_pc28.stream; const float ballR = g_pc28.ballR;
    float bcx = em->ox, bcy = em->oy;                        /* ball centre, world X,Y */
    {
        const float need = stream ? F28_STREAM_WALL : ballR + 0.35f;
        for (int it = 0; it < 4; it++)
            for (int w = 0; w < g_nWHit28; w++) {
                const WallHit28* h = &g_whit28[w];
                float sd = (bcx - h->px) * h->nx + (bcy - h->py) * h->ny;
                if (sd < need && sd > -0.5f) { bcx += h->nx * (need - sd); bcy += h->ny * (need - sd); }
            }
        float pl = sqrtf((bcx - em->ox) * (bcx - em->ox) + (bcy - em->oy) * (bcy - em->oy));
        if (pl > 1.2f) { bcx = em->ox + (bcx - em->ox) * 1.2f / pl; bcy = em->oy + (bcy - em->oy) * 1.2f / pl; }
    }
    f->mPushX28 = bcx - em->ox; f->mPushY28 = bcy - em->oy;
    g_pc28.bcx = bcx; g_pc28.bcy = bcy;
    g_pc28.sx = f->mPushX28; g_pc28.sz = f->mPushY28;        /* world X,Y -> local X,Z */
}

/* Stage 0: floor and plane rays, buffers, scene; a cached scan is replayed here. */
static int Start28Setup(DummyFluid* fl, DummyEmitter* emIn) {
    if (fl->nB28 >= MAX_BURSTS28) {
        ShimLog("  fluid[%d]: %d bursts already live -- this explosion is skipped", (int)(fl - g_fluids), fl->nB28);
        return 0;
    }
    /* v89i: [Effects] DustFall=0 -- the embassy dust fall (embassy_dustfall_physx: 20000
     * particles, 6 s; its selector has no plain choice, so without a PhysX card nothing showed) */
    if (!g_cfgDustFall && emIn->authored && emIn->maxParticles >= 10000 && emIn->life >= 5.5f) {
        ShimLog("  fluid[%d]: the embassy dust fall at (%.1f, %.1f, %.1f) -- not shown (DustFall=0)",
                (int)(fl - g_fluids), emIn->ox, emIn->oy, emIn->oz);
        return 0;
    }
    const unsigned N = emIn->authored ? min(fl->effect.maxParticles, F28_EFFECT_CAP) : g_cfgCount;
    if (!N) return 0;
    Burst28* f = (Burst28*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Burst28));
    if (!f) return 0;
    f->fidx = (int)(fl - g_fluids); f->bidx = (int)(++fl->burstSeq28);
    ZeroMemory(&g_pc28, sizeof(g_pc28));
    g_pc28.fl = fl; g_pc28.em = emIn; g_pc28.e0 = *emIn;
    const DummyEmitter* em = &g_pc28.e0;

    f->authored28 = em->authored;
    f->card28 = !f->authored28 && g_cfgStyle == 2;
    /* v114: against the original footage (Recording 2026-12-08 232211) v111's ground band was
     * ~1.5x too short and its flecks bunched at the impact instead of spreading across the
     * wall. HandGrenade=lift keeps v110's upward push (the specks above the awning) with a
     * wider sideways throw, HandGrenadeSpread (0.55; v111 0.37). launcher = the launcher's
     * throw and contact (flat test: ~2x v111's spread, peak ~4 m), general = pre-v109. */
    const bool hand28 = f->card28 && em->speed == F28_HAND_GRENADE_SPEED;
    f->handGrenade28 = hand28 && g_cfgHandGrenade == 1;
    if (hand28) {
        if (g_cfgHandGrenade == 1) ShimLog("hand grenade burst %d: lift setup, sideways %.2f", f->bidx, g_cfgHandSpread);
        else ShimLog("hand grenade burst %d: %s setup", f->bidx, g_cfgHandGrenade == 2 ? "general" : "launcher");
    }
    const float sp = 1.0f / F28_REST_PPM;
    int nHits = 0;
    float floorZ = Floor28(em->ox, em->oy, em->oz, em->floorZ, &nHits);
    g_pc28.nHits = nHits; g_pc28.floorZ = floorZ; g_pc28.floorMask = g_floorMask28;
    memcpy(g_pc28.floorRays, g_floorRays, sizeof(g_pc28.floorRays));

    ChunkBlast(em->ox, em->oy, em->oz);                      /* v54: for the offset calibration */
    if (g_cfgTrace) ChunkDiagBlast(em->ox, em->oy, em->oz, fl->ownerScene);   /* v53b diagnostic (PhysXTrace=1) */
    const int stream = f->authored28 || g_cfgStyle >= 1;
    const float ballR = sp * (float)pow(3.0 * N / (4.0 * 3.14159265), 1.0 / 3.0);
    g_pc28.stream = stream; g_pc28.ballR = ballR;
    g_pc28.spawnR = stream ? 0.3f : ballR;                   /* v58: the emit point needs room, not a ball */
    BuildCellOrder28();
    /* local frame: origin at the blast X,Y; local y=0 is the 2.8 ground plane,
     * a safety net F28_MAP_DOWN below the floor (mapped boxes are the real ground) */
    f->o28x = em->ox; f->o28y = em->oy;
    f->rayBot28 = floorZ - F28_MAP_DOWN;
    bool ringHasGround = false;
    {   /* v48h: the plane (local y=0) was a safety net 12 m down, so debris over any spot
         * the scan got wrong fell out of sight. It now sits just under the lowest ground
         * found by 16 rays 4.5 m / 9 m out (the street below a roof or balcony blast). */
        float lowZ = floorZ, top = (em->oz > floorZ ? em->oz : floorZ) + F28_MAP_UP;
        int nLow = 0;
        const int nRing = g_cfgStyle == 2 ? 24 : 16;           /* v89e: card mode also 13.5 m out (the stairs below a terrace) */
        for (int i = 0; i < nRing; i++) {
            float a = i * (6.2831853f / 8.0f) + (i >= 16 ? 0.1963f : i >= 8 ? 0.3927f : 0.0f), r = i < 8 ? 4.5f : i < 16 ? 9.0f : 13.5f;
            float p[3], n[3];
            if (GrawRaySeg(em->ox + cosf(a) * r, em->oy + sinf(a) * r, top, em->ox + cosf(a) * r, em->oy + sinf(a) * r,
                           f->rayBot28, p, n) && n[2] > 0.5f) {
                ringHasGround = true;
                if (p[2] < lowZ) { lowZ = p[2]; nLow++; }
            }
        }
        /* On a confirmed flat floor, the safety plane and GRAW's slabs must
         * share a height. A recessed plane creates a lip at every slab edge. */
        const bool levelFloor = g_cfgStyle == 2 && nHits >= 3 && floorZ - lowZ <= 0.01f;
        f->o28z = levelFloor ? lowZ : lowZ - F28_PLANE_BELOW;
        f->planeLow28 = nLow;
        /* v89c: an authored effect (the embassy dust fall) usually gets no bake and no level
         * triangles, so this plane is its ground: put it on the floor the ground rays found,
         * not under the lowest ring ray (0.7 m under the embassy street) */
        if (f->authored28 && g_cfgStyle == 2 && nHits >= 3) { f->o28z = floorZ; f->planeLow28 = -nLow - 1; }
    }
    f->mFloor28 = floorZ; f->mBlastZ28 = em->oz; f->mSurf28 = floorZ;
    if (!f->authored28 && g_cfgStyle == 2 && floorZ - f->o28z > F28_SNAP_MAX) {
        f->drawFloor28 = (DrawFloorCell28*)Alloc28(sizeof(DrawFloorCell28) * F28_DRAW_FLOOR_GRID * F28_DRAW_FLOOR_GRID);
        f->drawFall28 = (DrawFall28*)Alloc28(sizeof(DrawFall28) * N);
    }
    f->srcX28 = em->ox; f->srcY28 = em->oy;
    f->srcZ28 = em->oz > floorZ + 0.05f ? em->oz : floorZ + 0.05f;   /* not under the ground */
    f->t28 = 0.0f;
    f->mTop28 = (em->oz > floorZ ? em->oz : floorZ) + F28_MAP_UP;
    f->mCell28 = f->mWall28 = f->mDone28 = 0;
    f->mPushX28 = f->mPushY28 = 0.0f; f->mNearest28 = 1e30f;
    f->mWallNX28 = f->mWallNY28 = 0.0f;
    {   /* wall ray heights: near the floor, plus around the blast if it is high on a wall */
        static const float base[F28_WALL_BANDS] = { 0.3f, 1.1f, 2.0f, 3.0f };
        int nb = 0;
        for (int b = 0; b < F28_WALL_BANDS; b++) f->mBands28[nb++] = floorZ + base[b];
        for (int b = -1; b <= 1; b++) {
            float z = em->oz + b * 1.0f;
            if (z > floorZ + 3.5f && nb < F28_WALL_BANDS_MAX) f->mBands28[nb++] = z;
        }
        f->mNBands28 = nb;
    }
    f->mRays28 = f->mFrames28 = f->mBoxes28 = f->mFail28 = 0;
    f->mCols28 = f->mSlopes28 = f->mOver28 = f->mWalls28 = f->mMiss28 = 0;
    f->nLvl28 = f->mSnap28 = 0;
    f->mLow28 = f->mHigh28 = 0;
    f->mMs28 = f->mMaxMs28 = f->mSyncMs28 = 0.0;

    f->max28 = N;
    f->pos28 = (float*)Alloc28(N * 12);  f->vel28 = (float*)Alloc28(N * 12);
    f->id28 = (unsigned*)Alloc28(N * 4);
    bool hasEffectBuffers;
    if (f->authored28) {
        f->lifeOut28 = (float*)Alloc28(N * sizeof(float));
        f->densityOut28 = (float*)Alloc28(N * sizeof(float));
        hasEffectBuffers = f->lifeOut28 && f->densityOut28;
    } else {
        f->age28 = (float*)Alloc28(N * 4); f->maxLife28 = (float*)Alloc28(N * 4);
        if (f->card28) f->lifeOut28 = (float*)Alloc28(N * sizeof(float));
        f->gz28 = (float*)Alloc28(N * 4); f->gq28 = (float*)Alloc28(N * 8); f->gok28 = (BYTE*)Alloc28(N);
        f->frz28 = (BYTE*)Alloc28(N); f->fp28 = (float*)Alloc28(N * 12);                 /* v72 settle */
        f->slowT28 = (float*)Alloc28(N * 4); f->vRef28 = (float*)Alloc28(N * 4);
        f->settledMotion28 = (SettledMotion28*)Alloc28(N * sizeof(SettledMotion28));
        if (g_cfgSettle > 0.0f || g_cfgCreep > 0.0f) {
            f->contactFlags28 = (DWORD*)Alloc28(N * sizeof(DWORD));
            f->contactNormals28 = (float*)Alloc28(N * 12);
        }
        hasEffectBuffers = f->age28 && f->maxLife28 && f->gz28 && f->gq28 && f->gok28 &&
                           f->frz28 && f->fp28 && f->slowT28 && f->vRef28 && f->settledMotion28 &&
                           (!f->card28 || f->lifeOut28);
    }
    if (!f->pos28 || !f->vel28 || !f->id28 || !hasEffectBuffers) {
        Free28(f); HeapFree(GetProcessHeap(), 0, f); ZeroMemory(&g_pc28, sizeof(g_pc28)); return 0;
    }

    if (g_cfgStyle == 2) CaptureCardShapes28(f, fl->ownerScene);
    f->noSafetyPlane28 = g_cfgStyle == 2 && !f->authored28 && !em->floorHit && !nHits &&
        !ringHasGround && !f->mNShp28 && CardBakeIsEmpty28(fl->ownerScene);
    /* The up-front mapping puts its boxes straight into this scene. */
    BYTE sd[0xA4]; Scene28Desc(sd);
    if (f->noSafetyPlane28) U28(sd, 0x44) = 0;
    int sceneReused = 0;
    f->scene28 = GetScene28(sd, &sceneReused);              /* v48c: pooled scenes */
    if (!f->scene28) {
        ShimLog("  fluid[%d]: 2.8.3 scene creation FAILED", f->fidx);
        Free28(f); HeapFree(GetProcessHeap(), 0, f); ZeroMemory(&g_pc28, sizeof(g_pc28)); return 0;
    }
    g_pc28.f = f;
    float speed = em->speed * SPEED_SCALE * g_cfgThrow; if (speed <= 0.0f) speed = INITIAL_SPEED;
    float life = f->card28 ? em->life : em->life * F28_LIFE_SCALE;
    if (life <= 0.0f) life = PARTICLE_LIFETIME;
    if (f->card28) f->lifeSeconds28 = life;
    g_pc28.speed = speed; g_pc28.life = life;
    /* v47l: reuse a recent scan of this spot (walls and cells come with it), else scan */
    g_nSBox28 = 0; g_nWHit28 = 0; g_recSBox28 = 1;
    const int mirrored = f->mNShp28;
    f->mesh28 = MeshBegin28(f);
    if (g_cfgStyle == 2 && f->mesh28) StairProbe28(f);                                             /* v88c */
    if (g_cfgStyle == 2) {
        Start28Push();
        g_pc28.stage = 2;
        f->mDone28 = 1;
        ShimLog("  fluid[%d] burst %d: card collision: %d baked triangles, %d mirrored static shapes; no ray-built colliders",
                f->fidx, f->bidx, f->mesh28 ? f->mSoup28 : 0, mirrored);
        return 2;
    }
    MapCache28* mc = f->mesh28 ? NULL : CacheFind28(em->ox, em->oy, floorZ, em->oz);
    if (mc) {
        CacheReplayBegin28(f, mc);                           /* v61: wall hits now, boxes over frames */
        g_pc28.usedCache = 1; g_pc28.mc = mc; g_pc28.boxI = 0;
        Start28Push();
        g_pc28.stage = 4;                                    /* replay, then the spawn */
    } else g_pc28.stage = 1;
    return 2;
}

/* Stage 4 (v61): the reused scan's boxes, time-boxed like the cells. */
static int Start28Replay(LARGE_INTEGER t0, LARGE_INTEGER fq) {
    LARGE_INTEGER a, t; QueryPerformanceCounter(&a);
    int done = CacheReplayBoxes28(g_pc28.f, g_pc28.mc, &g_pc28.boxI, t0, fq);
    QueryPerformanceCounter(&t);
    g_pc28.f->mSyncMs28 += (t.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart;
    if (done) g_pc28.stage = 3;
    return 2;
}

/* Stage 1: the walls at the blast height, then the spawn push away from them. */
static int Start28Walls() {
    MapBeginWalls28(g_pc28.f);
    Start28Push();
    g_pc28.stage = 2;
    return 2;
}

/* Stage 2: the cells around the (pushed) spawn and the one under the blast, time-boxed;
 * the rest of the area is mapped per frame once the burst runs (MapStep28). */
static int Start28Cells(LARGE_INTEGER t0, LARGE_INTEGER fq) {
    Burst28* f = g_pc28.f;
    const float r = g_pc28.spawnR + F28_MAP_SYNC_PAD, bx = g_pc28.sx, bz = g_pc28.sz;
    LARGE_INTEGER a, t; QueryPerformanceCounter(&a);
    int did = 0;
    if (f->mNShp28 || CardWallPending28(f, r + 1.0f) ||
        (f->mesh28 && f->mPolyCur28 < f->mNPoly28)) {  /* source collision near the spawn first */
        QueryPerformanceCounter(&t);
        double left = StartBudget28() - (t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
        const float push = sqrtf(bx * bx + bz * bz);
        MeshStep28(f, left > 0.3 ? left : 0.3, r + push + 1.0f);
        if (CardWallPending28(f, r + push + 1.0f) ||
            (f->mPolyCur28 < f->mNPoly28 && f->mPolyD28[f->mPolyCur28] <= r + push + 1.0f)) {   /* more next frame */
            QueryPerformanceCounter(&t);
            f->mSyncMs28 += (t.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart;
            return 2;
        }
        did = 1;
    }
    if (g_cfgStyle == 2) {
        QueryPerformanceCounter(&t);
        f->mSyncMs28 += (t.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart;
        g_pc28.stage = 3;
        return 2;
    }
    while (g_pc28.cellI < g_nCells28) {
        if (did) {
            QueryPerformanceCounter(&t);
            if ((t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart >= F28_START_MS) break;
        }
        int i = g_pc28.cellI++;
        const Cell28* c = &g_cells28[i];
        float ddx = c->dx - bx, ddz = c->dy - bz;
        if ((c->dx == 0.0f && c->dy == 0.0f) || ddx * ddx + ddz * ddz <= (r + c->size * 0.5f) * (r + c->size * 0.5f)) {
            f->mRays28 += MapCell28(f, c->dx, c->dy, c->size, i);
            f->cellDone28[i] = 1; f->mSyncCells28++; did = 1;
        }
    }
    QueryPerformanceCounter(&t);
    f->mSyncMs28 += (t.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart;
    if (g_pc28.cellI >= g_nCells28) g_pc28.stage = 3;
    return 2;
}

static bool ClearCardSpawn28(const Burst28* f, const DummyEmitter& em, float point[3]) {
    if (!f->mSoup28 || !f->mTri28 || fabsf(em.az) > 0.5f) return false;
    const float reach = 0.32f;
    const float clear = 0.035f;
    const float start[3] = {point[0] + f->o28x, point[2] + f->o28y, point[1] + f->o28z};
    const float axis[3] = {em.ax, em.ay, em.az};
    float end[3], depths[2];
    for (int side = 0; side < 2; side++) {
        const float sign = side ? 1.0f : -1.0f;
        for (int k = 0; k < 3; k++) end[k] = start[k] + axis[k] * reach * sign;
        float t;
        const int face = LmRaySeg(&f->mGrid28, f->mTri28, start, end, 0.0f, &t);
        if (face < 0 || face >= f->mSoup28) return false;
        float n[3]; LmNormal(f->mTri28 + face * 9, n);
        if (fabsf(n[2]) > 0.3f || sign * (axis[0] * n[0] + axis[1] * n[1] + axis[2] * n[2]) < 0.8f)
            return false;
        depths[side] = t * reach;
    }
    // Opposing outward faces bound the emitter inside a thin piece of the bake.
    if (depths[0] + depths[1] > reach) return false;
    const float step = depths[1] + clear;
    for (int k = 0; k < 3; k++) end[k] = start[k] + axis[k] * step;
    float t;
    if (LmRaySeg(&f->mGrid28, f->mTri28, start, end, (depths[1] + 0.001f) / step, &t) >= 0) return false;
    float target[3] = {end[0] - f->o28x, end[2] - f->o28z, end[1] - f->o28y};
    if (InSBox28(target, 0.02f)) return false;
    memcpy(point, target, sizeof(target));
    ShimLog("  fluid[%d] burst %d: emitter advanced %.3f m out of a thin baked wall along its launch axis",
            f->fidx, f->bidx, step);
    return true;
}

/* Stage 3: spawn the particles and create the fluid; the burst goes live. */
static int Start28Spawn() {
    Burst28* f = g_pc28.f; DummyFluid* fl = g_pc28.fl;
    const DummyEmitter* em = &g_pc28.e0;
    const unsigned N = f->max28;
    const float sp = 1.0f / F28_REST_PPM;
    const int stream = g_pc28.stream;
    const float ballR = g_pc28.ballR, spawnR = g_pc28.spawnR, speed = g_pc28.speed, life = g_pc28.life;
    const float floorZ = g_pc28.floorZ, sx = g_pc28.sx, sz = g_pc28.sz, bcx = g_pc28.bcx, bcy = g_pc28.bcy;
    const int nHits = g_pc28.nHits, floorMaskUsed = g_pc28.floorMask, mc = g_pc28.usedCache;
    (void)spawnR;
    float* ipos = f->authored28 ? NULL : (float*)Alloc28(N * 12);
    float* ivel = f->authored28 ? NULL : (float*)Alloc28(N * 12);
    if (!f->authored28 && (!ipos || !ivel)) {
        if (ipos) HeapFree(GetProcessHeap(), 0, ipos);
        if (ivel) HeapFree(GetProcessHeap(), 0, ivel);
        Start28Abort("out of memory");
        return 0;
    }
    memcpy(f->whit28, g_whit28, sizeof(f->whit28)); f->nWhit28 = g_nWHit28;
    float cy = em->oz - f->o28z;
    float cyMin = (f->mSurf28 - f->o28z) + (stream ? 0.05f : ballR + sp);
    if (cy < cyMin) cy = cyMin;
    /* walls the burst must spray away from (distance from the pushed centre) */
    float aimN[WHIT28_MAX][2]; int nAim = 0;
    for (int w = 0; w < g_nWHit28; w++) {
        const WallHit28* h = &g_whit28[w];
        float sd = (bcx - h->px) * h->nx + (bcy - h->py) * h->ny;
        if (sd < F28_WALL_REFLECT_D && sd > -0.5f) { aimN[nAim][0] = h->nx; aimN[nAim][1] = h->ny; nAim++; }
    }
    /* An explosion can't be inside solid geometry: an up-front box reaching well into the
     * (already pushed) spawn ball is a mapping mistake -- release it (probe11: vt[8]). */
    unsigned removedK[4] = { 0, 0, 0, 0 }, removed = 0;
    for (int i = 0; g_cfgStyle != 2 && i < g_nSBox28; ) {
        SBox28* b = &g_sbox28[i];
        float d[3] = { sx - b->c[0], cy - b->c[1], sz - b->c[2] }, e2 = 0.0f;
        for (int a = 0; a < 3; a++) {
            float l = d[0] * b->r[a] + d[1] * b->r[3 + a] + d[2] * b->r[6 + a];
            float ex = fabsf(l) - b->h[a];
            if (ex > 0.0f) e2 += ex * ex;
        }
        if (e2 < (0.6f * spawnR) * (0.6f * spawnR) && b->actor) {
            __try { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, b->actor); f->mBoxes28--; }
            __except(EXCEPTION_EXECUTE_HANDLER) {}
            for (int r = 0; r < f->nRec28; r++)
                if (f->rec28[r].actor == b->actor) { f->rec28[r].actor = NULL; QueueMesh28(f->rec28[r].mesh, f->rec28[r].triangleMesh); f->rec28[r].mesh = NULL; }
            removedK[b->kind & 3]++; removed++;
            g_sbox28[i] = g_sbox28[--g_nSBox28];
        } else i++;
    }
    int R = (int)(ballR / sp) + 2;
    unsigned k = 0, skipped = 0, blockK[4] = { 0, 0, 0, 0 };
    int lastBlock = -1;
    f->srcLY28 = cy;
    if (stream && !f->authored28) {   /* v58: tuned grenade and launcher spray */
        float pt[3] = { sx, cy, sz };
        if (g_cfgStyle != 2 || !ClearCardSpawn28(f, *em, pt)) {
            for (int up = 0; up < 15 && InSBox28(pt, 0.02f); up++) pt[1] += 0.1f;
        }
        memcpy(f->emPos28, pt, 12); f->srcLY28 = pt[1];
        f->stream28 = 1;
        f->emAx28[0] = em->ax; f->emAx28[1] = em->ay; f->emAx28[2] = em->az;
        /* v124 HandGrenadeUpright (off by default; not what the game asks for): a hand
         * grenade that goes off lying on the ground can get a sideways or downward axis
         * (recorded: (0.88,-0.46,-0.13)); half the 90-degree spray then starts in the
         * ground and slides out at once. Aim those straight up, as the game does for an
         * upright grenade (0,0,1). A grenade against a wall (axis out of a wall found
         * near the blast) or above the floor keeps the game's axis. */
        if (g_cfgHandUpright && f->card28 && em->speed == F28_HAND_GRENADE_SPEED &&
            em->oz - floorZ < 0.5f && em->az < 0.9f) {
            const float hl = sqrtf(em->ax * em->ax + em->ay * em->ay);
            bool wall = false;
            for (int w = 0; w < nAim && hl > 0.01f; w++)
                wall |= (em->ax * aimN[w][0] + em->ay * aimN[w][1]) / hl > 0.7f;
            if (!wall) {
                f->emAx28[0] = 0.0f; f->emAx28[1] = 0.0f; f->emAx28[2] = 1.0f;
                ShimLog("  fluid[%d] burst %d: hand grenade on the ground, axis (%.2f,%.2f,%.2f) -> straight up (HandGrenadeUpright)",
                        f->fidx, f->bidx, em->ax, em->ay, em->az);
            } else ShimLog("  fluid[%d] burst %d: hand grenade against a wall, game axis kept (HandGrenadeUpright)", f->fidx, f->bidx);
        }
        f->emCos28 = cosf(em->randAngle);
        f->emAngle28 = em->randAngle;
        f->emSpeed28 = speed;
        if (f->card28 && g_cfgSpeedCap > 0.0f) {
            /* The legacy CPU-side scaling gives 5.4–6 m/s for these emitters.
             * Card mode uses the PPU-derived launch speed, limited by the same cap. */
            f->emSpeed28 = g_cfgSpeedCap * (g_cfgThrow < 1.0f ? g_cfgThrow : 1.0f);
        }
        memcpy(f->emRP28, em->rpos, 12);
        f->emRate28 = em->rate >= 100.0f && em->rate <= 100000.0f ? em->rate : 4000.0f;
        f->nAim28 = nAim; memcpy(f->aim28, aimN, nAim * sizeof(aimN[0]));
        if (f->card28) {
            const float x = em->rot[0], y = em->rot[3], z = em->rot[6];
            if (fabsf(x*x+y*y+z*z-1) < .001f && fabsf(x*f->emAx28[0]+y*f->emAx28[1]+z*f->emAx28[2]) < .001f) {
                f->emRight28[0]=x; f->emRight28[1]=y; f->emRight28[2]=z;
            }
            f->emForwardOnly28 = MissingRearWall28(f);
            // Global setup scratch changes as soon as another blast starts.
            if (g_nSBox28) {
                const size_t bytes = g_nSBox28 * sizeof(SBox28);
                f->emBoxes28 = (SBox28*)malloc(bytes);
                if (f->emBoxes28) {
                    memcpy(f->emBoxes28, g_sbox28, bytes);
                    f->nEmBoxes28 = g_nSBox28;
                }
            }
        }
        const unsigned seed = f->card28 ? (unsigned)(f->emRate28 / g_cfgStepRate) : (unsigned)(f->emRate28 / 60.0f) + 1;
        const unsigned k0 = min(seed, N);
        if (f->card28) f->emAcc28 = -(float)k0;  /* TickBurst28 also runs before the first simulate */
        k = DebrisPoolSlots28(fl, k0);
        for (unsigned i = 0; i < k; i++) StreamOne28(f, &ipos[i * 3], &ivel[i * 3], i);
        f->emLeft28 = N - (DeferredPool28(f) ? k : k0);
        f->emAdded28 = f->poolLive28 = k;
        if (DeferredPool28(f)) {
            if (k < k0) PoolWait28(f);
        } else f->emPoolSkipped28 = k0 - k;
    }
    for (float rr = ballR; !stream && k < N && rr < ballR * 3.0f; rr += sp * 0.5f) {
        k = 0; skipped = 0; blockK[0] = blockK[1] = blockK[2] = blockK[3] = 0;
        for (int ix = -R * 3; ix <= R * 3 && k < N; ix++)
        for (int iy = -R * 3; iy <= R * 3 && k < N; iy++)
        for (int iz = -R * 3; iz <= R * 3 && k < N; iz++) {
            float lx = ix * sp, ly = iy * sp, lz = iz * sp;
            if (lx*lx + ly*ly + lz*lz > rr * rr) continue;
            {   /* never start inside a wall/column/slab (v47i clump: trapped, motionless) */
                float lp3[3] = { sx + lx, cy + ly, sz + lz };
                int bi = InSBox28(lp3, sp * 0.5f);
                if (bi) { skipped++; blockK[g_sbox28[bi - 1].kind & 3]++; lastBlock = bi - 1; continue; }
            }
            ipos[k*3+0] = sx + lx; ipos[k*3+1] = cy + ly; ipos[k*3+2] = sz + lz;
            /* same dome as the v44 burst (wide, upward pop), but v48e: mostly OUTWARD from
             * the ball centre (its spot in the ball, -1..1 per axis), so the spray reads as
             * coming from one point; F28_RADIAL of it is positional, the rest random */
            const float inv = 1.0f / rr;
            float rxn = lx * inv, ryn = lz * inv, rzn = ly * inv;          /* world x, y, up */
            float dx = (F28_RADIAL * rxn + (1.0f - F28_RADIAL) * (FastRand() * 2.0f - 1.0f)) * HORIZONTAL_SPREAD;
            float dy = (F28_RADIAL * ryn + (1.0f - F28_RADIAL) * (FastRand() * 2.0f - 1.0f)) * HORIZONTAL_SPREAD;
            float dz = 0.6f + 0.9f * (F28_RADIAL * (0.5f + 0.5f * rzn) + (1.0f - F28_RADIAL) * FastRand());
            float len = (float)sqrt(dx*dx + dy*dy + dz*dz); if (len < 1e-4f) len = 1.0f;
            float s = speed * (1.0f - 0.5f * F28_SPEED_JITTER + F28_SPEED_JITTER * FastRand());
            float vx = dx/len*s, vy = dy/len*s, vz = dz/len*s;            /* world Z-up */
            for (int w = 0; w < nAim; w++) {   /* reflect into-wall parts: debris sprays out (probe10) */
                float vn = vx * aimN[w][0] + vy * aimN[w][1];
                if (vn < 0.0f) { vx -= 2.0f * vn * aimN[w][0]; vy -= 2.0f * vn * aimN[w][1]; }
            }
            ivel[k*3+0] = vx;  ivel[k*3+1] = vz;  ivel[k*3+2] = vy;   /* Z-up -> Y-up */
            k++;
        }
    }
    for (unsigned i = 0; !f->authored28 && i < N; i++) {
        f->age28[i] = 0.0f;
        f->maxLife28[i] = f->card28 ? f->lifeSeconds28 :
            life * (F28_LIFE_MIN + (1.0f - F28_LIFE_MIN) * FastRand()) + LIFETIME_BONUS;
    }

    DWORD nIn = k;
    BYTE fd[0x160]; ZeroMemory(fd, sizeof(fd));
    const bool launcherContact = g_cfgLauncherContact && f->card28 &&
        (em->speed == F28_LAUNCHER_SPEED || (em->speed == F28_HAND_GRENADE_SPEED && g_cfgHandGrenade == 0));
    float damping = g_cfgDamping >= 0.0f ? g_cfgDamping : F28_DAMPING;
    float bounce = g_cfgBounce >= 0.0f ? g_cfgBounce : F28_RESTITUTION;
    float friction = g_cfgGroundStick >= 0.0f ? g_cfgGroundStick : F28_FRICTION;
    if (launcherContact) {
        damping = F28_LAUNCHER_DAMPING;
        bounce = F28_LAUNCHER_BOUNCE;
        friction = F28_LAUNCHER_FRICTION;
    }
    if (!f->authored28) {
        U28(fd, 0x00) = (DWORD)&nIn; U28(fd, 0x04) = (DWORD)ipos; U28(fd, 0x08) = (DWORD)ivel;
        U28(fd, 0x20) = 12; U28(fd, 0x24) = 12;                           /* initialParticleData */
    }
    if (f->card28) {
        U28(fd, 0x0C) = (DWORD)f->maxLife28; U28(fd, 0x28) = sizeof(float);
        U28(fd, 0xE0) = (DWORD)f->lifeOut28; U28(fd, 0xFC) = sizeof(float);
    }
    U28(fd, 0x40) = N; F28(fd, 0x48) = F28_REST_PPM; F28(fd, 0x4C) = 1000.0f; F28(fd, 0x50) = 1.2f;
    F28(fd, 0x54) = g_cfgSpeedCap > 0.0f ? g_cfgSpeedCap / (float)g_cfgStepRate * F28_REST_PPM   /* v73: per step; */
                                         : F28_MOTION_LIMIT * 60.0f / (float)g_cfgStepRate;      /* v76: StepRate */
    F28(fd, 0x58) = 0.12f; U28(fd, 0x5C) = 16;
    F28(fd, 0x60) = F28_STIFFNESS; F28(fd, 0x64) = F28_VISCOSITY;
    F28(fd, 0x6C) = damping;
    if (f->handGrenade28) F28(fd, 0x78) = F28_HAND_GRENADE_LIFT;            /* externalAcceleration.y, local up */
    F28(fd, 0x84) = 1.0f;                                                 /* projection plane normal +Y */
    F28(fd, 0x90) = bounce;                                               /* static shapes */
    F28(fd, 0x94) = GroundFriction28(friction);                             /* convert 60 Hz value to the current step rate */
    F28(fd, 0xA0) = g_cfgChunkBounce;                                     /* dynamic = mirrored moving chunks */
    F28(fd, 0xA4) = g_cfgSlideStick >= 0.0f ? g_cfgSlideStick : F28_DYN_FRICTION;
    F28(fd, 0xB0) = 0.2f; U28(fd, 0xB4) = stream ? 2 : F28_SIM_METHOD; U28(fd, 0xB8) = 3;   /* v58: stream = no particle interaction */
    U28(fd, 0xD4) = (DWORD)&f->n28; U28(fd, 0xD8) = (DWORD)f->pos28;      /* particlesWriteData */
    U28(fd, 0xDC) = (DWORD)f->vel28; U28(fd, 0xE8) = (DWORD)f->id28;
    U28(fd, 0xF4) = 12; U28(fd, 0xF8) = 12; U28(fd, 0x104) = 4;
    if (f->contactFlags28 && f->contactNormals28) {
        U28(fd, 0xEC) = (DWORD)f->contactFlags28; U28(fd, 0xF0) = (DWORD)f->contactNormals28;
        U28(fd, 0x108) = 4; U28(fd, 0x10C) = 12;
    }
    U28(fd, 0x13C) = 0x09;                    /* ENABLED|VISUALIZATION -- NOT hardware (0x10) */
    if (f->authored28) EffectFluidDesc28(fd, fl->effect, f);
    const char* gpuWhy = g_cfgGpu ? GpuGroundFallback28(f) : NULL;   /* v120 [Debris] Gpu */
    if (g_cfgGpu && !gpuWhy) U28(fd, 0x13C) |= F28_FLUID_HARDWARE;

    __try {
        f->fluid28 = CreateFluidWithFallback28(f->scene28, fd);
        f->gpu28 = f->fluid28 && (U28(fd, 0x13C) & F28_FLUID_HARDWARE);
        if (g_cfgGpu && f->fluid28 && !f->authored28)
            ShimLog("  fluid[%d] burst %d: debris fluid on the %s%s (%d boxes as convex hulls)", f->fidx, f->bidx,
                    f->gpu28 ? "GPU" : "CPU: ", f->gpu28 ? "" : gpuWhy ? gpuWhy : "the SDK kept it off the GPU",
                    f->mGpuBoxHulls28);
        if (f->authored28 && f->fluid28) f->nativeEmitter28 = MakeEffectEmitter28(f, *em);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  PhysX 2.8.3: exception creating fluid or emitter");
    }
    if (ipos) HeapFree(GetProcessHeap(), 0, ipos);
    if (ivel) HeapFree(GetProcessHeap(), 0, ivel);
    if (f->card28 && !f->authored28 && f->fluid28) {
        memcpy(f->fluidDesc28, fd, sizeof(fd));
        memset(f->fluidDesc28, 0, 0x40);   /* The spawn buffer belonged to the initial creation. */
    }
    if (!f->fluid28 || (f->authored28 && !f->nativeEmitter28)) {
        Start28Abort(f->fluid28 ? "native emitter creation failed" : "fluid creation failed");
        return 0;
    }
    {   /* lowest free ID block among the live bursts */
        unsigned used = 0;
        for (int i = 0; i < fl->nB28; i++) used |= 1u << fl->b28[i]->idBlock28;
        unsigned blk = 0; while (used & (1u << blk)) blk++;
        f->idBlock28 = blk;
        f->idBase = f->authored28 ? (MAX_BURSTS28 + blk) * (F28_EFFECT_CAP + 1u) : blk * N;
    }
    f->sourceEmitter28 = g_pc28.em;
    f->sourceSerial28 = em->serial;
    fl->b28[fl->nB28++] = f;
    char g_pc28fr[128]; memcpy(g_pc28fr, g_pc28.floorRays, sizeof(g_pc28fr));
    DummyEmitter emLog = g_pc28.e0; em = &emLog;             /* the logs below outlive g_pc28 */
    ZeroMemory(&g_pc28, sizeof(g_pc28));                     /* v59: the next blast may start */
    if (removed)
        ShimLog("  fluid[%d] burst %d: removed %u boxes overlapping the blast (columns=%u slopes=%u slabs=%u walls=%u)",
                f->fidx, f->bidx, removed, removedK[0], removedK[1], removedK[2], removedK[3]);
    if (launcherContact)
        ShimLog("  fluid[%d] burst %d: launcher contacts: damping %.2f, static bounce %.2f, ground stickiness %.4f",
                f->fidx, f->bidx, damping, bounce, friction);
    if (skipped > N / 4 && lastBlock >= 0) {
        const SBox28* lb = &g_sbox28[lastBlock];
        ShimLog("  fluid[%d] burst %d: spawn blocked by columns=%u slopes=%u slabs=%u walls=%u; e.g. kind %d box "
                "centre local (%.2f,%.2f,%.2f) half (%.2f,%.2f,%.2f), spawn centre local (%.2f,%.2f,%.2f)",
                f->fidx, f->bidx, blockK[0], blockK[1], blockK[2], blockK[3], lb->kind,
                lb->c[0], lb->c[1], lb->c[2], lb->h[0], lb->h[1], lb->h[2], sx, cy, sz);
    }
    if (f->authored28)
        ShimLog("  fluid[%d] burst %d: authored effect pool=%u emitter=%u type=%u method=%u rate=%.1f/s "
                "life=%.2f s launch=%.3f m/s damping=%.4f adhesion=(%.3f, %.3f) bounce=(%.2f, %.2f)",
                f->fidx, f->bidx, N, em->maxParticles, em->type, U28(fd, 0xB4), em->rate, f->lifeSeconds28,
                f->emSpeed28, F28(fd, 0x6C), fl->effect.staticAdhesion, fl->effect.dynamicAdhesion, F28(fd, 0x90), F28(fd, 0xA0));
    else if (stream)
        ShimLog("  fluid[%d] burst %d (%d live): REAL 2.8.3 fluid, STREAM of %u particles at %.0f/s from the impact point "
                "(raised %.2f m), axis (%.2f,%.2f,%.2f) cone %.0f deg, blast=(%.1f,%.1f,%.1f) floor=%.2f (%d/5 %s rays: %s) %s launch speed=%.2f m/s",
                f->fidx, f->bidx, fl->nB28, N, f->emRate28, f->emPos28[1] - cy, em->ax, em->ay, em->az, em->randAngle * 57.29578f,
                em->ox, em->oy, em->oz, floorZ, nHits, floorMaskUsed ? "ground-mask" : "all-slot", g_pc28fr, f->card28 ? "card" : "base", f->emSpeed28);
    else
    ShimLog("  fluid[%d] burst %d (%d live): REAL 2.8.3 fluid, %u particles (%u spawn spots inside boxes skipped), "
            "blast=(%.1f,%.1f,%.1f) floor=%.2f (%d/5 %s rays: %s) speed=%.1f m/s",
            f->fidx, f->bidx, fl->nB28, k, skipped, em->ox, em->oy, em->oz, floorZ, nHits,
            floorMaskUsed ? "ground-mask" : "all-slot", g_pc28fr, speed);
    if (mc)
        ShimLog("  fluid[%d] burst %d: REUSED the scan of burst %d (%.2f m away): %d boxes replayed",
                f->fidx, f->bidx, f->cacheFrom28, sqrtf(f->covX28 * f->covX28 + f->covY28 * f->covY28), f->mBoxes28);
    if (f->noSafetyPlane28)
        ShimLog("  fluid[%d] burst %d: safety plane omitted (empty bake, no mirrored shapes or ground ray hits)",
                f->fidx, f->bidx);
    else if (f->planeLow28 < 0)
        ShimLog("  fluid[%d] burst %d: safety plane at %.2f, on the floor (authored effect: its ground; %d of 24 ring rays found lower ground)",
                f->fidx, f->bidx, f->o28z, -f->planeLow28 - 1);
    else
    ShimLog("  fluid[%d] burst %d: safety plane at %.2f (floor %.2f; %d of %d ring rays found lower ground)",
            f->fidx, f->bidx, f->o28z, floorZ, f->planeLow28, g_cfgStyle == 2 ? 24 : 16);
    ShimLog("  fluid[%d] burst %d: map up front %.1f ms (%d rays, %d of %d cells): surface=%.2f, %d boxes so far, "
            "spawn push=(%.2f,%.2f), nearest wall %.2f m%s, %d wall heights; the rest maps at %d rays/frame",
            f->fidx, f->bidx, f->mSyncMs28, f->mRays28, f->mSyncCells28, g_nCells28, f->mSurf28,
            f->mBoxes28, f->mPushX28, f->mPushY28, f->mNearest28 < 1e29f ? f->mNearest28 : -1.0f,
            nAim ? " (burst aimed away from walls)" : "", f->mNBands28, F28_MAP_RAYS_FRAME);
    return 1;
}

/* Start (or carry on starting) the burst of this emitter. 1 = live, 0 = failed or
 * skipped, 2 = still starting (call again next frame). */
static int Create28(DummyFluid* fl, DummyEmitter* em) {
    fl->tried28 = 1;
    if (!Init28()) return 0;
    if (g_pc28.f && (g_pc28.fl != fl || g_pc28.em != em)) return 2;     /* another blast is starting */
    if (g_pc28.f && em->inUse && g_pc28.e0.serial != em->serial)
        Start28Abort("its emitter was reused");                         /* then start this one */
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    double used = 0.0;
    g_recSBox28 = g_pc28.f ? 1 : 0;
    for (;;) {
        const int st = g_pc28.f ? g_pc28.stage : 0;
        int r = !g_pc28.f ? Start28Setup(fl, em) : st == 1 ? Start28Walls() : st == 2 ? Start28Cells(t0, fq)
              : st == 4 ? Start28Replay(t0, fq) : Start28Spawn();
        QueryPerformanceCounter(&t1);
        const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, d = ms - used; used = ms;
        if (r == 0) { g_recSBox28 = 0; return 0; }
        Burst28* f = r == 1 ? fl->b28[fl->nB28 - 1] : g_pc28.f;
        f->stMs28[st] += d;
        if (r == 1) {
            g_recSBox28 = 0;
            f->stFrames28++; if (used > f->stMax28) f->stMax28 = used;
            ShimLog("  fluid[%d] burst %d: start spread over %d frame(s): setup %.1f ms, walls %.1f, cells %.1f, reused scan %.1f, spawn %.1f "
                    "(most in one frame %.1f ms)", f->fidx, f->bidx, f->stFrames28,
                    f->stMs28[0], f->stMs28[1], f->stMs28[2], f->stMs28[4], f->stMs28[3], f->stMax28);
            return 1;
        }
        if (used >= StartBudget28() || (st == 2 && g_pc28.stage == 2) || (st == 4 && g_pc28.stage == 4)) {   /* this frame's share is used */
            g_recSBox28 = 0;
            f->stFrames28++; if (used > f->stMax28) f->stMax28 = used;
            return 2;
        }
    }
}

/* Real ground Z under a landed particle (world X,Y), or the plane height if
 * there's no usable hit. Cached per particle ID; *budget limits raycasts. */
static float CardSnapTop28(const Burst28* f) {
    return fminf(f->o28z + F28_CARD_SNAP_MAX, f->mFloor28 + F28_CARD_SNAP_ABOVE);
}
static bool NeedsGroundDrawCheck28(const Burst28* f, float wz, float verticalSpeed, bool still) {
    if (g_cfgStyle == 2 && f->mFloor28 - f->o28z > F28_SNAP_MAX) {
        /* Check at the point of crossing, not just after the fleck lands.
         * This keeps a falling fleck visible if it is headed through a gap.
         * v86: with the holes filled, a fleck above the plane is on real ground. */
        if (f->mFill28 > 0) return wz >= f->o28z - F28_SNAP_HEIGHT && wz < f->o28z + F28_FILL_DRAW;
        return wz >= f->o28z - F28_SNAP_HEIGHT && wz < CardSnapTop28(f);
    }
    return fabsf(wz - f->o28z) < F28_SNAP_HEIGHT && (still || fabsf(verticalSpeed) < 0.15f);
}

static float Ground28(Burst28* f, unsigned id, float wx, float wy, int* budget) {
    float* q = &f->gq28[id * 2];
    if (f->gok28[id]) {
        float dx = wx - q[0], dy = wy - q[1];
        if (dx * dx + dy * dy < F28_SNAP_REQUERY * F28_SNAP_REQUERY)
            return f->gok28[id] == 1 ? f->gz28[id] : f->o28z;
    }
    if (*budget <= 0) return f->o28z;
    (*budget)--;
    float p[3], n[3];
    q[0] = wx; q[1] = wy;
    const unsigned __int64 savedMask = g_slotMask;
    g_slotMask = F28_GROUND_SLOT;
    const int hit = GrawRaySeg(wx, wy, f->o28z + F28_SNAP_MAX, wx, wy, f->o28z, p, n);
    g_slotMask = savedMask;
    if (hit && n[2] > 0.5f) {
        f->gz28[id] = p[2]; f->gok28[id] = 1;
        return p[2];
    }
    f->gok28[id] = 2;              /* nothing within range: leave it on the plane */
    return f->o28z;
}

/* Resolve a cell as soon as any fleck would go below its floor. Every fleck in
 * the cell gets the same measured surface immediately, without a per-frame ray
 * quota that could alternately hide and show moving flecks. The normal keeps
 * draw heights continuous across cells on the same slope. */
static float CardGroundDraw28(Burst28* f, float wx, float wy) {
    const float top = CardSnapTop28(f);
    // A 40 cm cell can straddle a kerb. On verified level ground, query the
    // same floor triangles the solver uses at the fleck's own XY. This grid
    // is local to the burst, so no extra calls into GRAW are needed. A miss
    // still falls through to the shared game ray for holes in the mesh.
    if (f->mDirectGround28 && !f->mNativeBakeFloor28 && f->mTri28) {
        const float a[3] = {wx, wy, top}, b[3] = {wx, wy, f->o28z - F28_SNAP_HEIGHT};
        float t;
        const int hit = LmRaySeg(&f->mGrid28, f->mTri28, a, b, 0.0f, &t);
        if (hit >= 0) {
            float normal[3];
            LmNormal(f->mTri28 + hit * 9, normal);
            if (normal[2] >= 0.5f) return fmaxf(f->o28z, top + t * (b[2] - top));
        }
    }
    const float step = F28_DRAW_FLOOR_CELL;
    const int offset = F28_DRAW_FLOOR_GRID / 2;
    const int ix = (int)floorf((wx - f->o28x) / step);
    const int iy = (int)floorf((wy - f->o28y) / step);
    const bool inGrid = f->drawFloor28 && ix >= -offset && ix < offset && iy >= -offset && iy < offset;
    const float cx = inGrid ? f->o28x + (ix + 0.5f) * step : wx;
    const float cy = inGrid ? f->o28y + (iy + 0.5f) * step : wy;
    DrawFloorCell28 point = {};
    DrawFloorCell28* sample = inGrid ? &f->drawFloor28[(iy + offset) * F28_DRAW_FLOOR_GRID + ix + offset] : &point;
    if (!sample->state) {
        float p[3], n[3];
        const unsigned __int64 savedMask = g_slotMask;
        g_slotMask = F28_GROUND_SLOT;
        const int hit = GrawRaySeg(cx, cy, top, cx, cy, f->o28z, p, n);
        g_slotMask = savedMask;
        f->snapRayN28++;
        if (hit && n[2] > 0.5f) {
            sample->z = p[2];
            sample->dzdx = -n[0] / n[2];
            sample->dzdy = -n[1] / n[2];
            sample->state = 2;
        } else sample->state = 1;
    }
    if (sample->state != 2) return f->o28z;
    const float drawZ = sample->z + sample->dzdx * (wx - cx) + sample->dzdy * (wy - cy);
    return fminf(top, fmaxf(f->o28z, drawZ));
}

/* A floor sample can lift a fleck immediately. When it slides off that surface,
 * start falling from the last visible height and land on the new target. */
static float CardDrawFall28(DrawFall28& fall, float simZ, float targetZ, float dt) {
    if (fall.active && targetZ < fall.z) {
        const float z = fall.z - (fall.speed + 0.5f * WORLD_GRAVITY * dt) * dt;
        if (z > targetZ) {
            fall.z = z;
            fall.speed += WORLD_GRAVITY * dt;
            return z;
        }
    }
    fall.z = targetZ;
    fall.speed = 0.0f;
    fall.active = targetZ > simZ;
    return targetZ;
}

/* ── v51: the game's own flying chunks as kinematic twins ───────────────
 * GRAW's explosion chunks, ragdolls and loose props are real PhysX 2.3.3 actors.
 * Each tick (nothing mid-step) the dynamic actors of the game scenes that aren't
 * stepping are snapshotted. Tuned card debris uses the actors GRAW mirrored into
 * its fluid scene; the legacy path uses nearby chunk-scene actors. Each burst
 * copies the chosen shapes as kinematic actors and follows their game poses.
 * The map scan also re-rays cells whose first hit is a chunk.
 * 2.3.3 slots (no headers: argument sizes aligned against the 2.2.0/2.6.4 headers,
 * then disassembled): actor [9] getGlobalPose(NxMat34*) [19] getNbShapes [20] getShapes
 * [26] isDynamic; scene [27] getNbActors [28] getActors; shape [10] getLocalPose;
 * box [34] getDimensions(NxVec3*); sphere [34] getRadius; capsule [35] getRadius
 * [37] getHeight; convex [34] getConvexMesh; convex mesh [2] getCount [3] getFormat
 * [4] getBase [5] getStride (submesh 0, NX_ARRAY_VERTICES = 1, NX_FORMAT_FLOAT = 1).
 * Every object's vtable is checked against the NVIDIA 2.3.3 build first. */
#define F28_CHUNK_R      12.0f   /* chunks this close (horizontally) to a blast collide with its debris */
#define F28_CHUNK_MAX    512
#define RVA233_SCENE_VT   0x12B190
#define RVA233_ACTOR_VT   0x1277D0
#define RVA233_SPHERE_VT  0x126F08
#define RVA233_BOX_VT     0x126FB0
#define RVA233_CAPSULE_VT 0x127058
#define RVA233_CONVEX_VT  0x127108
#define RVA233_CVXMESH_VT 0x128B18
typedef DWORD  (__fastcall *PFN233_U0)(void*, void*);
typedef void** (__fastcall *PFN233_PP)(void*, void*);
typedef BYTE   (__fastcall *PFN233_B0)(void*, void*);
typedef void*  (__fastcall *PFN233_Out)(void*, void*, void*);
typedef float  (__fastcall *PFN233_F0)(void*, void*);
typedef void*  (__fastcall *PFN233_P0)(void*, void*);
typedef DWORD  (__fastcall *PFN233_U2)(void*, void*, DWORD, DWORD);
typedef DWORD  (__fastcall *PFN233_U1)(void*, void*, DWORD);   /* v55: one argument (ret 4) */
typedef const void* (__fastcall *PFN233_P2)(void*, void*, DWORD, DWORD);

/* v53: a chunk is captured with its shapes (kind 1 sphere, 2 box, 3 capsule (v56), 5 convex; local pose
 * and size in game units), so twins are built from the copy and never touch a game
 * scene that may be mid-step. */
#define CHUNK_SH 8          /* v56: 8 (was 4) -- characters carry several capsules */
typedef struct { int kind; float lp[12]; float d[3]; void* mesh; } ChunkShape233;
typedef struct { void* actor; float R[9], t[3]; float r; int ns; ChunkShape233 sh[CHUNK_SH]; float off[3]; } Chunk233;   /* game units/axes; off: its scene's offset (v63) */
static Chunk233 g_chunk[F28_CHUNK_MAX];
static int   g_nChunk = 0;
static Chunk233 g_cardChunk[F28_CHUNK_MAX];
static int   g_nCardChunk = -1;       /* snapshot of the fluid owner during this fetch */
static int   g_chunkState = 0;        /* 0 untested, 1 ok, -1 off (unknown PhysXCore build / disabled) */
/* bit0 = centimetres, bit1 = game Y-up. v52: GRAW's PhysX world is metres, Z-up
 * (v51 log: the nearest actor to a blast was 7.6 m as metres/Z-up, 150-400 m otherwise). */
static int   g_chunkUnits = 0;
/* v53: per game scene, captured right after its own fetchResults (the one moment it is
 * certainly idle). v52 read every scene at the debris scene's fetch and skipped the ones
 * mid-step -- which was always the scene holding the flying chunks (v52 log: up to 698
 * actors scanned, 0 near a blast; v51 caught them once, by luck of timing). */
#define CAP_PER_SCENE 256
static Chunk233 g_cap[32][CAP_PER_SCENE];
static int   g_nCap[32], g_capScanned[32];
static LONG  g_capSkipped = 0;        /* v55: triggers / no-collision shapes and actors skipped */
static DWORD g_capAt[32];

static int Vt233(const void* obj, DWORD rva) {
    __try { return obj && *(DWORD*)obj - (DWORD)g_hPhysXCore == rva; } __except(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
/* v54: GRAW's PhysX scenes are offset from the world (v53c log, one map: physics =
 * world - (159.5, -367.5, 0) in both chunk scenes). The offset is measured at run time:
 * after a blast, the dynamic actors that just appeared (its chunks) sit around the blast
 * point, so blast - median(new actors) is one estimate; the median of the estimates is
 * used once two agree within 2 m (v57: from two distinct blast points; re-checked after). */
static float g_off[3] = { 0, 0, 0 };   /* v63: the most recently updated set's offset (for scenes in no set) */
static int   g_offLocked = 0;
static struct { float w[3]; DWORD at; } g_blasts[8]; static int g_nBlasts = 0;
static void ChunkBlast(float x, float y, float z) {
    if (g_nBlasts < 8) g_nBlasts++;
    memmove(&g_blasts[1], &g_blasts[0], (g_nBlasts - 1) * sizeof(g_blasts[0]));
    g_blasts[0].w[0] = x; g_blasts[0].w[1] = y; g_blasts[0].w[2] = z; g_blasts[0].at = GetTickCount();
}

/* game vector (a direction / local offset) -> world axes and units, no translation */
static void ChunkVecToWorld(const float g[3], float w[3], int units) {
    const float sc = (units & 1) ? 0.01f : 1.0f;
    if (units & 2) { w[0] = g[0] * sc; w[1] = g[2] * sc; w[2] = g[1] * sc; }
    else           { w[0] = g[0] * sc; w[1] = g[1] * sc; w[2] = g[2] * sc; }
}
/* game position -> world (metres, Z-up): axes/units, then the scene's offset */
static void ChunkToWorld(const float g[3], float w[3], int units, const float off[3]) {
    ChunkVecToWorld(g, w, units);
    w[0] += off[0]; w[1] += off[1]; w[2] += off[2];
}

/* Bounding radius of a 2.3.3 convex mesh (game units), cached per mesh. */
static struct { void* m; float r; } g_meshR[256];
static int g_nMeshR = 0;
static float MeshRadius233(void* m) {
    for (int i = 0; i < g_nMeshR; i++) if (g_meshR[i].m == m) return g_meshR[i].r;
    float r = 0.0f;
    DWORD n = ((PFN233_U2)VT28(m, 2))(m, NULL, 0, 1), st = ((PFN233_U2)VT28(m, 5))(m, NULL, 0, 1);
    const BYTE* v = (const BYTE*)((PFN233_P2)VT28(m, 4))(m, NULL, 0, 1);
    for (DWORD i = 0; v && i < n && i < 256; i++) {
        const float* q = (const float*)(v + i * st);
        float d = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]); if (d > r) r = d;
    }
    if (g_nMeshR < 256) { g_meshR[g_nMeshR].m = m; g_meshR[g_nMeshR].r = r; g_nMeshR++; }
    return r;
}

/* World X,Y of every live or about-to-spawn blast. */
static int ChunkCenters(float* cx, float* cy) {
    int nc = 0;
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse) continue;
        for (int b = 0; b < fl->nB28 && nc < 64; b++) if (fl->b28[b] && !fl->b28[b]->dead28) { cx[nc] = fl->b28[b]->o28x; cy[nc] = fl->b28[b]->o28y; nc++; }
        for (int e = 0; e < MAX_EMITTERS_PER_FLUID && nc < 64; e++)
            if (fl->emitters[e].inUse && !fl->emitters[e].emitted) { cx[nc] = fl->emitters[e].ox; cy[nc] = fl->emitters[e].oy; nc++; }
    }
    return nc;
}

/* v53: right after a game scene's fetchResults (it is idle until its next simulate):
 * capture its dynamic actors near a live or pending blast, with their shapes. Only
 * actors near a blast are kept: GRAW parks hundreds of dynamic actors near the world
 * origin, ~400 m from the fighting (v51/v52 logs). */
static void* g_prevSet[32][4096]; static int g_prevN[32];
static int PtrCmp(const void* a, const void* b) { DWORD x = *(const DWORD*)a, y = *(const DWORD*)b; return x < y ? -1 : x > y; }
static int FloatCmp(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y; }
static float Median3(float* v, int n) { qsort(v, n, sizeof(float), FloatCmp); return v[n / 2]; }

/* v54: batches of dynamic actors that appeared in a scene (median position, game
 * units). A blast is matched to the batches within 0.7 s either side of it -- the
 * chunks may appear in a scene stepped before or after the debris registers the blast. */
static struct { DWORD at; float m[3]; int n; } g_batch[32][16]; static int g_nBatch[32];
static void ChunkNewBatch(int si, void** cur, float (*pos)[3], int ncur) {
    if (g_prevN[si] == 0) return;
    if (GetTickCount() - g_sceneBorn[si] < 3000) return;    /* v57: a new scene filling up, not chunks */
    static float xs[4096], ys[4096], zs[4096]; int nn = 0;
    for (int i = 0; i < ncur && nn < 4096; i++)
        if (!bsearch(&cur[i], g_prevSet[si], g_prevN[si], sizeof(void*), PtrCmp)) { xs[nn] = pos[i][0]; ys[nn] = pos[i][1]; zs[nn] = pos[i][2]; nn++; }
    if (nn < 3) return;
    if (g_nBatch[si] == 16) { memmove(&g_batch[si][0], &g_batch[si][1], 15 * sizeof(g_batch[si][0])); g_nBatch[si] = 15; }
    g_batch[si][g_nBatch[si]].at = GetTickCount(); g_batch[si][g_nBatch[si]].n = nn;
    g_batch[si][g_nBatch[si]].m[0] = Median3(xs, nn); g_batch[si][g_nBatch[si]].m[1] = Median3(ys, nn); g_batch[si][g_nBatch[si]].m[2] = Median3(zs, nn);
    g_nBatch[si]++;
}
/* v63: an offset per set of chunk scenes. GRAW builds its chunk scenes in sets (2-3
 * createScene calls within a few ms) at the start and whenever the fighting moves to
 * another area. Each set is offset from the world to about where the blast that made the
 * game build it went off (v62: within 1-2 m, z 0), and several sets can be alive at once
 * (v62 log: one at x~132 and one at x~143, a blast's chunks in either -- a single offset
 * flipped between them). So every set has its own offset:
 *  - taken from the blast that made the game build it, at once;
 *  - then each blast's estimate (blast - median of the actors that just appeared, v54)
 *    goes to the set whose scenes those actors appeared in. One that agrees within 2 m is
 *    averaged in (up to 8). One that disagrees replaces an offset that is only the seed;
 *    otherwise it is a challenger, and two agreeing challengers from spots 3 m apart
 *    replace it (v57).
 * Scenes in no set (GRAW makes one per debris effect) use the most recently updated set's
 * offset. Estimates only use scenes 3 s or older (v57: a new scene's own first actors).
 * (v59-v62's remembered offsets are gone: a set's offset depends on where it was built.) */
#define NOSET 8                          /* g_os[0..7]: sets, reused round robin; [8]: scenes in no set */
typedef struct { float off[3], w; int ok, seeded, seq; DWORD at; float est[4][3], estBl[4][2]; int nEst; } OffSet28;
static OffSet28 g_os[NOSET + 1];
static int g_sceneSet[32];               /* scene slot -> set + 1 (0: none) */
static int g_nextSet = 0, g_runSet = -1, g_setSeq = 0;
static DWORD g_csLastAt = 0; static int g_csRun = 0, g_csRunSi[4];
static int OffAgree2(const float* a, const float* b) {
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2]; return dx * dx + dy * dy + dz * dz < 4.0f;
}
static int BlastsApart(const float* a, const float* b) {
    float dx = a[0] - b[0], dy = a[1] - b[1]; return dx * dx + dy * dy >= 9.0f;
}
static int SetOf(int si) { return si >= 0 && si < 32 && g_sceneSet[si] ? g_sceneSet[si] - 1 : NOSET; }
/* The offset for this scene's actors; NULL while its set's isn't known. */
static const float* SceneOffset(int si) {
    const int k = SetOf(si);
    if (g_os[k].ok) return g_os[k].off;
    return k == NOSET && g_offLocked ? g_off : NULL;
}
static void OffSetUse(int k) { memcpy(g_off, g_os[k].off, 12); g_offLocked = 1; }
static const char* SetName(int k) {
    static char buf[2][24]; static int t = 0; t ^= 1;
    if (k == NOSET) return "scenes in no set";
    _snprintf(buf[t], sizeof(buf[t]), "set #%d", g_os[k].seq); buf[t][23] = 0; return buf[t];
}
/* Hook_CreateScene saw a second scene within 100 ms: a new set. */
static void OffSetNew(int a, int b, DWORD now) {
    const int k = g_nextSet; g_nextSet = (g_nextSet + 1) % NOSET;
    for (int i = 0; i < 32; i++) if (g_sceneSet[i] == k + 1) g_sceneSet[i] = 0;   /* an old set's scenes */
    ZeroMemory(&g_os[k], sizeof(g_os[k])); g_os[k].at = now; g_os[k].seq = ++g_setSeq;
    g_sceneSet[a] = g_sceneSet[b] = k + 1; g_runSet = k;
    ShimLog("chunks: the game built %s of chunk scenes", SetName(k));
}
/* One estimate for set k. */
static void OffSetEstimate(int k, const float* e, const float* bw, int nact) {
    OffSet28* o = &g_os[k];
    if (o->ok && OffAgree2(e, o->off)) {
        const float w = o->w < 1.0f ? 1.0f : o->w;
        for (int c = 0; c < 3; c++) o->off[c] = (o->off[c] * w + e[c]) / (w + 1.0f);
        o->w = w + 1.0f > 8.0f ? 8.0f : w + 1.0f; o->nEst = 0;
        ShimLog("chunks: %s: estimate (%.2f, %.2f, %.2f) from blast at (%.1f, %.1f; %d new actors) agrees -- averaged over %d: (%.2f, %.2f, %.2f)",
                SetName(k), e[0], e[1], e[2], bw[0], bw[1], nact, (int)o->w, o->off[0], o->off[1], o->off[2]);
        OffSetUse(k); return;
    }
    if (k != NOSET && nact >= 20 && (!o->ok || o->w <= 1.0f)) {   /* nothing, or only the seed: the estimate is better */
        if (o->ok) ShimLog("chunks: %s: estimate (%.2f, %.2f, %.2f) from blast at (%.1f, %.1f; %d new actors) replaces the offset taken from its blast (%.2f, %.2f, %.2f)",
                           SetName(k), e[0], e[1], e[2], bw[0], bw[1], nact, o->off[0], o->off[1], o->off[2]);
        else ShimLog("chunks: %s: offset measured (%.2f, %.2f, %.2f) from blast at (%.1f, %.1f; %d new actors) -- chunk collision ACTIVE",
                     SetName(k), e[0], e[1], e[2], bw[0], bw[1], nact);
        memcpy(o->off, e, 12); o->w = 1.0f; o->ok = 1; o->nEst = 0;
        OffSetUse(k); return;
    }
    if (o->nEst == 4) { memmove(o->est[0], o->est[1], 3 * sizeof(o->est[0])); memmove(o->estBl[0], o->estBl[1], 3 * sizeof(o->estBl[0])); o->nEst = 3; }
    memcpy(o->est[o->nEst], e, 12); o->estBl[o->nEst][0] = bw[0]; o->estBl[o->nEst][1] = bw[1]; o->nEst++;
    int m = -1;
    for (int j = 0; j < o->nEst - 1 && m < 0; j++)
        if (OffAgree2(o->est[j], e) && BlastsApart(o->estBl[j], bw)) m = j;
    if (m < 0) {
        if (o->ok) ShimLog("chunks: %s: estimate (%.2f, %.2f, %.2f) from blast at (%.1f, %.1f; %d new actors) disagrees with (%.2f, %.2f, %.2f) -- needs a second one to change it",
                           SetName(k), e[0], e[1], e[2], bw[0], bw[1], nact, o->off[0], o->off[1], o->off[2]);
        else ShimLog("chunks: %s: estimate (%.2f, %.2f, %.2f) from blast at (%.1f, %.1f; %d new actors) -- waiting for a second one from another spot",
                     SetName(k), e[0], e[1], e[2], bw[0], bw[1], nact);
        return;
    }
    for (int c = 0; c < 3; c++) o->off[c] = 0.5f * (o->est[m][c] + e[c]);
    ShimLog("chunks: %s: offset %s (%.2f, %.2f, %.2f) -- two blasts agree%s", SetName(k), o->ok ? "CHANGED to" : "measured",
            o->off[0], o->off[1], o->off[2], o->ok ? "" : ", chunk collision ACTIVE");
    o->w = 2.0f; o->ok = 1; o->nEst = 0;
    OffSetUse(k);
}
/* Blasts 0.7-3 s old: one estimate each, for the set whose scenes got the most new actors
 * around it (within 0.7 s either side). */
static void ChunkCalibrate() {
    const DWORD now = GetTickCount();
    const float sc = (g_chunkUnits & 1) ? 0.01f : 1.0f;    /* (metres, Z-up in practice) */
    static float bx[NOSET + 1][64], by[NOSET + 1][64], bz[NOSET + 1][64];
    for (int b = 0; b < g_nBlasts; b++) {
        if (!g_blasts[b].at || now - g_blasts[b].at < 700 || now - g_blasts[b].at > 3000) continue;
        int nb[NOSET + 1], nact[NOSET + 1];
        for (int k = 0; k <= NOSET; k++) nb[k] = nact[k] = 0;
        for (int si = 0; si < g_sceneCount && si < 32; si++) {
            const int k = SetOf(si);
            for (int q = 0; q < g_nBatch[si] && nb[k] < 64; q++) {
                long dt = (long)(g_batch[si][q].at - g_blasts[b].at);
                if (dt < -700 || dt > 700) continue;
                bx[k][nb[k]] = g_batch[si][q].m[0] * sc; by[k][nb[k]] = g_batch[si][q].m[1] * sc; bz[k][nb[k]] = g_batch[si][q].m[2] * sc;
                nact[k] += g_batch[si][q].n; nb[k]++;
            }
        }
        g_blasts[b].at = 0;                                                  /* used */
        int best = -1;
        for (int k = 0; k <= NOSET; k++) if (nb[k] && (best < 0 || nact[k] > nact[best])) best = k;
        if (best < 0) continue;
        const float* bw = g_blasts[b].w;
        const float e[3] = { bw[0] - Median3(bx[best], nb[best]), bw[1] - Median3(by[best], nb[best]), bw[2] - Median3(bz[best], nb[best]) };
        OffSetEstimate(best, e, bw, nact[best]);
    }
}
/* A new set's offset is taken from the blast that made the game build it (within -50..1000
 * ms of it), so chunk collision works from the first grenade in a new area. */
static void ChunkSeed() {
    const DWORD now = GetTickCount();
    for (int k = 0; k < NOSET; k++) {
        OffSet28* o = &g_os[k];
        if (!o->at || o->seeded || o->ok) continue;
        int hit = -1;
        for (int b = 0; b < g_nBlasts && hit < 0; b++) {
            if (!g_blasts[b].at) continue;
            const long dt = (long)(g_blasts[b].at - o->at);
            if (dt >= -50 && dt <= 1000) hit = b;
        }
        if (hit < 0) { if (now - o->at > 1000) o->seeded = 1; continue; }    /* no blast made it */
        const float* w = g_blasts[hit].w;
        o->off[0] = w[0]; o->off[1] = w[1]; o->off[2] = 0.0f;
        o->ok = 1; o->seeded = 1; o->w = 1.0f;
        ShimLog("chunks: %s was made for the blast at (%.1f, %.1f) -- offset taken from it, chunk collision ACTIVE", SetName(k), w[0], w[1]);
        OffSetUse(k);
    }
}
/* ── v69: the game's own level triangles as the debris ground ─────────
 * GRAW keeps its level collision (roads, kerbs, steps, walls) as static triangle meshes:
 * not in the debris scene, but in every chunk scene, each shifted by its own offset
 * (2026-12-04 recording: 26-34 static mesh actors, 13-15k triangles per scene; their
 * heights match the engine's rays to a few mm). The card's debris collided with exactly
 * these triangles; the v47-v68 ray map only approximated them with boxes (the strips,
 * squares and kerb pile-ups). A 2.8.3 software fluid leaks through a plain triangle mesh
 * (probe18), so each burst copies the triangles near the blast into its scene as cooked
 * convex PRISMS: coplanar neighbours merged into convex polygons first (LmMerge, about
 * half as many), each pushed 30 cm into its surface (less where the object is thinner).
 * All static: the flat-ground fluid settings everywhere (GroundStickiness).
 * The ray map still runs: a cell whose first hit is on the triangles gets no box,
 * anything else (a car, a crate, a chunk, a gap) gets its v68 boxes; wall boxes only
 * where the wall isn't in the triangles. Walls still give the spawn push.
 * Offsets: the level pieces sit on a 5 m grid. Each scene's grid phase (its mesh actors'
 * positions mod 5 m) and the world's (learned by fitting a burst's ground rays to the
 * triangles, LmRegister, ~7 ms, a few times a session) pin a scene's offset exactly from
 * its set's rough estimate (which only has to be within 2.5 m). Until the world's grid is
 * known, a burst uses the ray map. */
#define RVA233_TRIMESH_VT     0x1271A8   /* NxTriangleMeshShape: [34] getTriangleMesh */
#define RVA233_TRIMESHMESH_VT 0x12B800   /* NxTriangleMesh: [2] getCount [3] getFormat [4] getBase [5] getStride
                                            (submesh 0; array 0 = triangles (u32 or u16), 1 = vertices) */
#define LVL_MAX_TRIS          65536
#define LVL_BUCKET            2.0f       /* a scene's bucket grid (m) */
#define F28_MESH_R            15.0f      /* triangles this close (horizontally) to the blast become prisms */
#define F28_MESH_MAX_TRIS     6000
#define F28_MESH_TOL          0.04f      /* a ray hit this close to the triangles' surface: covered */
#define F28_MESH_MS           2.0        /* prism cooking per frame (ms) once the burst is live */
#define F28_MESH_DEPTH        0.30f      /* how far a prism reaches into its surface (probe18) */
#define F28_MB_CELL           0.5f       /* a burst's bucket grid (m) */
#define F28_REG_MAX           8          /* offset fits per session */
#define F28_REG_MIN_RAYS      80
/* v70: GRAW's cars, posts, kerb stones, crates... are NOT in the triangles (the 2026-12-04
 * recording: flat road under both cars) but static boxes / spheres / capsules / convexes
 * of the same chunk scenes (the burnt car: a 2.4 x 3.0 x 2.6 m box; lamp posts: 0.17 m
 * capsules 8.85 m long). v69 left them to the ray map's coarse columns (0.5-2 m cells),
 * and the debris slid through the parts of a car the cell rays missed. Each burst now
 * copies them exactly (static, same offset as the triangles); a cell or wall ray whose
 * hit is on one of them needs no box. */
#define LVL_MAX_SHAPES        1024
#define LVL_MAX_CVX_PTS       256
#define F28_SHAPE_TOL         0.10f      /* a ray hit this close to a copied shape: covered */

struct LvlShape28 {
    int   kind;                          /* 1 sphere, 2 box, 3 capsule, 5 convex */
    float M[12];                         /* shape -> scene (or world), row-major rotation, then position */
    float d[3];                          /* box half sizes / sphere radius / capsule radius, height */
    int   nv, v0;                        /* convex: points (already posed) at v0 in the pool */
    float lo[3], hi[3];                  /* bounds */
};

typedef struct {
    void*  scene; DWORD checkAt, harvestAt;
    DWORD  nStatic; int nMeshAct, nHarvest;
    float* tri; int nTri;                /* scene-local metres, Z up */
    float  lo[2], hi[2];
    LmGrid grid;
    float  ph[2]; int phN, phOk;         /* the mesh actors' 5 m grid phase */
    float  regOff[2], regCost, regDist; int reg;   /* fitted to rays */
    LvlShape28* shp; int nShp; float* shpV; int nShpV;   /* v70: static non-mesh shapes, scene-local */
    float  cardOff[2]; DWORD cardHarv; int cardState, cardHow;  /* fitted collision offset for this harvest */
    float  cardRef[2];                                   /* v88b: where a "no" was decided (it holds within 4 m) */
    int    harvN, harvSeq;                               /* v89d: harvest number; its set's seq when read */
    bool   matchesPreload;                              /* this harvest shares static triangles with the world export */
    bool   recheckGround;                               /* read this scene after its next completed fetch */
} LevelScene28;
#define LVL_KEEP 32
#define LVL_PRELOAD 33
#define LVL_MISSION_START 34
#define LVL_MISSION_COUNT 11
#define LVL_MISSION_END (LVL_MISSION_START + LVL_MISSION_COUNT)
static LevelScene28 g_lvl[LVL_MISSION_END];
struct LevelPreloadHeader28 {
    DWORD magic, triangles;
    unsigned __int64 bakeKey;
    DWORD bakeTriangles, extraBakes;
};
struct LevelPreloadBake28 {
    unsigned __int64 key;
    DWORD triangles, reserved;
};
static_assert(sizeof(LevelPreloadHeader28) == 24, "level preload file header");
static_assert(sizeof(LevelPreloadBake28) == 16, "level preload bake entry");
static LevelPreloadBake28 g_levelPreloadBakes28[16];
static int g_levelPreloadNBakes28 = 0;
static bool g_levelPreloadVerified28[LVL_KEEP];

static bool HasLevelPreloadBake28(unsigned __int64 key, int triangles) {
    for (int i = 0; i < g_levelPreloadNBakes28; i++) {
        const LevelPreloadBake28& bake = g_levelPreloadBakes28[i];
        if (bake.triangles == (DWORD)triangles && (!key || bake.key == key)) return true;
    }
    return false;
}

struct LevelPreloadAnchor28 {
    float edge;
    const float* tri;
};
static LevelPreloadAnchor28 g_levelPreloadAnchors28[LVL_MAX_TRIS];
static int g_levelPreloadNAnchors28;

static float LevelAnchorEdge28(const float* tri) {
    float longest = 0;
    for (int i = 0; i < 3; i++) {
        const float* a = tri + 3 * i;
        const float* b = tri + 3 * ((i + 1) % 3);
        const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
        longest = fmaxf(longest, x * x + y * y + z * z);
    }
    return sqrtf(longest);
}

static int CompareLevelPreloadAnchors28(const void* a, const void* b) {
    const float x = ((const LevelPreloadAnchor28*)a)->edge;
    const float y = ((const LevelPreloadAnchor28*)b)->edge;
    return (x > y) - (x < y);
}

static void IndexLevelPreload28(const LevelScene28& level) {
    for (int i = 0; i < level.nTri; i++) {
        const float* tri = level.tri + 9 * i;
        const float edge = LevelAnchorEdge28(tri);
        if (edge >= 1.0f) g_levelPreloadAnchors28[g_levelPreloadNAnchors28++] = {edge, tri};
    }
    qsort(g_levelPreloadAnchors28, g_levelPreloadNAnchors28, sizeof(LevelPreloadAnchor28), CompareLevelPreloadAnchors28);
}

static int FirstLevelPreloadAnchor28(float edge) {
    int lo = 0, hi = g_levelPreloadNAnchors28;
    while (lo < hi) {
        const int mid = lo + (hi - lo) / 2;
        if (g_levelPreloadAnchors28[mid].edge < edge) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* The level scene can be translated relative to the export. Require exact triangle
 * shapes spread across it at a single translation. The burst still checks live rays
 * before using any exported collision near the shot. */
static bool MatchLevelPreload28(const LevelScene28& live) {
    const float eps = 0.002f;
    struct Vote {
        float x, y, lo[2], hi[2];
        int count, last;
    } votes[128];
    if (!g_levelPreloadNAnchors28) return false;
    int nVotes = 0;
    const int samples = min(live.nTri, 192);
    for (int i = 0; i < samples; i++) {
        const float* a = live.tri + 9 * (i * live.nTri / samples);
        const float edge = LevelAnchorEdge28(a);
        if (!(edge >= 1.0f)) continue;
        const int first = FirstLevelPreloadAnchor28(edge - eps);
        const int last = FirstLevelPreloadAnchor28(edge + eps);
        if (last - first > 48) continue;   /* repeated tile sizes make poor anchors */
        for (int j = first; j < last; j++) for (int r = 0; r < 3; r++) {
            const float* b = g_levelPreloadAnchors28[j].tri;
            const float x = b[3 * r] - a[0], y = b[3 * r + 1] - a[1];
            bool equal = true;
            for (int k = 0; k < 3 && equal; k++) {
                const float* p = a + 3 * k;
                const float* q = b + 3 * ((r + k) % 3);
                equal = fabsf(p[0] + x - q[0]) < eps && fabsf(p[1] + y - q[1]) < eps &&
                        fabsf(p[2] - q[2]) < eps;
            }
            if (!equal) continue;
            int v = 0;
            while (v < nVotes && (fabsf(votes[v].x - x) > eps || fabsf(votes[v].y - y) > eps)) v++;
            if (v == nVotes) {
                if (nVotes == _countof(votes)) continue;
                votes[nVotes++] = {x, y, {a[0], a[1]}, {a[0], a[1]}, 0, -1};
            }
            Vote& vote = votes[v];
            if (vote.last == i) continue;
            vote.last = i;
            vote.count++;
            for (int d = 0; d < 2; d++) {
                vote.lo[d] = fminf(vote.lo[d], a[d]);
                vote.hi[d] = fmaxf(vote.hi[d], a[d]);
            }
        }
    }
    int best = 0, next = 0;
    for (int i = 0; i < nVotes; i++) {
        const Vote& vote = votes[i];
        if (vote.hi[0] - vote.lo[0] < 12.0f || vote.hi[1] - vote.lo[1] < 12.0f) continue;
        if (vote.count > best) { next = best; best = vote.count; }
        else next = max(next, vote.count);
    }
    return best >= 8 && best - next >= 3;
}

/* Use the current blast's bake to select a world-space mission export.
 * Do not remember a mission across bursts, since the game can switch maps. */
struct MissionPreloadHeader28 {
    DWORD magic, triangles, bakes, mission;
};
static_assert(sizeof(MissionPreloadHeader28) == 16, "mission preload header");
static LevelPreloadBake28 g_missionBakes28[LVL_MISSION_COUNT][16];
static int g_missionBakeCount28[LVL_MISSION_COUNT];

static int MissionPreloadForBake28(unsigned __int64 key, int triangles) {
    int selected = -1;
    for (int i = 0; i < LVL_MISSION_COUNT; i++) {
        for (int j = 0; j < g_missionBakeCount28[i]; j++) {
            const LevelPreloadBake28& bake = g_missionBakes28[i][j];
            if (bake.triangles != (DWORD)triangles) continue;
            if (!key) return LVL_MISSION_START + i;  /* Only asks whether to hash this bake. */
            if (key != bake.key) continue;
            if (selected >= 0 && selected != LVL_MISSION_START + i) return -1;
            selected = LVL_MISSION_START + i;
        }
    }
    return selected;
}

static bool BuildPreloadGrid28(LevelScene28& level, float* vertices, DWORD count, float cell, int maxRefs) {
    float lo[2] = {1e6f, 1e6f}, hi[2] = {-1e6f, -1e6f};
    for (DWORD i = 0; i < count * 3; i++) {
        const float* point = vertices + 3 * i;
        if (!(fabsf(point[0]) <= 2048 && fabsf(point[1]) <= 2048 && fabsf(point[2]) <= 2048)) return false;
        for (int k = 0; k < 2; k++) {
            lo[k] = fminf(lo[k], point[k]); hi[k] = fmaxf(hi[k], point[k]);
        }
    }
    if (!LmGridBuild(&level.grid, vertices, (int)count, lo[0] - 1, lo[1] - 1, hi[0] + 1, hi[1] + 1, cell, maxRefs))
        return false;
    level.tri = vertices;
    level.nTri = (int)count;
    return true;
}

static void LoadMissionPreloads28(char path[MAX_PATH], char* filename) {
    const char pattern[] = "PhysXMissionCollision\\mission%02d.bin";
    const size_t room = MAX_PATH - (filename - path);
    if (room < sizeof(pattern)) return;
    const DWORD maxMissionTriangles = 1200000;
    DWORD remainingTriangles = 3500000;  /* Bound memory in the 32-bit game. */
    int remainingRefs = 12000000;
    for (int i = 0; i < LVL_MISSION_COUNT; i++) {
        sprintf(filename, pattern, i + 1);
        FILE* file = fopen(path, "rb");
        if (!file) continue;
        MissionPreloadHeader28 header = {};
        LevelPreloadBake28 bakes[16] = {};
        bool valid = fread(&header, sizeof(header), 1, file) == 1 &&
            header.magic == 0x314d5850 && header.mission == (DWORD)i + 1 &&
            header.triangles > 0 && header.triangles <= min(maxMissionTriangles, remainingTriangles) &&
            header.bakes > 0 && header.bakes <= _countof(bakes);
        if (valid) valid = fread(bakes, sizeof(bakes[0]), header.bakes, file) == header.bakes;
        for (DWORD j = 0; valid && j < header.bakes; j++)
            valid = bakes[j].key && bakes[j].triangles && bakes[j].triangles < 200000 && !bakes[j].reserved;
        float* vertices = valid ? (float*)malloc((size_t)header.triangles * 36) : NULL;
        valid = vertices && fread(vertices, 36, header.triangles, file) == header.triangles &&
                fgetc(file) == EOF && !ferror(file);
        fclose(file);

        LevelScene28& level = g_lvl[LVL_MISSION_START + i];
        if (!valid || !BuildPreloadGrid28(level, vertices, header.triangles, 3.0f, remainingRefs)) {
            free(vertices);
            ShimLog("mission preload: mission%02d file rejected", i + 1);
            continue;
        }
        remainingTriangles -= header.triangles;
        remainingRefs -= level.grid.start[level.grid.w * level.grid.h];
        memcpy(g_missionBakes28[i], bakes, header.bakes * sizeof(bakes[0]));
        g_missionBakeCount28[i] = header.bakes;
        ShimLog("mission preload: mission%02d loaded %d world triangles for %lu game bakes",
                i + 1, level.nTri, header.bakes);
    }
}

static void LoadLevelPreload28() {
    static bool read = false;
    if (read || g_cfgStyle != 2 || !g_cfgCardFill) return;
    read = true;
    char path[MAX_PATH];
    const DWORD len = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (!len || len >= MAX_PATH) return;
    char* base = strrchr(path, '\\');
    const char name[] = "PhysXLevelCollision.bin";
    if (!base || base - path + sizeof(name) >= MAX_PATH) return;
    LoadMissionPreloads28(path, base + 1);
    memcpy(base + 1, name, sizeof(name));
    FILE* file = fopen(path, "rb");
    if (!file) return;
    LevelPreloadHeader28 header = {};
    LevelPreloadBake28 bakes[_countof(g_levelPreloadBakes28)] = {};
    const bool valid = fread(&header, sizeof(header), 1, file) == 1 &&
        ((header.magic == 0x314c5850 && !header.extraBakes) || header.magic == 0x324c5850) &&
        header.triangles && header.triangles <= LVL_MAX_TRIS && header.extraBakes < _countof(bakes);
    float* vertices = valid ? (float*)malloc((size_t)header.triangles * 36) : NULL;
    bakes[0] = {header.bakeKey, header.bakeTriangles, 0};
    bool complete = vertices && fread(vertices, 36, header.triangles, file) == header.triangles &&
        fread(bakes + 1, sizeof(bakes[0]), header.extraBakes, file) == header.extraBakes &&
        fgetc(file) == EOF && !ferror(file);
    fclose(file);
    for (DWORD i = 0; complete && i <= header.extraBakes; i++)
        complete = bakes[i].key && bakes[i].triangles && bakes[i].triangles < 200000 && !bakes[i].reserved;
    LevelScene28& scene = g_lvl[LVL_PRELOAD];
    if (!complete || !BuildPreloadGrid28(scene, vertices, header.triangles, 2.0f, 12000000)) {
        free(vertices);
        ShimLog("level preload: invalid static collision export");
        return;
    }
    IndexLevelPreload28(scene);
    g_levelPreloadNBakes28 = (int)header.extraBakes + 1;
    memcpy(g_levelPreloadBakes28, bakes, g_levelPreloadNBakes28 * sizeof(bakes[0]));
    ShimLog("level preload: read %d world-space static triangles for %d game bakes", scene.nTri, g_levelPreloadNBakes28);
}
static float g_lvlKeepOff[2];
static float  g_lvlP0[2];                /* the world's 5 m grid phase: first fit + mean of the rest */
static double g_lvlPd[2];
static int    g_lvlPn = 0, g_nReg = 0;
static int    g_lvlHarvN = 0;            /* v89d: harvests so far */

static void LvlFree(int si) {
    if (si < 0 || si >= 32) return;
    g_levelPreloadVerified28[si] = false;
    free(g_lvl[si].tri); LmGridFree(&g_lvl[si].grid);
    free(g_lvl[si].shp); free(g_lvl[si].shpV);
    memset(&g_lvl[si], 0, sizeof(g_lvl[si]));
}
/* v70: a shape's bounds from its pose (and its posed points, for a convex). */
static void LvlShapeBounds(LvlShape28* s, const float* pool) {
    const float* R = s->M; const float* t = s->M + 9;
    for (int i = 0; i < 3; i++) {
        float e;
        if (s->kind == 2) e = fabsf(R[i * 3]) * s->d[0] + fabsf(R[i * 3 + 1]) * s->d[1] + fabsf(R[i * 3 + 2]) * s->d[2];
        else if (s->kind == 3) e = fabsf(R[i * 3 + 1]) * 0.5f * s->d[1] + s->d[0];   /* along the shape's Y */
        else e = s->d[0];
        s->lo[i] = t[i] - e; s->hi[i] = t[i] + e;
    }
    if (s->kind == 5 && s->nv > 0) {
        for (int i = 0; i < 3; i++) { s->lo[i] = 1e30f; s->hi[i] = -1e30f; }
        for (int k = 0; k < s->nv; k++) for (int i = 0; i < 3; i++) {
            const float v = pool[(s->v0 + k) * 3 + i];
            if (v < s->lo[i]) s->lo[i] = v; if (v > s->hi[i]) s->hi[i] = v;
        }
    }
}
/* v70: is world point p on (or within tol of) shape s? A convex is judged by its bounds. */
static int LvlShapeHas(const LvlShape28* s, const float p[3], float tol) {
    for (int i = 0; i < 3; i++) if (p[i] < s->lo[i] - tol || p[i] > s->hi[i] + tol) return 0;
    if (s->kind == 5) return 1;
    const float q[3] = { p[0] - s->M[9], p[1] - s->M[10], p[2] - s->M[11] };
    float l[3];
    for (int j = 0; j < 3; j++) l[j] = s->M[j] * q[0] + s->M[3 + j] * q[1] + s->M[6 + j] * q[2];   /* R^T q */
    if (s->kind == 2) return fabsf(l[0]) <= s->d[0] + tol && fabsf(l[1]) <= s->d[1] + tol && fabsf(l[2]) <= s->d[2] + tol;
    if (s->kind == 3) {
        const float hh = 0.5f * s->d[1];
        l[1] = l[1] > hh ? l[1] - hh : l[1] < -hh ? l[1] + hh : 0.0f;
    }
    return l[0] * l[0] + l[1] * l[1] + l[2] * l[2] <= (s->d[0] + tol) * (s->d[0] + tol);
}
/* Read a non-mesh shape without changing either PhysX scene. Convex vertices
 * are transformed to the source scene's coordinate space here, once. */
static bool ReadLvlShape28(void* x, const float m[12], LvlShape28* s, float** pool, int* used, int* capacity) {
    const int kind = Vt233(x, RVA233_BOX_VT) ? 2 : Vt233(x, RVA233_SPHERE_VT) ? 1
                   : Vt233(x, RVA233_CAPSULE_VT) ? 3 : Vt233(x, RVA233_CONVEX_VT) ? 5 : 0;
    if (!kind || ((PFN233_U1)VT28(x, 6))(x, NULL, 0x7 | 0x10 | 0x1000)) return false;
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    if (kind == 2) ((PFN233_Out)VT28(x, 34))(x, NULL, s->d);
    else if (kind == 1) s->d[0] = ((PFN233_F0)VT28(x, 34))(x, NULL);
    else if (kind == 3) {
        s->d[0] = ((PFN233_F0)VT28(x, 35))(x, NULL);
        s->d[1] = ((PFN233_F0)VT28(x, 37))(x, NULL);
    }
    if (kind != 5 && !(s->d[0] > 0.0f && s->d[0] < 500.0f)) return false;
    if (kind == 2 && !(s->d[1] > 0.0f && s->d[1] < 500.0f && s->d[2] > 0.0f && s->d[2] < 500.0f)) return false;
    if (kind == 3 && !(s->d[1] >= 0.0f && s->d[1] < 500.0f)) return false;

    float lp[12]; ((PFN233_Out)VT28(x, 10))(x, NULL, lp);
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++)
            s->M[r * 3 + c] = m[r * 3] * lp[c] + m[r * 3 + 1] * lp[3 + c] + m[r * 3 + 2] * lp[6 + c];
        s->M[9 + r] = m[r * 3] * lp[9] + m[r * 3 + 1] * lp[10] + m[r * 3 + 2] * lp[11] + m[9 + r];
    }
    if (kind == 5) {
        void* mesh = ((PFN233_P0)VT28(x, 34))(x, NULL);
        if (!Vt233(mesh, RVA233_CVXMESH_VT)) return false;
        const DWORD nv = ((PFN233_U2)VT28(mesh, 2))(mesh, NULL, 0, 1);
        const DWORD stride = ((PFN233_U2)VT28(mesh, 5))(mesh, NULL, 0, 1);
        const DWORD format = ((PFN233_U2)VT28(mesh, 3))(mesh, NULL, 0, 1);
        const BYTE* vertices = (const BYTE*)((PFN233_P2)VT28(mesh, 4))(mesh, NULL, 0, 1);
        if (!vertices || nv < 4 || nv > LVL_MAX_CVX_PTS || format != 1 || stride < 12) return false;
        const int needed = *used + (int)nv;
        if (needed > *capacity) {
            const int cap = *capacity ? *capacity * 2 + (int)nv : 4096;
            float* grown = (float*)realloc(*pool, (size_t)cap * 12);
            if (!grown) return false;
            *pool = grown; *capacity = cap;
        }
        const float* M = s->M;
        s->nv = (int)nv; s->v0 = *used;
        for (DWORD q = 0; q < nv; q++) {
            const float* v = (const float*)(vertices + q * stride);
            float* out = *pool + (*used + q) * 3;
            for (int r = 0; r < 3; r++)
                out[r] = M[r * 3] * v[0] + M[r * 3 + 1] * v[1] + M[r * 3 + 2] * v[2] + M[9 + r];
        }
        *used = needed;
    }
    LvlShapeBounds(s, *pool);
    return true;
}

/* The actors in the debris fluid's own scene have already been mirrored by
 * GRAW into world coordinates. They need no chunk-scene registration offset. */
static void CaptureCardShapes28(Burst28* f, void* owner) {
    if (!owner || !Vt233(owner, RVA233_SCENE_VT)) return;
    for (int i = 0; i < g_sceneCount; i++)
        if (g_scenes[i] == owner && g_sceneFly[i]) return;

    LvlShape28* shapes = (LvlShape28*)malloc(LVL_MAX_SHAPES * sizeof(LvlShape28));
    if (!shapes) return;
    float* points = NULL;
    int used = 0, capacity = 0, count = 0;
    int shapeCounts[6] = {};
    __try {
        const DWORD na = ((PFN233_U0)VT28(owner, 27))(owner, NULL);
        void** actors = ((PFN233_PP)VT28(owner, 28))(owner, NULL);
        for (DWORD i = 0; actors && na <= 20000 && i < na && count < LVL_MAX_SHAPES; i++) {
            void* a = actors[i];
            if (!Vt233(a, RVA233_ACTOR_VT) || ((PFN233_B0)VT28(a, 26))(a, NULL)
                || ((PFN233_U1)VT28(a, 25))(a, NULL, 0x1 | 0x2)) continue;
            float m[12]; ((PFN233_Out)VT28(a, 9))(a, NULL, m);
            const DWORD ns = ((PFN233_U0)VT28(a, 19))(a, NULL);
            void** sh = ((PFN233_PP)VT28(a, 20))(a, NULL);
            for (DWORD j = 0; sh && j < ns && j < 16 && count < LVL_MAX_SHAPES; j++) {
                const int start = used;
                LvlShape28* shape = &shapes[count];
                if (!ReadLvlShape28(sh[j], m, shape, &points, &used, &capacity)) continue;
                const float dx = fmaxf(0.0f, fmaxf(shape->lo[0] - f->o28x, f->o28x - shape->hi[0]));
                const float dy = fmaxf(0.0f, fmaxf(shape->lo[1] - f->o28y, f->o28y - shape->hi[1]));
                if (dx * dx + dy * dy > F28_MESH_R * F28_MESH_R
                    || shape->hi[2] < f->rayBot28 || shape->lo[2] > f->mTop28 + 1.0f) {
                    used = start;
                    continue;
                }
                shapeCounts[shape->kind]++;
                count++;
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { count = 0; }
    if (!count) { free(shapes); free(points); return; }
    f->mShp28 = shapes; f->mShpV28 = points; f->mNShp28 = count;
    memcpy(f->mShpCount28, shapeCounts, sizeof(shapeCounts));
}

static void LvlWorldPhase(float P[2]) {
    for (int c = 0; c < 2; c++) P[c] = LmMod5(g_lvlP0[c] + (float)(g_lvlPd[c] / (g_lvlPn ? g_lvlPn : 1)));
}

/* Right after a game scene's fetch (it is idle): copy its static triangle meshes (scene-
 * local), and again when its static actor count changes (checked every 2 s). */
static void LvlHarvest(int si, void* scene) {
    if (!g_cfgMesh || si < 0 || si >= 32 || g_chunkUnits != 0) return;
    LoadLevelPreload28();
    LevelScene28* L = &g_lvl[si];
    const DWORD now = GetTickCount();
    if (L->scene != scene) { LvlFree(si); L->scene = scene; }
    // Only this scene's completed fetch can safely read its changed shapes.
    // Coalesce requests, including when the new geometry has the same actor count.
    const bool recheck = L->recheckGround;
    if (!recheck && L->checkAt && now - L->checkAt < 2000) return;
    L->recheckGround = false;
    L->checkAt = now;
    const int set = SetOf(si);
    const int seq = set != NOSET ? g_os[set].seq : 0;
    DWORD na = 0, nStatic = 0; void** acts = NULL; int want = 0;
    __try {
        if (!Vt233(scene, RVA233_SCENE_VT)) return;
        na = ((PFN233_U0)VT28(scene, 27))(scene, NULL);
        acts = ((PFN233_PP)VT28(scene, 28))(scene, NULL);
        if (!acts || na > 20000) return;
        for (DWORD i = 0; i < na; i++) {
            void* a = acts[i];
            if (!Vt233(a, RVA233_ACTOR_VT)) return;
            if (((PFN233_B0)VT28(a, 26))(a, NULL)) continue;                      /* dynamic */
            nStatic++;
            DWORD ns = ((PFN233_U0)VT28(a, 19))(a, NULL);
            void** sh = ((PFN233_PP)VT28(a, 20))(a, NULL);
            for (DWORD k = 0; k < ns && k < 16 && sh; k++) {
                if (!Vt233(sh[k], RVA233_TRIMESH_VT)) continue;
                void* mm = ((PFN233_P0)VT28(sh[k], 34))(sh[k], NULL);
                if (Vt233(mm, RVA233_TRIMESHMESH_VT)) want += (int)((PFN233_U2)VT28(mm, 2))(mm, NULL, 0, 0);
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!recheck && nStatic == L->nStatic && L->harvSeq == seq && (L->tri || !want)) return;   /* unchanged */
    L->matchesPreload = false;
    g_levelPreloadVerified28[si] = false;
    L->nStatic = nStatic;
    if (want <= 0) {
        if (recheck) LvlFree(si);  // the disputed scene has unloaded its triangles
        return;
    }
    if (want > LVL_MAX_TRIS) want = LVL_MAX_TRIS;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    float* tri = (float*)malloc((size_t)want * 36);
    if (!tri) return;
    LvlShape28* shp = (LvlShape28*)malloc(LVL_MAX_SHAPES * sizeof(LvlShape28));   /* v70 */
    int nShp = 0, nShpV = 0, capV = 0, shpSkip = 0, nKind[6] = { 0 };
    float* shpV = NULL;
    float phx[256], phy[256]; int nph = 0, n = 0, nAct = 0, skipped = 0;
    __try {
        for (DWORD i = 0; i < na; i++) {
            void* a = acts[i];
            if (((PFN233_B0)VT28(a, 26))(a, NULL)) continue;
            if (((PFN233_U1)VT28(a, 25))(a, NULL, 0x1 | 0x2)) continue;           /* collision / response off */
            float m[12]; ((PFN233_Out)VT28(a, 9))(a, NULL, m);                   /* getGlobalPose */
            DWORD ns = ((PFN233_U0)VT28(a, 19))(a, NULL);
            void** sh = ((PFN233_PP)VT28(a, 20))(a, NULL);
            for (DWORD k = 0; k < ns && k < 16 && sh; k++) {
                void* x = sh[k];
                if (!Vt233(x, RVA233_TRIMESH_VT)) {
                    if (!shp || nShp >= LVL_MAX_SHAPES) { shpSkip++; continue; }
                    LvlShape28* shape = &shp[nShp];
                    if (!ReadLvlShape28(x, m, shape, &shpV, &nShpV, &capV)) { shpSkip++; continue; }
                    nKind[shape->kind]++; nShp++;
                    continue;
                }
                if (((PFN233_U1)VT28(x, 6))(x, NULL, 0x7 | 0x10 | 0x1000)) { skipped++; continue; }   /* trigger / no collision */
                void* mm = ((PFN233_P0)VT28(x, 34))(x, NULL);
                if (!Vt233(mm, RVA233_TRIMESHMESH_VT)) continue;
                const DWORD nv = ((PFN233_U2)VT28(mm, 2))(mm, NULL, 0, 1), nt = ((PFN233_U2)VT28(mm, 2))(mm, NULL, 0, 0);
                const DWORD vf = ((PFN233_U2)VT28(mm, 3))(mm, NULL, 0, 1), tf = ((PFN233_U2)VT28(mm, 3))(mm, NULL, 0, 0);
                const DWORD vs = ((PFN233_U2)VT28(mm, 5))(mm, NULL, 0, 1), ts = ((PFN233_U2)VT28(mm, 5))(mm, NULL, 0, 0);
                const BYTE* v = (const BYTE*)((PFN233_P2)VT28(mm, 4))(mm, NULL, 0, 1);
                const BYTE* t = (const BYTE*)((PFN233_P2)VT28(mm, 4))(mm, NULL, 0, 0);
                if (!v || !t || vf != 1 || vs < 12 || (tf != 4 && tf != 3) || ts < (tf == 4 ? 12u : 6u)) { skipped++; continue; }
                float lp[12]; ((PFN233_Out)VT28(x, 10))(x, NULL, lp);           /* getLocalPose */
                float M[12];                                                      /* actor pose * shape pose, row-major */
                for (int r = 0; r < 3; r++) {
                    for (int c = 0; c < 3; c++) M[r * 3 + c] = m[r * 3] * lp[c] + m[r * 3 + 1] * lp[3 + c] + m[r * 3 + 2] * lp[6 + c];
                    M[9 + r] = m[r * 3] * lp[9] + m[r * 3 + 1] * lp[10] + m[r * 3 + 2] * lp[11] + m[9 + r];
                }
                if (nph < 256) { phx[nph] = M[9]; phy[nph] = M[10]; nph++; }
                nAct++;
                for (DWORD q = 0; q < nt && n < want; q++) {
                    DWORD id[3];
                    if (tf == 4) memcpy(id, t + q * ts, 12);
                    else { const WORD* w = (const WORD*)(t + q * ts); id[0] = w[0]; id[1] = w[1]; id[2] = w[2]; }
                    if (id[0] >= nv || id[1] >= nv || id[2] >= nv) continue;
                    float* o = tri + n * 9;
                    for (int c = 0; c < 3; c++) {
                        const float* p = (const float*)(v + id[c] * vs);
                        o[c * 3]     = M[0] * p[0] + M[1] * p[1] + M[2] * p[2] + M[9];
                        o[c * 3 + 1] = M[3] * p[0] + M[4] * p[1] + M[5] * p[2] + M[10];
                        o[c * 3 + 2] = M[6] * p[0] + M[7] * p[1] + M[8] * p[2] + M[11];
                    }
                    n++;
                }
            }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { free(tri); free(shp); free(shpV); ShimLog("level mesh: scene[%d]: exception reading its triangles", si); return; }
    free(L->tri); LmGridFree(&L->grid); L->tri = NULL; L->nTri = 0;
    free(L->shp); free(L->shpV); L->shp = NULL; L->shpV = NULL; L->nShp = L->nShpV = 0;
    if (!n) { free(tri); free(shp); free(shpV); return; }
    L->shp = shp; L->nShp = shp ? nShp : 0; L->shpV = shpV; L->nShpV = nShpV;         /* v70 */
    float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
    for (int i = 0; i < n * 3; i++) for (int c = 0; c < 2; c++) {
        if (tri[i * 3 + c] < lo[c]) lo[c] = tri[i * 3 + c]; if (tri[i * 3 + c] > hi[c]) hi[c] = tri[i * 3 + c];
    }
    if (!LmGridBuild(&L->grid, tri, n, lo[0] - 0.01f, lo[1] - 0.01f, hi[0] + 0.01f, hi[1] + 0.01f, LVL_BUCKET)) { free(tri); return; }
    L->tri = tri; L->nTri = n; L->nMeshAct = nAct; L->harvestAt = now; L->nHarvest++;
    L->harvN = ++g_lvlHarvN; L->harvSeq = seq;
    L->cardState = 0;   // A forced refresh may share a clock tick with its predecessor.
    L->matchesPreload = MatchLevelPreload28(*L);
    memcpy(L->lo, lo, 8); memcpy(L->hi, hi, 8);
    const int cx = LmPhase(phx, nph, 0.03f, &L->ph[0]), cy = LmPhase(phy, nph, 0.03f, &L->ph[1]);
    L->phN = cx < cy ? cx : cy;
    L->phOk = L->phN >= 4 && L->phN * 10 >= nph * 4;
    QueryPerformanceCounter(&t1);
    ShimLog("level mesh: scene[%d] 0x%08X: %d static triangle meshes, %d triangles (%d shapes skipped), "
            "%d other static shapes (%d box, %d sphere, %d capsule, %d convex; %d skipped) read in %.1f ms; "
            "local (%.1f, %.1f)-(%.1f, %.1f); 5 m tile grid phase (%.3f, %.3f) shared by %d of %d%s",
            si, (DWORD)scene, nAct, n, skipped, L->nShp, nKind[2], nKind[1], nKind[3], nKind[5], shpSkip,
            (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart,
            lo[0], lo[1], hi[0], hi[1], L->ph[0], L->ph[1], L->phN, nph, L->phOk ? "" : " -- NO clear grid");
}

/* This scene's offset (world = local + offset), if it is pinned. *how: 1 = its set's
 * estimate snapped onto the 5 m grid, 2 = its own fit snapped onto the grid, 3 = its own fit. */
static int LvlOffset(int si, float off[2], int* how) {
    const LevelScene28* L = &g_lvl[si];
    if (!L->tri || g_chunkUnits != 0) return 0;
    const float* so = SceneOffset(si);
    if (g_lvlPn && L->phOk && (L->reg || so)) {
        float P[2]; LvlWorldPhase(P);
        const float* base = L->reg ? L->regOff : so;
        for (int c = 0; c < 2; c++) off[c] = base[c] + LmWrap5(P[c] - L->ph[c] - base[c]);
        *how = L->reg ? 2 : 1;
        return 1;
    }
    if (L->reg) { off[0] = L->regOff[0]; off[1] = L->regOff[1]; *how = 3; return 1; }
    return 0;
}
static const char* LvlHow(int how) {
    return how == 1 ? "its set's estimate on the 5 m tile grid" : how == 2 ? "fitted to rays, on the 5 m tile grid"
         : how == 3 ? "fitted to rays" : how == 4 ? "fitted to the game's ground rays for the card's holes"
         : how == 5 ? "kept from an earlier blast, checked against the game's ground rays"
         : how == 6 ? "aligned using GRAW's mirrored shapes and checked against ground rays"
         : how == 7 ? "preloaded level collision verified against live ground"
         : how == 8 ? "preloaded mission collision verified against live ground" : "?";
}
/* The scene whose triangles cover (wx, wy), preferring a fitted offset, then the newest. */
/* v71: triangles of a scene within r (horizontally, by their bounds) of local (lx, ly). */
static int LvlNear(const LevelScene28* L, float lx, float ly, float r) {
    int i0, j0, i1, j1, n = 0;
    if (!LmGridRange(&L->grid, lx - r, ly - r, lx + r, ly + r, &i0, &j0, &i1, &j1)) return 0;
    for (int bj = j0; bj <= j1; bj++) for (int bi = i0; bi <= i1; bi++) {
        const int b = bj * L->grid.w + bi;
        for (int q = L->grid.start[b]; q < L->grid.start[b + 1]; q++) {
            const float* a = L->tri + L->grid.idx[q] * 9;
            const float cx = (a[0] + a[3] + a[6]) / 3.0f - lx, cy = (a[1] + a[4] + a[7]) / 3.0f - ly;
            if (cx * cx + cy * cy <= r * r) n++;                   /* (a triangle in two buckets counts twice: fine) */
        }
    }
    return n;
}
/* The scene to take level triangles from: v71 -- the one with the most triangles within
 * 8 m of the blast (v69/v70 took the best-fitted / newest scene whose bounds contain the
 * spot; on 2026-12-04 that picked a scene with 41 triangles there, and the burst fell
 * back to the coarse ray map); a fitted offset wins only between near-equal counts. */
static int LvlPick(float wx, float wy, float off[2], int* how) {
    int best = -1, bestRank = 0, bestN = 0;
    for (int si = 0; si < g_sceneCount && si < 32; si++) {
        float o[2]; int h;
        if (!LvlOffset(si, o, &h)) continue;
        const LevelScene28* L = &g_lvl[si];
        const float lx = wx - o[0], ly = wy - o[1];
        if (lx < L->lo[0] + 3.0f || lx > L->hi[0] - 3.0f || ly < L->lo[1] + 3.0f || ly > L->hi[1] - 3.0f) continue;
        const int rank = h == 2 ? 3 : h == 3 ? 2 : 1;
        const int nn = LvlNear(L, lx, ly, 8.0f);
        if (nn < 8) continue;                                       /* nothing of this spot in it */
        const int better = best < 0 || nn > bestN * 1.15f
            || (nn * 1.15f >= bestN && (rank > bestRank || (rank == bestRank && L->harvestAt > g_lvl[best].harvestAt)));
        if (better) { best = si; bestRank = rank; bestN = nn; off[0] = o[0]; off[1] = o[1]; *how = h; }
    }
    return best;
}

/* v71: the game's own PPU bake. graw.exe gives NxCookFluidHardwareTriangles a triangle
 * soup in WORLD metres, Z-up (2026-12-04 v70b dumps: ~300 triangles a blast -- the road
 * and kerbs as big strips, cars as their boxes / plates / fins, posts), right before
 * handing the cooked result to the fluid's scene via its vtable slot 77; that is exactly
 * what the card's fluid collided with. Hook_CookFluidHw keeps a copy; Hook_Scene77 files
 * it under that scene; a burst of a fluid in that scene uses it (MeshBegin28). A few
 * pieces come in a Y-up frame ((x, -z, y): an awning at 3.8 m came as z = 369): those
 * are turned back when that puts them near the blast. */
struct Bake28 {
    void* scene;
    float* tri;
    int n;
    DWORD at;
    int id;
    bool hasOrigin;
    float origin[3];
    unsigned __int64 terrainKey;
};
#define BAKE28_MAX 16
static Bake28   g_bake28[BAKE28_MAX];
static float*   g_bakePend28 = NULL; static int g_bakePendN28 = 0, g_bakePendId28 = 0;
static SRWLOCK  g_bakeLock28 = SRWLOCK_INIT;
static void BakeKeep28(const float* v, int n, int id) {         /* from the cooking hook */
    float* c = NULL;
    if (n) {
        c = (float*)malloc((size_t)n * 36);
        if (!c) return;
        __try { memcpy(c, v, (size_t)n * 36); } __except(EXCEPTION_EXECUTE_HANDLER) { free(c); return; }
    }
    AcquireSRWLockExclusive(&g_bakeLock28);
    free(g_bakePend28); g_bakePend28 = c; g_bakePendN28 = n; g_bakePendId28 = id;
    ReleaseSRWLockExclusive(&g_bakeLock28);
}
static void BakeFile28(void* scene) {                            /* from the slot-77 hook */
    AcquireSRWLockExclusive(&g_bakeLock28);
    if (g_bakePendId28) {
        int k = -1;
        for (int i = 0; i < BAKE28_MAX && k < 0; i++) if (g_bake28[i].scene == scene) k = i;
        for (int i = 0; i < BAKE28_MAX && k < 0; i++) if (!g_bake28[i].scene) k = i;
        if (k < 0) { k = 0; for (int i = 1; i < BAKE28_MAX; i++) if (g_bake28[i].at < g_bake28[k].at) k = i; }
        free(g_bake28[k].tri);
        g_bake28[k].scene = scene; g_bake28[k].tri = g_bakePend28; g_bake28[k].n = g_bakePendN28;
        g_bake28[k].at = GetTickCount(); g_bake28[k].id = g_bakePendId28;
        g_bake28[k].hasOrigin = false;
        g_bake28[k].terrainKey = 0;
        g_bakePend28 = NULL; g_bakePendN28 = 0; g_bakePendId28 = 0;
    }
    ReleaseSRWLockExclusive(&g_bakeLock28);
}

static bool CardBakeIsEmpty28(void* scene) {
    if (!scene) return false;
    bool empty = false;
    AcquireSRWLockShared(&g_bakeLock28);
    for (const Bake28& bake : g_bake28)
        if (bake.scene == scene) { empty = bake.n == 0; break; }
    ReleaseSRWLockShared(&g_bakeLock28);
    return empty;
}

static void BakeForget28(void* scene) {
    AcquireSRWLockExclusive(&g_bakeLock28);
    for (Bake28& bake : g_bake28) {
        if (bake.scene != scene) continue;
        free(bake.tri);
        bake = {};
        break;
    }
    ReleaseSRWLockExclusive(&g_bakeLock28);
}

typedef struct { float d; int i; } MeshKey28;
static int MeshKeyCmp(const void* a, const void* b) {
    const float x = ((const MeshKey28*)a)->d, y = ((const MeshKey28*)b)->d; return x < y ? -1 : x > y;
}
static int WalkwayFace28(const float* tri) {
    const float ymin = fminf(tri[1], fminf(tri[4], tri[7]));
    const float ymax = fmaxf(tri[1], fmaxf(tri[4], tri[7]));
    if (ymin < kWalkwayFaceMinY28 - kWalkwayTolerance28
        || ymax > kWalkwayFaceMaxY28 + kWalkwayTolerance28
        || ymax <= kWalkwayOpenY28) return -1;
    for (int face = 0; face < 2; face++) {
        const float x = kWalkwayFaceX28[face];
        if (fabsf(tri[0] - x) < kWalkwayTolerance28 && fabsf(tri[3] - x) < kWalkwayTolerance28
            && fabsf(tri[6] - x) < kWalkwayTolerance28) return face;
    }
    return -1;
}
static bool HasWalkwayFaces28(const float* tri, int n) {
    unsigned faces = 0;
    for (int i = 0; i < n && faces != 3; i++) {
        const float* v = tri + i * 9;
        const int face = WalkwayFace28(v);
        if (face < 0) continue;
        const float zmin = fminf(v[2], fminf(v[5], v[8]));
        const float zmax = fmaxf(v[2], fmaxf(v[5], v[8]));
        const float ymin = fminf(v[1], fminf(v[4], v[7]));
        const float ymax = fmaxf(v[1], fmaxf(v[4], v[7]));
        if (zmin < 0.05f && zmax > 3.5f && ymax - ymin > 1.5f && ymin < -258.0f && ymax > -258.0f)
            faces |= 1u << face;
    }
    return faces == 3;
}

/* Keep the portion behind the arcade frontage. Cutting along Y leaves a clear
 * passage at every height and avoids adding a horizontal shelf above the floor. */
static int ClipWalkwayFace28(const float* tri, float kept[4][3]) {
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const float* a = tri + i * 3;
        const float* b = tri + ((i + 1) % 3) * 3;
        const bool inA = a[1] <= kWalkwayOpenY28, inB = b[1] <= kWalkwayOpenY28;
        if (inA) memcpy(kept[n++], a, 12);
        if (inA == inB || a[1] == kWalkwayOpenY28 || b[1] == kWalkwayOpenY28) continue;
        const float t = (kWalkwayOpenY28 - a[1]) / (b[1] - a[1]);
        kept[n][0] = a[0] + (b[0] - a[0]) * t;
        kept[n][1] = kWalkwayOpenY28;
        kept[n++][2] = a[2] + (b[2] - a[2]) * t;
    }
    return n >= 3 ? n - 2 : 0;
}
static int RemoveWalkwayCollision28(float* tri, int n, int capacity, int* changed) {
    for (int i = 0; i < n; ) {
        float* v = tri + i * 9;
        if (WalkwayFace28(v) < 0) { i++; continue; }
        float poly[4][3];
        const int kept = ClipWalkwayFace28(v, poly);
        if (n - 1 + kept > capacity) { i++; continue; }
        memmove(v + kept * 9, v + 9, (size_t)(n - i - 1) * 36);
        for (int t = 0; t < kept; t++) {
            memcpy(v + t * 9, poly[0], 12);
            memcpy(v + t * 9 + 3, poly[t + 1], 12);
            memcpy(v + t * 9 + 6, poly[t + 2], 12);
        }
        n += kept - 1;
        i += kept;
        (*changed)++;
    }
    return n;
}

/* Burst setup: the triangles near the blast (world), bucketed and merged into convex
 * polygons, nearest first. 1 = this burst's ground is the level triangles. */
/* ── v86: level ground in the holes of the card's bake ─────────────────
 * Card mode (v82) collides with the bake only. Where the game baked no ground (the road
 * by the Guardrail 9 kerb: 14-30 of 445 downward rays met the bake within 14 m), the
 * flecks fell to the safety plane and only their drawn height was corrected (v83-v85).
 * Now the level's own ground triangles fill those holes:
 *  - Registration. The chunk set's seed can be 7 m from where its level triangles belong,
 *    and the bake's vertical faces match repeated pieces (guardrails) at the wrong copy
 *    (2026-12-04 recording + PhysXBake-1..7), so each scene is fitted afresh to the game's
 *    own ground rays (349 cells, once per scene content) over +-9 m (LmRegisterWide), and
 *    used only if it is pinned (0.3 m off loses rays) and unique (no other minimum as good).
 *  - Only ground (normal up) is added, only where the bake has nothing within 0.5 m above
 *    or below; where the bake has ground at the same height (2 cm) the bake is kept; where
 *    it has ground at another height the level part is dropped. Large mixed triangles are
 *    split (to 0.75 m) so the hole is filled up to the bake's edge.
 *  - Seams: before any splitting, the level corners within 2 cm of the bake's ground are
 *    put exactly on it and corners at the same spot are welded to one height, so nothing a
 *    sliding fleck could catch on is left at the border, and splitting opens no cracks
 *    (snapping after splitting did: a split corner on a neighbour's edge, offline 3x the steps).
 *  - The level's cars / posts are not copied: the bake and the mirrored shapes stay the card's. */
#define F28_FILL_WIN     0.50f    /* bake surfaces this far above / below a fill point count */
#define F28_FILL_ON      0.02f    /* ...this close: the same ground (the bake's is kept)     */
#define F28_FILL_SPLIT   0.75f    /* mixed triangles are split down to edges this long       */
#define F28_FILL_DEPTH   5
#define F28_FILL_NZ      0.5f     /* ground: normal z at least this                          */
#define F28_FILL_HALFW   9.0f     /* registration window around the set's seed (m)           */
#define F28_FILL_MIN_INL 40       /* rays on the triangles (1 cm) for a fit to count         */
#define F28_FILL_MARGIN  6        /* ...and this many more than 0.3 m off / any other minimum */
#define F28_FILL_MIN_HOLE 3       /* bake-less cells before a fill is tried                  */

/* Where the bake has a surface along a vertical through p (world), within F28_FILL_WIN:
 * 0 = none (a hole), 1 = within F28_FILL_ON of p (*zb = its height), 2 = another height. */
static int FillPoint28(const LmGrid* sg, const float* soup, const float p[3], float* zb) {
    const float p0[3] = { p[0], p[1], p[2] + F28_FILL_WIN }, p1[3] = { p[0], p[1], p[2] - F28_FILL_WIN };
    float t;
    if (LmRaySeg(sg, soup, p0, p1, 0.0f, &t) < 0) return 0;
    const float z = p0[2] + (p1[2] - p0[2]) * t;
    if (zb) *zb = z;
    return fabsf(z - p[2]) <= F28_FILL_ON ? 1 : 2;
}
/* The parts of level triangle a (world) in the bake's holes, appended to out[*n] (cap).
 * Returns 1 if all of it is hole (then it was appended whole). */
static int FillTri28(const LmGrid* sg, const float* soup, const float* a, int depth, float* out, int cap, int* n,
                     int* conf, int* on) {
    {   /* no bake triangle anywhere near it: all hole, no rays needed */
        float x0 = a[0], x1 = a[0], y0 = a[1], y1 = a[1];
        for (int k = 1; k < 3; k++) {
            if (a[k * 3] < x0) x0 = a[k * 3]; if (a[k * 3] > x1) x1 = a[k * 3];
            if (a[k * 3 + 1] < y0) y0 = a[k * 3 + 1]; if (a[k * 3 + 1] > y1) y1 = a[k * 3 + 1];
        }
        int i0, j0, i1, j1, any = 0;
        if (LmGridRange(sg, x0, y0, x1, y1, &i0, &j0, &i1, &j1))
            for (int j = j0; j <= j1 && !any; j++) for (int i = i0; i <= i1 && !any; i++) any = sg->start[j * sg->w + i + 1] > sg->start[j * sg->w + i];
        else any = 1;                                       /* outside the bake's grid: test it the slow way */
        if (!any) { if (*n < cap) { memcpy(out + (*n) * 9, a, 36); (*n)++; } return 1; }
    }
    float c[3];
    for (int k = 0; k < 3; k++) c[k] = (a[k] + a[3 + k] + a[6 + k]) / 3.0f;
    int h = 0, o = 0, x = 0;
    for (int q = 0; q < 7; q++) {                            /* centre, corners and edge middles, 10% in */
        float p[3];
        for (int k = 0; k < 3; k++) {
            const float v = q == 0 ? c[k] : q <= 3 ? a[(q - 1) * 3 + k] : 0.5f * (a[(q - 4) * 3 + k] + a[((q - 3) % 3) * 3 + k]);
            p[k] = v + (c[k] - v) * 0.1f;
        }
        const int r = FillPoint28(sg, soup, p, NULL);
        if (r == 0) h++; else if (r == 1) o++; else x++;
    }
    float L = 0.0f;
    for (int k = 0; k < 3; k++) {
        const float* u = a + k * 3, *v = a + ((k + 1) % 3) * 3;
        const float d = (u[0] - v[0]) * (u[0] - v[0]) + (u[1] - v[1]) * (u[1] - v[1]) + (u[2] - v[2]) * (u[2] - v[2]);
        if (d > L) L = d;
    }
    if (sqrtf(L) <= F28_FILL_SPLIT || depth >= F28_FILL_DEPTH) {
        if (x || !h) { if (x) (*conf)++; else (*on)++; return 0; }
        if (*n < cap) { memcpy(out + (*n) * 9, a, 36); (*n)++; }
        return o == 0;
    }
    if (!h && depth >= 2) { if (x) (*conf)++; else (*on)++; return 0; }   /* no hole seen (big ones are looked at in 16 parts first) */
    float m[9], ch[4][9];
    for (int k = 0; k < 3; k++) {
        m[k] = 0.5f * (a[k] + a[3 + k]); m[3 + k] = 0.5f * (a[3 + k] + a[6 + k]); m[6 + k] = 0.5f * (a[6 + k] + a[k]);
    }
    for (int k = 0; k < 3; k++) {
        ch[0][k] = a[k];       ch[0][3 + k] = m[k];     ch[0][6 + k] = m[6 + k];
        ch[1][k] = m[k];       ch[1][3 + k] = a[3 + k]; ch[1][6 + k] = m[3 + k];
        ch[2][k] = m[6 + k];   ch[2][3 + k] = m[3 + k]; ch[2][6 + k] = a[6 + k];
        ch[3][k] = m[k];       ch[3][3 + k] = m[3 + k]; ch[3][6 + k] = m[6 + k];
    }
    const int n0 = *n, c0 = *conf, o0 = *on;
    int all = 1;
    for (int i = 0; i < 4; i++) all &= FillTri28(sg, soup, ch[i], depth + 1, out, cap, n, conf, on);
    if (all && *n - n0 == 4) {                               /* all hole: the original, whole */
        *n = n0; *conf = c0; *on = o0;
        memcpy(out + (*n) * 9, a, 36); (*n)++;
        return 1;
    }
    return 0;
}
static int FillKeyCmp28(const void* a, const void* b) {
    const long long* x = (const long long*)a, *y = (const long long*)b;
    return x[0] < y[0] ? -1 : x[0] > y[0] ? 1 : 0;
}
/* Seams, before any splitting (so every split edge stays shared and no crack opens at a
 * T-junction): the level triangles' corners within 2 cm of the bake's ground take its
 * height, then corners at one spot (2 mm) within 1.5 cm of each other take one height --
 * the bake's if one of them is on it, else the highest. cand: nc level ground triangles. */
static void FillPrep28(Burst28* f, const LmGrid* sg, const float* soup, float* cand, int nc) {
    const int nv = nc * 3;
    unsigned char* onBake = (unsigned char*)calloc(nv + 1, 1);
    long long* key = (long long*)malloc((size_t)nv * 2 * sizeof(long long) + 16);
    if (!onBake || !key) { free(onBake); free(key); return; }
    for (int i = 0; i < nv; i++) {
        float* v = cand + i * 3;
        const float p0[3] = { v[0], v[1], v[2] + F28_FILL_ON }, p1[3] = { v[0], v[1], v[2] - F28_FILL_ON };
        float tt;
        if (LmRaySeg(sg, soup, p0, p1, 0.0f, &tt) < 0) continue;
        const float z = p0[2] + (p1[2] - p0[2]) * tt;
        onBake[i] = 1;
        if (z != v[2]) { v[2] = z; f->mFillSnap28++; }
    }
    for (int i = 0; i < nv; i++) {
        const float* v = cand + i * 3;
        const long long qx = (long long)floorf(v[0] * 500.0f + 0.5f), qy = (long long)floorf(v[1] * 500.0f + 0.5f);
        key[i * 2] = ((qx + (1LL << 30)) << 32) | (unsigned)(qy + (1LL << 30)); key[i * 2 + 1] = i;
    }
    qsort(key, nv, 2 * sizeof(long long), FillKeyCmp28);
    for (int a = 0; a < nv;) {
        int b = a;
        while (b < nv && key[b * 2] == key[a * 2]) b++;
        for (int i = a; i < b && b - a > 1; i++) {
            const int vi = (int)key[i * 2 + 1];
            if (onBake[vi]) continue;
            float* v = cand + vi * 3;
            float best = v[2]; int bake = 0;
            for (int j = a; j < b; j++) {
                const int vj = (int)key[j * 2 + 1];
                const float z = cand[vj * 3 + 2];
                if (fabsf(z - v[2]) > 0.015f) continue;
                if (onBake[vj]) { if (!bake || fabsf(z - v[2]) < fabsf(best - v[2])) best = z; bake = 1; }
                else if (!bake && z > best) best = z;
            }
            if (best != v[2]) { v[2] = best; f->mFillWeld28++; }
        }
        a = b;
    }
    free(key); free(onBake);
}
/* v88c: each scene slot's last offset that lined up (kept when the slot is read again or
 * holds a new set; checked against the new rays before it is used again). */
static struct { int ok; float off[2]; int seq; void* scene; } g_cardLast28[32];   /* v89e: + the set it was pinned for */
/* The newest scenes (up to 4) with level triangles that can reach this burst (cand), how many. */
/* v89d: a slot the game has put in a new set since it was read still holds the old blast's
 * triangles (the new set is read 25-45 ms after the burst starts): not a candidate. With
 * newer > 0, only scenes read after harvest number `newer`. */
static int CardFillCands28(const Burst28* f, int cand[4], int newer = 0) {
    int nc = 0;
    for (int pass = 0; pass < 4; pass++) {                    /* v88c: 4, newest first (was 2) */
        int best = -1;
        for (int si = 0; si < g_sceneCount && si < 32; si++) {
            const LevelScene28* L = &g_lvl[si];
            int dup = 0;
            for (int c = 0; c < nc; c++) dup |= cand[c] == si;
            if (!L->tri || L->recheckGround || dup || L->harvN <= newer) continue;
            const int k = SetOf(si);
            if (k != NOSET && g_os[k].seq != L->harvSeq) continue;   /* v89d: stale, its new set not read yet */
            const float* so = SceneOffset(si);
            const float cx = so ? so[0] : f->o28x, cy = so ? so[1] : f->o28y;
            const float lx = f->o28x - cx, ly = f->o28y - cy, m = F28_FILL_HALFW;
            if (lx < L->lo[0] - m || lx > L->hi[0] + m || ly < L->lo[1] - m || ly > L->hi[1] + m) continue;
            if (best < 0 || L->harvN > g_lvl[best].harvN) best = si;
        }
        if (best >= 0) cand[nc++] = best;
    }
    return nc;
}
/* v88c/v89b: rays on a scene's triangles at a known offset (1 cm), and the most at 0.3 m off. */
static int CardFillCheck28(const LevelScene28* L, const float* smp, int ns, float top, const float lo[2], int* best03) {
    int cov = 0;
    const int inl = LmRegInliers(L->tri, &L->grid, smp, ns, top, lo[0], lo[1], 0.01f, &cov);
    static const float dd[4][2] = { { 0.3f, 0 }, { -0.3f, 0 }, { 0, 0.3f }, { 0, -0.3f } };
    *best03 = 0;
    for (int d = 0; d < 4; d++) {
        const int i3 = LmRegInliers(L->tri, &L->grid, smp, ns, top, lo[0] + dd[d][0], lo[1] + dd[d][1], 0.01f, NULL);
        if (i3 > *best03) *best03 = i3;
    }
    return inl;
}
/* v89b: copy a scene that just lined up into g_lvl[LVL_KEEP] (its triangles, grid and shapes). */
static void* g_lvlKeepScene = NULL;
static void CardKeep28(int si, const float off[2]) {
    const LevelScene28* L = &g_lvl[si];
    LevelScene28* K = &g_lvl[LVL_KEEP];
    g_lvlKeepOff[0] = off[0]; g_lvlKeepOff[1] = off[1];
    if (K->tri && g_lvlKeepScene == L->scene && K->harvN == L->harvN) return;
    free(K->tri); LmGridFree(&K->grid); free(K->shp); free(K->shpV);
    memset(K, 0, sizeof(*K));
    const int cells = L->grid.w * L->grid.h;
    const int nIdx = L->grid.start ? L->grid.start[cells] : 0;
    K->tri = (float*)malloc((size_t)L->nTri * 36 + 4);
    K->grid = L->grid;
    K->grid.start = (int*)malloc((cells + 1) * sizeof(int));
    K->grid.idx = (int*)malloc((size_t)nIdx * sizeof(int) + 4);
    if (L->nShp) K->shp = (LvlShape28*)malloc(L->nShp * sizeof(LvlShape28));
    if (L->nShpV) K->shpV = (float*)malloc((size_t)L->nShpV * 12);
    if (!K->tri || !K->grid.start || !K->grid.idx || (L->nShp && !K->shp) || (L->nShpV && !K->shpV) || !L->grid.start) {
        free(K->tri); free(K->grid.start); free(K->grid.idx); free(K->shp); free(K->shpV);
        memset(K, 0, sizeof(*K));
        return;
    }
    memcpy(K->tri, L->tri, (size_t)L->nTri * 36); K->nTri = L->nTri;
    memcpy(K->grid.start, L->grid.start, (cells + 1) * sizeof(int));
    memcpy(K->grid.idx, L->grid.idx, (size_t)nIdx * sizeof(int));
    if (L->nShp) memcpy(K->shp, L->shp, L->nShp * sizeof(LvlShape28));
    if (L->nShpV) memcpy(K->shpV, L->shpV, (size_t)L->nShpV * 12);
    K->nShp = L->nShp; K->nShpV = L->nShpV;
    K->lo[0] = L->lo[0]; K->lo[1] = L->lo[1]; K->hi[0] = L->hi[0]; K->hi[1] = L->hi[1];
    K->harvestAt = L->harvestAt; K->nStatic = L->nStatic; K->harvN = L->harvN;
    g_lvlKeepScene = L->scene;
}

/* Rays go through the game and must run on its thread. The wide fit needs only a
 * snapshot of those samples and the level's triangles, so its worker never touches
 * a scene, a burst, or the game's ray query. */
enum { CARD_GROUND_H = 14, CARD_GROUND_W = 2 * CARD_GROUND_H + 1,
       CARD_GROUND_POINTS = CARD_GROUND_W * CARD_GROUND_W, CARD_MAX_SAMPLES = 1024 };
enum CardGroundStage28 { CardSampleNear, CardCheckOffsets, CardFitWide, CardSampleFar, CardSampleGrid, CardWaitScene, CardApply };

struct CardFitJob28 {
    volatile LONG refs, done;
    int scene, harvest, nTri, ns, ok;
    float* tri;
    LmGrid grid;
    float samples[CARD_MAX_SAMPLES * 3], top, cx, cy;
    LmFit fit;
    double ms;
};

struct BakeFloorCheck28 {
    float* source;
    MeshKey28* order;
    BYTE* drop;
    int n, count, next, removed, rays;
};

struct CardGroundWork28 {
    CardGroundStage28 stage;
    int cursor, ns, rays, gridRays, nc, candidate, pass, ticks;
    int candidates[4], harvests[4];
    int chosen, how, lastHarvest;
    int chosenHarvest, shapeHarvest;
    bool hasFarSamples, retried;
    float off[2];
    float samples[CARD_MAX_SAMPLES * 3];
    float heights[CARD_GROUND_POINTS];
    BYTE sampled[CARD_GROUND_POINTS];
    CardFitJob28* job;
    BakeFloorCheck28* bakeFloor;
    bool floorOnly;
    bool checkedFloor;
    bool retriedFloor;
    bool verifiedLiveFloor;
    double maxSliceMs;
};

static volatile LONG g_cardFitJobs28 = 0;
static LONGLONG g_cardGroundDeadline28 = 0;

static void CardFitRelease28(CardFitJob28* job) {
    if (job && InterlockedDecrement(&job->refs) == 0) free(job);
}

static void BakeFloorFree28(BakeFloorCheck28* check) {
    if (!check) return;
    free(check->source);
    free(check->order);
    free(check->drop);
    free(check);
}

static void CardGroundFree28(CardGroundWork28* work) {
    if (!work) return;
    CardFitRelease28(work->job);
    BakeFloorFree28(work->bakeFloor);
    free(work);
}

static DWORD WINAPI CardFitWorker28(void* arg) {
    CardFitJob28* job = (CardFitJob28*)arg;
    LARGE_INTEGER start, end, fq;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&start);
    job->ok = LmRegisterWide(job->tri, job->nTri, &job->grid, job->samples, job->ns,
                             job->top, job->cx, job->cy, F28_FILL_HALFW, &job->fit);
    QueryPerformanceCounter(&end);
    job->ms = (end.QuadPart - start.QuadPart) * 1000.0 / fq.QuadPart;
    InterlockedExchange(&job->done, 1);
    InterlockedDecrement(&g_cardFitJobs28);
    CardFitRelease28(job);
    return 0;
}

static CardFitJob28* CardQueueFit28(int si, const CardGroundWork28* w, float top, float cx, float cy) {
    const LevelScene28* L = &g_lvl[si];
    const int cells = L->grid.w * L->grid.h;
    if (!L->grid.start) return NULL;
    const size_t triBytes = (size_t)L->nTri * 36;
    const size_t startBytes = (cells + 1) * sizeof(int);
    const size_t idxBytes = (size_t)L->grid.start[cells] * sizeof(int);
    CardFitJob28* job = (CardFitJob28*)calloc(1, sizeof(*job) + triBytes + startBytes + idxBytes);
    if (!job) return NULL;
    job->refs = 2;
    job->scene = si; job->harvest = L->harvN; job->nTri = L->nTri;
    job->ns = w->ns; job->top = top; job->cx = cx; job->cy = cy;
    job->tri = (float*)(job + 1);
    job->grid = L->grid;
    job->grid.start = (int*)((BYTE*)job->tri + triBytes);
    job->grid.idx = (int*)((BYTE*)job->grid.start + startBytes);
    memcpy(job->tri, L->tri, triBytes);
    memcpy(job->grid.start, L->grid.start, startBytes);
    if (idxBytes) memcpy(job->grid.idx, L->grid.idx, idxBytes);
    memcpy(job->samples, w->samples, w->ns * 12);
    InterlockedIncrement(&g_cardFitJobs28);
    if (!QueueUserWorkItem(CardFitWorker28, job, WT_EXECUTELONGFUNCTION)) {
        InterlockedDecrement(&g_cardFitJobs28);
        free(job);
        return NULL;
    }
    return job;
}

static bool CardSceneCurrent28(int si, int harvest) {
    const LevelScene28* L = &g_lvl[si];
    const int set = SetOf(si);
    return L->tri && !L->recheckGround && L->harvN == harvest && (set == NOSET || L->harvSeq == g_os[set].seq);
}

/* The card's owner scene has stationary mirrors in world metres. The same
 * objects in a level scene can reveal its exact translation before any fit.
 * A box mirrored as a convex hull still has the same eight posed corners. */
#define F28_ALIGN_MAX_ANCHORS 64
#define F28_ALIGN_MAX_VOTES   192
#define F28_ALIGN_CORNER_TOL  0.004f
#define F28_ALIGN_OFFSET_TOL  0.003f

struct CardAnchor28 {
    float center[3], corners[8][3], span[3];
};

struct CardAnchorVote28 {
    unsigned __int64 anchors;
    float shift[3], sum[3], lo[2], hi[2];
    int count;
};

static bool CardAnchorCorners28(const LvlShape28& shape, const float* points, CardAnchor28* a) {
    if (shape.kind == 5 && shape.nv == 8 && points) {
        memcpy(a->corners, points + shape.v0 * 3, sizeof(a->corners));
    } else if (shape.kind == 2) {
        const float* M = shape.M;
        for (int v = 0; v < 8; v++) {
            const float x = (v & 1) ? shape.d[0] : -shape.d[0];
            const float y = (v & 2) ? shape.d[1] : -shape.d[1];
            const float z = (v & 4) ? shape.d[2] : -shape.d[2];
            for (int k = 0; k < 3; k++)
                a->corners[v][k] = M[k * 3] * x + M[k * 3 + 1] * y + M[k * 3 + 2] * z + M[9 + k];
        }
    } else return false;
    for (int k = 0; k < 3; k++) {
        if (!(shape.hi[k] - shape.lo[k] > 2.0f * F28_ALIGN_CORNER_TOL)) return false;
        a->span[k] = shape.hi[k] - shape.lo[k];
        float sum = 0.0f;
        for (int v = 0; v < 8; v++) sum += a->corners[v][k];
        a->center[k] = sum * 0.125f;
        for (int v = 0; v < 8; v++) a->corners[v][k] -= a->center[k];
    }
    return true;
}

static bool CardSameShift28(const float* a, const float* b, float tol) {
    return fabsf(a[0] - b[0]) <= tol && fabsf(a[1] - b[1]) <= tol && fabsf(a[2] - b[2]) <= tol;
}

static bool CardSameCorners28(const CardAnchor28& a, const CardAnchor28& b) {
    if (!CardSameShift28(a.span, b.span, 2.0f * F28_ALIGN_CORNER_TOL)) return false;
    unsigned used = 0;
    for (int i = 0; i < 8; i++) {
        int best = -1;
        float error = F28_ALIGN_CORNER_TOL * F28_ALIGN_CORNER_TOL;
        for (int j = 0; j < 8; j++) {
            const float dx = a.corners[i][0] - b.corners[j][0];
            const float dy = a.corners[i][1] - b.corners[j][1];
            const float dz = a.corners[i][2] - b.corners[j][2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 <= error) { best = j; error = d2; }
        }
        if (best < 0 || (used & (1u << best))) return false;
        used |= 1u << best;
    }
    return true;
}

static LONGLONG CardGroundNow28();
static float CardGroundRay28(Burst28* f, float dx, float dy);

static int CardMatchShapeOffset28(const Burst28* f, const LevelScene28& L, const CardAnchor28* anchors,
                                  int nAnchors, LONGLONG deadline, float off[2]) {
    CardAnchorVote28 votes[F28_ALIGN_MAX_VOTES] = {};
    int nVotes = 0;
    for (int i = 0; i < L.nShp; i++) {
        if ((i & 7) == 0 && CardGroundNow28() >= deadline) return 0;
        CardAnchor28 local;
        if (!CardAnchorCorners28(L.shp[i], L.shpV, &local)) continue;
        for (int a = 0; a < nAnchors; a++) {
            const CardAnchor28& world = anchors[a];
            const float shift[3] = {world.center[0] - local.center[0], world.center[1] - local.center[1],
                                    world.center[2] - local.center[2]};
            /* Level-scene rebases are horizontal. A matched shape on another
             * storey must not move the ground elsewhere. */
            if (fabsf(shift[2]) > F28_ALIGN_CORNER_TOL ||
                f->o28x - shift[0] < L.lo[0] || f->o28x - shift[0] > L.hi[0] ||
                f->o28y - shift[1] < L.lo[1] || f->o28y - shift[1] > L.hi[1] ||
                !CardSameCorners28(world, local)) continue;
            int v = 0;
            while (v < nVotes && !CardSameShift28(votes[v].shift, shift, F28_ALIGN_OFFSET_TOL)) v++;
            if (v == nVotes) {
                if (nVotes == F28_ALIGN_MAX_VOTES) return 0;
                nVotes++;
                memcpy(votes[v].shift, shift, 12);
                for (int k = 0; k < 2; k++) votes[v].lo[k] = votes[v].hi[k] = world.center[k];
            }
            CardAnchorVote28& vote = votes[v];
            const unsigned __int64 bit = 1ui64 << a;
            if (vote.anchors & bit) continue;
            vote.anchors |= bit;
            vote.count++;
            for (int k = 0; k < 2; k++) {
                vote.sum[k] += shift[k];
                vote.lo[k] = fminf(vote.lo[k], world.center[k]);
                vote.hi[k] = fmaxf(vote.hi[k], world.center[k]);
            }
        }
    }
    int best = -1;
    for (int i = 0; i < nVotes; i++)
        if (best < 0 || votes[i].count > votes[best].count) best = i;
    if (best < 0 || votes[best].count < 3) return 0;
    const CardAnchorVote28& fit = votes[best];
    const float dx = fit.hi[0] - fit.lo[0], dy = fit.hi[1] - fit.lo[1];
    if (dx * dx + dy * dy < 1.0f) return 0;
    for (int i = 0; i < nVotes; i++) {
        if (i != best && votes[i].count >= fit.count &&
            !CardSameShift28(votes[i].shift, fit.shift, 2.0f * F28_ALIGN_OFFSET_TOL)) return 0;
    }
    off[0] = fit.sum[0] / fit.count; off[1] = fit.sum[1] / fit.count;
    return fit.count;
}

static bool CardCheckShapeFloor28(Burst28* f, const LevelScene28& L, const float off[2],
                                  LONGLONG deadline, int* rays) {
    /* Check that those anchors belong to the ground actually loaded at the
     * impact. Keep the height-fit path for sparse or misleading matches. */
    static const float sample[][2] = {{0,0}, {2.5f,0}, {-2.5f,0}, {0,2.5f}, {0,-2.5f}, {1.6f,1.6f}};
    int agree = 0, disagree = 0;
    for (const auto& q : sample) {
        if (CardGroundNow28() >= deadline) break;
        const float x = f->o28x + q[0] - off[0], y = f->o28y + q[1] - off[1];
        const float a[3] = {x, y, f->mTop28}, b[3] = {x, y, f->rayBot28};
        float t;
        const int hit = LmRaySeg(&L.grid, L.tri, a, b, 0.0f, &t);
        if (hit < 0) continue;
        float n[3]; LmNormal(L.tri + hit * 9, n);
        if (n[2] < 0.5f) continue;
        const float z = CardGroundRay28(f, q[0], q[1]);
        (*rays)++;
        if (z < -1e29f) continue;
        const float level = a[2] + t * (b[2] - a[2]);
        if (fabsf(z - level) <= 0.025f) agree++;
        else if (++disagree == 2) return false;
        if (agree == 3) return true;
    }
    return false;
}

static int CardTryShapeOffset28(Burst28* f, const int* candidates, int nc, LONGLONG deadline, float off[2], int* rays) {
    if (!nc || f->mNShp28 < 3) return -1;
    CardAnchor28 anchors[F28_ALIGN_MAX_ANCHORS];
    int n = 0;
    for (int i = 0; i < f->mNShp28; i++) {
        if ((i & 7) == 0 && CardGroundNow28() >= deadline) return -1;
        CardAnchor28 a;
        if (!CardAnchorCorners28(f->mShp28[i], f->mShpV28, &a)) continue;
        bool repeated = false;
        for (int j = 0; j < n; j++)
            if (CardSameShift28(a.center, anchors[j].center, F28_ALIGN_OFFSET_TOL) &&
                CardSameCorners28(a, anchors[j])) { repeated = true; break; }
        if (repeated) continue;
        if (n == F28_ALIGN_MAX_ANCHORS) return -1;
        anchors[n++] = a;
    }
    if (n < 3) return -1;
    for (int c = 0; c < nc && CardGroundNow28() < deadline; c++) {
        const int si = candidates[c];
        const LevelScene28& L = g_lvl[si];
        if (!L.grid.start) continue;
        const int matches = CardMatchShapeOffset28(f, L, anchors, n, deadline, off);
        if (matches && CardCheckShapeFloor28(f, L, off, deadline, rays)) {
            ShimLog("  fluid[%d] burst %d: level shape alignment: scene[%d] at (%.5f, %.5f), %d independent mirrors",
                    f->fidx, f->bidx, si, off[0], off[1], matches);
            return si;
        }
    }
    return -1;
}

static void CardRememberOffset28(int si, const float off[2], int how) {
    if (si >= LVL_KEEP) return;
    LevelScene28* L = &g_lvl[si];
    L->cardState = 1; L->cardHarv = L->harvestAt; L->cardHow = how;
    L->cardOff[0] = off[0]; L->cardOff[1] = off[1];
    g_cardLast28[si] = {1, {off[0], off[1]}, L->harvSeq, L->scene};
    CardKeep28(si, off);
}

static bool CheckLevelPreload28(Burst28* f, bool hasBake) {
    if (f->authored28 || !g_levelPreloadNBakes28) return false;
    const bool matchingBake = f->mSoupTerrainKey28 && HasLevelPreloadBake28(f->mSoupTerrainKey28, f->mSoupAll28);
    bool matchingTriangles = false, sameLevel = false;
    for (int i = 0; i < g_sceneCount && i < LVL_KEEP; i++) {
        const LevelScene28& scene = g_lvl[i];
        if (!CardSceneCurrent28(i, scene.harvN)) continue;
        matchingTriangles |= hasBake && scene.matchesPreload;
        sameLevel |= g_levelPreloadVerified28[i];
    }
    if (!matchingBake && !matchingTriangles && !sameLevel) return false;
    const LevelScene28& level = g_lvl[LVL_PRELOAD];
    const float sample[][2] = {{0.5f,0}, {2,0}, {0,2}, {0,-2}, {4,2}, {4,-2}, {6,0},
                               {-2,3}, {3,5}, {3,-5}, {-3,-3}, {8,-3}, {8,3}};
    int agree = 0, disagree = 0;
    float lo = 1e6f, hi = -1e6f;
    for (const auto& q : sample) {
        const float a[3] = {f->o28x + q[0], f->o28y + q[1], f->mTop28};
        const float b[3] = {a[0], a[1], f->rayBot28};
        float t;
        const int hit = LmRaySeg(&level.grid, level.tri, a, b, 0, &t);
        if (hit < 0) continue;
        float normal[3]; LmNormal(level.tri + 9 * hit, normal);
        if (normal[2] < F28_FILL_NZ) continue;
        const float planned = a[2] + t * (b[2] - a[2]);
        const float live = CardGroundRay28(f, q[0], q[1]);
        if (live < -1e29f || fabsf(live - planned) > 0.025f) {
            if (++disagree > 2) return false;
            continue;
        }
        agree++;
        lo = fminf(lo, planned); hi = fmaxf(hi, planned);
    }
    if (agree < 6 || hi - lo < 0.035f) return false;
    if (matchingBake) {
        for (int i = 0; i < g_sceneCount && i < LVL_KEEP; i++)
            g_levelPreloadVerified28[i] = CardSceneCurrent28(i, g_lvl[i].harvN);
    }
    ShimLog("  fluid[%d] burst %d: level preload verified against live ground (%d samples, %d mismatches, %s)",
            f->fidx, f->bidx, agree, disagree,
            matchingBake ? "matching bake" : matchingTriangles ? "matching live level triangles" : "same loaded level");
    return true;
}

static void CardDeferGround28(Burst28* f, int shapeRays) {
    f->mGroundWork28 = (CardGroundWork28*)calloc(1, sizeof(CardGroundWork28));
    if (f->mGroundWork28) {
        f->mGroundWork28->chosen = -1;
        f->mGroundWork28->shapeHarvest = g_lvlHarvN;
        f->mGroundWork28->rays = shapeRays;
        ShimLog("  fluid[%d] burst %d: bake holes (%d of %d cells): level collision setup deferred",
                f->fidx, f->bidx, f->mFillHoles28, f->mFillCells28);
    }
}

enum CardFloorTest28 { FloorVerified28, FloorSparse28, FloorConflict28, FloorTimeout28 };
static bool CardCheckLiveLevelFloor28(Burst28* f, const LevelScene28& level, const float off[2], LONGLONG deadline,
                                     CardFloorTest28* failure = NULL);

static int CheckMissionPreload28(Burst28* f) {
    if (f->authored28 || f->mOpenWalkway28 || !g28CookTriangles || !f->mSoupTerrainKey28) return -1;
    const int si = MissionPreloadForBake28(f->mSoupTerrainKey28, f->mSoupAll28);
    if (si < 0) return -1;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const float world[2] = {};
    if (!CardCheckLiveLevelFloor28(f, g_lvl[si], world, CardGroundNow28() + frequency.QuadPart / 400))
        return -1;
    ShimLog("  fluid[%d] burst %d: mission%02d preload verified against live ground on the first setup",
            f->fidx, f->bidx, si - LVL_MISSION_START + 1);
    return si;
}

static int CardFillStart28(Burst28* f, const LmGrid* sg, const float* soup, float off[2], int* how) {
    int holes = 0;
    for (int i = 0; i < g_nCells28; i++) {
        const float x = f->o28x + g_cells28[i].dx, y = f->o28y + g_cells28[i].dy;
        const float p0[3] = { x, y, f->mTop28 }, p1[3] = { x, y, f->rayBot28 };
        float t;
        if (!sg || LmRaySeg(sg, soup, p0, p1, 0.0f, &t) < 0) holes++;
    }
    f->mFillHoles28 = holes; f->mFillCells28 = g_nCells28;
    if (f->authored28 && holes < F28_FILL_MIN_HOLE) return -1;
    const int mission = CheckMissionPreload28(f);
    if (mission >= 0) {
        off[0] = off[1] = 0.0f;
        *how = 8;
        return mission;
    }
    if (!f->mOpenWalkway28 && CheckLevelPreload28(f, sg != NULL)) {
        off[0] = off[1] = 0.0f;
        *how = 7;
        return LVL_PRELOAD;
    }
    int candidates[4];
    const int nc = CardFillCands28(f, candidates);
    for (int c = 0; c < nc; c++) {
        const int si = candidates[c];
        const LevelScene28& L = g_lvl[si];
        if (L.cardHarv == L.harvestAt && L.cardState == 1 && L.cardHow == 6) {
            off[0] = L.cardOff[0]; off[1] = L.cardOff[1]; *how = 6;
            return si;
        }
    }
    int shapeRays = 0;
    if (nc && f->mNShp28 >= 3) {
        LARGE_INTEGER freq; QueryPerformanceFrequency(&freq);
        const int matched = CardTryShapeOffset28(f, candidates, nc, CardGroundNow28() + freq.QuadPart / 800, off, &shapeRays);
        if (matched >= 0) {
            *how = 6;
            return matched;
        }
    }
    for (int c = 0; c < nc; c++) {
        const int si = candidates[c];
        const LevelScene28* L = &g_lvl[si];
        if (L->cardHarv == L->harvestAt && L->cardState == 1) {
            off[0] = L->cardOff[0]; off[1] = L->cardOff[1]; *how = 4;
            return si;
        }
    }
    CardDeferGround28(f, shapeRays);
    return -1;
}

static float CardGroundRay28(Burst28* f, float dx, float dy) {
    const float x = f->o28x + dx, y = f->o28y + dy;
    float p[3], normal[3];
    const unsigned __int64 saved = g_slotMask;
    g_slotMask = F28_GROUND_SLOT;
    const int hit = GrawRaySeg(x, y, f->mTop28, x, y, f->rayBot28, p, normal);
    g_slotMask = saved;
    return hit && normal[2] > 0.5f ? p[2] : -1e30f;
}

/* A fixed box can be the actual street collider. Intersect its exact oriented
 * faces using the same vertical segment as the game's ground ray. */
static float CardBoxFloor28(const LvlShape28& box, const float top[3], float bottom) {
    if (box.kind != 2 || top[0] < box.lo[0] || top[0] > box.hi[0] ||
        top[1] < box.lo[1] || top[1] > box.hi[1] || top[2] < box.lo[2] || bottom > box.hi[2]) return -1e30f;
    float enter = 0.0f, leave = top[2] - bottom, normalZ = 0.0f;
    for (int k = 0; k < 3; k++) {
        const float x = box.M[k] * (top[0] - box.M[9]) + box.M[k + 3] * (top[1] - box.M[10]) +
            box.M[k + 6] * (top[2] - box.M[11]);
        const float d = -box.M[k + 6];
        if (fabsf(d) < 1e-6f) {
            if (fabsf(x) > box.d[k]) return -1e30f;
            continue;
        }
        const float a = (-box.d[k] - x) / d, b = (box.d[k] - x) / d;
        if (fminf(a, b) > enter) {
            enter = fminf(a, b);
            normalZ = fabsf(d);
        }
        leave = fminf(leave, fmaxf(a, b));
        if (enter > leave) return -1e30f;
    }
    return normalZ > F28_FILL_NZ ? top[2] - enter : -1e30f;
}

/* Mirror alignment establishes the transform. Before replacing the bake floor,
 * check that the live scene also has the right surface across the blast area. */
static bool CardCheckLiveLevelFloor28(Burst28* f, const LevelScene28& level, const float off[2],
                                     LONGLONG deadline, CardFloorTest28* failure) {
    static const float sample[][2] = {
        {0,0}, {3,0}, {-3,0}, {0,3}, {0,-3},
        {8,0}, {-8,0}, {0,8}, {0,-8},
        {7,7}, {-7,-7}, {7,-7}, {-7,7},
        {12,0}, {-12,0}, {0,12}, {0,-12}
    };
    int nearAgree = 0, farAgree = 0, disagree = 0;
    /* v114b: a failed check used to say nothing (v114 test: 0 of 3 bursts on native ground).
     * Record every sample: '=' agree, 'x' both hit at different heights, 'L' only the level
     * triangles hit, 'G' only the game's ground ray hit, '.' neither; heights are relative to
     * the blast floor (L level / G game). The sample loop no longer stops at the 3rd
     * mismatch, so the line shows them all; the verdict is the same. */
    char codes[_countof(sample) + 1] = {0};
    char detail[256] = {0};
    int dl = 0;
    const float floorZ = f->rayBot28 + F28_MAP_DOWN;
    const char* why = NULL;
    for (int i = 0; i < _countof(sample); i++) {
        if (CardGroundNow28() >= deadline) { why = "ran out of time"; codes[i] = 0; break; }
        const float dx = sample[i][0], dy = sample[i][1];
        const float a[3] = {f->o28x + dx - off[0], f->o28y + dy - off[1], f->mTop28};
        const float b[3] = {a[0], a[1], f->rayBot28};
        float planned = -1e30f, t;
        const int hit = LmRaySeg(&level.grid, level.tri, a, b, 0, &t);
        if (hit >= 0) {
            float normal[3]; LmNormal(level.tri + 9 * hit, normal);
            // The game ray also hits the back of some roof triangles.
            if (fabsf(normal[2]) > F28_FILL_NZ) planned = a[2] + t * (b[2] - a[2]);
        }
        for (int j = 0; j < level.nShp; j++) planned = fmaxf(planned, CardBoxFloor28(level.shp[j], a, b[2]));
        const float live = CardGroundRay28(f, dx, dy);
        if (planned < -1e29f && live < -1e29f) { codes[i] = '.'; continue; }
        if (fabsf(planned - live) > 0.025f) {
            disagree++;
            codes[i] = planned < -1e29f ? 'G' : live < -1e29f ? 'L' : 'x';
            if (dl < (int)sizeof(detail) - 48)
                dl += _snprintf(detail + dl, sizeof(detail) - dl, " (%g,%g) L%s%.2f G%s%.2f",
                                dx, dy, planned < -1e29f ? "-" : "", planned < -1e29f ? 0.0f : planned - floorZ,
                                live < -1e29f ? "-" : "", live < -1e29f ? 0.0f : live - floorZ);
        } else {
            codes[i] = '=';
            if (i < 5) nearAgree++;
            else farAgree++;
        }
    }
    const bool timedOut = why != NULL;
    if (!why) why = disagree > 2 ? "over 2 mismatches" : nearAgree < 3 ? "under 3 near matches"
                  : farAgree < 5 ? "under 5 far matches" : NULL;
    if (why) {
        if (failure) *failure = disagree > 2 ? FloorConflict28 : timedOut ? FloorTimeout28 : FloorSparse28;
        ShimLog("  fluid[%d] burst %d: live level ground NOT verified (%s): %d near, %d far, %d mismatches; "
                "samples [%s] (centre, 3 m x4, 8 m x4, 7 m diagonals x4, 12 m x4); mismatches, m above the floor:%s",
                f->fidx, f->bidx, why, nearAgree, farAgree, disagree, codes, dl ? detail : " none");
        return false;
    }
    ShimLog("  fluid[%d] burst %d: live level ground verified (%d near, %d far, %d mismatches) [%s]",
            f->fidx, f->bidx, nearAgree, farAgree, disagree, codes);
    return true;
}

/* A repeated road section may win the mirror vote and the small check at
 * the impact, yet contradict the wider ground samples. Never use that
 * placement for hole filling or put it in either offset cache. Sparse but
 * consistent samples still allow the existing bake + level combination. */
static CardFloorTest28 CardTestPlacement28(Burst28* f, int si, const float off[2], LONGLONG deadline) {
    LevelScene28& L = g_lvl[si];
    CardFloorTest28 reason;
    if (CardCheckLiveLevelFloor28(f, L, off, deadline, &reason)) return FloorVerified28;
    if (reason != FloorConflict28) return reason;

    if (g_lvl[LVL_KEEP].harvN == L.harvN) g_lvlKeepScene = NULL;
    if (si < LVL_KEEP) {
        L.cardState = 0;
        g_cardLast28[si].ok = 0;
        if (!f->mRequestedGroundRead28) {
            f->mRequestedGroundRead28 = true;
            L.recheckGround = true;
        }
    }
    ShimLog("  fluid[%d] burst %d: rejected conflicting ground alignment scene[%d] at (%.3f, %.3f)%s",
            f->fidx, f->bidx, si, off[0], off[1], L.recheckGround ? ", reread on next completed fetch" : "");
    return FloorConflict28;
}

static void CardAddSample28(CardGroundWork28* w, const Burst28* f, float dx, float dy, float z) {
    if (z < -1e29f || w->ns >= CARD_MAX_SAMPLES) return;
    float* p = w->samples + w->ns++ * 3;
    p[0] = f->o28x + dx; p[1] = f->o28y + dy; p[2] = z;
}

static void CardCandidates28(Burst28* f, CardGroundWork28* w, int newer) {
    w->nc = CardFillCands28(f, w->candidates, newer);
    for (int c = 0; c < w->nc; c++) w->harvests[c] = g_lvl[w->candidates[c]].harvN;
    w->lastHarvest = g_lvlHarvN;
    w->candidate = w->pass = 0;
}

static void CardUseOffset28(CardGroundWork28* w, int si, const float off[2], int how = 4) {
    BakeFloorFree28(w->bakeFloor);
    w->bakeFloor = NULL;
    w->chosen = si; w->how = si == LVL_KEEP ? 5 : how;
    w->chosenHarvest = g_lvl[si].harvN;
    w->checkedFloor = w->retriedFloor = w->verifiedLiveFloor = false;
    w->off[0] = off[0]; w->off[1] = off[1];
    w->stage = CardApply;
}

static void CardCheckOffset28(Burst28* f, CardGroundWork28* w) {
    if (w->candidate < w->nc) {
        const int c = w->candidate++, si = w->candidates[c];
        if (!CardSceneCurrent28(si, w->harvests[c]) || !g_cardLast28[si].ok) return;
        const LevelScene28* L = &g_lvl[si];
        const float* off = g_cardLast28[si].off;
        int best03 = 0;
        const int inl = CardFillCheck28(L, w->samples, w->ns, f->mTop28, off, &best03);
        const bool sameSet = g_cardLast28[si].seq && g_cardLast28[si].seq == L->harvSeq && g_cardLast28[si].scene == L->scene;
        if (inl >= F28_FILL_MIN_INL && inl * 10 >= w->ns * 3 &&
            (inl - best03 >= max(F28_FILL_MARGIN, inl / 25) || sameSet))
            CardUseOffset28(w, si, off);
        return;
    }
    const LevelScene28* K = &g_lvl[LVL_KEEP];
    const float lx = f->o28x - g_lvlKeepOff[0], ly = f->o28y - g_lvlKeepOff[1];
    if (g_lvlKeepScene && K->tri && lx >= K->lo[0] && lx <= K->hi[0] && ly >= K->lo[1] && ly <= K->hi[1]) {
        const int inl = LmRegInliers(K->tri, &K->grid, w->samples, w->ns, f->mTop28,
                                     g_lvlKeepOff[0], g_lvlKeepOff[1], 0.01f, NULL);
        if (inl >= F28_FILL_MIN_INL && inl * 10 >= w->ns * 3) {
            CardUseOffset28(w, LVL_KEEP, g_lvlKeepOff);
            return;
        }
    }
    w->candidate = 0;
    w->stage = f->authored28 ? CardWaitScene : CardFitWide;
}

/* Returns false while waiting for a worker slot or for a result. */
static bool CardWideStep28(Burst28* f, CardGroundWork28* w) {
    if (w->candidate >= w->nc) {
        w->stage = f->mFillHoles28 >= F28_FILL_MIN_HOLE ? CardSampleGrid : CardWaitScene;
        w->cursor = 0;
        return true;
    }

    const int c = w->candidate, si = w->candidates[c];
    LevelScene28* L = &g_lvl[si];
    if (w->job) {
        CardFitJob28* job = w->job;
        if (!InterlockedCompareExchange(&job->done, 0, 0)) return false;
        w->job = NULL;
        if (CardSceneCurrent28(si, job->harvest)) {
            const LmFit& fit = job->fit;
            const int margin = w->hasFarSamples ? max(2 * F28_FILL_MARGIN, fit.inl / 50) : max(F28_FILL_MARGIN, fit.inl / 25);
            const bool good = job->ok && fit.inl >= F28_FILL_MIN_INL && fit.inl * 10 >= w->ns * 3;
            const bool pinned = fit.inl - fit.inl03 >= margin, unique = fit.inl - fit.rival >= margin;
            ShimLog("  fluid[%d] burst %d: ground fit on worker: scene[%d] near (%.2f, %.2f), %d/%d inliers, "
                    "0.3 m off %d, rival %d, %.1f ms -- %s",
                    f->fidx, f->bidx, si, job->cx, job->cy, fit.inl, w->ns, fit.inl03, fit.rival, job->ms,
                    good && pinned && unique ? "USED" : !good ? "too few matches" : !pinned ? "flat" : "ambiguous");
            if (good && pinned && unique) {
                const float off[2] = {fit.ox, fit.oy};
                CardUseOffset28(w, si, off);
            } else if (good && !pinned && !w->hasFarSamples) {
                w->stage = CardSampleFar; w->cursor = 0;
            } else {
                w->pass++;
            }
        } else {
            w->candidate++; w->pass = 0;
        }
        CardFitRelease28(job);
        return true;
    }

    if (!CardSceneCurrent28(si, w->harvests[c])) {
        w->candidate++; w->pass = 0;
        return true;
    }
    const float dx = f->o28x - L->cardRef[0], dy = f->o28y - L->cardRef[1];
    if (L->cardHarv == L->harvestAt && L->cardState == 2 && dx * dx + dy * dy < 16.0f) {
        w->candidate++; w->pass = 0;
        return true;
    }
    const float* seed = SceneOffset(si);
    const float sx = seed ? seed[0] - f->o28x : 0.0f, sy = seed ? seed[1] - f->o28y : 0.0f;
    if (w->pass >= 2 || (w->pass == 1 && sx * sx + sy * sy < 4.0f)) {
        L->cardState = 2; L->cardHarv = L->harvestAt;
        L->cardRef[0] = f->o28x; L->cardRef[1] = f->o28y;
        w->candidate++; w->pass = 0;
        return true;
    }
    if (InterlockedCompareExchange(&g_cardFitJobs28, 0, 0) >= 2) return false;
    w->job = CardQueueFit28(si, w, f->mTop28, f->o28x + (w->pass ? 0.0f : sx),
                           f->o28y + (w->pass ? 0.0f : sy));
    if (w->job) return false;
    w->candidate++; w->pass = 0;
    return true;
}

/* v89: GRAW's physics triangles have smooth ramps where stairs are drawn (the embassy
 * monument: 28 degrees, 4.0 -> 2.5 m; every game ray mask sees the same ramp, see AGENTS.md
 * v88c). On the owner's request card mode cuts such ramps into steps: a flat plane at 20-38
 * degrees with level ground at its top and its foot. Each ramp triangle is sliced along the
 * ramp's height lines; a slice becomes a level tread at its upper height (the ramp runs
 * through the steps' inner corners, under the drawn steps), and each height line gets a
 * riser facing downhill. Prisms then push treads down and risers back into the stair. */
/* 1 = level ground at height z under (x, y); 2 = nothing that says no: no ground there at all
 * (beyond the burst's 15 m of triangles), or another slope at that height that doesn't face
 * back (the next flight, round a corner); 0 = ground at another height, or a slope facing the
 * other way (a roof's ridge). Walls (normal z < 0.3) are ignored. (dx, dy): downhill. */
static int StairGround28(const float* tri, const float* nrm, int n, float x, float y, float z, float dx, float dy) {
    int bad = 0;
    for (int t = 0; t < n; t++) {
        const float* a = tri + t * 9, *nn = nrm + t * 3;
        if (nn[2] < 0.3f) continue;
        if ((x < a[0] && x < a[3] && x < a[6]) || (x > a[0] && x > a[3] && x > a[6])
            || (y < a[1] && y < a[4] && y < a[7]) || (y > a[1] && y > a[4] && y > a[7])) continue;
        const float d = (a[4] - a[7]) * (a[0] - a[6]) + (a[6] - a[3]) * (a[1] - a[7]);
        if (fabsf(d) < 1e-9f) continue;
        const float l1 = ((a[4] - a[7]) * (x - a[6]) + (a[6] - a[3]) * (y - a[7])) / d;
        const float l2 = ((a[7] - a[1]) * (x - a[6]) + (a[0] - a[6]) * (y - a[7])) / d;
        const float l3 = 1.0f - l1 - l2;
        if (l1 < -1e-4f || l2 < -1e-4f || l3 < -1e-4f) continue;
        const float hz = l1 * a[2] + l2 * a[5] + l3 * a[8];
        if (nn[2] >= 0.95f && fabsf(hz - z) < 0.15f) return 1;
        const float hh = sqrtf(nn[0] * nn[0] + nn[1] * nn[1]);
        if (nn[2] < 0.95f && fabsf(hz - z) < 0.3f && (nn[0] * dx + nn[1] * dy) / hh > -0.5f) continue;
        bad = 1;
    }
    return bad ? 0 : 2;
}
/* Keep the part of a convex polygon above (or below) height z. */
static int StairClip28(const float* in, int nin, float* out, float z, int above) {
    int no = 0;
    for (int i = 0; i < nin; i++) {
        const float* p = in + i * 3, *q = in + ((i + 1) % nin) * 3;
        const float sp = above ? p[2] - z : z - p[2], sq = above ? q[2] - z : z - q[2];
        if (sp >= 0.0f) { memcpy(out + no * 3, p, 12); no++; }
        if ((sp >= 0.0f) != (sq >= 0.0f)) {
            const float t = sp / (sp - sq);
            out[no * 3] = p[0] + (q[0] - p[0]) * t; out[no * 3 + 1] = p[1] + (q[1] - p[1]) * t; out[no * 3 + 2] = z;
            no++;
        }
    }
    return no;
}
static void StairPut28(float* tri, int* out, const float* a, const float* b, const float* c, const float want[3]) {
    float* o = tri + *out * 9;
    const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
    const float cn[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
    const float l2 = cn[0] * cn[0] + cn[1] * cn[1] + cn[2] * cn[2];
    if (l2 < 1e-10f) return;                                   /* sliver */
    const int flip = cn[0] * want[0] + cn[1] * want[1] + cn[2] * want[2] < 0.0f;
    memcpy(o, a, 12); memcpy(o + 3, flip ? c : b, 12); memcpy(o + 6, flip ? b : c, 12);
    (*out)++;
}
static int StairSteps28(Burst28* f, float* tri, int* pn, int cap, int* pnSoup) {
    if (!g_cfgStairs || g_cfgStyle != 2) return 0;
    LARGE_INTEGER q0, q1, qf; QueryPerformanceCounter(&q0); QueryPerformanceFrequency(&qf);
    const int n = *pn;
    unsigned char* st = (unsigned char*)calloc(n + 1, 1);       /* 1 ramp-steep, 2 in this group, 3 replaced, 4 seen */
    int* grp = (int*)malloc((n + 1) * sizeof(int));
    float* nrm = (float*)malloc((n + 1) * 12);
    if (!st || !grp || !nrm) { free(st); free(grp); free(nrm); return 0; }
    for (int t = 0; t < n; t++) {
        const float* a = tri + t * 9;
        LmNormal(a, nrm + t * 3);
        const float e1[3] = { a[3] - a[0], a[4] - a[1], a[5] - a[2] }, e2[3] = { a[6] - a[0], a[7] - a[1], a[8] - a[2] };
        const float cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
        const float area = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
        if (nrm[t * 3 + 2] >= 0.78f && nrm[t * 3 + 2] <= 0.94f && area > 0.01f) st[t] = 1;
    }
    int out = n, ramps = 0, treads = 0, risers = 0, refused = 0;
    for (int t0 = 0; t0 < n; t0++) {
        if (st[t0] != 1) continue;
        const float* n0 = nrm + t0 * 3;
        int ng = 0; grp[ng++] = t0; st[t0] = 2;
        for (int qi = 0; qi < ng; qi++) {                       /* coplanar triangles sharing a corner */
            const float* a = tri + grp[qi] * 9;
            for (int u = 0; u < n; u++) {
                if (st[u] != 1) continue;
                const float* b = tri + u * 9, *nu = nrm + u * 3;
                if (n0[0] * nu[0] + n0[1] * nu[1] + n0[2] * nu[2] < 0.999f) continue;
                if (fabsf(n0[0] * (b[0] - tri[t0 * 9]) + n0[1] * (b[1] - tri[t0 * 9 + 1]) + n0[2] * (b[2] - tri[t0 * 9 + 2])) > 0.03f) continue;
                int touch = 0;
                for (int i = 0; i < 3 && !touch; i++)
                    for (int j = 0; j < 3 && !touch; j++) {
                        const float dx = a[i * 3] - b[j * 3], dy = a[i * 3 + 1] - b[j * 3 + 1], dz = a[i * 3 + 2] - b[j * 3 + 2];
                        touch = dx * dx + dy * dy + dz * dz < 0.0004f;
                    }
                if (touch) { st[u] = 2; grp[ng++] = u; }
            }
        }
        float zt = -1e30f, zb = 1e30f, c[3] = { 0, 0, 0 };
        for (int g = 0; g < ng; g++)
            for (int i = 0; i < 3; i++) {
                const float* p = tri + grp[g] * 9 + i * 3;
                if (p[2] > zt) zt = p[2]; if (p[2] < zb) zb = p[2];
                c[0] += p[0]; c[1] += p[1]; c[2] += p[2];
            }
        c[0] /= ng * 3; c[1] /= ng * 3; c[2] /= ng * 3;
        const float h = sqrtf(n0[0] * n0[0] + n0[1] * n0[1]), dx = n0[0] / h, dy = n0[1] / h;   /* downhill */
        const float run = n0[2] / h, span = zt - zb;            /* horizontal metres per metre of height */
        const float sb = (c[2] - zb) * run + 0.3f, stp = (zt - c[2]) * run + 0.3f;
        const int okSpan = span >= 0.3f && span <= 4.0f;
        /* each end level ground or beyond the triangles we have, at least one level (a roof's
         * ridge meets another slope, its eave nothing) */
        const int gFoot = okSpan ? StairGround28(tri, nrm, n, c[0] + dx * sb, c[1] + dy * sb, zb, dx, dy) : 0;
        const int gTop = gFoot ? StairGround28(tri, nrm, n, c[0] - dx * stp, c[1] - dy * stp, zt, dx, dy) : 0;
        const int okFoot = gFoot != 0, okTop = gTop != 0 && (gFoot == 1 || gTop == 1);
        int N = (int)floorf(span / g_cfgStairRise + 0.5f); if (N < 1) N = 1;
        const float r = span / N;
        const int need = ng * N * 5 + ng * N * 2 + 8;
        if (!okSpan || !okFoot || !okTop || out + need > cap) {
            if (ng >= 2 && refused++ < 4)
                ShimLog("  fluid[%d] burst %d: stairs: slope (normal z %.2f, %d triangles, %.2f -> %.2f m) at (%.1f, %.1f) left as it is: %s",
                        f->fidx, f->bidx, n0[2], ng, zt, zb, c[0], c[1],
                        !okSpan ? "too low or too high for stairs" : !okFoot ? "no level ground at its foot"
                        : !okTop ? (gTop ? "no level ground at either end" : "no level ground at its top") : "no room for more triangles");
            for (int g = 0; g < ng; g++) st[grp[g]] = 4;
            continue;
        }
        const float up[3] = { 0, 0, 1 }, down[3] = { dx, dy, 0 };
        for (int g = 0; g < ng; g++) {
            const float* a = tri + grp[g] * 9;
            for (int k = 0; k < N; k++) {                      /* treads */
                const float hi = k ? zt - k * r : zt + 1.0f, lo = k < N - 1 ? zt - (k + 1) * r : zb - 1.0f;
                float A[8 * 3], B[8 * 3];
                const int na = StairClip28(a, 3, A, hi, 0);
                const int nb = na >= 3 ? StairClip28(A, na, B, lo, 1) : 0;
                if (nb < 3) continue;
                const float zk = zt - k * r;
                for (int i = 0; i < nb; i++) B[i * 3 + 2] = zk;
                const int before = out;
                for (int i = 1; i + 1 < nb; i++) StairPut28(tri, &out, B, B + i * 3, B + (i + 1) * 3, up);
                treads += out - before;
            }
            for (int k = 1; k <= N; k++) {                     /* risers: height line zc, up to the tread above */
                const float zc = k < N ? zt - k * r : zb;
                float P[6 * 3]; int np = 0;
                for (int i = 0; i < 3; i++) {
                    const float* p = a + i * 3, *q = a + ((i + 1) % 3) * 3;
                    if (fabsf(p[2] - zc) < 1e-4f) { memcpy(P + np * 3, p, 12); np++; }
                    else if ((p[2] - zc) * (q[2] - zc) < 0.0f && fabsf(q[2] - zc) >= 1e-4f) {
                        const float t = (zc - p[2]) / (q[2] - p[2]);
                        P[np * 3] = p[0] + (q[0] - p[0]) * t; P[np * 3 + 1] = p[1] + (q[1] - p[1]) * t; P[np * 3 + 2] = zc; np++;
                    }
                }
                int i0 = -1, i1 = -1; float best = 0.0001f;
                for (int i = 0; i < np; i++)
                    for (int j = i + 1; j < np; j++) {
                        const float ex = P[j * 3] - P[i * 3], ey = P[j * 3 + 1] - P[i * 3 + 1];
                        if (ex * ex + ey * ey > best) { best = ex * ex + ey * ey; i0 = i; i1 = j; }
                    }
                if (i0 < 0) continue;
                const float zu = zc + r;
                const float q0[3] = { P[i0 * 3], P[i0 * 3 + 1], zc }, q1[3] = { P[i1 * 3], P[i1 * 3 + 1], zc };
                const float q2[3] = { q1[0], q1[1], zu }, q3[3] = { q0[0], q0[1], zu };
                const int before = out;
                StairPut28(tri, &out, q0, q1, q2, down);
                StairPut28(tri, &out, q0, q2, q3, down);
                risers += out - before;
            }
            st[grp[g]] = 3;
        }
        ramps++;
        ShimLog("  fluid[%d] burst %d: stairs: ramp (normal z %.2f, %d triangles, %.2f -> %.2f m) at (%.1f, %.1f) cut into %d steps of %.2f m",
                f->fidx, f->bidx, n0[2], ng, zt, zb, c[0], c[1], N, r);
    }
    if (ramps) {
        int w = 0, soupGone = 0;
        for (int t = 0; t < out; t++) {
            if (t < n && st[t] == 3) { if (t < *pnSoup) soupGone++; continue; }
            if (w != t) memmove(tri + w * 9, tri + t * 9, 36);
            w++;
        }
        QueryPerformanceCounter(&q1);
        ShimLog("  fluid[%d] burst %d: stairs: %d ramp(s) stepped: %d triangles out, %d tread and %d riser triangles in (%.1f ms)",
                f->fidx, f->bidx, ramps, out - w, treads, risers, (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart);
        *pn = w; *pnSoup -= soupGone;
    }
    free(st); free(grp); free(nrm);
    return ramps;
}

/* v88c diagnostic: the level triangles make the embassy monument's stairs a 28 degree
 * ramp. Cast the game's rays with several slot masks along the nearest such slope, to see
 * whether any of them meets the visible steps. First 4 bursts with a slope only. */
#define F28_STAIR_PROBES 0        /* v88d: off -- every mask saw the same ramp (AGENTS.md v88c) */
static int g_stairProbes28 = 0;
static void StairProbe28(Burst28* f) {
    if (g_stairProbes28 >= F28_STAIR_PROBES || !f->mTri28) return;
    int best = -1; float bd = 64.0f, bn[3] = { 0, 0, 1 }, bc[3] = { 0, 0, 0 };
    for (int t = 0; t < f->mNTri28; t++) {
        const float* a = f->mTri28 + t * 9;
        float nn[3]; LmNormal(a, nn);
        if (nn[2] < 0.3f || nn[2] > 0.95f) continue;
        const float cx = (a[0] + a[3] + a[6]) / 3.0f, cy = (a[1] + a[4] + a[7]) / 3.0f, cz = (a[2] + a[5] + a[8]) / 3.0f;
        const float d = (cx - f->o28x) * (cx - f->o28x) + (cy - f->o28y) * (cy - f->o28y);
        if (d < bd) { bd = d; best = t; memcpy(bn, nn, 12); bc[0] = cx; bc[1] = cy; bc[2] = cz; }
    }
    if (best < 0) return;
    g_stairProbes28++;
    const float h = sqrtf(bn[0] * bn[0] + bn[1] * bn[1]), dx = bn[0] / h, dy = bn[1] / h;   /* downhill */
    static const unsigned __int64 masks[4] = { F28_GROUND_SLOT, 0, F28_LOS_SLOT, 0xFFFFFFFFFFFFFFFFui64 };
    static const char* names[4] = { "ground", "default", "sight", "every slot" };
    const unsigned __int64 saved = g_slotMask;
    ShimLog("  fluid[%d] burst %d: stair probe: slope (normal z %.2f) at (%.2f, %.2f, %.2f), downhill (%.2f, %.2f); "
            "first hit (cm) from 1 m uphill to 1 m downhill every 5 cm:", f->fidx, f->bidx, bn[2], bc[0], bc[1], bc[2], dx, dy);
    for (int m = 0; m < 4; m++) {
        char line[41 * 7 + 8]; int len = 0;
        g_slotMask = masks[m];
        for (int i = -20; i <= 20; i++) {
            const float x = bc[0] + dx * i * 0.05f, y = bc[1] + dy * i * 0.05f;
            float pp[3], nn[3];
            if (GrawRaySeg(x, y, bc[2] + 3.0f, x, y, bc[2] - 3.0f, pp, nn))
                len += sprintf(line + len, " %d", (int)floorf(pp[2] * 100.0f + 0.5f));
            else len += sprintf(line + len, " -");
        }
        ShimLog("    %-10s%s", names[m], line);
    }
    g_slotMask = saved;
}
/* v88b: forget a burst's triangle ground before it is built again. Prisms already cooked stay
 * in its scene (the bake's few get cooked twice; the duplicates are harmless). */
static void MeshFree28(Burst28* f) {
    CardWallFree28(f);
    free(f->mTri28); f->mTri28 = NULL; f->mNTri28 = 0;
    LmGridFree(&f->mGrid28); LmMergedFree(&f->mMerged28);
    free(f->mOrd28); free(f->mPolyD28); f->mOrd28 = NULL; f->mPolyD28 = NULL;
    f->mNPoly28 = 0; f->mPolyCur28 = 0; f->mPrismDone28 = 0; f->mDirectGround28 = false;
    f->mNativeBakeFloor28 = false;
    f->mSoupSwap28 = 0; f->mDup28 = 0; f->mFill28 = 0; f->mFillConf28 = 0; f->mFillOn28 = 0;
    f->mFillSnap28 = 0; f->mFillWeld28 = 0; f->mesh28 = 0; f->mRayGround28 = 0;
}

/* Fill the same 1 m ground grid as v89e. The heights were sampled across game
 * ticks, with integer cell samples reused when they land on the same vertex. */
static int RayGround28(const Burst28* f, const float* hz, float* out, int cap) {
    const int H = CARD_GROUND_H, W = CARD_GROUND_W;
    int n = 0;
    for (int j = 0; j + 1 < W; j++)
        for (int i = 0; i + 1 < W; i++) {
            const float h00 = hz[j * W + i], h10 = hz[j * W + i + 1], h01 = hz[(j + 1) * W + i], h11 = hz[(j + 1) * W + i + 1];
            if (h00 < -1e29f || h10 < -1e29f || h01 < -1e29f || h11 < -1e29f) continue;
            const float lo = fminf(fminf(h00, h10), fminf(h01, h11)), hi = fmaxf(fmaxf(h00, h10), fmaxf(h01, h11));
            if (hi - lo > 1.2f || n + 2 > cap) continue;
            const float x0 = f->o28x + (i - H), y0 = f->o28y + (j - H), x1 = x0 + 1.0f, y1 = y0 + 1.0f;
            const float t[2][9] = { { x0, y0, h00, x1, y0, h10, x1, y1, h11 }, { x0, y0, h00, x1, y1, h11, x0, y1, h01 } };
            memcpy(out + n * 9, t[0], 36); memcpy(out + (n + 1) * 9, t[1], 36); n += 2;
        }
    return n;
}


/* After clipping, a corner on one patch can meet the middle of another
 * patch's edge. A millimetre lip there can stop a slow fleck. Only move fill
 * vertices toward an existing edge and only when the game sees one surface. */
#define F28_SEAM_XY 0.002f
#define F28_SEAM_MAX 0.008f
#define F28_SEAM_TOL 0.0015f
#define F28_SEAM_PROBE 0.04f
#define F28_SEAM_CHECKS 12
#define F28_SEAM_MS 2.0

struct GroundSeam28 {
    int face;
    float x, y, z, nx, ny;
};

static bool GroundSeamEdge28(const float* v, const float center[2], const float* a, const float* b,
                             GroundSeam28* seam) {
    const float dx = b[0] - a[0], dy = b[1] - a[1], length2 = dx * dx + dy * dy;
    if (length2 < F28_SEAM_PROBE * F28_SEAM_PROBE) return false;
    const float t = ((v[0] - a[0]) * dx + (v[1] - a[1]) * dy) / length2;
    if (t < 0.0f || t > 1.0f) return false;
    const float x = a[0] + t * dx, y = a[1] + t * dy, z = a[2] + t * (b[2] - a[2]);
    const float vx = v[0] - x, vy = v[1] - y, dz = fabsf(v[2] - z);
    if (vx * vx + vy * vy > F28_SEAM_XY * F28_SEAM_XY || dz < 0.001f || dz > F28_SEAM_MAX)
        return false;
    const float invLength = 1.0f / sqrtf(length2);
    const float nx = -dy * invLength, ny = dx * invLength;
    if ((center[0] - x) * nx + (center[1] - y) * ny >= -F28_SEAM_XY) return false;
    seam->x = x; seam->y = y; seam->z = z; seam->nx = nx; seam->ny = ny;
    return true;
}

/* The clipped fill can also overlap a different triangle. Its corner then
 * sits inside the supporting face, where there is no opposing edge to match. */
static bool GroundSeamOverlap28(const float* p, const float* along, const float* face, const float* normal,
                                GroundSeam28* seam) {
    const float dx = along[0] - p[0], dy = along[1] - p[1], length2 = dx * dx + dy * dy;
    if (length2 < F28_SEAM_PROBE * F28_SEAM_PROBE) return false;
    const float z = face[2] - (normal[0] * (p[0] - face[0]) + normal[1] * (p[1] - face[1])) / normal[2];
    const float dz = fabsf(p[2] - z);
    if (dz < 0.001f || dz > F28_SEAM_MAX) return false;
    const float scale = 1.0f / sqrtf(length2), nx = -dy * scale, ny = dx * scale;
    float lo = 1e30f, hi = -1e30f;
    for (int e = 0; e < 3; e++) {
        const float* a = face + e * 3, *b = face + ((e + 1) % 3) * 3;
        if ((b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]) < 0.0f) return false;
        const float side = (a[0] - p[0]) * nx + (a[1] - p[1]) * ny;
        lo = fminf(lo, side); hi = fmaxf(hi, side);
    }
    if (lo >= -F28_SEAM_XY || hi <= F28_SEAM_XY) return false;
    seam->x = p[0]; seam->y = p[1]; seam->z = z; seam->nx = nx; seam->ny = ny;
    return true;
}

static bool GroundSeamConfirmed28(const GroundSeam28& seam, const float* faceNormal) {
    float edgeZ[2];
    const unsigned __int64 savedMask = g_slotMask;
    g_slotMask = F28_GROUND_SLOT;
    for (int side = 0; side < 2; side++) {
        const float distance = side == 0 ? F28_SEAM_PROBE : -F28_SEAM_PROBE;
        const float dx = seam.nx * distance, dy = seam.ny * distance;
        const float x = seam.x + dx, y = seam.y + dy;
        float p[3], n[3];
        if (!GrawRaySeg(x, y, seam.z + 0.05f, x, y, seam.z - 0.05f, p, n) ||
            n[2] < 0.95f || n[0] * faceNormal[0] + n[1] * faceNormal[1] + n[2] * faceNormal[2] < 0.9995f) {
            g_slotMask = savedMask;
            return false;
        }
        edgeZ[side] = p[2] + (n[0] * dx + n[1] * dy) / n[2];
    }
    g_slotMask = savedMask;
    return fabsf(edgeZ[0] - edgeZ[1]) <= F28_SEAM_TOL &&
           fabsf(seam.z - edgeZ[0]) <= F28_SEAM_TOL && fabsf(seam.z - edgeZ[1]) <= F28_SEAM_TOL;
}

/* Keep all copies of an already-shared vertex together. Only Z changes, so
 * the grid stays valid. Fixed vertices also keep an accepted anchor edge
 * from being moved by a later repair. */
static void GroundSeamCopies28(const LmGrid& grid, float* tri, int nSoup, BYTE* fixed,
                                const float p[3], float z, bool move) {
    int i, j, i1, j1;
    if (!LmGridRange(&grid, p[0], p[1], p[0], p[1], &i, &j, &i1, &j1)) return;
    const int cell = j * grid.w + i;
    for (int entry = grid.start[cell]; entry < grid.start[cell + 1]; entry++) {
        const int t = grid.idx[entry];
        for (int k = 0; k < 3; k++) {
            const int id = t * 3 + k;
            float* v = tri + id * 3;
            if (v[0] == p[0] && v[1] == p[1] && v[2] == p[2]) {
                if (move && !fixed[id] && t >= nSoup) v[2] = z;
                fixed[id] = 1;
            }
        }
    }
}

static int StitchGround28(Burst28* f, float* tri, int nSoup, int count) {
    const int nFill = count - nSoup;
    if (nFill <= 0) return 0;
    LARGE_INTEGER start, now, freq;
    QueryPerformanceCounter(&start); QueryPerformanceFrequency(&freq);
    const LONGLONG end = start.QuadPart + (LONGLONG)(F28_SEAM_MS * freq.QuadPart / 1000.0);
    LmGrid grid = {};
    const float r = F28_MESH_R + 3.0f;
    if (!LmGridBuild(&grid, tri, count, f->o28x - r, f->o28y - r, f->o28x + r, f->o28y + r, 0.5f)) return 0;
    BYTE* fixed = (BYTE*)calloc(count * 3, 1);
    MeshKey28* order = (MeshKey28*)malloc(nFill * sizeof(*order));
    if (!fixed || !order) {
        free(fixed); free(order); LmGridFree(&grid);
        return 0;
    }
    for (int i = 0; i < nFill; i++) {
        const float* a = tri + (nSoup + i) * 9;
        const float dx = (a[0] + a[3] + a[6]) / 3.0f - f->o28x, dy = (a[1] + a[4] + a[7]) / 3.0f - f->o28y;
        order[i] = {dx * dx + dy * dy, nSoup + i};
    }
    qsort(order, nFill, sizeof(*order), MeshKeyCmp);
    int checks = 0, stitched = 0;
    for (int k = 0; k < nFill && checks < F28_SEAM_CHECKS; k++) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= end) break;
        const int t = order[k].i;
        float* a = tri + t * 9;
        float normal[3]; LmNormal(a, normal);
        if (normal[2] < 0.95f) continue;
        const float center[2] = {(a[0] + a[3] + a[6]) / 3.0f, (a[1] + a[4] + a[7]) / 3.0f};
        for (int v = 0; v < 3 && checks < F28_SEAM_CHECKS; v++) {
            const float p[3] = {a[v * 3], a[v * 3 + 1], a[v * 3 + 2]};
            if (fixed[t * 3 + v]) continue;
            int i0, j0, i1, j1;
            if (!LmGridRange(&grid, p[0] - F28_SEAM_XY, p[1] - F28_SEAM_XY,
                             p[0] + F28_SEAM_XY, p[1] + F28_SEAM_XY, &i0, &j0, &i1, &j1)) continue;
            GroundSeam28 best = {-1};
            bool bakedCorner = false;
            for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1; i++) {
                const int cell = j * grid.w + i;
                for (int ix = grid.start[cell]; ix < grid.start[cell + 1]; ix++) {
                    const int u = grid.idx[ix];
                    if (u == t) continue;
                    const float* b = tri + u * 9;
                    for (int e = 0; e < 3; e++)
                        if (u < nSoup && b[e * 3] == p[0] && b[e * 3 + 1] == p[1] && b[e * 3 + 2] == p[2])
                            bakedCorner = true;
                    if (best.face >= 0 && u >= best.face) continue;  /* bake first, stable choice among fill faces */
                    float n[3]; LmNormal(b, n);
                    if (n[2] < 0.95f || normal[0] * n[0] + normal[1] * n[1] + normal[2] * n[2] < 0.9995f) continue;
                    GroundSeam28 hit;
                    bool found = false;
                    for (int e = 0; e < 3 && !found; e++)
                        found = GroundSeamEdge28(p, center, b + e * 3, b + ((e + 1) % 3) * 3, &hit);
                    if (found || GroundSeamOverlap28(p, a + ((v + 1) % 3) * 3, b, n, &hit) ||
                                 GroundSeamOverlap28(p, a + ((v + 2) % 3) * 3, b, n, &hit)) {
                        best = hit; best.face = u;
                    }
                }
            }
            if (bakedCorner || best.face < 0) continue;
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= end) break;
            const float* b = tri + best.face * 9;
            float n[3]; LmNormal(b, n);
            checks++;
            if (!GroundSeamConfirmed28(best, n)) continue;
            for (int e = 0; e < 3; e++) GroundSeamCopies28(grid, tri, nSoup, fixed, b + e * 3, 0.0f, false);
            const float z = best.z - (n[0] * (p[0] - best.x) + n[1] * (p[1] - best.y)) / n[2];
            GroundSeamCopies28(grid, tri, nSoup, fixed, p, z, true);
            stitched++;
        }
    }
    free(fixed); free(order); LmGridFree(&grid);
    if (checks) {
        QueryPerformanceCounter(&now);
        ShimLog("  fluid[%d] burst %d: ground seams: %d of %d checked corners stitched (%.2f ms)",
                f->fidx, f->bidx, stitched, checks, (now.QuadPart - start.QuadPart) * 1000.0 / freq.QuadPart);
    }
    return stitched;
}


struct CardWallWork28 {
    LmMerged mesh;
    MeshKey28* order;
    int next, cooked, rejected, covered, failed;
};

static void CardWallFree28(Burst28* f) {
    CardWallWork28* w = f->mWallWork28;
    if (!w) return;
    LmMergedFree(&w->mesh);
    free(w->order);
    free(w);
    f->mWallWork28 = NULL;
}

static bool CardWallPending28(const Burst28* f, float maxDist) {
    const CardWallWork28* w = f->mWallWork28;
    return w && w->next < w->mesh.nPoly && w->order[w->next].d <= maxDist;
}

static void MeshOrder28(const Burst28* f, const LmMerged& mesh, MeshKey28* keys) {
    for (int i = 0; i < mesh.nPoly; i++) {
        const LmPoly* P = &mesh.poly[i];
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (int k = 0; k < P->nv; k++) {
            const float* p = mesh.vert + P->v[k] * 3;
            x0 = fminf(x0, p[0]); x1 = fmaxf(x1, p[0]);
            y0 = fminf(y0, p[1]); y1 = fmaxf(y1, p[1]);
        }
        const float dx = fmaxf(0.0f, fmaxf(x0 - f->o28x, f->o28x - x1));
        const float dy = fmaxf(0.0f, fmaxf(y0 - f->o28y, f->o28y - y1));
        keys[i].d = sqrtf(dx * dx + dy * dy);
        keys[i].i = i;
    }
    qsort(keys, mesh.nPoly, sizeof(MeshKey28), MeshKeyCmp);
}

// Bounds alone admit very distant diagonal walls. Test the triangle's
// projection against the horizontal collision radius before merging faces.
// A vertical face projects to a segment, while a roof may cover the entire
// search disc without any vertex or edge inside it.
static bool CardFaceInRange28(const float* tri, float x, float y) {
    bool positive = true, negative = true;
    for (int i = 0; i < 3; ++i) {
        const float* a = tri + 3 * i;
        const float* b = tri + 3 * ((i + 1) % 3);
        const float ax = a[0] - x, ay = a[1] - y;
        const float dx = b[0] - a[0], dy = b[1] - a[1];
        const float len2 = dx * dx + dy * dy;
        const float t = len2 > 0.0f ? fminf(1.0f, fmaxf(0.0f, -(ax * dx + ay * dy) / len2)) : 0.0f;
        const float px = ax + t * dx, py = ay + t * dy;
        if (px * px + py * py <= F28_MESH_R * F28_MESH_R) return true;
        const float side = ax * dy - ay * dx;
        positive &= side > 0.0f;
        negative &= side < 0.0f;
    }
    return positive || negative;
}

static bool CardWallPrepare28(Burst28* f, float* tri, int n) {
    if (f->mOpenWalkway28) {
        int trimmed = 0;
        n = RemoveWalkwayCollision28(tri, n, F28_MESH_MAX_TRIS, &trimmed);
    }
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        const float* face = tri + 9 * i;
        if (!CardFaceInRange28(face, f->o28x, f->o28y)) continue;
        if (kept != i) memcpy(tri + 9 * kept, face, 9 * sizeof(float));
        ++kept;
    }
    if (kept != n) ShimLog("  fluid[%d] burst %d: excluded %d static triangles beyond %.0f m",
                           f->fidx, f->bidx, n - kept, F28_MESH_R);
    n = kept;
    if (!n) return true;
    f->mWallWork28 = (CardWallWork28*)calloc(1, sizeof(CardWallWork28));
    CardWallWork28* w = f->mWallWork28;
    if (!w) return false;
    if (!LmMerge(tri, n, &w->mesh) ||
        !(w->order = (MeshKey28*)malloc(w->mesh.nPoly * sizeof(MeshKey28)))) {
        CardWallFree28(f);
        return false;
    }
    MeshOrder28(f, w->mesh, w->order);
    return true;
}

/* A shallow decoration in the bake can become a solid lip when converted to
 * a prism. Only cut narrow, up-facing pieces where both the bake and current
 * game collision confirm a continuous lower floor. */
#define F28_STRIP_CLEARANCE 0.0002f
#define F28_STRIP_MAX_LIFT  0.22f
#define F28_STRIP_STEP      0.65f
#define F28_STRIP_MAX_RAYS  64
#define F28_STRIP_SPANS     48
#define F28_STRIP_VERTS     (LM_MAXV + 4)

static float BakeStripLength28(const float* a, const float* b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1];
    return dx * dx + dy * dy;
}

static bool BakeStripCandidate28(const float* a) {
    const float l2 = fmaxf(BakeStripLength28(a, a + 3),
                          fmaxf(BakeStripLength28(a, a + 6), BakeStripLength28(a + 3, a + 6)));
    if (l2 < 1.0f) return false;
    const float area2 = (a[3] - a[0]) * (a[7] - a[1]) - (a[4] - a[1]) * (a[6] - a[0]);
    if (area2 <= 1e-5f || area2 * area2 > 0.35f * 0.35f * l2 || area2 > 0.22f * l2) return false;
    float n[3];
    LmNormal(a, n);
    return n[2] >= 0.98f;
}

static int BakeStripClip28(const float in[][3], int n, float out[][3], int axis, float bound, bool keepAbove) {
    int count = 0;
    for (int i = 0; i < n; i++) {
        const float* a = in[i];
        const float* b = in[(i + 1) % n];
        const bool insideA = keepAbove ? a[axis] >= bound : a[axis] <= bound;
        const bool insideB = keepAbove ? b[axis] >= bound : b[axis] <= bound;
        if (insideA) memcpy(out[count++], a, 12);
        if (insideA == insideB || a[axis] == bound || b[axis] == bound) continue;
        const float t = (bound - a[axis]) / (b[axis] - a[axis]);
        for (int k = 0; k < 3; k++) out[count][k] = a[k] + (b[k] - a[k]) * t;
        out[count++][axis] = bound;
    }
    return count;
}

static int BakeStripSpan28(const float tri[][3], int n, float span[][3], int axis, float lo, float hi) {
    float clipped[F28_STRIP_VERTS][3];
    const int kept = BakeStripClip28(tri, n, clipped, axis, lo, true);
    return BakeStripClip28(clipped, kept, span, axis, hi, false);
}

static bool BakeStripSupport28(const LmGrid& grid, const float* soup, const float p[3], float z, const float normal[3]) {
    const float tol = p[2] - z < 0.012f ? 0.0025f : 0.012f;
    const float a[3] = {p[0], p[1], fminf(p[2] - F28_STRIP_CLEARANCE, z + tol)};
    const float b[3] = {p[0], p[1], z - tol};
    if (a[2] <= b[2]) return false;
    float t;
    const int face = LmRaySeg(&grid, soup, a, b, 0.0f, &t);
    if (face < 0) return false;
    float n[3]; LmNormal(soup + face * 9, n);
    return n[0] * normal[0] + n[1] * normal[1] + n[2] * normal[2] > 0.97f;
}

static bool BakeStripFloor28(const LmGrid& grid, const float* soup, const float p[3], float hit[3], float n[3], int* rays) {
    /* Check from above the overlay, so a genuine kerb top or object makes us
     * keep its contact even if there is also a road triangle under it. */
    (*rays)++;
    if (!GrawRaySeg(p[0], p[1], p[2] + 0.06f, p[0], p[1], p[2] - F28_STRIP_MAX_LIFT,
                    hit, n) || n[2] < 0.9f ||
        hit[2] - p[2] > 0.002f) return false;
    return BakeStripSupport28(grid, soup, p, hit[2], n);
}

static bool BakeStripConfirmed28(const LmGrid& grid, const float* soup, const float span[][3], int n,
                                 int axis, float acrossX, float acrossY, int* rays) {
    float center[3] = {};
    int first = 0, last = 0;
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 3; k++) center[k] += span[i][k] / n;
        if (span[i][axis] < span[first][axis]) first = i;
        if (span[i][axis] > span[last][axis]) last = i;
    }
    /* Reject unsupported sheets cheaply before consulting the game. */
    const float a[3] = {center[0], center[1], center[2] - F28_STRIP_CLEARANCE};
    const float b[3] = {center[0], center[1], center[2] - F28_STRIP_MAX_LIFT};
    float t;
    if (LmRaySeg(&grid, soup, a, b, 0.0f, &t) < 0) return false;

    float reference[3], normal[3], q[3], hit[3], other[3];
    if (!BakeStripFloor28(grid, soup, center, reference, normal, rays)) return false;
    const int ends[2] = {first, last};
    for (int end : ends) {
        for (int k = 0; k < 3; k++) q[k] = center[k] * 0.4f + span[end][k] * 0.6f;
        if (!BakeStripFloor28(grid, soup, q, hit, other, rays)) return false;
    }
    /* The lower floor must extend smoothly beyond both sides of the strip. */
    for (int sign = -1; sign <= 1; sign += 2) {
        q[0] = center[0] + sign * acrossX;
        q[1] = center[1] + sign * acrossY;
        q[2] = center[2];
        if (!BakeStripFloor28(grid, soup, q, hit, other, rays)) return false;
        const float dz = (normal[0] * acrossX + normal[1] * acrossY) * sign / normal[2];
        const float tol = center[2] - reference[2] < 0.012f ? 0.0035f : 0.012f;
        if (fabsf(hit[2] + dz - reference[2]) > tol ||
            normal[0] * other[0] + normal[1] * other[1] + normal[2] * other[2] < 0.97f) return false;
    }
    return true;
}

static bool CheckBakeStripSpan28(const LmGrid& grid, const float* soup, const float poly[][3], int n,
                                int axis, float lo, float hi, float acrossX, float acrossY, int* rays) {
    float span[F28_STRIP_VERTS][3];
    const int count = BakeStripSpan28(poly, n, span, axis, lo, hi);
    return count >= 3 && BakeStripConfirmed28(grid, soup, span, count, axis, acrossX, acrossY, rays);
}

static bool BakeStripAppend28(float* out, int* next, const float poly[][3], int n, int axis, float lo, float hi) {
    if (hi - lo < 0.0001f) return true;
    float span[F28_STRIP_VERTS][3];
    const int kept = BakeStripSpan28(poly, n, span, axis, lo, hi);
    for (int i = 1; i + 1 < kept; i++) {
        if (*next >= F28_MESH_MAX_TRIS) return false;
        float* tri = out + (*next)++ * 9;
        memcpy(tri, span[0], 12);
        memcpy(tri + 3, span[i], 12);
        memcpy(tri + 6, span[i + 1], 12);
    }
    return true;
}

static int FilterBakeStrips28(Burst28* f, float* soup, int n) {
    if (f->mCheckedBakeStrips28) {
        if (!f->mFilteredBake28) return n;
        memcpy(soup, f->mFilteredBake28, f->mFilteredBakeN28 * 36);
        return f->mFilteredBakeN28;
    }
    if (!n) return n;
    f->mCheckedBakeStrips28 = true;

    int nCandidate = 0;
    for (int i = 0; i < n; i++) nCandidate += BakeStripCandidate28(soup + i * 9);
    if (!nCandidate) return n;
    float* candidate = (float*)malloc(nCandidate * 36);
    float* out = (float*)malloc(F28_MESH_MAX_TRIS * 36);
    if (!candidate || !out) {
        free(candidate); free(out);
        return n;
    }
    int next = 0, nc = 0;
    for (int i = 0; i < n; i++) {
        const float* tri = soup + i * 9;
        if (BakeStripCandidate28(tri)) memcpy(candidate + nc++ * 9, tri, 36);
        else memcpy(out + next++ * 9, tri, 36);
    }
    LmMerged strips = {};
    LmGrid grid = {};
    const float ox = f->o28x, oy = f->o28y, R = F28_MESH_R + 3.0f;
    const bool merged = LmMerge(candidate, nc, &strips);
    free(candidate);
    MeshKey28* order = merged ? (MeshKey28*)malloc(strips.nPoly * sizeof(MeshKey28)) : NULL;
    bool fit = order && LmGridBuild(&grid, soup, n, ox - R, oy - R, ox + R, oy + R, 1.0f);
    int rays = 0, removed = 0;
    if (fit) {
        MeshOrder28(f, strips, order);
        /* A long strip can put far more of the spray on one line. Start with
         * these faces, while still giving preference to nearby collision. */
        for (int i = 0; i < strips.nPoly; i++) {
            const LmPoly& poly = strips.poly[order[i].i];
            const float* root = strips.vert + poly.v[0] * 3;
            float reach = 1.0f;
            for (int v = 1; v < poly.nv; v++)
                reach = fmaxf(reach, BakeStripLength28(root, strips.vert + poly.v[v] * 3));
            order[i].d = (1.0f + order[i].d) / sqrtf(reach);
        }
        qsort(order, strips.nPoly, sizeof(MeshKey28), MeshKeyCmp);
        LARGE_INTEGER start, now, freq;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        now = start;
        const LONGLONG deadline = start.QuadPart + freq.QuadPart * 4 / 1000;
        const unsigned __int64 savedMask = g_slotMask;
        g_slotMask = F28_GROUND_SLOT | F28_LOS_SLOT;
        for (int i = 0; fit && i < strips.nPoly; i++) {
            const LmPoly& poly = strips.poly[order[i].i];
            float pts[LM_MAXV][3];
            for (int v = 0; v < poly.nv; v++) memcpy(pts[v], strips.vert + poly.v[v] * 3, 12);
            float d2 = 0.0f, dx = 0.0f, dy = 0.0f;
            for (int a = 0; a < poly.nv; a++) for (int b = a + 1; b < poly.nv; b++) {
                const float l2 = BakeStripLength28(pts[a], pts[b]);
                if (l2 > d2) { d2 = l2; dx = pts[b][0] - pts[a][0]; dy = pts[b][1] - pts[a][1]; }
            }
            const int axis = fabsf(dx) >= fabsf(dy) ? 0 : 1;
            const float nx = d2 > 0.0f ? -dy / sqrtf(d2) : 0.0f;
            const float ny = d2 > 0.0f ? dx / sqrtf(d2) : 0.0f;
            float lo = pts[0][axis], hi = lo, crossLo = 0.0f, crossHi = 0.0f;
            for (int v = 1; v < poly.nv; v++) {
                lo = fminf(lo, pts[v][axis]); hi = fmaxf(hi, pts[v][axis]);
                const float cross = (pts[v][0] - pts[0][0]) * nx + (pts[v][1] - pts[0][1]) * ny;
                crossLo = fminf(crossLo, cross); crossHi = fmaxf(crossHi, cross);
            }
            const float width = crossHi - crossLo;
            float keptFrom = lo;
            if (width <= 0.45f) {
                const float along = axis ? oy : ox;
                const float nearLo = fmaxf(lo, along - F28_MESH_R), nearHi = fminf(hi, along + F28_MESH_R);
                const int count = max(0, min(F28_STRIP_SPANS, (int)ceilf((nearHi - nearLo) / F28_STRIP_STEP)));
                bool cut[F28_STRIP_SPANS] = {};
                const float step = count > 0 ? (nearHi - nearLo) / count : 0.0f;
                int right = step > 0.0f ? min(count, max(0, (int)((along - nearLo) / step))) : 0;
                int left = right - 1;
                const float across = width + 0.06f;
                while ((left >= 0 || right < count) && rays <= F28_STRIP_MAX_RAYS - 5 && now.QuadPart < deadline) {
                    const int j = right >= count || (left >= 0 && along - (nearLo + (left + 0.5f) * step) <
                                                                 (nearLo + (right + 0.5f) * step) - along)
                        ? left-- : right++;
                    const float a = nearLo + j * step, b = nearLo + (j + 1) * step;
                    cut[j] = CheckBakeStripSpan28(grid, soup, pts, poly.nv, axis, a, b, nx * across, ny * across, &rays);
                    QueryPerformanceCounter(&now);
                }
                for (int j = 0; fit && j < count; j++) if (cut[j]) {
                    float a = nearLo + j * step, b = nearLo + (j + 1) * step;
                    /* A real pavement edge can divide a span. Narrow the cut
                     * at a transition only if the adjoining half also checks out. */
                    if (j > 0 && !cut[j - 1] && rays <= F28_STRIP_MAX_RAYS - 5 && now.QuadPart < deadline) {
                        const float half = a - step * 0.5f;
                        if (CheckBakeStripSpan28(grid, soup, pts, poly.nv, axis, half, a, nx * across, ny * across, &rays))
                            a = half;
                        QueryPerformanceCounter(&now);
                    }
                    if (j + 1 < count && !cut[j + 1] && rays <= F28_STRIP_MAX_RAYS - 5 && now.QuadPart < deadline) {
                        const float half = b + step * 0.5f;
                        if (CheckBakeStripSpan28(grid, soup, pts, poly.nv, axis, b, half, nx * across, ny * across, &rays))
                            b = half;
                        QueryPerformanceCounter(&now);
                    }
                    fit = BakeStripAppend28(out, &next, pts, poly.nv, axis, keptFrom, a);
                    keptFrom = b;
                    removed++;
                }
            }
            if (fit) fit = BakeStripAppend28(out, &next, pts, poly.nv, axis, keptFrom, hi);
        }
        g_slotMask = savedMask;
    }
    free(order);
    LmGridFree(&grid);
    LmMergedFree(&strips);
    if (!fit || !removed || !next) {
        free(out);
        return n;
    }

    memcpy(soup, out, next * 36);
    /* Retain the exact clipped bake across later mesh rebuilds. */
    float* trimmed = (float*)realloc(out, next * 36);
    f->mFilteredBake28 = trimmed ? trimmed : out;
    f->mFilteredBakeN28 = next;
    ShimLog("  fluid[%d] burst %d: skipped %d raised bake strip spans confirmed by the game floor (%d rays)",
            f->fidx, f->bidx, removed, rays);
    return next;
}

/* The bake can put a flat patch over a slope or cut a groove into GRAW's floor.
 * Use the level surface where it covers the patch and live rays agree.
 * Keep bake-only objects and patches without a verified replacement. */
static BakeFloorCheck28* BakeFloorBegin28(const Burst28* f, const float* soup, int n) {
    if (!n || !soup || f->authored28 || f->mOpenWalkway28) return NULL;
    BakeFloorCheck28* work = (BakeFloorCheck28*)calloc(1, sizeof(*work));
    if (!work) return NULL;
    work->source = (float*)malloc((size_t)n * 36);
    work->order = (MeshKey28*)malloc(n * sizeof(*work->order));
    work->drop = (BYTE*)calloc(n, 1);
    if (!work->source || !work->order || !work->drop) { BakeFloorFree28(work); return NULL; }
    memcpy(work->source, soup, (size_t)n * 36);
    work->n = n;
    for (int i = 0; i < n; i++) {
        const float* a = soup + 9 * i;
        if (fabsf(a[2] - f->mFloor28) > 0.26f || fabsf(a[5] - f->mFloor28) > 0.26f ||
            fabsf(a[8] - f->mFloor28) > 0.26f) continue;
        float normal[3]; LmNormal(a, normal);
        if (normal[2] < F28_FILL_NZ) continue;
        bool nearBlast = true;
        for (int j = 0; j < 3; j++) {
            const float x = a[j * 3] - f->o28x, y = a[j * 3 + 1] - f->o28y;
            if (x * x + y * y > F28_MESH_R * F28_MESH_R) { nearBlast = false; break; }
        }
        if (!nearBlast) continue;
        const float dx = (a[0] + a[3] + a[6]) / 3 - f->o28x;
        const float dy = (a[1] + a[4] + a[7]) / 3 - f->o28y;
        work->order[work->count++] = {dx * dx + dy * dy, i};
    }
    if (!work->count) { BakeFloorFree28(work); return NULL; }
    qsort(work->order, work->count, sizeof(work->order[0]), MeshKeyCmp);
    return work;
}

// Finish the check across scene fetches before changing the bake. Applying a
// partial result can move an invisible edge to the next unchecked triangle.
static bool BakeFloorStep28(BakeFloorCheck28& work, const LevelScene28& level, const float off[2],
                            LONGLONG deadline) {
    const float maxDifference = 0.20f;
    const float heightTolerance = 0.006f;
    const auto savedMask = g_slotMask;
    g_slotMask = F28_GROUND_SLOT | F28_LOS_SLOT;
    for (; work.next < work.count && CardGroundNow28() < deadline; work.next++) {
        const int index = work.order[work.next].i;
        const float* a = work.source + index * 9;
        float center[3], probe[7][3], floor[7];
        for (int k = 0; k < 3; k++) center[k] = (a[k] + a[k+3] + a[k+6]) / 3;
        float raise = 0.0f, lower = 0.0f;
        int raisedAt = 0, loweredAt = 0;
        bool covered = true, matchingFloorBelow = false;
        for (int j = 0; j < 7; j++) {
            for (int k = 0; k < 3; k++) {
                const float v = j == 0 ? center[k] : j <= 3 ? a[(j-1)*3+k]
                    : (a[(j-4)*3+k] + a[((j-3)%3)*3+k]) * 0.5f;
                probe[j][k] = v * 0.96f + center[k] * 0.04f;
            }
            const float* p = probe[j];
            const float a0[3] = {p[0] - off[0], p[1] - off[1], p[2] + maxDifference};
            const float b0[3] = {a0[0], a0[1], p[2] - maxDifference};
            float t, normal[3];
            const int face = LmRaySeg(&level.grid, level.tri, a0, b0, 0.0f, &t);
            if (face < 0) { covered = false; break; }
            LmNormal(level.tri + face * 9, normal);
            if (normal[2] < F28_FILL_NZ) { covered = false; break; }
            floor[j] = a0[2] + t * (b0[2] - a0[2]);
            const float dz = p[2] - floor[j];
            if (dz > raise) { raise = dz; raisedAt = j; }
            if (-dz > lower) { lower = -dz; loweredAt = j; }
            if (dz < -heightTolerance && !matchingFloorBelow) {
                const float nearTop[3] = {a0[0], a0[1], p[2] + heightTolerance};
                const float nearBot[3] = {a0[0], a0[1], p[2] - heightTolerance};
                // The real floor can continue underneath an object or kerb.
                matchingFloorBelow = LmRaySeg(&level.grid, level.tri, nearTop, nearBot, 0.0f, &t) >= 0;
            }
        }
        if (!covered || fmaxf(raise, lower) < heightTolerance ||
            (raise < heightTolerance && matchingFloorBelow)) continue;
        // Compare against the live collision at the centre and at two separated samples.
        const int extremum = raise >= lower ? raisedAt : loweredAt;
        const int strongest = extremum ? extremum : 1;
        const int opposite = raise >= lower ? loweredAt : raisedAt;
        const int other = opposite ? opposite : (strongest % 6) + 1;
        const int checks[] = {0, strongest, other};
        for (int j : checks) {
            if (CardGroundNow28() >= deadline) { g_slotMask = savedMask; return false; }
            const float* p = probe[j];
            float hit[3], normal[3];
            work.rays++;
            if (!GrawRaySeg(p[0], p[1], p[2] + maxDifference, p[0], p[1], p[2] - maxDifference,
                            hit, normal) || fabsf(hit[2] - floor[j]) > heightTolerance || normal[2] < F28_FILL_NZ) {
                covered = false; break;
            }
        }
        if (covered) { work.drop[index] = 1; work.removed++; }
    }
    g_slotMask = savedMask;
    return work.next == work.count;
}

static int BakeFloorCopy28(const BakeFloorCheck28* work, const float* soup, int n, float* out) {
    if (!work || work->next != work->count || !work->removed || work->removed == n ||
        work->n != n || memcmp(soup, work->source, (size_t)n * 36) != 0) return 0;
    int kept = 0;
    for (int i = 0; i < n; i++)
        if (!work->drop[i]) memcpy(out + kept++ * 9, soup + i * 9, 36);
    return kept;
}

// Use one ground surface over the covered area. The original bake still
// supplies objects and surfaces outside that level mesh's near-floor coverage.
static int KeepBakeOutsideLevelFloor28(const Burst28* f, const LevelScene28& level, const float off[2],
                                      float* bake, int n) {
    int kept = 0;
    for (int i = 0; i < n; i++) {
        const float* tri = bake + i * 9;
        float normal[3]; LmNormal(tri, normal);
        if (normal[2] <= -F28_FILL_NZ) continue;
        bool covered = normal[2] >= F28_FILL_NZ &&
            fabsf(tri[2] - f->mFloor28) <= 0.30f && fabsf(tri[5] - f->mFloor28) <= 0.30f &&
            fabsf(tri[8] - f->mFloor28) <= 0.30f;
        float mid[3];
        for (int k = 0; k < 3; k++) mid[k] = (tri[k] + tri[k + 3] + tri[k + 6]) / 3.0f;
        for (int j = 0; covered && j < 7; j++) {
            float q[3];
            for (int k = 0; k < 3; k++) {
                const float p = j == 0 ? mid[k] : j <= 3 ? tri[(j - 1) * 3 + k]
                    : 0.5f * (tri[(j - 4) * 3 + k] + tri[((j - 3) % 3) * 3 + k]);
                q[k] = p * 0.96f + mid[k] * 0.04f;
            }
            const float a[3] = {q[0] - off[0], q[1] - off[1], q[2] + 0.30f};
            const float b[3] = {a[0], a[1], q[2] - 0.30f};
            float t;
            const int face = LmRaySeg(&level.grid, level.tri, a, b, 0.0f, &t);
            if (face < 0) { covered = false; break; }
            LmNormal(level.tri + 9 * face, normal);
            covered = normal[2] >= F28_FILL_NZ;
        }
        if (covered) continue;
        if (kept != i) memcpy(bake + 9 * kept, tri, 36);
        kept++;
    }
    return kept;
}

/* Fixed boxes are separate from GRAW's triangle meshes. Add their exposed
 * faces to the same live checks used for level walls. Mirrors already have
 * their own colliders. */
static int LiveLevelBoxFaces28(const Burst28* f, const LevelScene28& level, const float off[2], float* out, int n) {
    static const int faces[] = {0,4,6, 0,6,2, 1,3,7, 1,7,5, 0,1,5, 0,5,4, 2,6,7, 2,7,3, 4,5,7, 4,7,6};
    const float x = f->o28x - off[0], y = f->o28y - off[1];
    for (int i = 0; i < level.nShp && n + _countof(faces) / 3 <= F28_MESH_MAX_TRIS; i++) {
        const LvlShape28& box = level.shp[i];
        if (box.kind != 2 || box.hi[2] < f->rayBot28 || box.lo[2] > f->mTop28 + 1.0f) continue;
        const float dx = fmaxf(0, fmaxf(box.lo[0] - x, x - box.hi[0]));
        const float dy = fmaxf(0, fmaxf(box.lo[1] - y, y - box.hi[1]));
        if (dx * dx + dy * dy > F28_MESH_R * F28_MESH_R) continue;
        CardAnchor28 boxCorners;
        if (!CardAnchorCorners28(box, NULL, &boxCorners)) continue;
        boxCorners.center[0] += off[0]; boxCorners.center[1] += off[1];
        bool mirrored = false;
        for (int j = 0; j < f->mNShp28 && !mirrored; j++) {
            const LvlShape28& shape = f->mShp28[j];
            const float* p = boxCorners.center;
            if (p[0] < shape.lo[0] || p[0] > shape.hi[0] ||
                p[1] < shape.lo[1] || p[1] > shape.hi[1] || p[2] < shape.lo[2] || p[2] > shape.hi[2]) continue;
            CardAnchor28 mirror;
            mirrored = CardAnchorCorners28(shape, f->mShpV28, &mirror) &&
                CardSameShift28(boxCorners.center, mirror.center, F28_ALIGN_CORNER_TOL) &&
                CardSameCorners28(boxCorners, mirror);
        }
        if (mirrored) continue;
        float* dest = out + n * 9;
        for (int corner : faces)
            for (int k = 0; k < 3; k++) *dest++ = boxCorners.corners[corner][k] + boxCorners.center[k];
        n += _countof(faces) / 3;
    }
    return n;
}

static bool AddDirectGround28(Burst28* f, const float* tris, int count) {
    if (!g28CookTriangles || !count) return false;
    const int vertices = count * 3;
    float* points = (float*)malloc((size_t)vertices * 12);
    DWORD* indices = (DWORD*)malloc(vertices * sizeof(*indices));
    if (!points || !indices) { free(points); free(indices); return false; }
    for (int i = 0; i < vertices; i++) {
        const float* p = tris + i * 3;
        points[i * 3] = p[0] - f->o28x;
        points[i * 3 + 1] = p[2] - f->o28z;
        points[i * 3 + 2] = p[1] - f->o28y;
    }
    for (int i = 0; i < vertices; i += 3) {
        indices[i] = i;
        indices[i + 1] = i + 2;   /* The axis swap reflects space, so reverse winding. */
        indices[i + 2] = i + 1;
    }
    BYTE desc[0x34] = {};
    U28(desc, 0x00) = vertices; U28(desc, 0x04) = count;
    U28(desc, 0x08) = U28(desc, 0x0C) = 12;
    U28(desc, 0x10) = (DWORD)points; U28(desc, 0x14) = (DWORD)indices;
    U28(desc, 0x24) = 0xff;       /* NX_NOT_HEIGHTFIELD: arbitrary triangle mesh. */
    F28(desc, 0x30) = 0.001f;     /* NxTriangleMeshDesc default convex-edge threshold. */
    void* mesh = NULL;
    Mem28Stream stream;
    Sdk28Ready();
    EnterCriticalSection(&g28SdkLock);
    __try {
        if (g28CookTriangles(desc, &stream))
            mesh = ((PFN28_Make)VT28(g28Sdk, 8))(g28Sdk, NULL, &stream);
    } __except(EXCEPTION_EXECUTE_HANDLER) { mesh = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    free(points); free(indices);
    if (!mesh) return false;

    Box28Desc shape = {};
    shape.type = 6;
    shape.localPose[0] = shape.localPose[4] = shape.localPose[8] = 1.0f;
    shape.shapeFlags = 8;
    shape.density = 1.0f; shape.mass = shape.skinWidth = -1.0f;
    *(void**)&shape.dims[0] = mesh;
    const float zero[3] = {};
    const int prev = g_noSBox28, prevCell = g_cell28;
    g_noSBox28 = 1;   /* The mesh is a surface, with no volume for spawn clearance. */
    g_cell28 = -3;    /* Retire it with the other ground actors after a replacement is ready. */
    const bool ok = AddActor28(f, &shape, zero, zero, NULL, mesh, NULL, 0.0f, true) != 0;
    if (ok && f->fluid28 && f->card28 && !f->authored28) f->mNativeFluidRefresh28 = true;
    g_noSBox28 = prev;
    g_cell28 = prevCell;
    return ok;
}

/* The bake/fill has the raised strips filtered and verified joins stitched.
 * Use those upward surfaces as one native mesh. Walls and risers keep their
 * established separate colliders. */
static bool AddNativeBakeFloor28(Burst28* f, const float* tris, int count) {
    float* floor = (float*)malloc((size_t)count * 36);
    if (!floor) return false;
    int n = 0;
    for (int i = 0; i < count; i++) {
        const float* tri = tris + 9 * i;
        float normal[3]; LmNormal(tri, normal);
        if (normal[2] >= F28_FILL_NZ) memcpy(floor + 9 * n++, tri, 36);
    }
    const bool ok = AddDirectGround28(f, floor, n);
    free(floor);
    return ok;
}

/* Clipping a bake strip can leave a long, collinear face. Measure altitude
 * in 3D so a real vertical kerb is checked like any other triangle. */
static bool UsableBakeTriangle28(const float* a) {
    const float u[3] = {a[3] - a[0], a[4] - a[1], a[5] - a[2]};
    const float v[3] = {a[6] - a[0], a[7] - a[1], a[8] - a[2]};
    const float x = u[1] * v[2] - u[2] * v[1];
    const float y = u[2] * v[0] - u[0] * v[2];
    const float z = u[0] * v[1] - u[1] * v[0];
    const float lastZ = v[2] - u[2];
    const float longest2 = fmaxf(BakeStripLength28(a, a + 3) + u[2] * u[2],
        fmaxf(BakeStripLength28(a, a + 6) + v[2] * v[2],
              BakeStripLength28(a + 3, a + 6) + lastZ * lastZ));
    const float minAltitude = 0.00005f;  /* 0.05 mm */
    return x * x + y * y + z * z > longest2 * minAltitude * minAltitude;
}

static int MeshBegin28(Burst28* f, const CardGroundWork28* result) {
    if (!g_cfgMesh || !g28Cook) return 0;
    LoadLevelPreload28();
    f->mNativeFloorHarv28 = result && !result->verifiedLiveFloor ? result->shapeHarvest : g_lvlHarvN;
    if (!result && f->noSafetyPlane28) f->noPlaneHarvest28 = g_lvlHarvN;
    f->mSoupTerrainKey28 = 0;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    float off[2] = { 0.0f, 0.0f }; int how = 0;
    int si = -1;
    const float R = F28_MESH_R;
    const float zlo = f->rayBot28, zhi = f->mTop28 + 1.0f;
    float* sel = (float*)malloc(F28_MESH_MAX_TRIS * 36);
    int n = 0, cut = 0, collapsed = 0, i0, j0, i1, j1;
    /* v71: first the triangles the game baked for the card (this fluid's scene) */
    void* owner = result ? f->mOwner28 : g_pc28.fl ? g_pc28.fl->ownerScene : NULL;
    if (!result) f->mOwner28 = owner;
    AcquireSRWLockExclusive(&g_bakeLock28);
    for (int k = 0; k < BAKE28_MAX && sel && owner; k++) {
        Bake28* B = &g_bake28[k];
        if (B->scene != owner || !B->tri) continue;
        /* A later emitter can reuse the fluid scene without baking again. */
        if (!B->hasOrigin) {
            B->origin[0] = f->o28x; B->origin[1] = f->o28y; B->origin[2] = f->mBlastZ28;
            B->hasOrigin = true;
        }
        memcpy(f->mSoupOrigin28, B->origin, sizeof(B->origin));
        f->mSoupBake28 = B->id; f->mSoupAll28 = B->n;
        if (HasLevelPreloadBake28(0, B->n) || MissionPreloadForBake28(0, B->n) >= 0) {
            if (!B->terrainKey) {
                const BYTE* bytes = (const BYTE*)B->tri;
                unsigned __int64 key = 14695981039346656037ui64;
                for (size_t j = 0; j < (size_t)B->n * 36; j++) key = (key ^ bytes[j]) * 1099511628211ui64;
                B->terrainKey = key;
            }
            f->mSoupTerrainKey28 = B->terrainKey;
        }
        for (int t = 0; t < B->n; t++) {
            float a[9]; memcpy(a, B->tri + t * 9, 36);
            float cz = (a[2] + a[5] + a[8]) / 3.0f;
            if (fabsf(cz - f->o28z) > 100.0f) {            /* a Y-up piece, stored (x, h, -y) or (x, h, y) */
                const float sx = (a[0] + a[3] + a[6]) / 3.0f - f->o28x;
                const float sy1 = -cz - f->o28y, sy2 = cz - f->o28y;
                if (sx * sx + sy1 * sy1 <= 60.0f * 60.0f) {     /* (x, h, -y): turned to (x, -z, y), a rotation */
                    for (int q = 0; q < 3; q++) { const float y = a[q * 3 + 1]; a[q * 3 + 1] = -a[q * 3 + 2]; a[q * 3 + 2] = y; }
                } else if (sx * sx + sy2 * sy2 <= 60.0f * 60.0f) {   /* v86b: (x, h, y) (bake 2, a box 3 m from the
                                                                  * Guardrail 9 blast): y and z swapped, a mirror,
                                                                  * so two corners swap to keep the faces outward */
                    for (int q = 0; q < 3; q++) { const float y = a[q * 3 + 1]; a[q * 3 + 1] = a[q * 3 + 2]; a[q * 3 + 2] = y; }
                    for (int k = 0; k < 3; k++) { const float t = a[3 + k]; a[3 + k] = a[6 + k]; a[6 + k] = t; }
                } else continue;
                f->mSoupSwap28++;
            }
            float x0 = a[0], x1 = a[0], y0 = a[1], y1 = a[1], z0 = a[2], z1 = a[2];
            for (int q = 1; q < 3; q++) {
                if (a[q * 3] < x0) x0 = a[q * 3]; if (a[q * 3] > x1) x1 = a[q * 3];
                if (a[q * 3 + 1] < y0) y0 = a[q * 3 + 1]; if (a[q * 3 + 1] > y1) y1 = a[q * 3 + 1];
                if (a[q * 3 + 2] < z0) z0 = a[q * 3 + 2]; if (a[q * 3 + 2] > z1) z1 = a[q * 3 + 2];
            }
            if (z1 < zlo || z0 > zhi) continue;
            const float ddx = f->o28x < x0 ? x0 - f->o28x : f->o28x > x1 ? f->o28x - x1 : 0.0f;
            const float ddy = f->o28y < y0 ? y0 - f->o28y : f->o28y > y1 ? f->o28y - y1 : 0.0f;
            if (ddx * ddx + ddy * ddy > R * R) continue;
            if (!UsableBakeTriangle28(a)) { collapsed++; continue; }
            if (n >= F28_MESH_MAX_TRIS) { cut++; continue; }
            memcpy(sel + n * 9, a, 36); n++;
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_bakeLock28);
    if (n && g_cfgStyle == 2 && g_cfgCardFill && !f->authored28) {
        n = FilterBakeStrips28(f, sel, n);
        int kept = 0;
        for (int i = 0; i < n; i++) {
            if (!UsableBakeTriangle28(sel + i * 9)) { collapsed++; continue; }
            if (kept != i) memcpy(sel + kept * 9, sel + i * 9, 36);
            kept++;
        }
        n = kept;
    }
    if (collapsed) ShimLog("  fluid[%d] burst %d: skipped %d collapsed bake triangles", f->fidx, f->bidx, collapsed);
    int walkwayFaces = 0;
    f->mOpenWalkway28 = HasWalkwayFaces28(sel, n);
    if (f->mOpenWalkway28) n = RemoveWalkwayCollision28(sel, n, F28_MESH_MAX_TRIS, &walkwayFaces);
    int nSoup = f->mSoup28 = n;                               /* v89: less if stairs replace bake triangles */
    /* the bake's own grid: for the duplicate test (v69) and the card's holes (v86) */
    LmGrid sg; memset(&sg, 0, sizeof(sg));
    const int haveSg = nSoup && LmGridBuild(&sg, sel, nSoup, f->o28x - R - 3.0f, f->o28y - R - 3.0f, f->o28x + R + 3.0f, f->o28y + R + 3.0f, 1.0f);
    const int cardFill = g_cfgStyle == 2 && nSoup && g_cfgCardFill && haveSg;   /* v86 */
    /* v88: the game baked nothing for this blast (the embassy's raised terrace): the level's
     * own triangles and static shapes, lined up with the game's ground rays as for v86's holes */
    const int noBake = f->mNoBake28 = g_cfgStyle == 2 && !nSoup && g_cfgCardFill;
    if (result) {
        si = result->chosen; how = result->how;
        off[0] = result->off[0]; off[1] = result->off[1];
    } else if (noBake) si = CardFillStart28(f, NULL, NULL, off, &how);
    else if (g_cfgStyle != 2 || !nSoup) si = LvlPick(f->o28x, f->o28y, off, &how);
    else if (cardFill) si = CardFillStart28(f, &sg, sel, off, &how);
    bool liveFloor = false;
    if ((cardFill || noBake) && si >= 0 && si < LVL_KEEP && (how == 6 || how == 4) &&
        !f->authored28 && !f->mOpenWalkway28) {
        const CardFloorTest28 test = result && result->verifiedLiveFloor ? FloorVerified28 :
            result && result->checkedFloor ? FloorSparse28 :
            CardTestPlacement28(f, si, off, CardGroundNow28() + fq.QuadPart / 500);
        if (test == FloorConflict28 || test == FloorTimeout28) {
            if (!result) {
                CardDeferGround28(f, 0);
                if (test == FloorTimeout28 && f->mGroundWork28)
                    CardUseOffset28(f->mGroundWork28, si, off, how);
            }
            si = -1; how = 0; off[0] = off[1] = 0;
        } else if (test == FloorVerified28) {
            CardRememberOffset28(si, off, how);
            liveFloor = g28CookTriangles != NULL;
        }
    } else if (si >= 0 && si < LVL_KEEP && (how == 6 || how == 4)) {
        CardRememberOffset28(si, off, how);
    }
    /* v89e: nothing lined up where the bake has holes (or no bake): ground from the game's rays */
    const bool rayGround = result && si < 0 && result->cursor == CARD_GROUND_POINTS && sel;
    if (si < 0 && !nSoup && !rayGround) {
        free(sel); LmGridFree(&sg);
        int any = 0;
        for (int s = 0; s < 32; s++) if (g_lvl[s].tri) any++;
        ShimLog("  fluid[%d] burst %d: using %s: no PPU bake for this fluid's scene, and %s%s", f->fidx, f->bidx,
                g_cfgStyle != 2 ? "ray map" : f->noSafetyPlane28 ? "card debris with no safety floor" : "mirrored shapes and safety floor",
                !any ? "no level triangles read yet (the game builds its chunk scenes at the first blast)"
                : noBake ? "no scene with level triangles covers this spot yet"
                : !g_lvlPn ? "the level triangles' offset isn't pinned yet (fitted to a burst's ground rays once its map is done)"
                : "no scene with level triangles covers this spot",
                f->mGroundWork28 && !result ? " -- ground setup deferred" : "");
        return 0;
    }
    /* then the level triangles (v69) around it -- not the ones the bake already has */
    const LevelScene28* L = si >= 0 ? &g_lvl[si] : NULL;
    float* walls = (cardFill || liveFloor) && L && !f->authored28 ? (float*)malloc(F28_MESH_MAX_TRIS * 36) : NULL;
    const bool levelFloor = walls && (si >= LVL_PRELOAD || liveFloor);
    if (si >= LVL_PRELOAD && !levelFloor) { si = -1; how = 0; L = NULL; }
    int replaced = 0;
    int nWalls = 0;
    if (levelFloor) {
        nWalls = KeepBakeOutsideLevelFloor28(f, *L, off, sel, n);
        memcpy(walls, sel, (size_t)nWalls * 36);
        nSoup = f->mSoup28 = n = 0;
        LmGridFree(&sg);
    }
    if (!levelFloor && cardFill && L && !f->authored28 && !f->mOpenWalkway28) {
        BakeFloorCheck28* initial = result ? NULL : BakeFloorBegin28(f, sel, n);
        if (initial && !BakeFloorStep28(*initial, *L, off, CardGroundNow28() + fq.QuadPart / 1000)) {
            CardGroundWork28* work = (CardGroundWork28*)calloc(1, sizeof(*work));
            if (work) {
                CardUseOffset28(work, si, off, how);
                work->checkedFloor = true;
                work->floorOnly = true;
                work->bakeFloor = initial;
                f->mGroundWork28 = work;
                initial = NULL;
            }
        }
        const BakeFloorCheck28* checked = result ? result->bakeFloor : initial;
        if (checked && checked->removed && checked->next == checked->count) {
            float* revised = (float*)malloc((size_t)n * 36);
            const int adjusted = revised ? BakeFloorCopy28(checked, sel, n, revised) : 0;
            LmGrid next = {};
            if (adjusted && LmGridBuild(&next, revised, adjusted, f->o28x - R - 3.0f, f->o28y - R - 3.0f,
                                        f->o28x + R + 3.0f, f->o28y + R + 3.0f, 1.0f)) {
                memcpy(sel, revised, (size_t)adjusted * 36);
                LmGridFree(&sg);
                sg = next;
                replaced = n - adjusted;
                nSoup = f->mSoup28 = n = adjusted;
                ShimLog("  fluid[%d] burst %d: reconciled %d bake floor triangles using verified level collision (%d rays)",
                        f->fidx, f->bidx, replaced, checked->rays);
            }
            free(revised);
        }
        BakeFloorFree28(initial);
    }
    const float bx = f->o28x - off[0], by = f->o28y - off[1];
    unsigned char* seen = L ? (unsigned char*)calloc(L->nTri, 1) : NULL;
    if (L && seen && sel && LmGridRange(&L->grid, bx - R, by - R, bx + R, by + R, &i0, &j0, &i1, &j1))
    for (int bj = j0; bj <= j1; bj++) for (int bi = i0; bi <= i1; bi++) {
        const int b = bj * L->grid.w + bi;
        for (int q = L->grid.start[b]; q < L->grid.start[b + 1]; q++) {
            const int t = L->grid.idx[q];
            if (seen[t]) continue;
            seen[t] = 1;
            const float* a = L->tri + t * 9;
            float x0 = a[0], x1 = a[0], y0 = a[1], y1 = a[1], z0 = a[2], z1 = a[2];
            for (int k = 1; k < 3; k++) {
                if (a[k * 3] < x0) x0 = a[k * 3]; if (a[k * 3] > x1) x1 = a[k * 3];
                if (a[k * 3 + 1] < y0) y0 = a[k * 3 + 1]; if (a[k * 3 + 1] > y1) y1 = a[k * 3 + 1];
                if (a[k * 3 + 2] < z0) z0 = a[k * 3 + 2]; if (a[k * 3 + 2] > z1) z1 = a[k * 3 + 2];
            }
            if (z1 < zlo || z0 > zhi) continue;
            const float ddx = bx < x0 ? x0 - bx : bx > x1 ? bx - x1 : 0.0f, ddy = by < y0 ? y0 - by : by > y1 ? by - y1 : 0.0f;
            if (ddx * ddx + ddy * ddy > R * R) continue;
            if (n >= F28_MESH_MAX_TRIS) { cut++; continue; }
            float* o = sel + n * 9;
            for (int k = 0; k < 3; k++) { o[k * 3] = a[k * 3] + off[0]; o[k * 3 + 1] = a[k * 3 + 1] + off[1]; o[k * 3 + 2] = a[k * 3 + 2]; }
            if (cardFill || levelFloor) {
                float nn[3];
                LmNormal(o, nn);
                if (nn[2] >= F28_FILL_NZ && (levelFloor || replaced || f->mFillHoles28 >= F28_FILL_MIN_HOLE)) n++;
                if (walls && (fabsf(nn[2]) < F28_FILL_NZ ||
                    ((si < LVL_KEEP || si >= LVL_MISSION_START) && !f->mOpenWalkway28 && nn[2] < 0.0f)) &&
                    nWalls < F28_MESH_MAX_TRIS) {
                    memcpy(walls + nWalls * 9, o, 36);
                    nWalls++;
                }
                continue;
            }
            if (haveSg) {                                  /* the same surface is in the bake: drop it */
                float nn[3], c[3], tt;
                LmNormal(o, nn);
                for (int k = 0; k < 3; k++) c[k] = (o[k] + o[3 + k] + o[6 + k]) / 3.0f;
                int all = 1;                               /* centre and corners (5% in) all on the bake */
                for (int pt = 0; pt < 4 && all; pt++) {
                    float p[3];
                    for (int k = 0; k < 3; k++) p[k] = pt == 3 ? c[k] : o[pt * 3 + k] + (c[k] - o[pt * 3 + k]) * 0.05f;
                    const float p0[3] = { p[0] + nn[0] * 0.05f, p[1] + nn[1] * 0.05f, p[2] + nn[2] * 0.05f };
                    const float p1[3] = { p[0] - nn[0] * 0.05f, p[1] - nn[1] * 0.05f, p[2] - nn[2] * 0.05f };
                    all = LmRaySeg(&sg, sel, p0, p1, 0.0f, &tt) >= 0;
                }
                if (all) { f->mDup28++; continue; }
            }
            n++;
        }
    }
    free(seen);
    bool wallsReady = true;
    if (walls) {
        if (L && (cardFill || liveFloor) && si < LVL_KEEP && !f->mOpenWalkway28)
            nWalls = LiveLevelBoxFaces28(f, *L, off, walls, nWalls);
        wallsReady = CardWallPrepare28(f, walls, nWalls);
        free(walls);
    }
    if (rayGround) {                                          /* v89e */
        const int add = RayGround28(f, result->heights, sel + n * 9, F28_MESH_MAX_TRIS - n);
        n += add; f->mRayGround28 = add;
        ShimLog("  fluid[%d] burst %d: ground from the game's own rays: %d new grid rays -> %d triangles",
                f->fidx, f->bidx, result->gridRays, add);
    }
    if (noBake) f->mFill28 = n;                               /* v88: draw flecks where they are, as on filled ground */
    if (levelFloor) f->mFill28 = n - nSoup;
    else if (cardFill && n > nSoup) {                      /* v86: corners onto the bake and welded, then the hole parts */
        const int nc = n - nSoup;
        float* cand = (float*)malloc((size_t)nc * 36);
        n = nSoup;
        if (cand) {
            memcpy(cand, sel + nSoup * 9, (size_t)nc * 36);
            FillPrep28(f, &sg, sel, cand, nc);
            for (int t = 0; t < nc; t++)
                FillTri28(&sg, sel, cand + t * 9, 0, sel, F28_MESH_MAX_TRIS, &n, &f->mFillConf28, &f->mFillOn28);
            free(cand);
        }
        f->mFill28 = n - nSoup;
    }
    LmGridFree(&sg);
    if (f->mOpenWalkway28) {
        n = nSoup + RemoveWalkwayCollision28(sel + nSoup * 9, n - nSoup, F28_MESH_MAX_TRIS - nSoup, &walkwayFaces);
        ShimLog("  fluid[%d] burst %d: opened the colonnade paving to debris (%d collision triangles trimmed)",
                f->fidx, f->bidx, walkwayFaces);
    }
    if (!levelFloor && cardFill && n > nSoup) StitchGround28(f, sel, nSoup, n);
    if (StairSteps28(f, sel, &n, F28_MESH_MAX_TRIS, &nSoup)) f->mSoup28 = nSoup;   /* v89 */
    if (!n && noBake && f->noSafetyPlane28 && !result && !f->mGroundWork28) CardDeferGround28(f, 0);
    MeshKey28* ks = NULL;
    if (!n || !LmMerge(sel, n, &f->mMerged28)
        || !LmGridBuild(&f->mGrid28, sel, n, f->o28x - R - 3.0f, f->o28y - R - 3.0f, f->o28x + R + 3.0f, f->o28y + R + 3.0f, F28_MB_CELL)
        || !(ks = (MeshKey28*)malloc(f->mMerged28.nPoly * sizeof(MeshKey28) + 8))
        || !(f->mOrd28 = (int*)malloc(f->mMerged28.nPoly * sizeof(int) + 4))
        || !(f->mPolyD28 = (float*)malloc(f->mMerged28.nPoly * sizeof(float) + 4))) {
        free(sel); free(ks); free(f->mOrd28); free(f->mPolyD28); f->mOrd28 = NULL; f->mPolyD28 = NULL;
        LmMergedFree(&f->mMerged28); LmGridFree(&f->mGrid28);
        CardWallFree28(f);
        ShimLog("  fluid[%d] burst %d: using %s: %s", f->fidx, f->bidx,
                g_cfgStyle != 2 ? "ray map" : f->noSafetyPlane28 ? "card debris with no safety floor" : "mirrored shapes and safety floor",
                n ? "out of memory for the level triangles" : "no level triangles within reach");
        return 0;
    }
    const int np = f->mMerged28.nPoly;
    MeshOrder28(f, f->mMerged28, ks);
    for (int i = 0; i < np; i++) { f->mOrd28[i] = ks[i].i; f->mPolyD28[i] = ks[i].d; }
    free(ks);
    /* v70: the scene's static boxes / spheres / capsules / convexes within reach, to world */
    if (!f->mShp28 && L && L->nShp && !cardFill && (f->mShp28 = (LvlShape28*)malloc(L->nShp * sizeof(LvlShape28)))) {
        int nv = 0;
        for (int i = 0; i < L->nShp; i++) if (L->shp[i].kind == 5) nv += L->shp[i].nv;
        if (nv) f->mShpV28 = (float*)malloc((size_t)nv * 12);
        int ns = 0, vp = 0;
        for (int i = 0; i < L->nShp; i++) {
            const LvlShape28* s = &L->shp[i];
            if (s->hi[2] < zlo || s->lo[2] > zhi) continue;
            const float ddx = bx < s->lo[0] ? s->lo[0] - bx : bx > s->hi[0] ? bx - s->hi[0] : 0.0f;
            const float ddy = by < s->lo[1] ? s->lo[1] - by : by > s->hi[1] ? by - s->hi[1] : 0.0f;
            if (ddx * ddx + ddy * ddy > R * R) continue;
            if (s->kind == 5 && !f->mShpV28) continue;
            LvlShape28* o = &f->mShp28[ns++];
            *o = *s;
            o->M[9] += off[0]; o->M[10] += off[1];
            o->lo[0] += off[0]; o->hi[0] += off[0]; o->lo[1] += off[1]; o->hi[1] += off[1];
            if (s->kind == 5) {
                for (int k = 0; k < s->nv; k++) {
                    const float* p = L->shpV + (s->v0 + k) * 3; float* q = f->mShpV28 + (vp + k) * 3;
                    q[0] = p[0] + off[0]; q[1] = p[1] + off[1]; q[2] = p[2];
                }
                o->v0 = vp; vp += s->nv;
            }
            f->mShpCount28[s->kind]++;
        }
        f->mNShp28 = ns;
    }
    f->mTri28 = sel; f->mNTri28 = n; f->mTriCut28 = cut;
    const int provisionalActors = f->nRec28;
    f->mDirectGround28 = levelFloor && AddDirectGround28(f, sel, n);
    const bool canUseNativeBake = g_cfgStyle == 2 && g_cfgCardFill && g28CookTriangles &&
        !f->authored28 && !rayGround && !f->mOpenWalkway28 && !levelFloor && (nSoup || L);
    f->mNativeBakeFloor28 = canUseNativeBake && AddNativeBakeFloor28(f, sel, n);
    f->mDirectGround28 |= f->mNativeBakeFloor28;
    int pending = 0;
    for (int i = 0; i < np; i++) {
        const int p = f->mOrd28[i];
        if (f->mDirectGround28 && (!f->mNativeBakeFloor28 || f->mMerged28.poly[p].n[2] >= F28_FILL_NZ)) continue;
        f->mOrd28[pending] = p;
        f->mPolyD28[pending++] = f->mPolyD28[i];
    }
    f->mNPoly28 = pending;
    f->mPolyCur28 = 0;
    if (result && wallsReady && (replaced || f->mNativeBakeFloor28 || (liveFloor && levelFloor))) {
        // Retire the provisional bake once the new ground and faces are ready.
        f->mReplacePrismEnd28 = provisionalActors;
        f->mReplacePrismCur28 = 0;
        f->mReplacePrismFailures28 = f->mPrismFail28;
    }
    f->meshScene28 = si; f->meshHow28 = how; f->meshOff28[0] = off[0]; f->meshOff28[1] = off[1];
    QueryPerformanceCounter(&t1);
    f->mMeshSetupMs28 = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    char lvl[320];
    if (si >= 0) sprintf(lvl, "level triangles of scene[%d] at offset (%.3f, %.3f) (%s)", si, off[0], off[1], LvlHow(how));
    if (si >= 0 && noBake) strcat(lvl, ", all of them: the game baked nothing here (v88)");
    if (si < 0 && f->mRayGround28) strcpy(lvl, "ground from the game's own rays (v89e: no level triangles lined up)");
    else if (si < 0) strcpy(lvl, g_cfgStyle == 2 && nSoup ? (f->mFillHoles28 >= F28_FILL_MIN_HOLE ? "card collision only (holes not filled)" : "card collision only")
                                              : "no registered level triangles");
    ShimLog("  fluid[%d] burst %d: ground = the card's own triangles: %d of the game's PPU bake %d (of %d; %d turned from Y-up) + %s, "
            "%d more (%d already in the bake); %d triangles within %.0f m%s -> %d convex prisms to cook; + %d static shapes (%d box, %d sphere, %d capsule, %d convex) (%.1f ms)",
            f->fidx, f->bidx, nSoup, f->mSoupBake28, f->mSoupAll28, f->mSoupSwap28, lvl, n - nSoup, f->mDup28,
            n, R, cut ? " (more cut)" : "", f->mNPoly28,
            f->mNShp28, f->mShpCount28[2], f->mShpCount28[1], f->mShpCount28[3], f->mShpCount28[5], f->mMeshSetupMs28);
    if (f->mNativeBakeFloor28)
        ShimLog("  fluid[%d] burst %d: native triangle ground from %s%s",
                f->fidx, f->bidx, nSoup ? "GRAW's bake" : "aligned level collision",
                nSoup && L ? " and aligned level collision" : "");
    else if (levelFloor)
        ShimLog("  fluid[%d] burst %d: single level ground surface from %d original triangles (%s)",
                f->fidx, f->bidx, f->mFill28, f->mDirectGround28 ? "native triangle mesh" : "convex fallback");
    else if (cardFill && si >= 0)
        ShimLog("  fluid[%d] burst %d: bake holes filled: %d of %d cells had no bake surface; %d level ground triangles (split where mixed) added, "
                "%d parts left to the bake (same ground), %d dropped (the bake has ground at another height); %d corners put onto the bake, %d welded",
                f->fidx, f->bidx, f->mFillHoles28, f->mFillCells28, f->mFill28, f->mFillOn28, f->mFillConf28, f->mFillSnap28, f->mFillWeld28);
    if (!f->authored28 && g_cfgStyle == 2 && !f->mDirectGround28)
        ShimLog("  fluid[%d] burst %d: native ground unavailable: %s", f->fidx, f->bidx,
                !g_cfgCardFill ? "CardFill disabled" : !g28CookTriangles ? "triangle cooker unavailable" :
                f->mOpenWalkway28 ? "colonnade opening safeguard" : rayGround ? "ground only available from game rays" :
                canUseNativeBake || levelFloor ? "no upward surfaces or native mesh could not be created" :
                "no verified ground mesh");
    return 1;
}


static LONGLONG CardGroundNow28() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

/* A partial scene can align while the shot is starting. Give collision read
 * later a chance to replace the fallback if the current floor needs lifting. */
static bool CardCanRetryNativeGround28(const Burst28* f) {
    return g_cfgStyle == 2 && g_cfgCardFill && g28CookTriangles && f->mesh28 &&
        (!f->mDirectGround28 || f->mNativeBakeFloor28) &&
        !f->authored28 && !f->mOpenWalkway28 && f->mNShp28 >= 3 &&
        f->t28 <= F28_NATIVE_FLOOR_RETRY_S && f->mNativeFloorHarv28 < g_lvlHarvN &&
        (f->snapN28 || f->mFillHoles28 >= F28_FILL_MIN_HOLE);
}

static void CardLateNativeGround28(Burst28* f, LONGLONG start, LONGLONG frequency) {
    int candidates[4];
    const int nc = CardFillCands28(f, candidates, f->mNativeFloorHarv28);
    f->mNativeFloorHarv28 = g_lvlHarvN;
    const LONGLONG deadline = min(g_cardGroundDeadline28, start + frequency / 400);
    int rays = 0;
    for (int i = 0; i < nc && CardGroundNow28() < deadline; i++) {
        float off[2];
        const int si = CardTryShapeOffset28(f, candidates + i, 1, min(deadline, start + frequency / 800), off, &rays);
        if (si < 0 || CardTestPlacement28(f, si, off, deadline) != FloorVerified28) continue;
        CardGroundWork28 fit = {};
        fit.chosen = si; fit.how = 6;
        fit.off[0] = off[0]; fit.off[1] = off[1];
        fit.verifiedLiveFloor = true;
        MeshFree28(f);
        f->mesh28 = MeshBegin28(f, &fit);
        if (f->mDirectGround28 && !f->mNativeBakeFloor28) {
            if (f->gok28) memset(f->gok28, 0, f->max28);
            if (f->drawFloor28)
                memset(f->drawFloor28, 0, sizeof(DrawFloorCell28) * F28_DRAW_FLOOR_GRID * F28_DRAW_FLOOR_GRID);
            f->mNativeLate28 = true;
            ShimLog("  fluid[%d] burst %d: native ground replaced fallback from newly loaded level collision",
                    f->fidx, f->bidx);
        }
        return;
    }
}

static void CardGroundStep28(Burst28* f) {
    if (f->noSafetyPlane28 && f->mNoBake28 && !f->mesh28 && !f->mGroundWork28 &&
        f->noPlaneHarvest28 >= 0 && f->noPlaneHarvest28 != g_lvlHarvN && f->t28 < F28_EMPTY_BAKE_RETRY_S) {
        f->noPlaneHarvest28 = -1;
        CardDeferGround28(f, 0);
    }
    CardGroundWork28* w = f->mGroundWork28;
    if (!w && !CardCanRetryNativeGround28(f)) return;
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    const LONGLONG start = CardGroundNow28();
    if (!g_cardGroundDeadline28) g_cardGroundDeadline28 = start + fq.QuadPart / 400;   /* 2.5 ms per scene fetch */
    if (start >= g_cardGroundDeadline28) return;
    if (!w) { CardLateNativeGround28(f, start, fq.QuadPart); return; }
    ++w->ticks;
    // Give the requested fetch one tick before starting a wide ray survey.
    if (w->ticks == 1 && f->mRequestedGroundRead28 && w->shapeHarvest == g_lvlHarvN) return;
    if (w->stage != CardApply && f->mNShp28 >= 3 && w->shapeHarvest != g_lvlHarvN) {
        w->shapeHarvest = g_lvlHarvN;
        int candidates[4];
        const int nc = CardFillCands28(f, candidates);
        float off[2];
        const LONGLONG sliceEnd = start + fq.QuadPart / 800;
        const int matched = CardTryShapeOffset28(f, candidates, nc, min(sliceEnd, g_cardGroundDeadline28), off, &w->rays);
        if (matched >= 0) CardUseOffset28(w, matched, off, 6);
    }
    const int H = CARD_GROUND_H, W = CARD_GROUND_W;
    bool keepGoing = true;
    while (keepGoing && w->stage != CardApply && CardGroundNow28() < g_cardGroundDeadline28) {
        switch (w->stage) {
        case CardSampleNear: {
            if (w->cursor >= g_nCells28) {
                CardCandidates28(f, w, 0);
                if (w->ns >= F28_FILL_MIN_INL) w->stage = CardCheckOffsets;
                else if (!f->authored28 && f->mFillHoles28 >= F28_FILL_MIN_HOLE) w->stage = CardSampleGrid;
                else w->stage = CardApply;
                w->cursor = 0;
                break;
            }
            const Cell28& cell = g_cells28[w->cursor++];
            const float z = CardGroundRay28(f, cell.dx, cell.dy);
            w->rays++;
            CardAddSample28(w, f, cell.dx, cell.dy, z);
            const int x = (int)cell.dx, y = (int)cell.dy;
            if (x == cell.dx && y == cell.dy && abs(x) <= H && abs(y) <= H) {
                const int i = (y + H) * W + x + H;
                w->sampled[i] = 1; w->heights[i] = z;
            }
            break;
        }
        case CardCheckOffsets:
            CardCheckOffset28(f, w);
            break;
        case CardFitWide:
            keepGoing = CardWideStep28(f, w);
            break;
        case CardSampleFar: {
            const int width = 2 * H;
            if (w->cursor >= width * width || w->ns >= CARD_MAX_SAMPLES) {
                w->hasFarSamples = true; w->stage = CardFitWide;
                break;
            }
            const int i = w->cursor++;
            const float dx = i % width - H + 0.5f, dy = i / width - H + 0.5f, r2 = dx * dx + dy * dy;
            if (r2 > 49.0f && r2 <= 196.0f) {
                CardAddSample28(w, f, dx, dy, CardGroundRay28(f, dx, dy));
                w->rays++;
            }
            break;
        }
        case CardSampleGrid: {
            if (!w->retried && w->ns >= F28_FILL_MIN_INL && g_lvlHarvN > w->lastHarvest) {
                CardCandidates28(f, w, w->lastHarvest);
                if (w->nc) {
                    w->retried = true; w->stage = CardCheckOffsets;
                    break;
                }
            }
            if (w->cursor >= CARD_GROUND_POINTS) {
                w->stage = CardApply;
                break;
            }
            const int i = w->cursor++;
            if (w->sampled[i]) break;
            const float dx = (float)(i % W - H), dy = (float)(i / W - H);
            w->heights[i] = -1e30f;
            if (dx * dx + dy * dy <= (H + 1.5f) * (H + 1.5f)) {
                w->heights[i] = CardGroundRay28(f, dx, dy);
                w->rays++; w->gridRays++;
            }
            w->sampled[i] = 1;
            break;
        }
        case CardWaitScene:
            if (w->retried || w->ticks > F28_NOBAKE_RETRY) w->stage = CardApply;
            else if (g_lvlHarvN > w->lastHarvest) {
                CardCandidates28(f, w, w->lastHarvest);
                if (w->nc) { w->retried = true; w->stage = CardCheckOffsets; }
            }
            keepGoing = false;
            break;
        default: break;
        }
    }

    const LONGLONG afterWork = CardGroundNow28();
    const double slice = (afterWork - start) * 1000.0 / fq.QuadPart;
    w->maxSliceMs = fmax(w->maxSliceMs, slice);
    if (w->stage != CardApply || afterWork >= g_cardGroundDeadline28) return;

    const bool useFit = w->chosen == LVL_KEEP
        ? g_lvlKeepScene && g_lvl[LVL_KEEP].tri && g_lvl[LVL_KEEP].harvN == w->chosenHarvest &&
          g_lvlKeepOff[0] == w->off[0] && g_lvlKeepOff[1] == w->off[1]
        : w->chosen >= 0 && CardSceneCurrent28(w->chosen, w->chosenHarvest);
    if (w->chosen >= 0 && !useFit && !w->floorOnly && !f->authored28 && f->mFillHoles28 >= F28_FILL_MIN_HOLE) {
        BakeFloorFree28(w->bakeFloor);
        w->bakeFloor = NULL;
        w->chosen = -1; w->cursor = 0; w->stage = CardSampleGrid;
        return;
    }
    // Verify deferred fits before releasing any existing ground. A newer
    // harvest can still interrupt the grid fallback on the next tick.
    if (useFit && !w->checkedFloor && !f->authored28 && !f->mOpenWalkway28) {
        const CardFloorTest28 test = CardTestPlacement28(f, w->chosen, w->off, g_cardGroundDeadline28);
        if (test == FloorTimeout28 && !w->retriedFloor) {
            w->retriedFloor = true;
            return;  // retry with a full work slice
        }
        if (test == FloorConflict28 || test == FloorTimeout28) {
            w->chosen = -1;
            w->cursor = 0;
            w->stage = f->mFillHoles28 >= F28_FILL_MIN_HOLE ? CardSampleGrid : CardWaitScene;
            return;
        }
        w->checkedFloor = true;
        w->verifiedLiveFloor = test == FloorVerified28 && w->chosen < LVL_KEEP && g28CookTriangles;
        if (CardGroundNow28() >= g_cardGroundDeadline28) return;
    }
    if (useFit && !w->floorOnly && !w->verifiedLiveFloor && !w->bakeFloor)
        w->bakeFloor = BakeFloorBegin28(f, f->mTri28, f->mSoup28);
    if (useFit && w->bakeFloor) {
        const int before = w->bakeFloor->rays;
        const bool done = BakeFloorStep28(*w->bakeFloor, g_lvl[w->chosen], w->off, g_cardGroundDeadline28);
        w->rays += w->bakeFloor->rays - before;
        const double workMs = (CardGroundNow28() - start) * 1000.0 / fq.QuadPart;
        w->maxSliceMs = fmax(w->maxSliceMs, workMs);
        if (!done || CardGroundNow28() >= g_cardGroundDeadline28) return;
    }
    const LONGLONG applyStart = CardGroundNow28();
    const bool useGrid = w->chosen < 0 && !f->authored28 && w->cursor == CARD_GROUND_POINTS;
    const bool needsMesh = useFit && (!w->floorOnly || (w->bakeFloor && w->bakeFloor->removed));
    if (needsMesh || useGrid) {
        if (f->mesh28) MeshFree28(f);
        f->mesh28 = MeshBegin28(f, w);
        if (f->mesh28 && f->frz28 && !f->mNativeFluidRefresh28) {
            memset(f->frz28, 0, f->max28);
            memset(f->slowT28, 0, f->max28 * sizeof(float));
        }
    }
    const double applyMs = (CardGroundNow28() - applyStart) * 1000.0 / fq.QuadPart;
    ShimLog("  fluid[%d] burst %d: deferred ground setup over %d ticks, %d game rays, "
            "largest work slice %.2f ms, mesh build %.2f ms",
            f->fidx, f->bidx, w->ticks, w->rays, w->maxSliceMs, applyMs);
    f->mGroundWork28 = NULL;
    CardGroundFree28(w);
}


/* First triangle under (wx, wy) along the cells' own ray (mTop28 down to rayBot28). */
static int MeshDownZ28(Burst28* f, float wx, float wy, float* z) {
    const float p0[3] = { wx, wy, f->mTop28 }, p1[3] = { wx, wy, f->rayBot28 };
    float t;
    if (LmRaySeg(&f->mGrid28, f->mTri28, p0, p1, 0.0f, &t) < 0) return 0;
    *z = f->mTop28 + (f->rayBot28 - f->mTop28) * t;
    return 1;
}
/* A map cell whose first ray hit (hit = 0: missed) is on the triangles needs no box. */
/* v70: a world point on one of the burst's copied static shapes. */
static int MeshOnShape28(const Burst28* f, float x, float y, float z) {
    const float p[3] = { x, y, z };
    for (int i = 0; i < f->mNShp28; i++) if (LvlShapeHas(&f->mShp28[i], p, F28_SHAPE_TOL)) return 1;
    return 0;
}
static int MeshHasSurface28(Burst28* f, float wx, float wy, float z) {
    if (!f->mesh28) return 0;
    const float p0[3] = { wx, wy, z + F28_MESH_TOL }, p1[3] = { wx, wy, z - F28_MESH_TOL };
    float t;
    return LmRaySeg(&f->mGrid28, f->mTri28, p0, p1, 0.0f, &t) >= 0 || MeshOnShape28(f, wx, wy, z);
}
static int MeshCellCovered28(Burst28* f, float dx, float dy, int idx, int hit, float hz) {
    if (!f->mesh28) return 0;
    float mz;
    const int has = MeshDownZ28(f, f->o28x + dx, f->o28y + dy, &mz);
    int cov = has && (!hit || fabsf(mz - hz) <= F28_MESH_TOL), onShape = 0;
    if (!cov && hit && MeshOnShape28(f, f->o28x + dx, f->o28y + dy, hz)) cov = onShape = 1;   /* v70: a car, a post... */
    if (!cov) { f->mMeshMiss28++; return 0; }
    if (!hit) hz = mz;
    /* 3 for a shape's top: never rechecked, and not a ground sample for the offset fits */
    f->cellHas28[idx] = hit && !onShape ? 1 : 3; f->cellTop28[idx] = hz;
    if (onShape) f->mShpCells28++;
    if (dx == 0.0f && dy == 0.0f) f->mSurf28 = hz <= f->mBlastZ28 + 0.55f ? hz : f->mFloor28;
    f->mMeshCells28++;
    g_cell28 = -1;
    return 1;
}
/* A wall ray hit (world) with the triangles within 10 cm along the ray. */
static int MeshCoversWall28(Burst28* f, float px, float py, float z, float ux, float uy) {
    const float p0[3] = { px - ux * 0.1f, py - uy * 0.1f, z }, p1[3] = { px + ux * 0.1f, py + uy * 0.1f, z };
    float t;
    if (LmRaySeg(&f->mGrid28, f->mTri28, p0, p1, 0.0f, &t) >= 0) return 1;
    if (MeshOnShape28(f, px, py, z)) { f->mShpWalls28++; return 1; }            /* v70 */
    return 0;
}

/* A cooked convex piece from np points (local Y-up); c/h/rot = its oriented box. */
static int AddPrism28(Burst28* f, const float* pts, int np, const float c[3], const float h[3],
                      const float* rot, bool kinematic = false) {
    if (!g28Cook) return 0;
    BYTE cd[0x1C]; ZeroMemory(cd, sizeof(cd));
    U28(cd, 0x00) = np; U28(cd, 0x08) = 12; U28(cd, 0x10) = (DWORD)pts; U28(cd, 0x18) = 0x4;   /* NX_CF_COMPUTE_CONVEX */
    void* mesh = NULL;
    Mem28Stream st;
    Sdk28Ready();
    EnterCriticalSection(&g28SdkLock);
    __try {
        if (g28Cook(cd, &st)) mesh = ((PFN28_Make)VT28(g28Sdk, 18))(g28Sdk, NULL, &st);   /* createConvexMesh */
    } __except(EXCEPTION_EXECUTE_HANDLER) { mesh = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    if (!mesh) return 0;
    static Box28Desc d;                              /* reused as the convex shape desc */
    static const float I[9] = { 1,0,0, 0,1,0, 0,0,1 };
    d.type = 5;
    memcpy(d.localPose, I, 36); d.localPose[9] = d.localPose[10] = d.localPose[11] = 0.0f;
    d.shapeFlags = 8; d.group = 0; d.materialIndex = 0; d.ccdSkeleton = NULL;
    d.density = 1.0f; d.mass = -1.0f; d.skinWidth = -1.0f; d.userData = NULL; d.name = NULL;
    ZeroMemory(d.groupsMask, sizeof(d.groupsMask)); d.nonInteractingCompartmentTypes = 0;
    *(void**)&d.dims[0] = mesh;                       /* meshData  @0x6C */
    *(DWORD*)&d.dims[1] = 0;                          /* meshFlags @0x70 */
    return AddActor28(f, &d, c, h, rot, mesh, NULL, 0.0f, false, kinematic);
}
/* One polygon as a prism: its corners, and the same pushed T into the surface. */
static int MeshPrism28(Burst28* f, const LmPoly* P, const float* V, bool kinematic = false) {
    const float* n = P->n;
    float c[3] = { 0, 0, 0 }, ztop = -1e30f;
    for (int k = 0; k < P->nv; k++) {
        const float* p = V + P->v[k] * 3;
        c[0] += p[0] / P->nv; c[1] += p[1] / P->nv; c[2] += p[2] / P->nv;
        if (p[2] > ztop) ztop = p[2];
    }
    float T = F28_MESH_DEPTH, t;                        /* less where the object is thinner */
    const float p0[3] = { c[0] - n[0] * 0.002f, c[1] - n[1] * 0.002f, c[2] - n[2] * 0.002f };
    const float p1[3] = { c[0] - n[0] * (F28_MESH_DEPTH + 0.01f), c[1] - n[1] * (F28_MESH_DEPTH + 0.01f), c[2] - n[2] * (F28_MESH_DEPTH + 0.01f) };
    if (LmRaySeg(&f->mGrid28, f->mTri28, p0, p1, 0.0f, &t) >= 0) {
        T = 0.002f + (F28_MESH_DEPTH + 0.008f) * t - 0.005f;
        if (T < 0.03f) T = 0.03f; if (T > F28_MESH_DEPTH) T = F28_MESH_DEPTH;
    }
    float pts[LM_MAXV * 2 * 3];
    const float nl[3] = { n[0], n[2], n[1] };                         /* world Z-up -> local Y-up */
    for (int k = 0; k < P->nv; k++) {
        const float* p = V + P->v[k] * 3;
        float* a = pts + k * 3, *b = pts + (P->nv + k) * 3;
        a[0] = p[0] - f->o28x; a[1] = p[2] - f->o28z; a[2] = p[1] - f->o28y;
        b[0] = a[0] - nl[0] * T; b[1] = a[1] - nl[1] * T; b[2] = a[2] - nl[2] * T;
    }
    const int np = P->nv * 2;
    float ax[3][3];                                      /* oriented box: an edge, the normal, their cross */
    memcpy(ax[1], nl, 12);
    {
        float e[3] = { pts[3] - pts[0], pts[4] - pts[1], pts[5] - pts[2] };
        const float d = e[0] * nl[0] + e[1] * nl[1] + e[2] * nl[2];
        e[0] -= d * nl[0]; e[1] -= d * nl[1]; e[2] -= d * nl[2];
        float l = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
        if (l < 1e-6f) { e[0] = nl[1]; e[1] = -nl[0]; e[2] = 0.0f; l = sqrtf(e[0] * e[0] + e[1] * e[1]); if (l < 1e-6f) { e[0] = 1.0f; e[1] = 0.0f; l = 1.0f; } }
        ax[0][0] = e[0] / l; ax[0][1] = e[1] / l; ax[0][2] = e[2] / l;
    }
    ax[2][0] = ax[0][1] * ax[1][2] - ax[0][2] * ax[1][1];
    ax[2][1] = ax[0][2] * ax[1][0] - ax[0][0] * ax[1][2];
    ax[2][2] = ax[0][0] * ax[1][1] - ax[0][1] * ax[1][0];
    float rot[9], cc[3] = { 0, 0, 0 }, hh[3];
    for (int a = 0; a < 3; a++) {
        float lo = 1e30f, hi = -1e30f;
        for (int k = 0; k < np; k++) {
            const float d = pts[k * 3] * ax[a][0] + pts[k * 3 + 1] * ax[a][1] + pts[k * 3 + 2] * ax[a][2];
            if (d < lo) lo = d; if (d > hi) hi = d;
        }
        hh[a] = 0.5f * (hi - lo);
        const float mid = 0.5f * (hi + lo);
        cc[0] += ax[a][0] * mid; cc[1] += ax[a][1] * mid; cc[2] += ax[a][2] * mid;
        rot[a] = ax[a][0]; rot[3 + a] = ax[a][1]; rot[6 + a] = ax[a][2];
    }
    g_kind28 = 0; g_cell28 = -3;         /* static; never rebuilt by the recheck */
    g_noSBox28 = n[2] > 0.7f && ztop <= f->mFloor28 + 0.05f;
    const int ok = AddPrism28(f, pts, np, cc, hh, rot, kinematic);
    g_noSBox28 = 0; g_cell28 = -1;
    return ok;
}
/* v70: the copied static shapes as static actors in this burst's scene (local Y-up).
 * The game's rotation R (Z-up, row-major) becomes P R P^T with P swapping Y and Z, so a
 * box's half sizes swap the same way; a capsule's axis (its Y) then sits in column Z and
 * is turned back into column Y; a convex is re-cooked from its posed points. */
static void MeshShapes28(Burst28* f) {
    static const int q[3] = { 0, 2, 1 };
    static const float I[9] = { 1,0,0, 0,1,0, 0,0,1 };
    g_kind28 = 0; g_cell28 = -1; g_noSBox28 = 0;   /* mirrored shapes survive a ground rebuild */
    for (int i = 0; i < f->mNShp28; i++) {
        const LvlShape28* s = &f->mShp28[i];
        float rot[9], c[3], h[3];
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) rot[a * 3 + b] = s->M[q[a] * 3 + q[b]];
        c[0] = s->M[9] - f->o28x; c[1] = s->M[11] - f->o28z; c[2] = s->M[10] - f->o28y;
        int ok = 0;
        g_noSBox28 = s->hi[2] <= f->mFloor28 + 0.05f;           /* ground-level slab: as a flat prism */
        if (s->kind == 2) {
            h[0] = s->d[0]; h[1] = s->d[2]; h[2] = s->d[1];
            ok = AddBox28(f, c, h, rot);
        } else if (s->kind == 1 || s->kind == 3) {
            Box28Desc* d = &g_box28;
            if (s->kind == 3)
                for (int r = 0; r < 3; r++) { const float y = rot[r * 3 + 1]; rot[r * 3 + 1] = rot[r * 3 + 2]; rot[r * 3 + 2] = -y; }
            const int cap = s->kind == 3 && s->d[1] > 0.001f;
            d->type = cap ? 3 : 1;
            memcpy(d->localPose, cap ? rot : I, 36);
            d->localPose[9] = c[0]; d->localPose[10] = c[1]; d->localPose[11] = c[2];
            d->shapeFlags = 8; d->group = 0; d->materialIndex = 0; d->ccdSkeleton = NULL;
            d->density = 1.0f; d->mass = -1.0f; d->skinWidth = -1.0f; d->userData = NULL; d->name = NULL;
            ZeroMemory(d->groupsMask, sizeof(d->groupsMask)); d->nonInteractingCompartmentTypes = 0;
            d->dims[0] = s->d[0];
            if (cap) { d->dims[1] = s->d[1]; *(DWORD*)&d->dims[2] = 0; } else { d->dims[1] = 0.0f; d->dims[2] = 0.0f; }
            h[0] = h[2] = s->d[0]; h[1] = s->d[0] + (cap ? 0.5f * s->d[1] : 0.0f);
            ok = AddActor28(f, d, c, h, cap ? rot : I, NULL, NULL, 0.0f);
        } else if (s->kind == 5 && s->nv >= 4 && s->nv <= LVL_MAX_CVX_PTS) {
            float pts[LVL_MAX_CVX_PTS * 3], lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
            for (int k = 0; k < s->nv; k++) {
                const float* p = f->mShpV28 + (s->v0 + k) * 3; float* o = pts + k * 3;
                o[0] = p[0] - f->o28x; o[1] = p[2] - f->o28z; o[2] = p[1] - f->o28y;
                for (int a = 0; a < 3; a++) { if (o[a] < lo[a]) lo[a] = o[a]; if (o[a] > hi[a]) hi[a] = o[a]; }
            }
            for (int a = 0; a < 3; a++) { c[a] = 0.5f * (lo[a] + hi[a]); h[a] = 0.5f * (hi[a] - lo[a]); }
            ok = AddPrism28(f, pts, s->nv, c, h, I);
        }
        if (ok) f->mShpAdded28++; else f->mShpFail28++;
    }
    g_cell28 = -1; g_noSBox28 = 0;
}

/* Cook prisms nearest first, until budgetMs is used or the next is beyond maxDist. */
/* Accept only a near match to this level face in the live game's collision
 * queries. The rays validate the vertices we got from GRAW; they add no geometry. */
static bool CardWallMatch28(const float p[3], const float faceNormal[3]) {
    float q[3], n[3];
    if (fabsf(faceNormal[2]) >= F28_FILL_NZ) {
        const auto saved = g_slotMask;
        g_slotMask = F28_GROUND_SLOT | F28_LOS_SLOT;
        const bool hit = GrawRaySeg(p[0], p[1], p[2] + 0.15f, p[0], p[1], p[2] - 0.15f, q, n) != 0;
        g_slotMask = saved;
        if (!hit || fabsf(q[2] - p[2]) > 0.015f) return false;
        const float dot = n[0] * faceNormal[0] + n[1] * faceNormal[1] + n[2] * faceNormal[2];
        return (faceNormal[2] < 0.0f ? fabsf(dot) : dot) > 0.9f;
    }
    const float xy = sqrtf(faceNormal[0] * faceNormal[0] + faceNormal[1] * faceNormal[1]);
    const float nx = faceNormal[0] / xy, ny = faceNormal[1] / xy;
    return WallRay28(p[0] + nx * 0.15f, p[1] + ny * 0.15f,
                     p[0] - nx * 0.15f, p[1] - ny * 0.15f, p[2], q, n)
        && n[0] * nx + n[1] * ny > 0.85f
        && fabsf((q[0] - p[0]) * nx + (q[1] - p[1]) * ny) <= 0.035f;
}

static bool CardWallCovered28(const Burst28* f, const float p[3], const float n[3]) {
    const float a[3] = {p[0] + 0.05f * n[0], p[1] + 0.05f * n[1], p[2] + 0.05f * n[2]};
    const float b[3] = {p[0] - 0.05f * n[0], p[1] - 0.05f * n[1], p[2] - 0.05f * n[2]};
    float t;
    const int hit = LmRaySeg(&f->mGrid28, f->mTri28, a, b, 0.0f, &t);
    if (hit < 0 || hit >= f->mSoup28) return false;
    float baked[3];
    LmNormal(f->mTri28 + hit * 9, baked);
    return fabsf(n[0] * baked[0] + n[1] * baked[1] + n[2] * baked[2]) > 0.97f;
}

static void CardWallCookNext28(Burst28* f) {
    CardWallWork28* w = f->mWallWork28;
    const LmPoly& P = w->mesh.poly[w->order[w->next++].i];
    float center[3] = {};
    for (int i = 0; i < P.nv; i++) {
        const float* v = w->mesh.vert + P.v[i] * 3;
        for (int k = 0; k < 3; k++) center[k] += v[k] / P.nv;
    }
    /* Check the middle and up to four distributed points just inside the face. */
    const int corners = min(4, P.nv);
    float sample[5][3];
    memcpy(sample[0], center, 12);
    bool covered = CardWallCovered28(f, center, P.n);
    for (int i = 0; i < corners; i++) {
        const float* v = w->mesh.vert + P.v[i * P.nv / corners] * 3;
        for (int k = 0; k < 3; k++) sample[i + 1][k] = v[k] * 0.85f + center[k] * 0.15f;
        covered = covered && CardWallCovered28(f, sample[i + 1], P.n);
    }
    if (covered) {
        w->covered++;
        return;
    }
    for (int i = 0; i <= corners; i++) {
        if (!CardWallMatch28(sample[i], P.n)) {
            w->rejected++;
            return;
        }
    }
    // A zero-restitution hit on a short upright face can send every fleck
    // along the same tangent well past its end. A stationary kinematic
    // face uses the existing chunk rebound while keeping its exact position.
    bool rebound = false;
    if (f->mDirectGround28 && !f->mNativeBakeFloor28 && g_cfgChunkBounce > 0.0f && fabsf(P.n[2]) < 0.15f) {
        float alongMin = 1e6f, alongMax = -1e6f, low = 1e6f, high = -1e6f;
        for (int i = 0; i < P.nv; i++) {
            const float* v = w->mesh.vert + P.v[i] * 3;
            const float along = (v[0] - center[0]) * P.n[1] - (v[1] - center[1]) * P.n[0];
            alongMin = fminf(alongMin, along); alongMax = fmaxf(alongMax, along);
            low = fminf(low, v[2]); high = fmaxf(high, v[2]);
        }
        rebound = alongMax - alongMin <= 1.2f && high - low >= 0.45f;
    }
    if (P.n[2] <= -F28_FILL_NZ && g28CookTriangles) {
        // Keep the roof at its recorded height on both sides. A prism would
        // add an extra surface above it. The game's downward rays confirmed it.
        float faces[(LM_MAXV - 2) * 18];
        int n = 0;
        const float* a = w->mesh.vert + P.v[0] * 3;
        for (int i = 1; i + 1 < P.nv; i++) {
            const float* b = w->mesh.vert + P.v[i] * 3;
            const float* c = w->mesh.vert + P.v[i + 1] * 3;
            StairPut28(faces, &n, a, b, c, P.n);
            const float reverse[3] = {-P.n[0], -P.n[1], -P.n[2]};
            StairPut28(faces, &n, a, b, c, reverse);
        }
        if (AddDirectGround28(f, faces, n)) w->cooked++;
        else w->failed++;
    } else if (MeshPrism28(f, &P, w->mesh.vert, rebound)) w->cooked++;
    else w->failed++;
}

/* A running 2.8.3 fluid does not pick up a triangle mesh added to its scene.
 * Refresh after cooking and before retiring the provisional floor. Transfer
 * the live positions, velocities and remaining lifetimes to the new fluid. */
static bool RefreshNativeFluid28(Burst28* f) {
    struct Particle {
        float position[3], velocity[3], life;
        DrawFall28 fall;
        bool held;
        float anchor[3];
        SettledMotion28 motion;
    };
    const DWORD live = min(f->n28, f->max28);
    Particle* particles = live ? (Particle*)Alloc28(live * sizeof(Particle) + f->max28) : NULL;
    if (live && !particles) return false;
    BYTE* seen = live ? (BYTE*)(particles + live) : NULL;
    bool mapped = f->id28 && U28(f->fluidDesc28, 0xE8) == (DWORD)f->id28;
    DWORD count = 0;
    for (DWORD i = 0; i < live; i++) {
        const float life = f->lifeOut28[i];
        if (!(life > 0.0f)) continue;
        Particle& p = particles[count++];
        memcpy(p.position, f->pos28 + i * 3, 12);
        memcpy(p.velocity, f->vel28 + i * 3, 12);
        p.life = life;
        if (!mapped || f->id28[i] >= f->max28 || seen[f->id28[i]]) {
            mapped = false;
            continue;
        }
        const unsigned id = f->id28[i];
        seen[id] = 1;
        if (f->drawFall28) p.fall = f->drawFall28[id];
        if (f->frz28 && f->frz28[id] && f->fp28 && f->settledMotion28) {
            p.held = true;
            memcpy(p.anchor, f->fp28 + id * 3, sizeof(p.anchor));
            p.motion = f->settledMotion28[id];
        }
    }
    BYTE pd[0x40] = {};
    U28(pd, 0x00) = (DWORD)&count;
    if (count) {
        U28(pd, 0x04) = (DWORD)&particles[0].position;
        U28(pd, 0x08) = (DWORD)&particles[0].velocity;
        U28(pd, 0x0C) = (DWORD)&particles[0].life;
        U28(pd, 0x20) = U28(pd, 0x24) = U28(pd, 0x28) = sizeof(Particle);
    }
    void* replacement = NULL;
    bool ready = false;
    const char* gpuWhy = NULL;
    if (g_cfgGpu) {   /* v120: late native ground can move a burst onto the GPU, other ground off it */
        gpuWhy = GpuGroundFallback28(f);
        if (gpuWhy) U28(f->fluidDesc28, 0x13C) &= ~F28_FLUID_HARDWARE;
        else U28(f->fluidDesc28, 0x13C) |= F28_FLUID_HARDWARE;
    }
    f->n28 = 0;  // only accept a fresh writeback, never the old fluid's rows
    __try {
        replacement = CreateFluidWithFallback28(f->scene28, f->fluidDesc28);
        if (replacement && (!count || ((PFN28_Add)VT28(replacement, 5))(replacement, NULL, pd, 0) == count)) {
            ((PFN28_Release)VT28(f->scene28, 127))(f->scene28, NULL, f->fluid28);
            f->fluid28 = replacement;
            ready = true;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {}
    if (replacement && !ready) {
        __try { ((PFN28_Release)VT28(f->scene28, 127))(f->scene28, NULL, replacement); }
        __except(EXCEPTION_EXECUTE_HANDLER) {}
    }
    if (!ready) {
        f->n28 = live;
        if (particles) HeapFree(GetProcessHeap(), 0, particles);
        return false;
    }
    const bool wasGpu = f->gpu28;
    f->gpu28 = (U28(f->fluidDesc28, 0x13C) & F28_FLUID_HARDWARE) != 0;
    if (g_cfgGpu && wasGpu != f->gpu28)
        ShimLog("  fluid[%d] burst %d: debris fluid moved to the %s%s%s", f->fidx, f->bidx, f->gpu28 ? "GPU" : "CPU",
                gpuWhy ? ": " : "", gpuWhy ? gpuWhy : "");
    // addParticles on an empty 2.8.3 fluid writes the new IDs immediately, in
    // seed order, before the first step sorts rows. Verify each row first.
    mapped = mapped && f->n28 == count;
    if (seen) memset(seen, 0, f->max28);
    for (DWORD i = 0; mapped && i < count; ++i) {
        const unsigned id = f->id28[i];
        const Particle& p = particles[i];
        if (id >= f->max28 || seen[id] || p.life != f->lifeOut28[i] ||
            memcmp(p.position, f->pos28 + i * 3, sizeof(p.position)) ||
            memcmp(p.velocity, f->vel28 + i * 3, sizeof(p.velocity))) mapped = false;
        else seen[id] = 1;
    }
    // Discard samples of the old surface, but carry verified draw positions
    // through the change so a lower sample starts a fall instead of a jump.
    if (f->gok28) memset(f->gok28, 0, f->max28);
    if (f->drawFloor28)
        memset(f->drawFloor28, 0, sizeof(DrawFloorCell28) * F28_DRAW_FLOOR_GRID * F28_DRAW_FLOOR_GRID);
    if (f->frz28) memset(f->frz28, 0, f->max28);
    if (f->slowT28) memset(f->slowT28, 0, f->max28 * sizeof(*f->slowT28));
    if (f->drawFall28) memset(f->drawFall28, 0, f->max28 * sizeof(*f->drawFall28));
    for (DWORD i = 0; mapped && i < count; ++i) {
        const unsigned id = f->id28[i];
        const Particle& p = particles[i];
        if (f->drawFall28) f->drawFall28[id] = p.fall;
        if (p.held) {
            f->frz28[id] = 2;
            memcpy(f->fp28 + id * 3, p.anchor, sizeof(p.anchor));
            f->settledMotion28[id] = p.motion;
        }
    }
    if (particles) HeapFree(GetProcessHeap(), 0, particles);
    ShimLog("  fluid[%d] burst %d: refreshed native triangle collision with %lu live particles%s",
            f->fidx, f->bidx, count, !count || mapped ? "" : " (ID mapping unverified, draw history cleared)");
    return true;
}

static void MeshStep28(Burst28* f, double budgetMs, float maxDist) {
    const int shapes = f->mNShp28 && !f->mShpAdded28 && !f->mShpFail28;
    if (!shapes && f->mPolyCur28 >= f->mNPoly28 && !CardWallPending28(f, maxDist) &&
        f->mReplacePrismCur28 >= f->mReplacePrismEnd28 && !f->mNativeFluidRefresh28) return;
    LARGE_INTEGER t0, t, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    if (shapes) MeshShapes28(f);                          /* v70: first, all at once */
    int did = 0;
    for (;;) {
        const bool mesh = f->mPolyCur28 < f->mNPoly28 && f->mPolyD28[f->mPolyCur28] <= maxDist;
        const bool wall = CardWallPending28(f, maxDist);
        if (!mesh && !wall) break;
        if (did) {
            QueryPerformanceCounter(&t);
            if ((t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart >= budgetMs) break;
        }
        did = 1;
        if (wall && (!mesh || f->mWallWork28->order[f->mWallWork28->next].d < f->mPolyD28[f->mPolyCur28])) {
            CardWallCookNext28(f);
        } else {
            const LmPoly* P = &f->mMerged28.poly[f->mOrd28[f->mPolyCur28++]];
            if (MeshPrism28(f, P, f->mMerged28.vert)) f->mPrisms28++; else f->mPrismFail28++;
        }
    }
    CardWallWork28* w = f->mWallWork28;
    if (w && w->next == w->mesh.nPoly) {
        ShimLog("  fluid[%d] burst %d: verified static faces: %d colliders added from game geometry, "
                "%d already baked, %d not confirmed by game rays, %d failed to cook",
                f->fidx, f->bidx, w->cooked, w->covered, w->rejected, w->failed);
        if (w->failed) f->mReplacePrismCur28 = f->mReplacePrismEnd28;
        CardWallFree28(f);
    }
    if (f->mNativeFluidRefresh28 && !f->mWallWork28 && f->mPolyCur28 >= f->mNPoly28) {
        f->mNativeFluidRefresh28 = false;
        if (!RefreshNativeFluid28(f)) {
            f->mReplacePrismCur28 = f->mReplacePrismEnd28;
            ShimLog("  fluid[%d] burst %d: could not refresh native triangle collision", f->fidx, f->bidx);
        }
    }
    if (!f->mWallWork28 && f->mPolyCur28 >= f->mNPoly28 && f->mReplacePrismCur28 < f->mReplacePrismEnd28) {
        if (f->mPrismFail28 != f->mReplacePrismFailures28)
            f->mReplacePrismCur28 = f->mReplacePrismEnd28;
        // Keep the provisional floor until the replacement is cooked.
        while (f->mReplacePrismCur28 < f->mReplacePrismEnd28) {
            QueryPerformanceCounter(&t);
            if ((t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart >= budgetMs) break;
            SBox28& old = f->rec28[f->mReplacePrismCur28++];
            if (old.cell != -3 || !old.actor) continue;
            __try {
                ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, old.actor);
                f->mBoxes28--;
                QueueMesh28(old.mesh, old.triangleMesh);
                old.actor = old.mesh = NULL;
                old.cell = -2;
            } __except(EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (f->mReplacePrismCur28 == f->mReplacePrismEnd28 &&
            f->mPrismFail28 == f->mReplacePrismFailures28 && f->frz28) {
            // A provisional surface could still have held a fleck at the refresh.
            for (unsigned id = 0; id < f->max28; ++id) if (f->frz28[id]) f->frz28[id] = 2;
            memset(f->slowT28, 0, f->max28 * sizeof(float));
        }
    }
    QueryPerformanceCounter(&t);
    f->mPrismMs28 += (t.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    f->mPrismFrames28++;
    if (f->mPolyCur28 >= f->mNPoly28 && !f->mPrismDone28) {
        f->mPrismDone28 = 1;
        ShimLog("  fluid[%d] burst %d: level-triangle ground done: %d prisms (%d triangles merged into %d convex polygons%s), "
                "%d static shapes%s, %.1f ms over %d frames%s", f->fidx, f->bidx, f->mPrisms28, f->mNTri28, f->mNPoly28,
                f->mTriCut28 ? ", some cut: too many" : "", f->mShpAdded28, f->mShpFail28 ? " (some FAILED)" : "",
                f->mPrismMs28, f->mPrismFrames28,
                f->mPrismFail28 ? " -- some cooking FAILED" : "");
    }
}

/* Map done: fit the offset of a scene covering this blast (not fitted yet) to the burst's
 * ground rays, and from it the world's 5 m tile grid. */
static void MeshAfterMap28(Burst28* f) {
    if (!g_cfgMesh || g_nReg >= F28_REG_MAX || g_chunkUnits != 0 || f->fromCache28) return;
    int si = -1;
    for (int s = 0; s < g_sceneCount && s < 32; s++) {
        const LevelScene28* L = &g_lvl[s];
        if (!L->tri || L->reg) continue;
        const float* so = SceneOffset(s);
        if (!so) continue;
        const float lx = f->o28x - so[0], ly = f->o28y - so[1];
        if (lx < L->lo[0] + 3.0f || lx > L->hi[0] - 3.0f || ly < L->lo[1] + 3.0f || ly > L->hi[1] - 3.0f) continue;
        if (si < 0 || L->harvestAt > g_lvl[si].harvestAt) si = s;
    }
    if (si < 0) return;
    LevelScene28* L = &g_lvl[si];
    static float smp[1024 * 3];
    int ns = 0;
    for (int i = 0; i < g_nCells28 && i < 1024; i++)
        if (f->cellHas28[i] == 1) {
            smp[ns * 3] = f->o28x + g_cells28[i].dx; smp[ns * 3 + 1] = f->o28y + g_cells28[i].dy; smp[ns * 3 + 2] = f->cellTop28[i]; ns++;
        }
    if (ns < F28_REG_MIN_RAYS) return;
    const float* so = SceneOffset(si);
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    float ox, oy, cost, dist;
    if (!LmRegister(L->tri, L->nTri, &L->grid, smp, ns, f->mTop28, so[0], so[1], 2.6f, &ox, &oy, &cost, &dist)) return;
    QueryPerformanceCounter(&t1);
    g_nReg++;
    const int ok = cost <= 0.025f && dist >= 0.0015f;
    ShimLog("level mesh: scene[%d] fitted to burst %d's %d ground rays: offset (%.3f, %.3f) (its set's estimate (%.2f, %.2f)), "
            "fit %.1f mm, 0.3 m off +%.1f mm, %.1f ms -- %s", si, f->bidx, ns, ox, oy, so[0], so[1], cost * 1000.0f, dist * 1000.0f,
            (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart,
            ok ? "USED" : cost > 0.025f ? "not used (poor fit)" : "not used (flat ground: nothing pins the offset)");
    if (!ok) return;
    L->reg = 1; L->regOff[0] = ox; L->regOff[1] = oy; L->regCost = cost; L->regDist = dist;
    if (!L->phOk) return;
    const float P[2] = { LmMod5(ox + L->ph[0]), LmMod5(oy + L->ph[1]) };
    if (g_lvlPn) {
        float A[2]; LvlWorldPhase(A);
        const float ex = LmWrap5(P[0] - A[0]), ey = LmWrap5(P[1] - A[1]);
        if (fabsf(ex) > 0.15f || fabsf(ey) > 0.15f) {
            ShimLog("level mesh: this fit puts the world's 5 m tile grid at (%.3f, %.3f), %.2f / %.2f m from the earlier fits -- not used for the grid",
                    P[0], P[1], ex, ey);
            return;
        }
    } else { g_lvlP0[0] = P[0]; g_lvlP0[1] = P[1]; }
    g_lvlPd[0] += LmWrap5(P[0] - g_lvlP0[0]); g_lvlPd[1] += LmWrap5(P[1] - g_lvlP0[1]); g_lvlPn++;
    float A[2]; LvlWorldPhase(A);
    ShimLog("level mesh: the world's 5 m tile grid is at (%.3f, %.3f) (from %d fit%s) -- every scene's offset follows from its own grid",
            A[0], A[1], g_lvlPn, g_lvlPn > 1 ? "s" : "");
}

/* Read while the actor's 2.3.3 scene is idle. */
static bool ReadChunk233(void* a, const float m[12], const float off[3], int units, Chunk233* c) {
    if (((PFN233_U1)VT28(a, 25))(a, NULL, 0x1 | 0x2)) { g_capSkipped++; return false; }
    memcpy(c->R, m, 36); memcpy(c->t, m + 9, 12); memcpy(c->off, off, 12);
    c->actor = a; c->r = 0.0f; c->ns = 0;
    DWORD ns = ((PFN233_U0)VT28(a, 19))(a, NULL);
    void** sh = ((PFN233_PP)VT28(a, 20))(a, NULL);
    for (DWORD k = 0; k < ns && k < 16 && sh && c->ns < CHUNK_SH; k++) {
        void* x = sh[k]; ChunkShape233* cs = &c->sh[c->ns]; float r;
        /* v55: triggers, and shapes with collision or response disabled (getFlag
         * returns flags & mask): invisible to the game's own collision */
        if (((PFN233_U1)VT28(x, 6))(x, NULL, 0x7 | 0x10 | 0x1000)) { g_capSkipped++; continue; }
        if (Vt233(x, RVA233_BOX_VT)) {
            cs->kind = 2; ((PFN233_Out)VT28(x, 34))(x, NULL, cs->d);
            r = sqrtf(cs->d[0] * cs->d[0] + cs->d[1] * cs->d[1] + cs->d[2] * cs->d[2]);
        } else if (Vt233(x, RVA233_SPHERE_VT)) {
            cs->kind = 1; cs->d[0] = r = ((PFN233_F0)VT28(x, 34))(x, NULL);
        } else if (Vt233(x, RVA233_CONVEX_VT)) {
            void* mm = ((PFN233_P0)VT28(x, 34))(x, NULL);
            if (!Vt233(mm, RVA233_CVXMESH_VT)) continue;
            cs->kind = 5; cs->mesh = mm; r = MeshRadius233(mm);
        } else if (Vt233(x, RVA233_CAPSULE_VT)) {
            /* v56: capsules -- characters, ragdoll limbs, bodies. [35] getRadius,
             * [37] getHeight (distance between the end-sphere centres, along the
             * shape's local Y); both are plain getters (tools/physx233-re/vt233d.py). */
            cs->d[0] = ((PFN233_F0)VT28(x, 35))(x, NULL);
            cs->d[1] = ((PFN233_F0)VT28(x, 37))(x, NULL);
            if (!(cs->d[0] > 0.0f && cs->d[0] < 1000.0f) || !(cs->d[1] >= 0.0f && cs->d[1] < 10000.0f)) continue;
            cs->kind = 3; r = cs->d[0] + 0.5f * cs->d[1];
        } else continue;
        ((PFN233_Out)VT28(x, 10))(x, NULL, cs->lp);                /* getLocalPose */
        const float offset = sqrtf(cs->lp[9] * cs->lp[9] + cs->lp[10] * cs->lp[10] + cs->lp[11] * cs->lp[11]);
        if (offset + r > c->r) c->r = offset + r;
        c->ns++;
    }
    if (units & 1) c->r *= 0.01f;
    return c->ns != 0;
}

static void ChunkCapture233(void* scene) {
    int si = -1;
    for (int i = 0; i < g_sceneCount; i++) if (g_scenes[i] == scene) { si = i; break; }
    if (si < 0) return;
    g_nCap[si] = 0; g_capScanned[si] = 0;
    if (g_hPhysXCore && g_chunkState >= 0) LvlHarvest(si, scene);      /* v69: its level triangles */
    if (!g_cfgChunks || g_chunkState < 0 || !g_hPhysXCore) return;
    ChunkSeed();                                                       /* v62 */
    if (g_cfgTrace && Vt233(scene, RVA233_SCENE_VT)) ChunkDiagScene(si, scene);   /* v53b (PhysXTrace=1) */
    float cx[64], cy[64]; int nc;
    EnterCriticalSection(&g_fluidLock);
    nc = ChunkCenters(cx, cy);
    LeaveCriticalSection(&g_fluidLock);
    /* v54/v57: keep the previous-set fresh (so "new actors" means new) -- every fetch
     * while calibrating, every 0.5 s after the lock while no blast is live */
    const float* soff = SceneOffset(si);                               /* v63: this scene's set */
    if (!nc && soff && GetTickCount() - g_capAt[si] < 500) return;
    static DWORD censusAt[32];                    /* v57: shape census, every 10 s per scene */
    const int census = GetTickCount() - censusAt[si] > 10000;
    int cBox = 0, cSph = 0, cCap = 0, cCvx = 0, cOther = 0, cOff = 0, cDyn = 0;
    if (census) censusAt[si] = GetTickCount();
    const float keepR = F28_CHUNK_R + 3.0f;
    __try {
        if (!Vt233(scene, RVA233_SCENE_VT)) return;
        DWORD na = ((PFN233_U0)VT28(scene, 27))(scene, NULL);
        void** acts = ((PFN233_PP)VT28(scene, 28))(scene, NULL);
        if (!acts || na > 20000) return;
        static void* cur[4096]; static float cpos[4096][3]; int ncur = 0;
        for (DWORD i = 0; i < na; i++) {
            void* a = acts[i];
            if (!Vt233(a, RVA233_ACTOR_VT)) {
                if (!g_chunkState) { ShimLog("chunks: unknown PhysX 2.3.3 actor vtable (RVA 0x%X) -- chunk collision OFF",
                                             a ? *(DWORD*)a - (DWORD)g_hPhysXCore : 0); g_chunkState = -1; }
                g_nCap[si] = 0;
                return;
            }
            if (!((PFN233_B0)VT28(a, 26))(a, NULL)) continue;              /* static */
            float m[12];
            ((PFN233_Out)VT28(a, 9))(a, NULL, m);                          /* getGlobalPose */
            g_capScanned[si]++;
            if (ncur < 4096) { cur[ncur] = a; memcpy(cpos[ncur], m + 9, 12); ncur++; }
            if (census) {                                                  /* v57: what kinds of shapes move in this scene */
                cDyn++;
                DWORD ns2 = ((PFN233_U0)VT28(a, 19))(a, NULL);
                void** sh2 = ((PFN233_PP)VT28(a, 20))(a, NULL);
                for (DWORD k = 0; k < ns2 && k < 16 && sh2; k++) {
                    void* x = sh2[k];
                    if (((PFN233_U1)VT28(x, 6))(x, NULL, 0x7 | 0x10 | 0x1000)) { cOff++; continue; }
                    if (Vt233(x, RVA233_BOX_VT)) cBox++; else if (Vt233(x, RVA233_SPHERE_VT)) cSph++;
                    else if (Vt233(x, RVA233_CAPSULE_VT)) cCap++; else if (Vt233(x, RVA233_CONVEX_VT)) cCvx++; else cOther++;
                }
            }
            if (!nc) continue;                                             /* v57: just refreshing the previous-set */
            if (!soff || g_nCap[si] >= CAP_PER_SCENE) continue;            /* v54: offset not known yet / full */
            {   float w[3]; ChunkToWorld(m + 9, w, g_chunkUnits, soff); int nearB = 0;
                for (int k = 0; k < nc && !nearB; k++)
                    nearB = (w[0] - cx[k]) * (w[0] - cx[k]) + (w[1] - cy[k]) * (w[1] - cy[k]) <= keepR * keepR;
                if (!nearB) continue;                                      /* parked / far away */
            }
            if (ReadChunk233(a, m, soff, g_chunkUnits, &g_cap[si][g_nCap[si]])) g_nCap[si]++;
        }
        ChunkNewBatch(si, cur, cpos, ncur); ChunkCalibrate();          /* v54; v57: also after the lock */
        if (census && cDyn)
            ShimLog("chunks: scene[%d] census: %d dynamic actors; colliding shapes: %d box, %d sphere, %d capsule, %d convex, %d other; %d non-colliding",
                    si, cDyn, cBox, cSph, cCap, cCvx, cOther, cOff);
        memcpy(g_prevSet[si], cur, ncur * sizeof(void*)); g_prevN[si] = ncur;
        qsort(g_prevSet[si], ncur, sizeof(void*), PtrCmp);
        g_capAt[si] = GetTickCount();
        if (!g_chunkState) { g_chunkState = 1; ShimLog("chunks: PhysX 2.3.3 actor layout recognised -- chunk collision ON"); }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("chunks: exception reading the game's actors -- chunk collision OFF");
        g_chunkState = -1; g_nCap[si] = 0;
    }
}

/* v53b: chunk diagnostic. For the first 3 blasts, right after each game scene's own
 * fetch (it is idle then), at ~0 s, ~1 s and ~3 s after the blast: the scene's actor
 * counts and the 8 actors nearest the blast (any kind) -- distance, static/dynamic,
 * shape kinds, position, and how far it moved since the previous sample. */
static float g_dgX, g_dgY, g_dgZ; static DWORD g_dgAt = 0; static int g_dgN = 0;
static BYTE  g_dgDone[32][3];
static struct { void* a; float p[3]; } g_dgPrev[32][8];
static void ChunkDiagBlast(float x, float y, float z, void* owner) {
    if (g_dgN >= 3) return;
    g_dgN++; g_dgX = x; g_dgY = y; g_dgZ = z; g_dgAt = GetTickCount();
    ZeroMemory(g_dgDone, sizeof(g_dgDone));
    ShimLog("chunkdiag: blast %d at (%.1f, %.1f, %.1f), %d game scenes known; this debris belongs to game scene %p", g_dgN, x, y, z, g_sceneCount, owner);
    for (int i = 0; i < g_sceneCount && i < 32; i++)
        ShimLog("  scene[%d] %p: last stepped %lu ms ago, mid-step %d, vtable %s", i, g_scenes[i], GetTickCount() - g_sceneSimAt[i],
                g_sceneFly[i], Vt233(g_scenes[i], RVA233_SCENE_VT) ? "2.3.3 NpScene" : "OTHER");
}
static const char* ShapeKind233(void* x) {
    if (Vt233(x, RVA233_BOX_VT)) return "box";
    if (Vt233(x, RVA233_SPHERE_VT)) return "sphere";
    if (Vt233(x, RVA233_CAPSULE_VT)) return "capsule";
    if (Vt233(x, RVA233_CONVEX_VT)) return "convex";
    if (x && *(DWORD*)x - (DWORD)g_hPhysXCore == 0x126E68) return "plane";
    if (x && *(DWORD*)x - (DWORD)g_hPhysXCore == 0x1271A8) return "trimesh";
    return "other";
}
static struct { void* a; } g_dgSeen[32][2048]; static int g_dgNSeen[32];
static void ChunkDiagScene(int si, void* scene) {
    if (!g_dgAt) return;
    DWORD el = GetTickCount() - g_dgAt;
    int w = el < 300 ? 0 : (el >= 900 && el < 1600) ? 1 : (el >= 2800 && el < 3600) ? 2 : -1;
    if (w < 0 || si >= 32 || g_dgDone[si][w]) return;
    g_dgDone[si][w] = 1;
    __try {
        DWORD na = ((PFN233_U0)VT28(scene, 27))(scene, NULL);
        void** acts = ((PFN233_PP)VT28(scene, 28))(scene, NULL);
        if (!acts || na > 20000) return;
        /* the 8 dynamic actors nearest the blast, and the dynamic actors new since the last sample */
        void* nearA[8]; float nearD[8], nearP[8][3]; int nn = 0, ndyn = 0, nnew = 0;
        float nmin[3] = { 1e30f, 1e30f, 1e30f }, nmax[3] = { -1e30f, -1e30f, -1e30f }, nsum[3] = { 0, 0, 0 };
        void* newA[3]; int nNewA = 0;
        static void* cur[2048]; int ncur = 0;
        for (DWORD i = 0; i < na; i++) {
            void* a = acts[i];
            if (!Vt233(a, RVA233_ACTOR_VT) || !((PFN233_B0)VT28(a, 26))(a, NULL)) continue;
            ndyn++;
            float m[12]; ((PFN233_Out)VT28(a, 9))(a, NULL, m);
            float d = sqrtf((m[9] - g_dgX) * (m[9] - g_dgX) + (m[10] - g_dgY) * (m[10] - g_dgY) + (m[11] - g_dgZ) * (m[11] - g_dgZ));
            if (nn < 8 || d < nearD[nn - 1]) {
                int k = nn < 8 ? nn++ : 7;
                nearA[k] = a; nearD[k] = d; memcpy(nearP[k], m + 9, 12);
                for (int q = k; q > 0 && nearD[q] < nearD[q - 1]; q--) {
                    void* ta = nearA[q]; nearA[q] = nearA[q - 1]; nearA[q - 1] = ta;
                    float td = nearD[q]; nearD[q] = nearD[q - 1]; nearD[q - 1] = td;
                    float tp[3]; memcpy(tp, nearP[q], 12); memcpy(nearP[q], nearP[q - 1], 12); memcpy(nearP[q - 1], tp, 12);
                }
            }
            int seen = 0;
            for (int q = 0; q < g_dgNSeen[si] && !seen; q++) seen = g_dgSeen[si][q].a == a;
            if (!seen && w > 0) {
                nnew++;
                for (int c = 0; c < 3; c++) { if (m[9 + c] < nmin[c]) nmin[c] = m[9 + c]; if (m[9 + c] > nmax[c]) nmax[c] = m[9 + c]; nsum[c] += m[9 + c]; }
                if (nNewA < 3) newA[nNewA++] = a;
            }
            if (ncur < 2048) cur[ncur++] = a;
        }
        for (int q = 0; q < ncur; q++) g_dgSeen[si][q].a = cur[q];
        g_dgNSeen[si] = ncur;
        ShimLog("chunkdiag: blast %d +%.1f s, scene[%d] %p: %lu actors (%d dynamic)", g_dgN, el / 1000.0, si, scene, na, ndyn);
        for (int k = 0; k < nn; k++)
            ShimLog("  nearest dynamic: %6.1f m at (%.1f, %.1f, %.1f)", nearD[k], nearP[k][0], nearP[k][1], nearP[k][2]);
        if (nnew)
            ShimLog("  %d NEW dynamic actors since the last sample: centre (%.1f, %.1f, %.1f), spread x %.1f..%.1f y %.1f..%.1f z %.1f..%.1f",
                    nnew, nsum[0] / nnew, nsum[1] / nnew, nsum[2] / nnew, nmin[0], nmax[0], nmin[1], nmax[1], nmin[2], nmax[2]);
        for (int k = 0; k < nNewA; k++) {   /* cross-check: pose, position, first shape's world pose */
            void* a = newA[k]; float m[12], pos[3], sp[12] = { 0 };
            ((PFN233_Out)VT28(a, 9))(a, NULL, m);
            ((PFN233_Out)VT28(a, 10))(a, NULL, pos);
            DWORD ns = ((PFN233_U0)VT28(a, 19))(a, NULL);
            void** sh = ((PFN233_PP)VT28(a, 20))(a, NULL);
            const char* kind = "none";
            if (ns && sh) { ((PFN233_Out)VT28(sh[0], 16))(sh[0], NULL, sp); kind = ShapeKind233(sh[0]); }
            ShimLog("  new actor %p: pose t (%.2f, %.2f, %.2f) | position (%.2f, %.2f, %.2f) | shape[0] %s x%lu world (%.2f, %.2f, %.2f)",
                    a, m[9], m[10], m[11], pos[0], pos[1], pos[2], kind, ns, sp[9], sp[10], sp[11]);
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { ShimLog("chunkdiag: exception reading scene[%d]", si); }
}

/* Debris tick: merge the scenes' captures (each taken at its own fetch, < 1 s old).
 * Caller holds g_fluidLock. */
static void ChunkSnapshot28() {
    g_nChunk = 0;
    if (!g_cfgChunks || g_chunkState < 0 || !g_hPhysXCore) return;
    const DWORD now = GetTickCount();
    int scanned = 0, scenes = 0;
    for (int si = 0; si < g_sceneCount && si < 32; si++) {
        if (now - g_capAt[si] > 1000) continue;                            /* stale / released scene */
        scanned += g_capScanned[si];
        if (g_nCap[si]) scenes++;
        for (int i = 0; i < g_nCap[si] && g_nChunk < F28_CHUNK_MAX; i++) g_chunk[g_nChunk++] = g_cap[si][i];
    }
    {   static DWORD lastLog = 0;
        if (scanned && now - lastLog > 10000) { lastLog = now;
            ShimLog("chunks: %d dynamic actors scanned, %d near a live/pending blast (in %d scene(s)); %ld non-colliding shapes/actors skipped so far",
                    scanned, g_nChunk, scenes, g_capSkipped); } }
}

/* GRAW has already applied the effect's mirror radius, slot mask and minimum
 * size to the actors in this scene. They are in world metres, Z-up. */
static void CaptureCardChunks28(void* owner) {
    if (!Vt233(owner, RVA233_SCENE_VT)) return;
    static const float worldOffset[3] = {};
    int count = 0;
    __try {
        const DWORD na = ((PFN233_U0)VT28(owner, 27))(owner, NULL);
        void** actors = ((PFN233_PP)VT28(owner, 28))(owner, NULL);
        if (na > 20000 || (na && !actors)) return;
        for (DWORD i = 0; i < na && count < F28_CHUNK_MAX; i++) {
            void* a = actors[i];
            if (!Vt233(a, RVA233_ACTOR_VT) || !((PFN233_B0)VT28(a, 26))(a, NULL)) continue;
            float m[12]; ((PFN233_Out)VT28(a, 9))(a, NULL, m);
            if (ReadChunk233(a, m, worldOffset, 0, &g_cardChunk[count])) count++;
        }
        g_nCardChunk = count;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("chunks: exception reading mirrors in the debris fluid's game scene");
    }
}

/* First burst near chunks: decide the game's units/axes -- the interpretation that
 * puts the nearest dynamic actor closest to the blast (metres/centimetres, Z/Y up). */
static void ChunkUnits28(float ox, float oy, float oz) {
    static int logged = 0;                         /* v52: a one-off sanity check in the log */
    if (logged || g_nChunk == 0) return;
    logged = 1;
    float best = 1e30f; int bu = -1; float dist[4];
    for (int u = 0; u < 4; u++) {
        float dmin = 1e30f;
        for (int i = 0; i < g_nChunk; i++) {
            float w[3]; ChunkToWorld(g_chunk[i].t, w, u, g_chunk[i].off);
            float d = sqrtf((w[0] - ox) * (w[0] - ox) + (w[1] - oy) * (w[1] - oy) + (w[2] - oz) * (w[2] - oz));
            if (d < dmin) dmin = d;
        }
        dist[u] = dmin;
        if (dmin < best) { best = dmin; bu = u; }
    }
    ShimLog("chunks: units check: nearest of %d actors to the blast as metres/Z-up %.1f m, cm/Z-up %.1f, metres/Y-up %.1f, cm/Y-up %.1f%s",
            g_nChunk, dist[0], dist[1], dist[2], dist[3],
            bu == 0 ? " (metres, Z-up: as expected)" : " (!! another interpretation fits better -- report this)");
}

/* Map-scan helper: is world point (metres, Z-up) inside a chunk? *bottomZ = its lowest point. */
static int ChunkHit28(float wx, float wy, float wz, float* bottomZ) {
    for (int i = 0; i < g_nChunk; i++) {
        Chunk233* c = &g_chunk[i];
        float w[3]; ChunkToWorld(c->t, w, g_chunkUnits, c->off);
        float dx = w[0] - wx, dy = w[1] - wy;
        if (dx * dx + dy * dy > 9.0f) continue;                       /* cheap reject (3 m) */
        float dz = w[2] - wz, r = c->r + 0.05f;
        if (c->r > 0.0f && dx * dx + dy * dy + dz * dz <= r * r) { *bottomZ = w[2] - c->r; return 1; }
    }
    return 0;
}

/* Game-frame (axes per units) rotation/translation -> this burst's local frame
 * (metres, Y-up: x = world x, y = world z, z = world y). */
static void ChunkLocalPose28(const Burst28* f, const float R[9], const float t[3], const float off[3], float out[12], int units) {
    float Rw[9];
    if (units & 2) {   /* game Y-up -> world Z-up: swap axes 1,2 (both sides) */
        static const int p[3] = { 0, 2, 1 };
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Rw[i * 3 + j] = R[p[i] * 3 + p[j]];
    } else memcpy(Rw, R, 36);
    static const int q[3] = { 0, 2, 1 };                                /* world Z-up -> local Y-up */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) out[i * 3 + j] = Rw[q[i] * 3 + q[j]];
    float w[3]; ChunkToWorld(t, w, units, off);
    out[9] = w[0] - f->o28x; out[10] = w[2] - f->o28z; out[11] = w[1] - f->o28y;
}

/* Convex chunk meshes, cooked once (key: the 2.3.3 mesh, vertex count, first vertex). */
#define F28_CVXCACHE 512
static struct { void* src; DWORD n; float v0; int units; void* mesh; } g_cvxCache[F28_CVXCACHE];
static int g_nCvxCache = 0;
static void* ChunkConvex28(void* m233, int units) {
    DWORD n = ((PFN233_U2)VT28(m233, 2))(m233, NULL, 0, 1), st = ((PFN233_U2)VT28(m233, 5))(m233, NULL, 0, 1);
    DWORD fmt = ((PFN233_U2)VT28(m233, 3))(m233, NULL, 0, 1);
    const BYTE* v = (const BYTE*)((PFN233_P2)VT28(m233, 4))(m233, NULL, 0, 1);
    if (!v || n < 4 || n > 256 || fmt != 1 || st < 12) return NULL;
    const float v0 = *(const float*)v;
    for (int i = 0; i < g_nCvxCache; i++)
        if (g_cvxCache[i].src == m233 && g_cvxCache[i].n == n && g_cvxCache[i].v0 == v0 && g_cvxCache[i].units == units) return g_cvxCache[i].mesh;
    if (!g28Cook || g_nCvxCache >= F28_CVXCACHE) return NULL;
    float p[256 * 3];
    const float sc = (units & 1) ? 0.01f : 1.0f;
    for (DWORD i = 0; i < n; i++) {                                     /* game -> local Y-up axes */
        const float* q = (const float*)(v + i * st); float w[3];
        if (units & 2) { w[0] = q[0]; w[1] = q[2]; w[2] = q[1]; } else { w[0] = q[0]; w[1] = q[1]; w[2] = q[2]; }
        p[i * 3] = w[0] * sc; p[i * 3 + 1] = w[2] * sc; p[i * 3 + 2] = w[1] * sc;
    }
    BYTE cd[0x1C]; ZeroMemory(cd, sizeof(cd));
    U28(cd, 0x00) = n; U28(cd, 0x08) = 12; U28(cd, 0x10) = (DWORD)p; U28(cd, 0x18) = 0x4;
    void* mesh = NULL; Mem28Stream stm;
    Sdk28Ready();                                                                 /* v60 */
    EnterCriticalSection(&g28SdkLock);
    __try { if (g28Cook(cd, &stm)) mesh = ((PFN28_Make)VT28(g28Sdk, 18))(g28Sdk, NULL, &stm); } __except(EXCEPTION_EXECUTE_HANDLER) { mesh = NULL; }
    LeaveCriticalSection(&g28SdkLock);
    if (!mesh) return NULL;
    g_cvxCache[g_nCvxCache].src = m233; g_cvxCache[g_nCvxCache].n = n; g_cvxCache[g_nCvxCache].v0 = v0;
    g_cvxCache[g_nCvxCache].units = units; g_cvxCache[g_nCvxCache].mesh = mesh; g_nCvxCache++;
    return mesh;
}

/* A kinematic twin of captured chunk c in this burst's scene; NULL if no usable shape. */
static void* ChunkTwin28(Burst28* f, const Chunk233* c, const float localPose[12], int units) {
    static Box28Desc d[CHUNK_SH];
    void* shapes[CHUNK_SH + 1]; int nsh = 0;
    const float sc = (units & 1) ? 0.01f : 1.0f;
    for (int k = 0; k < c->ns; k++) {
        const ChunkShape233* cs = &c->sh[k]; float lr[12];
        float zero[3] = { 0, 0, 0 };
        ChunkLocalPose28(f, cs->lp, zero, zero, lr, units);                          /* rotation only */
        {   /* shape offset: game axes -> local Y-up, scaled */
            float w[3]; ChunkVecToWorld(cs->lp + 9, w, units);
            lr[9] = w[0]; lr[10] = w[2]; lr[11] = w[1];
        }
        Box28Desc* x = &d[nsh];
        memcpy(x->localPose, lr, 48);
        x->shapeFlags = 8; x->group = 0; x->materialIndex = 0; x->ccdSkeleton = NULL;
        x->density = 1.0f; x->mass = -1.0f; x->skinWidth = -1.0f; x->userData = NULL; x->name = NULL;
        ZeroMemory(x->groupsMask, sizeof(x->groupsMask)); x->nonInteractingCompartmentTypes = 0;
        if (cs->kind == 2) {
            x->type = 2;
            if (units & 2) { x->dims[0] = cs->d[0] * sc; x->dims[1] = cs->d[1] * sc; x->dims[2] = cs->d[2] * sc; }
            else { x->dims[0] = cs->d[0] * sc; x->dims[1] = cs->d[2] * sc; x->dims[2] = cs->d[1] * sc; }   /* box axes follow the rotation swap */
        } else if (cs->kind == 1) {
            x->type = 1; x->dims[0] = cs->d[0] * sc;
        } else if (cs->kind == 3) {
            /* v56: a 2.8.3 capsule runs along its shape's local Y. The axis swap above
             * (rows and columns, to keep a proper rotation) moved the game shape's Y
             * axis into column Z when the game is Z-up, so rotate it back: new Y = Z,
             * new Z = -Y (still a rotation; the capsule is symmetric about its axis). */
            if (!(units & 2))
                for (int r = 0; r < 3; r++) { float y = x->localPose[r * 3 + 1]; x->localPose[r * 3 + 1] = x->localPose[r * 3 + 2]; x->localPose[r * 3 + 2] = -y; }
            if (cs->d[1] * sc > 0.001f) {
                x->type = 3; x->dims[0] = cs->d[0] * sc; x->dims[1] = cs->d[1] * sc; *(DWORD*)&x->dims[2] = 0;   /* radius, height, flags */
            } else { x->type = 1; x->dims[0] = cs->d[0] * sc; }                                                  /* zero height: a sphere */
            f->chunkCaps28++;
        } else if (cs->kind == 5) {
            void* mesh = ChunkConvex28(cs->mesh, units);                       /* meshes are SDK-owned, not scene-owned */
            if (!mesh) continue;
            x->type = 5; *(void**)&x->dims[0] = mesh; *(DWORD*)&x->dims[1] = 0;
        } else continue;
        shapes[nsh++] = x;
    }
    if (!nsh) return NULL;
    BYTE ad[0x70]; ZeroMemory(ad, sizeof(ad));
    memcpy(ad, localPose, 48);                                          /* globalPose @0 */
    U28(ad, 0x54) = 1;
    U28(ad, 0x58) = (DWORD)&shapes[0]; U28(ad, 0x5C) = (DWORD)&shapes[nsh]; U28(ad, 0x60) = (DWORD)&shapes[nsh];
    InitBody28(); U28(ad, 0x30) = (DWORD)g_body28;                       /* kinematic */
    void* t = NULL;
    __try { t = ((PFN28_Make)VT28(f->scene28, 7))(f->scene28, NULL, ad); } __except(EXCEPTION_EXECUTE_HANDLER) { t = NULL; }
    return t;
}

static void ChunkReleaseAll28(Burst28* f) {
    for (int i = 0; i < f->nChunk28; i++)
        if (f->chunk28[i].twin && f->scene28)
            __try { ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, f->chunk28[i].twin); } __except(EXCEPTION_EXECUTE_HANDLER) {}
    f->nChunk28 = 0;
}

/* Per burst, each tick before its step starts: add, move and drop chunk twins.
 * v58: the chunks in range are ranked by distance from the spawn point and the nearest
 * F28_TWINS get twins (v57 log: big blasts filled all 256 first come, first served).
 * A twin is kept until its chunk drops below rank F28_TWINS_KEEP, so chunks near the
 * edge don't flip in and out every tick. */
typedef struct { int ci; float d; float lp[12]; } ChunkCand28;
static int ChunkCandCmp(const void* a, const void* b) {
    float x = ((const ChunkCand28*)a)->d, y = ((const ChunkCand28*)b)->d; return x < y ? -1 : x > y;
}
static void ChunkSync28(Burst28* f) {
    if (!g_cfgChunks || !f->scene28) return;
    const bool cardMirrors = g_cfgStyle == 2 && !f->authored28;
    if (cardMirrors ? g_nCardChunk < 0 : g_chunkState <= 0) return;
    const Chunk233* chunks = cardMirrors ? g_cardChunk : g_chunk;
    const int count = cardMirrors ? g_nCardChunk : g_nChunk;
    const int units = cardMirrors ? 0 : g_chunkUnits;
    if (cardMirrors && count && !f->chunkCandMax28)
        ShimLog("  fluid[%d] burst %d: %d moving colliders from GRAW's fluid scene", f->fidx, f->bidx, count);
    const DWORD tick = (DWORD)f->frames28 + 1;
    static ChunkCand28 cand[F28_CHUNK_MAX]; static BYTE has[F28_CHUNK_MAX];
    int nc = 0;
    __try {
        for (int i = 0; i < count; i++) {
            const Chunk233* c = &chunks[i];
            float* lp = cand[nc].lp; ChunkLocalPose28(f, c->R, c->t, c->off, lp, units);
            if (!cardMirrors && (lp[9] * lp[9] + lp[11] * lp[11] > F28_CHUNK_R * F28_CHUNK_R || lp[10] < -3.0f || lp[10] > 25.0f)) continue;
            const float dy = lp[10] - f->srcLY28;
            cand[nc].ci = i; cand[nc].d = lp[9] * lp[9] + lp[11] * lp[11] + dy * dy; nc++;
        }
        if (nc > f->chunkCandMax28) f->chunkCandMax28 = nc;
        if (nc > F28_TWINS) qsort(cand, nc, sizeof(cand[0]), ChunkCandCmp);
        /* existing twins of chunks still wanted: move them (unless at rest) */
        for (int r = 0; r < nc; r++) {
            has[r] = 0;
            if (r >= F28_TWINS_KEEP) continue;
            void* ga = chunks[cand[r].ci].actor; const float* lp = cand[r].lp;
            int k = 0;
            while (k < f->nChunk28 && f->chunk28[k].game != ga) k++;
            if (k == f->nChunk28) continue;
            has[r] = 1; f->chunk28[k].seen = tick;
            if (f->chunk28[k].twin) {
                /* v56: a chunk at rest keeps its last pose -- no move (within 1 mm and
                 * ~0.06 degrees), so settled chunks cost the debris scene nothing */
                const float* o = f->chunk28[k].lp; int moved = 0;
                for (int q = 0; q < 12 && !moved; q++) moved = fabsf(lp[q] - o[q]) > 0.001f;
                if (moved) {
                    ((PFN28_Release)VT28(f->chunk28[k].twin, 13))(f->chunk28[k].twin, NULL, (void*)lp);   /* moveGlobalPose */
                    memcpy(f->chunk28[k].lp, lp, 48); f->chunkMoved28++;
                } else f->chunkStill28++;
            }
        }
        /* drop the rest: gone, out of range, or pushed out by nearer chunks */
        for (int k = 0; k < f->nChunk28; ) {
            if (f->chunk28[k].seen != tick) {
                if (f->chunk28[k].twin) ((PFN28_Release)VT28(f->scene28, 8))(f->scene28, NULL, f->chunk28[k].twin);
                f->chunk28[k] = f->chunk28[--f->nChunk28];
                if (nc > F28_TWINS_KEEP) f->chunkDropped28++;
            } else k++;
        }
        /* new twins for the nearest chunks without one */
        for (int r = 0; r < nc && r < F28_TWINS && f->nChunk28 < F28_TWINS_KEEP; r++) {
            if (has[r]) continue;
            const Chunk233* c = &chunks[cand[r].ci];
            void* tw = ChunkTwin28(f, c, cand[r].lp, units);
            memcpy(f->chunk28[f->nChunk28].lp, cand[r].lp, 48);
            f->chunk28[f->nChunk28].game = c->actor; f->chunk28[f->nChunk28].twin = tw; f->chunk28[f->nChunk28].seen = tick;
            f->nChunk28++;
            if (tw) f->chunkMade28++; else f->chunkFail28++;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  fluid[%d] burst %d: exception syncing chunks -- chunk collision OFF", f->fidx, f->bidx);
        g_chunkState = -1;
    }
    if (f->frames28 == 120)
        ShimLog("  fluid[%d] burst %d: chunks: %d twins made (%d without a usable shape, %d capsule shapes), %d live now; "
                "up to %d chunks in range (nearest %d kept, %d twins dropped for nearer ones); "
                "%d moves sent, %d skipped at rest; %d scan rays re-cast under a chunk",
                f->fidx, f->bidx, f->chunkMade28, f->chunkFail28, f->chunkCaps28, f->nChunk28,
                f->chunkCandMax28, F28_TWINS, f->chunkDropped28,
                f->chunkMoved28, f->chunkStill28, f->mChunkSkip28);
}

/* v50: background stepping. Each burst's scene steps on its own thread
 * (NX_SF_SIMULATE_SEPARATE_THREAD): the tick collects every step that is in flight,
 * draws, maps and creates, and starts the next steps last -- so they run during the
 * rest of the game's frame (probe16: 6 bursts, game thread 5.8 -> 2.4 ms with only
 * 4 ms of other work). Nothing SDK-level (createScene, convex meshes) may happen
 * while a step is in flight ("WriteLock is still acquired"), hence that order.
 * Caller holds g_fluidLock. */
/* v60: a step that hasn't finished is no longer waited for: the burst is drawn from its
 * previous step this frame and collected on a later one (fetchResults, block=false).
 * Only SDK-level work (scenes, convex meshes) waits for every step: Sdk28Ready(). */
static int Collect28(Burst28* f, int block) {
    if (!f->fly28) return 1;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    BYTE done = 0;
    __try {
        DWORD es = 0;
        done = ((PFN28_Fetch)VT28(f->scene28, 142))(f->scene28, NULL, 1, block ? 1 : 0, &es);
        if (block) done = 1;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  fluid[%d] burst %d: exception collecting the 2.8.3 step -- stopping it", f->fidx, f->bidx);
        f->dead28 = 1; done = 1;
    }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    f->waitMs28 += ms; if (ms > f->waitMax28) f->waitMax28 = ms;
    if (!done) return 0;
    f->fly28 = 0;
    return 1;
}
static void Collect28All(int block) {
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse || !fl->use28) continue;
        for (int b = 0; b < fl->nB28; b++) if (fl->b28[b]) Collect28(fl->b28[b], block);
    }
}
static int AnyFly28() {
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse || !fl->use28) continue;
        for (int b = 0; b < fl->nB28; b++) if (fl->b28[b] && fl->b28[b]->fly28) return 1;
    }
    return 0;
}
static void Sdk28Ready() {
    if (g28State <= 0) return;
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse || !fl->use28) continue;
        for (int b = 0; b < fl->nB28; b++)
            if (fl->b28[b] && fl->b28[b]->fly28) { fl->b28[b]->forced28++; Collect28(fl->b28[b], 1); }
    }
}
static void Kick28All() {
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse || !fl->use28) continue;
        for (int b = 0; b < fl->nB28; b++) {
            Burst28* f = fl->b28[b];
            if (!f || !f->kick28) continue;
            f->kick28 = 0;
            if (f->dead28 || f->fly28 || !f->scene28 || !f->fluid28) continue;
            __try {
                ((PFN28_Sim)VT28(f->scene28, 140))(f->scene28, NULL, f->kickDt28);
                f->fly28 = 1;
            } __except(EXCEPTION_EXECUTE_HANDLER) {
                ShimLog("  fluid[%d] burst %d: exception starting the 2.8.3 step -- stopping it", f->fidx, f->bidx);
                f->dead28 = 1;
                /* v122: 2026-12-09 a GPU burst faulted inside PhysXCore's simulate (AV at +0x1CA4C6);
                 * its scene went back to the pool, the next burst's simulate found it "still
                 * processing", and the game crashed on the blast after. A faulted scene is now left
                 * alone for good (with its buffers), and a GPU fault ends GPU debris this session. */
                f->faulted28 = true;
                if (f->gpu28 && g28GpuAvailable) {
                    g28GpuAvailable = false;
                    ShimLog("  GPU debris turned OFF for the rest of this session after a fault in NVIDIA's GPU PhysX; new bursts run on the CPU");
                }
            }
        }
    }
}

static bool HasParticleGroundContact28(const Burst28* f, unsigned i) {
    const DWORD collisionWithStatic = 1;   /* NxParticleFlag::NX_FP_COLLISION_WITH_STATIC */
    return f->contactFlags28 && f->contactNormals28 && (f->contactFlags28[i] & collisionWithStatic) &&
        f->contactNormals28[i * 3 + 1] > 0.5f;   /* the PhysX 2.8 scene is Y-up */
}

static int ParticleSettleCandidate28(Burst28* f, unsigned id, unsigned i, float speed, float verticalSpeed, float dt) {
    float& time = f->slowT28[id];
    float& ref = f->vRef28[id];
    if (f->age28[id] <= 0.3f || fabsf(verticalSpeed) >= 0.15f || speed >= fmaxf(g_cfgCreep, g_cfgSettle)) {
        time = 0.0f;
        return 0;
    }
    if (time == 0.0f) ref = speed;
    time += dt;
    const bool slow = time >= 0.1f && speed < g_cfgSettle;
    const bool creep = g_cfgCreep > 0.0f && time >= 0.25f && speed < g_cfgCreep && speed >= 0.9f * ref;
    if (slow || creep) {
        if (HasParticleGroundContact28(f, i)) return slow ? 1 : 2;
        f->settleNoContact28++;
        time = 0.0f;
    } else if (time >= 0.25f) {
        time = 1e-6f;
        ref = speed;
    }
    return 0;
}

/* v120c-e diagnostic ([Debris] RaisedSurvey, default on): what stands above the floor near a
 * blast (a car, a crate, a kerb) and whether the burst's own collision has it. A 17 x 17 grid,
 * 1 m apart, one row per frame. Each cell takes the highest of: the game's downward ray (ground +
 * sight slots, as the static-face check), GRAW's PPU bake for the fluid's scene, and the static
 * shapes of every level scene with a known offset; more than 0.3 m above the floor is raised and
 * is checked against the burst's triangles, mirrored shapes and colliders. Map letters: g ray,
 * b bake, l level shape, a bake + level; capital = the burst has it. Then the level shapes found,
 * and settled flecks up high / on the floor. */
static bool SurveyRecHas28(const Burst28* f, float x, float y, float z) {
    const float p[3] = { x - f->o28x, z - f->o28z, y - f->o28y };
    for (int i = 0; i < f->nRec28; i++) {
        const SBox28* b = &f->rec28[i];
        if (!b->actor) continue;
        const float d[3] = { p[0] - b->c[0], p[1] - b->c[1], p[2] - b->c[2] };
        bool in = true;
        for (int k = 0; k < 3 && in; k++) {
            const float a = b->r[k] * d[0] + b->r[3 + k] * d[1] + b->r[6 + k] * d[2];
            in = fabsf(a) <= b->h[k] + 0.08f;
        }
        if (in) return true;
    }
    return false;
}
/* v120e: the highest piece of GRAW's PPU bake (the fluid scene's) over (x, y), or -1e30 */
static float SurveyBakeTop28(void* owner, float x, float y) {
    float top = -1e30f;
    if (!owner) return top;
    AcquireSRWLockShared(&g_bakeLock28);
    for (int k = 0; k < BAKE28_MAX; k++) {
        const Bake28& B = g_bake28[k];
        if (B.scene != owner || !B.tri) continue;
        for (int t = 0; t < B.n; t++) {
            const float* a = B.tri + t * 9;
            const float d0x = a[3] - a[0], d0y = a[4] - a[1], d1x = a[6] - a[0], d1y = a[7] - a[1];
            const float den = d0x * d1y - d0y * d1x;
            if (fabsf(den) < 1e-6f) continue;
            const float px = x - a[0], py = y - a[1];
            const float u = (px * d1y - py * d1x) / den, v = (d0x * py - d0y * px) / den;
            if (u < -0.01f || v < -0.01f || u + v > 1.01f) continue;
            const float tz = a[2] + u * (a[5] - a[2]) + v * (a[8] - a[2]);
            if (tz > top) top = tz;
        }
    }
    ReleaseSRWLockShared(&g_bakeLock28);
    return top;
}
/* v120e: the highest static non-mesh shape of any level scene with a known offset over (x, y)
 * (a car is a static box there, v70), or -1e30; *which = its scene/shape for the notes */
/* v120f: a level scene's offset as this burst knows it: its own ground scene's, a card alignment
 * still valid for the scene's current harvest, else the tile-grid / fitted one */
static bool SurveySceneOff28(const Burst28* f, int si, float off[2]) {
    const LevelScene28* L = &g_lvl[si];
    if (f->mesh28 && si == f->meshScene28) { off[0] = f->meshOff28[0]; off[1] = f->meshOff28[1]; return true; }
    if (L->cardState == 1 && L->cardHarv == L->harvestAt) { off[0] = L->cardOff[0]; off[1] = L->cardOff[1]; return true; }
    int how; return LvlOffset(si, off, &how) != 0;
}
static float SurveyLevelTop28(const Burst28* f, float x, float y, float floorZ, int* whichScene, int* whichShape) {
    float top = -1e30f;
    for (int si = 0; si < g_sceneCount && si < 32; si++) {
        float off[2];
        const LevelScene28* L = &g_lvl[si];
        if (!L->shp || !SurveySceneOff28(f, si, off)) continue;
        const float lx = x - off[0], ly = y - off[1];
        for (int i = 0; i < L->nShp; i++) {
            const LvlShape28* sh = &L->shp[i];
            if (lx < sh->lo[0] || lx > sh->hi[0] || ly < sh->lo[1] || ly > sh->hi[1] || sh->hi[2] <= floorZ + 0.3f
                || sh->hi[2] <= top || sh->lo[2] > floorZ + 4.0f) continue;
            for (float z = sh->hi[2]; z > floorZ + 0.3f && z > top; z -= 0.05f) {
                const float p[3] = { lx, ly, z };
                if (!LvlShapeHas(sh, p, 0.0f)) continue;
                top = z; *whichScene = si; *whichShape = i;
                break;
            }
        }
    }
    return top;
}
/* v121 ([Debris] RaisedColliders, default on): GRAW's cars are not in the level triangles, the
 * level's static shapes or (always) the bake, and card debris only follows GRAW's own mirrors, so a
 * car's roof and bonnet were missing and flecks fell through them (v120f survey: 0.6-1.4 m surfaces
 * seen only by the game's ground + sight rays). A raised 1 m cell the burst lacks is sampled at its
 * four 0.5 m quarters; each quarter whose ray meets an upward face 0.3-2.6 m above the floor gets a
 * 0.5 x 0.5 m static box from the floor to that face. On the GPU the fluid is rebuilt to see them. */
static int RaisedColumns28(Burst28* f, float cx, float cy, float floorZ) {
    if (!g_cfgRaised || g_cfgStyle != 2 || f->authored28 || !f->scene28) return 0;
    int added = 0;
    for (int q = 0; q < 4; q++) {
        const float x = cx + (q & 1 ? 0.25f : -0.25f), y = cy + (q & 2 ? 0.25f : -0.25f);
        float pt[3], nn[3];
        if (!GrawRaySeg(x, y, floorZ + 4.0f, x, y, floorZ - 0.5f, pt, nn)) continue;
        const float hz = pt[2];
        if (nn[2] < 0.7f || hz <= floorZ + 0.3f || hz > floorZ + 2.6f) continue;
        float mz;
        if (f->mesh28 && f->mTri28 && f->mNTri28 && MeshDownZ28(f, x, y, &mz) && fabsf(mz - hz) <= 0.12f) continue;
        if (MeshOnShape28(f, x, y, hz) || SurveyRecHas28(f, x, y, hz - 0.02f)) continue;
        const float bottom = floorZ + 0.02f;
        const float c[3] = { x - f->o28x, 0.5f * (bottom + hz) - f->o28z, y - f->o28y };
        const float h[3] = { 0.25f, 0.5f * (hz - bottom), 0.25f };
        g_kind28 = 0; g_cell28 = -1; g_noSBox28 = 1;
        if (AddBox28(f, c, h, NULL)) added++;
        g_noSBox28 = 0;
    }
    f->mRaisedCols28 += added;
    return added;
}
static void SurveyRaised28(DummyFluid* fl, Burst28* f, bool begin) {
    Survey28* S = &f->mSurvey28;
    if (begin) {
        if ((!g_cfgSurvey && !g_cfgRaised) || g_cfgStyle != 2 || f->authored28) return;
        memset(S, 0, sizeof(*S));
        S->row = 0; S->startFrame = f->frames28; S->hiZ = -1e30f;
        if (!f->mSurveyT028) f->mSurveyT028 = GetTickCount();
        return;
    }
    if (S->row < 0 || S->row >= SURVEY28_N || !S->startFrame) return;
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    const float floorZ = f->mFloor28;
    const unsigned __int64 saved = g_slotMask;
    g_slotMask = F28_GROUND_SLOT | F28_LOS_SLOT;        /* the mask the static-face check uses */
    const int j = SURVEY28_R - S->row;
    static const char* kinds[6] = { "?", "sphere", "box", "capsule", "?", "convex" };
    for (int i = -SURVEY28_R; i <= SURVEY28_R; i++) {
        const float x = f->o28x + i, y = f->o28y + j;
        float pt[3], nn[3];
        const bool ray = GrawRaySeg(x, y, floorZ + 4.0f, x, y, floorZ - 0.5f, pt, nn) != 0;
        if (!ray) S->miss++;
        const float gz = ray && pt[2] > floorZ + 0.3f ? pt[2] : -1e30f;
        float bz = SurveyBakeTop28(fl ? fl->ownerScene : NULL, x, y);
        if (bz <= floorZ + 0.3f || bz > floorZ + 4.0f) bz = -1e30f;
        int lsi = -1, lsh = -1;
        const float lz = SurveyLevelTop28(f, x, y, floorZ, &lsi, &lsh);
        const float hz = fmaxf(gz, fmaxf(bz, lz));
        if (hz < -1e29f) { S->map[S->m++] = (i || j) ? '.' : '+'; continue; }
        S->raised++; if (hz > S->hiZ) S->hiZ = hz;
        S->rayN += gz > -1e29f; S->bakeN += bz > -1e29f; S->lvlN += lz > -1e29f;
        float mz;
        const bool hasTri = f->mesh28 && f->mTri28 && f->mNTri28 && MeshDownZ28(f, x, y, &mz) && fabsf(mz - hz) <= 0.12f;
        const bool hasShp = !hasTri && MeshOnShape28(f, x, y, hz);
        const bool hasRec = !hasTri && !hasShp && SurveyRecHas28(f, x, y, hz);
        const bool has = hasTri || hasShp || hasRec;
        S->tri += hasTri; S->shp += hasShp; S->rec += hasRec; S->none += !has;
        if (!has && gz > -1e29f && nn[2] >= 0.7f && S->startFrame < 360) S->added += RaisedColumns28(f, x, y, floorZ);   /* v121 */
        if (!has && S->nCells < 10) {
            const int left = (int)sizeof(S->cells) - (int)strlen(S->cells);
            if (left > 16) _snprintf(S->cells + strlen(S->cells), left - 1, " (%d,%d) %.2f", i, j, hz);
            S->nCells++;
        }
        char c = gz > -1e29f ? 'g' : bz > -1e29f && lz > -1e29f ? 'a' : bz > -1e29f ? 'b' : 'l';
        S->map[S->m++] = has ? (char)(c - 32) : c;
        if (lsi >= 0) {
            const LvlShape28* sh = &g_lvl[lsi].shp[lsh];
            float off[2] = {}; SurveySceneOff28(f, lsi, off);
            char note[120];
            _snprintf(note, sizeof(note), "scene[%d] static %s %.2f x %.2f x %.2f m at (%.1f, %.1f), top %.2f",
                      lsi, kinds[sh->kind % 6], sh->hi[0] - sh->lo[0], sh->hi[1] - sh->lo[1], sh->hi[2] - sh->lo[2],
                      0.5f * (sh->lo[0] + sh->hi[0]) + off[0], 0.5f * (sh->lo[1] + sh->hi[1]) + off[1], sh->hi[2]);
            note[sizeof(note) - 1] = 0;
            bool seen = false;
            for (int k = 0; k < S->nNote && !seen; k++) seen = !strncmp(S->note[k], note, strlen(note));
            if (!seen && S->nNote < 6) {
                _snprintf(S->note[S->nNote], sizeof(S->note[0]), "%s; game rays %s, bake %s, burst %s", note,
                          gz > -1e29f ? "see it" : "miss it", bz > -1e29f ? "has it" : "no", has ? "has it" : "NO");
                S->note[S->nNote][sizeof(S->note[0]) - 1] = 0;
                S->nNote++;
            }
        }
    }
    S->map[S->m++] = '/';
    g_slotMask = saved;
    QueryPerformanceCounter(&t1);
    S->ms += (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    if (++S->row < SURVEY28_N) return;
    S->map[S->m - 1] = 0;
    S->row = -1;
    if (S->added && f->gpu28) f->mNativeFluidRefresh28 = true;   /* v121: hardware fluids miss shapes added later */
    if (!g_cfgSurvey) return;
    /* flecks within the survey: settled (drawn where they stopped) up high / on the floor, still
     * moving, and the highest one now (world) */
    int high = 0, low = 0, moving = 0; float top = -1e30f;
    const DWORD live = min(f->n28, f->max28);
    const float R = SURVEY28_R + 0.5f;
    for (DWORD i = 0; f->pos28 && f->id28 && i < live; i++) {
        const float* q = f->pos28 + i * 3;
        if (q[0] * q[0] + q[2] * q[2] > R * R) continue;
        const float wz = q[1] + f->o28z;
        if (wz > top) top = wz;
        const unsigned id = f->id28[i];
        if (id < f->max28 && f->frz28 && f->frz28[id] && f->fp28) {
            if (f->fp28[id * 3 + 2] > floorZ + 0.3f) high++; else low++;
        } else moving++;
    }
    ShimLog("  fluid[%d] burst %d: raised-surface survey from frame %u (%lu ms in): %d of %d cells have something above the floor (%.2f), "
            "highest %.2f; seen by game rays %d, in GRAW's bake %d, in a level static shape %d; the burst has %d "
            "(%d triangles, %d mirrored shapes, %d colliders), lacks %d; %d rays missed; flecks within %d m: %d settled raised, "
            "%d settled on the floor, %d moving, highest %.2f; GPU %s; %d raised columns added (%d this burst); %.1f ms over %d frames",
            f->fidx, f->bidx, S->startFrame, GetTickCount() - f->mSurveyT028, S->raised, SURVEY28_N * SURVEY28_N, floorZ,
            S->raised ? S->hiZ : floorZ, S->rayN, S->bakeN, S->lvlN, S->tri + S->shp + S->rec, S->tri, S->shp, S->rec,
            S->none, S->miss, SURVEY28_R, high, low, moving, top > -1e29f ? top : floorZ, f->gpu28 ? "yes" : "no",
            S->added, f->mRaisedCols28, S->ms, SURVEY28_N);
    if (S->raised) ShimLog("  fluid[%d] burst %d:   map (north up, 1 m cells, + blast; g ray, b bake, l level shape, a bake+level; capital = the burst has it): %s", f->fidx, f->bidx, S->map);
    for (int k = 0; k < S->nNote; k++) ShimLog("  fluid[%d] burst %d:   %s", f->fidx, f->bidx, S->note[k]);
    if (S->nCells) ShimLog("  fluid[%d] burst %d:   raised cells the burst lacks (m east, m north) height:%s", f->fidx, f->bidx, S->cells);
    if (S->startFrame != 40) return;
    /* v120f: everything the shim can read near the blast: each level scene's static non-mesh shapes
     * (with the offset it has for that scene, or "no offset") and the moving actors captured from the
     * chunk scenes; within 8 m, top more than 0.3 m above the floor */

    int listed = 0, noOff = 0, noOffShapes = 0;
    for (int si = 0; si < g_sceneCount && si < 32; si++) {
        const LevelScene28* L = &g_lvl[si];
        if (!L->shp || !L->nShp) continue;
        float off[2];
        if (!SurveySceneOff28(f, si, off)) { noOff++; noOffShapes += L->nShp; continue; }
        for (int i = 0; i < L->nShp && listed < 12; i++) {
            const LvlShape28* sh = &L->shp[i];
            const float cx = 0.5f * (sh->lo[0] + sh->hi[0]) + off[0] - f->o28x, cy = 0.5f * (sh->lo[1] + sh->hi[1]) + off[1] - f->o28y;
            if (cx * cx + cy * cy > 64.0f || sh->hi[2] <= floorZ + 0.3f || sh->lo[2] > floorZ + 4.0f) continue;
            listed++;
            ShimLog("  fluid[%d] burst %d:   near: scene[%d] static %s %.2f x %.2f x %.2f m, centre %.1f m east %.1f m north, z %.2f-%.2f",
                    f->fidx, f->bidx, si, kinds[sh->kind % 6], sh->hi[0] - sh->lo[0], sh->hi[1] - sh->lo[1], sh->hi[2] - sh->lo[2],
                    cx, cy, sh->lo[2], sh->hi[2]);
        }
    }
    int dyn = 0;
    __try {
        for (int si = 0; si < g_sceneCount && si < 32; si++)
            for (int k = 0; k < g_nCap[si] && dyn < 12; k++) {
                const Chunk233* c = &g_cap[si][k];
                float w[3]; ChunkToWorld(c->t, w, g_chunkUnits, c->off);
                const float dx = w[0] - f->o28x, dy = w[1] - f->o28y;
                if (dx * dx + dy * dy > 64.0f) continue;
                float big = 0.0f;
                for (int q = 0; q < c->ns; q++) if (c->sh[q].kind == 2)
                    for (int a = 0; a < 3; a++) big = fmaxf(big, 2.0f * c->sh[q].d[a] * (g_chunkUnits & 1 ? 0.01f : 1.0f));
                dyn++;
                ShimLog("  fluid[%d] burst %d:   near: scene[%d] moving actor, %d shapes (largest box side %.2f m), radius %.2f m, at %.1f m east %.1f m north, z %.2f",
                        f->fidx, f->bidx, si, c->ns, big, c->r, dx, dy, w[2]);
            }
    } __except(EXCEPTION_EXECUTE_HANDLER) {}
    ShimLog("  fluid[%d] burst %d:   near: %d static shapes, %d captured moving actors listed; %d level scenes (%d shapes) have no offset for this burst",
            f->fidx, f->bidx, listed, dyn, noOff, noOffShapes);
}

/* Draw one burst's latest step into GRAW's render buffer at *liveIo, map more of its
 * surroundings, and mark it to start its next step (Kick28All). */
static void TickBurst28(DummyFluid* fl, Burst28* f, float dt, unsigned* liveIo) {
    if (f->dead28) return;
    const int late = !Collect28(f, 0);                   /* v60: still stepping -> draw the previous step */
    if (f->dead28) return;
    ++f->frames28;
    if (f->frames28 == 1 || f->frames28 == 40 || f->frames28 == 360) SurveyRaised28(fl, f, true);   /* v120c/d */
    SurveyRaised28(fl, f, false);                         /* v120d: one row of rays a frame */
    if (f->frames28 == 120)
        ShimLog("  fluid[%d] burst %d: game thread waited avg %.3f ms (max %.2f) for its background 2.8.3 step "
                "over 120 frames (%u particles); %d frame(s) drawn from the previous step while it ran late, %d wait(s) for SDK work; "
                "ground snap: %u draws, avg %.3f m, max %.3f m",
                f->fidx, f->bidx, f->waitMs28 / 120.0, f->waitMax28, f->n28, f->late28, f->forced28, f->snapN28,
                f->snapN28 ? f->snapSum28 / f->snapN28 : 0.0, f->snapMax28);

    if (f->frames28 == 300 && g_cfgStyle == 2 && f->snapN28)
        ShimLog("  fluid[%d] burst %d: visible ground recovery: %u draws, %u shared floor samples, peak lift %.3f m",
                f->fidx, f->bidx, f->snapN28, f->snapRayN28, f->snapMax28);
    if (f->frames28 == 300 && !f->authored28 && (g_cfgSettle > 0.0f || g_cfgCreep > 0.0f))   /* v72 */
        ShimLog("  fluid[%d] burst %d: settle: %d flecks stopped in its first %.1f s (%d slower than %.2f m/s, %d creeping downhill below %.2f m/s), "
                "%d knocked loose again (%d crossed the old range in one step), %d settling checks without ground contact, %d with a draw height gap",
                f->fidx, f->bidx, f->settleSlow28 + f->settleCreep28, f->t28, f->settleSlow28, g_cfgSettle, f->settleCreep28,
                g_cfgCreep, f->settleKick28, f->settleKickCross28, f->settleNoContact28, f->settleDrawGap28);
    int snapBudget = F28_SNAP_BUDGET;
    const bool deepCardGap = g_cfgStyle == 2 && f->mFloor28 - f->o28z > F28_SNAP_MAX;
    const bool nativeLife = f->lifeOut28 && f->lifeSeconds28 > 0.0f;
    unsigned live = *liveIo, mine = 0, n = f->n28 < f->max28 ? f->n28 : f->max28;
    f->t28 += dt;
    float ramp = f->t28 / F28_SRC_RAMP;                 /* v48e: 0 -> 1 over the first 0.15 s */
    if (ramp > 1.0f || f->stream28 || f->authored28) ramp = 1.0f;
    ramp = 1.0f - (1.0f - ramp) * (1.0f - ramp);       /* ease-out */
    __try {
        for (unsigned i = 0; i < n; i++) {
            unsigned id = f->id28[i];
            if (id >= f->max28) continue;
            float frac = 0.0f;
            if (nativeLife) {
                const float remaining = fminf(f->lifeSeconds28, fmaxf(0.0f, f->lifeOut28[i]));
                frac = 1.0f - remaining / f->lifeSeconds28;
                if (!f->authored28) f->age28[id] = f->lifeSeconds28 - remaining;
            } else if (!f->authored28) {
                f->age28[id] += dt;
                const float ml = f->maxLife28[id];
                if (f->age28[id] >= ml) continue;       /* expired */
                frac = fminf(1.0f, f->age28[id] / ml);
            }
            mine++;
            if (live >= fl->cap) continue;              /* clamp to GRAW's current buffer */
            const float* lp = &f->pos28[i * 3];
            const float* lv = &f->vel28[i * 3];
            BYTE* dst = fl->bufPos + (size_t)live * fl->posStride;
            float wx = lp[0] + f->o28x;                 /* local Y-up -> world Z-up */
            float wy = lp[2] + f->o28y;
            float wz = lp[1] + f->o28z;
            if (ramp < 1.0f) {                          /* drawn out of the impact point */
                wx = f->srcX28 + (wx - f->srcX28) * ramp;
                wy = f->srcY28 + (wy - f->srcY28) * ramp;
                wz = f->srcZ28 + (wz - f->srcZ28) * ramp;
            }
            int still = 0;                              /* v72: settled -> drawn where it stopped */
            int settle = 0;
            float settleSpeed = 0.0f;
            if (!f->authored28 && (g_cfgSettle > 0.0f || g_cfgCreep > 0.0f)) {
                const float sp = sqrtf(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]);
                float* fp = &f->fp28[id * 3];
                if (!late && f->frz28[id] == 2) {
                    // A pin is only valid if the new collision still supports
                    // the particle at the old anchor. Otherwise let it fall.
                    const float dx = wx - fp[0], dy = wy - fp[1], dz = wz - fp[2];
                    const bool supported = HasParticleGroundContact28(f, i) &&
                        dx * dx + dy * dy + dz * dz <= F28_SETTLE_DRAW_TOL * F28_SETTLE_DRAW_TOL;
                    f->frz28[id] = supported ? 1 : 0;
                    if (!supported && f->drawFall28 && !f->drawFall28[id].active)
                        f->drawFall28[id] = {fp[2], 0.0f, true};
                }
                if (f->frz28[id]) {
                    const float dx = wx - fp[0], dy = wy - fp[1], dz = wz - fp[2];
                    const float distance2 = dx * dx + dy * dy + dz * dz;
                    SettledMotion28& prev = f->settledMotion28[id];
                    const bool inRange = distance2 <= F28_SETTLE_KICK_RANGE2;
                    const bool wasInRange = prev.dx * prev.dx + prev.dy * prev.dy + prev.dz * prev.dz <= F28_SETTLE_KICK_RANGE2;
                    bool kicked = inRange && sp > F28_SETTLE_KICK;
                    /* A hit can carry the simulation past the radius between fetches.
                     * PhysX can also push the position without imparting much velocity. */
                    if (!kicked && wasInRange && !late) {
                        const float step = f->kickDt28;
                        const float impactSpeed = fmaxf(F28_SETTLE_KICK, prev.speed + WORLD_GRAVITY * step + F28_SETTLE_KICK_MARGIN);
                        const float minTravel = fmaxf(F28_SETTLE_PUSH_MIN, impactSpeed * step);
                        const float mx = dx - prev.dx, my = dy - prev.dy, mz = dz - prev.dz;
                        kicked = sp > impactSpeed || (step > 0.0f && mx * mx + my * my + mz * mz > minTravel * minTravel);
                    }
                    if (!late && kicked) {
                        f->frz28[id] = 0; f->slowT28[id] = 0.0f; f->settleKick28++;
                        if (!inRange) f->settleKickCross28++;
                        if (f->drawFall28) f->drawFall28[id] = {};
                    } else {
                        if (!late) prev = {dx, dy, dz, sp};
                        wx = fp[0]; wy = fp[1]; wz = fp[2]; still = 1;
                    }
                } else if (!late) {
                    settle = ParticleSettleCandidate28(f, id, i, sp, lv[1], dt);
                    settleSpeed = sp;
                }
            }
            const float simZ = wz;
            if (!f->authored28 && NeedsGroundDrawCheck28(f, wz, lv[1], still != 0)) {
                const float ground = deepCardGap ? CardGroundDraw28(f, wx, wy) : Ground28(f, id, wx, wy, &snapBudget);
                if (ground > wz && ground > f->o28z) {
                    const float lift = ground + F28_SNAP_LIFT - wz;
                    wz += lift;
                    if (f->frames28 <= 300) {
                        f->snapN28++; f->snapSum28 += lift;
                        if (lift > f->snapMax28) f->snapMax28 = lift;
                    }
                }
            }
            if (f->drawFall28) wz = CardDrawFall28(f->drawFall28[id], simZ, wz, dt);
            if (settle && fabsf(wz - simZ) <= F28_SETTLE_DRAW_TOL) {
                float* fp = &f->fp28[id * 3];
                f->frz28[id] = 1; fp[0] = wx; fp[1] = wy; fp[2] = simZ; still = 1;
                f->settledMotion28[id] = {0.0f, 0.0f, 0.0f, settleSpeed};
                if (settle == 1) f->settleSlow28++; else f->settleCreep28++;
            } else if (settle) {
                f->settleDrawGap28++;
                f->slowT28[id] = 0.0f;
            }
            ((float*)dst)[0] = wx;
            ((float*)dst)[1] = wy;
            ((float*)dst)[2] = wz;
            if (fl->bufVel && fl->velStride >= 12) {
                BYTE* v = fl->bufVel + (size_t)live * fl->velStride;
                if (still) { ((float*)v)[0] = ((float*)v)[1] = ((float*)v)[2] = 0.0f; }
                else { ((float*)v)[0] = lv[0]; ((float*)v)[1] = lv[2]; ((float*)v)[2] = lv[1]; }
            }
            if (fl->bufLife && fl->lifeStride >= 4) {
                *(float*)(fl->bufLife + (size_t)live * fl->lifeStride) = LIFE_VALUE(fl->gameB, frac);
            }
            if (fl->bufDensity && fl->densStride >= 4)
                *(float*)(fl->bufDensity + (size_t)live * fl->densStride) = f->authored28 ? f->densityOut28[i] : 1.0f;
            if (fl->bufId && fl->idStride >= 4)
                *(unsigned*)(fl->bufId + (size_t)live * fl->idStride) = id + f->idBase;
            live++;
        }
        *liveIo = live;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        ShimLog("  fluid[%d] burst %d: exception writing render buffer (2.8 path)", f->fidx, f->bidx);
        f->dead28 = 1;
        return;
    }
    if (late) { f->late28++; return; }                  /* v60: its scene is busy -- no stream/map/chunks/kick */
    /* Before the first fetch, the initial batch is already counted at creation.
     * A fresh fetch and draw let expired flecks give up their slots. */
    if (f->stream28 && f->frames28 > 1) f->poolLive28 = mine;
    // GRAW can recycle the DummyEmitter address while old flecks are alive.
    // Stop only future births. Particles already in the scene keep their ages.
    const bool released = !f->sourceEmitter28 || !f->sourceEmitter28->inUse ||
                          f->sourceEmitter28->serial != f->sourceSerial28;
    if (DeferredPool28(f) && f->emLeft28 && released) {
        ShimLog("  fluid[%d] burst %d: shared pool emitter ended, cancelled %u pending flecks",
                f->fidx, f->bidx, f->emLeft28);
        f->emLeft28 = 0;
    }
    if (f->nativeEmitter28 && released) {
        __try { ((PFN28_Release)VT28(f->fluid28, 2))(f->fluid28, NULL, f->nativeEmitter28); }
        __except(EXCEPTION_EXECUTE_HANDLER) { f->dead28 = 1; return; }
        f->nativeEmitter28 = NULL;
    }
    if (f->authored28 ? !f->nativeEmitter28 && n == 0
                     : mine == 0 && !f->emLeft28 && (n > 0 || f->stream28)) {
        f->dead28 = 1;
        return;
    }
    CardGroundStep28(f);
    if (f->mWallWork28 || f->mPolyCur28 < f->mNPoly28 || f->mReplacePrismCur28 < f->mReplacePrismEnd28 ||
        f->mNativeFluidRefresh28 || (f->mNShp28 && !f->mShpAdded28 && !f->mShpFail28))
        MeshStep28(f, F28_MESH_MS, 1e30f);
    if (f->stream28) StreamEmit28(fl, f, dt);           /* keep this tick's new flecks out of the refresh */
    if (g_cfgStyle != 2) {
        if (!f->mDone28) MapStep28(f, F28_MAP_RAYS_FRAME);
        else RecheckStep28(f, F28_MAP_RAYS_FRAME);
    }
    ChunkSync28(f);                                      /* v51: the game's flying chunks */
    f->kick28 = 1; f->kickDt28 = dt;                     /* v50: started by Kick28All */
}

/* v113: one scorecard line at shutdown -- which ground each grenade got, and how much the
 * draw had to lift flecks to hide them sinking. Counted once per burst when it finishes. */
static struct {
    LONG total, authored, other, nativePreload, nativeLive, nativeLate, nativeBake, nativeCombined;
    LONG fbLevel, fbRays, fbBake, fbNone;
    LONG lifted;                 /* bursts whose draw lifted a fleck more than 4 cm */
    LONG gpu;                    /* v120: card bursts whose debris fluid ended on the GPU */
    unsigned liftDraws; float liftMax;
} g_score28;

static void Score28(Burst28* f) {
    if (!f || f->scored28) return;
    f->scored28 = true;
    g_score28.total++;
    if (f->authored28) { g_score28.authored++; return; }
    if (g_cfgStyle != 2) { g_score28.other++; return; }
    if (f->gpu28) g_score28.gpu++;
    if (f->mDirectGround28) {
        if (f->mNativeBakeFloor28 && f->meshScene28 >= 0) g_score28.nativeCombined++;
        else if (f->mNativeBakeFloor28) g_score28.nativeBake++;
        else if (f->mNativeLate28) g_score28.nativeLate++;
        else if (f->meshHow28 == 7 || f->meshHow28 == 8) g_score28.nativePreload++;
        else g_score28.nativeLive++;
    } else if (f->mesh28 && f->meshScene28 >= 0) g_score28.fbLevel++;
    else if (f->mesh28 && f->mRayGround28) g_score28.fbRays++;
    else if (f->mesh28 || !f->noSafetyPlane28) g_score28.fbBake++;
    else g_score28.fbNone++;
    if (f->snapMax28 > 0.04f) g_score28.lifted++;
    g_score28.liftDraws += f->snapN28;
    if (f->snapMax28 > g_score28.liftMax) g_score28.liftMax = f->snapMax28;
}

static void ScoreReport28() {
    for (int i = 0; i < MAX_FLUIDS; i++)                 /* bursts still alive at exit */
        if (g_fluids[i].inUse) for (int b = 0; b < g_fluids[i].nB28; b++) Score28(g_fluids[i].b28[b]);
    const LONG card = g_score28.total - g_score28.authored - g_score28.other;
    const LONG native = g_score28.nativePreload + g_score28.nativeLive + g_score28.nativeLate + g_score28.nativeBake + g_score28.nativeCombined;
    ShimLog("SCORECARD: %ld grenade/launcher bursts: %ld on native ground (%ld live level, %ld preload file, %ld late live level, "
            "%ld game bake, %ld bake + aligned level) = %.0f%%; "
            "%ld fallback (%ld bake + level prisms, %ld ground from game rays, %ld bake only, %ld no ground at all); "
            "%ld burst(s) lifted flecks > 4 cm (peak %.1f cm, %u lifted draws); %ld authored effects, %ld other",
            card, native, g_score28.nativeLive, g_score28.nativePreload, g_score28.nativeLate, g_score28.nativeBake, g_score28.nativeCombined,
            card ? 100.0 * native / card : 0.0,
            g_score28.fbLevel + g_score28.fbRays + g_score28.fbBake + g_score28.fbNone,
            g_score28.fbLevel, g_score28.fbRays, g_score28.fbBake, g_score28.fbNone,
            g_score28.lifted, g_score28.liftMax * 100.0f, g_score28.liftDraws, g_score28.authored, g_score28.other);
    if (g_cfgGpu)
        ShimLog("SCORECARD: %ld of %ld grenade/launcher bursts ran their debris on the GPU (%s)", g_score28.gpu, card,
                g28GpuAvailable ? "GPU PhysX available" : "GPU PhysX unavailable");
}

/* Step every live burst of this game fluid; release the finished ones. */
static void Tick28(DummyFluid* fl, float dt) {
    unsigned live = 0;
    for (int i = 0; i < fl->nB28; i++) TickBurst28(fl, fl->b28[i], dt, &live);
    for (int i = 0; i < fl->nB28; ) {             /* finished bursts: staged release (v47l) */
        Burst28* b = fl->b28[i];
        int gone = 0;
        if (b->dead28 && b->fly28) Collect28(b, 1); /* v60: (only if it died mid-step) */
        if (b->dead28) {                          /* v48c: the worker cleans it up (and frees it) */
            Score28(b);                           /* v113 */
            if (b->faulted28) {                   /* v122: a faulted scene is never touched again (leaked) */
                ShimLog("  fluid[%d] burst %d: its scene faulted: left unreleased (and never reused)", b->fidx, b->bidx);
                gone = 1;
            } else if (!b->relFrames28 && Handoff28(b)) gone = 1;
            else if (StepRelease28(b)) { HeapFree(GetProcessHeap(), 0, b); gone = 1; }   /* (never a faulted one) */
        }
        if (gone) { fl->b28[i] = fl->b28[--fl->nB28]; fl->b28[fl->nB28] = NULL; }
        else i++;
    }
    if (fl->numOut) __try { *fl->numOut = live; } __except(EXCEPTION_EXECUTE_HANDLER) {}
}

static void ReleaseFluidState(DummyFluid* f) {
    EnterCriticalSection(&g_fluidLock);
#if ENABLE_PHYSX28_FLUID
    if (g28State > 0) Collect28All(1);     /* v50: releasing a scene is SDK-level */
    if (g_pc28.f && g_pc28.fl == f) Start28Abort("its fluid was released");   /* v59 */
#endif
    if (f->inUse) {
        for (int i = 0; i < f->nB28; i++) {
            Score28(f->b28[i]);
            if (f->b28[i]->faulted28) continue;     /* v122: a faulted scene and its buffers stay untouched */
            Free28(f->b28[i]); HeapFree(GetProcessHeap(), 0, f->b28[i]);
        }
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

    unsigned target = g_cfgCount;
    if (g_cfgSharedParticleCap && g_cfgStyle == 2 && f->effect.maxParticles)
        target = min(target, f->effect.maxParticles);

    /* Emission pass: ONE burst per emitter (a single debris shower, not a
     * sustained fountain). We still integrate + write every frame, so the
     * burst keeps rendering across the game's buffer growth. Latch `emitted`
     * only once particles actually spawn. */
    unsigned aliveNow = 0;
    for (unsigned i = 0; i < f->nParts; i++) if (f->parts[i].alive) aliveNow++;
#if ENABLE_PHYSX28_FLUID
    if (g_pc28.f && g_pc28.fl == f && !g_pc28.em->inUse) {
        if (g_pc28.f->authored28 || DeferredPool28(g_pc28.f)) Start28Abort("its effect stopped emitting");
        else Create28(f, g_pc28.em);   /* v59: finish starting a grenade after emitter release */
    }
#endif
    for (int e = 0; e < MAX_EMITTERS_PER_FLUID; e++) {
        DummyEmitter* em = &f->emitters[e];
        if (!em->inUse || em->emitted) continue;
#if ENABLE_PHYSX28_FLUID
        /* v45: try a REAL 2.8.3 fluid first; fall back to the v44 sim below */
        /* v47j: every emitter (rapid rockets reuse the live fluid) gets its own burst */
        if (f->use28 || !f->tried28 || em->authored) {
            int ok = Create28(f, em);
            if (ok) f->use28 = 1;                       /* v59: 2 = still starting over the next frames */
            if (ok == 2) continue;
            if (f->use28) { em->emitted = 1; continue; }
        }
#endif
        if (em->authored) {
            ShimLog("  fluid[%d]: authored effect could not start on PhysX 2.8.3", (int)(f - g_fluids));
            em->emitted = 1;
            continue;
        }
        int n = (int)target - (int)aliveNow;
        if (n <= 0) continue;
        int sp = EmitBurst(f, em->ox, em->oy, em->oz, em->floorZ, n,
                           em->speed * SPEED_SCALE * g_cfgThrow, em->life * LIFETIME_SCALE);
        aliveNow += sp;
        if (sp > 0) em->emitted = 1;
    }

#if ENABLE_PHYSX28_FLUID
    if (f->use28) { Tick28(f, dt); return; }
#endif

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
                    *(float*)(f->bufLife + (size_t)live * f->lifeStride) = LIFE_VALUE(f->gameB, frac);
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

static void TickFluidsForScene(void* scene, float dt, bool fetched) {
    EnterCriticalSection(&g_fluidLock);
#if ENABLE_PHYSX28_FLUID
    if (g28State > 0) { Collect28All(0); DrainMeshes28(); }  /* v60: finished steps; a late one is drawn from its last */
    g_cardGroundDeadline28 = 0;
    ChunkSnapshot28();                                        /* v51: the game's dynamic actors */
    TraceActors();
    g_nCardChunk = -1;
    bool captureMirrors = fetched && g_cfgStyle == 2 && g_cfgChunks;
#endif
    for (int i = 0; i < MAX_FLUIDS; i++) {
        DummyFluid* fl = &g_fluids[i];
        if (!fl->inUse || fl->ownerScene != scene) continue;
#if ENABLE_PHYSX28_FLUID
        if (captureMirrors && fl->hasDebrisEmitter) {
            CaptureCardChunks28(scene);
            captureMirrors = false;
        }
#endif
        TickFluid(fl, dt);
    }
#if ENABLE_PHYSX28_FLUID
    if (g28State > 0) Kick28All();                            /* steps start here (a late one keeps running) */
#endif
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
        unsigned simCap = f->cap > g_cfgCount ? f->cap : g_cfgCount;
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

static bool IsTunedDebrisEffect(const EffectFluid233& fluid, const DummyEmitter& em) {
    /* The grenade and launcher descriptors recorded in GRAW share this signature. */
    return fluid.maxParticles == 2000 && fluid.method == 2 && em.maxParticles == 1800 &&
           em.type == 2 && em.shape == 2 && em.rate == 4000.0f && em.life == 5.0f &&
           em.randomAngle > 1.55f && em.randomAngle < 1.59f &&
           (em.speed == F28_HAND_GRENADE_SPEED || em.speed == F28_LAUNCHER_SPEED);
}

static void* __fastcall Hook_CreateEmitter(void* thisPtr, void* edx, const void* desc) {
    (void)edx;
    DummyFluid* f = (DummyFluid*)thisPtr;
    if (!f || !IsOurFluid(f)) return NULL;

    float ox = 0, oy = 0, oz = 0, speed = 0, life = 0, rate = 0;
    float ax = 0.0f, ay = 0.0f, az = 1.0f, ra = 1.5707963f, rp[3] = { 0.0f, 0.0f, 0.0f };
    if (desc) {
        const BYTE* d = (const BYTE*)desc;
        {   /* v58: a PhysX emitter shoots along its local Z = rotation column 2 (row-major) */
            float x = SafeReadF(d + ED_ROT + 0x08), y = SafeReadF(d + ED_ROT + 0x14), z = SafeReadF(d + ED_ROT + 0x20);
            float l = sqrtf(x * x + y * y + z * z);
            if (l > 0.9f && l < 1.1f) { ax = x / l; ay = y / l; az = z / l; }
            float r = SafeReadF(d + ED_RANDOMANGLE);
            if (r > 0.05f && r <= 3.1415927f) ra = r;
            for (int q = 0; q < 3; q++) {                         /* v74 */
                const float v = SafeReadF(d + ED_RANDOMPOS + q * 4);
                rp[q] = v >= 0.0f && v <= 5.0f ? v : 0.0f;
            }
        }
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
        e->ax = ax; e->ay = ay; e->az = az; e->randAngle = ra;
        e->rpos[0] = rp[0]; e->rpos[1] = rp[1]; e->rpos[2] = rp[2];      /* v74 */
        e->serial++;
        if (desc) {
            const BYTE* d = (const BYTE*)desc;
            e->type = SafeReadU(d + ED_TYPE);
            e->maxParticles = SafeReadU(d + ED_MAXPARTICLES);
            e->shape = SafeReadU(d + ED_SHAPE);
            e->flags = SafeReadU(d + ED_FLAGS);
            e->randomAngle = SafeReadF(d + ED_RANDOMANGLE);
            for (int i = 0; i < 2; i++) e->dimensions[i] = SafeReadF(d + ED_DIMENSION + i * 4);
            for (int i = 0; i < 3; i++) e->randomPos[i] = SafeReadF(d + ED_RANDOMPOS + i * 4);
            for (int i = 0; i < 9; i++) e->rot[i] = SafeReadF(d + ED_ROT + i * 4);
        }
        e->authored = desc && !IsTunedDebrisEffect(f->effect, *e);
        if (!e->authored) f->hasDebrisEmitter = true;
        if (e->authored && e->maxParticles >= 10000 && e->life >= 5.5f) f->dustFall = true;   /* v89k */
        e->accum   = 0.0f;
        e->emitted = 0;
        /* Find the real floor under the blast so debris falls to the ground
         * (past ledges etc.), not to the explosion's own height. */
        {
            int hit = 0;
            e->floorZ = RaycastFloorZ(f->ownerScene, ox, oy, oz, oz, &hit);
            e->floorHit = hit != 0;
            ShimLog("  floor raycast @(%.1f,%.1f,%.1f): %s z=%.2f",
                    ox, oy, oz, hit ? "HIT" : "MISS", e->floorZ);
        }
        f->emitterCount++;
    }
    LeaveCriticalSection(&g_fluidLock);

    ShimLog("createEmitter @ (%.1f,%.1f,%.1f) rate=%.1f speed=%.1f life=%.2f axis=(%.2f,%.2f,%.2f) cone=%.0f deg floorZ=%.2f -> 0x%08X (%s)",
            ox, oy, oz, rate, speed, life, ax, ay, az, (e && e->authored ? e->randomAngle : ra) * 57.29578f,
            e ? e->floorZ : 0.0f, (DWORD)e,
            e && e->authored ? "authored" : "debris");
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

static DWORD g_mainTid = 0;                  /* v51: the thread that steps the game's physics */
static void SceneFly(void* scene, int fly) {
    for (int i = 0; i < g_sceneCount; i++)
        if (g_scenes[i] == scene) { g_sceneFly[i] = fly; if (fly) g_sceneSimAt[i] = GetTickCount(); return; }
}
static void __fastcall Hook_Simulate(void* thisPtr, void* edx, float dt) {
    (void)edx;
    g_lastDt = dt;
    SceneFly(thisPtr, 1);
    if (g_origSimulate) g_origSimulate(thisPtr, dt);
}

/* ── v51: diagnostics ([Diagnostics] in PhysXShim.ini) ──────────────────
 * Profile=1: every 1 ms each thread is sampled (suspended just long enough to read
 * EIP); every 10 s the log shows where the game thread's time went, by module, and
 * its top hot spots. Module names are looked up only after the thread is resumed
 * (a suspended thread may hold the loader lock).
 * PhysXTrace=1: the 2.3.3 scene, SDK and actor vtables and the shim's own fluid and
 * emitter vtables get a counting stub per slot; every 30 s the log shows each called
 * slot with call counts by calling module. */
static HMODULE g_shimMod = NULL;
static const char* const kDiagMods[8] = { "graw.exe", "PhysXCore 2.3.3", "PhysXCore 2.8.3", "shim", "CUDA", "D3D/driver", "Windows", "other" };
static struct { DWORD lo, hi; int idx; } g_modR[96];
static volatile LONG g_nModR = 0;
static SRWLOCK g_modLock = SRWLOCK_INIT;
static int DiagModule(DWORD a, DWORD* baseOut) {
    LONG n = g_nModR;
    for (LONG i = 0; i < n; i++) if (a >= g_modR[i].lo && a < g_modR[i].hi) { if (baseOut) *baseOut = g_modR[i].lo; return g_modR[i].idx; }
    HMODULE m = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) return 7;
    char path[MAX_PATH] = ""; GetModuleFileNameA(m, path, MAX_PATH); _strlwr(path);
    int idx = 7;
    if (m == GetModuleHandleA(NULL)) idx = 0;
    else if (m == g_hPhysXCore) idx = 1;
    else if (m == g28Core) idx = 2;
    else if (m == g_shimMod) idx = 3;
    else if (strstr(path, "cuda")) idx = 4;
    else if (strstr(path, "d3d") || strstr(path, "nvd3d") || strstr(path, "nvldum") || strstr(path, "nvgpucomp") || strstr(path, "dxgi")) idx = 5;
    else if (strstr(path, "\\windows\\")) idx = 6;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((BYTE*)m + ((IMAGE_DOS_HEADER*)m)->e_lfanew);
    AcquireSRWLockExclusive(&g_modLock);
    if (g_nModR < 96) { g_modR[g_nModR].lo = (DWORD)m; g_modR[g_nModR].hi = (DWORD)m + nt->OptionalHeader.SizeOfImage; g_modR[g_nModR].idx = idx; InterlockedIncrement(&g_nModR); }
    ReleaseSRWLockExclusive(&g_modLock);
    if (baseOut) *baseOut = (DWORD)m;
    return idx;
}

/* -- sampling profiler */
#define PROF_HOT 4096
static struct { DWORD addr; LONG n; } g_hot[PROF_HOT];   /* main-thread samples by 64-byte bucket */
static LONG g_profMain[8], g_profAll[8], g_profMainN, g_profAllN;
static void ProfAddHot(DWORD a) {
    DWORD b = a & ~63u; unsigned h = (b >> 6) * 2654435761u % PROF_HOT;
    for (int k = 0; k < 16; k++) {
        unsigned i = (h + k) % PROF_HOT;
        if (g_hot[i].addr == b) { g_hot[i].n++; return; }
        if (!g_hot[i].addr) { g_hot[i].addr = b; g_hot[i].n = 1; return; }
    }
}
static void ProfDump() {
    if (!g_profMainN && !g_profAllN) return;
    char line[512]; int o = 0;
    o += _snprintf(line + o, sizeof(line) - o, "profile 10 s: game thread (%ld samples):", g_profMainN);
    for (int i = 0; i < 8; i++) if (g_profMain[i]) o += _snprintf(line + o, sizeof(line) - o, " %s %.1f%%", kDiagMods[i], 100.0 * g_profMain[i] / g_profMainN);
    ShimLog("%s", line); o = 0;
    o += _snprintf(line + o, sizeof(line) - o, "  all threads (%ld samples):", g_profAllN);
    for (int i = 0; i < 8; i++) if (g_profAll[i]) o += _snprintf(line + o, sizeof(line) - o, " %s %.1f%%", kDiagMods[i], 100.0 * g_profAll[i] / (g_profAllN ? g_profAllN : 1));
    ShimLog("%s", line);
    for (int k = 0; k < 8; k++) {                       /* top game-thread hot spots */
        int best = -1; LONG bn = 0;
        for (int i = 0; i < PROF_HOT; i++) if (g_hot[i].n > bn) { bn = g_hot[i].n; best = i; }
        if (best < 0 || bn * 200 < g_profMainN) break;  /* < 0.5 % */
        DWORD base = 0; int m = DiagModule(g_hot[best].addr, &base);
        ShimLog("  hot spot %s+0x%X: %.1f%% of the game thread", kDiagMods[m], g_hot[best].addr - base, 100.0 * bn / g_profMainN);
        g_hot[best].n = -g_hot[best].n;
    }
    ZeroMemory(g_hot, sizeof(g_hot)); ZeroMemory((void*)g_profMain, sizeof(g_profMain)); ZeroMemory((void*)g_profAll, sizeof(g_profAll));
    g_profMainN = g_profAllN = 0;
}
static DWORD WINAPI ProfThread(void*) {
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId(), tids[256]; int nt = 0;
    DWORD lastEnum = 0, lastDump = GetTickCount();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        Sleep(1);
        DWORD now = GetTickCount();
        if (now - lastEnum > 1000) {
            nt = 0; lastEnum = now;
            HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te; te.dwSize = sizeof(te);
            if (sn != INVALID_HANDLE_VALUE && Thread32First(sn, &te)) do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && nt < 256) tids[nt++] = te.th32ThreadID;
            } while (Thread32Next(sn, &te));
            if (sn != INVALID_HANDLE_VALUE) CloseHandle(sn);
        }
        for (int i = 0; i < nt; i++) {
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tids[i]);
            if (!h) continue;
            DWORD eip = 0;
            if (SuspendThread(h) != (DWORD)-1) {
                CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(h, &c)) eip = c.Eip;
                ResumeThread(h);
            }
            CloseHandle(h);
            if (!eip) continue;
            int m = DiagModule(eip, NULL);                  /* after the resume */
            g_profAll[m]++; g_profAllN++;
            if (tids[i] == g_mainTid) { g_profMain[m]++; g_profMainN++; ProfAddHot(eip); }
        }
        if (now - lastDump >= 10000) { lastDump = now; ProfDump(); }
    }
#pragma warning(suppress: 4702)
    return 0;
}

/* -- call tracer */
#define TRACE_TABS 6
struct TraceTab { DWORD* vt; int n; const char* cls; DWORD orig[128]; volatile LONG cnt[128][8]; DWORD first[128][8]; };
static TraceTab g_tt[TRACE_TABS]; static volatile LONG g_ntt = 0;
static const char* TraceName(const char* cls, int s) {
    if (!strcmp(cls, "NpScene")) switch (s) { case 6: return "createActor"; case 27: return "getNbActors"; case 28: return "getActors";
        case 69: return "createFluid"; case 70: return "releaseFluid"; case 81: return "simulate"; case 83: return "fetchResults"; }
    if (!strcmp(cls, "NpActor")) switch (s) { case 9: return "getGlobalPose"; case 13: return "moveGlobalPose"; case 19: return "getNbShapes";
        case 20: return "getShapes"; case 22: return "getGroup"; case 26: return "isDynamic"; }
    if (!strcmp(cls, "NpPhysicsSDK")) switch (s) { case 4: return "createScene"; case 5: return "releaseScene"; case 12: return "createConvexMesh"; case 18: return "getHWVersion"; }
    return "";
}
static void __stdcall TraceNote(int id, DWORD ret) {
    TraceTab& t = g_tt[id >> 8]; int sl = id & 0xFF, m = DiagModule(ret, NULL);
    InterlockedIncrement(&t.cnt[sl][m]);
    if (!t.first[sl][m]) t.first[sl][m] = ret;
}
static void TraceVtable(DWORD* vt, int n, const char* cls) {
    if (!g_cfgTrace || !vt || g_ntt >= TRACE_TABS || n > 128) return;
    for (int i = 0; i < g_ntt; i++) if (g_tt[i].vt == vt) return;
    int ti = g_ntt;
    TraceTab& t = g_tt[ti]; t.vt = vt; t.n = n; t.cls = cls;
    BYTE* stubs = (BYTE*)VirtualAlloc(NULL, n * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!stubs) return;
    DWORD oldp;
    if (!VirtualProtect(vt, n * 4, PAGE_EXECUTE_READWRITE, &oldp)) return;
    for (int sl = 0; sl < n; sl++) {
        BYTE* q = stubs + sl * 32;
        t.orig[sl] = vt[sl];
        *q++ = 0x51; *q++ = 0x52;                                   /* push ecx; push edx */
        *q++ = 0xFF; *q++ = 0x74; *q++ = 0x24; *q++ = 0x08;         /* push [esp+8] (return address) */
        *q++ = 0x68; *(int*)q = (ti << 8) | sl; q += 4;             /* push id */
        *q++ = 0xB8; *(void**)q = (void*)TraceNote; q += 4;         /* mov eax, TraceNote */
        *q++ = 0xFF; *q++ = 0xD0;                                   /* call eax */
        *q++ = 0x5A; *q++ = 0x59;                                   /* pop edx; pop ecx */
        *q++ = 0xFF; *q++ = 0x25; *(DWORD**)q = &t.orig[sl];        /* jmp [orig] */
        vt[sl] = (DWORD)(stubs + sl * 32);
    }
    VirtualProtect(vt, n * 4, oldp, &oldp);
    FlushInstructionCache(GetCurrentProcess(), stubs, n * 32);
    InterlockedIncrement(&g_ntt);
    ShimLog("trace: %s vtable 0x%08X (%d slots) instrumented", cls, (DWORD)vt, n);
}
static void TraceDump() {
    for (int i = 0; i < g_ntt; i++) {
        TraceTab& t = g_tt[i];
        ShimLog("trace: %s calls by caller module (slot: module=count, first caller):", t.cls);
        for (int sl = 0; sl < t.n; sl++) {
            char line[512]; int o = 0, any = 0;
            for (int m = 0; m < 8; m++) if (t.cnt[sl][m]) {
                any = 1; DWORD base = 0; DiagModule(t.first[sl][m], &base);
                o += _snprintf(line + o, sizeof(line) - o, " %s=%ld(+0x%X)", kDiagMods[m], t.cnt[sl][m], t.first[sl][m] - base);
            }
            if (any) ShimLog("  [%3d] %-16s%s", sl, TraceName(t.cls, sl), line);
        }
    }
}
static DWORD WINAPI TraceThread(void*) { for (;;) { Sleep(30000); TraceDump(); } }
/* the game's actor vtable (seen once a scene has a validated actor) */
static void TraceActors() {
    static int done = 0;
    if (!g_cfgTrace || done || !g_hPhysXCore) return;
    __try {
        for (int si = 0; si < g_sceneCount && !done; si++) {
            void* sc = g_scenes[si];
            if (g_sceneFly[si] || *(DWORD*)sc - (DWORD)g_hPhysXCore != RVA233_SCENE_VT) continue;
            DWORD na = ((DWORD (__fastcall*)(void*, void*))VT28(sc, 27))(sc, NULL);
            void** acts = ((void** (__fastcall*)(void*, void*))VT28(sc, 28))(sc, NULL);
            if (na && acts && *(DWORD*)acts[0] - (DWORD)g_hPhysXCore == RVA233_ACTOR_VT) { TraceVtable(*(DWORD**)acts[0], 90, "NpActor"); done = 1; }
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { done = 1; }
}

/* v50: free address space in the log every 10 s. GRAW is 32-bit; with PhysX 2.3.3,
 * 2.8.3 and the CUDA runtime loaded it can run short (graw.exe can be given the
 * large-address-aware flag for 4 GB instead of 2 GB). */
static void LogAddressSpace() {
    static DWORD last = 0, lowest = 0xFFFFFFFF;
    DWORD now = GetTickCount();
    if (last && now - last < 10000) return;
    last = now;
    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return;
    DWORD freeMB = (DWORD)(ms.ullAvailVirtual >> 20), totalMB = (DWORD)(ms.ullTotalVirtual >> 20);
    if (freeMB < lowest) lowest = freeMB;
    ShimLog("memory: address space free %lu of %lu MB (lowest %lu MB)%s", freeMB, totalMB, lowest,
            totalMB < 3000 ? " -- graw.exe is not large-address-aware (2 GB limit)" : "");
}

static int __fastcall Hook_FetchResults(void* thisPtr, void* edx,
                                        unsigned fetchType, unsigned block,
                                        void* errorState) {
    (void)edx;
    int r = 1;
    LogAddressSpace();
    g_mainTid = GetCurrentThreadId();
    if (g_origFetchResults)
        r = g_origFetchResults(thisPtr, fetchType, block, errorState);
    if (r) { SceneFly(thisPtr, 0); ChunkCapture233(thisPtr); }   /* v53: idle now: capture its chunks */
    TickFluidsForScene(thisPtr, g_lastDt, r != 0);
    return r;
}

static void* __fastcall Hook_CreateScene(void* thisPtr, void* edx, const void* desc);

/* ── v70b: what the game gave the AGEIA card for the debris to collide with ──
 * graw.exe (RE 2026-12-04): each debris effect's <sample mirror_radius=600 slot_mask=...
 * dynamic collide_as_ray max_mesh_vertices_soft/hard min_area=1000> (parsed by
 * 0x692DD0 into: mask +0, radius +8, dynamic +0xC, collide_as_ray +0xD, soft +0x10,
 * hard +0x14, min_area +0x18) drives a world query around the blast (0x6925A0 ->
 * callback 0x6924F0 -> 0x579AA0 mirrors each body into the fluid's scene: boxes and
 * convexes as static actors, as the recordings show). Mesh triangles are collected as a
 * triangle soup and baked once (0x577DF0 -> 0x574160) with NxCooking's
 * NxCookFluidHardwareTriangles(restPPM 50, kernelRadiusMult 1.2, motionLimitMult 3.6,
 * packetSizeMult 256, float3* soup, nTriangles, stream), then handed to the fluid's
 * scene through NxScene vtable slot 77 (one NxStream& argument, returns bool:
 * presumably createFluidHardwareTriangleMesh, after the four implicit-mesh slots 73-76).
 * The PPU's fluid collided with exactly those triangles. This build logs each bake and
 * saves its soup (PhysXBake-N.bin, first 24), and logs slot 77 -- to see whether the
 * game still bakes under the software core and in which frame the triangles are. */
typedef unsigned char (__cdecl* PFN_CookFluidHw)(float, float, float, unsigned, const float*, unsigned, void*);
static PFN_CookFluidHw g_origCookFluidHw = NULL;
typedef unsigned char (__fastcall* PFN_Scene77)(void*, void*, void*);
static PFN_Scene77 g_origScene77 = NULL;
static volatile LONG g_nBake = 0;
static unsigned char __cdecl Hook_CookFluidHw(float ppm, float krm, float mlm, unsigned psm, const float* v, unsigned nTri, void* stream) {
    const LONG k = InterlockedIncrement(&g_nBake);
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
    int ok = 1;
    __try {
        for (unsigned i = 0; i < nTri * 3; i++) for (int c = 0; c < 3; c++) {
            const float x = v[i * 3 + c]; if (x < lo[c]) lo[c] = x; if (x > hi[c]) hi[c] = x;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    if (ok && k <= 24 && nTri && nTri < 1000000) {
        char path[MAX_PATH]; GetModuleFileNameA(NULL, path, MAX_PATH);
        char* s = strrchr(path, '\\'); if (s) s[1] = 0;
        char name[64]; sprintf(name, "PhysXBake-%ld.bin", k);
        strncat(path, name, MAX_PATH - strlen(path) - 1);
        FILE* f = fopen(path, "wb");
        if (f) {
            const float hdr[4] = { ppm, krm, mlm, (float)psm };
            fwrite(hdr, 4, 4, f); fwrite(&nTri, 4, 1, f); fwrite(v, 36, nTri, f); fclose(f);
        }
    }
    unsigned char r = 0;
    __try { r = g_origCookFluidHw ? g_origCookFluidHw(ppm, krm, mlm, psm, v, nTri, stream) : 0; }
    __except(EXCEPTION_EXECUTE_HANDLER) { r = 0; }
    if (ok && nTri < 200000) BakeKeep28(v, (int)nTri, (int)k);   /* An empty bake also replaces the scene's last bake. */
    if (!nTri)
        ShimLog("PPU bake %ld: NxCookFluidHardwareTriangles(restPPM %.1f, kernelRadius x%.2f, motionLimit x%.2f, packets x%u, 0 triangles) -> %d -- empty",
                k, ppm, krm, mlm, psm, r);
    else
        ShimLog("PPU bake %ld: NxCookFluidHardwareTriangles(restPPM %.1f, kernelRadius x%.2f, motionLimit x%.2f, packets x%u, %u triangles) -> %d; "
                "bounds (%.2f, %.2f, %.2f)-(%.2f, %.2f, %.2f)%s", k, ppm, krm, mlm, psm, nTri, r,
                lo[0], lo[1], lo[2], hi[0], hi[1], hi[2], k <= 24 ? " -- saved as PhysXBake-N.bin" : "");
    return r;
}
static unsigned char __fastcall Hook_Scene77(void* scene, void* edx, void* stream) {
    unsigned char r = 0;
    __try { r = g_origScene77 ? g_origScene77(scene, edx, stream) : 0; } __except(EXCEPTION_EXECUTE_HANDLER) { r = 0; }
    BakeFile28(scene);                                                 /* v71 */
    static LONG n = 0;
    if (InterlockedIncrement(&n) <= 200)
        ShimLog("PPU bake: scene %p vtable slot 77 (the baked triangles for its fluid) -> %d", scene, r);
    return r;
}
/* graw.exe's import of NxCookFluidHardwareTriangles -> Hook_CookFluidHw (once). */
static void HookBakeImport() {
    static int done = 0;
    if (done) return;
    done = 1;
    __try {
        BYTE* b = (BYTE*)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
        IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        for (IMAGE_IMPORT_DESCRIPTOR* id = (IMAGE_IMPORT_DESCRIPTOR*)(b + dir.VirtualAddress); id->Name; id++) {
            if (_stricmp((const char*)(b + id->Name), "NxCooking.dll")) continue;
            IMAGE_THUNK_DATA* nameT = (IMAGE_THUNK_DATA*)(b + (id->OriginalFirstThunk ? id->OriginalFirstThunk : id->FirstThunk));
            IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(b + id->FirstThunk);
            for (; nameT->u1.AddressOfData; nameT++, iat++) {
                if (IMAGE_SNAP_BY_ORDINAL(nameT->u1.Ordinal)) continue;
                const IMAGE_IMPORT_BY_NAME* ibn = (const IMAGE_IMPORT_BY_NAME*)(b + nameT->u1.AddressOfData);
                if (strcmp((const char*)ibn->Name, "NxCookFluidHardwareTriangles")) continue;
                DWORD old;
                if (!VirtualProtect(&iat->u1.Function, 4, PAGE_READWRITE, &old)) { ShimLog("PPU bake: VirtualProtect failed"); return; }
                g_origCookFluidHw = (PFN_CookFluidHw)iat->u1.Function;
                iat->u1.Function = (DWORD)Hook_CookFluidHw;
                VirtualProtect(&iat->u1.Function, 4, old, &old);
                ShimLog("PPU bake: hooked graw.exe's NxCookFluidHardwareTriangles import (was %p)", g_origCookFluidHw);
                return;
            }
        }
        ShimLog("PPU bake: graw.exe has no NxCookFluidHardwareTriangles import");
    } __except(EXCEPTION_EXECUTE_HANDLER) { ShimLog("PPU bake: exception hooking the import"); }
}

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
    if ((DWORD)vt - g_physxBase == RVA233_SCENE_VT) {                  /* v70b: the fluid's baked triangles */
        g_origScene77 = (PFN_Scene77)vt[77]; vt[77] = (DWORD)Hook_Scene77;
    }
    VirtualProtect(vt, size, oldProtect, &oldProtect);
    HookBakeImport();                                                  /* v70b */

    ShimLog("  Scene vtable patched (createFluid+backend%s%s)",
            simIdx >= 0 ? "+simulate" : "",
            fetchIdx >= 0 ? "+fetchResults" : "");
    if ((DWORD)vt - g_physxBase == RVA233_SCENE_VT) TraceVtable(vt, 87, "NpScene");   /* v51 */
    TraceVtable((DWORD*)g_fluidVtable, FLUID_VTABLE_SLOTS > 128 ? 128 : FLUID_VTABLE_SLOTS, "DummyFluid (shim)");
    TraceVtable((DWORD*)g_emitterVtable, EMITTER_VTABLE_SLOTS > 128 ? 128 : EMITTER_VTABLE_SLOTS, "DummyEmitter (shim)");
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
    TraceVtable(vt, 20, "NpPhysicsSDK");                                           /* v51 */
}

static void SceneSlotReset(int si) {           /* v57: a (re)used slot starts clean */
    if (si < 0 || si >= 32) return;
    g_nCap[si] = 0; g_capScanned[si] = 0; g_capAt[si] = 0; g_prevN[si] = 0; g_nBatch[si] = 0;
    g_sceneFly[si] = 0; g_sceneSimAt[si] = g_sceneBorn[si] = GetTickCount();
    g_sceneSet[si] = 0;                        /* v63: in no set until a set claims it */
    LvlFree(si);                               /* v69: its level triangles (read again at its first fetch) */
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
        BakeForget28(result);
        /* v57: the game creates a scene for every new debris effect (v56 log: 11 in a
         * minute), so the offset is no longer reset here, and once the list is full the
         * slot of the scene idle longest (released scenes stop stepping) is reused. */
        int slot = -1;
        for (int i = 0; i < g_sceneCount; i++)
            if (g_scenes[i] == result) { slot = i; break; }
        if (slot < 0 && g_sceneCount < MAX_SCENES) slot = g_sceneCount++;
        if (slot < 0) {
            const DWORD now = GetTickCount(); DWORD idle = 5000;
            for (int i = 0; i < g_sceneCount; i++)
                if (!g_sceneFly[i] && now - g_sceneSimAt[i] > idle) { idle = now - g_sceneSimAt[i]; slot = i; }
            if (slot >= 0) ShimLog("  scene list full: slot %d reused (idle %lu s)", slot, idle / 1000);
            else ShimLog("  scene list full and every scene is stepping -- scene 0x%08X not tracked", (DWORD)result);
        }
        if (slot >= 0) {
            g_scenes[slot] = result; SceneSlotReset(slot);
            const DWORD now = GetTickCount();                 /* v61/v63: a set of chunk scenes? */
            if (now - g_csLastAt <= 100) { if (g_csRun < 4) g_csRunSi[g_csRun] = slot; g_csRun++; }
            else { g_csRun = 1; g_csRunSi[0] = slot; }
            g_csLastAt = now;
            if (g_csRun == 2) OffSetNew(g_csRunSi[0], g_csRunSi[1], now);
            else if (g_csRun > 2 && g_runSet >= 0) g_sceneSet[slot] = g_runSet + 1;
        }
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
    strncpy(g_enginePath, corePath, MAX_PATH - 1);   /* also used to find PhysX 2.8.3 */
    g_enginePath[MAX_PATH - 1] = 0;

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

    if (sdk) {
        ShimLog("  SDK created 0x%08X", (DWORD)sdk);
        PatchSDKVtable(sdk);
        LoadLevelPreload28();   /* Read the optional export before the first effect needs it. */
        /* v120b: with GPU debris on, opening the 2.8.3 SDK takes ~130 ms (CUDA start-up; 2 ms
         * without hardware). Do it here, while the game starts, not on the first blast. */
        if (g_cfgGpu && g_cfgStyle == 2) Init28();
    }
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

/* ── v49: PhysXShim.ini ───────────────────────────────────────────── */
static const char* k_iniTemplate =
    "; PhysX Shim settings for GRAW. Delete this file to get the defaults back.\n"
    "; Changes take effect the next time the game starts.\n"
    "; Other fluid effects use their own emitter and fluid settings, with SpeedCap applied.\n"
    "[Debris]\n"
    "; particles per explosion (100-3000). More = denser but costs more CPU.\n"
    "DebrisCount=1800\n"
    "; Card mode. 0 = independent bursts, 1 = discard excess flecks,\n"
    "; 2 = wait for free slots in the same fluid while the emitter is active.\n"
    "SharedParticleCap=0\n"
    "; sprite size, 1.0 = the game's own 9 cm flecks\n"
    "SizeScale=1.0\n"
    "; launch speed multiplier (card mode scales SpeedCap, up to the cap)\n"
    "ThrowScale=1.0\n"
    "; game = the effect's own colour (grey darkening to near-black), red = test tint,\n"
    "; or a fixed colour as RRGGBB hex, e.g. 201810 for blackish brown\n"
    "Color=game\n"
    "; how much debris sticks where it lands on flat ground (0-1); lower slides further.\n"
    "; 0.008 = flows out like on the AGEIA card, 0.005 = v66, 0.01 = v65, 0.9 = v63\n"
    "GroundStickiness=0.008\n"
    "; how much debris bounces (0-1); 0 = like the card (no bounce), 0.3 = v64, 0.05 = v63\n"
    "Bounce=0\n"
    "; how quickly debris slows down in the air and while sliding (0-5, per second);\n"
    "; 0.3 = like the card, 0.2 = v66, 0.6 = v64, 0 = v63\n"
    "Damping=0.3\n"
    "; 1 = apply the launcher-specific damping, static bounce and ground stickiness in card mode\n"
    "LauncherContact=1\n"
    "; hand grenade debris in card mode: lift = upward push (specks above the awning) with\n"
    "; HandGrenadeSpread of the sideways throw; launcher = the launcher's throw and contact;\n"
    "; general = full throw with the general settings (before v109)\n"
    "HandGrenade=lift\n"
    "; sideways throw with HandGrenade=lift (0.1-1); 0.55 = v114, 0.37 = v111 (narrower)\n"
    "HandGrenadeSpread=0.55\n"
    "; 1 = run grenade debris on an NVIDIA GPU (32-bit CUDA) when it lands on verified level\n"
    "; triangles; other bursts, and PCs without GPU PhysX, stay on the CPU (experimental)\n"
    "Gpu=0\n"
    "; 1 = grenade debris also lands on car roofs the game's rays see (not on the card; off = authentic)\n"
    "RaisedColliders=0\n"
    "; 1 = a hand grenade lying on the ground throws its debris straight up instead of along the\n"
    "; game's sideways axis, half into the ground (not what the game asks for; 0 = authentic)\n"
    "HandGrenadeUpright=0\n"
    "; per-step stickiness on flying chunks (0-1)\n"
    "SlideStickiness=0.1\n"
    "; a fleck on the ground slower than this (m/s) stops where it is (v72; 0 = off)\n"
    "; an impact can move a settled fleck again\n"
    "SettleSpeed=0.3\n"
    "; a fleck on the ground slower than this (m/s) that isn't slowing down -- a shallow\n"
    "; slope is pulling it -- stops too, so debris doesn't drain into the road's drainage\n"
    "; dips and lie there in lines (v72; 0 = off, debris creeps downhill)\n"
    "CreepSpeed=1.0\n"
    "; fastest a fleck may move, and with Style=card its launch speed (m/s); 8.64 = the\n"
    "; speed measured in a PPU video (default); 6 = v74b; 4.32 = a tight, dense patch;\n"
    "; 0 = use the converted emitter speed, with the legacy motion limit\n"
    "SpeedCap=8.64\n"
    "; 1 = debris collides with moving objects; card debris uses the game's selected shapes.\n"
    "ChunkCollision=1\n"
    "; how much debris bounces off flying chunks (0-1); 0.1 = the card default\n"
    "ChunkBounce=0.1\n"
    "; debris physics steps per second (60-240); 120 gives finer kerb, slope and car collisions\n"
    "; and costs more CPU. GroundStickiness is calibrated at 60 Hz and converted internally.\n"
    "StepRate=120\n"
    "; card = like the AGEIA card (default): GRAW's own emitter, 4000 flecks a second for\n"
    ";        0.45 s, sprayed over a half sphere from up to 0.9 m around the impact, colliding\n"
    ";        with the triangles the game baked for the card and the game's own shapes;\n"
    "; ball = a dense burst (v48-v73); stream = debris streams out of the impact point the\n"
    ";        way the game's effect files describe it (ball and stream use the older\n"
    ";        ray-built collision; in all three, flecks don't push each other, as the game asks)\n"
    "Style=card\n"
    "; 1 = debris collides with the triangles the game bakes for the AGEIA card (roads,\n"
    ";     kerbs, cars, posts; v71), the level triangles around them (v69) and the static\n"
    ";     boxes and capsules (v70), like the card; 0 = the v68 ground built from engine rays\n"
    "LevelMesh=1\n"
    "; card mode: 1 fills holes in the bake with GRAW's level ground and restores\n"
    "; missing walls confirmed by the game's own rays. It also skips false raised\n"
    "; strips where GRAW confirms a continuous lower floor. 0 uses the bake and its mirrors.\n"
    "CardFill=1\n"
    "; Extra collision is prepared across ticks while the burst runs.\n"
    "; Tiny ground seams are stitched where both sides match the game's ground.\n"
    "; card mode: GRAW's physics has smooth ramps where stairs are drawn (the embassy\n"
    "; monument). 1 = debris collides with steps cut from those ramps instead (not how the\n"
    "; AGEIA card did it, which had the ramp too; v89); 0 = the ramp, as the game has it\n"
    "Stairs=1\n"
    "; height of one step in metres (0.10-0.50); each ramp's height is split evenly\n"
    "StairRise=0.25\n"
    "\n"
    "[Diagnostics]\n"
    "; 1 = every 10 s, log where the game thread's time goes (module shares, physics hot spots)\n"
    "Profile=0\n"
    "; 1 = every 30 s, log how often the game calls each PhysX scene/actor/SDK/fluid function\n"
    "PhysXTrace=0\n";

static void LoadConfig(const char* exeDir) {
    char ini[MAX_PATH], v[64];
    _snprintf(ini, sizeof(ini), "%sPhysXShim.ini", exeDir); ini[MAX_PATH - 1] = 0;
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = fopen(ini, "w");
        if (f) { fputs(k_iniTemplate, f); fclose(f); ShimLog("settings: wrote default %s", ini); }
    }
    GetPrivateProfileStringA("Debris", "DebrisCount", "", v, sizeof(v), ini);
    if (v[0]) { int n = atoi(v); if (n < 100) n = 100; if (n > 3000) n = 3000; g_cfgCount = (unsigned)n; }
    const UINT poolMode = GetPrivateProfileIntA("Debris", "SharedParticleCap", 0, ini);
    g_cfgSharedParticleCap = poolMode <= POOL_DEFER ? (int)poolMode : POOL_INDEPENDENT;
    GetPrivateProfileStringA("Debris", "SizeScale", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.1f && x <= 5.0f) g_cfgSize = x; }
    GetPrivateProfileStringA("Debris", "ThrowScale", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.1f && x <= 3.0f) g_cfgThrow = x; }
    GetPrivateProfileStringA("Debris", "Color", "", v, sizeof(v), ini);
    if (v[0]) {
        if (!_stricmp(v, "game")) g_cfgColorMode = 0;
        else if (!_stricmp(v, "red")) g_cfgColorMode = 2;
        else { char* e = NULL; unsigned long c = strtoul(v[0] == '#' ? v + 1 : v, &e, 16);
               if (e && *e == 0) { g_cfgColorMode = 1; g_cfgColorRGB = (DWORD)(c & 0xFFFFFF); } }
    }
    GetPrivateProfileStringA("Debris", "GroundStickiness", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 1.0f) g_cfgGroundStick = x; }
    GetPrivateProfileStringA("Debris", "SlideStickiness", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 1.0f) g_cfgSlideStick = x; }
    GetPrivateProfileStringA("Debris", "Bounce", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 1.0f) g_cfgBounce = x; }
    GetPrivateProfileStringA("Debris", "Damping", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 5.0f) g_cfgDamping = x; }
    g_cfgLauncherContact = GetPrivateProfileIntA("Debris", "LauncherContact", 0, ini) != 0;
    g_cfgGpu = GetPrivateProfileIntA("Debris", "Gpu", 0, ini) != 0;                       /* v120 */
    g_cfgSurvey = GetPrivateProfileIntA("Debris","RaisedSurvey",0,ini);
    g_cfgRaised = GetPrivateProfileIntA("Debris","RaisedColliders",0,ini);
    g_cfgHandUpright = GetPrivateProfileIntA("Debris","HandGrenadeUpright",0,ini);   /* v124 */
    GetPrivateProfileStringA("Debris", "HandGrenade", "lift", v, sizeof(v), ini);   /* v114 */
    g_cfgHandGrenade = !_stricmp(v, "launcher") ? 0 : !_stricmp(v, "general") ? 2 : 1;
    GetPrivateProfileStringA("Debris", "HandGrenadeSpread", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.1f && x <= 1.0f) g_cfgHandSpread = x; }
    GetPrivateProfileStringA("Debris", "SettleSpeed", "", v, sizeof(v), ini);           /* v72 */
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 3.0f) g_cfgSettle = x; }
    GetPrivateProfileStringA("Debris", "CreepSpeed", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 3.0f) g_cfgCreep = x; }
    GetPrivateProfileStringA("Debris", "SpeedCap", "", v, sizeof(v), ini);              /* v73 */
    if (v[0]) { float x = (float)atof(v); if (x == 0.0f || (x >= 1.0f && x <= 21.0f)) g_cfgSpeedCap = x; }
    g_cfgChunks  = GetPrivateProfileIntA("Debris", "ChunkCollision", 1, ini) != 0;
    GetPrivateProfileStringA("Debris", "ChunkBounce", "", v, sizeof(v), ini);           /* v76 */
    if (v[0]) { float x = (float)atof(v); if (x >= 0.0f && x <= 1.0f) g_cfgChunkBounce = x; }
    { int r = GetPrivateProfileIntA("Debris", "StepRate", 120, ini); if (r >= 60 && r <= 240) g_cfgStepRate = r; }
    GetPrivateProfileStringA("Debris", "Style", "", v, sizeof(v), ini);
    if (v[0]) { if (!_stricmp(v, "ball")) g_cfgStyle = 0; else if (!_stricmp(v, "stream")) g_cfgStyle = 1; else if (!_stricmp(v, "card")) g_cfgStyle = 2; }
    g_cfgMesh    = GetPrivateProfileIntA("Debris", "LevelMesh", 1, ini) != 0;   /* v69 */
    g_cfgCardFill = GetPrivateProfileIntA("Debris", "CardFill", 1, ini) != 0;   /* v86 */
    g_cfgStairs = GetPrivateProfileIntA("Debris", "Stairs", 1, ini) != 0;       /* v89 */
    GetPrivateProfileStringA("Debris", "StairRise", "", v, sizeof(v), ini);
    if (v[0]) { float x = (float)atof(v); if (x >= 0.10f && x <= 0.50f) g_cfgStairRise = x; }
    g_cfgDustFall = GetPrivateProfileIntA("Effects", "DustFall", 1, ini) != 0;    /* v89i */
    GetPrivateProfileStringA("Effects", "DustFallSize", "", v, sizeof(v), ini);    /* v89k */
    if (v[0]) { float x = (float)atof(v); if (x >= 0.1f && x <= 50.0f) g_cfgDustFallSize = x; }
    { int r = GetPrivateProfileIntA("Effects", "PhysXHitRange", -1, ini); if (r >= -1 && r <= 1000) g_cfgHitRange = r; }   /* v89f */
    { int r = GetPrivateProfileIntA("Effects", "GroundDebrisRange", 0, ini); if (r >= 0 && r <= 60) g_cfgGroundDebrisRange = r; }
    g_cfgProfile = GetPrivateProfileIntA("Diagnostics", "Profile", 0, ini) != 0;
    g_cfgTrace   = GetPrivateProfileIntA("Diagnostics", "PhysXTrace", 0, ini) != 0;
    ShimLog("settings: DebrisCount=%u SharedParticleCap=%d SizeScale=%.2f ThrowScale=%.2f Color=%s%06X GroundStickiness=%.2f SlideStickiness=%.2f "
            "Bounce=%.2f Damping=%.2f LauncherContact=%d HandGrenade=%s HandGrenadeSpread=%.2f Gpu=%d RaisedColliders=%d HandGrenadeUpright=%d SettleSpeed=%.2f CreepSpeed=%.2f SpeedCap=%.2f ChunkCollision=%d ChunkBounce=%.2f StepRate=%d Style=%s LevelMesh=%d CardFill=%d Stairs=%d StairRise=%.2f Profile=%d PhysXTrace=%d",
            g_cfgCount, g_cfgSharedParticleCap, g_cfgSize, g_cfgThrow,
            g_cfgColorMode == 0 ? "game " : g_cfgColorMode == 2 ? "red " : "",
            g_cfgColorMode == 1 ? g_cfgColorRGB : 0,
            g_cfgGroundStick >= 0.0f ? g_cfgGroundStick : F28_FRICTION,
            g_cfgSlideStick >= 0.0f ? g_cfgSlideStick : F28_DYN_FRICTION,
            g_cfgBounce >= 0.0f ? g_cfgBounce : F28_RESTITUTION,
            g_cfgDamping >= 0.0f ? g_cfgDamping : F28_DAMPING, (int)g_cfgLauncherContact,
            g_cfgHandGrenade == 1 ? "lift" : g_cfgHandGrenade == 2 ? "general" : "launcher", g_cfgHandSpread, (int)g_cfgGpu, g_cfgRaised, g_cfgHandUpright, g_cfgSettle, g_cfgCreep, g_cfgSpeedCap, g_cfgChunks,
            g_cfgChunkBounce, g_cfgStepRate, g_cfgStyle == 2 ? "card" : g_cfgStyle ? "stream" : "ball", g_cfgMesh, g_cfgCardFill, g_cfgStairs, g_cfgStairRise, g_cfgProfile, g_cfgTrace);
}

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
        char exeDir[MAX_PATH];
        strcpy(exeDir, logPath);
        { char* d = strrchr(exeDir, '\\'); if (d) d[1] = 0; else exeDir[0] = 0; }

#if ENABLE_PARTICLE_SIM
        ShimLog("=== PhysX Shim v127 for GRAW (exact level floor checks at kerbs and distance checks for static faces, SharedParticleCap=2 waits for free slots while the emitter is active, centred native-style emission and first-step timing, optional, off by default: hand grenades on the ground throw straight up, [Debris] HandGrenadeUpright; reject conflicting ground placements and recheck the scene on its next fetch, preserve falling flecks across collision refreshes; a GPU fault turns GPU debris off for the session and its scene is never reused; optional, off by default: card debris on car roofs the game's rays see, [Debris] RaisedColliders, and a raised-surface survey, RaisedSurvey; optional GPU debris fluids, [Debris] Gpu, opened at startup, boxes as convex hulls; optional pooled rubble and litter distance; optional verified mission preload and collapsed bake triangle filter; refreshes native collision for active flecks; uses native ground for the game bake and aligned live collision; verifies fixed box floors and roof faces; the hand grenade's flecks spread ~1.5x wider across the wall and ground, [Debris] HandGrenade, HandGrenadeSpread; a scorecard line at shutdown: which ground each grenade used and how much flecks were lifted; launcher-specific contact tuning fitted to the hardware slide; raises the hand grenade fleck arc while keeping the shorter ground spread; uses the game emitter's lifetime for each card debris fleck; upgrades fallback ground when verified level collision loads during a burst; requires ground contact before settling flecks; omits the safety plane for an empty bake with no ground; uses native triangle ground from verified live level geometry; can verify a new bake against the live level triangles on a cold start; accepts multiple known bakes for one preloaded level; allows a small rebound from verified short upright faces; uses native triangle meshes for verified preloaded ground; clears emitters caught inside thin baked walls; reconciles baked floors after time-sliced verification against level collision and game rays; aligns level collision to GRAW mirrors; skips raised bake strips when the game confirms continuous ground; restores missing wall faces confirmed by game rays; card debris uses GRAW-selected moving colliders; optional shared particle cap for card debris; settled flecks resume motion after fast hits and pushes; stitches ground seams confirmed by game rays; time-sliced ground raycasts and background triangle fits; the embassy dust fall 1.5x as big by default (DustFallSize); authored fluid effects bounce as authored; [Effects] DustFall, DustFallSize; authored fluid effects, the embassy dust fall too, launch at the game's own speed up to SpeedCap as on the card; bullet hits' PhysX effects: range check logged, [Effects] PhysXHitRange; stairs drawn over GRAW's physics ramps get steps for the debris; where the game bakes nothing the level's own triangles are used; authored fluid effects use their own descriptors; debris sprayed by GRAW's own emitter as the card ran it, card mode launches at the measured 8.64 m/s by default, 120 Hz debris, with the game's bounce and stickiness on flying chunks; debris collides with the triangles the game bakes for the AGEIA card, the bake's holes filled with the level's own ground fitted to the game's ground rays and snapped onto the bake's edges, and hits its cars, posts and boxes exactly; slow flecks settle instead of creeping into the road's drainage dips; flows out like on the AGEIA card: no particle interaction, card mode uses the game bake and mirrored shapes without ray-built colliders, resolves shared ground draw heights immediately with gravity on step-downs, preserving the colonnade opening, full 5 s life, no ground bounce, 14 m scan, 2.8.3 debris in the background, never waited for, start spread over frames, an offset per set of chunk scenes, collides with the game's nearest chunks from the first blast, cooked slopes/roofs, diagnostics) ===");
#else
        ShimLog("=== PhysX Shim v45-stable for GRAW (crash fix only, sim OFF) ===");
#endif
        LoadConfig(exeDir);
        g_shimMod = hModule;                                                       /* v51 */
        if (g_cfgProfile) { HANDLE h = CreateThread(NULL, 0, ProfThread, NULL, 0, NULL); if (h) CloseHandle(h); ShimLog("diagnostics: profiler ON"); }
        if (g_cfgTrace)   { HANDLE h = CreateThread(NULL, 0, TraceThread, NULL, 0, NULL); if (h) CloseHandle(h); ShimLog("diagnostics: PhysX call trace ON"); }
        g_grawBase = (DWORD)GetModuleHandleA(NULL);
        ShimLog("graw.exe base = 0x%08X", g_grawBase);
        InitFluidBackend();
#if ENABLE_PARTICLE_SIM
        /* Patch the particle renderer to hold debris color constant (no
         * end-of-life lightening) while keeping the opacity fade. Safe at
         * attach: the render loop hasn't started yet. */
        InstallRenderHook();
        InstallEffSelHook();     /* v89f: bullet hits' PhysX effects: log the range check, PhysXHitRange */
        InstallGroundDebrisRange();
#if RAYLEARN_ENABLE
        InstallRayLearnHook();   /* diagnostic: log the game's own raycast setups */
#endif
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
        if (g_realRayExec) RayLearnReport28();
#if ENABLE_PHYSX28_FLUID
        __try { ScoreReport28(); } __except(EXCEPTION_EXECUTE_HANDLER) {}   /* v113 */
#endif
        ShimLog("=== Shutdown === (VEH exceptions: %d)", (int)g_exceptionCount);
        if (g_vehHandle) RemoveVectoredExceptionHandler(g_vehHandle);
        if (g_hPhysXCore) FreeLibrary(g_hPhysXCore);
        if (g_logFile) fclose(g_logFile);
        break;
    }
    return TRUE;
}
