/* SPDX-License-Identifier: MIT */
/* Real user-client body over software SMMU/CP register peers. No IOKit. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoUserClient.h"
extern "C" {
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_owned_coherent;
extern volatile uint32_t native_adreno_import_rw_coherent;
}
static bool test_import_uncached_override = false;
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *spans, size_t count) {
    (void)spans; (void)count;
    return test_import_uncached_override;
}

#include "NativeAdrenoSubmitDiagnostic.h"
#include <cstdio>
#include <cstring>
#include <vector>
extern "C" volatile uint32_t native_adreno_io_coherent;
extern "C" volatile uint32_t native_adreno_coherent_skips[4];
extern "C" uint32_t native_adreno_submit_count(void);
extern "C" volatile uint32_t native_adreno_method_stats[23][4];
extern "C" volatile uint32_t native_adreno_bo_cleans[2];
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
static std::vector<std::vector<uint64_t>> rejected;
extern "C" void native_adreno_submit_rejected(uint32_t stage,uint32_t index,uint32_t status,
    uint64_t handle,uint64_t iova,uint64_t bytes,uint64_t mapped_iova,uint64_t mapped_bytes,uint64_t detail)
{
    rejected.push_back({stage,index,status,handle,iova,bytes,mapped_iova,mapped_bytes,detail});
}
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
static uint32_t mmio[SMMU_BYTES/4];
static struct {unsigned calls,fail_call,after;} mf;
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int mevent(void){return ++mf.calls==mf.fail_call;}
static int mread32(void *c,size_t at,uint32_t *v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);if(mevent())return 1;*v=mmio[at/4];return 0;}
static int mread64(void *c,size_t at,uint64_t *v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);if(mevent())return 1;std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *c,size_t at,uint32_t v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);int f=mevent();if(f && !mf.after)return 1;mmio[at/4]=v;return f;}
static int mwrite64(void *c,size_t at,uint64_t v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);int f=mevent();if(f && !mf.after)return 1;std::memcpy(mmio+at/4,&v,8);return f;}
static int mbarrier(void *c){CHECK(c==&mf);return mevent();}
struct CpPeer {
    std::vector<uint32_t> regs,writes;
    unsigned publish=0,acquire=0,barriers=0,fail_publish=0;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clock_us=0;
static int cwrite(void *c,uint32_t reg,uint32_t v)
{CHECK(c==&cp && reg<cp.regs.size());cp.regs[reg]=v;cp.writes.push_back(reg);return 0;}
static int cread(void *c,uint32_t reg,uint32_t *v)
{CHECK(c==&cp && v && reg<cp.regs.size());*v=cp.regs[reg];return 0;}
static int cbarrier(void *c){CHECK(c==&cp);++cp.barriers;return 0;}
static int cpublish(void *c,const volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes==32768);++cp.publish;return cp.publish==cp.fail_publish;}
static int cacquire(void *c,volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes==4096);++cp.acquire;return 0;}
static uint64_t cnow(void *c){CHECK(c==&cp);return clock_us;}
static int cidle(void *c){CHECK(c==&cp);clock_us+=1000;return 0;}
struct Path {
    NativeAdrenoTablePages tables;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit execbuf;
    NativeAdrenoUserClient client;
};
static uint32_t ringmem[8192],fencemem[1024];
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};
static int timeread(void *c,uint32_t address,uint32_t *value)
{CHECK(c==&cp && value && address<cp.regs.size());*value=cp.regs[address];return 0;}
static NativeAdrenoTimeIo timeio{&cp,timeread};
static void smmuReset(void)
{
    std::memset(mmio,0,sizeof(mmio));mf={};streams=(ArmSmmu4KStreamState){};
    smmuio=(ArmSmmu4KIo){&mf,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
}
static int exposed(Path &p)
{
    smmuReset();cp=CpPeer{};clock_us=0;
    std::memset(ringmem,0xef,sizeof(ringmem));std::memset(fencemem,0,sizeof(fencemem));
    if(NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,0x800000,65536,0,16,&p.arena,&p.state,&p.visibility))
        return kIOReturnBadArgument;
    context=(ArmSmmu4KContextConfig){.lower=&p.arena.config,.lower_tables=&p.state.tables,
        .id0=mmio[0x20/4],.id2=mmio[0x28/4],.asid=1,.coherent_walk=1,
        .stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&context_image)==ArmSmmu4KSuccess);
    mmio[0x1008/4]=context_image.cbar;mmio[0x1808/4]=context_image.cba2r;
    mmio[CB/4]=context_image.sctlr;mmio[(CB+0x10)/4]=context_image.tcr2;mmio[(CB+0x30)/4]=context_image.tcr;
    std::memcpy(mmio+(CB+0x20)/4,&context_image.ttbr0,8);
    std::memcpy(mmio+(CB+0x28)/4,&context_image.ttbr1,8);
    mmio[(CB+0x38)/4]=context_image.mair0;
    if(ArmSmmu4KAttachStreams(&smmuio,&streams,routes,2,2,&context,&route_result))return kIOReturnBadArgument;
    NativeAdrenoVmRegion lower={&p.tables,&p.arena,&p.state};
    if(p.vm.attach(&smmuio,&context,&streams,&lower,nullptr,32,1000))return kIOReturnBadArgument;
    if(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000))
        return kIOReturnBadArgument;
    if(p.execbuf.attach(&p.vm,&p.ring))return kIOReturnBadArgument;
    return p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40);
}
#ifndef kIOReturnNotFound
#define kIOReturnNotFound ((IOReturn)0xe00002f0)
#endif
static bool gTestDpuUbwcReady = false;
static bool gTestUbwcStateReady = false;
static uint64_t gTestBusyScanoutPa = 0;
static uint64_t gTestScanoutPa = 0;
struct TestOwnedUbwc { uint64_t owner, anchor; void *desc; uint64_t compPa; uint32_t b, m0, m1, m2; uint64_t gen; bool ready; };
static std::vector<TestOwnedUbwc> gTestOwnedUbwc;
extern "C" bool native_adreno_scanout_busy(uint64_t pa) { return pa != 0 && pa == gTestBusyScanoutPa; }
extern "C" bool native_adreno_ubwc_companion_state_ready(void) { return gTestUbwcStateReady; }
extern "C" bool native_adreno_note_ubwc_companion_pending_owned(uint64_t owner, uint64_t anchor, void *desc, uint32_t b, uint32_t m0, uint32_t m1, uint32_t m2, uint64_t gen) {
    if (!owner || !anchor || !desc || !gen) return false;
    const uint64_t compPa = static_cast<IOMemoryDescriptor *>(desc)->physical_base;
    for (auto &e : gTestOwnedUbwc) {
        if (e.owner == owner && e.gen == gen && e.desc != desc) return false;
        if (e.anchor == anchor) {
            if (e.owner != owner || gen < e.gen) return false;
            if (gen == e.gen) return e.desc == desc && e.compPa == compPa && e.b == b && e.m0 == m0 && e.m1 == m1 && e.m2 == m2;
            e = {owner, anchor, desc, compPa, b, m0, m1, m2, gen, false};
            return true;
        }
        if (e.desc == desc || e.compPa == compPa) return false;
    }
    gTestOwnedUbwc.push_back({owner, anchor, desc, compPa, b, m0, m1, m2, gen, false});
    return true;
}
extern "C" bool native_adreno_commit_ubwc_companion_owned(uint64_t owner, uint64_t anchor, void *desc, uint64_t gen) {
    for (auto &e : gTestOwnedUbwc) if (e.owner == owner && e.anchor == anchor && e.desc == desc && e.gen == gen) { e.ready = true; return true; }
    return false;
}
extern "C" bool native_adreno_invalidate_ubwc_companion_owned(uint64_t owner, uint64_t anchor, void *desc, uint64_t gen) {
    for (size_t i = 0; i < gTestOwnedUbwc.size(); ++i) {
        if (gTestOwnedUbwc[i].owner == owner && gTestOwnedUbwc[i].anchor == anchor && gTestOwnedUbwc[i].desc == desc && gTestOwnedUbwc[i].gen == gen) {
            gTestOwnedUbwc.erase(gTestOwnedUbwc.begin() + ptrdiff_t(i)); return true;
        }
    }
    return false;
}
extern "C" bool native_adreno_ubwc_companion_ready(uint64_t anchor, uint64_t compPa, uint32_t b, uint32_t m0, uint32_t m1, uint32_t m2) {
    for (const auto &e : gTestOwnedUbwc)
        if (e.anchor == anchor && e.ready && e.compPa == compPa && e.b == b && e.m0 == m0 && e.m1 == m1 && e.m2 == m2) return true;
    return false;
}
static uint64_t gTestPairedAnchorPa = 0;
static void *gTestPairedCompDesc = nullptr;
static uint32_t gTestPairedMeta[4] = {};
static uint64_t gTestClearedAnchorPa = 0;
static void *gTestClearedCompDesc = nullptr;
static uint64_t gTestSelfUbw4Pa = 0;
extern "C" bool native_adreno_dpu_ubwc_ready(void) { return gTestDpuUbwcReady; }
extern "C" uint32_t native_adreno_dpu_ubwc_mode(void) { return gTestDpuUbwcReady ? 2u : 0u; }
extern "C" bool native_adreno_is_dpu_scanout_surface(uint64_t pa) { return pa != 0 && pa == gTestScanoutPa; }
extern "C" bool native_adreno_note_ubwc_surface(uint64_t pa, uint32_t b, uint32_t m0, uint32_t m1, uint32_t m2) {
    gTestSelfUbw4Pa = pa; (void)b; (void)m0; (void)m1; (void)m2; return true;
}
extern "C" bool native_adreno_note_ubwc_companion(uint64_t pa, void *cd, uint32_t b, uint32_t m0, uint32_t m1, uint32_t m2) {
    if (gTestPairedAnchorPa && gTestPairedAnchorPa == pa && gTestPairedCompDesc != cd) return false;
    gTestPairedAnchorPa = pa; gTestPairedCompDesc = cd;
    gTestPairedMeta[0] = m0; gTestPairedMeta[1] = m1; gTestPairedMeta[2] = m2; gTestPairedMeta[3] = b;
    return true;
}
extern "C" void native_adreno_clear_ubwc_surface(uint64_t pa) { if (gTestSelfUbw4Pa == pa) gTestSelfUbw4Pa = 0; }
extern "C" void native_adreno_clear_ubwc_by_companion(void *cd) {
    gTestClearedCompDesc = cd;
    if (gTestPairedCompDesc == cd) { gTestPairedAnchorPa = 0; gTestPairedCompDesc = nullptr; }
    gTestOwnedUbwc.erase(std::remove_if(gTestOwnedUbwc.begin(), gTestOwnedUbwc.end(),
        [cd](const TestOwnedUbwc &e) { return e.desc == cd; }), gTestOwnedUbwc.end());
}
extern "C" void native_adreno_clear_ubwc_by_anchor(uint64_t pa) {
    gTestClearedAnchorPa = pa;
    if (gTestPairedAnchorPa == pa) { gTestPairedAnchorPa = 0; gTestPairedCompDesc = nullptr; }
}

int main()
{
    /* A bad IB late in a multi-buffer request is identified before submission.
     * The same client must remain usable after the caller corrects it. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);rejected.clear();
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply bo{};
        CHECK(p.client.allocBo(&alloc,&bo)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap map{bo.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit request{};request.buffer_count=36;
        const unsigned published=cp.publish;
        for(unsigned i=0;i<36;++i)request.buffers[i]={bo.handle,0x800000,256};
        request.buffers[30].handle=bo.handle+1;
        NativeAdrenoAbiSubmitReply reply{99};
        CHECK(p.client.submit(&request,&reply,&ringclock)==kIOReturnBadArgument && !reply.fence);
        CHECK(rejected.size()==1 && rejected[0][0]==NativeAdrenoSubmitHandle && rejected[0][1]==30);
        CHECK(rejected[0][3]==bo.handle+1 && p.execbuf.outstanding()==0 && cp.publish==published);
        request.buffers[30].handle=bo.handle;request.buffers[35].iova=UINT64_MAX-3;
        CHECK(p.client.submit(&request,&reply,&ringclock)==kIOReturnBadArgument && !reply.fence);
        CHECK(rejected.size()==3 && rejected[1][0]==NativeAdrenoSubmitRange && rejected[1][1]==35);
        CHECK(rejected[1][4]==UINT64_MAX-3 && rejected[1][6]==0x800000 && rejected[1][7]==4096);
        CHECK(rejected[2][0]==NativeAdrenoSubmitBackend && !p.execbuf.outstanding() && cp.publish==published);
        request.buffers[35].iova=0x800000;
        CHECK(p.client.submit(&request,&reply,&ringclock)==kIOReturnSuccess && reply.fence==1);
        CHECK(rejected.size()==3);
        reply.fence=99;
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmit,&request,sizeof(request)-1,
            &reply,sizeof(reply),&ringclock)==kIOReturnBadArgument && reply.fence==99);
        CHECK(rejected.size()==4 && rejected[3][0]==NativeAdrenoSubmitTransport);
        CHECK(rejected[3][5]==sizeof(request)-1 && rejected[3][6]==sizeof(request));
        fencemem[1]=1;CHECK(p.execbuf.retireCompleted()==kIOReturnSuccess);
        NativeAdrenoAbiBoFree free{bo.handle};CHECK(p.client.freeBo(&free)==kIOReturnSuccess);
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* Full client transaction: query, allocate, map, submit, wait, free, close. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        CHECK(p.client.submitPriority()==-1);
        CHECK(p.client.setPriority(0,2)==kIOReturnSuccess);
        fixture.gpu_role=6;CHECK(p.client.submitPriority()==0);
        fixture.gpu_role=3;CHECK(p.client.submitPriority()==2);
        fixture.gpu_role=4;CHECK(p.client.submitPriority()==2);
        fixture.gpu_role=7;CHECK(p.client.submitPriority()==0);
        CHECK(p.client.setPriority(1,3)==kIOReturnSuccess && p.client.submitPriority()==1);
        CHECK(p.client.setPriority(3,3)==kIOReturnBadArgument && p.client.submitPriority()==1);
        CHECK(p.client.setPriority(1,6)==kIOReturnBadArgument);
        fixture.gpu_role=6;
        NativeAdrenoAbiParams params{};
        CHECK(p.client.query(&params)==kIOReturnSuccess && params.abi_version==NativeAdrenoAbiVersion);
        CHECK(params.input_bits==32 && params.output_bits==40);
        CHECK(params.max_bo_bytes==(UINT64_C(1)<<32));   /* the GPU address window: the whole 32-bit input range here */
        NativeAdrenoAbiTimestamp no_timer{};
        CHECK(p.client.timestamp(&no_timer)==kIOReturnUnsupported);
        NativeAdrenoAbiStatus no_status{};
        CHECK(p.client.status(&no_status)==kIOReturnUnsupported);
        CHECK(p.client.close()==kIOReturnSuccess); /* empty client closes */
        CHECK(p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{8192,12,1};
        NativeAdrenoAbiBoAllocReply allocated{};
        NativeAdrenoTimer timer;
        CHECK(timer.attach(&timeio,NativeAdrenoTimeCp)==kIOReturnSuccess);
        cp.regs[0x0980]=0x12345678u;cp.regs[0x0981]=0x00000009u;
        CHECK(p.client.attachTimer(&timer)==kIOReturnSuccess);
        NativeAdrenoAbiTimestamp ticks{};
        CHECK(p.client.timestamp(&ticks)==kIOReturnSuccess && ticks.ticks==UINT64_C(0x0000000912345678));
        CHECK(p.client.attachTimer(&timer)==kIOReturnBadArgument);
        NativeAdrenoStatus counters;
        CHECK(p.client.attachStatus(&counters)==kIOReturnSuccess);
        counters.noteFault();counters.noteFault();counters.noteSuspend();
        NativeAdrenoAbiStatus queried{};
        CHECK(p.client.status(&queried)==kIOReturnSuccess && queried.faults==2 && queried.suspends==1);
        counters.noteSuspend();
        CHECK(p.client.status(&queried)==kIOReturnSuccess && queried.faults==2 && queried.suspends==2);
        CHECK(p.client.attachStatus(&counters)==kIOReturnBadArgument);
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess && allocated.handle);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess && mapped.iova==0x800000);
        CHECK(p.client.mapped(allocated.handle) && p.client.liveObjects()==1);
        NativeAdrenoAbiSubmit submit{};
        submit.buffer_count=1;
        submit.buffers[0]={allocated.handle,0x800000,1024};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess && reply.fence==1);
        /* The client's first submission carries the 26-word context entry (ending in the SRAM-init wait) before the IB. */
        CHECK(cp.regs[0x0807]==74 && (ringmem[39]>>16&0x7fu)==0x3f && (ringmem[13]>>16&0x7fu)==0x1f && (ringmem[25]>>16&0x7fu)==0x3c);
        CHECK(ringmem[40]==0x800000 && ringmem[41]==0 && ringmem[42]==256);
        CHECK(p.execbuf.stats().references_held==1);
        NativeAdrenoAbiBoFree released{allocated.handle};
        CHECK(p.client.freeBo(&released)==kIOReturnBusy); /* job outstanding */
        NativeAdrenoAbiWaitFence wait{1,0};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnTimeout);
        CHECK(p.execbuf.outstanding()==1);
        fencemem[1]=1;
        wait.timeout_ns=UINT64_C(1000000);
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(p.execbuf.outstanding()==0);
        NativeAdrenoAbiMetadata meta{};
        meta.handle=allocated.handle;meta.bytes=8;
        std::memcpy(meta.text,"ring-buf",8);
        CHECK(p.client.setMetadata(&meta)==kIOReturnSuccess);
        NativeAdrenoAbiMetadata got{};
        got.handle=allocated.handle;got.bytes=16;
        CHECK(p.client.getMetadata(&got,&got)==kIOReturnSuccess);
        CHECK(got.bytes==8 && !std::memcmp(got.text,"ring-buf",8));
        got.bytes=4;CHECK(p.client.getMetadata(&got,&got)==kIOReturnBadArgument);
        meta.bytes=65;CHECK(p.client.setMetadata(&meta)==kIOReturnBadArgument);
        meta.bytes=8;meta.handle=allocated.handle+9;
        CHECK(p.client.setMetadata(&meta)==kIOReturnBadArgument);
        NativeAdrenoAbiSubmit second{};
        second.buffer_count=1;second.wait_fence=1;
        second.buffers[0]={allocated.handle,0x800000,1024};
        CHECK(p.client.submit(&second,&reply,&ringclock)==kIOReturnSuccess && reply.fence==2);
        const uint32_t wait_wptr=cp.regs[0x0807];
        NativeAdrenoAbiSubmit blocked{};
        blocked.buffer_count=1;blocked.wait_fence=2;
        blocked.buffers[0]={allocated.handle,0x800000,1024};
        CHECK(p.client.submit(&blocked,&reply,&ringclock)==kIOReturnTimeout);
        CHECK(cp.regs[0x0807]==wait_wptr && p.execbuf.outstanding()==1);
        fencemem[1]=2;
        wait.fence=2;wait.timeout_ns=UINT64_C(1000000);
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(p.client.freeBo(&released)==kIOReturnSuccess);
        CHECK(p.client.liveObjects()==0 && !p.client.mapped(allocated.handle));
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* Host import: a caller's pages become a BO with scattered spans, map into the GPU, refuse a CPU-map token and the task-less
     * dispatch path, and unpin on free. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiParams params{};
        CHECK(p.client.query(&params)==kIOReturnSuccess && (params.flags&NativeAdrenoParamsHostImport));
        void *task=reinterpret_cast<void *>(0x77);
        NativeAdrenoAbiBoAllocReply imported{};
        NativeAdrenoAbiBoImport bad{0x10000001,8192};
        CHECK(p.client.importBo(&bad,task,&imported)==kIOReturnBadArgument && !imported.handle);
        bad={0x10000000,0};CHECK(p.client.importBo(&bad,task,&imported)==kIOReturnBadArgument);
        NativeAdrenoAbiBoImport request{0x10000000,4*4096};
        CHECK(p.client.importBo(&request,nullptr,&imported)==kIOReturnBadArgument);
        const unsigned before=fixture.imports_live;
        CHECK(p.client.importBo(&request,task,&imported)==kIOReturnSuccess && imported.handle);
        CHECK(fixture.imports_live==before+1);
        NativeAdrenoMemory *memory=p.client.memoryOf(imported.handle);
        CHECK(memory && memory->imported() && memory->spanCount()==4 && !memory->mapping());
        NativeAdrenoAbiBoCpuMap cpu{imported.handle};
        NativeAdrenoAbiBoCpuMapReply token{};
        CHECK(p.client.cpuMap(&cpu,&token)==kIOReturnUnsupported && !token.token);
        NativeAdrenoAbiBoAllocReply untouched{};
        CHECK(p.client.dispatch(NativeAdrenoMethodBoImport,&request,sizeof(request),&untouched,sizeof(untouched),&ringclock)==kIOReturnUnsupported);
        CHECK(!untouched.handle);
        NativeAdrenoAbiBoMap map{imported.handle,0x808000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        const unsigned physical=fixture.physical_calls;
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess && mapped.iova==0x808000);
        CHECK(fixture.physical_calls==physical+4);   /* published at map, one call per scattered span */
        /* A submission maintains the imported pages before it starts and again when its job is released after completion. */
        NativeAdrenoAbiBoAlloc ib_alloc{4096,12,1};NativeAdrenoAbiBoAllocReply ib{};
        CHECK(p.client.allocBo(&ib_alloc,&ib)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap ib_map{ib.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply ib_mapped{};
        CHECK(p.client.mapBo(&ib_map,&ib_mapped)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit submit{};submit.buffer_count=1;submit.buffers[0]={ib.handle,0x800000,256};
        NativeAdrenoAbiSubmitReply reply{};
        const size_t bytes=fixture.physical_bytes;
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess);
        CHECK(fixture.physical_bytes==bytes+4*4096);
        fencemem[1]=reply.fence;
        NativeAdrenoAbiWaitFence wait{reply.fence,UINT64_C(1000000)};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(fixture.physical_bytes==bytes+2*4*4096);
        NativeAdrenoAbiBoFree ib_free{ib.handle};
        CHECK(p.client.freeBo(&ib_free)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree released{imported.handle};
        CHECK(p.client.freeBo(&released)==kIOReturnSuccess);
        CHECK(fixture.imports_live==before && p.client.liveObjects()==0);
        /* Memory the owner maps read-only cannot be pinned for writing (KERN_PROTECTION_FAILURE): it is pinned for reading, reported read-only,
         * and the GPU mapping the client asks for read/write comes out read-only. */
        fixture.write_protected_imports=true;
        const unsigned prepared=fixture.prepared;
        NativeAdrenoAbiBoAllocReply ro{};
        NativeAdrenoAbiBoImport ro_request{0x20000000,2*4096};
        CHECK(p.client.importBo(&ro_request,task,&ro)==kIOReturnSuccess && ro.handle);
        CHECK(fixture.prepared==prepared+2);   /* the writable attempt, then the read-only one */
        NativeAdrenoMemory *ro_memory=p.client.memoryOf(ro.handle);
        CHECK(ro_memory && ro_memory->readOnly() && ro_memory->imported());
        NativeAdrenoAbiBoMap ro_map{ro.handle,0x80a000,3,0,2,0};NativeAdrenoAbiBoMapReply ro_mapped{};
        CHECK(p.client.mapBo(&ro_map,&ro_mapped)==kIOReturnSuccess && ro_mapped.iova==0x80a000);
        NativeAdrenoAbiBoFree ro_free{ro.handle};
        CHECK(p.client.freeBo(&ro_free)==kIOReturnSuccess);
        fixture.write_protected_imports=false;
        /* Any other prepare failure is still a refusal. */
        fixture.prepare_fail=true;
        CHECK(p.client.importBo(&ro_request,task,&ro)==kIOReturnIOError);
        fixture.prepare_fail=false;
        CHECK(fixture.imports_live==before && p.client.liveObjects()==0);
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* With IO coherence proved, an import the GPU only reads maps write-back inner-shareable whatever the client asked (a GPU-written one
     * stays non-coherent: int-288..291), and neither its map, its submission, its completion nor its free maintains its pages; the GPU's
     * own BOs keep the attributes asked for. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        native_adreno_io_coherent=1;
        const uint32_t skips[4]={native_adreno_coherent_skips[0],native_adreno_coherent_skips[1],native_adreno_coherent_skips[2],
                                 native_adreno_coherent_skips[3]};
        void *task=reinterpret_cast<void *>(0x77);
        NativeAdrenoAbiBoImport request{0x10000000,4*4096};NativeAdrenoAbiBoAllocReply imported{};
        CHECK(p.client.importBo(&request,task,&imported)==kIOReturnSuccess && imported.handle);
        const unsigned physical=fixture.physical_calls;const size_t bytes=fixture.physical_bytes;
        NativeAdrenoAbiBoMap map{imported.handle,0x808000,1,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess && mapped.iova==0x808000);
        CHECK(fixture.physical_calls==physical && native_adreno_coherent_skips[0]==skips[0]+1);
        NativeAdrenoAbiBoAlloc ib_alloc{4096,12,1};NativeAdrenoAbiBoAllocReply ib{};
        CHECK(p.client.allocBo(&ib_alloc,&ib)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap ib_map{ib.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply ib_mapped{};
        CHECK(p.client.mapBo(&ib_map,&ib_mapped)==kIOReturnSuccess);
        CHECK(native_adreno_coherent_skips[0]==skips[0]+1);   /* the GPU's own BO is not coherent */
        NativeAdrenoAbiSubmit submit{};submit.buffer_count=1;submit.buffers[0]={ib.handle,0x800000,256};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess);
        CHECK(fixture.physical_bytes==bytes && native_adreno_coherent_skips[2]>skips[2]);
        fencemem[1]=reply.fence;
        NativeAdrenoAbiWaitFence wait{reply.fence,UINT64_C(1000000)};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(fixture.physical_bytes==bytes);   /* completion maintains only GPU-written imports */
        NativeAdrenoAbiBoFree ib_free{ib.handle};CHECK(p.client.freeBo(&ib_free)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree released{imported.handle};CHECK(p.client.freeBo(&released)==kIOReturnSuccess);
        CHECK(fixture.physical_bytes==bytes && native_adreno_coherent_skips[1]==skips[1]+1 && p.client.liveObjects()==0);
        native_adreno_io_coherent=0;
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* The external-method entry enforces exact record sizes and copies only
     * on success. This is the entire surface the IOKit wrapper may expose. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiParams params{};
        CHECK(p.client.dispatch(NativeAdrenoMethodQuery,nullptr,0,&params,sizeof(params),&ringclock)==kIOReturnSuccess);
        CHECK(params.abi_version==NativeAdrenoAbiVersion);
        unsigned char untouched[sizeof(NativeAdrenoAbiParams)];
        std::memset(untouched,0x5a,sizeof(untouched));
        CHECK(p.client.dispatch(NativeAdrenoMethodQuery,nullptr,1,untouched,sizeof(untouched),&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.dispatch(NativeAdrenoMethodQuery,nullptr,0,untouched,sizeof(untouched)-1,&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.dispatch(NativeAdrenoMethodQuery,nullptr,0,nullptr,0,&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.dispatch(99,nullptr,0,nullptr,0,&ringclock)==kIOReturnUnsupported);
        CHECK(untouched[0]==0x5a && untouched[sizeof(untouched)-1]==0x5a);
        NativeAdrenoAbiBoAlloc alloc{8192,12,1};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.dispatch(NativeAdrenoMethodBoAlloc,&alloc,sizeof(alloc),&allocated,sizeof(allocated),&ringclock)==kIOReturnSuccess);
        CHECK(allocated.handle);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.dispatch(NativeAdrenoMethodBoMap,&map,sizeof(map),&mapped,sizeof(mapped),&ringclock)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit submit{};
        submit.buffer_count=1;submit.buffers[0]={allocated.handle,0x800000,2048};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmit,&submit,sizeof(submit),&reply,sizeof(reply),&ringclock)==kIOReturnSuccess);
        CHECK(reply.fence==1 && cp.regs[0x0807]==74);
        NativeAdrenoAbiWaitFence wait{reply.fence,0};
        CHECK(p.client.dispatch(NativeAdrenoMethodWaitFence,&wait,sizeof(wait),nullptr,0,&ringclock)==kIOReturnTimeout);
        fencemem[1]=1;
        wait.timeout_ns=UINT64_C(1000000);
        CHECK(p.client.dispatch(NativeAdrenoMethodWaitFence,&wait,sizeof(wait),nullptr,0,&ringclock)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree released{allocated.handle};
        CHECK(p.client.dispatch(NativeAdrenoMethodBoFree,&released,sizeof(released),nullptr,0,&ringclock)==kIOReturnSuccess);
        CHECK(p.client.dispatch(NativeAdrenoMethodBoFree,&released,sizeof(released),nullptr,0,&ringclock)==kIOReturnBadArgument);
        NativeAdrenoTimer timer;CHECK(timer.attach(&timeio,NativeAdrenoTimeCp)==kIOReturnSuccess);
        CHECK(p.client.attachTimer(&timer)==kIOReturnSuccess);
        cp.regs[0x0980]=0x00000011u;cp.regs[0x0981]=0x00000022u;
        NativeAdrenoAbiTimestamp ticks{};
        CHECK(p.client.dispatch(NativeAdrenoMethodGetTimestamp,nullptr,0,&ticks,sizeof(ticks),&ringclock)==kIOReturnSuccess);
        CHECK(ticks.ticks==UINT64_C(0x0000002200000011));
        NativeAdrenoStatus counters;
        CHECK(p.client.attachStatus(&counters)==kIOReturnSuccess);
        counters.noteFault();
        NativeAdrenoAbiStatus status{};
        CHECK(p.client.dispatch(NativeAdrenoMethodGetStatus,nullptr,0,&status,sizeof(status),&ringclock)==kIOReturnSuccess);
        CHECK(status.faults==1 && status.suspends==0);
        unsigned char small[4]{};
        CHECK(p.client.dispatch(NativeAdrenoMethodGetStatus,nullptr,0,small,sizeof(small),&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* Refusals never reach a device reference, ring write or unmap. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        const uint32_t wptr=cp.regs[0x0807];
        NativeAdrenoAbiBoAllocReply allocated{};
        NativeAdrenoAbiBoAlloc bad[]={{0,12,0},{4097,12,0},{8192,11,0},
            {8192,25,0},{8192,12,2},{0x10000001,12,0}};
        for(const auto &request:bad)CHECK(p.client.allocBo(&request,&allocated)==kIOReturnBadArgument);
        CHECK(!allocated.handle);
        NativeAdrenoAbiBoAlloc good{4096,12,0};
        CHECK(p.client.allocBo(&good,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap wrong[]={{0,0x800000,3,0,2,0},{allocated.handle,0x800000,2,0,2,0},
            {allocated.handle,0x800001,3,0,2,0},{allocated.handle,0x800000,3,2,2,0},
            {allocated.handle,0x800000,3,0,1,0},{allocated.handle,0x800000,3,0,2,1},
            {allocated.handle+9,0x800000,3,0,2,0}};
        NativeAdrenoAbiBoMapReply mapped{};
        for(const auto &request:wrong)CHECK(p.client.mapBo(&request,&mapped)==kIOReturnBadArgument);
        CHECK(!mapped.iova && !p.client.mapped(allocated.handle));
        NativeAdrenoAbiBoMap request{allocated.handle,0x800000,3,0,2,0};
        CHECK(p.client.mapBo(&request,&mapped)==kIOReturnSuccess);
        CHECK(p.client.mapBo(&request,&mapped)==kIOReturnBusy);
        NativeAdrenoAbiSubmit empty{};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&empty,&reply,&ringclock)==kIOReturnBadArgument);
        empty.buffer_count=17;CHECK(p.client.submit(&empty,&reply,&ringclock)==kIOReturnBadArgument);
        empty.buffer_count=1;empty.reserved=1;CHECK(p.client.submit(&empty,&reply,&ringclock)==kIOReturnBadArgument);
        empty.reserved=0;empty.buffers[0]={allocated.handle+5,0x800000,1024};
        CHECK(p.client.submit(&empty,&reply,&ringclock)==kIOReturnBadArgument);
        empty.buffers[0]={allocated.handle,0x800000,1026};
        CHECK(p.client.submit(&empty,&reply,&ringclock)==kIOReturnBadArgument);
        CHECK(cp.regs[0x0807]==wptr && p.execbuf.outstanding()==0);
        NativeAdrenoAbiWaitFence wait{0,0};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnBadArgument);
        wait.fence=7;
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnBadArgument);
        NativeAdrenoAbiBoFree unknown{allocated.handle+5};
        CHECK(p.client.freeBo(&unknown)==kIOReturnBadArgument);
        CHECK(p.client.close()==kIOReturnBusy); /* object still live */
        NativeAdrenoAbiBoFree final_free{allocated.handle};
        CHECK(p.client.freeBo(&final_free)==kIOReturnSuccess);
        CHECK(p.client.close()==kIOReturnSuccess);
        CHECK(p.client.query(nullptr)==kIOReturnBadArgument);
    }
    /* Connection teardown: an in-flight job, a cpu-map lease and a second queue are all drained by releaseAll. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess);
        NativeAdrenoAbiBoCpuMap cm{allocated.handle};
        NativeAdrenoAbiBoCpuMapReply cr{};
        CHECK(p.client.cpuMap(&cm,&cr)==kIOReturnSuccess && cr.bytes==4096);
        CHECK(p.client.memoryForToken(cr.token)==p.client.memoryOf(allocated.handle));
        CHECK(p.client.memoryForToken(0)==nullptr && p.client.memoryForToken(cr.token+1)==nullptr);
        NativeAdrenoAbiQueueReply queue{};
        CHECK(p.client.createQueue(&queue)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit submit{};
        submit.buffer_count=1;submit.buffers[0]={allocated.handle,0x800000,1024};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess);
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnTimeout); /* the CP has not retired the job */
        CHECK(p.client.liveObjects()==1);
        fencemem[1]=reply.fence;
        CHECK(p.client.releaseAll(nullptr,1000)==kIOReturnBadArgument);
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
        CHECK(p.client.liveObjects()==0 && p.client.memoryForToken(cr.token)==nullptr);
        CHECK(p.client.query(nullptr)==kIOReturnBadArgument && p.client.close()==kIOReturnNotReady);
        CHECK(p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,31,40)==kIOReturnSuccess);
    }
    /* More than the old 64-object limit: 300 unmapped objects live at once, then drained by releaseAll. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        for(unsigned i=0;i<300;++i) {
            NativeAdrenoAbiBoAllocReply allocated{};
            CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess && allocated.handle);
        }
        CHECK(p.client.liveObjects()==300);
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess && p.client.liveObjects()==0);
    }
    /* Constant device facts: unsupported until attached, refused when malformed, then returned verbatim through dispatch. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiDeviceInfo got{};
        CHECK(p.client.deviceInfo(&got)==kIOReturnUnsupported);
        NativeAdrenoAbiDeviceInfo bad{};
        CHECK(p.client.attachDeviceInfo(&bad)==kIOReturnBadArgument);
        static const NativeAdrenoAbiDeviceInfo info={0x43050a01u,3u<<20,0x1000000ull,0x1fffffffff000ull,0x20000000ull,
            0x60000000ull,16,6,1,4,NativeAdrenoDeviceClientIova,0};
        CHECK(p.client.attachDeviceInfo(&info)==kIOReturnSuccess && p.client.attachDeviceInfo(&info)==kIOReturnBadArgument);
        CHECK(p.client.dispatch(NativeAdrenoMethodGetDeviceInfo,nullptr,0,&got,sizeof(got),&ringclock)==kIOReturnSuccess);
        CHECK(got.chip_id==0x43050a01u && got.va_start==0x20000000ull && got.highest_bank_bit==16 && got.ubwc_version==4);
        CHECK(p.client.dispatch(NativeAdrenoMethodGetDeviceInfo,nullptr,0,&got,sizeof(got)-1,&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.close()==kIOReturnSuccess);
        CHECK(p.client.deviceInfo(&got)==kIOReturnNotReady);
    }
    /* Two clients on one VM, submit object and ring (one per process): each maps only inside its own window and reports it as its VA,
     * their queues stay apart, and one tears down while the other's job is still outstanding. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        static const NativeAdrenoAbiDeviceInfo info={0x43050a01u,3u<<20,0x1000000ull,0x1fffffffff000ull,0x20000000ull,
            0x60000000ull,16,6,1,4,NativeAdrenoDeviceClientIova,0};
        NativeAdrenoUserClient other;
        CHECK(other.setScope(NativeAdrenoQueueRange,0x808000,0x8000)==kIOReturnNotReady);
        CHECK(other.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40)==kIOReturnSuccess);
        CHECK(p.client.attachDeviceInfo(&info)==kIOReturnSuccess && other.attachDeviceInfo(&info)==kIOReturnSuccess);
        CHECK(p.client.setScope(0,0x800000,0x8000)==kIOReturnSuccess);
        CHECK(other.setScope(3,0x808000,0x8000)==kIOReturnBadArgument);
        CHECK(other.setScope(NativeAdrenoQueueRange,0x808001,0x8000)==kIOReturnBadArgument);
        CHECK(other.setScope(NativeAdrenoQueueRange,0xfffff000,0x2000)==kIOReturnBadArgument);   /* past the 32-bit input range */
        CHECK(other.setScope(NativeAdrenoQueueRange,0x808000,0x8000)==kIOReturnSuccess);
        NativeAdrenoAbiDeviceInfo got{};
        CHECK(other.deviceInfo(&got)==kIOReturnSuccess && got.va_start==0x808000 && got.va_size==0x8000 && got.chip_id==0x43050a01u);
        CHECK(p.client.deviceInfo(&got)==kIOReturnSuccess && got.va_start==0x800000 && got.va_size==0x8000);
        NativeAdrenoAbiBoAlloc alloc{8192,12,0};
        NativeAdrenoAbiBoAllocReply mine{},theirs{};
        CHECK(p.client.allocBo(&alloc,&mine)==kIOReturnSuccess && other.allocBo(&alloc,&theirs)==kIOReturnSuccess);
        NativeAdrenoAbiBoMapReply mapped{};
        NativeAdrenoAbiBoMap trespass{mine.handle,0x808000,3,0,2,0},straddle{theirs.handle,0x80f000,3,0,2,0},below{theirs.handle,0x800000,3,0,2,0};
        CHECK(p.client.mapBo(&trespass,&mapped)==kIOReturnBadArgument && other.mapBo(&straddle,&mapped)==kIOReturnBadArgument);
        CHECK(other.mapBo(&below,&mapped)==kIOReturnBadArgument && !other.windowPeak());
        NativeAdrenoAbiBoMap ours{mine.handle,0x800000,3,0,2,0},yours{theirs.handle,0x80e000,3,0,2,0};
        CHECK(p.client.mapBo(&ours,&mapped)==kIOReturnSuccess && other.mapBo(&yours,&mapped)==kIOReturnSuccess);
        CHECK(p.client.windowPeak()==0x802000 && other.windowPeak()==0x810000);
        CHECK(p.client.setScope(0,0x800000,0x8000)==kIOReturnBusy);   /* objects are live */
        NativeAdrenoAbiSubmit submit{};
        NativeAdrenoAbiSubmitReply reply{};
        submit.buffer_count=1;submit.buffers[0]={mine.handle,0x800000,1024};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess && reply.fence==1);
        submit.buffers[0]={theirs.handle,0x80e000,1024};
        CHECK(other.submit(&submit,&reply,&ringclock)==kIOReturnSuccess && reply.fence==2);
        CHECK(p.execbuf.queueOutstanding(0) && p.execbuf.queueOutstanding(NativeAdrenoQueueRange));
        fencemem[1]=1;
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess && p.client.liveObjects()==0);
        CHECK(p.execbuf.outstanding()==1 && other.liveObjects()==1);
        CHECK(other.close()==kIOReturnBusy);
        CHECK(other.releaseAll(&ringclock,1000)==kIOReturnTimeout && other.liveObjects()==1);
        fencemem[1]=2;
        CHECK(other.releaseAll(&ringclock,1000)==kIOReturnSuccess && p.execbuf.outstanding()==0);
        CHECK(other.deviceInfo(&got)==kIOReturnNotReady);
    }
    /* int-200: a client opened while another one has a job in flight. Before its first setScope a client owns no queue range (its queue_base_ is the
     * default 0, the first client's), so neither the first scope nor the teardown of a client that never got one may be refused or held up by
     * the first client's jobs. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        static const NativeAdrenoAbiDeviceInfo info={0x43050a01u,3u<<20,0x1000000ull,0x1fffffffff000ull,0x20000000ull,
            0x60000000ull,16,6,1,4,NativeAdrenoDeviceClientIova,0};
        CHECK(p.client.attachDeviceInfo(&info)==kIOReturnSuccess && p.client.setScope(0,0x800000,0x8000)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{8192,12,0};
        NativeAdrenoAbiBoAllocReply mine{};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.allocBo(&alloc,&mine)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap ours{mine.handle,0x800000,3,0,2,0};
        CHECK(p.client.mapBo(&ours,&mapped)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit submit{};
        NativeAdrenoAbiSubmitReply reply{};
        submit.buffer_count=1;submit.buffers[0]={mine.handle,0x800000,1024};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess && p.execbuf.queueOutstanding(0));
        NativeAdrenoUserClient late,never;
        CHECK(late.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40)==kIOReturnSuccess);
        CHECK(late.setScope(NativeAdrenoQueueRange,0x808000,0x8000)==kIOReturnSuccess);
        CHECK(late.ownRangeOutstanding()==false && late.close()==kIOReturnSuccess);
        CHECK(never.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40)==kIOReturnSuccess);
        CHECK(never.ownRangeOutstanding()==false);
        CHECK(never.releaseAll(&ringclock,0)==kIOReturnSuccess);   /* the mount's cleanup after a refused scope */
        CHECK(p.execbuf.queueOutstanding(0) && p.client.ownRangeOutstanding());
        fencemem[1]=1;
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    }
    /* Completed work never pins a buffer: no wait() call, the CP only advances its fence, and BoFree still succeeds. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit submit{};
        submit.buffer_count=1;submit.buffers[0]={allocated.handle,0x800000,1024};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree request{allocated.handle};
        CHECK(p.client.freeBo(&request)!=kIOReturnSuccess); /* the job is still in flight */
        fencemem[1]=reply.fence;
        CHECK(p.client.freeBo(&request)==kIOReturnSuccess && p.client.liveObjects()==0);
        NativeAdrenoAbiWaitFence wait{reply.fence,0};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess); /* retired job, fence already passed */
        NativeAdrenoAbiWaitFence future{reply.fence+5,0};
        CHECK(p.client.waitFence(&future,&ringclock)==kIOReturnBadArgument);
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* Pageable allocations report failure and leave the client able to allocate again. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc big{1u<<20,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        fixture.allocation_fail_count=1;
        CHECK(p.client.allocBo(&big,&allocated)==kIOReturnNoMemory && !allocated.handle && fixture.allocation_fail_count==0);
        CHECK(p.client.allocBo(&big,&allocated)==kIOReturnSuccess && allocated.handle);
        NativeAdrenoAbiBoAllocReply second{};
        fixture.allocation_fail_count=1; /* the pageable allocation fails */
        CHECK(p.client.allocBo(&big,&second)==kIOReturnNoMemory && !second.handle && fixture.allocation_fail_count==0);
        NativeAdrenoAbiBoAlloc demanded{1u<<20,12,1};
        fixture.allocation_fail_count=1; /* a demanded contiguous run is not retried scattered */
        CHECK(p.client.allocBo(&demanded,&second)==kIOReturnNoMemory);
        CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    }
    /* Version and mount refusals, then a commit that poisons everything. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoUserClient client;
        CHECK(client.open(NativeAdrenoAbiVersion+1,&p.vm,&p.execbuf,&p.ring,32,40)==kIOReturnUnsupported);
        CHECK(client.open(NativeAdrenoAbiVersion,nullptr,&p.execbuf,&p.ring,32,40)==kIOReturnBadArgument);
        CHECK(client.open(NativeAdrenoAbiVersion,&p.vm,nullptr,&p.ring,32,40)==kIOReturnBadArgument);
        CHECK(client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,30,40)==kIOReturnBadArgument);
        CHECK(client.close()==kIOReturnNotReady && client.query(nullptr)==kIOReturnBadArgument);
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess);
        cp.fail_publish=cp.publish+1;
        NativeAdrenoAbiSubmit submit{};
        submit.buffer_count=1;submit.buffers[0]={allocated.handle,0x800000,4096};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnIOError && !reply.fence);
        CHECK(p.execbuf.poisoned() && p.execbuf.outstanding()==1);
        NativeAdrenoAbiBoFree retained{allocated.handle};
        CHECK(p.client.freeBo(&retained)==kIOReturnBusy);
        CHECK(p.client.close()==kIOReturnBusy);
    }
    /* CPU mapping leases keep the backing object alive for the user mapping. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoCpuMap map{allocated.handle};
        NativeAdrenoAbiBoCpuMapReply mapped{};
        CHECK(p.client.cpuMap(&map,&mapped)==kIOReturnSuccess);
        CHECK(mapped.token && mapped.bytes==4096);
        const uint32_t token=mapped.token;
        CHECK(p.client.cpuMap(&map,&mapped)==kIOReturnSuccess && mapped.token==token);
        NativeAdrenoAbiBoFree released{allocated.handle};
        CHECK(p.client.freeBo(&released)==kIOReturnBusy);
        CHECK(p.client.close()==kIOReturnBusy);
        NativeAdrenoAbiBoCpuUnmap wrong{allocated.handle,token+1,0};
        CHECK(p.client.cpuUnmap(&wrong)==kIOReturnBadArgument);
        NativeAdrenoAbiBoCpuUnmap unmap{allocated.handle,token,0};
        CHECK(p.client.cpuUnmap(&unmap)==kIOReturnSuccess);
        CHECK(p.client.freeBo(&released)==kIOReturnBusy); /* one lease left */
        CHECK(p.client.cpuUnmap(&unmap)==kIOReturnSuccess);
        CHECK(p.client.cpuUnmap(&unmap)==kIOReturnBusy);
        CHECK(p.client.freeBo(&released)==kIOReturnSuccess);
        CHECK(p.client.cpuMap(&map,&mapped)==kIOReturnBadArgument);
        CHECK(p.client.close()==kIOReturnSuccess);
    }
    /* Queue objects bind submissions and must be drained before close. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        for(unsigned i=1;i<8;++i) {
            NativeAdrenoAbiQueueReply reply{};
            CHECK(p.client.createQueue(&reply)==kIOReturnSuccess && reply.queue==i);
        }
        NativeAdrenoAbiQueueReply extra{};
        CHECK(p.client.createQueue(&extra)==kIOReturnSuccess && extra.queue==8);   /* queues grow as msm's submitqueues do */
        NativeAdrenoAbiBoAlloc alloc{4096,12,0};
        NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(p.client.allocBo(&alloc,&allocated)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap map{allocated.handle,0x800000,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        CHECK(p.client.mapBo(&map,&mapped)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit first{};
        first.buffer_count=1;first.queue=1;first.buffers[0]={allocated.handle,0x800000,512};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(p.client.submit(&first,&reply,&ringclock)==kIOReturnSuccess && reply.fence==1);
        NativeAdrenoAbiQueue close{1};
        CHECK(p.client.closeQueue(&close)==kIOReturnBusy);
        NativeAdrenoAbiSubmit second{};
        second.buffer_count=1;second.queue=2;second.buffers[0]={allocated.handle,0x800000,512};
        CHECK(p.client.submit(&second,&reply,&ringclock)==kIOReturnSuccess && reply.fence==2);
        fencemem[1]=1;
        NativeAdrenoAbiWaitFence wait{1,0};
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(p.client.closeQueue(&close)==kIOReturnSuccess);
        fencemem[1]=2;wait.fence=2;
        CHECK(p.client.waitFence(&wait,&ringclock)==kIOReturnSuccess);
        CHECK(p.client.closeQueue(&close)==kIOReturnBadArgument);
        CHECK(p.client.submit(&first,&reply,&ringclock)==kIOReturnBadArgument);
        NativeAdrenoAbiQueue none{0};
        CHECK(p.client.closeQueue(&none)==kIOReturnBadArgument);
        NativeAdrenoAbiQueue two{2};
        CHECK(p.client.close()==kIOReturnBusy); /* queue 2 still open */
        CHECK(p.client.closeQueue(&two)==kIOReturnSuccess);
        for(uint64_t id=3;id<=8;++id) {
            NativeAdrenoAbiQueue rest{id};
            CHECK(p.client.closeQueue(&rest)==kIOReturnSuccess);
        }
        NativeAdrenoAbiBoFree released{allocated.handle};
        CHECK(p.client.freeBo(&released)==kIOReturnSuccess);
        CHECK(p.client.close()==kIOReturnSuccess);
        NativeAdrenoAbiQueueReply after{};
        CHECK(p.client.createQueue(&after)==kIOReturnNotReady);
    }
    CHECK(native_adreno_submit_count() == native_adreno_method_stats[5][0] + native_adreno_method_stats[19][0] + native_adreno_method_stats[21][0]);
    CHECK(native_adreno_submit_count() >= 1u);
    /* V46 Cure 2: importRwCoherentEnabled() defaults to false unless gpu-import-rw-coherent=1 is explicitly set. */
    native_adreno_import_rw_coherent = ~0u;
    CHECK(!NativeAdrenoUserClient::importRwCoherentEnabled() && native_adreno_import_rw_coherent == 0u);
    /* R5 Fix A: NativeAdrenoParamsImportRwCoherent query gating + mapBo WB-IS coherence safety checks. */
    {
        const uint32_t saved_io = native_adreno_io_coherent;
        const uint32_t saved_owned = native_adreno_owned_coherent;
        const uint32_t saved_imp = native_adreno_import_rw_coherent;
        native_adreno_io_coherent = 1;
        native_adreno_owned_coherent = ~0u;
        native_adreno_import_rw_coherent = ~0u;
        CHECK(!NativeAdrenoUserClient::ownedCoherent());
        CHECK(!NativeAdrenoUserClient::importRwCoherentEnabled());
        CHECK(NativeAdrenoUserClient::systemWriteCombined());
        native_adreno_owned_coherent = 1;
        native_adreno_import_rw_coherent = 1;
        test_import_uncached_override = false;

        Path p; CHECK(exposed(p) == kIOReturnSuccess);
        NativeAdrenoAbiParams q{};
        /* Non-compositor client gets NativeAdrenoParamsImportRwCoherent when IO+owned+import-rw coherent. */
        CHECK(p.client.query(&q) == kIOReturnSuccess);
        CHECK((q.flags & NativeAdrenoParamsImportRwCoherent) != 0);

        /* Render server (WindowServer/backboardd) NEVER receives NativeAdrenoParamsImportRwCoherent. */
        p.client.setRenderServer(true);
        CHECK(p.client.query(&q) == kIOReturnSuccess);
        CHECK((q.flags & NativeAdrenoParamsImportRwCoherent) == 0);

        void *task = reinterpret_cast<void *>(0x88);
        NativeAdrenoAbiBoImport impReq{0x30000000, 8192};
        NativeAdrenoAbiBoAllocReply impRep{};
        CHECK(p.client.importBo(&impReq, task, &impRep) == kIOReturnSuccess && impRep.handle != 0);

        /* Render server requesting WB-IS on RW import is refused with kIOReturnBadArgument. */
        NativeAdrenoAbiBoMap mreq{impRep.handle, 0x808000, 3u, 1u, 3u, 0u};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnBadArgument);

        /* Switch back to normal client: shareability!=3 refused, boot-arg off refused, io_coherent off refused. */
        p.client.setRenderServer(false);
        mreq.shareability = 2u;
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnBadArgument);
        mreq.shareability = 3u;
        native_adreno_import_rw_coherent = 0;
        CHECK(p.client.query(&q) == kIOReturnSuccess && (q.flags & NativeAdrenoParamsImportRwCoherent) == 0);
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnBadArgument);
        native_adreno_import_rw_coherent = 1;
        native_adreno_io_coherent = 0;
        CHECK(p.client.query(&q) == kIOReturnSuccess && (q.flags & NativeAdrenoParamsImportRwCoherent) == 0);
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnBadArgument);
        native_adreno_io_coherent = 1;
        native_adreno_owned_coherent = 0;
        CHECK(p.client.query(&q) == kIOReturnSuccess && (q.flags & NativeAdrenoParamsImportRwCoherent) == 0);
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnBadArgument);
        native_adreno_owned_coherent = 1;

        /* Normal client cached RW import with writeback=1, shareability=3 succeeds with 0 physical dc civac! */
        const size_t phys_before = fixture.physical_calls;
        CHECK(p.client.mapBo(&mreq, &mrep) == kIOReturnSuccess && mrep.iova == 0x808000);
        CHECK(fixture.physical_calls == phys_before);
        CHECK(p.vm.acquireImported() == kIOReturnSuccess);
        CHECK(fixture.physical_calls == phys_before);

        /* R6: Both normal client and render_server_ advertise NativeAdrenoParamsImportUncachedProbe. */
        CHECK((q.flags & NativeAdrenoParamsImportUncachedProbe) != 0);
        p.client.setRenderServer(true);
        CHECK(p.client.query(&q) == kIOReturnSuccess && (q.flags & NativeAdrenoParamsImportUncachedProbe) != 0);
        p.client.setRenderServer(false);

        /* Cached RW import MUST reject NativeAdrenoMapFlagRequireUncached with kIOReturnUnsupported without mapping! */
        NativeAdrenoAbiBoImport impCached2{0x30020000, 8192};
        NativeAdrenoAbiBoAllocReply cached2Rep{};
        CHECK(p.client.importBo(&impCached2, task, &cached2Rep) == kIOReturnSuccess && cached2Rep.handle != 0);
        NativeAdrenoAbiBoMap probeCached{cached2Rep.handle, 0x80c000, 3u, 0u, 2u, NativeAdrenoMapFlagRequireUncached};
        CHECK(p.client.mapBo(&probeCached, &mrep) == kIOReturnUnsupported);
        /* Invalid flag combinations on RequireUncached (wb=1, sh=3, RO, unknown reserved=2) -> kIOReturnBadArgument. */
        probeCached.writeback = 1u; CHECK(p.client.mapBo(&probeCached, &mrep) == kIOReturnBadArgument);
        probeCached.writeback = 0u; probeCached.shareability = 3u; CHECK(p.client.mapBo(&probeCached, &mrep) == kIOReturnBadArgument);
        probeCached.shareability = 2u; probeCached.permissions = 1u; CHECK(p.client.mapBo(&probeCached, &mrep) == kIOReturnBadArgument);
        probeCached.permissions = 3u; probeCached.reserved = 2u; CHECK(p.client.mapBo(&probeCached, &mrep) == kIOReturnBadArgument);
        NativeAdrenoAbiBoFree fc2{cached2Rep.handle};
        CHECK(p.client.freeBo(&fc2) == kIOReturnSuccess);

        /* Uncached (WC / scanout) RW import MUST reject writeback=1 and succeed with NativeAdrenoMapFlagRequireUncached
         * (keeping pristine 4K-aligned iova and non-coherent wb=0/sh=2 SMMU PTE), for BOTH normal client and render server! */
        test_import_uncached_override = true;
        NativeAdrenoAbiBoImport impUnc{0x30010000, 8192};
        NativeAdrenoAbiBoAllocReply uncRep{};
        CHECK(p.client.importBo(&impUnc, task, &uncRep) == kIOReturnSuccess && uncRep.handle != 0);
        NativeAdrenoAbiBoMap uncWb{uncRep.handle, 0x80c000, 3u, 1u, 3u, 0u};
        CHECK(p.client.mapBo(&uncWb, &mrep) == kIOReturnBadArgument);
        p.client.setRenderServer(true);
        NativeAdrenoAbiBoMap uncProbe{uncRep.handle, 0x80c000, 3u, 0u, 2u, NativeAdrenoMapFlagRequireUncached};
        CHECK(p.client.mapBo(&uncProbe, &mrep) == kIOReturnSuccess && mrep.iova == 0x80c000);
        p.client.setRenderServer(false);
        test_import_uncached_override = false;

        NativeAdrenoAbiBoFree f1{impRep.handle}, f2{uncRep.handle};
        CHECK(p.client.freeBo(&f1) == kIOReturnSuccess);
        CHECK(p.client.freeBo(&f2) == kIOReturnSuccess);
        CHECK(p.client.close() == kIOReturnSuccess);
        native_adreno_io_coherent = saved_io;
        native_adreno_owned_coherent = saved_owned;
        native_adreno_import_rw_coherent = saved_imp;
        std::puts("PASS R5 Fix A: NativeAdrenoParamsImportRwCoherent query gating + WB-IS mapBo safety");
    }
    /* V45 ABI reconciliation: Method 21 SubmitManifestFlex submit_count + Method 22 / 19(24B->0B)->22 BoClean + phase==Unmap defer guard. */
    {
        Path p; CHECK(exposed(p) == kIOReturnSuccess);
        NativeAdrenoAbiParams q{};
        CHECK(p.client.query(&q) == kIOReturnSuccess);
        CHECK((q.flags & NativeAdrenoParamsSubmitManifestFlex) != 0);
        CHECK((q.flags & NativeAdrenoParamsImportUncachedProbe) != 0);

        NativeAdrenoAbiBoAlloc ibReq{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply ibRep{};
        CHECK(p.client.allocBo(&ibReq, &ibRep) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap ibMap{ibRep.handle, 0x800000, 3u, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply ibMapRep{};
        CHECK(p.client.mapBo(&ibMap, &ibMapRep) == kIOReturnSuccess);

        void *task = reinterpret_cast<void *>(0x77);
        NativeAdrenoAbiBoImport impReq{0x31000000, 8192};
        NativeAdrenoAbiBoAllocReply impRep{};
        CHECK(p.client.importBo(&impReq, task, &impRep) == kIOReturnSuccess);

        const uint32_t beforeSubmits = native_adreno_submit_count();
        const uint32_t beforeM21 = native_adreno_method_stats[NativeAdrenoMethodSubmitManifestFlex][0];
        struct {
            NativeAdrenoAbiSubmitManifestFlexHdr hdr;
            NativeAdrenoAbiSubmitBuffer ib;
        } flexWire{};
        flexWire.hdr.buffer_count = 1;
        flexWire.hdr.access_count = 0;
        flexWire.hdr.manifest_flags = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete | NativeAdrenoManifestFlagHasCpuTags;
        flexWire.hdr.manifest_seq = 1;
        flexWire.ib = {ibRep.handle, 0x800000, 64};
        NativeAdrenoAbiSubmitReply srep{};
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex, &flexWire, sizeof(flexWire), &srep, sizeof(srep), &ringclock) == kIOReturnSuccess);
        CHECK(native_adreno_method_stats[NativeAdrenoMethodSubmitManifestFlex][0] == beforeM21 + 1u);
        CHECK(native_adreno_submit_count() == beforeSubmits + 1u);
        fencemem[0] = p.ring.writePointer(); fencemem[1] = (uint32_t)srep.fence;
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess);

        /* V1 Turnip selector 19 (24 B -> 0 B) disambiguates to Method 22 BoClean without incrementing submit_count! */
        const uint32_t beforeCleans = native_adreno_bo_cleans[0];
        const uint32_t beforeM22 = native_adreno_method_stats[NativeAdrenoMethodBoClean][0];
        NativeAdrenoAbiBoClean bc{0x31000000, 4096, 1u, 0u};
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifest, &bc, sizeof(bc), nullptr, 0, &ringclock) == kIOReturnSuccess);
        CHECK(native_adreno_method_stats[NativeAdrenoMethodBoClean][0] == beforeM22 + 1u);
        CHECK(native_adreno_bo_cleans[0] == beforeCleans + 1u);
        CHECK(native_adreno_submit_count() == beforeSubmits + 1u);
        CHECK(p.client.dispatch(NativeAdrenoMethodBoClean, &bc, sizeof(bc), nullptr, 0, &ringclock) == kIOReturnSuccess);
        CHECK(native_adreno_method_stats[NativeAdrenoMethodBoClean][0] == beforeM22 + 2u);

        /* Verify setDeferAcquire(true) ONLY defers NativeAdrenoPhaseUnmap, never NativeAdrenoPhaseComplete (unlocked fencePass)! */
        NativeAdrenoMemory phaseMem;
        CHECK(phaseMem.importTask(task, 0x32000000, 8192, 36, 16384) == kIOReturnSuccess);
        phaseMem.setDeferAcquire(true);
        const size_t physBeforeComplete = fixture.physical_calls;
        CHECK(phaseMem.acquireDeviceWrites(0, 8192, NativeAdrenoPhaseComplete) == kIOReturnSuccess);
        CHECK(fixture.physical_calls > physBeforeComplete); /* PhaseComplete executed immediately, NOT deferred! */
        CHECK(!phaseMem.takeDeferredAcquire());
        phaseMem.setDeferAcquire(true);
        const size_t physBeforeUnmap = fixture.physical_calls;
        CHECK(phaseMem.acquireDeviceWrites(0, 8192, NativeAdrenoPhaseUnmap) == kIOReturnSuccess);
        CHECK(fixture.physical_calls == physBeforeUnmap); /* PhaseUnmap deferred cleanly! */
        CHECK(phaseMem.takeDeferredAcquire());
        CHECK(phaseMem.release() == kIOReturnSuccess);

        NativeAdrenoAbiBoFree fib{ibRep.handle}, fimp{impRep.handle};
        CHECK(p.client.freeBo(&fib) == kIOReturnSuccess);
        CHECK(p.client.freeBo(&fimp) == kIOReturnSuccess);
        CHECK(p.client.close() == kIOReturnSuccess);
        std::puts("PASS V45 ABI reconciliation: Method 21 submit_count + Method 22 / 19->22 BoClean + PhaseUnmap defer safety");
    }
    /* K62-3/K62-4: Verify QUERY DPU_UBWC_MODE bits 11:10 + DPUQ / UBW4 / UBWC / UBW0 + freeBo cleanup! */
    {
        Path p; CHECK(exposed(p) == kIOReturnSuccess);
        gTestDpuUbwcReady = false;
        NativeAdrenoAbiParams qp{};
        CHECK(p.client.query(&qp) == kIOReturnSuccess);
        CHECK(((qp.flags >> NativeAdrenoParamsDpuUbwcModeShift) & NativeAdrenoParamsDpuUbwcModeMask) == 0u);
        CHECK((qp.flags & NativeAdrenoParamsOwnedCoherent) == 0u);
        CHECK((qp.flags & NativeAdrenoParamsImportRwCoherent) == 0u);
        gTestDpuUbwcReady = true;
        CHECK(p.client.query(&qp) == kIOReturnSuccess);
        CHECK(((qp.flags >> NativeAdrenoParamsDpuUbwcModeShift) & NativeAdrenoParamsDpuUbwcModeMask) == 2u);

        void *task = reinterpret_cast<void *>(0x77);
        NativeAdrenoAbiBoImport impA{0x33000000ULL, 8192ULL};
        NativeAdrenoAbiBoImport impC{0x33100000ULL, 16384ULL};
        NativeAdrenoAbiBoAllocReply repA{}, repC{};
        CHECK(p.client.importBo(&impA, task, &repA) == kIOReturnSuccess && repA.handle != 0);
        CHECK(p.client.importBo(&impC, task, &repC) == kIOReturnSuccess && repC.handle != 0);
        const uint64_t anchorPa = p.client.memoryOf(repA.handle)->spans()[0].physical;
        const uint64_t compPa = p.client.memoryOf(repC.handle)->spans()[0].physical;
        CHECK(anchorPa != 0 && compPa != 0 && anchorPa != compPa);

        NativeAdrenoAbiMetadata dpuq{};
        dpuq.handle = repA.handle; dpuq.bytes = 4; std::memcpy(dpuq.text, "DPUQ", 4);
        gTestScanoutPa = 0;
        CHECK(p.client.setMetadata(&dpuq) == kIOReturnNotFound);
        gTestScanoutPa = anchorPa;
        CHECK(p.client.setMetadata(&dpuq) == kIOReturnSuccess);

        NativeAdrenoAbiMetadata ubw4{};
        ubw4.handle = repC.handle; ubw4.bytes = 20; std::memcpy(ubw4.text, "UBW4", 4);
        const uint32_t m4[4] = {4096u, 256u, 64u, 16384u};
        std::memcpy(ubw4.text + 4, m4, sizeof(m4));
        CHECK(p.client.setMetadata(&ubw4) == kIOReturnSuccess);
        CHECK(gTestSelfUbw4Pa == compPa);

        NativeAdrenoAbiMetadata pair{};
        pair.handle = repA.handle; pair.bytes = 28; std::memcpy(pair.text, "UBWC", 4);
        std::memcpy(pair.text + 4, &repC.handle, 8);
        std::memcpy(pair.text + 12, m4, sizeof(m4));
        CHECK(p.client.setMetadata(&pair) == kIOReturnSuccess);
        CHECK(gTestSelfUbw4Pa == 0);
        CHECK(gTestPairedAnchorPa == anchorPa && gTestPairedCompDesc != nullptr);
        CHECK(gTestPairedMeta[0] == 4096u && gTestPairedMeta[1] == 256u && gTestPairedMeta[2] == 64u && gTestPairedMeta[3] == 16384u);

        /* #44 UBW0 unpairs anchor cleanly even when DPU ready is toggled off! */
        gTestDpuUbwcReady = false;
        NativeAdrenoAbiMetadata ubw0{};
        ubw0.handle = repA.handle; ubw0.bytes = 4; std::memcpy(ubw0.text, "UBW0", 4);
        CHECK(p.client.setMetadata(&ubw0) == kIOReturnSuccess);
        CHECK(gTestClearedAnchorPa == anchorPa && gTestPairedAnchorPa == 0);

        /* Re-pair and verify freeBo(repC) calls native_adreno_clear_ubwc_by_companion! */
        gTestDpuUbwcReady = true;
        CHECK(p.client.setMetadata(&pair) == kIOReturnSuccess);
        NativeAdrenoAbiBoFree frC{repC.handle}, frA{repA.handle};
        CHECK(p.client.freeBo(&frC) == kIOReturnSuccess);
        CHECK(gTestClearedCompDesc != nullptr && gTestPairedCompDesc == nullptr);
        CHECK(p.client.freeBo(&frA) == kIOReturnSuccess);
        CHECK(p.client.close() == kIOReturnSuccess);
        gTestDpuUbwcReady = false;
        std::puts("PASS K62-3/K62-4: QUERY DPU_UBWC_MODE + DPUQ/UBWC/UBW4/UBW0 + freeBo cleanup");
    }

    /* #48: Verify ScanoutCancelReturn (512), UbwcCompanionState (4096), UBWP/UBWR/UBWI/UBWQ, and blockedScanoutSurface() kIOReturnBusy! */
    {
        Path p; CHECK(exposed(p) == kIOReturnSuccess);
        gTestDpuUbwcReady = true;
        gTestUbwcStateReady = false;
        NativeAdrenoAbiParams qp{};
        CHECK(p.client.query(&qp) == kIOReturnSuccess);
        CHECK((qp.flags & NativeAdrenoParamsScanoutCancelReturn) != 0u);
        CHECK((qp.flags & NativeAdrenoParamsUbwcCompanionState) == 0u);
        gTestUbwcStateReady = true;
        gTestDpuUbwcReady = false;
        CHECK(p.client.query(&qp) == kIOReturnSuccess);
        CHECK((qp.flags & NativeAdrenoParamsUbwcCompanionState) != 0u);
        gTestDpuUbwcReady = true;

        void *task = reinterpret_cast<void *>(0x88);
        NativeAdrenoAbiBoAlloc ibReq{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply ibRep{}, repA{}, repC{};
        CHECK(p.client.allocBo(&ibReq, &ibRep) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap ibMap{ibRep.handle, 0x800000, 3u, 0u, 2u, 0u}, impMapA{}, impMapC{};
        NativeAdrenoAbiBoMapReply mapRep{};
        CHECK(p.client.mapBo(&ibMap, &mapRep) == kIOReturnSuccess);

        NativeAdrenoAbiBoImport impA{0x34000000ULL, 16384ULL}, impC{0x34100000ULL, 16384ULL};
        CHECK(p.client.importBo(&impA, task, &repA) == kIOReturnSuccess);
        CHECK(p.client.importBo(&impC, task, &repC) == kIOReturnSuccess);
        impMapA = {repA.handle, 0x804000, 3u, 0u, 2u, 0u};
        impMapC = {repC.handle, 0x808000, 3u, 0u, 2u, 0u};
        CHECK(p.client.mapBo(&impMapA, &mapRep) == kIOReturnSuccess);
        CHECK(p.client.mapBo(&impMapC, &mapRep) == kIOReturnSuccess);
        const uint64_t anchorPa = p.client.memoryOf(repA.handle)->spans()[0].physical;

        /* Pre-submit scanout busy check on Method 21: write (acc=2) returns kIOReturnBusy with 0 fence & 0 tally error, read (acc=1) passes! */
        gTestBusyScanoutPa = anchorPa;
        const uint32_t m21ErrBefore = native_adreno_method_stats[NativeAdrenoMethodSubmitManifestFlex][1];
        struct {
            NativeAdrenoAbiSubmitManifestFlexHdr hdr;
            NativeAdrenoAbiSubmitBuffer ib;
            NativeAdrenoAbiSubmitAccess acc;
        } flexBusy{};
        flexBusy.hdr.buffer_count = 1;
        flexBusy.hdr.access_count = 1;
        flexBusy.hdr.manifest_flags = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete | NativeAdrenoManifestFlagHasCpuTags;
        flexBusy.hdr.manifest_seq = 1;
        flexBusy.ib = {ibRep.handle, 0x800000, 64};
        flexBusy.acc = {repA.handle, 0, (2u << 30) | 4u, 1ULL};
        NativeAdrenoAbiSubmitReply srep{};
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex, &flexBusy, sizeof(flexBusy), &srep, sizeof(srep), &ringclock) == kIOReturnBusy);
        CHECK(p.client.blockedScanoutSurface() == anchorPa && srep.fence == 0);
        CHECK(native_adreno_method_stats[NativeAdrenoMethodSubmitManifestFlex][1] == m21ErrBefore);
        /* Read-only access (acc=1) is NOT blocked by scanout busy! */
        flexBusy.acc.pages_and_flags = (1u << 30) | 4u;
        CHECK(p.client.dispatch(NativeAdrenoMethodSubmitManifestFlex, &flexBusy, sizeof(flexBusy), &srep, sizeof(srep), &ringclock) == kIOReturnSuccess && srep.fence != 0);
        fencemem[0] = p.ring.writePointer(); fencemem[1] = uint32_t(srep.fence);
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess);
        gTestBusyScanoutPa = 0;

        /* Owned UBWP -> UBWQ (NotFound while pending) -> UBWR -> UBWQ (Success) -> UBWI -> UBWQ (NotFound). */
        gTestOwnedUbwc.clear();
        const uint32_t dims[4] = {4096u, 1024u, 64u, 16384u};
        uint64_t gen = 7ULL;
        NativeAdrenoAbiMetadata ubwp{}, ubwq{}, ubwr{}, ubwi{};
        ubwp.handle = repA.handle; ubwp.bytes = 36u;
        std::memcpy(ubwp.text, "UBWP", 4);
        std::memcpy(ubwp.text + 4, &repC.handle, 8);
        std::memcpy(ubwp.text + 12, dims, 16);
        std::memcpy(ubwp.text + 28, &gen, 8);
        ubwq.handle = repA.handle; ubwq.bytes = 28u;
        std::memcpy(ubwq.text, "UBWQ", 4);
        std::memcpy(ubwq.text + 4, &repC.handle, 8);
        std::memcpy(ubwq.text + 12, dims, 16);
        ubwr.handle = repA.handle; ubwr.bytes = 12u;
        std::memcpy(ubwr.text, "UBWR", 4);
        std::memcpy(ubwr.text + 4, &gen, 8);
        ubwi.handle = repA.handle; ubwi.bytes = 12u;
        std::memcpy(ubwi.text, "UBWI", 4);
        std::memcpy(ubwi.text + 4, &gen, 8);

        CHECK(p.client.setMetadata(&ubwp) == kIOReturnSuccess);
        CHECK(p.client.setMetadata(&ubwq) == kIOReturnNotFound);
        CHECK(p.client.setMetadata(&ubwr) == kIOReturnSuccess);
        CHECK(p.client.setMetadata(&ubwq) == kIOReturnSuccess);
        CHECK(p.client.setMetadata(&ubwi) == kIOReturnSuccess);
        CHECK(p.client.setMetadata(&ubwq) == kIOReturnNotFound);

        NativeAdrenoRingClock clk{nullptr, [](void *) -> uint64_t { return 0; }, nullptr};
        CHECK(p.client.releaseAll(&clk, 1000) == kIOReturnSuccess);
        gTestDpuUbwcReady = false;
        gTestUbwcStateReady = false;
        std::puts("PASS #48: ScanoutCancelReturn/UbwcCompanionState flags + blockedScanoutSurface kIOReturnBusy + UBWP/UBWR/UBWI/UBWQ");
    }
    /* K66-2: Multi-VM & compositor cross-process WB-IS (IOMMU_CACHE) snoop-race closure under defer_submit_acquire_! */
    {
        const uint32_t saved_io = native_adreno_io_coherent;
        const uint32_t saved_owned = native_adreno_owned_coherent;
        const uint32_t saved_imp = native_adreno_import_rw_coherent;
        native_adreno_io_coherent = 1u;
        native_adreno_owned_coherent = 0u;
        native_adreno_import_rw_coherent = 0u;

        Path p;
        CHECK(exposed(p) == kIOReturnSuccess);

        struct ProcVm {
            NativeAdrenoTablePages tables;
            ArmSmmu4KLiveArena arena;
            ArmSmmu4KLiveState state{};
            ArmSmmu4KLiveVisibility vis;
            ArmSmmu4KContextConfig cfg{};
            NativeAdrenoVm vm;
            NativeAdrenoUserClient client;
        };
        auto initProcClient = [&](ProcVm &pv, unsigned asid, uint32_t slot, bool is_ws_client, uint64_t qbase) {
            CHECK(NativeAdrenoPrepareSmmuMemory(&pv.tables, 32, 40, 0x800000, 65536, 0, 16,
                                                &pv.arena, &pv.state, &pv.vis) == kIOReturnSuccess);
            pv.state.detached = 1;
            pv.state.context_offset = CB;
            pv.cfg = context;
            pv.cfg.lower = &pv.arena.config;
            pv.cfg.lower_tables = &pv.state.tables;
            pv.cfg.asid = asid;
            pv.cfg.ttbr0_switched = 1;
            NativeAdrenoVmRegion lower = {&pv.tables, &pv.arena, &pv.state};
            pv.vm.keepStreamsOnFailure();
            CHECK(pv.vm.attach(&smmuio, &pv.cfg, &streams, &lower, nullptr, 32, 1000) == kIOReturnSuccess);
            pv.client.setStatsSlot(slot);
            pv.client.setRenderServer(is_ws_client);
            CHECK(pv.client.open(NativeAdrenoAbiVersion, &pv.vm, &p.execbuf, &p.ring, 32, 40) == kIOReturnSuccess);
            CHECK(pv.client.setScope(qbase, 0x800000, 0x10000) == kIOReturnSuccess);
        };

        ProcVm procWs, procA, procB;
        initProcClient(procWs, 16u, 0u, true,  0ULL);
        initProcClient(procA,  17u, 1u, false, NativeAdrenoQueueRange);
        initProcClient(procB,  18u, 2u, false, 2ULL * NativeAdrenoQueueRange);

        auto allocAndMapIb = [&](NativeAdrenoUserClient &uc) -> uint64_t {
            NativeAdrenoAbiBoAlloc req{4096, 12, 0};
            NativeAdrenoAbiBoAllocReply rep{};
            CHECK(uc.allocBo(&req, &rep) == kIOReturnSuccess);
            NativeAdrenoAbiBoMap mreq{rep.handle, 0x800000, 3u, 0u, 2u, 0u};
            NativeAdrenoAbiBoMapReply mrep{};
            CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);
            return rep.handle;
        };
        const uint64_t ibWs = allocAndMapIb(procWs.client);
        const uint64_t ibA  = allocAndMapIb(procA.client);
        const uint64_t ibB  = allocAndMapIb(procB.client);

        /* Shared 8 KiB IOSurface: mapped RW Non-Cacheable (wb=0, sh=2) in procA,
         * and mapped RO WB-IS coherent (IOMMU_CACHE: wb=1, sh=3, 0 own physical_calls) in procWs & procB! */
        void *task = reinterpret_cast<void *>(0x66);
        const uint64_t sharedPhys = fixture.next_physical;
        NativeAdrenoAbiBoImport impReq{0x36000000ULL, 8192ULL};
        NativeAdrenoAbiBoAllocReply surfA{}, surfWs{}, surfB{}, privB{};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(procA.client.importBo(&impReq, task, &surfA) == kIOReturnSuccess);
        const uint64_t afterSharedPhys = fixture.next_physical;
        NativeAdrenoAbiBoMap mapRwA{surfA.handle, 0x804000, 3u, 0u, 2u, 0u};
        CHECK(procA.client.mapBo(&mapRwA, &mrep) == kIOReturnSuccess);

        fixture.next_physical = sharedPhys;
        CHECK(procWs.client.importBo(&impReq, task, &surfWs) == kIOReturnSuccess);
        const size_t physBeforeRoWs = fixture.physical_calls;
        NativeAdrenoAbiBoMap mapRoWs{surfWs.handle, 0x804000, 1u, 0u, 2u, 0u};
        CHECK(procWs.client.mapBo(&mapRoWs, &mrep) == kIOReturnSuccess);
        CHECK(fixture.physical_calls == physBeforeRoWs); /* RO WB-IS coherent -> 0 physical_calls on map! */

        fixture.next_physical = sharedPhys;
        CHECK(procB.client.importBo(&impReq, task, &surfB) == kIOReturnSuccess);
        fixture.next_physical = afterSharedPhys;
        const size_t physBeforeRoB = fixture.physical_calls;
        NativeAdrenoAbiBoMap mapRoB{surfB.handle, 0x804000, 1u, 0u, 2u, 0u};
        CHECK(procB.client.mapBo(&mapRoB, &mrep) == kIOReturnSuccess);
        CHECK(fixture.physical_calls == physBeforeRoB);

        /* Private 4 KiB RW import in procB for interleaved same-ring ordering test. */
        NativeAdrenoAbiBoImport privReqB{0x36100000ULL, 4096ULL};
        CHECK(procB.client.importBo(&privReqB, task, &privB) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap mapPrivB{privB.handle, 0x808000, 3u, 0u, 2u, 0u};
        CHECK(procB.client.mapBo(&mapPrivB, &mrep) == kIOReturnSuccess);

        auto submitFlex1 = [&](NativeAdrenoUserClient &uc, uint64_t ibH, uint64_t surfH,
                               uint32_t pages, uint32_t accMode, uint64_t tag) -> uint32_t {
            struct {
                NativeAdrenoAbiSubmitManifestFlexHdr hdr;
                NativeAdrenoAbiSubmitBuffer ib;
                NativeAdrenoAbiSubmitAccess acc;
            } wire{};
            wire.hdr.buffer_count = 1;
            wire.hdr.access_count = surfH ? 1u : 0u;
            wire.hdr.manifest_flags = NativeAdrenoManifestFlagHasManifest |
                                      NativeAdrenoManifestFlagComplete |
                                      NativeAdrenoManifestFlagHasCpuTags;
            wire.hdr.manifest_seq = 1;
            wire.ib = {ibH, 0x800000, 64};
            wire.acc = {surfH, 0u, (accMode << 30) | pages, tag};
            const size_t wireBytes = sizeof(wire.hdr) + sizeof(wire.ib) + (surfH ? sizeof(wire.acc) : 0u);
            NativeAdrenoAbiSubmitReply srep{};
            CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, &wire, wireBytes,
                              &srep, sizeof(srep), &ringclock) == kIOReturnSuccess && srep.fence != 0);
            return uint32_t(srep.fence);
        };

        p.execbuf.setDeferSubmitAcquire(true);

        /* 1. Same-VM non-WS submit STILL defers procA's completed RW acquire job to async fencePass! */
        const uint32_t f1 = submitFlex1(procA.client, ibA, surfA.handle, 2u, 3u /* RW */, 0x901ULL);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f1;
        const size_t bytesAfterF1Sub = fixture.physical_bytes;
        const uint32_t f2 = submitFlex1(procA.client, ibA, 0ULL, 0u, 0u, 0ULL);
        CHECK(p.execbuf.outstanding() == 2u); /* f1 deferred on same-VM non-WS submit! */
        CHECK(fixture.physical_bytes == bytesAfterF1Sub);

        /* 2. WindowServer (is_ws == true, procWs.vm != procA.vm) submitting RO WB-IS read MUST
         *    synchronously retire f1 (executing 8192 B dc civac) BEFORE enqueuing f3! */
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f2;
        const size_t bytesBeforeWs = fixture.physical_bytes;
        const uint32_t f3 = submitFlex1(procWs.client, ibWs, surfWs.handle, 2u, 1u /* RO WB-IS */, 0x901ULL);
        CHECK(fixture.physical_bytes == bytesBeforeWs + 8192ULL); /* f1 completion dc civac ran BEFORE WS submit! */
        CHECK(p.execbuf.outstanding() == 1u); /* f1 & f2 retired; only f3 active! */
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f3;
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess && p.execbuf.outstanding() == 0u);

        /* 3. Cross-VM non-WS consumer (procB.vm != procA.vm, is_ws == false) submitting RO WB-IS read
         *    MUST ALSO synchronously retire procA's completed RW write f4 BEFORE enqueuing f5! */
        const uint32_t f4 = submitFlex1(procA.client, ibA, surfA.handle, 2u, 3u /* RW */, 0x901ULL);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f4;
        const size_t bytesBeforeB = fixture.physical_bytes;
        const uint32_t f5 = submitFlex1(procB.client, ibB, surfB.handle, 2u, 1u /* RO WB-IS */, 0x901ULL);
        CHECK(fixture.physical_bytes == bytesBeforeB + 8192ULL); /* f4 completion dc civac ran BEFORE procB submit! */
        CHECK(p.execbuf.outstanding() == 1u);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f5;
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess && p.execbuf.outstanding() == 0u);

        /* 4. Interleaved same-ring ordering: procB RW job f6 followed by procA RW job f7 (both complete);
         *    procB submitting f8 MUST drain BOTH f6 (4096 B) and f7 (8192 B) in strict fence order! */
        const uint32_t f6 = submitFlex1(procB.client, ibB, privB.handle, 1u, 3u /* RW */, 0x902ULL);
        const uint32_t f7 = submitFlex1(procA.client, ibA, surfA.handle, 2u, 3u /* RW */, 0x901ULL);
        CHECK(f7 > f6);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f7;
        const size_t bytesBeforeInterleaved = fixture.physical_bytes;
        const uint32_t f8 = submitFlex1(procB.client, ibB, surfB.handle, 2u, 1u /* RO WB-IS */, 0x901ULL);
        CHECK(fixture.physical_bytes == bytesBeforeInterleaved + 4096ULL + 8192ULL);
        CHECK(p.execbuf.outstanding() == 1u);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f8;
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess && p.execbuf.outstanding() == 0u);

        /* 5. Shared-VM compositor (is_ws == true even when vm == vm_ == &p.vm): STILL drains synchronously! */
        CHECK(p.client.setScope(3ULL * NativeAdrenoQueueRange, 0x800000, 0x8000) == kIOReturnSuccess);
        p.client.setStatsSlot(1u);
        p.client.setRenderServer(false);
        NativeAdrenoUserClient sharedWs;
        sharedWs.setStatsSlot(0u);
        sharedWs.setRenderServer(true);
        CHECK(sharedWs.open(NativeAdrenoAbiVersion, &p.vm, &p.execbuf, &p.ring, 32, 40) == kIOReturnSuccess);
        CHECK(sharedWs.setScope(4ULL * NativeAdrenoQueueRange, 0x808000, 0x8000) == kIOReturnSuccess);
        const uint64_t ibSharedCli = allocAndMapIb(p.client);
        NativeAdrenoAbiBoAlloc wsIbReq{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply wsIbRep{}, sharedSurfCli{};
        CHECK(sharedWs.allocBo(&wsIbReq, &wsIbRep) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap wsIbMap{wsIbRep.handle, 0x808000, 3u, 0u, 2u, 0u};
        CHECK(sharedWs.mapBo(&wsIbMap, &mrep) == kIOReturnSuccess);
        CHECK(p.client.importBo(&impReq, task, &sharedSurfCli) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap shMapCli{sharedSurfCli.handle, 0x804000, 3u, 0u, 2u, 0u};
        CHECK(p.client.mapBo(&shMapCli, &mrep) == kIOReturnSuccess);
        const uint32_t f9 = submitFlex1(p.client, ibSharedCli, sharedSurfCli.handle, 2u, 3u, 0x903ULL);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = f9;
        const size_t bytesBeforeSharedWs = fixture.physical_bytes;
        struct {
            NativeAdrenoAbiSubmitManifestFlexHdr hdr;
            NativeAdrenoAbiSubmitBuffer ib;
        } wsWire{};
        wsWire.hdr.buffer_count = 1;
        wsWire.hdr.manifest_flags = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete | NativeAdrenoManifestFlagHasCpuTags;
        wsWire.hdr.manifest_seq = 1;
        wsWire.ib = {wsIbRep.handle, 0x808000, 64};
        NativeAdrenoAbiSubmitReply wsRep{};
        CHECK(sharedWs.dispatch(NativeAdrenoMethodSubmitManifestFlex, &wsWire, sizeof(wsWire),
                                &wsRep, sizeof(wsRep), &ringclock) == kIOReturnSuccess && wsRep.fence != 0);
        CHECK(fixture.physical_bytes == bytesBeforeSharedWs + 8192ULL);
        CHECK(p.execbuf.outstanding() == 1u);
        fencemem[0] = p.ring.writePointer();
        fencemem[1] = uint32_t(wsRep.fence);
        CHECK(p.execbuf.retireCompleted(false) == kIOReturnSuccess && p.execbuf.outstanding() == 0u);

        p.execbuf.setDeferSubmitAcquire(false);
        CHECK(sharedWs.releaseAll(&ringclock, 1000) == kIOReturnSuccess);
        CHECK(procWs.client.releaseAll(&ringclock, 1000) == kIOReturnSuccess);
        CHECK(procA.client.releaseAll(&ringclock, 1000) == kIOReturnSuccess);
        CHECK(procB.client.releaseAll(&ringclock, 1000) == kIOReturnSuccess);
        CHECK(p.client.releaseAll(&ringclock, 1000) == kIOReturnSuccess);
        CHECK(procWs.vm.detach() == kIOReturnSuccess && procWs.tables.release() == kIOReturnSuccess);
        CHECK(procA.vm.detach() == kIOReturnSuccess && procA.tables.release() == kIOReturnSuccess);
        CHECK(procB.vm.detach() == kIOReturnSuccess && procB.tables.release() == kIOReturnSuccess);
        native_adreno_io_coherent = saved_io;
        native_adreno_owned_coherent = saved_owned;
        native_adreno_import_rw_coherent = saved_imp;
        std::puts("PASS K66-2: Cross-VM & WindowServer WB-IS snoop-race closure under defer_submit_acquire_");
    }
    std::printf("PASS: 1 complete user-client transaction with pre-submit wait, 1 CPU mapping lease block, 1 queue lifecycle block, 3 metadata refusals, 1 dispatched transaction, 6 dispatch size/argument refusals, 6 allocation refusals, 7 map refusals and 1 poisoned-commit retention case, 1 two-client shared-ring block with 8 scope/window refusals, 1 late-client first-scope block over software SMMU/CP peers\n");
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
