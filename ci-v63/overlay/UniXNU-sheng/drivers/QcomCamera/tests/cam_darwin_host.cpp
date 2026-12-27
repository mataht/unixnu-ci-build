/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/sched_prim.h>

#include "QcomCameraDarwin.h"

struct IOLock {
    int depth;
};

task_t kernel_task = reinterpret_cast<task_t>(1);

static int gLockAllocs = 0;
static int gLockFrees = 0;
static int gSmmuLockCnt = 0;
static int gSmmuUnlockCnt = 0;
static int gWakeups = 0;
static int gDmaAllocs = 0;
static int gDmaFrees = 0;
static int gMapFrees = 0;

static void (*gIrqHandlers[1024])(void *);
static void *gIrqCtx[1024];
static int gIrqAttachedCnt = 0;

struct FakeRegion {
    uint64_t pa;
    size_t   sz;
    uint8_t *buf;
};

static FakeRegion gRegions[16];
static int gRegionCnt = 0;

static uint8_t *findOrAllocRegion(uint64_t pa, size_t sz)
{
    for (int i = 0; i < gRegionCnt; i++) {
        if (gRegions[i].pa == pa && gRegions[i].sz == sz) return gRegions[i].buf;
    }
    assert(gRegionCnt < 16);
    uint8_t *buf = static_cast<uint8_t *>(calloc(1, sz));
    assert(buf != nullptr);
    gRegions[gRegionCnt++] = { pa, sz, buf };
    return buf;
}

static uint32_t *regWord(uint64_t pa, uint32_t off)
{
    for (int i = 0; i < gRegionCnt; i++) {
        if (gRegions[i].pa == pa && off + 4u <= gRegions[i].sz) {
            return reinterpret_cast<uint32_t *>(gRegions[i].buf + off);
        }
    }
    return nullptr;
}

