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
    unsigned mdpWrites = 0u;
    uint32_t firstWrites[2]{};
    bool autoRefresh = false;
    uint8_t lastCmdDmaBuf[64]{};
    uint32_t lastCmdDmaLen = 0u;
    unsigned cmdDmaWrites = 0u;
    unsigned dsiTrigCount[2]{};
    void hwLatchClearAll() {
        mdp[sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlFlush] = 0u;
        if (kVideoPairGuard) {
            ++mdp[sm8550_dpu9::kIntf1Base + kIntfFrameCount];
            ++mdp[sm8550_dpu9::kIntf2Base + kIntfFrameCount];
        }
    }
};

uint32_t mRdMdss(void *c, uint32_t o) { auto *m = static_cast<MockRegs *>(c); return m->mdss[o]; }
void     mWrMdss(void *c, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->mdss[o] = v; }
uint32_t mRdMdp(void *c, uint32_t o) {
    auto *m = static_cast<MockRegs *>(c);
    if (m->autoRefresh) {
        if (o == sm8550_dpu9::kIntf1Base + kIntfFrameCount ||
            o == sm8550_dpu9::kIntf2Base + kIntfFrameCount) {
            m->mdp[o] = (m->mdp[o] + 1u) & 0x7fffffffu;
        }
        if (o == sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlFlush) m->mdp[o] = 0u;
    }
    if (m->mdp[o] == kUbwcErrClearBit) {
        for (unsigned p = 0; p < sm8550_dpu9::kPipeCount; ++p) {
            const uint32_t base = sm8550_dpu9::ssppBase(p);
            if (o == base + sm8550_dpu9::kSsppUbwcErrorStatus || o == base + kSsppUbwcMetaErr) return 0u;
        }
    }
    return m->mdp[o];
}
void     mWrMdp(void *c, uint32_t o, uint32_t v) {
    auto *m = static_cast<MockRegs *>(c);
    if (m->mdpWrites < 2u) m->firstWrites[m->mdpWrites] = o;
    ++m->mdpWrites;
    m->mdp[o] = v;
}
uint32_t mRdDsi(void *c, unsigned i, uint32_t o) { return static_cast<MockRegs *>(c)->dsi[i][o]; }
void     mWrDsi(void *c, unsigned i, uint32_t o, uint32_t v) {
    auto *m = static_cast<MockRegs *>(c);
    m->dsi[i][o] = v;
    if (o == kDsiTrigDma && v == 1u && i < 2u) {
        ++m->dsiTrigCount[i];
        if (m->autoRefresh) m->dsi[i][kDsiIntrCtrl] |= kDsiIrqCmdDmaDone;
    }
}
uint64_t mNow(void *c) {
    auto *m = static_cast<MockRegs *>(c);
    m->ticks += m->autoRefresh ? 1000000ull : 1ull;
    return m->ticks;
}
uint32_t mHbb(void *c) { return static_cast<MockRegs *>(c)->hbb; }
void     mBar(void *c) { ++static_cast<MockRegs *>(c)->barriers; }
uint64_t mNsToAbs(void *, uint64_t ns) { return ns; }
bool     mWriteCmdDma(void *c, const uint8_t *packets, uint32_t bytes, uint32_t *outPa) {
    auto *m = static_cast<MockRegs *>(c);
    if (!packets || !bytes || (bytes & 3u) || bytes > sizeof(m->lastCmdDmaBuf) || !outPa) return false;
    memcpy(m->lastCmdDmaBuf, packets, bytes);
    m->lastCmdDmaLen = bytes;
    ++m->cmdDmaWrites;
    *outPa = static_cast<uint32_t>(kDpu9DsiCmdDmaPhysBase);
    return true;
}
void     mDelayUs(void *c, uint32_t us) { static_cast<MockRegs *>(c)->ticks += uint64_t(us) * 1000ull; }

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
    mock.mdp[v0 + kSsppSysCache] = 0x00020105u;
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

    gDpu9.io = {&mock, mRdMdss, mWrMdss, mRdMdp, mWrMdp, mRdDsi, mWrDsi, mNow, mHbb, mBar, mNsToAbs, mWriteCmdDma, mDelayUs};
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
    layers[0].surface = {0x900000000ull, 0x900800000ull, 0x901000000ull, 0x10000000u, 6049u, 1u, 0x990000000ull};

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
    // ALL active scanout layers (both companion UBWC layer 0 AND unscaled linear/in-place layer 1)
    // MUST be marked scanoutBusy so Adreno 740 never overwrites top-left LM_0 tiles mid-scanout!
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[0].surface.anchorPa));
    assert(ops->scanoutBusy(ops->context, layers[1].surface.first));

    // Verify LM0 and LM1 blend stages 0..2 (CTL stages 2..4) are opaque (0x0400),
    // while stages 3..10 (CTL stages 5..12, INCLUDING base layer 0 at LM_BLEND3 / CTL stage 5)
    // are premultiplied alpha-over (0x0600) so transparent (0,0,0,0) pixels never render as black blocks.
    for (unsigned lm = 0; lm < 2u; ++lm) {
        const uint32_t lb = sm8550_dpu9::lmBase(lm);
        assert(mock.mdp[lb + kLmBlendBase + 0u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 0u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpOpaque);
        assert(mock.mdp[lb + kLmBlendBase + 2u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpOpaque);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + kLmBlendBase + 10u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor0] != 0u);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor1] != 0u);
    }
    assert(native_dpu9_live_diag[12] == kLmBlendOpPremul && native_dpu9_live_diag[13] == kLmBlendOpPremul);
    // Verify coupled DPU_MIXER_SOURCESPLIT staging (SPLIT_LEFT_RIGHT = 1 in Linux dpu_hw_ctl.c):
    // Under srcSplit, VIG0, VIG1, AND left-only DMA0 MUST all be staged identically in BOTH LM_0 and LM_1!
    assert((mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] & 0xffffu) == 1524u);
    const uint32_t ctl0 = sm8550_dpu9::ctlBase(0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u]);
    assert((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] & kCtlBorderEn) != 0u);
    assert((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] & 0x7u) == 5u);              // VIG0 stage 5 on LM_0 & LM_1
    assert(((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] >> 3) & 0x7u) == 5u);       // VIG1 stage 5 on LM_0 & LM_1
    assert(((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] >> 18) & 0x7u) == 6u);      // left-only DMA0 stage 6 on LM_0 & LM_1
    // Verify DMA0 inherited VIG0 QoS snapshot, zeroed dirty YSTRIDE1/UBWC_STATIC_CTRL,
    // and did NOT inherit VIG0 opModeBase (0x100)!
    const uint32_t d0 = sm8550_dpu9::dmaBase(0u);
    assert(mock.mdp[d0 + kSsppDangerLut] == 0x000fffffu);
    assert(mock.mdp[d0 + kSsppSafeLut] == 0x0000fff0u);
    assert(mock.mdp[d0 + kSsppQosCtrl] == 0x00000003u);
    assert(mock.mdp[d0 + kSsppCreqLut0] == 0x11223344u);
    assert(mock.mdp[d0 + kSsppSysCache] == 0x00020105u);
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
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 2u);
    // Second pollLatched() with pendingFlushMask == 0 MUST NOT wipe shownKeys!
    assert(ops->pollLatched(ops->context, &confirm));
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 2u);
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[1].surface.first));

    // 2. Same-layout fast flip updates addresses without full program.
    layers[0].iova = layers[0].surface.iova = 0x14000000u;
    assert(ops->presentWithBackground(ops->context, layers, 2u, 0xff112233u, true, &hint));
    assert(gDpu9.fastFlips == 1u && gDpu9.fullPrograms == 1u);
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));

    // 3. Scaled NV12 video layer spanning LM0+LM1 seam (x=1524): verify full CSC10 + split QSEED4 + SW_PIX_EXT.
    native_dpu::LayerDesc vid{};
    vid.active = true;
    vid.format = native_dpu::kFmtNv12Video;
    vid.iova = 0x20000000u;
    vid.geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    vid.video = {0u, 1920u * 1088u, 1920u, 1920u, 1920u * 1088u * 3u / 2u, 709u, false, false, 0u};
    vid.surface = {0x910000000ull, 0x910100000ull, 0x910200000ull, 0x20000000u, 768u, 3u, 0x910000000ull};
    // #351: Per-pipe 5120-px SSPP fetch & 5-tap QSEED4 overfetch bounds across 2-LM seam.
    {
        auto rejectExtent = [&](const native_dpu::LayerDesc &bad) {
            assert(!ops->canScanout(ops->context, &bad, 1u));
            assert(!ops->present(ops->context, &bad, 1u, false, nullptr));
        };
        const auto wideNv12 = [&](uint32_t width, uint32_t x) {
            auto v = vid;
            v.geom = {0, 0, width, 2880, x, 0, 1440, 720};
            v.video = {0u, width * 2880u, width, width, width * 4320u, 709u, false, false, 0u};
            v.surface.pages = (v.video.bytes + 4095u) / 4096u;
            return v;
        };
        for (auto w : {3840u, 5120u, 5760u}) {
            for (auto x : {0u, 804u, 1608u}) {
                const auto v = wideNv12(w, x);
                if (w > sm8550_dpu9::kMaxSsppLineWidth && x != 804u) {
                    rejectExtent(v);
                    continue;
                }
                sm8550_dpu9::rm::Plan submit{};
                assert(ops->canScanout(ops->context, &v, 1u));
                assert(validateAndPlan(gDpu9, &v, 1u, PlanMode::Submit, submit));
                assert(submit.count == (x == 804u ? 2u : 1u));
            }
        }
        rejectExtent(wideNv12(5760u, 86u));
        const auto clipped = wideNv12(5760u, 244u);
        auto savedPlan = gDpu9.lastPlan;
        gDpu9.lastPlan = {};
        gDpu9.lastPlan.count = 1;
        auto &leftSlice = gDpu9.lastPlan.items[0];
        leftSlice.ox0 = 244u;
        leftSlice.ox1 = 1524u;
        const auto fetch = qseedHorizontal(leftSlice, clipped);
        assert(fetch.srcW == 5118u && fetch.reqW > sm8550_dpu9::kMaxSsppLineWidth);
        sm8550_dpu9::rm::Plan reused{};
        assert(!validateAndPlan(gDpu9, &clipped, 1u, PlanMode::Reuse, reused));
        gDpu9.lastPlan = savedPlan;
        rejectExtent(clipped);
    }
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
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));

    // 4. SmartDMA v2.5 REC1 (0x160..0x17c) + CTL_LAYER_EXT4 (0x00b8) + sheng_dpu9_release_dma45().
    //    Build a 4-layer frame with 2 scaled fullscreen layers (claims all 4 VIG0..3) and
    //    2 fullscreen overlays (claims DMA0..3), plus test DMA4/5 via 4 fullscreen unscaled layers + release.
    native_dpu::LayerDesc four[4]{};
    // Layer 0: scaled fullscreen (takes VIG0+VIG1)
    four[0].active = true; four[0].format = native_dpu::kFmtBgra8;
    four[0].stride = 1920u * 4u; four[0].iova = 0x10000000u;
    four[0].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    four[0].surface = {0x911000000ull, 0x911400000ull, 0x911700000ull, 0x10000000u, 2025u, 5u, 0x911000000ull};
    // Layer 1: scaled fullscreen (takes VIG2+VIG3)
    four[1].active = true; four[1].format = native_dpu::kFmtBgra8;
    four[1].stride = 1920u * 4u; four[1].iova = 0x11000000u;
    four[1].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    four[1].surface = {0x912000000ull, 0x912400000ull, 0x912700000ull, 0x11000000u, 2025u, 6u, 0x912000000ull};
    // Layer 2: fullscreen unscaled (takes DMA0+DMA1)
    four[2].active = true; four[2].mrEligible = true; four[2].format = native_dpu::kFmtBgra8;
    four[2].stride = 3048u * 4u; four[2].iova = 0x12000000u;
    four[2].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    four[2].surface = {0x913000000ull, 0x913800000ull, 0x914700000ull, 0x12000000u, 6049u, 7u, 0x913000000ull};
    // Layer 3: fullscreen unscaled (takes DMA2+DMA3)
    four[3].active = true; four[3].mrEligible = true; four[3].format = native_dpu::kFmtBgra8;
    four[3].stride = 3048u * 4u; four[3].iova = 0x13000000u;
    four[3].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    four[3].surface = {0x915000000ull, 0x915800000ull, 0x916700000ull, 0x13000000u, 6049u, 8u, 0x915000000ull};
    assert(ops->canScanout(ops->context, four, 4u));
    assert(ops->present(ops->context, four, 4u, false, &hint));
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));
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
        // Under srcSplit == true, DMA4 (stage 7) is coupled in BOTH LM0 (0x00b8) and LM1 (0x00bc)!
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 7u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 7u);
        // Add DMA5 (stage 8, slice 1): under srcSplit == true, BOTH LM0 and LM1 carry (8 << 4) | 7!
        mrPlan.count = 4u;
        mrPlan.pipeMask |= (1u << 9);
        mrPlan.items[3] = {9, 0, 2, 1, 8, sm8550_dpu9::rm::kSolo, 1600, 1900, 0, 100};
        programCtl0Mixers(gDpu9, mrPlan, false, 0u, 0u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == ((8u << 4) | 7u));
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == ((8u << 4) | 7u));
        // Under !srcSplit, slice isolation applies per mixer (LM0 gets slice 0 DMA4=7, LM1 gets slice 1 DMA5=8<<4)!
        gDpu9.srcSplit = false;
        programCtl0Mixers(gDpu9, mrPlan, false, 0u, 0u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 7u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == (8u << 4));
        gDpu9.srcSplit = true;
        programCtl0Mixers(gDpu9, mrPlan, false, 0u, 0u);

        // External DP claims DMA4/5 -> sheng_dpu9_release_dma45 detaches from CTL_0 cleanly.
        gHostDpActive = true;
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        sheng_dpu9_release_dma45();
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 0u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 0u);
        assert((gDpu9.usedPipeMask & ((1u << 8) | (1u << 9))) == 0u);
        assert(gDpu9.dma45Releases == 1u);
        gHostDpActive = false;
        mock.hwLatchClearAll();
        gDpu9.pendingFlushMask = 0u;
    }

    // 5. Zero active layers border fill via presentWithBackground.
    assert(ops->canScanout(ops->context, nullptr, 0u));
    assert(ops->presentWithBackground(ops->context, nullptr, 0u, 0xff445566u, false, &hint));
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlFetchPipeActive] == 0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == kCtlBorderEn);
    assert(mock.mdp[d0 + kSsppMultirectOp] == 0u); // cleaned up by cleanupRemovedPipes!
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));

    // 6. 7-mode refresh rate switching + Dual-DSI FRC CMD DMA + PCC 4.0 + VIG2/3 DP scaler reservation.
    assert(ops->querySurfaceFences == nullptr);
    {
        const uint32_t initHtotal = 752u, initVtotal = 2198u; // 120 Hz boot timing
        for (uint32_t base : {sm8550_dpu9::kIntf1Base, sm8550_dpu9::kIntf2Base}) {
            mock.mdp[base + kIntfHsyncCtl] = (initHtotal << 16) | 0x20u;
            mock.mdp[base + kIntfVsyncPeriod] = initHtotal * initVtotal;
        }
        for (unsigned i = 0u; i < 2u; ++i) {
            mock.dsi[i][kDsiTotal] = ((initVtotal - 1u) << 16) | (initHtotal - 1u);
            mock.dsi[i][kDsiStatus0] = kDsiStatus0VidBusy;
        }
        mock.mdp[sm8550_dpu9::kIntf1Base + kIntfLineCount] = kRefreshFirstLine;
        mock.autoRefresh = true;
        // Sweep across all 7 refresh modes including 60 -> 90 (pre + post FRC) and -> 144 -> 30 -> 48 -> 50 -> 120.
        for (uint32_t targetHz : {60u, 90u, 144u, 30u, 48u, 50u, 120u}) {
            assert(ops->setRefreshRate(ops->context, targetHz) && ops->getRefreshRate(ops->context) == targetHz);
        }
        assert(gDpu9.refreshFrcFail == 0u && gDpu9.refreshFrcOk >= 5u);
        assert(mock.cmdDmaWrites >= 5u && mock.lastCmdDmaLen == 24u);
        assert(mock.dsiTrigCount[0] == mock.cmdDmaWrites && mock.dsiTrigCount[1] == mock.cmdDmaWrites);
        assert(gHostTouchRefreshNotifications == 7u);
        mock.autoRefresh = false;
    }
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
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));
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
    ubwcLayer.iova = ubwcLayer.surface.iova = 0x32000000u;
    assert(ops->present(ops->context, &ubwcLayer, 1u, true, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc0Addr] == 0x32000000u + 98304u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc2Addr] == 0x32000000u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcErrorStatus] == kUbwcErrClearBit);
    assert(mock.mdp[v0 + kSsppUbwcMetaErr] == kUbwcErrClearBit);
    assert(gDpu9.ubwcMetaErrors == 1u && gDpu9.ubwcErrors.totalEvents == 2u);
    assert(native_dpu9_ubwc_diag[5] == 2u);
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));

    // Switching back to linear clears UBWC pipe state.
    assert(ops->present(ops->context, &layers[0], 1u, false, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == 0x87u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 0u);
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] & kMdpOpBwcEn) == 0u);
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));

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
    // Scanout stays protected until the blank CTL_FLUSH latches on hardware!
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    mock.hwLatchClearAll();
    assert(ops->pollLatched(ops->context, &confirm));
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
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, &confirm));

        // Under DPU_MIXER_SOURCESPLIT, left-only (dx=100, dw=800), right-only (dx=1600, dw=800),
        // and 1-px seam sliver (dx=1523, dw=500) YUV overlays stage coupled across BOTH LM0 and LM1!
        safariFs[0].geom = {0, 0, 1280, 720, 100, 120, 800, 450};
        assert(ops->canScanout(ops->context, safariFs, 1u));
        assert(ops->presentWithBackground(ops->context, safariFs, 1u, 0xff000000u, false, &hint));
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] != kCtlBorderEn);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0]);
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, &confirm));
        safariFs[0].geom = {0, 0, 1280, 720, 1600, 120, 800, 450};
        assert(ops->canScanout(ops->context, safariFs, 1u));
        assert(ops->presentWithBackground(ops->context, safariFs, 1u, 0xff000000u, false, &hint));
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] != kCtlBorderEn);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0]);
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, &confirm));
        safariFs[0].geom = {0, 0, 1920, 1080, 1523, 120, 500, 300}; // 1px on LM0, 499px on LM1
        assert(ops->canScanout(ops->context, safariFs, 2u));
        assert(ops->presentWithBackground(ops->context, safariFs, 2u, 0xff000000u, false, &hint));
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0]);
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, &confirm));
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

    // 12. V68 dpu-scanout / dpu-ubwc boot-arg parser: default dpu-ubwc=1 (absent -> 1: WS linear scanout + client UBWC4), opt-in 0 & 2.
    assert(sheng_parse_dpu_ubwc_mode(0u, false, 0u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(0u, true,  2u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(1u, false, 0u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(1u, true,  2u) == 0);
    assert(sheng_parse_dpu_ubwc_mode(2u, false, 0u) == 1); // absent -> 1 (client UBWC4 + WS linear scanout default!)
    assert(sheng_parse_dpu_ubwc_mode(2u, false, 1u) == 1); // absent (regardless of caller buffer init) -> 1
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  0u) == 0); // dpu-ubwc=0 -> 0
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  1u) == 1); // dpu-ubwc=1 -> 1
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  2u) == 2); // dpu-ubwc=2 -> 2
    assert(sheng_parse_dpu_ubwc_mode(2u, true,  9u) == 2); // >= 2 -> clamped to 2

    // 12b. DSPP PCC 4.0 color matrix staging & dual-DSPP (0x54000 / 0x56000) hardware commit + DP VIG2/3 scaler lock.
    {
        assert(ops->start(ops->context, 3048u, 2032u, 120u));
        sm8550_dpu9::Matrix warm = sm8550_dpu9::kUnityMatrix;
        warm.q[0] = sm8550_dpu9::kQ32One;              // R = 1.0
        warm.q[4] = (sm8550_dpu9::kQ32One * 9) / 10;   // G = 0.9
        warm.q[8] = (sm8550_dpu9::kQ32One * 3) / 4;    // B = 0.75
        assert(sheng_dpu9_set_matrix(0u, &warm) == 0);
        sm8550_dpu9::Matrix readback{};
        assert(sheng_dpu9_get_matrix(0u, &readback) == 0);
        assert(readback.q[8] == warm.q[8]);

        native_dpu::LayerDesc desk{};
        desk.active = true;
        desk.mrEligible = true;
        desk.format = native_dpu::kFmtBgra8;
        desk.stride = 3048u * 4u;
        desk.iova = 0x10000000u;
        desk.geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
        desk.surface = {0x950000000ull, 0x950800000ull, 0x951000000ull, 0x10000000u, 6049u, 11u, 0x950000000ull};
        assert(ops->presentWithBackground(ops->context, &desk, 1u, 0xff000000u, false, nullptr));
        const uint32_t ctl0Base = sm8550_dpu9::ctlBase(0u);
        assert((mock.mdp[ctl0Base + sm8550_dpu9::kCtlFlush] & (1u << 29)) != 0u);
        assert(mock.mdp[0x54000u + sm8550_dpu9::kDsppPccOffset] != 0u);
        assert(mock.mdp[0x56000u + sm8550_dpu9::kDsppPccOffset] != 0u);
        assert(native_dpu9_color_diag[5] >= 1u && native_dpu9_pcc_diag[7] == 0u);
        mock.hwLatchClearAll();
        uint64_t pccConfirm = 0u;
        assert(ops->pollLatched(ops->context, &pccConfirm));

        // Reset matrix to unity and verify VIG2/3 DP scaler reservation.
        assert(sheng_dpu9_set_matrix(0u, nullptr) == 0);
        assert(sheng_dpu9_dp_scaler(true));
        assert(!sheng_dpu9_dp_scaler(true));
        assert(ops->canScanout(ops->context, &desk, 1u)); // 1 RGB layer uses VIG0/1 or DMA, not VIG2/3
        assert(sheng_dpu9_dp_scaler(false));
        ops->stop(ops->context);
    }
    __atomic_store_n(&native_dpu9_ubwc_mode, 0, __ATOMIC_RELEASE);
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(!native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_mode() == 0u);
    ops->stop(ops->context);
    __atomic_store_n(&native_dpu9_ubwc_mode, 1, __ATOMIC_RELEASE);
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_mode() == 1u);
    ops->stop(ops->context);
    __atomic_store_n(&native_dpu9_ubwc_mode, 2, __ATOMIC_RELEASE);
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_mode() == 2u);
    ops->stop(ops->context);

    // 13. UniXNU-sheng#335: Owned UBWC companion lifecycle (128-entry capacity), descriptor refcount/prepare balance, alias PA collision, and layout guards.
    {
        struct MockCompDesc {
            uint64_t pa = 0u;
            int refs = 0;
            int prepares = 0;
            bool failPrepare = false;
        };
        gHostCompPaFn = [](void *p) -> uint64_t { return static_cast<MockCompDesc *>(p)->pa; };
        gHostCompRetainFn = [](void *p) { ++static_cast<MockCompDesc *>(p)->refs; };
        gHostCompReleaseFn = [](void *p) {
            auto *d = static_cast<MockCompDesc *>(p);
            assert(d->refs > 0);
            --d->refs;
        };
        gHostCompPrepareFn = [](void *p) -> bool {
            auto *d = static_cast<MockCompDesc *>(p);
            if (d->failPrepare) return false;
            ++d->prepares;
            return true;
        };

        const uint64_t ownerA = 101u, ownerB = 202u;
        const uint64_t anchor = 0xa8000000ull;
        MockCompDesc compA{0xb1000000ull, 0, 0, false};
        MockCompDesc compB{0xb2000000ull, 0, 0, false};
        MockCompDesc compC{0xb3000000ull, 0, 0, false};
        MockCompDesc compAliasA{0xb1000000ull, 0, 0, false}; // distinct descriptor, same PA as compA
        MockCompDesc compZeroPa{0u, 0, 0, false};
        uint32_t outBytes = 0, outOff = 0, outPitch = 0, outFlag = 0;
        void *outComp = nullptr;
        const uint32_t m0 = 0x10000u, m1 = 3072u, m2 = 256u, total = m0 + m1 * 2048u;

        assert(native_adreno_ubwc_companion_state_ready());
        // Zero owner, zero generation, or failed PA query rejected with zero retained ref leak.
        assert(!native_adreno_note_ubwc_companion_pending_owned(0u, anchor, &compA, total, m0, m1, m2, 1u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 0u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compZeroPa, total, m0, m1, m2, 1u));
        assert(!native_adreno_note_ubwc_companion(anchor, &compZeroPa, total, m0, m1, m2));
        assert(compA.refs == 0 && compZeroPa.refs == 0);

        // Store pending (ownerA, anchor, compA, gen=1): retained once, invisible to query/retain/ready/matches.
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 1u));
        assert(compA.refs == 1);
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));
        assert(!native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        assert(!native_dpu_retain_ubwc_companion(anchor, &outComp, &outBytes, &outOff, &outPitch, &outFlag) && !outComp);
        assert(!native_dpu_ubwc_companion_matches(anchor, &compA, true));
        assert(native_dpu_ubwc_companion_matches(anchor, nullptr, false));

        // Cross-owner replace / commit / invalidate rejected; same (ownerA, gen=1) with different compDesc rejected.
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerB, anchor, &compB, total, m0, m1, m2, 1u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compC, total, m0, m1, m2, 1u));
        assert(compB.refs == 0 && compC.refs == 0 && compA.refs == 1);
        assert(!native_adreno_commit_ubwc_companion_owned(ownerB, anchor, &compA, 1u));
        assert(!native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compB, 1u));
        assert(!native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 99u));
        assert(!native_adreno_invalidate_ubwc_companion_owned(ownerB, anchor, &compA, 1u));
        assert(!native_adreno_invalidate_ubwc_companion_owned(ownerA, anchor, &compB, 1u));
        assert(!native_adreno_invalidate_ubwc_companion_owned(ownerA, anchor, &compA, 99u));

        // Matching 4-tuple commit -> now visible to query, retain, ready-hook, and matches.
        assert(native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 1u));
        assert(native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compB.pa, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor + 4096u, compA.pa, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(0u, compA.pa, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, 0u, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total + 4096u, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0 + 4096u, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1 + 256u, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2 + 64u));

        // Distinct descriptor with identical PA on another anchor rejected (true PA-collision test).
        assert(&compAliasA != &compA && compAliasA.pa == compA.pa);
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor + 0x100000ull, &compAliasA, total, m0, m1, m2, 5u));
        assert(!native_adreno_note_ubwc_companion(anchor + 0x100000ull, &compAliasA, total, m0, m1, m2));
        assert(compAliasA.refs == 0);

        // Null out_comp must be rejected without leaking a retain or prepare.
        assert(!native_dpu_retain_ubwc_companion(anchor, nullptr, &outBytes, &outOff, &outPitch, &outFlag));
        assert(compA.refs == 1 && compA.prepares == 0);

        // Failed prepare() must release the temporary caller retain and fail cleanly.
        compA.failPrepare = true;
        assert(!native_dpu_retain_ubwc_companion(anchor, &outComp, &outBytes, &outOff, &outPitch, &outFlag) && !outComp);
        assert(compA.refs == 1 && compA.prepares == 0);
        compA.failPrepare = false;

        assert(native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag) && outBytes == total);
        assert(native_dpu_retain_ubwc_companion(anchor, &outComp, &outBytes, &outOff, &outPitch, &outFlag) && outComp == &compA);
        assert(compA.refs == 2 && compA.prepares == 1);
        gHostCompReleaseFn(outComp); // caller drops its retained reference
        assert(compA.refs == 1);
        assert(native_dpu_ubwc_companion_matches(anchor, &compA, true));

        // Higher-gen same-descriptor layout-changing replacement must be rejected (prevents stale cached layout).
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total + 4096u, m0, m1, m2, 2u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0 + 4096u, m1, m2, 2u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1 + 256u, m2, 2u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2 + 64u, 2u));
        assert(compA.refs == 1 && native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));

        // Same-descriptor higher-gen replacement with identical layout resets ready=false while keeping refcount=1.
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 2u));
        assert(compA.refs == 1 && !native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));
        assert(native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 2u));
        assert(native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));

        // Replace by same owner with distinct descriptor (compB, gen=3): releases compA, retains compB, invisible until commit.
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total, m0, m1, m2, 3u));
        assert(compA.refs == 0 && compB.refs == 1);
        assert(!native_adreno_ubwc_companion_ready(anchor, compA.pa, total, m0, m1, m2));
        assert(!native_adreno_ubwc_companion_ready(anchor, compB.pa, total, m0, m1, m2));
        assert(!native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        assert(!native_adreno_invalidate_ubwc_companion_owned(ownerA, anchor, &compA, 2u));
        assert(!native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 2u));
        assert(native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compB, 3u));
        assert(native_adreno_ubwc_companion_ready(anchor, compB.pa, total, m0, m1, m2));
        assert(native_dpu_retain_ubwc_companion(anchor, &outComp, &outBytes, &outOff, &outPitch, &outFlag) && outComp == &compB);
        gHostCompReleaseFn(outComp);
        assert(compB.refs == 1);

        // Stale pending registration (gen=2 < current gen=3) must NOT overwrite or hide gen=3.
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 2u));
        assert(compA.refs == 0 && compB.refs == 1);
        // Identical tuple with conflicting layout metadata rejected; exact parity stays idempotent & Ready.
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total + 4096u, m0, m1, m2, 3u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total, m0 + 4096u, m1, m2, 3u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total, m0, m1 + 256u, m2, 3u));
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total, m0, m1, m2 + 64u, 3u));
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compB, total, m0, m1, m2, 3u));
        assert(compB.refs == 1 && native_adreno_ubwc_companion_ready(anchor, compB.pa, total, m0, m1, m2));

        // Matching 4-tuple invalidate removes gen=3 and releases compB cleanly.
        assert(native_adreno_invalidate_ubwc_companion_owned(ownerA, anchor, &compB, 3u));
        assert(compB.refs == 0);
        assert(!native_adreno_ubwc_companion_ready(anchor, compB.pa, total, m0, m1, m2));

        // Clear-by-companion removes a truly PENDING owned entry and releases its descriptor.
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 4u));
        assert(compA.refs == 1 && !native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        native_adreno_clear_ubwc_by_companion(&compA);
        assert(compA.refs == 0 && !native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 4u));

        // Legacy clear_ubwc_by_anchor() and legacy note_ubwc_companion() must not remove/overwrite owned entries.
        assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, anchor, &compA, total, m0, m1, m2, 5u));
        assert(!native_adreno_note_ubwc_companion(anchor, &compC, total, m0, m1, m2));
        assert(compC.refs == 0);
        native_adreno_clear_ubwc_by_anchor(anchor);
        assert(native_adreno_commit_ubwc_companion_owned(ownerA, anchor, &compA, 5u));
        assert(native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        native_adreno_clear_ubwc_by_anchor(anchor);
        assert(native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        // Clear-by-companion removes the committed owned entry cleanly.
        native_adreno_clear_ubwc_by_companion(&compA);
        assert(compA.refs == 0 && !native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));

        // Legacy clear_ubwc_by_anchor() removes unowned (ownerId == 0) companion entries, but preserves direct surfaces.
        assert(native_adreno_note_ubwc_companion(anchor, &compC, total, m0, m1, m2));
        assert(compC.refs == 1 && native_adreno_ubwc_companion_ready(anchor, compC.pa, total, m0, m1, m2));
        native_adreno_clear_ubwc_by_anchor(anchor);
        assert(compC.refs == 0 && !native_adreno_ubwc_companion_ready(anchor, compC.pa, total, m0, m1, m2));
        assert(native_adreno_note_ubwc_surface(anchor, total, m0, m1, m2));
        native_adreno_clear_ubwc_by_anchor(anchor);
        assert(native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));
        native_adreno_clear_ubwc_surface(anchor);
        assert(!native_dpu_query_ubwc_surface(anchor, &outBytes, &outOff, &outPitch, &outFlag));

        // Full capacity (128 entries): 129th insert fails cleanly with zero ref leak.
        MockCompDesc capDescs[kUbwcMaxEntries + 1u]{};
        for (unsigned i = 0; i < kUbwcMaxEntries; ++i) {
            capDescs[i].pa = 0xc0000000ull + uint64_t(i) * 0x10000ull;
            assert(native_adreno_note_ubwc_companion_pending_owned(ownerA, 0xd0000000ull + uint64_t(i) * 0x10000ull,
                                                                   &capDescs[i], total, m0, m1, m2, uint64_t(i + 1u)));
            assert(capDescs[i].refs == 1);
        }
        capDescs[kUbwcMaxEntries].pa = 0xcff00000ull;
        assert(!native_adreno_note_ubwc_companion_pending_owned(ownerA, 0xdff00000ull,
                                                                &capDescs[kUbwcMaxEntries], total, m0, m1, m2, 999u));
        assert(capDescs[kUbwcMaxEntries].refs == 0);
        for (unsigned i = 0; i < kUbwcMaxEntries; ++i) {
            assert(native_adreno_invalidate_ubwc_companion_owned(ownerA, 0xd0000000ull + uint64_t(i) * 0x10000ull,
                                                                 &capDescs[i], uint64_t(i + 1u)));
            assert(capDescs[i].refs == 0);
        }
        assert(compA.refs == 0 && compB.refs == 0 && compC.refs == 0 && compAliasA.refs == 0 && compZeroPa.refs == 0);
        gHostCompPaFn = nullptr;
        gHostCompRetainFn = nullptr;
        gHostCompReleaseFn = nullptr;
        gHostCompPrepareFn = nullptr;
    }


    // 14. UniXNU-sheng#351: sheng_dpu9_invalidate_layout() post-wake CSC10/FP16/UBWC/LM0+LM1 reset
    //     & dual-DSI (INTF_1 + INTF_2) split-video latch fence + DMA4/5 videoOwnsRoute guard.
    {
        __atomic_store_n(&native_dpu9_ubwc_mode, 2, __ATOMIC_RELEASE);
        assert(ops->start(ops->context, 3048u, 2032u, 120u));
        assert(ops->present(ops->context, &vid, 1u, false, nullptr));
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, nullptr));
        assert(gDpu9.hasLayout && gDpu9.lmBlendInited && gDpu9.hasAppliedBg && gDpu9.cscPipeMask == 0x3u);
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 3u);
        mock.mdp[v0 + sm8550_dpu9::kSsppFp16Rec0Offset] = 0x10u;
        mock.mdp[v1 + sm8550_dpu9::kSsppFp16Rec0Offset] = 0x10u;
        mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] = kUbwcStaticCtrlRgb40;
        mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] = 256u;
        for (unsigned lm = 0; lm < 2u; ++lm) {
            const uint32_t lb = sm8550_dpu9::lmBase(lm);
            mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset] = 0u;
            mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset] = 0u;
            mock.mdp[lb + sm8550_dpu9::kLmBorderColor0] = 0xdeadbeefu;
        }
        const auto fullBefore = gDpu9.fullPrograms;
        sheng_dpu9_invalidate_layout();
        assert(!gDpu9.hasLayout && !gDpu9.lmBlendInited && !gDpu9.hasAppliedBg &&
               gDpu9.initedPipeMask == 0u && gDpu9.ubwcPipeMask == 0u &&
               gDpu9.cscPipeMask == 0u && gDpu9.cpPipeMask == 0u);
        assert(ops->present(ops->context, &layers[0], 1u, true, nullptr));
        assert(gDpu9.fullPrograms == fullBefore + 1u);
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 0u &&
               mock.mdp[v1 + sm8550_dpu9::kSsppCsc10Offset] == 0u);
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppFp16Rec0Offset] == 0u &&
               mock.mdp[v1 + sm8550_dpu9::kSsppFp16Rec0Offset] == 0u);
        assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == 0u &&
               mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 0u);
        for (unsigned lm = 0; lm < 2u; ++lm) {
            const uint32_t lb = sm8550_dpu9::lmBase(lm);
            assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
            assert(mock.mdp[lb + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
            assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor0] == 0u);
        }
        assert(gDpu9.curLm0B3Op == kLmBlendOpPremul && gDpu9.curLm0B4Op == kLmBlendOpPremul);
        assert(gDpu9.curLm1B3Op == kLmBlendOpPremul && gDpu9.curLm1B4Op == kLmBlendOpPremul);
        assert(native_dpu9_lm1_diag[0] == kLmBlendOpPremul && native_dpu9_lm1_diag[1] == kLmBlendOpPremul);
        mock.hwLatchClearAll();
        assert(ops->pollLatched(ops->context, nullptr));

