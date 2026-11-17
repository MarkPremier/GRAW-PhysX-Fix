// Probe 15 (v48c): can a WORKER THREAD release a finished burst (fluid, actors, scene) while
// the main thread creates/steps other scenes? Stress: 60 rounds, each makes a scene with
// 600 boxes + a 1500 fluid, steps it, then queues it for the worker; the main thread keeps
// stepping the next scene meanwhile. createScene/releaseScene share one lock (SDK level).
// (was) Probe 14: where does the end-of-burst clean-up spike come from, and can a
// scene be REUSED for the next burst? Per round: 600 box actors (half kinematic),
// a 1500-particle fluid, 120 steps; then time fluid release, actor release (100 per
// batch) and -- on the last round only -- the empty scene release. Rounds 2..3 reuse
// the scene from round 1. Also times createScene.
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
typedef uint32_t (__fastcall *Cnt_t)(void*, void*);
class Stream { public:
    virtual void reportError(int c, const char* m, const char*, int) { printf("  [err %d] %s\n", c, m ? m : ""); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };
#pragma pack(push, 4)
class BoxDesc { public:
    virtual ~BoxDesc() {} virtual void setToDefault() {} virtual bool isValid() const { return true; } virtual uint32_t checkValid() const { return 0; }
    uint32_t type; float localPose[12]; uint32_t shapeFlags; uint16_t group, materialIndex; void* ccdSkeleton;
    float density, mass, skinWidth; void* userData; const char* name; uint32_t groupsMask[4]; uint32_t ncct; float dims[3];
    BoxDesc(const float c[3], const float h[3]) {
        type = 2; memset(localPose, 0, sizeof localPose); localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = c[0]; localPose[10] = c[1]; localPose[11] = c[2];
        shapeFlags = 8; group = 0; materialIndex = 0; ccdSkeleton = NULL; density = 1.f; mass = -1.f; skinWidth = -1.f;
        userData = NULL; name = NULL; memset(groupsMask, 0, sizeof groupsMask); ncct = 0; memcpy(dims, h, 12); } };
#pragma pack(pop)
static void* sdk;
static LARGE_INTEGER fq;
static double Ms(LARGE_INTEGER a, LARGE_INTEGER b) { return (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart; }
static void* MakeScene() {
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    return ((Create_t)VT(sdk, 4))(sdk, 0, sd);
}
static void* AddBox(void* scene, const float c[3], const float h[3], int kin) {
    BoxDesc box(c, h); void* shapes[1] = { &box }; static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1; U(ad, 0x54) = 1;
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    static uint8_t bd[0x88];
    if (kin) {
        memset(bd, 0, sizeof bd);
        F(bd, 0x00) = 1; F(bd, 0x10) = 1; F(bd, 0x20) = 1;
        F(bd, 0x3C) = 1.0f; F(bd, 0x30) = 1; F(bd, 0x34) = 1; F(bd, 0x38) = 1;
        F(bd, 0x58) = 0.4f; F(bd, 0x60) = 0.05f; F(bd, 0x64) = -1;
        U(bd, 0x6C) = 0x80 | 0x100;
        F(bd, 0x70) = -1; F(bd, 0x74) = -1; U(bd, 0x78) = 4; F(bd, 0x7C) = -1; F(bd, 0x80) = 0; F(bd, 0x84) = 3.4e38f;
        U(ad, 0x30) = (uint32_t)bd; F(ad, 0x34) = 0;
    }
    return ((Create_t)VT(scene, 7))(scene, 0, ad);
}

static CRITICAL_SECTION sdkLock, poolLock;
static void* pool[16]; static int nPool = 0, created = 0, reused = 0;
struct Job { void* scene; void* fluid; void* act[600]; int n; };
static Job* volatile q[8]; static volatile LONG qh = 0, qt = 0, done = 0, relCount = 0;
static double workerMs = 0, workerMax = 0;
static DWORD WINAPI Worker(void*) {
    for (;;) {
        if (qh == qt) { if (done) return 0; Sleep(1); continue; }
        Job* j = q[qh % 8];
        LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
        EnterCriticalSection(&sdkLock);           /* SDK-level calls (createScene) wait for this */
        ((Rel_t)VT(j->scene, 127))(j->scene, 0, j->fluid);
        for (int b = 0; b < j->n; b++) ((Rel_t)VT(j->scene, 8))(j->scene, 0, j->act[b]);
        LeaveCriticalSection(&sdkLock);
        QueryPerformanceCounter(&t1); double ms = Ms(t0, t1); workerMs += ms; if (ms > workerMax) workerMax = ms;
        EnterCriticalSection(&poolLock); pool[nPool++] = j->scene; LeaveCriticalSection(&poolLock);   /* reuse, never released */
        free(j); InterlockedIncrement(&relCount); InterlockedIncrement(&qh);
    }
}
static float ip[1500*3], iv[1500*3]; static uint32_t nIn;
struct Live { void* scene; void* fluid; float* op; uint32_t* oid; uint32_t nOut; Job* j; };
static Live* MakeLive() {
    Live* L = (Live*)calloc(1, sizeof(Live)); L->j = (Job*)calloc(1, sizeof(Job));
    EnterCriticalSection(&poolLock); L->scene = nPool ? pool[--nPool] : NULL; LeaveCriticalSection(&poolLock);
    if (L->scene) reused++;
    else { EnterCriticalSection(&sdkLock); L->scene = MakeScene(); LeaveCriticalSection(&sdkLock); created++; }
    for (int b = 0; b < 600; b++) {
        int i = b % 25, k = b / 25;
        float c[3] = { (i - 12) * 0.5f, 0.05f + (b % 5) * 0.03f, (k - 12) * 0.5f }, hh[3] = { 0.25f, 0.1f, 0.25f };
        L->j->act[L->j->n++] = AddBox(L->scene, c, hh, b & 1);
    }
    nIn = 1500;
    for (int i = 0; i < 1500; i++) {
        float a = i * 2.39996f, r = 0.4f * sqrtf((i % 100) / 100.f);
        ip[i*3] = r * cosf(a); ip[i*3+1] = 1.0f + (i / 100) * 0.05f; ip[i*3+2] = r * sinf(a);
        iv[i*3] = 4.f * cosf(a); iv[i*3+1] = 3.f; iv[i*3+2] = 4.f * sinf(a);
    }
    L->op = (float*)calloc(1500, 12); L->oid = (uint32_t*)calloc(1500, 4);
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = 1500; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = 0.1f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&L->nOut; U(fd, 0xD8) = (uint32_t)L->op; U(fd, 0xE8) = (uint32_t)L->oid; U(fd, 0xF4) = 12; U(fd, 0x104) = 4;
    U(fd, 0x13C) = 0x09;
    L->fluid = ((Create_t)VT(L->scene, 126))(L->scene, 0, fd);
    return L;
}
static void Step(Live* L) {
    ((Sim_t)VT(L->scene, 140))(L->scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(L->scene, 142))(L->scene, 0, 1, 1, &es);
}
int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    QueryPerformanceFrequency(&fq); InitializeCriticalSection(&sdkLock); InitializeCriticalSection(&poolLock);
    LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Common/cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3/PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    HANDLE th = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
    SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
    const int ROUNDS = 60;
    Live* cur = MakeLive(); Live* nxt = NULL;
    double mainMax = 0; int bad = 0;
    for (int r = 0; r < ROUNDS; r++) {
        for (int s = 0; s < 40; s++) {
            LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
            Step(cur);
            if (s == 20) nxt = MakeLive();          /* a new blast while the old one lives */
            if (nxt && s > 20) Step(nxt);
            QueryPerformanceCounter(&t1); double ms = Ms(t0, t1); if (r > 0 && ms > mainMax && s != 20) mainMax = ms;
        }
        double ya = 0; for (uint32_t i = 0; i < cur->nOut; i++) ya += cur->op[i*3+1];
        if (cur->nOut != 1500 || !(ya / cur->nOut > 0.05 && ya / cur->nOut < 1.5)) bad++;
        /* hand the finished burst to the worker: the main thread does nothing else */
        while (qt - qh >= 8) Sleep(0);
        cur->j->scene = cur->scene; cur->j->fluid = cur->fluid;
        q[qt % 8] = cur->j; InterlockedIncrement(&qt);
        free(cur->op); free(cur->oid); free(cur);   /* (the shim frees its buffers on the worker, after the fluid) */
        cur = nxt; nxt = NULL;
    }
    done = 1; WaitForSingleObject(th, 20000);
    printf("%d rounds: %ld bursts released on the worker (%.2f ms avg, %.2f ms max, off the main thread); "
           "main-thread frames max %.2f ms; %d rounds with wrong particle state\n",
           ROUNDS, relCount, relCount ? workerMs / relCount : 0, workerMax, mainMax, bad);
    printf("scenes: %d created, %d reused from the pool\n", created, reused);
    return 0;
}
