// Compare the first distribution against PhysX 2.8.3 in free space.
// x86, same build command as hg.cpp. No game or GPU required.
#include <cassert>
#include <cmath>
#include "../../PhysXLoader.cpp"

static void sample(bool jitter) {
    g_cfgStepRate=120; g_cfgStyle=2; g_cfgGpu=false;
    assert(Init28());
    Burst28 f = {};
    f.card28=1;
    BYTE sd[0xA4]; Scene28Desc(sd);
    F28(sd,4)=0; U28(sd,0x44)=0; // no gravity, floor or damping
    f.scene28=((PFN28_Make)VT28(g28Sdk,4))(g28Sdk,nullptr,sd);
    assert(f.scene28);
    const unsigned n=1800;
    f.max28=2000;
    f.pos28=(float*)Alloc28(f.max28*12); f.vel28=(float*)Alloc28(f.max28*12);
    f.lifeOut28=(float*)Alloc28(f.max28*4);
    BYTE* d=f.fluidDesc28;
    U28(d,0x40)=f.max28;
    F28(d,0x48)=20; F28(d,0x4C)=1000; F28(d,0x50)=1.2f;
    F28(d,0x54)=1.44f; F28(d,0x58)=.12f; U28(d,0x5C)=16;
    F28(d,0x60)=20; F28(d,0x64)=6; F28(d,0x84)=1;
    U28(d,0xB4)=2; U28(d,0xB8)=3; U28(d,0x13C)=9;
    U28(d,0xD4)=(DWORD)&f.n28; U28(d,0xD8)=(DWORD)f.pos28;
    U28(d,0xDC)=(DWORD)f.vel28; U28(d,0xE0)=(DWORD)f.lifeOut28;
    U28(d,0xF4)=U28(d,0xF8)=12; U28(d,0xFC)=4;
    f.fluid28=((PFN28_Make)VT28(f.scene28,126))(f.scene28,nullptr,d);
    assert(f.fluid28);
    DummyEmitter e={};
    e.rot[0]=e.rot[4]=e.rot[8]=1; e.az=1;
    e.type=e.shape=2; e.flags=0x19; e.maxParticles=n;
    e.speed=540; e.life=5; e.rate=4000;
    for(int i=0;i<3;++i) e.randomPos[i]=f.emRP28[i]=jitter ? .89872593f : 0;
    e.randomAngle=f.emAngle28=1.56865299f; f.emAx28[2]=1;
    f.emRate28=e.rate; f.noSafetyPlane28=true;
    assert(MakeEffectEmitter28(&f,e));
    for(int i=1;i<=60;++i) {
        ((PFN28_Sim)VT28(f.scene28,140))(f.scene28,nullptr,1.f/120);
        DWORD err=0;
        assert(((PFN28_Fetch)VT28(f.scene28,142))(f.scene28,nullptr,1,1,&err) && !err);
        assert(f.n28==min(n,unsigned(i*4000/120)));
    }
    assert(f.n28==n);
    double sum[2]={}, sq[2]={}, angle[2]={};
    int back[2]={};
    unsigned offsets[54]={};
    for(int src=0;src<2;++src) for(unsigned i=0;i<n;++i){
        float p[3],v[3];
        if(src) StreamOne28(&f,p,v,i);
        else for(int j=0;j<3;++j){
            v[j]=f.vel28[i*3+j];
            p[j]=f.pos28[i*3+j]-(5-f.lifeOut28[i])*v[j];
        }
        const float speed=sqrtf(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]);
        assert(fabsf(speed-8.64f)<.001f && v[1]>=0);
        angle[src]+=acosf(fminf(1,v[1]/speed))*57.29578f;
        sum[src]+=p[1]; sq[src]+=p[1]*p[1]; back[src]+=p[1]<-.0001f;
        if(!jitter && !src) {
            // Zero randomPos isolates native spacing within each substep.
            const int step=60-int((5-f.lifeOut28[i])*120+.5f);
            assert(step>=0 && step<54);
            const unsigned base=step*4000/120, count=(step+1)*4000/120-base;
            const int slot=int(p[1]*(count+1)/.072f+.5f);
            assert(slot>=0 && slot<int(count));
            assert(fabsf(BirthLead28(&f,base+slot)-p[1])<.0001f);
            offsets[step]++;
        }
    }
    for(int j=0;j<2;++j){
        sum[j]/=n; sq[j]=sqrt(sq[j]/n-sum[j]*sum[j]); angle[j]/=n;
        printf("%s jitter %d: mean %.4f m, sd %.4f m, behind %.2f%%, mean angle %.2f deg\n",
            j?"shim":"PhysX",jitter,sum[j],sq[j],100.*back[j]/n,angle[j]);
        assert(fabs(angle[j]-45)<2);
    }
    assert(fabs(sum[0]-sum[1])<.04 && fabs(sq[0]-sq[1])<.04);
    if(jitter) assert(abs(back[0]-back[1])<100);
    else for(int i=0;i<54;++i) assert(offsets[i]==unsigned((i+1)*4000/120-i*4000/120));
    Free28(&f);
}

static void boundaries() {
    // Vertical wall x=-.3, floor z=0. The local scene is Y-up.
    float tri[]={-3,-3,0, 3,-3,0, 3,3,0, -3,-3,0, 3,3,0, -3,3,0,
        -.3f,-3,0, -.3f,3,0, -.3f,3,3, -.3f,-3,0, -.3f,3,3, -.3f,-3,3};
    Burst28 f={};
    f.mesh28=f.card28=1; f.mTri28=tri; f.emPos28[1]=.05f;
    assert(LmGridBuild(&f.mGrid28,tri,4,-4,-4,4,4,1));
    f.emRate28=4000; f.emSpeed28=8.64f; f.emAngle28=1.568653f;
    for(int i=0;i<3;++i) f.emRP28[i]=.898726f;
    for(int axis=0;axis<3;axis++){
        f.emAx28[axis]=1;
        int behind=0;
        for(unsigned i=0;i<1800;++i){
            float p[3],v[3];
            StreamOne28(&f,p,v,i);
            assert(p[0]>=-.30f && p[1]>=0);
            behind+=p[0]<-.02f;
        }
        assert(behind>50);
        f.emAx28[axis]=0;
    }
    LmGridFree(&f.mGrid28);
    f.mesh28=0; f.mTri28=nullptr;
    SBox28 box={}; box.r[0]=box.r[4]=box.r[8]=1;
    box.h[0]=.02f; box.h[1]=box.h[2]=2; box.c[0]=-.3f;
    f.emBoxes28=&box; f.nEmBoxes28=1;
    float behind[]={-.6f,.2f,0}, before[]={-.2f,.2f,0};
    assert(!ClearBirth28(&f,behind) && ClearBirth28(&f,before));
    puts("Floor, wall and thin box checks passed");
}

int main() {
    setvbuf(stdout,nullptr,_IONBF,0);
    g_logFile=fopen("emission.log","w");
    sample(true);
    sample(false);
    boundaries();
}
