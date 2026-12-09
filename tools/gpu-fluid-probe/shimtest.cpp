// v120 [Debris] Gpu: drives the shim's own code (tools/hand-grenade-test/fixture.cpp, made from
// the current PhysXLoader.cpp by make-fixture.py) through the GPU switch:
//   1. Init28 with Gpu=1 opens a hardware-enabled SDK and finds GPU PhysX.
//   2. A card burst with a shape not checked on the GPU (a mirrored sphere) stays on the CPU.
//   3. When the ground is rebuilt mid-burst without it, RefreshNativeFluid28 moves the fleck to a
//      GPU fluid, which keeps its lifetime, lands on the mesh and reports static contact.
//   3b. (v120b) With Gpu on, a box is added as a convex hull and a GPU fleck resting on it
//      reports static contact (a plain box reports none on the GPU).
//   4. CreateFluidWithFallback28 drops the hardware flag when the SDK cannot place it.
// Build: shimtest.cmd (after make-fixture.py). Prints PASS lines; any failure asserts.
#include <cassert>
#include "../hand-grenade-test/fixture.cpp"

static bool FluidOnGpu(void* fluid) {
    typedef bool (__fastcall *GetFluidFlag)(void*, void*, DWORD);
    return ((GetFluidFlag)VT28(fluid, 57))(fluid, NULL, F28_FLUID_HARDWARE);
}

static void LateGroundMovesToGpu() {
    Burst28 f = {};
    f.card28 = 1; f.mesh28 = 1;                 // card debris over the level mesh
    f.mShpCount28[1] = 1;                       // a mirrored sphere: not checked on the GPU yet
    f.o28z = -0.15f; f.max28 = 1;
    BYTE sd[0xA4]; Scene28Desc(sd);
    f.scene28 = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, nullptr, sd);
    assert(f.scene28);
    f.pos28 = (float*)Alloc28(12); f.vel28 = (float*)Alloc28(12);
    f.lifeOut28 = (float*)Alloc28(sizeof(float));
    f.contactFlags28 = (DWORD*)Alloc28(sizeof(DWORD)); f.contactNormals28 = (float*)Alloc28(12);
    assert(f.pos28 && f.vel28 && f.lifeOut28 && f.contactFlags28 && f.contactNormals28);
    float initial[3] = {1, 1, 1}, velocity[3] = {0, -1, 0}, life = 5.0f;
    DWORD count = 1;
    BYTE* desc = f.fluidDesc28;
    U28(desc, 0x40) = 1;
    F28(desc, 0x48) = 20; F28(desc, 0x4C) = 1000; F28(desc, 0x50) = 1.2f;
    F28(desc, 0x54) = 1.44f; F28(desc, 0x58) = .12f; U28(desc, 0x5C) = 16;
    F28(desc, 0x60) = 20; F28(desc, 0x64) = 6; F28(desc, 0x84) = 1;
    U28(desc, 0xB4) = 2; U28(desc, 0xB8) = 3; U28(desc, 0x13C) = 9;
    U28(desc, 0xD4) = (DWORD)&f.n28; U28(desc, 0xD8) = (DWORD)f.pos28;
    U28(desc, 0xDC) = (DWORD)f.vel28; U28(desc, 0xE0) = (DWORD)f.lifeOut28;
    U28(desc, 0xEC) = (DWORD)f.contactFlags28; U28(desc, 0xF0) = (DWORD)f.contactNormals28;
    U28(desc, 0xF4) = U28(desc, 0xF8) = 12; U28(desc, 0xFC) = 4; U28(desc, 0x108) = 4; U28(desc, 0x10C) = 12;

    const char* why = GpuGroundFallback28(&f);
    assert(why && !strncmp(why, "mirrored spheres or capsules", 28));
    f.fluid28 = CreateFluidWithFallback28(f.scene28, desc);
    f.gpu28 = (U28(desc, 0x13C) & F28_FLUID_HARDWARE) != 0;
    assert(f.fluid28 && !f.gpu28 && !FluidOnGpu(f.fluid28));
    printf("PASS: a shape not checked on the GPU at spawn -> CPU fluid (%s)\n", why);

    BYTE particle[0x40] = {};
    U28(particle, 0x00) = (DWORD)&count;
    U28(particle, 0x04) = (DWORD)initial; U28(particle, 0x08) = (DWORD)velocity;
    U28(particle, 0x0C) = (DWORD)&life;
    U28(particle, 0x20) = U28(particle, 0x24) = 12; U28(particle, 0x28) = 4;
    assert(((PFN28_Add)VT28(f.fluid28, 5))(f.fluid28, nullptr, particle, 0) == 1);

    const float ground[] = {-5,-5,0, 5,-5,0, 5,5,0, -5,-5,0, 5,5,0, -5,5,0};
    constexpr float step = 1.0f / 120.0f;
    bool contact = false;
    for (int i = 0; i < 120; i++) {
        if (i == 10) {
            f.mShpCount28[1] = 0;                // the rebuilt ground no longer has it
            assert(AddDirectGround28(&f, ground, 2));
            f.mDirectGround28 = true;            // MeshBegin28 sets this from AddDirectGround28's result
            assert(f.mNativeFluidRefresh28);
            MeshStep28(&f, 5.0, 1e30f);
            assert(!f.mNativeFluidRefresh28);
            assert(f.gpu28 && FluidOnGpu(f.fluid28));
            printf("PASS: late native ground -> debris fluid moved to the GPU\n");
        }
        ((PFN28_Sim)VT28(f.scene28, 140))(f.scene28, nullptr, step);
        DWORD error = 0;
        assert(((PFN28_Fetch)VT28(f.scene28, 142))(f.scene28, nullptr, 1, 1, &error) && f.n28 == 1);
        assert(fabsf(f.lifeOut28[0] - (life - (i + 1) * step)) < .001f);
        if (i > 10 && HasParticleGroundContact28(&f, 0)) contact = true;
    }
    const float restingHeight = f.pos28[1] + f.o28z;
    assert(restingHeight >= 0.0f && restingHeight < .025f);
    assert(contact);
    printf("PASS: on the GPU the fleck kept its lifetime (%.3f s left), landed at %.3f m, reported ground contact (normal y %.2f)\n",
           f.lifeOut28[0], restingHeight, f.contactNormals28[1]);
    Free28(&f);
    DrainMeshes28();
}