static void putLe16(uint8_t *p, uint16_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
static void putLe32(uint8_t *p, uint32_t v) { putLe16(p, static_cast<uint16_t>(v)); putLe16(p + 2, static_cast<uint16_t>(v >> 16)); }

static void initHardwareMocks()
{
    uint8_t *db = findOrAllocRegion(SM8550_CAM_PA_CMD_DB, SM8550_CAM_SZ_CMD_DB);
    putLe32(db + 4u, 0x0C0330DBu);
    const char *names[] = {
        "xo.lvl", "mxc.lvl", "mmcx.lvl",
        "bobb2", "smpg4", "smpg6", "ldoe1", "ldoe3",
        "ldob4", "ldom2", "ldom4", "ldom5", "ldom1", "ldom3",
        "CN0", "MM0", "MM1",
    };
    const uint32_t n = static_cast<uint32_t>(sizeof(names) / sizeof(names[0]));
    putLe16(db + 8u, 1u);
    putLe16(db + 10u, 0u);
    putLe16(db + 12u, 0x400u);
    putLe16(db + 14u, static_cast<uint16_t>(n));
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *ent = db + 144u + 24u * i;
        memcpy(ent, names[i], strlen(names[i]));
        putLe32(ent + 16u, 0x30000u + 0x100u * i);
        if (i < 3u) {
            putLe16(ent + 20u, 6u);
            putLe16(ent + 22u, static_cast<uint16_t>(8u * i));
            uint8_t *d = db + 144u + 0x400u + 8u * i;
            putLe16(d + 0u, 0x40u);
            putLe16(d + 2u, 0x80u);
            putLe16(d + 4u, 256u);
        }
    }

    findOrAllocRegion(SM8550_CAM_PA_APPS_RSC, SM8550_CAM_SZ_APPS_RSC);
    *regWord(SM8550_CAM_PA_APPS_RSC, 0x0000u) = 0x00030000u;
    *regWord(SM8550_CAM_PA_APPS_RSC, 0x0D00u + 672u * 2u + 0x28u) = 1u; /* TCS 2 idle */
    *regWord(SM8550_CAM_PA_APPS_RSC, 0x0D00u + 672u * 2u + 0x40u) = (1u << 16); /* CMD_STATUS_COMPL */

    findOrAllocRegion(SM8550_CAM_PA_GCC, SM8550_CAM_SZ_GCC);
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_AHB_CBCR) = 1u;
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_NRT_AHB_CBCR) = 1u;
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_RT_AHB_CBCR) = 1u;
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_HF_AXI_CBCR) = 1u;
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_SF_AXI_CBCR) = 1u;
    *regWord(SM8550_CAM_PA_GCC, SM8550_GCC_CAM_XO_CBCR) = 1u;

    findOrAllocRegion(SM8550_CAM_PA_TLMM, SM8550_CAM_SZ_TLMM);
    *regWord(SM8550_CAM_PA_TLMM, SHENG_CAM_GPIO_MCLK4 * 0x1000u) = (1u << 11);
    *regWord(SM8550_CAM_PA_TLMM, SHENG_CAM_GPIO_CCI1_1_SDA * 0x1000u) = (1u << 11);
    *regWord(SM8550_CAM_PA_TLMM, SHENG_CAM_GPIO_CCI1_1_SCL * 0x1000u) = (1u << 11);

    findOrAllocRegion(SM8550_CAM_PA_CAMCC, SM8550_CAM_SZ_CAMCC);
    *regWord(SM8550_CAM_PA_CAMCC, CAMCC_TITAN_TOP_GDSCR + 4u) = (1u << 16);
    *regWord(SM8550_CAM_PA_CAMCC, CAMCC_PLL0_BASE + CAMCC_PLL_MODE) = (1u << 31) | 5u;
    *regWord(SM8550_CAM_PA_CAMCC, CAMCC_PLL2_BASE + CAMCC_PLL_MODE) = (1u << 31) | 7u;
    const uint32_t cbcrs[] = {
        CAMCC_CORE_AHB_CBCR, CAMCC_GDSC_CLK_CBCR, CAMCC_SLEEP_CLK_CBCR,
        CAMCC_CPAS_AHB_CBCR, CAMCC_CPAS_FAST_AHB_CBCR,
        CAMCC_CAMNOC_AXI_CBCR, CAMCC_CAMNOC_DCD_XO_CBCR, CAMCC_CAMNOC_XO_CBCR,
        CAMCC_CCI0_CBCR, CAMCC_CCI1_CBCR, CAMCC_MCLK2_CBCR, CAMCC_MCLK4_CBCR,
        CAMCC_CSID_CBCR, CAMCC_CSID_CSIPHY_RX_CBCR,
        CAMCC_IFE_LITE_CBCR, CAMCC_CPAS_IFE_LITE_CBCR,
        CAMCC_IFE_LITE_CSID_CBCR, CAMCC_IFE_LITE_CPHY_RX_CBCR, CAMCC_IFE_LITE_AHB_CBCR,
        CAMCC_CSI3PHYTIMER_CBCR, CAMCC_CSIPHY3_CBCR,
        CAMCC_CSI4PHYTIMER_CBCR, CAMCC_CSIPHY4_CBCR,
    };
    for (uint32_t off : cbcrs) *regWord(SM8550_CAM_PA_CAMCC, off) = 1u;

    const uint64_t cciPas[2] = { SM8550_CAM_PA_CCI0, SM8550_CAM_PA_CCI1 };
    for (uint64_t pa : cciPas) {
        findOrAllocRegion(pa, SM8550_CAM_SZ_CCI);
        *regWord(pa, CCI2_HW_VERSION) = 0x01020000u;
        *regWord(pa, CCI2_IRQ_STATUS_0) = CCI2_IRQ_RST_DONE_ACK |
            CCI2_IRQ_M0_HALT_ACK | CCI2_IRQ_M1_HALT_ACK |
            CCI2_IRQ_M0_Q0_REPORT | CCI2_IRQ_M1_Q0_REPORT |
            CCI2_IRQ_M0_RD_DONE | CCI2_IRQ_M1_RD_DONE;
    }
    const uint64_t csidPas[2] = { SM8550_CAM_PA_CSID_LITE0, SM8550_CAM_PA_CSID_LITE1 };
    for (uint64_t pa : csidPas) {
        findOrAllocRegion(pa, SM8550_CAM_SZ_CSID_LITE);
        *regWord(pa, CSID780_HW_VERSION) = 0x07080000u;
        *regWord(pa, CSID780_TOP_IRQ_STATUS) = CSID780_TOP_IRQ_RESET_DONE;
    }
    findOrAllocRegion(SM8550_CAM_PA_APPS_SMMU, SM8550_CAM_SZ_APPS_SMMU);
    /* Realistic live SM8550 APPS_SMMU state (translation enabled, shared bypass bank 69 ready) */
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x000u) = 0x002F0406u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x020u) = 0x4C017E69u; /* num_smr=105 */
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x024u) = 0x60000046u; /* 4K pages, num_page=128, num_cb=70 */
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x028u) = 0x00005111u; /* IAS=OAS=UBS=36-bit, VA64=1 */
    for (uint32_t i = 0u; i < 105u; i++) {
        *regWord(SM8550_CAM_PA_APPS_SMMU, 0x0C00u + 4u * i) = 0x00020000u;
    }
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x0800u + 4u * 103u) = 0x80001401u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x0C00u + 4u * 103u) = 69u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x0800u + 4u * 104u) = 0x80000060u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x0C00u + 4u * 104u) = 69u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x1000u + 4u * 69u)  = 0x00010000u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x1800u + 4u * 69u)  = 1u;
    *regWord(SM8550_CAM_PA_APPS_SMMU, 0x80000u + 69u * 0x1000u) = 0u;
}

