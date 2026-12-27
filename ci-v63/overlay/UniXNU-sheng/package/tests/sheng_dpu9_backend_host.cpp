// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for package/ShengDpu9Backend.cpp (ABI v2 multi-layer) against
// GopFramebuffer NativeDpuBackend.h and UniXNU-sm8550-common Sm8550Dpu9*.h.
#define SHENG_DPU9_HOST_TEST 1
#include "../ShengDpu9Backend.cpp"

static bool gHostDpActive = false;
extern "C" bool sheng_dp_dpu_is_active(void) { return gHostDpActive; }

#include <cassert>
#include <cstdio>
#include <unordered_map>

namespace {

struct MockRegs {
    std::unordered_map<uint32_t, uint32_t> mdss;
    std::unordered_map<uint32_t, uint32_t> mdp;
    std::unordered_map<uint32_t, uint32_t> dsi[2];
    uint64_t ticks = 1000u;
    uint32_t hbb = 15u;
    uint32_t barriers = 0u;
};

uint32_t mRdMdss(void *c, uint32_t o) { auto *m = static_cast<MockRegs *>(c); return m->mdss[o]; }
void     mWrMdss(void *c, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->mdss[o] = v; }
uint32_t mRdMdp(void *c, uint32_t o) { auto *m = static_cast<MockRegs *>(c); return m->mdp[o]; }
void     mWrMdp(void *c, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->mdp[o] = v; }
uint32_t mRdDsi(void *c, unsigned i, uint32_t o) { return static_cast<MockRegs *>(c)->dsi[i][o]; }
void     mWrDsi(void *c, unsigned i, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->dsi[i][o] = v; }
uint64_t mNow(void *c) { return ++static_cast<MockRegs *>(c)->ticks; }
uint32_t mHbb(void *c) { return static_cast<MockRegs *>(c)->hbb; }
void     mBar(void *c) { ++static_cast<MockRegs *>(c)->barriers; }

} // namespace