static void BoxHullOnGpu() {
    Burst28 f = {};
    f.card28 = 1; f.o28z = 0; f.max28 = 1;
    BYTE sd[0xA4]; Scene28Desc(sd);
    f.scene28 = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, nullptr, sd);
    assert(f.scene28);
    const float c[3] = {0, 1.0f, 0}, h[3] = {3, 0.5f, 3};      // box top at y = 1.5 m (a car roof, say)
    assert(AddBox28(&f, c, h, NULL));
    assert(f.mGpuBoxHulls28 == 1 && f.nRec28 >= 1 && f.rec28[f.nRec28 - 1].mesh);
    f.pos28 = (float*)Alloc28(12); f.vel28 = (float*)Alloc28(12); f.lifeOut28 = (float*)Alloc28(4);
    f.contactFlags28 = (DWORD*)Alloc28(4); f.contactNormals28 = (float*)Alloc28(12);
    BYTE* desc = f.fluidDesc28;
    U28(desc, 0x40) = 1;
    F28(desc, 0x48) = 20; F28(desc, 0x4C) = 1000; F28(desc, 0x50) = 1.2f;
    F28(desc, 0x54) = 1.44f; F28(desc, 0x58) = .12f; U28(desc, 0x5C) = 16;
    F28(desc, 0x60) = 20; F28(desc, 0x64) = 6; F28(desc, 0x84) = 1; F28(desc, 0x94) = 0.01f;
    U28(desc, 0xB4) = 2; U28(desc, 0xB8) = 3; U28(desc, 0x13C) = 9 | F28_FLUID_HARDWARE;
    U28(desc, 0xD4) = (DWORD)&f.n28; U28(desc, 0xD8) = (DWORD)f.pos28;
    U28(desc, 0xDC) = (DWORD)f.vel28; U28(desc, 0xE0) = (DWORD)f.lifeOut28;
    U28(desc, 0xEC) = (DWORD)f.contactFlags28; U28(desc, 0xF0) = (DWORD)f.contactNormals28;
    U28(desc, 0xF4) = U28(desc, 0xF8) = 12; U28(desc, 0xFC) = 4; U28(desc, 0x108) = 4; U28(desc, 0x10C) = 12;
    f.fluid28 = CreateFluidWithFallback28(f.scene28, desc);
    assert(f.fluid28 && FluidOnGpu(f.fluid28));
    float initial[3] = {0.5f, 2.5f, 0.3f}, velocity[3] = {1.0f, 0, 0}, life = 5.0f; DWORD count = 1;
    BYTE particle[0x40] = {};
    U28(particle, 0x00) = (DWORD)&count; U28(particle, 0x04) = (DWORD)initial; U28(particle, 0x08) = (DWORD)velocity;
    U28(particle, 0x0C) = (DWORD)&life; U28(particle, 0x20) = U28(particle, 0x24) = 12; U28(particle, 0x28) = 4;
    assert(((PFN28_Add)VT28(f.fluid28, 5))(f.fluid28, nullptr, particle, 0) == 1);
    int contactSteps = 0;
    for (int i = 0; i < 120; i++) {
        ((PFN28_Sim)VT28(f.scene28, 140))(f.scene28, nullptr, 1.0f / 120);
        DWORD error = 0;
        assert(((PFN28_Fetch)VT28(f.scene28, 142))(f.scene28, nullptr, 1, 1, &error) && f.n28 == 1);
        if (HasParticleGroundContact28(&f, 0)) contactSteps++;
    }
    assert(f.pos28[1] > 1.49f && f.pos28[1] < 1.53f && contactSteps > 30);
    printf("PASS: a box added as a convex hull holds a GPU fleck at %.3f m (top 1.500) with ground contact on %d of 120 steps\n",
           f.pos28[1], contactSteps);
    Free28(&f);
    DrainMeshes28();
}