class FakeMap : public IOMemoryMap {
public:
    explicit FakeMap(void *p) : p_(p) {}
    uint64_t getVirtualAddress() const override { return reinterpret_cast<uint64_t>(p_); }
    void release() override { gMapFrees++; delete this; }
private:
    void *p_;
};

class FakeDevMem : public IODeviceMemory {
public:
    FakeDevMem(uint64_t pa, size_t sz) : pa_(pa), sz_(sz) {}
    IOMemoryMap *map(IOOptionBits) override {
        return new FakeMap(findOrAllocRegion(pa_, sz_));
    }
    void release() override { delete this; }
private:
    uint64_t pa_;
    size_t   sz_;
};

IODeviceMemory *IODeviceMemory::withRange(uint64_t address, size_t length)
{
    return new FakeDevMem(address, length);
}

class FakeBufDesc : public IOBufferMemoryDescriptor {
public:
    FakeBufDesc(size_t bytes, uint64_t pa) : bytes_(bytes), pa_(pa) {
        int rc = posix_memalign(&buf_, 16384u, bytes_);
        assert(rc == 0 && buf_ != nullptr);
        memset(buf_, 0, bytes_);
        gDmaAllocs++;
    }
    ~FakeBufDesc() override {
        free(buf_);
        gDmaFrees++;
    }
    IOReturn prepare() override { return kIOReturnSuccess; }
    void complete() override {}
    addr64_t getPhysicalSegment(IOByteCount, IOByteCount *length, IOOptionBits) override {
        if (length) *length = bytes_;
        return pa_;
    }
    IOMemoryMap *createMappingInTask(task_t, uint64_t, IOOptionBits) override {
        return new FakeMap(buf_);
    }
    void release() override { delete this; }
private:
    size_t   bytes_;
    uint64_t pa_;
    void    *buf_ = nullptr;
};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits, size_t capacity, uint64_t physicalMask)
{
    /* Verify caller requested 40-bit 256B-aligned mask */
    assert(physicalMask == 0x000000FFFFFFFF00ull);
    assert((capacity & 16383u) == 0u);
    static uint64_t nextPa = 0x0000000240000000ull; /* > 4 GiB, <= 1 TiB */
    const uint64_t pa = nextPa;
    nextPa += 0x02000000ull;
    return new FakeBufDesc(capacity, pa);
}

void IODelay(uint32_t) {}
void IOSleep(uint32_t) {}
void *IOMallocData(size_t sz) { return calloc(1, sz); }
void IOFreeData(void *p, size_t) { free(p); }
IOLock *IOLockAlloc(void) { gLockAllocs++; return new IOLock{0}; }
void IOLockFree(IOLock *lk) { gLockFrees++; delete lk; }
void IOLockLock(IOLock *lk) { lk->depth++; }
void IOLockUnlock(IOLock *lk) { assert(lk->depth > 0); lk->depth--; }
static int gWaitCalls = 0;
void thread_wakeup(event_t) { gWakeups++; }
wait_result_t assert_wait_timeout(event_t, wait_interrupt_t, uint32_t, uint32_t) { gWaitCalls++; return 0; }
kern_return_t thread_wakeup_thread(event_t, thread_t) { return 0; }
wait_result_t thread_block(thread_continue_t) { return 0; }
thread_t current_thread(void) { return reinterpret_cast<thread_t>(1); }

extern "C" bool sm8550_apps_smmu_lock(void) { gSmmuLockCnt++; return true; }
extern "C" void sm8550_apps_smmu_unlock(void) { gSmmuUnlockCnt++; }
extern "C" int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *ctx,
                                 uint32_t *out_intid, uint64_t *out_flags)
{
    assert(edge && intid >= 32u && intid < 1024u && handler != nullptr);
    gIrqHandlers[intid] = handler;
    gIrqCtx[intid] = ctx;
    if (out_intid) *out_intid = intid;
    if (out_flags) *out_flags = 0u;
    gIrqAttachedCnt++;
    return 0;
}