int main() {
    MockRegs mock;
    // Live bootloader MDSS_UBWC_DEC_HW_VERSION = UBWC 4.3 (0x40030001), FDT overrides HBB to 15.
    mock.mdss[kMdssUbwcDecHwVer] = 0x40030001u;
    mock.mdss[kMdssUbwcStaticReg] = 0u;
    mock.mdss[kMdssUbwcCtrl2Reg] = 0u;
    mock.mdss[kMdssUbwcPredModeReg] = 0u;
    // Live bootloader dual-LM DPU_MIXER_SOURCESPLIT state on VIG0/VIG1 & LM1 + VIG0 QoS snapshot.
    // Deliberately seed UEFI VIG0 with BGRX (0x236ff, ALPHA_ENABLE=0) + extra VIG opMode bit (0x100) + FLIP_LR (1<<13)
    // to prove dpu9Start() enforces ALPHA_ENABLE (0x237ff) for DMA overlays and isolates VIG opModeBase from DMA pipes!
    const uint32_t v0 = sm8550_dpu9::vigBase(0u);
    const uint32_t v1 = sm8550_dpu9::vigBase(1u);
    mock.mdp[v0 + sm8550_dpu9::kSsppSrcFormat] = 0x236ffu;
    mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] = 0x03020001u;
    mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] = 0x80002100u; // PE_OVERRIDE | FLIP_LR | bit8
    mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] = 0x000c0087u; // HBB bits in [20:18] must be masked for linear
    mock.mdp[v0 + kSsppDangerLut] = 0x000fffffu;
    mock.mdp[v0 + kSsppSafeLut] = 0x0000fff0u;
    mock.mdp[v0 + kSsppQosCtrl] = 0x00000003u;
    mock.mdp[v0 + kSsppCreqLut0] = 0x11223344u;
    mock.mdp[v0 + kSsppCreqLut1] = 0x55667788u;
    mock.mdp[v0 + sm8550_dpu9::kSsppCdpCntl] = 0x0000001du;
    mock.mdp[v0 + kSsppClkCtrl] = 0x00000001u;
    mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] = 1524u;
    mock.mdp[sm8550_dpu9::lmBase(1u) + sm8550_dpu9::kLmOpMode] = 1u << 31;
    // Live INTF_1 & INTF_2 timing enabled at REAL SM8550 offset 0x0000 + frame counters (dual-DSI lagging counter).
    static_assert(kIntfTimingEn == 0x0000u, "SM8550 INTF_TIMING_ENGINE_EN must be 0x0000");
    static_assert(kDsiDmaSchedCtrl == 0x0390u, "SM8550 DSI_DMA_SCHEDULE_CTRL must be 0x0390");
    mock.mdp[sm8550_dpu9::kIntf1Base + 0x0000u] = 1u;
    mock.mdp[sm8550_dpu9::kIntf2Base + 0x0000u] = 1u;
    mock.mdp[sm8550_dpu9::kIntf1Base + kIntfFrameCount] = 42u;
    mock.mdp[sm8550_dpu9::kIntf2Base + kIntfFrameCount] = 41u;
    // Pre-dirty DMA0 YSTRIDE1 & UBWC_STATIC_CTRL to verify initPipeFromVig0Qos() zeroes them.
    const uint32_t d0Pre = sm8550_dpu9::dmaBase(0u);
    mock.mdp[d0Pre + sm8550_dpu9::kSsppSrcYstride1] = 0xdeadbeefu;
    mock.mdp[d0Pre + sm8550_dpu9::kSsppUbwcStaticCtrl] = 0x40000000u;

    gDpu9.io = {&mock, mRdMdss, mWrMdss, mRdMdp, mWrMdp, mRdDsi, mWrDsi, mNow, mHbb, mBar};
    const NativeDpuBackendOps *ops = sheng_dpu9_backend_ops();
    assert(nativeDpuBackendOpsValid(ops));
    assert(nativeDpuBackendHasV2(ops));
    assert(nativeDpuBackendDefaultLayers(ops) == 4u);
    assert(nativeDpuBackendSlotMask(ops, true) == native_dpu::kDefaultSlotMaskMultiDpSafe);
    assert(ops->internalSlotMask == 0x0f0fu);
    assert((ops->capabilities & native_dpu::kCapDefaultMultiLayer) != 0u);
    assert((ops->capabilities & native_dpu::kCapUbwcCompanion) != 0u);

    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(gDpu9.topo.mixers == 2u && gDpu9.topo.sliceWidth() == 1524u);
    assert(gDpu9.srcSplit);
    assert(gDpu9.defaultBgraFmt == 0x000237ffu); // ALPHA_ENABLE forced despite UEFI 0x236ff BGRX!
    assert(gDpu9.vig0Qos.fetchCfg == 0x87u);    // HBB bits masked off linear fetchCfg!
    assert(gDpu9.vig0Qos.opModeBase == 0x100u); // FLIP_LR and PE_OVERRIDE masked off!
    assert(native_dpu9_live_diag[14] == 0x236ffu && native_dpu9_live_diag[15] == 0x80002100u);
    assert(gDpu9.ubwc.highestBankBit == 15u);
    assert(native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_ready());
    assert(native_dpu_ubwc_hbb() == 15u);
    // Dual-DSI frameCounter returns lagging INTF until both advance, and 0 if INTF_2 timing is off!
    assert(ops->frameCounter(ops->context) == 41u);
    mock.mdp[sm8550_dpu9::kIntf2Base + kIntfFrameCount] = 42u;
    assert(ops->frameCounter(ops->context) == 42u);
    mock.mdp[sm8550_dpu9::kIntf2Base + 0x0000u] = 0u;
    assert(ops->frameCounter(ops->context) == 0u);
    mock.mdp[sm8550_dpu9::kIntf2Base + 0x0000u] = 1u;
    // Mainline msm_mdss_6x_setup_ubwc(): swizzle=6 | bank_spread=1<<3 | (hbb-13)=2<<4 | macrotile=1<<12
    assert(mock.mdss[kMdssUbwcStaticReg] == (6u | (1u << 3) | (2u << 4) | (1u << 12)));
    assert(mock.mdss[kMdssUbwcCtrl2Reg] == 2u);
    assert(mock.mdss[kMdssUbwcPredModeReg] == 1u);

    // 1. 3-stage preparing -> armed -> shown scanout-busy + dual-LM src_split + LM0/LM1 blend init + QoS copy.
    native_dpu::LayerDesc layers[2]{};
    layers[0].active = true;
    layers[0].mrEligible = true;
    layers[0].format = native_dpu::kFmtBgra8;
    layers[0].stride = 3048u * 4u;
    layers[0].iova = 0x10000000u;
    layers[0].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    layers[0].surface = {0x900000000ull, 0x900800000ull, 0x901000000ull, 0x10000000u, 6048u, 1u, 0x990000000ull};

    layers[1].active = true;
    layers[1].mrEligible = true;
    layers[1].format = native_dpu::kFmtL10r;
    layers[1].stride = 400u * 4u;
    layers[1].iova = 0x12000000u;
    layers[1].geom = {0, 0, 400, 200, 100, 100, 400, 200};
    layers[1].surface = {0x902000000ull, 0x902040000ull, 0x902080000ull, 0x12000000u, 80u, 2u, 0x902000000ull};

    // Reserve preparing before present()
    ops->reserveScanout(ops->context, &layers[0].surface, 1u);
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[0].surface.anchorPa));

    assert(ops->canScanout(ops->context, layers, 2u));
    uint64_t hint = 0u;
    assert(ops->presentWithBackground(ops->context, layers, 2u, 0xff112233u, false, &hint));
    assert(hint > 1000u && gDpu9.fullPrograms == 1u && gDpu9.fastFlips == 0u);
    // Companion UBWC layer 0 (first != anchorPa) MUST be marked scanoutBusy;
    // unscaled linear/in-place layer 1 (first == anchorPa) MUST NOT be marked scanoutBusy (caihong v404)!
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[0].surface.anchorPa));
    assert(!ops->scanoutBusy(ops->context, layers[1].surface.first));

    // Verify LM0 and LM1 blend stages 0..3 (CTL stages 2..5, incl. base layer 0) are explicitly programmed
    // opaque (0x0400, fg=0xff), while overlay stages 4..10 (CTL stages 6..12) are premultiplied alpha-over (0x0600).
    for (unsigned lm = 0; lm < 2u; ++lm) {
        const uint32_t lb = sm8550_dpu9::lmBase(lm);
        assert(mock.mdp[lb + kLmBlendBase + 0u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 0u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpOpaque);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpOpaque);
        assert(mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + kLmBlendBase + 10u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor0] != 0u);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor1] != 0u);
    }
    assert(native_dpu9_live_diag[12] == kLmBlendOpOpaque && native_dpu9_live_diag[13] == kLmBlendOpPremul);
    // Verify src_split: VIG1 OUT_XY.x == 1524 (pair-relative), BOTH LM0 and LM1 carry identical stages + BORDER_EN.
    assert((mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] & 0xffffu) == 1524u);
    const uint32_t ctl0 = sm8550_dpu9::ctlBase(0u);
    assert((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] & kCtlBorderEn) != 0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u]);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt0] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt0 + 4u]);
    // Verify DMA0 inherited VIG0 QoS snapshot, zeroed dirty YSTRIDE1/UBWC_STATIC_CTRL,
    // and did NOT inherit VIG0 opModeBase (0x100)!
    const uint32_t d0 = sm8550_dpu9::dmaBase(0u);
    assert(mock.mdp[d0 + kSsppDangerLut] == 0x000fffffu);
    assert(mock.mdp[d0 + kSsppSafeLut] == 0x0000fff0u);
    assert(mock.mdp[d0 + kSsppQosCtrl] == 0x00000003u);
    assert(mock.mdp[d0 + kSsppCreqLut0] == 0x11223344u);
    assert(mock.mdp[d0 + kSsppClkCtrl] == 0x00000001u);
    assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrcYstride1] == 0u);
    assert(mock.mdp[d0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == 0u);
    assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrcOpMode] == kMdpOpPeOverride);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] == (0x100u | kMdpOpPeOverride));

    // Pending flush prevents early latch; clearing CTL_FLUSH latches and promotes armed -> shown.
    uint64_t confirm = 0u;
    assert(!ops->pollLatched(ops->context, &confirm));
    mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
    assert(ops->pollLatched(ops->context, &confirm));
    assert(confirm > hint && gDpu9.latches == 1u);
    native_dpu::SurfaceKey live[4]{};
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 1u);
    // Second pollLatched() with pendingFlushMask == 0 MUST NOT wipe shownKeys!
    assert(ops->pollLatched(ops->context, &confirm));
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 1u);
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));

    // 2. Same-layout fast flip updates addresses without full program.
    layers[0].iova = 0x14000000u;
    assert(ops->presentWithBackground(ops->context, layers, 2u, 0xff112233u, true, &hint));
    assert(gDpu9.fastFlips == 1u && gDpu9.fullPrograms == 1u);
    mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
    assert(ops->pollLatched(ops->context, &confirm));

    // 3. Scaled NV12 video layer spanning LM0+LM1 seam (x=1524): verify full CSC10 + split QSEED4 + SW_PIX_EXT.
    native_dpu::LayerDesc vid{};
    vid.active = true;
    vid.format = native_dpu::kFmtNv12Video;
    vid.iova = 0x20000000u;
    vid.geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    vid.video = {0u, 1920u * 1088u, 1920u, 1920u, 1920u * 1088u * 3u / 2u, 709u, false, false, 0u};
    vid.surface = {0x910000000ull, 0x910100000ull, 0x910200000ull, 0x20000000u, 768u, 3u, 0x910000000ull};
    assert(ops->canScanout(ops->context, &vid, 1u));
    assert(ops->present(ops->context, &vid, 1u, false, &hint));
    assert(gDpu9.fullPrograms == 2u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 3u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] == kSsppVideoUnpackPat);
    assert(mock.mdp[v0 + kSsppCsc10PreClamp] != 0u);
    assert(mock.mdp[v0 + kSsppCsc10PostClamp] != 0u);
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppQseed4OpMode] & 1u) == 1u);
    assert(mock.mdp[v0 + kQseed4OutSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v1 + kQseed4OutSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v0 + kQseed4PhaseStepX] != 0u && mock.mdp[v0 + kQseed4PhaseStepUVX] == mock.mdp[v0 + kQseed4PhaseStepX] / 2u);
    // Seam overfetch: VIG0 right_ftch > 0 and VIG1 left_ftch > 0 across x=1524.
    assert(((mock.mdp[v0 + kSsppSwPixExtC0Lr] >> 24) & 0xffu) > 0u);
    assert(((mock.mdp[v1 + kSsppSwPixExtC0Lr] >> 8) & 0xffu) > 0u);

    // 4. SmartDMA v2.5 REC1 (0x160..0x17c) + CTL_LAYER_EXT4 (0x00b8) + sheng_dpu9_release_dma45().
    //    Build a 4-layer frame with 2 scaled fullscreen layers (claims all 4 VIG0..3) and
    //    2 fullscreen overlays (claims DMA0..3), plus test DMA4/5 via 4 fullscreen unscaled layers + release.
    native_dpu::LayerDesc four[4]{};
    // Layer 0: scaled fullscreen (takes VIG0+VIG1)
    four[0].active = true; four[0].format = native_dpu::kFmtBgra8;
    four[0].stride = 1920u * 4u; four[0].iova = 0x10000000u;
    four[0].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    // Layer 1: scaled fullscreen (takes VIG2+VIG3)
    four[1].active = true; four[1].format = native_dpu::kFmtBgra8;
    four[1].stride = 1920u * 4u; four[1].iova = 0x11000000u;
    four[1].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    // Layer 2: fullscreen unscaled (takes DMA0+DMA1)
    four[2].active = true; four[2].mrEligible = true; four[2].format = native_dpu::kFmtBgra8;
    four[2].stride = 3048u * 4u; four[2].iova = 0x12000000u;
    four[2].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    // Layer 3: fullscreen unscaled (takes DMA2+DMA3)
    four[3].active = true; four[3].mrEligible = true; four[3].format = native_dpu::kFmtBgra8;
    four[3].stride = 3048u * 4u; four[3].iova = 0x13000000u;
    four[3].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    assert(ops->canScanout(ops->context, four, 4u));
    assert(ops->present(ops->context, four, 4u, false, &hint));
    // Verify CSC10 was cleared on VIG0/VIG1 when switching back to RGB.
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 0u);
    assert(mock.mdp[v1 + sm8550_dpu9::kSsppCsc10Offset] == 0u);

    // Exercise SmartDMA REC1 directly on DMA0 and DMA4 on CTL_LAYER_EXT4 (0x00b8) + sheng_dpu9_release_dma45.
    {
        sm8550_dpu9::rm::Plan mrPlan{};
        mrPlan.count = 3u;
        mrPlan.pipeMask = (1u << 4) | (1u << 8); // DMA0 + DMA4
        mrPlan.mrPipeMask = (1u << 4);
        mrPlan.mrMode[4] = sm8550_dpu9::rm::kTimeMx;
        mrPlan.usesDma45 = true;
        mrPlan.usesMr = true;
        mrPlan.items[0] = {4, 0, 0, 0, 5, sm8550_dpu9::rm::kTimeMx, 0, 400, 0, 100};
        mrPlan.items[1] = {4, 1, 1, 0, 6, sm8550_dpu9::rm::kTimeMx, 0, 300, 200, 300};
        mrPlan.items[2] = {8, 0, 2, 0, 7, sm8550_dpu9::rm::kSolo,   0, 200, 0, 100};
        native_dpu::LayerDesc mrL[3]{};
        mrL[0].active = true; mrL[0].mrEligible = true; mrL[0].format = native_dpu::kFmtBgra8;
        mrL[0].stride = 1600u; mrL[0].iova = 0x21000000u; mrL[0].geom = {0, 0, 400, 100, 0, 0, 400, 100};
        mrL[1].active = true; mrL[1].mrEligible = true; mrL[1].format = native_dpu::kFmtBgra8;
        mrL[1].stride = 1200u; mrL[1].iova = 0x22000000u; mrL[1].geom = {0, 0, 300, 100, 0, 200, 300, 100};
        mrL[2].active = true; mrL[2].mrEligible = true; mrL[2].format = native_dpu::kFmtBgra8;
        mrL[2].stride = 800u;  mrL[2].iova = 0x23000000u; mrL[2].geom = {0, 0, 200, 100, 0, 0, 200, 100};

        programPipeRec0(gDpu9, mrPlan.items[0], mrL[0], true);
        programPipeRec0(gDpu9, mrPlan.items[2], mrL[2], false);
        programPipeRec1(gDpu9, mrPlan.items[1], mrL[1]);
        programCtl0Mixers(gDpu9, mrPlan, false, 0u, 0u);
        gDpu9.usedPipeMask = mrPlan.pipeMask;
        gDpu9.usedMrMask = mrPlan.mrPipeMask;

        assert(mock.mdp[d0 + kSsppRec1OutSize] == ((100u << 16) | 300u));
        assert(mock.mdp[d0 + kSsppRec1OutXy] == ((200u << 16) | 0u));
        assert(mock.mdp[d0 + kSsppRec1SrcSize] == ((100u << 16) | 300u));
        assert(mock.mdp[d0 + kSsppRec1SrcXy] == 0u);
        assert(mock.mdp[d0 + kSsppMultirectOp] == kMultirectTimeMx);
        assert(mock.mdp[d0 + kSsppRec1SrcFormat] == gDpu9.defaultBgraFmt);
        assert(mock.mdp[d0 + kSsppRec1UnpackPat] == gDpu9.defaultBgraPat);
        assert(mock.mdp[d0 + kSsppRec1SrcOpMode] == kMdpOpPeOverride);
        assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrcYstride0] == ((1200u << 16) | 1600u));
        assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrc1Addr] == 0x22000000u);
        // DMA4 staged at CTL_LAYER_EXT4 (0x00b8 / 0x00bc for LM0/LM1 under src_split).
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 7u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 7u);

        // External DP claims DMA4/5 -> sheng_dpu9_release_dma45 detaches from CTL_0 cleanly.
        gHostDpActive = true;
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        sheng_dpu9_release_dma45();
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 0u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 0u);
        assert((gDpu9.usedPipeMask & ((1u << 8) | (1u << 9))) == 0u);
        assert(gDpu9.dma45Releases == 1u);
        gHostDpActive = false;
    }

    // 5. Zero active layers border fill via presentWithBackground.
    assert(ops->canScanout(ops->context, nullptr, 0u));
    assert(ops->presentWithBackground(ops->context, nullptr, 0u, 0xff445566u, false, &hint));
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlFetchPipeActive] == 0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == kCtlBorderEn);
    assert(mock.mdp[d0 + kSsppMultirectOp] == 0u); // cleaned up by cleanupRemovedPipes!

    // 6. Refresh rate, VFP-scheduled DCS, and querySurfaceFences delegation.
    assert(ops->querySurfaceFences == nullptr);
    assert(ops->setRefreshRate(ops->context, 144u) && ops->getRefreshRate(ops->context) == 144u);
    assert(!ops->setRefreshRate(ops->context, 75u));
    const uint8_t dcs[2] = {0x51u, 0xffu};
    assert(ops->scheduleVfpDcs(ops->context, dcs, sizeof(dcs), 0u));
    const uint32_t wantSched = (1u << 28) | (kNt36532eVpw + kNt36532eVbp + 2032u + 1u);
    assert(mock.dsi[0][kDsiDmaSchedCtrl] == wantSched && mock.dsi[1][kDsiDmaSchedCtrl] == wantSched);

    // 7. Mainline UBWC 4.0 fullscreen BGRA scanout (3048x2032) + data/meta error W1C + return to linear.
    native_dpu::LayerDesc ubwcLayer{};
    ubwcLayer.active = true;
    ubwcLayer.mrEligible = false;
    ubwcLayer.format = native_dpu::kFmtBgra8;
    ubwcLayer.stride = 12288u;
    ubwcLayer.iova = 0x30000000u;
    ubwcLayer.geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    ubwcLayer.ubwc = {true, 98304u, 12288u, 192u, 25067520u};
    ubwcLayer.surface = {0x920000000ull, 0x920800000ull, 0x921000000ull, 0x30000000u, 6120u, 4u, 0x920000000ull};
    assert(ops->canScanout(ops->context, &ubwcLayer, 1u));
    assert(ops->present(ops->context, &ubwcLayer, 1u, false, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc0Addr] == 0x30000000u + 98304u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc1Addr] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc2Addr] == 0x30000000u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc3Addr] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride0] == 12288u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 192u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcFormat] == 0x800237ffu);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] == 0x03010002u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == (1u << 30));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == (0x87u | (2u << 18)));
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] & (kMdpOpBwcEn | kMdpOpPeOverride)) == (kMdpOpBwcEn | kMdpOpPeOverride));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcImgSize] == ((2032u << 16) | 3048u));
    assert(mock.mdp[v0 + kSsppSwPixExtC0Req] == ((2032u << 16) | 1524u));
    assert(native_dpu9_ubwc_diag[5] == 1u);

    // Inject UBWC data + meta errors and confirm fast-flip observes and W1C-clears both.
    mock.mdp[v0 + sm8550_dpu9::kSsppUbwcErrorStatus] = 0x1u;
    mock.mdp[v0 + kSsppUbwcMetaErr] = 0x2u;
    ubwcLayer.iova = 0x32000000u;
    assert(ops->present(ops->context, &ubwcLayer, 1u, true, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc0Addr] == 0x32000000u + 98304u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc2Addr] == 0x32000000u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcErrorStatus] == kUbwcErrClearBit);
    assert(mock.mdp[v0 + kSsppUbwcMetaErr] == kUbwcErrClearBit);
    assert(gDpu9.ubwcMetaErrors == 1u && gDpu9.ubwcErrors.totalEvents == 2u);
    assert(native_dpu9_ubwc_diag[5] == 2u);

    // Switching back to linear clears UBWC pipe state.
    assert(ops->present(ops->context, &layers[0], 1u, false, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == 0x87u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 0u);
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] & kMdpOpBwcEn) == 0u);

    // 8. 16-slot DPUQ registry (including slots 8..11!) + 128-entry UBWC table + native_dpu_query_ubwc_surface.
    native_dpu_set_scanout_slot(0u, 0x930000000ull);
    native_dpu_set_scanout_slot(4u, 0x950000000ull);
    native_dpu_set_scanout_slot(11u, 0x970000000ull);
    assert(native_adreno_is_dpu_scanout_surface(0x930000000ull));
    assert(native_adreno_is_dpu_scanout_surface(0x950000000ull));
    assert(native_adreno_is_dpu_scanout_surface(0x970000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x940000000ull));

    assert(native_adreno_note_ubwc_surface(0x930000000ull, 25067520u, 98304u, 12288u, 192u));
    void *compOut = nullptr;
    uint32_t uTotal = 0, uOff = 0, uPitch = 0, uFlag = 0;
    assert(native_dpu_query_ubwc_surface(0x930000000ull, &uTotal, &uOff, &uPitch, &uFlag));
    assert(uTotal == 25067520u && uOff == 98304u && uPitch == 12288u && uFlag == 192u);
    assert(native_dpu_retain_ubwc_companion(0x930000000ull, &compOut, &uTotal, &uOff, &uPitch, &uFlag));
    assert(compOut == nullptr && uTotal == 25067520u && uOff == 98304u && uPitch == 12288u && uFlag == 192u);
    assert(native_dpu_ubwc_companion_matches(0x930000000ull, nullptr, true));
    native_adreno_clear_ubwc_surface(0x930000000ull);
    assert(!native_dpu_query_ubwc_surface(0x930000000ull, nullptr, nullptr, nullptr, nullptr));
    assert(native_dpu_ubwc_companion_matches(0x930000000ull, nullptr, false));

    int dummyComp = 0;
    assert(native_adreno_note_ubwc_companion(0x931000000ull, &dummyComp, 25067520u, 98304u, 12288u, 192u));
    assert(native_dpu_retain_ubwc_companion(0x931000000ull, &compOut, &uTotal, &uOff, &uPitch, &uFlag));
    assert(compOut == &dummyComp);
    assert(native_dpu_ubwc_companion_matches(0x931000000ull, &dummyComp, true));
    assert(!native_dpu_ubwc_companion_matches(0x931000000ull, nullptr, true));
    native_adreno_clear_ubwc_by_companion(&dummyComp);
    assert(native_dpu_ubwc_companion_matches(0x931000000ull, &dummyComp, false));
    native_dpu_set_scanout_slot(0u, 0u);
    native_dpu_set_scanout_slot(4u, 0u);
    native_dpu_set_scanout_slot(11u, 0u);
    assert(!native_adreno_is_dpu_scanout_surface(0x930000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x950000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x970000000ull));

    assert(ops->blank(ops->context, true));
    assert(native_dpu9_live_diag[10] == 0u && native_dpu9_live_diag[11] == 0u); // lastPlan reset on blank!
    assert(ops->frameCounter(ops->context) == 0u);
    assert(!ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->blank(ops->context, false));
    assert(!gDpu9.hasLayout);
    ops->stop(ops->context);
    assert(!gDpu9.started && !native_dpu_ubwc_ready());

    // 9. Verify UBWC 4.0 (0x40000000) maps ctrl2=2 (not 3).
    mock.mdss[kMdssUbwcDecHwVer] = 0x40000000u;
    mock.hbb = 16u;
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(native_dpu_ubwc_ready());
    assert(native_dpu_ubwc_hbb() == 16u);
    assert(mock.mdss[kMdssUbwcStaticReg] == 0x103eu);
    assert(mock.mdss[kMdssUbwcCtrl2Reg] == 2u);
    assert(mock.mdss[kMdssUbwcPredModeReg] == 1u);
    ops->stop(ops->context);


    // 10. Safari Video Player Fullscreen (2652x1492 @ (198, 270)) 4K P010 BT.2020 + 3048x2032 UBWC4 UI overlay + cursor!
    //     Verifies real V63 target workload on 2-LM DPU_MIXER_SOURCESPLIT (3048x2032, sliceW=1524):
    //       - Layer 0: 4K 3840x2160 P010 ('x420', 10-bit BT.2020) scaled to sub-frame 2652x1492 @ (198, 270) on VIG0+VIG1
    //       - Layer 1: 3048x2032 UBWC4 BGRA UI chrome overlay on VIG2+VIG3 / DMA0+DMA1
    //       - Layer 2: 64x64 linear BGRA hardware cursor @ (1500, 900) straddling x=1524 seam on DMA pipes
    {
        mock.mdss[kMdssUbwcDecHwVer] = 0x40030001u;
        mock.hbb = 16u;
        __atomic_store_n(&native_dpu9_ubwc_mode, 2, __ATOMIC_RELEASE);
        assert(ops->start(ops->context, 3048u, 2032u, 120u));
        assert(gDpu9.srcSplit && native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_mode() == 2u);

        native_dpu::LayerDesc safariFs[3]{};
        // L0: 4K P010 video scaled to 2652x1492 @ (198, 270) with black letterbox background 0xff000000
        safariFs[0].active = true;
        safariFs[0].format = native_dpu::kFmtP010Video;
        safariFs[0].iova = 0x10000000u; // slot 0
        safariFs[0].geom = {0, 0, 3840, 2160, 198, 270, 2652, 1492};
        safariFs[0].video = {0u, 7680u * 2160u, 7680u, 7680u, 7680u * 2160u * 3u / 2u, 2020u, true, false, 2u};
        safariFs[0].surface = {0x940000000ull, 0x940800000ull, 0x941700000ull, 0x10000000u, 6075u, 10u, 0x940000000ull};

        // L1: 3048x2032 UBWC4 companion UI controls overlay
        safariFs[1].active = true;
        safariFs[1].format = native_dpu::kFmtBgra8;
        safariFs[1].stride = 12288u;
        safariFs[1].iova = 0x20000000u; // slot 8 (0x0f0f multi-layer slot!)
        safariFs[1].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
        safariFs[1].ubwc = {true, 98304u, 12288u, 192u, 25067520u};
        safariFs[1].surface = {0x950000000ull, 0x950800000ull, 0x951700000ull, 0x20000000u, 6120u, 11u, 0x958000000ull};

        // L2: 64x64 linear BGRA cursor crossing x=1524 seam
        safariFs[2].active = true;
        safariFs[2].mrEligible = true;
        safariFs[2].format = native_dpu::kFmtBgra8;
        safariFs[2].stride = 256u;
        safariFs[2].iova = 0x22000000u; // slot 9
        safariFs[2].geom = {0, 0, 64, 64, 1500, 900, 64, 64};
        safariFs[2].surface = {0x960000000ull, 0x960002000ull, 0x960003000ull, 0x22000000u, 4u, 12u, 0x960000000ull};

        assert(ops->canScanout(ops->context, safariFs, 3u));
        assert(ops->presentWithBackground(ops->context, safariFs, 3u, 0xff000000u, false, &hint));
        // Verify VIG0 covers left sub-frame [198..1524) (outW=1326, outX=198) and VIG1 covers right sub-frame [1524..2850) (outW=1326, outX=1524)!
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppOutXy] == ((270u << 16) | 198u));
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppOutSize] == ((1492u << 16) | 1326u));
        assert(mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] == ((270u << 16) | 1524u));
        assert(mock.mdp[v1 + sm8550_dpu9::kSsppOutSize] == ((1492u << 16) | 1326u));
        // QSEED4 10-bit DX mode (BIT 14 NON_DX == 0 for P010!), YUV mode (BIT 12 == 1), CSC10 enabled.
        assert((mock.mdp[v0 + sm8550_dpu9::kSsppQseed4OpMode] & ((1u << 14) | (1u << 12) | 1u)) == ((1u << 12) | 1u));
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 3u);

        // Test left-only (dx=100, dw=800 <= 1524), right-only (dx=1600, dw=800 >= 1524), and 1-px seam sliver (dx=1523, dw=500) YUV overlays!
        safariFs[0].geom = {0, 0, 1280, 720, 100, 120, 800, 450};
        assert(ops->canScanout(ops->context, safariFs, 2u));
        assert(ops->presentWithBackground(ops->context, safariFs, 2u, 0xff000000u, false, &hint));
        safariFs[0].geom = {0, 0, 1280, 720, 1600, 120, 800, 450};
        assert(ops->canScanout(ops->context, safariFs, 2u));
        assert(ops->presentWithBackground(ops->context, safariFs, 2u, 0xff000000u, false, &hint));
        safariFs[0].geom = {0, 0, 1920, 1080, 1523, 120, 500, 300}; // 1px on LM0 (1523..1524), 499px on LM1!
        assert(ops->canScanout(ops->context, safariFs, 2u));
        assert(ops->presentWithBackground(ops->context, safariFs, 2u, 0xff000000u, false, &hint));
        ops->stop(ops->context);
    }

    // 11. QcomDsiDcsDisplay#16 + K62-4: lock-safe retain/release hooks, clear_ubwc_by_anchor & <5s re-pair, and all 16 DPUQ slots!
    {
        struct MockComp { uint32_t retains = 0, releases = 0; int liveRefs = 1; };
        struct Hooks { int depth = 0; uint32_t locks = 0, unlocks = 0; } hk;
        sheng_dpu9_host_set_ubwc_hooks(
            [](void *c) { auto *h = static_cast<Hooks *>(c); assert(h->depth == 0); ++h->depth; ++h->locks; },
            [](void *c) { auto *h = static_cast<Hooks *>(c); assert(h->depth == 1); --h->depth; ++h->unlocks; },
            [](void *c, void *p) {
                auto *h = static_cast<Hooks *>(c); assert(h->depth == 1);
                auto *m = static_cast<MockComp *>(p); assert(m && m->liveRefs > 0);
                ++m->retains; ++m->liveRefs;
            },
            [](void *c, void *p) {
                auto *h = static_cast<Hooks *>(c); assert(h->depth == 0);
                auto *m = static_cast<MockComp *>(p); assert(m && m->liveRefs > 1);
                ++m->releases; --m->liveRefs;
            },
            &hk);

        for (unsigned sl = 0; sl < 16u; ++sl) {
            const uint64_t pa = 0x980000000ull + uint64_t(sl) * 0x10000ull;
            native_dpu_set_scanout_slot(sl, pa);
            assert(native_adreno_is_dpu_scanout_surface(pa));
        }
        for (unsigned sl = 0; sl < 16u; ++sl) native_dpu_set_scanout_slot(sl, 0u);

        MockComp c1{}, c2{};
        const uint64_t anc = 0x9a0000000ull;
        assert(native_adreno_note_ubwc_companion(anc, &c1, 25067520u, 98304u, 12288u, 192u));
        assert(c1.retains == 1u && c1.releases == 0u && c1.liveRefs == 2);
        assert(!native_adreno_note_ubwc_companion(anc, &c2, 25067520u, 98304u, 12288u, 192u));
        assert(c2.retains == 0u && c2.liveRefs == 1);

        void *outC = nullptr;
        assert(native_dpu_retain_ubwc_companion(anc, &outC, nullptr, nullptr, nullptr, nullptr));
        assert(outC == &c1 && c1.liveRefs == 3);
        // Simulate caller releasing its retained reference after unmap:
        --c1.liveRefs; ++c1.releases;

        native_adreno_clear_ubwc_by_anchor(anc);
        assert(c1.retains == 2u && c1.releases == 2u && c1.liveRefs == 1);
        assert(!native_dpu_ubwc_companion_matches(anc, &c1, true));
        assert(native_dpu_ubwc_companion_matches(anc, nullptr, false));

        // Immediate re-pair with c2 succeeds cleanly!
        assert(native_adreno_note_ubwc_companion(anc, &c2, 25067520u, 98304u, 12288u, 192u));
        assert(c2.retains == 1u && c2.liveRefs == 2);
        native_adreno_clear_ubwc_by_companion(&c2);
        assert(c2.releases == 1u && c2.liveRefs == 1);
        assert(hk.depth == 0 && hk.locks == hk.unlocks);
        sheng_dpu9_host_set_ubwc_hooks(nullptr, nullptr, nullptr, nullptr, nullptr);
    }

    // 12. V62 dpu-scanout / dpu-ubwc boot-arg parser & dpu-ubwc=0 kill-switch verification.
    assert(sheng_parse_dpu_ubwc_mode(0u, false, 1u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(1u, false, 1u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(2u, false, 1u) == 2);
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  0u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  1u) == 2);
    __atomic_store_n(&native_dpu9_ubwc_mode, 0, __ATOMIC_RELEASE);
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(!native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_mode() == 0u);
    ops->stop(ops->context);
    __atomic_store_n(&native_dpu9_ubwc_mode, 2, __ATOMIC_RELEASE);

    std::printf("PASS: ShengDpu9Backend v2 host test (2-LM src_split, 4-layer default, DP-safe 0x0f0f slots, LM0+1 blend, VIG0 QoS, SmartDMA REC1, CTL_LAYER_EXT4, DMA4/5 release, split QSEED4+CSC10, UBWC data+meta, 3-stage busy)\n");
    return 0;
}