static void FallbackClearsFlag() {
    BYTE sd[0xA4]; Scene28Desc(sd);
    void* scene = ((PFN28_Make)VT28(g28Sdk, 4))(g28Sdk, nullptr, sd);
    assert(scene);
    static float pos[3], vel[3]; static DWORD n;
    BYTE desc[0x160] = {};
    U28(desc, 0x40) = 70000;                    // invalid (over 65535): the SDK refuses any fluid
    F28(desc, 0x48) = 20; F28(desc, 0x4C) = 1000; F28(desc, 0x50) = 1.2f;
    F28(desc, 0x54) = 1.44f; F28(desc, 0x58) = .12f; U28(desc, 0x5C) = 16;
    F28(desc, 0x60) = 20; F28(desc, 0x64) = 6; F28(desc, 0x84) = 1; U28(desc, 0xB4) = 2; U28(desc, 0xB8) = 3;
    U28(desc, 0xD4) = (DWORD)&n; U28(desc, 0xD8) = (DWORD)pos; U28(desc, 0xDC) = (DWORD)vel; U28(desc, 0xF4) = U28(desc, 0xF8) = 12;
    U28(desc, 0x13C) = 9 | F28_FLUID_HARDWARE;
    void* fluid = CreateFluidWithFallback28(scene, desc);
    assert(!fluid && !(U28(desc, 0x13C) & F28_FLUID_HARDWARE));
    printf("PASS: a fluid the SDK refuses on the GPU is retried on the CPU and the flag cleared\n");
    ((PFN28_Release)VT28(g28Sdk, 5))(g28Sdk, nullptr, scene);
}

int main() {
    g_logFile = fopen("shimtest.log", "w");
    setvbuf(stdout, nullptr, _IONBF, 0);
    g_cfgStyle = 2; g_cfgMesh = 0; g_cfgChunks = 0; g_cfgStepRate = 120; g_cfgGpu = true;
    assert(Init28());
    assert(g28GpuAvailable);
    printf("PASS: Gpu=1 -> 2.8.3 SDK with GPU PhysX available\n");
    LateGroundMovesToGpu();
    BoxHullOnGpu();
    FallbackClearsFlag();
    puts("all GPU switch checks passed");
    return 0;
}
