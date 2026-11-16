// Probe 6: rotation storage convention of NxMat34 for box shapes. A thin plate at (3,1.5,0)
// with its long axis rotated 30 deg about Y; fluid flies +x along z=+2. If localPose rotation is
// stored row-major as R_y(30) = [[c,0,s],[0,1,0],[-s,0,c]], the plate crosses z=2 at x=4.15;
// if transposed, at x=1.85.
// (was) Probe 5: does a PhysX 2.8.3 CPU fluid collide with static BOX shapes?
// (needed for walls/objects). Builds one static actor holding two boxes:
//   platform: top at y=1.0 over x,z in [-1,1]
//   wall:     x in [2.8,3.2], 3 m tall
// then drops a fluid block onto the platform and fires another at the wall.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>

#define VT(o,i) ((*(void***)(o))[i])
#define U(p,o) (*(uint32_t*)((char*)(p)+(o)))
#define F(p,o) (*(float*)((char*)(p)+(o)))
typedef void*   (__cdecl    *NpCreate_t)(uint32_t, void*, void*, const void*, uint32_t*);
typedef void*   (__fastcall *Create_t)(void*, void*, const void*);
typedef void    (__fastcall *Sim_t)(void*, void*, float);
typedef uint8_t (__fastcall *Fetch_t)(void*, void*, uint32_t, uint32_t, uint32_t*);
typedef void    (__fastcall *Rel_t)(void*, void*, void*);
class Stream { public:
    virtual void reportError(int c, const char* m, const char* f, int l) { printf("  [err %d] %s (%s:%d)\n", c, m ? m : "", f ? f : "", l); }
    virtual int  reportAssertViolation(const char* m, const char*, int) { printf("  [assert] %s\n", m ? m : ""); return 0; }
    virtual void print(const char* m) { printf("  [physx] %s\n", m ? m : ""); } };

// Stand-in for the SDK's NxBoxShapeDesc (2.8 layout; the SDK calls isValid via vtable [2]).
#pragma pack(push, 4)
class BoxDesc {
public:
    virtual ~BoxDesc() {}                         // [0]
    virtual void setToDefault() {}                // [1]
    virtual bool isValid() const { return true; } // [2]
    virtual uint32_t checkValid() const { return 0; } // [3]
    uint32_t type;            // +0x04  NX_SHAPE_BOX = 2
    float    localPose[12];   // +0x08  NxMat34: 3x3 rotation, then translation
    uint32_t shapeFlags;      // +0x38
    uint16_t group;           // +0x3C
    uint16_t materialIndex;   // +0x3E
    void*    ccdSkeleton;     // +0x40
    float    density;         // +0x44
    float    mass;            // +0x48
    float    skinWidth;       // +0x4C
    void*    userData;        // +0x50
    const char* name;         // +0x54
    uint32_t groupsMask[4];   // +0x58
    uint32_t nonInteractingCompartmentTypes; // +0x68
    float    dims[3];         // +0x6C  half extents
    BoxDesc(float cx, float cy, float cz, float hx, float hy, float hz) {
        type = 2; memset(localPose, 0, sizeof localPose);
        localPose[0] = localPose[4] = localPose[8] = 1.f;
        localPose[9] = cx; localPose[10] = cy; localPose[11] = cz;
        shapeFlags = 8 /* NX_SF_VISUALIZATION */; group = 0; materialIndex = 0; ccdSkeleton = NULL;
        density = 1.f; mass = -1.f; skinWidth = -1.f; userData = NULL; name = NULL;
        memset(groupsMask, 0, sizeof groupsMask); nonInteractingCompartmentTypes = 0;
        dims[0] = hx; dims[1] = hy; dims[2] = hz;
    }
};
#pragma pack(pop)