#if defined(SHENG_DPU_PHYSICAL_DISPLAY) && SHENG_DPU_PHYSICAL_DISPLAY
        for (unsigned i = 0; i < 15u; ++i) __atomic_store_n(&native_dpu9_video_stats[i], 0u, __ATOMIC_RELAXED);
        auto &left = mock.mdp[sm8550_dpu9::kIntf1Base + kIntfFrameCount];
        auto &right = mock.mdp[sm8550_dpu9::kIntf2Base + kIntfFrameCount];
        mock.mdp[sm8550_dpu9::kIntf1Base + kIntfTimingEn] = 1u;
        mock.mdp[sm8550_dpu9::kIntf2Base + kIntfTimingEn] = 1u;
        left = 42u;
        right = 41u;
        assert(ops->start(ops->context, 3048u, 2032u, 120u));
        const unsigned l1Base = native_dpu9_layer_stats[1][1];
        assert(ops->frameCounter(ops->context) == 41u);
        assert(ops->present(ops->context, &vid, 1u, false, nullptr));
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        ++right; // lagging interface catches up to 42, left is still 42 -> VideoFalseMinimum!
        assert(ops->frameCounter(ops->context) == 42u);
        assert(!ops->pollLatched(ops->context, nullptr));
        assert(native_dpu9_video_stats[VideoLeftWait] == 1u);
        assert(native_dpu9_video_stats[VideoFalseMinimum] == 1u);
        assert(!ops->present(ops->context, &layers[0], 1u, false, nullptr) &&
               !ops->blank(ops->context, true));
        assert(native_dpu9_layer_stats[1][1] == l1Base);
        ++left;
        assert(ops->pollLatched(ops->context, nullptr));
        assert(native_dpu9_layer_stats[1][1] == l1Base + 1u);

        // Reverse skew + VideoRightWait + wrap-around + timing engine drop/restore + period buckets
        left = 48u; right = 49u;
        assert(ops->present(ops->context, &vid, 1u, true, nullptr));
        ++left;
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        assert(!ops->pollLatched(ops->context, nullptr));
        assert(native_dpu9_video_stats[VideoRightWait] == 1u);
        ++right;
        assert(ops->pollLatched(ops->context, nullptr));

        left = UINT32_MAX; right = UINT32_MAX;
        assert(ops->present(ops->context, &vid, 1u, false, nullptr));
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        left = 1u; right = 2u; // modular wrap across UINT32_MAX -> positive advance!
        assert(ops->pollLatched(ops->context, nullptr));

        // Video -> RGB exit requires both links to advance, and DP waits on old DMA4/5 route!
        for (bool toBlank : {false, true}) {
            native_dpu::LayerDesc planes4[4] = {vid, layers[0], layers[0], layers[0]};
            for (unsigned i = 1; i < 4u; ++i) {
                planes4[i].iova = 0x10000000u + i * 0x02000000u;
                planes4[i].surface.iova = planes4[i].iova;
                planes4[i].surface.first = 0x900000000ull + i * 0x02000000ull;
                planes4[i].surface.anchorPa = planes4[i].surface.first;
            }
            assert(ops->present(ops->context, planes4, 4u, false, nullptr));
            mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
            ++left; ++right;
            assert(ops->pollLatched(ops->context, nullptr));
            assert(gDpu9.usedPipeMask & kDma45PipeMask);
            if (toBlank) assert(ops->blank(ops->context, true));
            else assert(ops->present(ops->context, &layers[0], 1u, false, nullptr));
            assert(gDpu9.video.pending && (gDpu9.usedPipeMask & kDma45PipeMask));
            assert(!(gDpu9.lastPlan.pipeMask & kDma45PipeMask));
            const auto writesBefore = mock.mdpWrites;
            mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
            ++left;
            assert(!sheng_dpu9_try_release_dma45());
            assert(mock.mdpWrites == writesBefore && !gDpu9.dma45DetachPending);
            ++right;
            assert(sheng_dpu9_try_release_dma45());
            assert(!gDpu9.video.pending && !(gDpu9.usedPipeMask & kDma45PipeMask));
            assert(ops->pollLatched(ops->context, nullptr));
            if (toBlank) assert(ops->blank(ops->context, false));
        }

        // Four-layer latch: desktop + two split NV12 surfaces on all 4 VIGs + cursor!
        native_dpu::LayerDesc fourVid[4] = {layers[0], vid, vid, layers[0]};
        fourVid[0].iova = fourVid[0].surface.iova = 0x10000000u;
        fourVid[2].iova = 0x24000000u;
        fourVid[2].surface = {0x920000000ull, 0x920100000ull, 0x920200000ull, 0x24000000u, 768u, 14u, 0x920000000ull};
        fourVid[2].geom = {0, 0, 1920, 1080, 1200, 80, 768, 432};
        fourVid[3].iova = 0x28000000u;
        fourVid[3].stride = 64u * 4u;
        fourVid[3].surface = {0x930000000ull, 0x930002000ull, 0x930003000ull, 0x28000000u, 4u, 15u, 0x930000000ull};
        fourVid[3].geom = {0, 0, 64, 64, 100, 20, 64, 64};
        const auto fourBefore = native_dpu9_layer_stats[1][4];
        assert(ops->canScanout(ops->context, fourVid, 4u));
        assert(ops->present(ops->context, fourVid, 4u, false, nullptr));
        unsigned vigMask = 0u;
        for (unsigned i = 0; i < gDpu9.lastPlan.count; ++i) {
            const auto &a = gDpu9.lastPlan.items[i];
            if (a.layer == 1u || a.layer == 2u) {
                assert(sm8550_dpu9::rm::isVig(a.pipe));
                vigMask |= (1u << a.pipe);
            }
        }
        assert(vigMask == 0xfu);
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        ++right;
        assert(!ops->pollLatched(ops->context, nullptr) && native_dpu9_layer_stats[1][4] == fourBefore);
        ++left;
        assert(ops->pollLatched(ops->context, nullptr) && native_dpu9_layer_stats[1][4] == fourBefore + 1u);
        std::puts("PASS: #351 dual-DSI split-video latch fence, videoOwnsRoute DMA4/5 guard, & 4-layer dual-NV12 VIG0..3");
#endif
        ops->stop(ops->context);
    }

    std::printf("PASS: ShengDpu9Backend v2 host test (2-LM src_split, 4-layer default, DP-safe 0x0f0f slots, LM0+1 blend, VIG0 QoS, SmartDMA REC1, CTL_LAYER_EXT4, DMA4/5 release, split QSEED4+CSC10, UBWC data+meta, 3-stage busy)\n");
    return 0;
}