int main()
{
    initHardwareMocks();

    assert(qcom_camera_probe() == 0);
    assert(native_camera_stats[0] == 2);
    assert(gIrqAttachedCnt == 2);
    const uint32_t intid0 = 32u + SM8550_CAM_SPI_CSID_LITE0;
    const uint32_t intid1 = 32u + SM8550_CAM_SPI_CSID_LITE1;
    assert(intid0 == 637u && intid1 == 408u);
    assert(gIrqHandlers[intid0] != nullptr);
    assert(gIrqHandlers[intid1] != nullptr);

    QcomCameraInfo info{};
    qcom_camera_get_info(&info);
    assert(info.powered_up == 1u && info.sensors_awake == 0u);
    assert(info.cci0_ver == 0x01020000u && info.cci1_ver == 0x01020000u);

    /* Start rear camera (idx=0) */
    const int preStartLocks = gSmmuLockCnt;
    assert(preStartLocks == gSmmuUnlockCnt && preStartLocks > 0);
    assert(*regWord(SM8550_CAM_PA_APPS_RSC, 0x0D00u) == 0u); /* RSC_DRV_IRQ_ENABLE untouched */
    assert(qcom_camera_start(0u) == 0);
    assert(gSmmuLockCnt == preStartLocks + 2 && gSmmuUnlockCnt == preStartLocks + 2);
    assert(*regWord(SM8550_CAM_PA_APPS_SMMU, 0x0800u + 4u * 102u) == 0x80000800u);
    assert(*regWord(SM8550_CAM_PA_APPS_SMMU, 0x0800u + 4u * 101u) == 0x80000820u);
    assert(*regWord(SM8550_CAM_PA_APPS_SMMU, 0x0800u + 4u * 9u) == 0u);
    qcom_camera_get_info(&info);
    assert(info.rear_streaming == 1u && info.sensors_awake == 1u && info.smmu_cb == 69u);

    /* Copy before frame arrives fails with -2 */
    uint8_t nv12[64u * 48u * 3u / 2u]{};
    assert(qcom_camera_copy_nv12(0u, nv12, 64u, 48u) == -2);

    /* Fire hardware CSID_LITE0 frame-done IRQ */
    *regWord(SM8550_CAM_PA_CSID_LITE0, CSID780_BUF_DONE_IRQ_STATUS) = CSID780_LITE_BUF_DONE_RDI(0u);
    gIrqHandlers[intid0](gIrqCtx[intid0]);
    assert(gWakeups == 1);
    qcom_camera_get_info(&info);
    assert(info.rear_frames == 1u && info.rear_isr_count == 1u);

    /* Copy NV12 succeeds (all-zero buffer -> black level -> Y=16, U=128, V=128) */
    assert(qcom_camera_copy_nv12(0u, nv12, 64u, 48u) == 0);
    assert(nv12[0] == 16u && nv12[64u * 48u] == 128u && nv12[64u * 48u + 1u] == 128u);

    /* Direct YUY2 copy & grab_yuy2 sequence tracking */
    uint8_t yuy2[64u * 48u * 2u]{};
    uint32_t lastSeq = 0u;
    assert(qcom_camera_copy_yuy2(0u, yuy2, 64u, 48u) == 0);
    assert(yuy2[0] == 16u && yuy2[1] == 128u && yuy2[2] == 16u && yuy2[3] == 128u);
    assert(qcom_camera_grab_yuy2(0u, yuy2, 64u, 48u, &lastSeq, 50u) == 1);
    assert(lastSeq == 1u && gWaitCalls == 0);
    assert(qcom_camera_grab_yuy2(0u, yuy2, 64u, 48u, &lastSeq, 50u) == 0);
    assert(lastSeq == 1u && gWaitCalls == 1);

    /* Exposure / gain / stop / switch to front */
    assert(qcom_camera_set_exposure(0u, 1024u) == 0);
    assert(qcom_camera_set_gain(0u, 0x0080u) == 0);
    qcom_camera_stop(0u);

    assert(qcom_camera_start(1u) == 0);
    *regWord(SM8550_CAM_PA_CSID_LITE1, CSID780_BUF_DONE_IRQ_STATUS) = CSID780_LITE_BUF_DONE_RDI(0u);
    gIrqHandlers[intid1](gIrqCtx[intid1]);
    assert(gWakeups == 2);
    qcom_camera_get_info(&info);
    assert(info.front_frames == 1u && info.front_isr_count == 1u);

    qcom_camera_idle();
    qcom_camera_shutdown();
    assert(native_camera_stats[0] == 0);
    assert(gLockAllocs == gLockFrees);
    assert(gDmaAllocs == 2 && gDmaFrees == 2);

    for (int i = 0; i < gRegionCnt; i++) free(gRegions[i].buf);
    printf("PASS cam_darwin_host\n");
    return 0;
}