int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    { BoxDesc t(0,0,0,1,1,1);
      printf("layout check: shapeFlags@0x%X (want 0x38) dims@0x%X (want 0x6C)\n",
             (unsigned)((char*)&t.shapeFlags - (char*)&t), (unsigned)((char*)t.dims - (char*)&t)); }

    LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\cudart32_65.dll");
    HMODULE h = LoadLibraryA("C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Engine\\v2.8.3\\PhysXCore.dll");
    Stream st; uint32_t sdkd[16] = { 0x10000, 256, 2048, 0, 1 }, err = 0;
    void* sdk = ((NpCreate_t)GetProcAddress(h, "NpCreatePhysicsSDK"))(0x02080300, NULL, &st, sdkd, &err);
    static uint8_t sd[0xA4]; memset(sd, 0, sizeof sd);
    F(sd, 4) = -9.8f; F(sd, 0x2C) = 1.f / 60; U(sd, 0x30) = 8; U(sd, 0x44) = 1;
    U(sd, 0x58) = 2; U(sd, 0x68) = 2; U(sd, 0x74) = 2; U(sd, 0x80) = 5; U(sd, 0x84) = 4; U(sd, 0x8C) = 100; U(sd, 0xA0) = 32;
    void* scene = ((Create_t)VT(sdk, 4))(sdk, 0, sd);
    printf("sdk=%p scene=%p\n", sdk, scene);

    // one static actor, two box shapes
    BoxDesc wall(3.f, 1.5f, 0.f, 0.1f, 1.5f, 4.f);         // thin in x, long in z
    { const float c = 0.8660254f, sn = 0.5f;              // 30 degrees
      float R[9] = { c, 0, sn,  0, 1, 0,  -sn, 0, c };
      memcpy(wall.localPose, R, sizeof R); }
    void* shapes[1] = { &wall };
    static uint8_t ad[0x70]; memset(ad, 0, sizeof ad);
    F(ad, 0x00) = 1; F(ad, 0x10) = 1; F(ad, 0x20) = 1;     // globalPose rotation = identity
    U(ad, 0x30) = 0;                                        // body = NULL -> static
    F(ad, 0x34) = 0.f;                                      // density
    U(ad, 0x54) = 1;                                        // desc type: default (shape list)
    U(ad, 0x58) = (uint32_t)&shapes[0]; U(ad, 0x5C) = (uint32_t)&shapes[1]; U(ad, 0x60) = (uint32_t)&shapes[1];
    void* actor = ((Create_t)VT(scene, 7))(scene, 0, ad);
    printf("static actor=%p\n", actor);
    if (!actor) return 5;

    // fluid: block A above the platform (falls straight down), block B flying at the wall
    const int N = 400; static float ip[N*3], iv[N*3], op[N*3]; static uint32_t oid[N], nIn = N, nOut = 0;
    for (int i = 0; i < N; i++) {
        int b = i / 200, j = i % 200;
        float x = (j % 10) * 0.05f, y = 3.0f + ((j / 10) % 4) * 0.05f, z = (j / 40) * 0.05f;
        (void)b; ip[i*3] = x - 1.0f; ip[i*3+1] = y - 1.8f; ip[i*3+2] = z + 1.9f; iv[i*3] = 6; iv[i*3+1] = 1; iv[i*3+2] = 0;
    }
    static uint8_t fd[0x160]; memset(fd, 0, sizeof fd);
    U(fd, 0) = (uint32_t)&nIn; U(fd, 4) = (uint32_t)ip; U(fd, 8) = (uint32_t)iv; U(fd, 0x20) = 12; U(fd, 0x24) = 12;
    U(fd, 0x40) = N; F(fd, 0x48) = 20; F(fd, 0x4C) = 1000; F(fd, 0x50) = 1.2f; F(fd, 0x54) = 7; F(fd, 0x58) = 0.12f; U(fd, 0x5C) = 16;
    F(fd, 0x60) = 20; F(fd, 0x64) = 6; F(fd, 0x84) = 1; F(fd, 0x90) = 0.05f; F(fd, 0x94) = 0.9f; F(fd, 0xA0) = 0.05f; F(fd, 0xA4) = 0.9f;
    F(fd, 0xB0) = 0.2f; U(fd, 0xB4) = 1; U(fd, 0xB8) = 3;
    U(fd, 0xD4) = (uint32_t)&nOut; U(fd, 0xD8) = (uint32_t)op; U(fd, 0xE8) = (uint32_t)oid; U(fd, 0xF4) = 12; U(fd, 0x104) = 4;
    U(fd, 0x13C) = 0x09;
    void* fluid = ((Create_t)VT(scene, 126))(scene, 0, fd);
    printf("fluid=%p\n", fluid);
    if (!fluid) return 6;

    for (int s = 1; s <= 180; s++) {
        ((Sim_t)VT(scene, 140))(scene, 0, 1.f / 60); uint32_t es = 0; ((Fetch_t)VT(scene, 142))(scene, 0, 1, 1, &es);
        if (s % 45 == 0) {
            double ya = 0, maxXb = -1e9; int na = 0, nb = 0, past = 0;
            for (uint32_t i = 0; i < nOut; i++) {
                nb++; if (op[i*3] > maxXb) maxXb = op[i*3];
            }
            (void)ya; (void)na; (void)past;
            printf("t=%.2fs  %d particles, furthest x=%.3f  (row-major => stops near 4.1; transposed => near 1.8)\n", s / 60.0, nb + na, maxXb);
        }
    }
    ((Rel_t)VT(sdk, 5))(sdk, 0, scene);
    printf("released OK\n");
    return 0;
}
