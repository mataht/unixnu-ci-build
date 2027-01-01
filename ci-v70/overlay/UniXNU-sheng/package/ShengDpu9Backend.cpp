// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 DPU 9.0 Multi-Layer Display Backend for Xiaomi Pad 6S Pro (sheng, NT36532E 3048x2032).
//
// Registers with GopFramebuffer's NativeDpuBackend.h (ABI v2) interface and uses the shared
// SM8550 DPU 9.0 kit (Sm8550Dpu9Catalog/Planes/Color/Sync.h), aligned with
// breezeczz/UniXNU-caihong and QcomDpu9FuxiScanout to provide:
//   - 2-LM dual-DSI (3048x2032, 1524 px/LM, DPU_MIXER_SOURCESPLIT detection, splash 0xb8000000)
//   - Default-on 4-layer composition (VIG0..3 + DMA0..5) with SmartDMA v2.5 Multi-Rect
//   - DP-safe SMMU slot mask (0x0f0f: slots 0..3 & 8..11; preserves DP slots 4..7 and WB slot 12)
//   - Dynamic DMA4/DMA5 release hook (sheng_dpu9_release_dma45) for external DP CTL_1 hotplug
//   - LM0+LM1 blend stages 0..2 opaque (0x400, CTL stages 2..4) and
//     stages 3..10 premultiplied alpha-over (0x600, CTL stages 5..12 incl. base layer 0) + CTL_BORDER_EN + LM_BORDER_COLOR
//     (matching PadDpuBringup.h:42-47; sheng UEFI leaves LM_BLEND3 uninitialized at 0x0)
//   - VIG0 QoS/LUT/CDP/CLK snapshot copied to newly enabled VIG1..3 and DMA0..5 pipes
//   - Full multi-LM split QSEED4 v3.2 scaling (pixel-center InitPhase + SW_PIX_EXT overfetch across x=1524)
//   - Full NV12/P010 CSC10 (coeff + pre/post clamp + pre/post bias), 10-bit l10r, FP16 RGhA (+0x200)
//   - Mainline UBWC 4.0/4.3 (MDSS_UBWC_STATIC/CTRL_2/PRED_MODE, data+meta error clearing, 128-entry registry)
//   - 3-stage preparing -> armed -> shown scanout-busy handoff + INTF_1 frameCounter latch gate
//   - Same-layout FetchLayout fast-flip (address + CTL_FLUSH only)
//   - VFP-scheduled DSI DCS (DSI_DMA_SCHEDULE_CTRL @ DSI + 0x100)
//
// All MMIO mappings align down to PAGE_SIZE so this driver works identically on
// 16 KiB CPU + 4 KiB GPU hybrid kernels and 4 KiB CPU kernels.

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "NativeDpuBackend.h"
#include "dpu/Sm8550Dpu9Catalog.h"
#include "dpu/Sm8550Dpu9Planes.h"
#include "dpu/Sm8550Dpu9Color.h"
#include "dpu/Sm8550Dpu9Sync.h"

extern "C" {
// Rows are successful presents and pollLatched confirmations. Column 0 is a
// background-only present. These counters persist across standby and restart.
uint32_t native_dpu9_layer_stats[2][native_dpu::kMaxLayers + 1u];
uint32_t native_dpu9_video_stats[15];
uint32_t native_dpu9_refresh_diag[11];
// [0]=set_matrix, [1]=set_swap_matrix, [2]=last_loc, [3]=last_func, [4]=last_flags,
// [5]=pcc_applies, [6]=row0_gain_x10000, [7]=row2_gain_x10000
volatile uint32_t native_dpu9_color_diag[8];
// [0..6]=DSPP/CTL register snapshot, [7]=recompose error (0=ok, 1=no device, 2=invalid)
volatile uint32_t native_dpu9_pcc_diag[8];
volatile int32_t native_dpu9_pcc_gamma = 1;
volatile int32_t native_dpu9_pcc_mask = 3;
bool sheng_dp_dpu_is_active(void) NATIVE_DPU_WEAK_IMPORT;
void native_adreno_scanout_released(void) NATIVE_DPU_WEAK_IMPORT;
#if defined(SHENG_DPU9_HOST_TEST)
static unsigned gHostTouchRefreshNotifications = 0u;
static void sheng_touch_refresh_changed(void) { ++gHostTouchRefreshNotifications; }
#else
void sheng_touch_refresh_changed(void) NATIVE_DPU_WEAK_IMPORT;
#endif
extern volatile int32_t native_dpu9_ubwc_mode;
}

#ifndef SHENG_DPU9_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSharedPtr.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#endif

namespace {

constexpr uint32_t kShengPanelWidth  = 3048u;
constexpr uint32_t kShengPanelHeight = 2032u;
constexpr uint8_t  kShengPanelMixers = 2u;
constexpr uint32_t kShengDefaultHz   = 120u;
// SM8550 DSI 6G v2.7 DSI_DMA_SCHEDULE_CTRL (QcomDsiCmdDma.h: 0x38c + 4).
constexpr uint32_t kDsiDmaSchedCtrl  = 0x0390u;

// NT36532E video-mode vertical timing constants (vertical sync + back porch).
constexpr uint32_t kNt36532eVpw = 2u;
constexpr uint32_t kNt36532eVbp = 14u;

// SM8550 DPU 9.0 / MDSS UBWC 4.0 register offsets & bitfields (aligned with
// ianchb/sm8550-mainline: drivers/gpu/drm/msm/registers/display/mdss.xml,
// drivers/gpu/drm/msm/msm_mdss.c, drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp.c).
constexpr uint32_t kMdssUbwcDecHwVer     = 0x0058u;
constexpr uint32_t kMdssUbwcStaticReg    = 0x0144u;
constexpr uint32_t kMdssUbwcCtrl2Reg     = 0x0150u;
constexpr uint32_t kMdssUbwcPredModeReg  = 0x0154u;

constexpr uint32_t kSsppConstColor       = 0x003cu;
constexpr uint32_t kSsppExclRec          = 0x0040u;
constexpr uint32_t kSsppDangerLut        = 0x0060u;
constexpr uint32_t kSsppSafeLut          = 0x0064u;
constexpr uint32_t kSsppQosCtrl          = 0x006cu;
constexpr uint32_t kSsppCreqLut0         = 0x0074u;
constexpr uint32_t kSsppCreqLut1         = 0x0078u;
constexpr uint32_t kSsppUbwcStatsCtrl    = 0x007cu;
constexpr uint32_t kSsppSysCache         = 0x00b4u;
constexpr uint32_t kSsppSwPixExtC0Lr     = 0x0100u;
constexpr uint32_t kSsppSwPixExtC0Tb     = 0x0104u;
constexpr uint32_t kSsppSwPixExtC0Req    = 0x0108u;
constexpr uint32_t kSsppSwPixExtC1Lr     = 0x0110u;
constexpr uint32_t kSsppSwPixExtC1Tb     = 0x0114u;
constexpr uint32_t kSsppSwPixExtC1Req    = 0x0118u;
constexpr uint32_t kSsppSwPixExtC3Lr     = 0x0120u;
constexpr uint32_t kSsppSwPixExtC3Tb     = 0x0124u;
constexpr uint32_t kSsppSwPixExtC3Req    = 0x0128u;
constexpr uint32_t kSsppUbwcMetaErr      = 0x012cu;
constexpr uint32_t kSsppClkCtrl          = 0x0330u;

// SmartDMA v2.5 REC1 & Multi-Rect offsets (sde_hw_sspp.c / PadDpuScanout.inc:2805-2815).
constexpr uint32_t kSsppRec1OutSize      = 0x0160u;
constexpr uint32_t kSsppRec1OutXy        = 0x0164u;
constexpr uint32_t kSsppRec1SrcXy        = 0x0168u;
constexpr uint32_t kSsppRec1SrcSize      = 0x016cu;
constexpr uint32_t kSsppMultirectOp      = 0x0170u;
constexpr uint32_t kSsppRec1SrcFormat    = 0x0174u;
constexpr uint32_t kSsppRec1UnpackPat    = 0x0178u;
constexpr uint32_t kSsppRec1SrcOpMode    = 0x017cu;
constexpr uint32_t kMultirectParallel    = 0x3u; // EN | PARALLEL
constexpr uint32_t kMultirectTimeMx      = 0x7u; // EN | TIME_MX

// SSPP CSC10 sub-block offsets (PadDpuVideo.inc:77-90).
constexpr uint32_t kSsppCsc10PreClamp    = 0x1a18u;
constexpr uint32_t kSsppCsc10PostClamp   = 0x1a24u;
constexpr uint32_t kSsppCsc10PreBias     = 0x1a30u;
constexpr uint32_t kSsppCsc10PostBias    = 0x1a3cu;
constexpr uint32_t kSsppVideoUnpackPat   = 0x00000201u;

// QSEED4 v3.2 offsets (pipe-relative, SM8550 DPU 9.0).
constexpr uint32_t kQseed4PhaseStepX     = 0x0a10u;
constexpr uint32_t kQseed4PhaseStepY     = 0x0a14u;
constexpr uint32_t kQseed4PhaseStepUVX   = 0x0a18u;
constexpr uint32_t kQseed4PhaseStepUVY   = 0x0a1cu;
constexpr uint32_t kQseed4Preload        = 0x0a20u;
constexpr uint32_t kQseed4SrcSizeY       = 0x0a40u;
constexpr uint32_t kQseed4SrcSizeUV      = 0x0a44u;
constexpr uint32_t kQseed4OutSize        = 0x0a48u;
constexpr uint32_t kQseed4InitPhaseX     = 0x0a90u;
constexpr uint32_t kQseed4InitPhaseY     = 0x0a94u;
constexpr uint32_t kQseed4InitPhaseUVX   = 0x0a98u;
constexpr uint32_t kQseed4InitPhaseUVY   = 0x0a9cu;

// LM blend stages 0..10 (CTL stages 2..12):
//   - stages 0..2 (CTL stages 2..4): opaque FG (0x00000400)
//   - stages 3..10 (CTL stages 5..12, including lowest active layer oi==0 at LM_BLEND3 / CTL stage 5):
//     premultiplied BGRA alpha-over (0x00000600) so transparent (0,0,0,0) pixels composite over
//     LM_BORDER_COLOR instead of rendering as opaque black blocks.
// Sheng UEFI stages its splash on LM_BLEND0 and leaves LM_BLEND3 at reset (0x00000000 -> FG*0 = black)
// when CTL_BORDER_EN is enabled, so all 11 stages MUST be programmed explicitly.
constexpr uint32_t kLmBlendBase          = 0x0020u;
constexpr uint32_t kLmBlendStride        = 0x0018u;
constexpr uint32_t kLmBlendOpOffset      = 0x0000u;
constexpr uint32_t kLmBlendConstAlphaOff = 0x0004u;
constexpr uint32_t kLmBlendOpOpaque      = 0x00000400u;
constexpr uint32_t kLmBlendOpPremul      = 0x00000600u;
constexpr uint32_t kLmBlendConstPremul   = 0x00ff0000u;
constexpr unsigned kLmBlendStageFirst    = 0u;
constexpr unsigned kLmBlendStagePremul   = 3u;  // 0..2 opaque, 3..10 premultiplied alpha-over (incl. LM_BLEND3)
constexpr unsigned kLmBlendStageEnd      = 11u; // exclusive (stages 0..10)

// INTF_1 (DSI0) & INTF_2 (DSI1) video-mode registers for frameCounter latch gate.
// On SM8550 DPU 9.0, INTF_TIMING_ENGINE_EN is offset 0x0000 (ShengDisplayStandby.h:49, ShengDp.cpp:1073).
constexpr uint32_t kIntfTimingEn         = 0x0000u;
constexpr uint32_t kIntfHsyncCtl         = 0x0008u;
constexpr uint32_t kIntfVsyncPeriod      = 0x000cu;
constexpr uint32_t kIntfVsyncPulseWidth  = 0x0014u;
constexpr uint32_t kIntfDisplayVStart    = 0x001cu;
constexpr uint32_t kIntfDisplayVEnd      = 0x0024u;
constexpr uint32_t kIntfFrameCount       = 0x00acu;
constexpr uint32_t kIntfLineCount        = 0x00b0u;
constexpr uint32_t kIntfProgFetchStart   = 0x0170u;
constexpr uint32_t kCtlIntfFlush         = 0x0110u;
constexpr uint32_t kCtlFlushIntfSummary  = 1u << 31;

// SM8550 DSI 6G v2.7 physical offsets (msm dsi.xml + DSI_6G_REG_SHIFT=4).
constexpr uint32_t kDsiCtrl              = 0x0004u;
constexpr uint32_t kDsiStatus0           = 0x0008u;
constexpr uint32_t kDsiActiveH           = 0x0024u;
constexpr uint32_t kDsiActiveV           = 0x0028u;
constexpr uint32_t kDsiTotal             = 0x002cu;
constexpr uint32_t kDsiActiveHsync       = 0x0030u;
constexpr uint32_t kDsiVsyncHpos         = 0x0034u;
constexpr uint32_t kDsiVsyncVpos         = 0x0038u;
constexpr uint32_t kDsiCmdDmaCtrl        = 0x003cu;
constexpr uint32_t kDsiDmaBase           = 0x0048u;
constexpr uint32_t kDsiDmaLen            = 0x004cu;
constexpr uint32_t kDsiTrigCtrl          = 0x0084u;
constexpr uint32_t kDsiTrigDma           = 0x0090u;
constexpr uint32_t kDsiVideoDmaSchedCtrl = 0x0100u;
constexpr uint32_t kDsiIntrCtrl          = 0x0110u;
constexpr uint32_t kDsiTimingFlush       = 0x01e4u;
constexpr uint32_t kDsiTimingDb          = 0x01e8u;

constexpr uint32_t kDsiCtrlEnable               = 1u << 0;
constexpr uint32_t kDsiCtrlCmdModeEn            = 1u << 2;
constexpr uint32_t kDsiStatus0VidBusy           = 1u << 3;
constexpr uint32_t kDsiCmdDmaLowPower           = 1u << 26;
constexpr uint32_t kDsiCmdDmaFromFb             = 1u << 28;
constexpr uint32_t kDsiCmdDmaBroadcastEn        = 1u << 31;
constexpr uint32_t kDsiTrigBlockDmaWithinFrame  = 1u << 12;
constexpr uint32_t kDsiDmaScheduleEnable        = 1u << 28;
constexpr uint32_t kDsiIrqCmdDmaDone            = 1u << 0;
constexpr uint32_t kDsiIrqVideoDone             = 1u << 16;
constexpr uint32_t kDsiIrqMaskBits              = 0x02220202u;
constexpr uint8_t  kMipiDsiDcsLongWrite         = 0x39u;
// Reserved 32-bit MDSS SMMU identity-mapped DSI CMD DMA page (board.toml 0xd0010000..0xd0013fff).
constexpr uint64_t kDpu9DsiCmdDmaPhysBase       = 0xd0010000ULL;
constexpr uint32_t kDpu9DsiCmdDmaSize           = 0x1000u;

// NT36532E video-mode refresh table (shared ~198.4 MHz compressed link pixel clock).
constexpr uint32_t kShengVbp             = 138u;
constexpr uint32_t kShengVsyncWidth      = 2u;
constexpr uint32_t kShengVblankLines     = kShengVsyncWidth + kShengVbp;
constexpr uint32_t kShengDmaScheduleLine = kShengVblankLines + kShengPanelHeight + 1u;
constexpr uint32_t kRefreshFirstLine     = kShengVblankLines; // 140
constexpr uint32_t kRefreshLastLine      = 1156u;             // first half of active 2032 lines
struct RefreshMode { uint32_t hz, htotal, vtotal; };
static constexpr RefreshMode kRefreshModes[] = {
    {30u, 1003u, 6594u},
    {48u, 1003u, 4121u},
    {50u, 1003u, 3956u},
    {60u, 752u, 4396u},
    {90u, 1003u, 2198u},
    {120u, 752u, 2198u},
    {144u, 627u, 2198u},
};
static const RefreshMode *refreshModeForHz(uint32_t hz) {
    for (unsigned i = 0u; i < sizeof(kRefreshModes) / sizeof(kRefreshModes[0]); ++i) {
        if (kRefreshModes[i].hz == hz) return &kRefreshModes[i];
    }
    return nullptr;
}
static const RefreshMode *refreshModeForTiming(uint32_t htotal, uint32_t vtotal) {
    for (unsigned i = 0u; i < sizeof(kRefreshModes) / sizeof(kRefreshModes[0]); ++i) {
        if (kRefreshModes[i].htotal == htotal && kRefreshModes[i].vtotal == vtotal) {
            return &kRefreshModes[i];
        }
    }
    return nullptr;
}
static unsigned refreshFrcGroup(uint32_t hz) {
    if (hz == 60u || hz == 120u) return 0u;
    if (hz == 30u || hz == 48u || hz == 50u || hz == 90u) return 1u;
    if (hz == 144u) return 2u;
    return 3u;
}
static inline uint32_t dpu9DsiIntrClearWord(uint32_t curIntr, uint32_t clearBits) {
    return (curIntr & kDsiIrqMaskBits) | (clearBits & ~kDsiIrqMaskBits);
}
static inline size_t dpu9PackDsiPacket(uint8_t vc, uint8_t dt, const uint8_t *payload,
                                       uint16_t len, bool last, uint8_t *out, size_t cap) {
    const bool isLong = (dt == kMipiDsiDcsLongWrite);
    if (!isLong && len > 2u) return 0u;
    const size_t bytes = isLong ? ((size_t(4u) + len + 3u) & ~size_t(3u)) : 4u;
    if (cap < bytes) return 0u;
    out[0] = isLong ? uint8_t(len) : (len > 0u ? payload[0] : 0u);
    out[1] = isLong ? uint8_t(len >> 8) : (len > 1u ? payload[1] : 0u);
    out[2] = uint8_t(((vc & 3u) << 6) | (dt & 0x3fu));
    out[3] = uint8_t((last ? 0x80u : 0u) | (isLong ? 0x40u : 0u));
    if (isLong) {
        for (size_t i = 0u; i < len; ++i) out[4u + i] = payload[i];
        for (size_t i = 4u + size_t(len); i < bytes; ++i) out[i] = 0xffu;
    }
    return bytes;
}

constexpr uint32_t kDpuFetchCfgReset     = 0x00000087u;
constexpr uint32_t kSsppDangerLutDefault = 0x0003ffffu;
constexpr uint32_t kSsppSafeLutDefault   = 0x0000fe00u;
constexpr uint32_t kMdpOpBwcEn           = 1u << 0;
constexpr uint32_t kMdpOpFlipLr          = 1u << 13;
constexpr uint32_t kMdpOpFlipUd          = 1u << 14;
constexpr uint32_t kMdpOpSolidFill       = 1u << 22;
constexpr uint32_t kMdpOpPeOverride      = 1u << 31;
constexpr uint32_t kUbwcFetchMode        = 2u << 30;
constexpr uint32_t kUbwcBgraUnpackWzyx   = 0x03010002u;
constexpr uint32_t kUbwcStaticCtrlRgb40  = 1u << 30;
constexpr uint32_t kUbwcErrClearBit      = 1u << 31;

// CTL_0 flush & border bits.
// Never set BIT(31) (CTL_INTF_FLUSH summary bit) without programming CTL_INTF_FLUSH.
constexpr uint32_t kCtlFlushLm0          = 1u << 6;
constexpr uint32_t kCtlFlushLm1          = 1u << 7;
constexpr uint32_t kCtlFlushCtl          = 1u << 17;
constexpr uint32_t kCtlBorderEn          = 1u << 24;
constexpr uint32_t kDma45PipeMask        = (1u << 8) | (1u << 9);

// Mainline msm_mdss_6x_setup_ubwc() encoding for MDSS_UBWC_STATIC (0x144).
constexpr uint32_t encodeMainlineMdssUbwcStatic(uint32_t swizzle, uint32_t hbb,
                                                bool bankSpread, bool macrotile) {
    const uint32_t hbbEnc = (hbb >= 13u && hbb <= 20u) ? (hbb - 13u) : 3u;
    return (swizzle & 0x7u) |
           (bankSpread ? (1u << 3) : 0u) |
           ((hbbEnc & 0x7u) << 4) |
           (macrotile ? (1u << 12) : 0u);
}

// Mainline qcom_ubwc_version_tag() encoding for MDSS_UBWC_CTRL_2 (0x150).
// SM8550 uses UBWC 4.0 encoding (tag 2) even when MDSS_UBWC_DEC_HW_VERSION is 0x40030001.
constexpr uint32_t mainlineUbwcCtrl2Tag(uint32_t decHwVer) {
    (void)decHwVer;
    return 2u;
}

// Mainline dpu_hw_sspp.c SSPP_FETCH_CONFIG (0x48) encoding for UBWC fetch.
constexpr uint32_t encodeMainlineFetchConfig(uint32_t hbb) {
    const uint32_t hbbEnc = (hbb >= 13u && hbb <= 20u) ? (hbb - 13u) : 3u;
    return kDpuFetchCfgReset | (hbbEnc << 18);
}

// Pack 0xAARRGGBB into LM_BORDER_COLOR_0/1 (GBR+A, 12-bit per channel, sde_hw_lm.c).
inline void packBorderColor(uint32_t argb, uint32_t &c0, uint32_t &c1) {
    if ((argb & 0x00ffffffu) == 0u) { c0 = 0u; c1 = 0u; return; }
    auto e12 = [](uint32_t c) -> uint32_t { return ((c & 0xffu) << 4) | ((c & 0xffu) >> 4); };
    const uint32_t a = e12(argb >> 24), r = e12(argb >> 16), g = e12(argb >> 8), b = e12(argb);
    c0 = g | (b << 16);
    c1 = r | (a << 16);
}

inline int32_t qseedLeftExt(int64_t initPhase, int32_t tap) {
    const int64_t clean = initPhase & ~0x7fffLL;
    const int64_t need = clean - (int64_t(tap) << 21);
    if (need < 0) return static_cast<int32_t>((-need + 0x1fffffLL) >> 21);
    return -static_cast<int32_t>(need >> 21);
}

inline int32_t qseedRightExt(int64_t initPhase, uint32_t outLen, uint32_t step,
                             uint32_t srcLen, int32_t tap) {
    const int64_t endDiff = initPhase + int64_t(outLen - 1u) * int64_t(step) -
                            (int64_t(srcLen - 1u) << 21);
    const int64_t clean = (endDiff & ~0x7fffLL) + (int64_t(tap) << 21) +
                          ((endDiff & 0x1f8000LL) == 0 ? (1LL << 21) : 0LL);
    if (clean > 0) return static_cast<int32_t>((clean + 0x1fffffLL) >> 21);
    return -static_cast<int32_t>((-clean) >> 21);
}

extern "C" void syncUbwcDiag(void);

// MMIO abstraction (real IODeviceMemory in kernel, mock register bank in host tests).
struct MmioOps {
    void *cookie;
    uint32_t (*rdMdss)(void *cookie, uint32_t off);
    void     (*wrMdss)(void *cookie, uint32_t off, uint32_t val);
    uint32_t (*rdMdp)(void *cookie, uint32_t off);
    void     (*wrMdp)(void *cookie, uint32_t off, uint32_t val);
    uint32_t (*rdDsi)(void *cookie, unsigned dsiIdx, uint32_t off);
    void     (*wrDsi)(void *cookie, unsigned dsiIdx, uint32_t off, uint32_t val);
    uint64_t (*nowAbs)(void *cookie);
    uint32_t (*fdtHbb)(void *cookie);
    void     (*barrier)(void *cookie);
    uint64_t (*nsToAbs)(void *cookie, uint64_t ns);
    bool     (*writeDsiCmdDma)(void *cookie, const uint8_t *packets, uint32_t bytes, uint32_t *outPa);
    void     (*delayUs)(void *cookie, uint32_t us);
};

#ifndef SHENG_DPU9_HOST_TEST
struct MmioRegion {
    OSSharedPtr<IOMemoryMap> map;
    volatile uint8_t *va = nullptr;

    bool mapPhys(uint64_t phys, uint64_t bytes) {
        const uint64_t pageMask = uint64_t(PAGE_SIZE) - 1u;
        const uint64_t offset = phys & pageMask;
        const uint64_t span = (bytes + offset + pageMask) & ~pageMask;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys - offset, span);
        if (!mem) return false;
        map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress() + offset) : nullptr;
        return va != nullptr;
    }

    void unmap() {
        map.reset();
        va = nullptr;
    }

    uint32_t rd32(uint32_t off) const {
        return va ? *reinterpret_cast<const volatile uint32_t *>(va + off) : 0u;
    }

    void wr32(uint32_t off, uint32_t val) const {
        if (va) *reinterpret_cast<volatile uint32_t *>(va + off) = val;
    }
};

struct KernelMmio {
    MmioRegion mdss;
    MmioRegion mdp;
    MmioRegion dsi[2];
    MmioRegion cmdDma;

    bool mapAll() {
        (void)cmdDma.mapPhys(kDpu9DsiCmdDmaPhysBase, kDpu9DsiCmdDmaSize);
        return mdss.mapPhys(sm8550_dpu9::kMdssPhysBase, sm8550_dpu9::kMdssRegionSize) &&
               mdp.mapPhys(sm8550_dpu9::kMdpPhysBase, sm8550_dpu9::kMdpRegionSize) &&
               dsi[0].mapPhys(sm8550_dpu9::kDsi0PhysBase, 0x1000u) &&
               dsi[1].mapPhys(sm8550_dpu9::kDsi1PhysBase, 0x1000u);
    }

    void unmapAll() {
        cmdDma.unmap();
        dsi[1].unmap();
        dsi[0].unmap();
        mdp.unmap();
        mdss.unmap();
    }
};

KernelMmio gKernelMmio;
IOLock *gDpu9HwLock = nullptr;

inline void hwLock() {
    if (gDpu9HwLock) IOLockLock(gDpu9HwLock);
}
inline void hwUnlock() {
    if (gDpu9HwLock) IOLockUnlock(gDpu9HwLock);
}

uint32_t kRdMdss(void *c, uint32_t off) { return static_cast<KernelMmio *>(c)->mdss.rd32(off); }
void     kWrMdss(void *c, uint32_t off, uint32_t v) { static_cast<KernelMmio *>(c)->mdss.wr32(off, v); }
uint32_t kRdMdp(void *c, uint32_t off) { return static_cast<KernelMmio *>(c)->mdp.rd32(off); }
void     kWrMdp(void *c, uint32_t off, uint32_t v) { static_cast<KernelMmio *>(c)->mdp.wr32(off, v); }
uint32_t kRdDsi(void *c, unsigned i, uint32_t off) { return i < 2u ? static_cast<KernelMmio *>(c)->dsi[i].rd32(off) : 0u; }
void     kWrDsi(void *c, unsigned i, uint32_t off, uint32_t v) { if (i < 2u) static_cast<KernelMmio *>(c)->dsi[i].wr32(off, v); }
uint64_t kNowAbs(void *) { return mach_absolute_time(); }
void     kBarrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }
uint64_t kNsToAbs(void *, uint64_t ns) {
    uint64_t abs = 0u;
    nanoseconds_to_absolutetime(ns, &abs);
    return abs;
}
bool kWriteDsiCmdDma(void *c, const uint8_t *packets, uint32_t bytes, uint32_t *outPa) {
    auto *km = static_cast<KernelMmio *>(c);
    if (!km || !km->cmdDma.va || !packets || !bytes || (bytes & 3u) || bytes > 1024u || !outPa) return false;
    volatile uint8_t *dst = km->cmdDma.va;
    for (uint32_t i = 0u; i < bytes; ++i) dst[i] = packets[i];
    __asm__ volatile("dsb sy" ::: "memory");
    *outPa = static_cast<uint32_t>(kDpu9DsiCmdDmaPhysBase);
    return true;
}
void kDelayUs(void *, uint32_t us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    else if (us > 0u) IODelay(us);
}

uint32_t kFdtHbb(void *) {
    static const char *const kPaths[] = {
        "/soc@0/display-subsystem@ae00000",
        "/soc/display-subsystem@ae00000",
        "/chosen",
    };
    for (const char *path : kPaths) {
        IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
        if (!entry) continue;
        OSData *prop = OSDynamicCast(OSData, entry->getProperty("qcom,highest-bank-bit"));
        if (!prop) prop = OSDynamicCast(OSData, entry->getProperty("highest-bank-bit"));
        uint32_t hbb = 0u;
        if (prop && prop->getLength() == 4u) {
            memcpy(&hbb, prop->getBytesNoCopy(), 4u);
            if (hbb < 14u || hbb > 16u) {
                const uint32_t swapped = __builtin_bswap32(hbb);
                if (swapped >= 14u && swapped <= 16u) hbb = swapped;
            }
        }
        entry->release();
        if (hbb >= 14u && hbb <= 16u) return hbb;
    }
    return 0u;
}
#else
inline void hwLock() {}
inline void hwUnlock() {}
#endif

struct Vig0QosSnapshot {
    uint32_t fetchCfg;
    uint32_t dangerLut;
    uint32_t safeLut;
    uint32_t qosCtrl;
    uint32_t creq0;
    uint32_t creq1;
    uint32_t sysCache;
    uint32_t cdpCntl;
    uint32_t clkCtrl;
    uint32_t opModeBase;
};

// Seqlock-protected 3-stage preparing -> armed -> shown scanout-busy tracker.
// Tracks both first PA and anchor PA (for UBWC companion descriptors) so GPU
// writers never overwrite a buffer that is queued, armed, or currently scanning,
// and never observe a false-negative during arm() or promoteArmedToShown().
struct ScanoutBusyTracker {
    static constexpr unsigned kCap = native_dpu::kMaxLayers * 2u;
    volatile uint32_t seq = 0u;
    volatile uint64_t prep[kCap] = {};
    volatile uint64_t armed[kCap] = {};
    volatile uint64_t shown[kCap] = {};
    volatile uint32_t prepCount = 0u;
    volatile uint32_t armedCount = 0u;
    volatile uint32_t shownCount = 0u;
    volatile uint32_t activeCount = 0u;
    native_dpu::SurfaceKey shownKeys[native_dpu::kMaxLayers] = {};
    native_dpu::SurfaceKey armedKeys[native_dpu::kMaxLayers] = {};
    uint32_t shownKeyCount = 0u;
    uint32_t armedKeyCount = 0u;

    uint32_t writeBegin() {
        const uint32_t s = __atomic_load_n(&seq, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&seq, s, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        return s;
    }
    void writeEnd(uint32_t s) {
        __atomic_store_n(&seq, s + 1u, __ATOMIC_RELEASE);
    }

    static uint32_t packPAs(const native_dpu::SurfaceKey *keys, uint32_t count, uint64_t out[kCap]) {
        uint32_t n = 0u;
        for (uint32_t i = 0; i < count && i < native_dpu::kMaxLayers; ++i) {
            if (keys[i].first && n < kCap) out[n++] = keys[i].first;
            if (keys[i].anchorPa && keys[i].anchorPa != keys[i].first && n < kCap) out[n++] = keys[i].anchorPa;
        }
        return n;
    }

    static void storeSet(volatile uint64_t *dst, volatile uint32_t &dstCount,
                         const uint64_t *src, uint32_t n) {
        for (uint32_t i = 0; i < n && i < kCap; ++i) {
            __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
        }
        for (uint32_t i = n; i < kCap; ++i) {
            __atomic_store_n(&dst[i], 0ull, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&dstCount, n, __ATOMIC_RELEASE);
    }

    void setPreparing(const native_dpu::SurfaceKey *keys, uint32_t count) {
        uint64_t tmp[kCap] = {};
        const uint32_t n = (keys && count) ? packPAs(keys, count, tmp) : 0u;
        const uint32_t s = writeBegin();
        storeSet(prep, prepCount, tmp, n);
        writeEnd(s);
    }

    void arm(const native_dpu::SurfaceKey *keys, uint32_t count) {
        uint64_t tmp[kCap] = {};
        const uint32_t n = (keys && count) ? packPAs(keys, count, tmp) : 0u;
        const uint32_t s = writeBegin();
        armedKeyCount = count < native_dpu::kMaxLayers ? count : native_dpu::kMaxLayers;
        for (uint32_t i = 0; i < armedKeyCount; ++i) armedKeys[i] = keys[i];
        storeSet(armed, armedCount, tmp, n);
        // Once armed is published, preparing reservation is superseded.
        storeSet(prep, prepCount, tmp, 0u);
        writeEnd(s);
    }

    bool promoteArmedToShown() {
        const uint32_t ac = __atomic_load_n(&armedCount, __ATOMIC_ACQUIRE);
        const bool hadShown = __atomic_load_n(&shownCount, __ATOMIC_ACQUIRE) != 0u;
        uint64_t tmp[kCap] = {};
        for (uint32_t i = 0; i < ac && i < kCap; ++i) {
            tmp[i] = __atomic_load_n(&armed[i], __ATOMIC_RELAXED);
        }
        const uint32_t s = writeBegin();
        shownKeyCount = armedKeyCount;
        for (uint32_t i = 0; i < shownKeyCount; ++i) shownKeys[i] = armedKeys[i];
        armedKeyCount = 0u;
        storeSet(shown, shownCount, tmp, ac);
        storeSet(armed, armedCount, tmp, 0u);
        __atomic_store_n(&activeCount, shownKeyCount, __ATOMIC_RELEASE);
        writeEnd(s);
        return hadShown;
    }

    bool clearAll() {
        const bool had = (__atomic_load_n(&prepCount, __ATOMIC_ACQUIRE) |
                          __atomic_load_n(&armedCount, __ATOMIC_ACQUIRE) |
                          __atomic_load_n(&shownCount, __ATOMIC_ACQUIRE)) != 0u;
        uint64_t z[kCap] = {};
        const uint32_t s = writeBegin();
        shownKeyCount = 0u;
        armedKeyCount = 0u;
        storeSet(prep, prepCount, z, 0u);
        storeSet(armed, armedCount, z, 0u);
        storeSet(shown, shownCount, z, 0u);
        __atomic_store_n(&activeCount, 0u, __ATOMIC_RELEASE);
        writeEnd(s);
        return had;
    }

    bool isBusy(uint64_t pa) const {
        if (!pa) return false;
        auto scan = [pa](const volatile uint64_t *arr, const volatile uint32_t &cnt) -> bool {
            const uint32_t n = __atomic_load_n(&cnt, __ATOMIC_ACQUIRE);
            for (uint32_t i = 0; i < n && i < kCap; ++i) {
                if (__atomic_load_n(&arr[i], __ATOMIC_RELAXED) == pa) return true;
            }
            return false;
        };
        for (unsigned attempt = 0; attempt < 64u; ++attempt) {
            const uint32_t s0 = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
            if (s0 & 1u) {
#if defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#endif
                continue;
            }
            // Reverse lifecycle scan (prep -> armed -> shown) + seqlock consistency check.
            const bool hit = scan(prep, prepCount) || scan(armed, armedCount) || scan(shown, shownCount);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&seq, __ATOMIC_ACQUIRE) == s0) return hit;
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
        }
        return scan(prep, prepCount) || scan(armed, armedCount) || scan(shown, shownCount);
    }

    uint32_t copyActive(native_dpu::SurfaceKey *out, uint32_t maxKeys) const {
        if (!out || !maxKeys) return 0u;
        const uint32_t n = shownKeyCount < maxKeys ? shownKeyCount : maxKeys;
        for (uint32_t i = 0; i < n; ++i) out[i] = shownKeys[i];
        return n;
    }
};

struct Dpu9State {
    MmioOps io{};
    sm8550_dpu9::PanelTopology topo{kShengPanelWidth, kShengPanelHeight, kShengPanelMixers};
    sm8550_dpu9::UbwcConfig ubwc{};
    sm8550_dpu9::UbwcErrorCounters ubwcErrors{};
    ScanoutBusyTracker busy{};

    bool started = false;
    bool blanked = false;
    bool srcSplit = false;
    bool lmBlendInited = false;
    bool hasAppliedBg = false;
    uint32_t appliedBg = 0u;
    uint32_t bootLm0Op = 0u, bootLm1Op = 0u;
    uint32_t bootLm0B3Op = 0u, bootLm0B3Const = 0u;
    uint32_t bootVig1OutXy = 0u, bootCtl0L0 = 0u, bootCtl0L1 = 0u;
    uint32_t lastCtl0L0 = 0u, lastCtl0L1 = 0u;
    uint32_t curLm0B3Op = 0u, curLm0B4Op = 0u;
    uint32_t curLm1B3Op = 0u, curLm1B4Op = 0u;
    uint32_t bootVig0Fmt = 0u, bootVig0Op = 0u;
    uint32_t refreshHz = kShengDefaultHz;
    uint32_t defaultBgraFmt = 0x000237ffu;
    uint32_t defaultBgraPat = 0x03020001u;
    Vig0QosSnapshot vig0Qos{};
    uint32_t qseedOpSaved[sm8550_dpu9::kVigCount] = {};

    static constexpr unsigned kNoPresent = ~0u;
    bool hasLayout = false;
    native_dpu::FetchLayout lastLayout{};
    sm8550_dpu9::rm::Plan lastPlan{};
#if defined(NATIVE_DPU_HAS_CURSOR_POSITION)
    native_dpu::SurfaceKey lastSurface[native_dpu::kMaxLayers]{};
    bool lastMrEligible[native_dpu::kMaxLayers]{};
#endif
    // Video protection follows the hardware submission, not the GOP
    // request lifetime. A timeout, cancel or restart must not drop it.
    struct {
        bool active = false;
        bool pending = false;
        uint32_t observed = 0;
        uint64_t start = 0;
        uint64_t last = 0;
    } video{};
    uint32_t pendingFlushMask = 0u;
    unsigned pendingLayers = kNoPresent;
    bool blankPendingClear = false;
    bool dma45DetachPending = false;
    uint32_t usedPipeMask = 0u;
    uint32_t usedMrMask = 0u;
    uint32_t initedPipeMask = 0u;
    uint32_t ubwcPipeMask = 0u;
    uint32_t cscPipeMask = 0u;
    uint32_t cpPipeMask = 0u;
    bool ubwcReady = false;
    uint32_t ubwcDecVer = 0u;
    uint32_t ubwcMdss144 = 0u;
    uint32_t ubwcCtrl2 = 0u;
    uint32_t ubwcPred = 0u;
    uint32_t ubwcFlips = 0u;
    uint32_t ubwcMetaErrors = 0u;

    // Telemetry counters
    uint32_t presents = 0u;
    uint32_t fastFlips = 0u;
    uint32_t fullPrograms = 0u;
    uint32_t latches = 0u;
    uint32_t scaledFlips = 0u;
    uint32_t vfpDcsCount = 0u;
    uint32_t lastDsiSched = 0u;
    uint32_t dma45Releases = 0u;
    uint32_t refreshSwitches = 0u;
    uint32_t refreshFailures = 0u;
    uint32_t refreshLastErr = 0u;
    uint32_t refreshLastHz = 0u;
    uint32_t refreshLastPeriod = 0u;
    uint32_t refreshLastDsiTotal = 0u;
    uint32_t refreshFrcOk = 0u;
    uint32_t refreshFrcFail = 0u;
    uint32_t refreshFrcLastErr = 0u;
};

Dpu9State gDpu9;
// CTL1 borrows VIG2/3 as a pair for external DP 5K->4K scaling. Serialized with CTL0 by hwLock.
constexpr uint32_t kDpScalerPipes = (1u << 2) | (1u << 3);
static bool gDpScalerHeld = false;

// DSPP PCC 4.0 color pipeline state for CoreBrightness True Tone / Night Shift.
// Matrices arrive from IOMobileFramebufferLegacy setMatrix/swapSetColorMatrix and are
// staged lock-free; all DSPP MMIO writes happen inside dpu9Present under hwLock().
constexpr unsigned kMaxMatrixLocs = 16u;
volatile uint32_t gPccSeq = 0u;
volatile uint32_t gPccPending = 0u;
uint32_t gAppliedPccSeq = 0xffffffffu;
sm8550_dpu9::PccRegs gStagedPcc{};
sm8550_dpu9::AffineMatrix gLocAffine[kMaxMatrixLocs]{};
uint32_t gLocMask = 0u;
bool gSwapSet = false;
sm8550_dpu9::AffineMatrix gSwapAffine = sm8550_dpu9::kUnityAffine;

static int64_t linearGainToSrgbQ32(int64_t q) {
    if (q <= 0) return 0;
    if (q >= sm8550_dpu9::kQ32One) return q;
    static constexpr uint32_t kLut[65] = {
            0u,  9897u, 13562u, 16307u, 18585u, 20569u, 22346u, 23968u,
        25467u, 26868u, 28186u, 29434u, 30621u, 31756u, 32844u, 33890u,
        34899u, 35874u, 36819u, 37735u, 38625u, 39491u, 40335u, 41158u,
        41962u, 42748u, 43517u, 44270u, 45008u, 45731u, 46442u, 47139u,
        47824u, 48498u, 49160u, 49812u, 50454u, 51087u, 51710u, 52324u,
        52930u, 53527u, 54116u, 54698u, 55273u, 55840u, 56401u, 56955u,
        57503u, 58044u, 58580u, 59110u, 59634u, 60152u, 60665u, 61173u,
        61677u, 62175u, 62668u, 63157u, 63641u, 64121u, 64597u, 65069u,
        65536u,
    };
    const uint64_t pos = static_cast<uint64_t>(q) >> 10;
    unsigned idx = static_cast<unsigned>(pos >> 16);
    if (idx >= 64u) return sm8550_dpu9::kQ32One;
    const uint32_t frac = static_cast<uint32_t>(pos & 0xffffu);
    const uint64_t v = (static_cast<uint64_t>(kLut[idx]) * (65536u - frac) +
                        static_cast<uint64_t>(kLut[idx + 1u]) * frac) >> 16;
    return static_cast<int64_t>(v << 16);
}

static void convertLinearAffineToSrgb(sm8550_dpu9::AffineMatrix &aff) {
    if (sm8550_dpu9::isUnityAffine(aff)) return;
    for (unsigned row = 0u; row < 3u; ++row) {
        const int64_t rowSum = aff.m.q[row * 3u + 0u] + aff.m.q[row * 3u + 1u] +
                               aff.m.q[row * 3u + 2u];
        if (rowSum <= 0 || rowSum >= sm8550_dpu9::kQ32One) continue;
        const int64_t targetSum = linearGainToSrgbQ32(rowSum);
        const int64_t denomQ16 = rowSum >> 16;
        if (denomQ16 <= 0) continue;
        const int64_t ratioQ16 = ((targetSum >> 16) << 16) / denomQ16;
        for (unsigned col = 0u; col < 3u; ++col)
            aff.m.q[row * 3u + col] = (aff.m.q[row * 3u + col] >> 16) * ratioQ16;
    }
}

static void stagePccRegs(const sm8550_dpu9::PccRegs &regs) {
    uint32_t seq = __atomic_load_n(&gPccSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gPccSeq, seq + 1u, __ATOMIC_RELEASE);
    gStagedPcc = regs;
    __atomic_store_n(&gPccSeq, seq + 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPccPending, 1u, __ATOMIC_RELEASE);
}

static int recomposeAndStagePcc() {
    sm8550_dpu9::AffineMatrix acc = sm8550_dpu9::kUnityAffine;
    for (unsigned i = 0u; i < kMaxMatrixLocs; ++i) {
        if (!(gLocMask & (1u << i))) continue;
        sm8550_dpu9::AffineMatrix next{};
        if (!sm8550_dpu9::combineAffine(gLocAffine[i], acc, next)) {
            native_dpu9_pcc_diag[7] = 2u;
            return 22;
        }
        acc = next;
    }
    if (gSwapSet) {
        sm8550_dpu9::AffineMatrix next{};
        if (!sm8550_dpu9::combineAffine(gSwapAffine, acc, next)) {
            native_dpu9_pcc_diag[7] = 2u;
            return 22;
        }
        acc = next;
    }
    if (__atomic_load_n(&native_dpu9_pcc_gamma, __ATOMIC_ACQUIRE) != 0)
        convertLinearAffineToSrgb(acc);
    native_dpu9_color_diag[6] = static_cast<uint32_t>((acc.m.q[0] * 10000LL) >> 32);
    native_dpu9_color_diag[7] = static_cast<uint32_t>((acc.m.q[8] * 10000LL) >> 32);
    sm8550_dpu9::PccRegs regs{};
    if (!sm8550_dpu9::encodePccRegs(acc, regs)) {
        native_dpu9_pcc_diag[7] = 2u;
        return 22;
    }
    stagePccRegs(regs);
    native_dpu9_pcc_diag[7] = 0u;
    return 0;
}

static inline uint32_t shengDsppBase(unsigned n) {
    // SM8550 DPU 9.0 DSPP0=0x54000, DSPP1=0x56000: 0x2000 stride prevents overlap with +0x1700 PCC.
    return sm8550_dpu9::kDsppBase + n * 0x2000u;
}

static void syncPccDiag() {
    if (!gDpu9.io.rdMdp) return;
    const uint32_t p0 = shengDsppBase(0u) + sm8550_dpu9::kDsppPccOffset;
    native_dpu9_pcc_diag[0] = gDpu9.io.rdMdp(gDpu9.io.cookie, p0);
    if (__atomic_load_n(&native_dpu9_pcc_mask, __ATOMIC_ACQUIRE) & 2) {
        const uint32_t p1 = shengDsppBase(1u) + sm8550_dpu9::kDsppPccOffset;
        native_dpu9_pcc_diag[1] = gDpu9.io.rdMdp(gDpu9.io.cookie, p1);
    } else {
        native_dpu9_pcc_diag[1] = 0u;
    }
    native_dpu9_pcc_diag[2] = gDpu9.io.rdMdp(gDpu9.io.cookie, p0 + 0x10u);
    native_dpu9_pcc_diag[3] = gDpu9.io.rdMdp(gDpu9.io.cookie, p0 + 0x1cu + 4u);
    native_dpu9_pcc_diag[4] = gDpu9.io.rdMdp(gDpu9.io.cookie, p0 + 0x28u + 8u);
    native_dpu9_pcc_diag[5] = gDpu9.io.rdMdp(
        gDpu9.io.cookie, sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlDsppFlushBase);
    native_dpu9_pcc_diag[6] = gDpu9.io.rdMdp(
        gDpu9.io.cookie, sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlFlush);
}

static uint32_t applyPendingPcc() {
    Dpu9State &st = gDpu9;
    if (!__atomic_load_n(&gPccPending, __ATOMIC_ACQUIRE)) return 0u;
    if (!st.started || !st.io.wrMdp || !st.io.rdMdp) return 0u;
    const uint32_t s1 = __atomic_load_n(&gPccSeq, __ATOMIC_ACQUIRE);
    if (s1 & 1u) return 0u;
    const sm8550_dpu9::PccRegs regs = gStagedPcc;
    const uint32_t s2 = __atomic_load_n(&gPccSeq, __ATOMIC_ACQUIRE);
    if (s1 != s2) return 0u;
    if (s1 == gAppliedPccSeq) {
        __atomic_store_n(&gPccPending, 0u, __ATOMIC_RELEASE);
        return 0u;
    }
    const unsigned mixers = (st.topo.mixers > 0u && st.topo.mixers <= 2u) ? st.topo.mixers : 2u;
    const uint32_t mask = static_cast<uint32_t>(
        __atomic_load_n(&native_dpu9_pcc_mask, __ATOMIC_ACQUIRE));
    for (unsigned s = 0u; s < mixers; ++s) {
        if (!(mask & (1u << s))) continue;
        const uint32_t base = shengDsppBase(s) + sm8550_dpu9::kDsppPccOffset;
        st.io.wrMdp(st.io.cookie, base, regs.opMode);
        if (regs.opMode) {
            for (unsigned w = 0u; w < 33u; ++w)
                st.io.wrMdp(st.io.cookie, base + 4u + w * 4u, regs.words[w]);
        }
    }
    st.io.barrier(st.io.cookie);
    const uint32_t ctl = sm8550_dpu9::ctlBase(0u);
    for (unsigned s = 0u; s < mixers; ++s) {
        if (!(mask & (1u << s))) continue;
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlDsppFlushBase + s * 4u, (1u << 4));
    }
    gAppliedPccSeq = s1;
    native_dpu9_color_diag[5] = native_dpu9_color_diag[5] + 1u;
    if (__atomic_load_n(&gPccSeq, __ATOMIC_ACQUIRE) == s1)
        __atomic_store_n(&gPccPending, 0u, __ATOMIC_RELEASE);
    syncPccDiag();
    return (1u << 29); // DSPP_FLUSH_MASK merged into the frame's CTL_FLUSH
}

static void markPccForRestart() {
    gAppliedPccSeq = 0xffffffffu;
    __atomic_store_n(&gPccPending, 1u, __ATOMIC_RELEASE);
}

inline bool dpUsesDma45() {
    return (&sheng_dp_dpu_is_active != nullptr) && sheng_dp_dpu_is_active();
}

inline void notifyGpuScanoutReleased() {
#ifndef SHENG_DPU9_HOST_TEST
    if (&native_adreno_scanout_released) native_adreno_scanout_released();
#endif
}

inline uint32_t pairX0(const Dpu9State &st, unsigned slice) {
    const uint32_t sliceW = st.topo.sliceWidth();
    return st.srcSplit ? ((slice / 2u) * 2u * sliceW) : (slice * sliceW);
}

inline uint32_t allLmFlushMask(const Dpu9State &st) {
    return st.topo.mixers >= 2u ? (kCtlFlushLm0 | kCtlFlushLm1) : kCtlFlushLm0;
}

static uint32_t dma45DetachMask(const Dpu9State &st) {
    return sm8550_dpu9::rm::ctlFlushBit(8u) | sm8550_dpu9::rm::ctlFlushBit(9u) |
           kCtlFlushCtl | allLmFlushMask(st);
}

// Caller owns hwLock. Reads both DSI video-mode frame counters directly.
static uint64_t readFramePairLocked(const Dpu9State &st) {
    if (!st.io.rdMdp) return 0u;
    auto read = [&](uint32_t base) -> uint32_t {
        if (!(st.io.rdMdp(st.io.cookie, base + kIntfTimingEn) & 1u)) return 0u;
        return st.io.rdMdp(st.io.cookie, base + kIntfFrameCount);
    };
    const uint32_t left = read(sm8550_dpu9::kIntf1Base);
    if (!left) return 0u;
    const uint32_t right = st.topo.mixers >= 2u ? read(sm8550_dpu9::kIntf2Base) : left;
    return right ? ((uint64_t(right) << 32) | left) : 0u;
}

#if defined(SHENG_DPU_PHYSICAL_DISPLAY) && SHENG_DPU_PHYSICAL_DISPLAY
constexpr bool kVideoPairGuard = true;
#else
constexpr bool kVideoPairGuard = false;
#endif

enum VideoEvent : unsigned {
    VideoArmed, VideoDone, VideoExit, VideoSkew, VideoLeftWait, VideoRightWait,
    VideoFalseMinimum, VideoUnavailable, VideoReset, VideoBothWait,
    VideoPeriod1, VideoPeriod2, VideoPeriod3, VideoPeriod4Plus,
    VideoSuperseded, VideoEvents
};
static_assert(VideoEvents == 15u, "Keep BootDiagExport counters in sync");
static void videoEvent(VideoEvent event) {
    __atomic_fetch_add(&native_dpu9_video_stats[event], 1u, __ATOMIC_RELAXED);
}

static void armVideoLocked(Dpu9State &st, bool nextVideo) {
    if (!kVideoPairGuard || st.topo.mixers < 2u) return;
    auto &v = st.video;
    if (!nextVideo && !v.active && !v.pending) return;
    if (v.pending) videoEvent(VideoSuperseded);
    // Sample after the actual CTL_FLUSH write and its barrier. An edge
    // while constructing a request cannot qualify the new surface.
    v.start = readFramePairLocked(st);
    v.pending = true;
    v.active = nextVideo;
    v.observed = 0;
    videoEvent(VideoArmed);
    if (!nextVideo) videoEvent(VideoExit);
    if (uint32_t(v.start) != uint32_t(v.start >> 32)) videoEvent(VideoSkew);
}

static bool videoLatchedLocked(Dpu9State &st) {
    auto &v = st.video;
    if (!kVideoPairGuard || !v.pending) return true;
    const auto once = [&](VideoEvent event) {
        if (!(v.observed & (1u << event))) {
            v.observed |= 1u << event;
            videoEvent(event);
        }
    };
    const uint64_t now = readFramePairLocked(st);
    const int32_t a = int32_t(uint32_t(now) - uint32_t(v.start));
    const int32_t b = int32_t(uint32_t(now >> 32) - uint32_t(v.start >> 32));
    if (!now || !v.start || a < 0 || b < 0) {
        once(!now || !v.start ? VideoUnavailable : VideoReset);
        v.start = now;
        v.last = 0;
        return false;
    }
    if (!a || !b) {
        once(!a && !b ? VideoBothWait : (!a ? VideoLeftWait : VideoRightWait));
        // Count requests for which a minimum alone would have advanced.
        const auto lagging = [](uint64_t p) {
            const auto left = uint32_t(p), right = uint32_t(p >> 32);
            return int32_t(right - left) >= 0 ? left : right;
        };
        if (int32_t(lagging(now) - lagging(v.start)) > 0) once(VideoFalseMinimum);
        return false;
    }
    if (v.active && v.last) {
        // Histogram of the slower link's progress between consecutive
        // confirmed video layouts. Includes inherited layers and cursor moves.
        const int32_t l = int32_t(uint32_t(now) - uint32_t(v.last));
        const int32_t r = int32_t(uint32_t(now >> 32) - uint32_t(v.last >> 32));
        const int32_t step = l < r ? l : r;
        if (step > 0)
            videoEvent(step == 1 ? VideoPeriod1 : step == 2 ? VideoPeriod2 :
                       step == 3 ? VideoPeriod3 : VideoPeriod4Plus);
    }
    v.last = v.active ? now : 0u;
    v.pending = false;
    videoEvent(VideoDone);
    return true;
}

static bool flushLatched(Dpu9State &st) {
    const uint32_t mask = st.pendingFlushMask | (st.dma45DetachPending ? dma45DetachMask(st) : 0u);
    if (mask) {
        if (!st.io.rdMdp) return false;
        const uint32_t pending = st.io.rdMdp(st.io.cookie, sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlFlush);
        if (pending & mask) return false;
    }
    return videoLatchedLocked(st);
}

// Routing alone neither arms a new frame nor retires the current scanout.
static void completeDma45DetachLocked(Dpu9State &st) {
    if (!st.dma45DetachPending) return;
    st.dma45DetachPending = false;
    st.usedPipeMask &= ~kDma45PipeMask;
    st.usedMrMask &= ~kDma45PipeMask;
    ++st.dma45Releases;
}

static void retireClearedSlotsLocked(Dpu9State &st, bool &wakeOut) {
    st.video = {};
    if (st.busy.clearAll()) wakeOut = true;
    st.blankPendingClear = false;
    completeDma45DetachLocked(st);
    st.usedPipeMask = st.usedMrMask = 0u;
    st.pendingFlushMask = 0u;
    st.pendingLayers = Dpu9State::kNoPresent;
}

static void completeLatchedCommitLocked(Dpu9State &st, bool &wakeOut) {
    if (st.blankPendingClear) {
        retireClearedSlotsLocked(st, wakeOut);
        return;
    }
    completeDma45DetachLocked(st);
    st.pendingFlushMask = 0u;
    if (st.pendingLayers != Dpu9State::kNoPresent) {
        st.usedPipeMask &= st.lastPlan.pipeMask;
        __atomic_fetch_add(&native_dpu9_layer_stats[1][st.pendingLayers], 1u, __ATOMIC_RELAXED);
        st.pendingLayers = Dpu9State::kNoPresent;
        if (st.busy.promoteArmedToShown()) wakeOut = true;
    }
}

static void initLmBlendStages(Dpu9State &st) {
    if (st.lmBlendInited) return;
    for (unsigned lm = 0; lm < st.topo.mixers && lm < 2u; ++lm) {
        const uint32_t base = sm8550_dpu9::lmBase(lm);
        for (unsigned stage = kLmBlendStageFirst; stage < kLmBlendStageEnd; ++stage) {
            const uint32_t off = base + kLmBlendBase + stage * kLmBlendStride;
            st.io.wrMdp(st.io.cookie, off + kLmBlendConstAlphaOff, kLmBlendConstPremul);
            st.io.wrMdp(st.io.cookie, off + kLmBlendOpOffset,
                        stage >= kLmBlendStagePremul ? kLmBlendOpPremul : kLmBlendOpOpaque);
        }
    }
    st.lmBlendInited = true;
}

static void applyBorderColor(Dpu9State &st, uint32_t argb, bool force) {
    if (!force && st.hasAppliedBg && st.appliedBg == argb) return;
    uint32_t c0 = 0u, c1 = 0u;
    packBorderColor(argb, c0, c1);
    for (unsigned lm = 0; lm < st.topo.mixers && lm < 2u; ++lm) {
        const uint32_t base = sm8550_dpu9::lmBase(lm);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kLmBorderColor0, c0);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kLmBorderColor1, c1);
    }
    st.appliedBg = argb;
    st.hasAppliedBg = true;
}

static void initPipeFromVig0Qos(Dpu9State &st, unsigned pipe) {
    if (pipe >= sm8550_dpu9::kPipeCount) return;
    const uint32_t bit = 1u << pipe;
    if (st.initedPipeMask & bit) return;
    const uint32_t base = sm8550_dpu9::ssppBase(pipe);
    const auto &q = st.vig0Qos;
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride1, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcStaticCtrl, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcErrorStatus, kUbwcErrClearBit);
    st.io.wrMdp(st.io.cookie, base + kSsppUbwcMetaErr, kUbwcErrClearBit);
    if (sm8550_dpu9::rm::isVig(pipe)) {
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCsc10Offset, 0u);
    }
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFetchConfig, q.fetchCfg ? q.fetchCfg : kDpuFetchCfgReset);
    st.io.wrMdp(st.io.cookie, base + kSsppDangerLut, q.dangerLut ? q.dangerLut : kSsppDangerLutDefault);
    st.io.wrMdp(st.io.cookie, base + kSsppSafeLut,   q.safeLut   ? q.safeLut   : kSsppSafeLutDefault);
    if (q.qosCtrl)   st.io.wrMdp(st.io.cookie, base + kSsppQosCtrl,   q.qosCtrl);
    if (q.creq0)     st.io.wrMdp(st.io.cookie, base + kSsppCreqLut0,  q.creq0);
    if (q.creq1)     st.io.wrMdp(st.io.cookie, base + kSsppCreqLut1,  q.creq1);
    if (q.cdpCntl)   st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCdpCntl, q.cdpCntl);
    if (q.clkCtrl)   st.io.wrMdp(st.io.cookie, base + kSsppClkCtrl,   q.clkCtrl);
    st.io.wrMdp(st.io.cookie, base + kSsppSysCache, q.sysCache);
    st.io.wrMdp(st.io.cookie, base + kSsppConstColor, 0u);
    st.io.wrMdp(st.io.cookie, base + kSsppExclRec, 0u);
    st.io.wrMdp(st.io.cookie, base + kSsppMultirectOp, 0u);
    st.initedPipeMask |= bit;
}

static void writeSwPixExtFull(Dpu9State &st, uint32_t base,
                              uint32_t peLr, uint32_t peTb, uint32_t reqSize,
                              uint32_t uvPeLr, uint32_t uvReqSize) {
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC0Lr,  peLr);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC0Tb,  peTb);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC0Req, reqSize);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC1Lr,  uvPeLr);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC1Tb,  peTb);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC1Req, uvReqSize);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC3Lr,  peLr);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC3Tb,  peTb);
    st.io.wrMdp(st.io.cookie, base + kSsppSwPixExtC3Req, reqSize);
}

static void observeAndClearPipeUbwcErrors(Dpu9State &st, unsigned pipe, bool record) {
    const uint32_t base = sm8550_dpu9::ssppBase(pipe);
    const uint32_t dataErr = st.io.rdMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcErrorStatus);
    const uint32_t metaErr = st.io.rdMdp(st.io.cookie, base + kSsppUbwcMetaErr);
    if (dataErr) {
        if (record) (void)st.ubwcErrors.observe(pipe, dataErr);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcErrorStatus, kUbwcErrClearBit);
    }
    if (metaErr) {
        if (record) {
            ++st.ubwcMetaErrors;
            (void)st.ubwcErrors.observe(pipe, metaErr);
        }
        st.io.wrMdp(st.io.cookie, base + kSsppUbwcMetaErr, kUbwcErrClearBit);
    }
}

static void resetPipeUbwcState(Dpu9State &st, unsigned pipe) {
    const uint32_t base = sm8550_dpu9::ssppBase(pipe);
    observeAndClearPipeUbwcErrors(st, pipe, (st.ubwcPipeMask & (1u << pipe)) != 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcStaticCtrl, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFetchConfig,
                st.vig0Qos.fetchCfg ? st.vig0Qos.fetchCfg : kDpuFetchCfgReset);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc2Addr, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc3Addr, 0u);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride1, 0u);
    st.ubwcPipeMask &= ~(1u << pipe);
}

enum class PlanMode { Query, Submit, Reuse };

static uint64_t fetchCapacity(const native_dpu::LayerDesc &layer, PlanMode mode) {
    const auto &key = layer.surface;
    if (!layer.iova || key.pages > native_dpu::kMaxSlotPages) return 0u;
    uint64_t bytes = uint64_t(key.pages) * 4096u;
    if (!bytes) {
        if (key.iova || key.first || key.middle || key.last || key.anchorPa || key.mappingSerial) return 0u;
        // The boot framebuffer has no SMMU slot. Bound it by the board's
        // reserved splash region in dts/sheng.dts.
        if (layer.iova == 0xb8000000u && layer.format == native_dpu::kFmtBgra8 && !layer.ubwc.active)
            return 0x02b00000u;
        // The family also queries prospective layouts before mapping. Only
        // canScanout may use the slot ceiling for a completely empty key.
        if (mode != PlanMode::Query) return 0u;
        bytes = uint64_t(native_dpu::kMaxSlotPages) * 4096u;
    } else if (key.iova != layer.iova) {
        return 0u;
    }
    return bytes <= (1ull << 32) - layer.iova ? bytes : 0u;
}

struct QseedHorizontal {
    uint32_t step, srcX, srcW, reqW, peLr;
    int64_t pipeInit;
    int32_t availLeft, availRight, preload;
};

// Called after allocation has clipped the output to a nonempty mixer slice.
// The fetch limit applies to the actual per-pipe span including filter taps.
static QseedHorizontal qseedHorizontal(const sm8550_dpu9::rm::Assign &a,
                                       const native_dpu::LayerDesc &L) {
    const bool yuv = L.video.enabled();
    const uint32_t outW = uint32_t(a.ox1 - a.ox0);
    // Multi-LM split QSEED4 v3.2 math (ported verbatim from caihong PadDpuScanout.inc:2588-2703):
    // computes exact pixel-center initial phase and SW_PIX_EXT overfetch across LM0/LM1 seam.
    const uint32_t stepX = static_cast<uint32_t>((uint64_t(L.geom.sw) << 21) / L.geom.dw);
    const int64_t gInitX = ((int64_t(stepX) - (1LL << 21)) >> 1) + 0x4000LL;

    const uint32_t m0 = uint32_t(a.ox0) - L.geom.dx;
    const uint32_t m1 = uint32_t(a.ox1) - L.geom.dx;
    const int64_t p0 = gInitX + int64_t(m0) * int64_t(stepX);
    int64_t relX0s = p0 >> 21;
    if (relX0s < 0) relX0s = 0;
    if (relX0s >= int64_t(L.geom.sw)) relX0s = int64_t(L.geom.sw) - 1;
    if (yuv) relX0s &= ~1LL;
    const uint32_t relX0 = static_cast<uint32_t>(relX0s);

    const int64_t pEnd = gInitX + int64_t(m1 - 1u) * int64_t(stepX);
    int64_t relX1s = (pEnd >> 21) + 1;
    if (relX1s <= relX0s) relX1s = relX0s + 1;
    if (yuv) relX1s = (relX1s + 1) & ~1LL;
    if (relX1s > int64_t(L.geom.sw)) relX1s = int64_t(L.geom.sw);
    const uint32_t relX1 = static_cast<uint32_t>(relX1s);

    const uint32_t srcX = L.geom.sx + relX0;
    const uint32_t srcW = relX1 - relX0;

    const int64_t pipeInitX = p0 - (int64_t(relX0) << 21);

    const int32_t leftExt = qseedLeftExt(pipeInitX, 5);
    const int32_t rightExt = qseedRightExt(pipeInitX, outW, stepX, srcW, 5);
    const int32_t availLeft = static_cast<int32_t>(relX0);
    const int32_t availRight = static_cast<int32_t>(L.geom.sw - relX1);
    int32_t leftFtch = (leftExt > 0) ? (leftExt < availLeft ? leftExt : availLeft) : leftExt;
    int32_t rightFtch = (rightExt > 0) ? (rightExt < availRight ? rightExt : availRight) : rightExt;
    if (leftFtch < -int32_t(srcW - 1u)) leftFtch = -int32_t(srcW - 1u);
    if (rightFtch < -int32_t(srcW - 1u)) rightFtch = -int32_t(srcW - 1u);
    if (int32_t(srcW) + leftFtch + rightFtch < 1) { leftFtch = 0; rightFtch = 0; }
    const uint32_t reqW = static_cast<uint32_t>(int32_t(srcW) + leftFtch + rightFtch);
    const uint32_t peLr = ((static_cast<uint32_t>(rightFtch) & 0xffu) << 24) |
           ((static_cast<uint32_t>(leftFtch) & 0xffu) << 8);
    return {stepX, srcX, srcW, reqW, peLr, pipeInitX, availLeft, availRight, leftFtch - leftExt + 12};
}

static bool withinLineLimits(const native_dpu::LayerDesc *layers, unsigned count,
                             const sm8550_dpu9::rm::Plan &plan) {
    constexpr auto limit = sm8550_dpu9::kMaxSsppLineWidth;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &a = plan.items[i];
        if (a.layer >= count || a.ox0 >= a.ox1 || uint32_t(a.ox1 - a.ox0) > limit) return false;
        const auto &l = layers[a.layer];
        if (!l.active || !l.geom.dw || a.ox0 < l.geom.dx || a.ox1 - l.geom.dx > l.geom.dw) return false;
        // The filter clamps overfetch to the crop. Narrow inputs always fit.
        if (l.geom.sw <= limit || (!l.geom.scaled() && !l.video.enabled())) continue;
        const auto h = qseedHorizontal(a, l);
        if (h.srcW > limit || h.reqW > limit) return false;
    }
    return true;
}

static bool validateAndPlan(const Dpu9State &st, const native_dpu::LayerDesc *layers,
                            uint32_t layerCount, PlanMode mode, sm8550_dpu9::rm::Plan &outPlan) {
    outPlan = {};
    if (!st.started || layerCount > native_dpu::kMaxLayers) return false;
    if (layerCount == 0u) return true;
    if (!layers) return false;

    bool active[sm8550_dpu9::kMaxLayers]{};
    sm8550_dpu9::Geometry geom[sm8550_dpu9::kMaxLayers]{};
    sm8550_dpu9::Video vid[sm8550_dpu9::kMaxLayers]{};
    sm8550_dpu9::rm::LayerCaps caps[sm8550_dpu9::kMaxLayers]{};
    unsigned anyActive = 0u;

    for (unsigned l = 0; l < layerCount; ++l) {
        const auto &L = layers[l];
        if (!L.active) continue;
        ++anyActive;
        active[l] = true;
        geom[l] = {L.geom.sx, L.geom.sy, L.geom.sw, L.geom.sh,
                   L.geom.dx, L.geom.dy, L.geom.dw, L.geom.dh};
        const uint64_t capacity = fetchCapacity(L, mode);
        const uint64_t right = uint64_t(L.geom.sx) + L.geom.sw;
        const uint64_t bottom = uint64_t(L.geom.sy) + L.geom.sh;
        if (!capacity || !L.geom.sw || !L.geom.sh) return false;
        if (L.video.enabled()) {
            if (L.ubwc.active || !native_dpu::isVideoFormat(L.format)) return false;
            const auto &v = L.video;
            const bool ten = L.format == native_dpu::kFmtP010Video || L.format == native_dpu::kFmtP010Full;
            const uint64_t row = right * (ten ? 2u : 1u);
            if (v.tenBit != ten || ((L.geom.sx | L.geom.sy | L.geom.sw | L.geom.sh) & 1u) ||
                ((v.yBase | v.uvBase) & 63u) || ((v.yPitch | v.uvPitch) & 15u) ||
                v.yPitch > 0xffffu || v.uvPitch > 0xffffu || row > v.yPitch || row > v.uvPitch ||
                v.bytes > capacity || v.yBase + bottom * v.yPitch > v.uvBase ||
                v.uvBase + (bottom / 2u) * v.uvPitch > v.bytes)
                return false;
            vid[l] = {L.video.yBase, L.video.uvBase, L.video.yPitch, L.video.uvPitch,
                      L.video.bytes, L.video.matrix, L.video.tenBit, L.video.fullRange, L.video.transfer};
        } else {
            sm8550_dpu9::PixelFormat pf{};
            if (!sm8550_dpu9::decodePixelFormat(L.format, 0u, st.defaultBgraFmt, st.defaultBgraPat, pf))
                return false;
            if (L.ubwc.active) {
                if (!st.ubwcReady || pf.isFp16 || pf.is10Bit || L.ubwc.totalBytes > capacity) return false;
                if (!sm8550_dpu9::ubwcCovers(L.ubwc.totalBytes, L.ubwc.pixelOffset,
                                             L.ubwc.pixelPitch, L.ubwc.flagPitch, right, bottom))
                    return false;
            } else {
                if (!L.stride || L.stride > 0xffffu || (L.stride & 3u) ||
                    right * pf.bpp > L.stride || bottom * L.stride > capacity)
                    return false;
            }
            caps[l].mrEligible = L.mrEligible && !L.ubwc.active && !pf.isFp16 && !geom[l].scaled() && L.transfer == 0u;
        }
    }
    if (!anyActive) return true; // zero active layers -> border background fill
    if (mode == PlanMode::Reuse) {
        outPlan = st.lastPlan;
    } else {
        const bool allowDma45 = !dpUsesDma45();
        if (!sm8550_dpu9::rm::allocate(st.topo, active, geom, vid, caps, allowDma45, true, outPlan, st.srcSplit))
            return false;
    }
    if (gDpScalerHeld && (outPlan.pipeMask & kDpScalerPipes)) return false;
    return withinLineLimits(layers, layerCount, outPlan);
}

#if defined(NATIVE_DPU_HAS_CURSOR_POSITION)
static const sm8550_dpu9::rm::Assign *cursorPositionUpdate(
        const Dpu9State &st, const native_dpu::LayerDesc *layers,
        const native_dpu::FetchLayout &fl, const sm8550_dpu9::rm::Plan &plan) {
    const auto &prev = st.lastPlan;
#if defined(NATIVE_DPU_HAS_DEDICATED_CURSOR)
    const unsigned idx = fl.cursorMovedFrom(st.lastLayout, 3u) ? 3u : 1u;
    if (idx == 1u && !fl.cursorMovedFrom(st.lastLayout)) return nullptr;
#else
    const unsigned idx = 1u;
    if (!fl.cursorMovedFrom(st.lastLayout)) return nullptr;
#endif
    if (fl.geom[idx].sx || fl.geom[idx].sy ||
        (fl.format[idx] != native_dpu::kFmtBgra8 && fl.format[idx] != 0x26424741u) ||
        !st.lmBlendInited || !st.hasAppliedBg || st.appliedBg != fl.background ||
        plan.count != prev.count || plan.activeMask != prev.activeMask ||
        plan.pipeMask != prev.pipeMask || plan.pipeMask != st.usedPipeMask ||
        (plan.pipeMask & ~st.initedPipeMask) || (plan.pipeMask & kDma45PipeMask) ||
        plan.usesMr || prev.usesMr || st.usedMrMask) return nullptr;

    for (unsigned l = 0; l < native_dpu::kMaxLayers; ++l) {
        if (!fl.active[l]) continue;
        const auto &key = layers[l].surface, &old = st.lastSurface[l];
        if (!key.first || !key.mappingSerial || key.iova != old.iova || key.pages != old.pages ||
            key.mappingSerial != old.mappingSerial || key.anchorPa != old.anchorPa ||
            key.first != old.first || key.middle != old.middle || key.last != old.last ||
            layers[l].mrEligible != st.lastMrEligible[l]) return nullptr;
    }

    const sm8550_dpu9::rm::Assign *cursor = nullptr;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &a = plan.items[i], &b = prev.items[i];
        if (a.pipe != b.pipe || a.slice != b.slice || a.layer != b.layer || a.stage != b.stage ||
            a.rect || b.rect || a.mrMode != sm8550_dpu9::rm::kSolo || a.mrMode != b.mrMode ||
            bool(st.ubwcPipeMask & (1u << a.pipe)) != fl.ubwc[a.layer].active) return nullptr;
        if (a.layer == idx) {
            if (cursor || sm8550_dpu9::rm::isVig(a.pipe) ||
                uint32_t(a.ox1 - a.ox0) != fl.geom[idx].dw || uint32_t(a.oy1 - a.oy0) != fl.geom[idx].dh ||
                a.ox1 - a.ox0 != b.ox1 - b.ox0 || a.oy1 - a.oy0 != b.oy1 - b.oy0) return nullptr;
            cursor = &a;
        } else if (a.ox0 != b.ox0 || a.ox1 != b.ox1 || a.oy0 != b.oy0 || a.oy1 != b.oy1) {
            return nullptr;
        }
    }
    return cursor;
}
#endif

static void programRec0Position(Dpu9State &st, const sm8550_dpu9::rm::Assign &a) {
    const uint32_t x = uint32_t(a.ox0) - pairX0(st, a.slice);
    st.io.wrMdp(st.io.cookie, sm8550_dpu9::ssppBase(a.pipe) + sm8550_dpu9::kSsppOutXy,
                (uint32_t(a.oy0) << 16) | x);
}

static void programPipeAddresses(Dpu9State &st, const sm8550_dpu9::rm::Assign &a,
                                 const native_dpu::LayerDesc &L, bool pipeHasMr) {
    const uint32_t base = sm8550_dpu9::ssppBase(a.pipe);
    if (a.rect == 1u) {
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc1Addr, L.iova);
        return;
    }
    if (L.video.enabled()) {
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc0Addr, L.iova + L.video.yBase);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc1Addr, L.iova + L.video.uvBase);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc2Addr, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc3Addr, 0u);
    } else if (L.ubwc.active) {
        // UBWC 4.0: SRC0 = compressed pixel payload, SRC2 = metadata flag buffer.
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc0Addr, L.iova + L.ubwc.pixelOffset);
        if (!pipeHasMr) st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc1Addr, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc2Addr, L.iova);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc3Addr, 0u);
    } else {
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc0Addr, L.iova);
        if (!pipeHasMr) st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc1Addr, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc2Addr, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc3Addr, 0u);
    }
}

static void programPipeRec0(Dpu9State &st, const sm8550_dpu9::rm::Assign &a,
                            const native_dpu::LayerDesc &L, bool pipeHasMr) {
    initPipeFromVig0Qos(st, a.pipe);

    const uint32_t base = sm8550_dpu9::ssppBase(a.pipe);
    const uint32_t pBit = 1u << a.pipe;
    const bool isVig = sm8550_dpu9::rm::isVig(a.pipe);
    const bool yuv = L.video.enabled();
    const bool geomScaled = L.geom.scaled();
    const bool scaled = isVig && (geomScaled || yuv);

    const uint32_t outW = uint32_t(a.ox1 - a.ox0);
    const uint32_t outH = uint32_t(a.oy1 - a.oy0);

    uint32_t srcX = L.geom.sx + (uint32_t(a.ox0) - L.geom.dx);
    const uint32_t srcY = L.geom.sy;
    uint32_t srcW = outW;
    const uint32_t srcH = L.geom.sh;

    uint32_t stepX = 1u << 21, stepY = 1u << 21;
    uint32_t initX = 0u, initY = 0u;
    uint32_t peLr = 0u, peTb = 0u, reqW = srcW, reqH = srcH;
    uint32_t preloadX = 4u, preloadY = 2u;
    uint32_t uvPhaseX = 0u, uvPhaseY = 0u, uvPeLr = 0u, uvSize = 0u, uvLoadX = 0u, uvLoadY = 0u;

    if (scaled) {
        const auto horizontal = qseedHorizontal(a, L);
        stepX = horizontal.step;
        srcX = horizontal.srcX;
        srcW = horizontal.srcW;
        reqW = horizontal.reqW;
        peLr = horizontal.peLr;
        const int64_t pipeInitX = horizontal.pipeInit;
        const int32_t availLeft = horizontal.availLeft;
        const int32_t availRight = horizontal.availRight;
        stepY = static_cast<uint32_t>((uint64_t(L.geom.sh) << 21) / L.geom.dh);
        const int64_t gInitY = ((int64_t(stepY) - (1LL << 21)) >> 1) + 0x4000LL;
        initX = static_cast<uint32_t>(pipeInitX & 0x1fffffLL);
        initY = static_cast<uint32_t>(gInitY & 0x1fffffLL);
        const int32_t topExt = qseedLeftExt(gInitY, 1);
        peTb = 0u;
        reqH = srcH;

        int32_t plX = horizontal.preload;
        int32_t plY = -topExt + 4;
        if (plX < 1) plX = 1;
        if (plX > 127) plX = 127;
        if (plY < 1) plY = 1;
        if (plY > 127) plY = 127;
        preloadX = static_cast<uint32_t>(plX);
        preloadY = static_cast<uint32_t>(plY);

        if (yuv) {
            const int64_t ux = (pipeInitX >> 1) - (1LL << 19);
            const int64_t uy = (gInitY >> 1) - (1LL << 19);
            uvPhaseX = static_cast<uint32_t>(ux) & 0x1fffffu;
            uvPhaseY = static_cast<uint32_t>(uy) & 0x1fffffu;
            const int32_t le = qseedLeftExt(ux, 5);
            const int32_t re = qseedRightExt(ux, outW, stepX / 2u, srcW / 2u, 5);
            const int32_t qLeft = le < 0 ? 0 : (le < availLeft / 2 ? le : availLeft / 2);
            const int32_t qRight = re < 0 ? 0 : (re < availRight / 2 ? re : availRight / 2);
            uvPeLr = (static_cast<uint32_t>(qLeft) << 8) | (static_cast<uint32_t>(qRight) << 24);
            uvSize = ((srcH / 2u) << 16) | (srcW / 2u + static_cast<uint32_t>(qLeft + qRight));
            int32_t ulX = 12 + qLeft - le;
            int32_t ulY = 4 - qseedLeftExt(uy, 1);
            if (ulX < 1) ulX = 1;
            if (ulX > 127) ulX = 127;
            if (ulY < 1) ulY = 1;
            if (ulY > 127) ulY = 127;
            uvLoadX = static_cast<uint32_t>(ulX);
            uvLoadY = static_cast<uint32_t>(ulY);
        }
    }

    const uint32_t srcPacked = (srcH << 16) | srcW;
    const uint32_t dstPacked = (outH << 16) | outW;
    const uint32_t reqPacked = (reqH << 16) | reqW;
    const uint32_t imgW = L.geom.sx + L.geom.sw;
    const uint32_t imgH = L.geom.sy + L.geom.sh;

    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcSize,    srcPacked);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcImgSize, (imgH << 16) | imgW);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcXy,      (srcY << 16) | srcX);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppOutSize,    dstPacked);
    programRec0Position(st, a);

    // Apply VIG0 opModeBase ONLY to VIG0..3 (matching PadDpuScanout.inc:2397 & QcomDpu9FuxiScanout.cpp:555);
    // DMA0..5 start from 0u | kMdpOpPeOverride so VIG-only bits never leak onto overlay/cursor DMA pipes.
    uint32_t opMode = (isVig ? st.vig0Qos.opModeBase : 0u) | kMdpOpPeOverride;
    bool isDx = false;

    if (yuv) {
        if (st.ubwcPipeMask & pBit) resetPipeUbwcState(st, a.pipe);
        const sm8550_dpu9::Video v{L.video.yBase, L.video.uvBase, L.video.yPitch, L.video.uvPitch,
                                   L.video.bytes, L.video.matrix, L.video.tenBit, L.video.fullRange, L.video.transfer};
        isDx = v.ten;
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcFormat, sm8550_dpu9::encodeVideoSrcFormat(v));
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcUnpackPat, kSsppVideoUnpackPat);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride0, (v.uvPitch << 16) | (v.yPitch & 0xffffu));
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride1, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcStaticCtrl, 0u);
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFetchConfig,
                    st.vig0Qos.fetchCfg ? st.vig0Qos.fetchCfg : kDpuFetchCfgReset);

        // Complete CSC10 programming: coeff[0..4], preClamp[0..2], postClamp[0..2], preBias[0..2], postBias[0..2], opMode.
        const auto csc = sm8550_dpu9::encodeCsc10Regs(v);
        for (unsigned j = 0; j < 5u; ++j)
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCsc10CoeffBase + j * 4u, csc.coeff[j]);
        for (unsigned j = 0; j < 3u; ++j) {
            st.io.wrMdp(st.io.cookie, base + kSsppCsc10PreClamp  + j * 4u, csc.preClamp[j]);
            st.io.wrMdp(st.io.cookie, base + kSsppCsc10PostClamp + j * 4u, csc.postClamp[j]);
            st.io.wrMdp(st.io.cookie, base + kSsppCsc10PreBias   + j * 4u, csc.preBias[j]);
            st.io.wrMdp(st.io.cookie, base + kSsppCsc10PostBias  + j * 4u, csc.postBias[j]);
        }
        st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCsc10Offset, csc.opMode);
        st.cscPipeMask |= pBit;

        if (st.cpPipeMask & pBit) {
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, 0u);
            st.cpPipeMask &= ~pBit;
        }
    } else {
        if (isVig && (st.cscPipeMask & pBit)) {
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCsc10Offset, 0u);
            st.cscPipeMask &= ~pBit;
        }
        sm8550_dpu9::PixelFormat pf{};
        (void)sm8550_dpu9::decodePixelFormat(L.format, 0u, st.defaultBgraFmt, st.defaultBgraPat, pf);
        isDx = pf.is10Bit || pf.isFp16;

        if (L.ubwc.active) {
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride0, L.ubwc.pixelPitch);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride1, L.ubwc.flagPitch);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcFormat, pf.srcFormat | kUbwcFetchMode);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcUnpackPat, kUbwcBgraUnpackWzyx);
            const bool scaledUbwcStats = isVig && scaled;
            if (scaledUbwcStats) {
                st.io.wrMdp(st.io.cookie, base + kSsppUbwcStatsCtrl, 0u);
            }
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppUbwcStaticCtrl,
                        kUbwcStaticCtrlRgb40 | (scaledUbwcStats ? (1u << 24) : 0u));
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFetchConfig,
                        encodeMainlineFetchConfig(st.ubwc.highestBankBit));
            opMode |= kMdpOpBwcEn;
            const bool wasUbwc = (st.ubwcPipeMask & pBit) != 0u;
            st.ubwcPipeMask |= pBit;
            observeAndClearPipeUbwcErrors(st, a.pipe, wasUbwc);
            if (st.cpPipeMask & pBit) {
                st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, 0u);
                st.cpPipeMask &= ~pBit;
            }
        } else {
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcFormat, pf.srcFormat);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcUnpackPat, pf.unpackPattern);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride0, L.stride & 0xffffu);
            if (st.ubwcPipeMask & pBit) {
                resetPipeUbwcState(st, a.pipe);
            }
            const auto srcTr = static_cast<sm8550_dpu9::Transfer>(L.transfer);
            const uint32_t fpOp = pf.isFp16 ? sm8550_dpu9::fp16OpMode(srcTr, sm8550_dpu9::Transfer::Sdr) : 0u;
            if (fpOp || (st.cpPipeMask & pBit)) {
                st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, fpOp);
                if (fpOp) st.cpPipeMask |= pBit;
                else st.cpPipeMask &= ~pBit;
            }
        }
    }

    // Program SW_PIX_EXT (required with PE_OVERRIDE on every active pipe) and VIG QSEED4.
    if (isVig) {
        if (scaled) {
            writeSwPixExtFull(st, base, peLr, peTb, reqPacked,
                              yuv ? uvPeLr : peLr, yuv ? uvSize : reqPacked);
            const uint32_t preloadReg = ((yuv ? uvLoadY : preloadY) << 24) |
                                        ((yuv ? uvLoadX : preloadX) << 16) |
                                        (preloadY << 8) | preloadX;
            st.io.wrMdp(st.io.cookie, base + kQseed4InitPhaseX,   initX & 0x1fffffu);
            st.io.wrMdp(st.io.cookie, base + kQseed4InitPhaseY,   initY & 0x1fffffu);
            st.io.wrMdp(st.io.cookie, base + kQseed4InitPhaseUVX, yuv ? uvPhaseX : (initX & 0x1fffffu));
            st.io.wrMdp(st.io.cookie, base + kQseed4InitPhaseUVY, yuv ? uvPhaseY : (initY & 0x1fffffu));
            st.io.wrMdp(st.io.cookie, base + kQseed4PhaseStepX,   stepX & 0xffffffu);
            st.io.wrMdp(st.io.cookie, base + kQseed4PhaseStepY,   stepY & 0xffffffu);
            st.io.wrMdp(st.io.cookie, base + kQseed4PhaseStepUVX, yuv ? (stepX / 2u) : (stepX & 0xffffffu));
            st.io.wrMdp(st.io.cookie, base + kQseed4PhaseStepUVY, yuv ? (stepY / 2u) : (stepY & 0xffffffu));
            st.io.wrMdp(st.io.cookie, base + kQseed4Preload,      preloadReg);
            st.io.wrMdp(st.io.cookie, base + kQseed4SrcSizeY,     reqPacked);
            st.io.wrMdp(st.io.cookie, base + kQseed4SrcSizeUV,    yuv ? uvSize : reqPacked);
            st.io.wrMdp(st.io.cookie, base + kQseed4OutSize,      dstPacked);
            // EN | BIL(3)<<16 | NON_DX(BIT14) | YUV(BIT12 | UV_BIL(3)<<24) or RGB(ALPHA_EN(BIT10) | ALPHA_BIL(1)<<29)
            const uint32_t qOp = 1u | (3u << 16) | (isDx ? 0u : (1u << 14)) |
                                 (yuv ? ((1u << 12) | (3u << 24)) : ((1u << 10) | (1u << 29)));
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppQseed4OpMode, qOp);
            ++st.scaledFlips;
        } else {
            writeSwPixExtFull(st, base, 0u, 0u, srcPacked, 0u, srcPacked);
            st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppQseed4OpMode, 0u);
        }
    } else {
        writeSwPixExtFull(st, base, 0u, 0u, srcPacked, 0u, srcPacked);
    }

    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcOpMode, opMode);
    if (!pipeHasMr) {
        st.io.wrMdp(st.io.cookie, base + kSsppMultirectOp, 0u);
    }
    programPipeAddresses(st, a, L, pipeHasMr);
}

// SmartDMA v2.5 REC1 programming (PadDpuScanout.inc:2792-2816).
// MUST run after ALL REC0 items so YSTRIDE0[15:0] is already programmed.
static void programPipeRec1(Dpu9State &st, const sm8550_dpu9::rm::Assign &a,
                            const native_dpu::LayerDesc &L) {
    const uint32_t base = sm8550_dpu9::ssppBase(a.pipe);
    const uint32_t outX = uint32_t(a.ox0) - pairX0(st, a.slice);
    const uint32_t outW = uint32_t(a.ox1 - a.ox0);
    const uint32_t outH = uint32_t(a.oy1 - a.oy0);
    const uint32_t srcX = L.geom.sx + (uint32_t(a.ox0) - L.geom.dx);
    const uint32_t sz = (outH << 16) | outW;

    sm8550_dpu9::PixelFormat pf{};
    (void)sm8550_dpu9::decodePixelFormat(L.format, 0u, st.defaultBgraFmt, st.defaultBgraPat, pf);

    st.io.wrMdp(st.io.cookie, base + kSsppRec1OutSize,   sz);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1OutXy,     (uint32_t(a.oy0) << 16) | outX);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1SrcSize,   sz);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1SrcXy,     (L.geom.sy << 16) | srcX);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1SrcFormat, pf.srcFormat);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1UnpackPat, pf.unpackPattern);
    st.io.wrMdp(st.io.cookie, base + kSsppRec1SrcOpMode, kMdpOpPeOverride);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrc1Addr, L.iova);
    const uint32_t curYstride0 = st.io.rdMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride0);
    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppSrcYstride0,
                (curYstride0 & 0xffffu) | ((L.stride & 0xffffu) << 16));
    const uint32_t mrCtl = (a.mrMode == sm8550_dpu9::rm::kTimeMx) ? kMultirectTimeMx : kMultirectParallel;
    st.io.wrMdp(st.io.cookie, base + kSsppMultirectOp, mrCtl);
}

static void cleanupRemovedPipes(Dpu9State &st, uint32_t newPipeMask, uint32_t newMrMask,
                                bool dpActive, uint32_t &extraFlushMask) {
    for (unsigned pi = 0; pi < sm8550_dpu9::kPipeCount; ++pi) {
        if (sm8550_dpu9::rm::isDma45(pi) && dpActive) continue;
        const uint32_t bit = 1u << pi;
        if ((st.usedMrMask & bit) && !(newMrMask & bit)) {
            st.io.wrMdp(st.io.cookie, sm8550_dpu9::ssppBase(pi) + kSsppMultirectOp, 0u);
            extraFlushMask |= sm8550_dpu9::rm::ctlFlushBit(pi);
        }
        if ((st.usedPipeMask & bit) && !(newPipeMask & bit)) {
            const uint32_t base = sm8550_dpu9::ssppBase(pi);
            if (sm8550_dpu9::rm::isVig(pi)) {
                st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppQseed4OpMode, 0u);
                if (st.cscPipeMask & bit) {
                    st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppCsc10Offset, 0u);
                    st.cscPipeMask &= ~bit;
                }
            }
            if (st.cpPipeMask & bit) {
                st.io.wrMdp(st.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, 0u);
                st.cpPipeMask &= ~bit;
            }
            if (st.ubwcPipeMask & bit) {
                resetPipeUbwcState(st, pi);
            }
            extraFlushMask |= sm8550_dpu9::rm::ctlFlushBit(pi);
        }
    }
}

static void programCtl0Mixers(Dpu9State &st, const sm8550_dpu9::rm::Plan &plan,
                              bool blank, uint32_t bgArgb, uint32_t extraFlushMask, bool nextVideo = false) {
    const uint32_t ctl = sm8550_dpu9::ctlBase(0u);
    uint32_t fetchActive = 0u;
    uint32_t flushMask = kCtlFlushCtl | allLmFlushMask(st) | extraFlushMask;
    uint32_t ext[2][5] = {};
    for (unsigned s = 0; s < st.topo.mixers && s < 2u; ++s) {
        ext[s][0] = kCtlBorderEn; // Always enable border layer on LM0/LM1
    }

    if (!blank) {
        applyBorderColor(st, bgArgb, false);
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto &a = plan.items[i];
            if (a.slice >= 2u) continue;
            if (st.srcSplit && st.topo.mixers >= 2u) {
                // DPU_MIXER_SOURCESPLIT (SPLIT_LEFT_RIGHT = 1 in Linux dpu_hw_ctl.c):
                // SM8550 DPU 9.0 hardware couples LM_0 and LM_1 blend-stage crossbars, so every
                // active pipe in the srcSplit pair MUST be staged identically in BOTH ext[baseLm]
                // (LM_0) and ext[baseLm + 1u] (LM_1); each mixer clips to its own 1524-px half.
                const unsigned baseLm = (a.slice / 2u) * 2u;
                sm8550_dpu9::rm::encodeStage(a.pipe, a.rect, a.stage, ext[baseLm]);
                sm8550_dpu9::rm::encodeStage(a.pipe, a.rect, a.stage, ext[baseLm + 1u]);
            } else {
                // Non-srcSplit (!st.srcSplit): slice-isolated staging per mixer (ext[a.slice]).
                sm8550_dpu9::rm::encodeStage(a.pipe, a.rect, a.stage, ext[a.slice]);
            }
            fetchActive |= sm8550_dpu9::rm::fetchActiveBit(a.pipe);
            flushMask |= sm8550_dpu9::rm::ctlFlushBit(a.pipe);
        }
    } else {
        applyBorderColor(st, bgArgb, true);
    }

    for (unsigned s = 0; s < st.topo.mixers && s < 2u; ++s) {
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlLayer0    + s * 4u, ext[s][0]);
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlLayerExt0 + s * 4u, ext[s][1]);
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlLayerExt1 + s * 4u, ext[s][2]);
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlLayerExt2 + s * 4u, ext[s][3]);
        st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlLayerExt4 + s * 4u, ext[s][4]);
    }
    st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFetchPipeActive, fetchActive);
    st.io.barrier(st.io.cookie);
    st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFlush, flushMask);
    st.io.barrier(st.io.cookie);
    st.pendingFlushMask |= flushMask;
    armVideoLocked(st, nextVideo);
    st.lastCtl0L0 = ext[0][0];
    st.lastCtl0L1 = ext[1][0];
    const uint32_t lm0 = sm8550_dpu9::lmBase(0u);
    st.curLm0B3Op = st.io.rdMdp(st.io.cookie, lm0 + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset);
    st.curLm0B4Op = st.io.rdMdp(st.io.cookie, lm0 + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset);
    if (st.topo.mixers >= 2u) {
        const uint32_t lm1 = sm8550_dpu9::lmBase(1u);
        st.curLm1B3Op = st.io.rdMdp(st.io.cookie, lm1 + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset);
        st.curLm1B4Op = st.io.rdMdp(st.io.cookie, lm1 + kLmBlendBase + 4u * kLmBlendStride + kLmBlendOpOffset);
    } else {
        st.curLm1B3Op = 0u;
        st.curLm1B4Op = 0u;
    }
}

static bool dpu9Start(void *ctx, uint32_t width, uint32_t height, uint32_t hz) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return false;
    hwLock();

    st->topo = {
        width ? width : kShengPanelWidth,
        height ? height : kShengPanelHeight,
        kShengPanelMixers,
    };
    if (!st->topo.valid()) { hwUnlock(); return false; }

#ifndef SHENG_DPU9_HOST_TEST
    if (!st->io.rdMdp) {
        if (!gKernelMmio.mapAll()) { hwUnlock(); return false; }
        st->io = {&gKernelMmio, kRdMdss, kWrMdss, kRdMdp, kWrMdp, kRdDsi, kWrDsi, kNowAbs, kFdtHbb, kBarrier, kNsToAbs, kWriteDsiCmdDma, kDelayUs};
    }
#else
    if (!st->io.rdMdp) { hwUnlock(); return false; }
#endif

    // Configure global MDSS UBWC 4.0 decoder registers with readback verification
    // (mainline msm_mdss_6x_setup_ubwc: MDSS+0x144/0x150/0x154).
    const uint32_t decVer = st->io.rdMdss(st->io.cookie, kMdssUbwcDecHwVer);
    const uint32_t fdtHbb = st->io.fdtHbb ? st->io.fdtHbb(st->io.cookie) : 0u;
    const uint32_t hbb = (fdtHbb >= 14u && fdtHbb <= 16u) ? fdtHbb : sm8550_dpu9::kUbwcDefaultHbb;
    st->ubwc = {sm8550_dpu9::kUbwcVersion, hbb, sm8550_dpu9::kUbwcDefaultSwizzle,
                1u, 1u, sm8550_dpu9::kUbwcMinAccLength};
    st->ubwcErrors.reset();
    st->ubwcReady = false;
    st->ubwcPipeMask = 0u;
    st->cscPipeMask = 0u;
    st->cpPipeMask = 0u;
    st->usedPipeMask = 0x3u;   // UEFI boot scans on VIG0 + VIG1
    st->usedMrMask = 0u;
    st->initedPipeMask = 0x3u; // VIG0 + VIG1 are pre-initialized by UEFI
    st->lmBlendInited = false;
    st->hasAppliedBg = false;
    st->appliedBg = 0u;
    st->ubwcMetaErrors = 0u;
    st->ubwcDecVer = decVer;
    st->ubwcMdss144 = st->io.rdMdss(st->io.cookie, kMdssUbwcStaticReg);
    st->ubwcCtrl2 = st->io.rdMdss(st->io.cookie, kMdssUbwcCtrl2Reg);
    st->ubwcPred = st->io.rdMdss(st->io.cookie, kMdssUbwcPredModeReg);

    if (__atomic_load_n(&native_dpu9_ubwc_mode, __ATOMIC_ACQUIRE) > 0 && (decVer >> 24) == 0x40u) {
        const uint32_t bootRegs[3] = {st->ubwcMdss144, st->ubwcCtrl2, st->ubwcPred};
        const uint32_t targetRegs[3] = {
            encodeMainlineMdssUbwcStatic(st->ubwc.swizzle, hbb, true, true),
            mainlineUbwcCtrl2Tag(decVer),
            1u,
        };
        if (bootRegs[0] == targetRegs[0] && bootRegs[1] == targetRegs[1] && bootRegs[2] == targetRegs[2]) {
            st->ubwcReady = true;
        } else {
            st->io.wrMdss(st->io.cookie, kMdssUbwcStaticReg, targetRegs[0]);
            st->io.wrMdss(st->io.cookie, kMdssUbwcCtrl2Reg, targetRegs[1]);
            st->io.wrMdss(st->io.cookie, kMdssUbwcPredModeReg, targetRegs[2]);
            st->io.barrier(st->io.cookie);
            const uint32_t rb0 = st->io.rdMdss(st->io.cookie, kMdssUbwcStaticReg);
            const uint32_t rb1 = st->io.rdMdss(st->io.cookie, kMdssUbwcCtrl2Reg);
            const uint32_t rb2 = st->io.rdMdss(st->io.cookie, kMdssUbwcPredModeReg);
            if (rb0 == targetRegs[0] && rb1 == targetRegs[1] && rb2 == targetRegs[2]) {
                st->ubwcMdss144 = rb0;
                st->ubwcCtrl2 = rb1;
                st->ubwcPred = rb2;
                st->ubwcReady = true;
            } else {
                st->io.wrMdss(st->io.cookie, kMdssUbwcStaticReg, bootRegs[0]);
                st->io.wrMdss(st->io.cookie, kMdssUbwcCtrl2Reg, bootRegs[1]);
                st->io.wrMdss(st->io.cookie, kMdssUbwcPredModeReg, bootRegs[2]);
                st->io.barrier(st->io.cookie);
            }
        }
    }

    // Detect live UEFI DPU_MIXER_SOURCESPLIT (VIG1_OUT_XY.x == sliceWidth or LM1_OP_MODE BIT 31).
    const uint32_t vig0 = sm8550_dpu9::vigBase(0u);
    const uint32_t vig1 = sm8550_dpu9::vigBase(1u);
    const uint32_t lm0 = sm8550_dpu9::lmBase(0u);
    const uint32_t ctl0 = sm8550_dpu9::ctlBase(0u);
    const uint32_t vig1OutXy = st->io.rdMdp(st->io.cookie, vig1 + sm8550_dpu9::kSsppOutXy) & 0xffffu;
    const uint32_t lm0Op = st->io.rdMdp(st->io.cookie, lm0 + sm8550_dpu9::kLmOpMode);
    const uint32_t lm1Op = st->io.rdMdp(st->io.cookie, sm8550_dpu9::lmBase(1u) + sm8550_dpu9::kLmOpMode);
    st->bootLm0Op = lm0Op;
    st->bootLm1Op = lm1Op;
    st->bootLm0B3Op = st->io.rdMdp(st->io.cookie, lm0 + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset);
    st->bootLm0B3Const = st->io.rdMdp(st->io.cookie, lm0 + kLmBlendBase + 3u * kLmBlendStride + kLmBlendConstAlphaOff);
    st->bootVig1OutXy = vig1OutXy;
    st->bootCtl0L0 = st->io.rdMdp(st->io.cookie, ctl0 + sm8550_dpu9::kCtlLayer0);
    st->bootCtl0L1 = st->io.rdMdp(st->io.cookie, ctl0 + sm8550_dpu9::kCtlLayer0 + 4u);
    st->srcSplit = (st->topo.mixers >= 2u) &&
                   (vig1OutXy == st->topo.sliceWidth() || (lm1Op & (1u << 31)) != 0u);

    // Snapshot live UEFI VIG0 format and QoS/LUT/CDP/CLK once for initializing VIG2..3 and DMA0..5.
    // Enforce BGRA8888 with ALPHA_ENABLE (BIT 8, 0x000237ff): UEFI BGRX splash (e.g. 0x236ff, ALPHA_ENABLE=0)
    // would otherwise force fg_alpha=0xff on DMA overlays staged at LM_BLEND4=0x600 (opaque black box over L0).
    const uint32_t liveFmt = st->io.rdMdp(st->io.cookie, vig0 + sm8550_dpu9::kSsppSrcFormat) & ~(3u << 30);
    const uint32_t livePat = st->io.rdMdp(st->io.cookie, vig0 + sm8550_dpu9::kSsppSrcUnpackPat);
    const uint32_t liveOp  = st->io.rdMdp(st->io.cookie, vig0 + sm8550_dpu9::kSsppSrcOpMode);
    st->bootVig0Fmt = liveFmt;
    st->bootVig0Op = liveOp;
    st->defaultBgraFmt = (liveFmt && ((liveFmt & 0x3ffffu) == 0x237ffu)) ? liveFmt : 0x000237ffu;
    st->defaultBgraPat = livePat ? livePat : 0x03020001u;

    st->vig0Qos.fetchCfg   = st->io.rdMdp(st->io.cookie, vig0 + sm8550_dpu9::kSsppFetchConfig) & ~(7u << 18);
    st->vig0Qos.dangerLut  = st->io.rdMdp(st->io.cookie, vig0 + kSsppDangerLut);
    st->vig0Qos.safeLut    = st->io.rdMdp(st->io.cookie, vig0 + kSsppSafeLut);
    st->vig0Qos.qosCtrl    = st->io.rdMdp(st->io.cookie, vig0 + kSsppQosCtrl);
    st->vig0Qos.creq0      = st->io.rdMdp(st->io.cookie, vig0 + kSsppCreqLut0);
    st->vig0Qos.creq1      = st->io.rdMdp(st->io.cookie, vig0 + kSsppCreqLut1);
    st->vig0Qos.sysCache   = st->io.rdMdp(st->io.cookie, vig0 + kSsppSysCache);
    st->vig0Qos.cdpCntl    = st->io.rdMdp(st->io.cookie, vig0 + sm8550_dpu9::kSsppCdpCntl);
    st->vig0Qos.clkCtrl    = st->io.rdMdp(st->io.cookie, vig0 + kSsppClkCtrl);
    st->vig0Qos.opModeBase = liveOp & ~(kMdpOpBwcEn | kMdpOpFlipLr | kMdpOpFlipUd | kMdpOpSolidFill | kMdpOpPeOverride);
    for (unsigned v = 0; v < sm8550_dpu9::kVigCount; ++v) {
        st->qseedOpSaved[v] = st->io.rdMdp(st->io.cookie, sm8550_dpu9::vigBase(v) + sm8550_dpu9::kSsppQseed4OpMode);
    }

    st->refreshHz = refreshModeForHz(hz) ? hz : kShengDefaultHz;
    st->started = true;
    st->blanked = false;
    st->hasLayout = false;
    st->video = {};
    st->pendingFlushMask = 0u;
    st->pendingLayers = Dpu9State::kNoPresent;
    st->blankPendingClear = false;
    st->dma45DetachPending = false;
    markPccForRestart();
    syncPccDiag();
    syncUbwcDiag();
    hwUnlock();
    return true;
}

static void dpu9Stop(void *ctx) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return;
    hwLock();
    st->started = false;
    st->hasLayout = false;
    st->ubwcReady = false;
    st->lmBlendInited = false;
    st->hasAppliedBg = false;
    st->ubwcPipeMask = 0u;
    st->cscPipeMask = 0u;
    st->cpPipeMask = 0u;
    st->usedPipeMask = 0u;
    st->usedMrMask = 0u;
    st->initedPipeMask = 0u;
    st->curLm0B3Op = st->curLm0B4Op = 0u;
    st->curLm1B3Op = st->curLm1B4Op = 0u;
    bool wake = false;
    retireClearedSlotsLocked(*st, wake);
    syncUbwcDiag();
    hwUnlock();
    if (wake) notifyGpuScanoutReleased();
}

static bool dpu9CanScanout(void *ctx, const native_dpu::LayerDesc *layers, uint32_t layerCount) {
    auto *st = static_cast<const Dpu9State *>(ctx);
    if (!st) return false;
    hwLock();
    sm8550_dpu9::rm::Plan plan{};
    const bool ok = validateAndPlan(*st, layers, layerCount, PlanMode::Query, plan);
    hwUnlock();
    return ok;
}

static bool dpu9PresentWithBackground(void *ctx, const native_dpu::LayerDesc *layers,
                                      uint32_t layerCount, uint32_t backgroundArgb,
                                      bool fastFlip, uint64_t *outLatchHint) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st || layerCount > native_dpu::kMaxLayers || (layerCount && !layers)) return false;
    bool wakeReleased = false;
    hwLock();
    if (!st->started) { hwUnlock(); return false; }

    // Never overwrite an unlatched staged, blank, or split-video flush: if hardware has already
    // latched it, promote/retire it first; otherwise keep the in-flight scanout protected.
    if (st->pendingFlushMask || st->dma45DetachPending || st->video.pending) {
        if (!flushLatched(*st)) {
            hwUnlock();
            return false;
        }
        completeLatchedCommitLocked(*st, wakeReleased);
    }

    const native_dpu::FetchLayout fl = native_dpu::FetchLayout::fromLayers(layers, layerCount, backgroundArgb);
    const bool dpActive = dpUsesDma45();
    const bool mayReuse = fastFlip && st->hasLayout && !st->blanked &&
                          !(st->lastPlan.usesDma45 && dpActive);
    const bool reusePlan = mayReuse && fl.matches(st->lastLayout);

    sm8550_dpu9::rm::Plan plan{};
    if (!validateAndPlan(*st, layers, layerCount, reusePlan ? PlanMode::Reuse : PlanMode::Submit, plan)) {
        hwUnlock();
        if (wakeReleased) notifyGpuScanoutReleased();
        return false;
    }

    const sm8550_dpu9::rm::Assign *move = nullptr;
#if defined(NATIVE_DPU_HAS_CURSOR_POSITION)
    if (mayReuse && !reusePlan) move = cursorPositionUpdate(*st, layers, fl, plan);
#endif
    initLmBlendStages(*st);

    // Arm scanout-busy tracking across ALL active scanout layers' physical anchors
    // (including unscaled linear 'BGRA', in-place '&BGA', UBWC companion, scaled, and video)
    // so dpu9ScanoutBusy always prevents Adreno 740 from overwriting top-left LM_0 tiles mid-scanout.
    native_dpu::SurfaceKey keys[native_dpu::kMaxLayers]{};
    uint32_t keyCount = 0u;
    unsigned activeLayers = 0u;
    bool nextVideo = false;
    bool anyUbwc = false;
    for (unsigned l = 0; l < layerCount && l < native_dpu::kMaxLayers; ++l) {
        if (!layers || !layers[l].active) continue;
#if defined(NATIVE_DPU_HAS_CURSOR_POSITION)
        st->lastSurface[l] = layers[l].surface;
        st->lastMrEligible[l] = layers[l].mrEligible;
#endif
        ++activeLayers;
        if (layers[l].video.enabled()) nextVideo = true;
        if (layers[l].ubwc.active) anyUbwc = true;
        if (layers[l].surface.first || layers[l].surface.anchorPa) {
            keys[keyCount++] = layers[l].surface;
        }
    }
    if (keyCount == 0u) {
        // Zero-key present (0-layer border fill or directToBoot() boot-FB scanout) releases all user surfaces.
        if (st->busy.clearAll()) wakeReleased = true;
    } else {
        st->busy.arm(keys, keyCount);
    }
    st->blankPendingClear = false;
    st->io.barrier(st->io.cookie);

    if (reusePlan || move) {
        uint32_t flushMask = applyPendingPcc();
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto &a = plan.items[i];
            if (a.rect != 0u) continue;
            if (reusePlan) {
                const bool pipeHasMr = (plan.mrPipeMask & (1u << a.pipe)) != 0u;
                programPipeAddresses(*st, a, layers[a.layer], pipeHasMr);
            } else if (move == &a) {
                programRec0Position(*st, a);
            }
            if (layers[a.layer].ubwc.active) {
                observeAndClearPipeUbwcErrors(*st, a.pipe, true);
            }
            if (reusePlan || move == &a) flushMask |= sm8550_dpu9::rm::ctlFlushBit(a.pipe);
        }
        for (unsigned i = 0; reusePlan && i < plan.count; ++i) {
            const auto &a = plan.items[i];
            if (a.rect != 1u) continue;
            programPipeAddresses(*st, a, layers[a.layer], true);
            flushMask |= sm8550_dpu9::rm::ctlFlushBit(a.pipe);
        }
        const uint32_t ctl = sm8550_dpu9::ctlBase(0u);
        st->io.barrier(st->io.cookie);
        st->io.wrMdp(st->io.cookie, ctl + sm8550_dpu9::kCtlFlush, flushMask);
        st->io.barrier(st->io.cookie);
        st->pendingFlushMask = flushMask;
        armVideoLocked(*st, nextVideo);
        ++st->fastFlips;
    } else {
        uint32_t extraFlush = 0u;
        cleanupRemovedPipes(*st, plan.pipeMask, plan.mrPipeMask, dpActive, extraFlush);
        extraFlush |= applyPendingPcc();

        // Pass 1: program all REC0 items (VIG + DMA) so YSTRIDE0[15:0] is finalized first.
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto &a = plan.items[i];
            if (a.rect != 0u) continue;
            const bool pipeHasMr = (plan.mrPipeMask & (1u << a.pipe)) != 0u;
            programPipeRec0(*st, a, layers[a.layer], pipeHasMr);
        }
        // Pass 2: program all SmartDMA v2.5 REC1 items (updates YSTRIDE0[31:16] + REC1_* + MULTIRECT_OP).
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto &a = plan.items[i];
            if (a.rect != 1u) continue;
            programPipeRec1(*st, a, layers[a.layer]);
        }

        programCtl0Mixers(*st, plan, plan.count == 0u, backgroundArgb, extraFlush, nextVideo);
        // A pipe removed by this present still belongs to CTL_0 until routing latches.
        st->usedPipeMask = plan.pipeMask | (st->usedPipeMask & (kDma45PipeMask | kDpScalerPipes));
        st->usedMrMask = plan.mrPipeMask;
        ++st->fullPrograms;
    }
    if (!reusePlan) {
        st->lastPlan = plan;
        st->lastLayout = fl;
        st->hasLayout = (plan.count != 0u);
    }

    if (anyUbwc) ++st->ubwcFlips;
    st->blanked = false;
    ++st->presents;
    st->pendingLayers = activeLayers;
    __atomic_fetch_add(&native_dpu9_layer_stats[0][activeLayers], 1u, __ATOMIC_RELAXED);
    if (outLatchHint && st->io.nowAbs) *outLatchHint = st->io.nowAbs(st->io.cookie);
    syncUbwcDiag();
    hwUnlock();
    if (wakeReleased) notifyGpuScanoutReleased();
    return true;
}

static bool dpu9Present(void *ctx, const native_dpu::LayerDesc *layers,
                        uint32_t layerCount, bool fastFlip, uint64_t *outLatchHint) {
    return dpu9PresentWithBackground(ctx, layers, layerCount, 0u, fastFlip, outLatchHint);
}

static bool dpu9Blank(void *ctx, bool blankOn) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return false;
    bool wake = false;
    hwLock();
    if (!st->started) { hwUnlock(); return false; }
    if (blankOn) {
        if (st->blanked) {
            if (st->blankPendingClear && flushLatched(*st)) {
                retireClearedSlotsLocked(*st, wake);
            }
            syncUbwcDiag();
            hwUnlock();
            if (wake) notifyGpuScanoutReleased();
            return true;
        }
        if (st->pendingFlushMask || st->dma45DetachPending || st->video.pending) {
            if (!flushLatched(*st)) {
                hwUnlock();
                return false;
            }
            completeLatchedCommitLocked(*st, wake);
        }
        st->pendingLayers = Dpu9State::kNoPresent;
        const sm8550_dpu9::rm::Plan empty{};
        uint32_t extraFlush = 0u;
        cleanupRemovedPipes(*st, 0u, 0u, dpUsesDma45(), extraFlush);
        programCtl0Mixers(*st, empty, true, 0u, extraFlush, false);
        st->lastPlan = empty;
        st->usedPipeMask &= kDma45PipeMask;
        st->usedMrMask = 0u;
        st->hasLayout = false;
        st->blanked = true;
        st->blankPendingClear = true;
        if (flushLatched(*st)) {
            retireClearedSlotsLocked(*st, wake);
        }
    } else {
        st->blanked = false;
        st->hasLayout = false;
    }
    syncUbwcDiag();
    hwUnlock();
    if (wake) notifyGpuScanoutReleased();
    return true;
}

static bool dpu9PollLatched(void *ctx, uint64_t *outConfirmAbs) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return false;
    bool wake = false;
    hwLock();
    if (!st->started) { hwUnlock(); return false; }
    const bool hadPending = (st->pendingFlushMask != 0u || st->dma45DetachPending ||
                             st->blankPendingClear || st->video.pending ||
                             st->pendingLayers != Dpu9State::kNoPresent);
    if (!flushLatched(*st)) {
        hwUnlock();
        return false;
    }
    if (hadPending) {
        completeLatchedCommitLocked(*st, wake);
        ++st->latches;
    }
    if (outConfirmAbs && st->io.nowAbs) *outConfirmAbs = st->io.nowAbs(st->io.cookie);
    syncUbwcDiag();
    hwUnlock();
    if (wake) notifyGpuScanoutReleased();
    return true;
}

static uint64_t dpu9FrameCounters(void *ctx) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return 0u;
    hwLock();
    uint64_t fc = 0u;
    if (st->started && !st->blanked && st->io.rdMdp) {
        fc = readFramePairLocked(*st);
    }
    hwUnlock();
    return fc;
}

static uint32_t dpu9FrameCounter(void *ctx) {
    const uint64_t pair = dpu9FrameCounters(ctx);
    const uint32_t a = uint32_t(pair), b = uint32_t(pair >> 32);
    return int32_t(b - a) >= 0 ? a : b;
}

static void dpu9ReserveScanout(void *ctx, const native_dpu::SurfaceKey *keys, uint32_t count) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return;
    hwLock();
    const bool wake = (!keys || count == 0u) &&
                      (__atomic_load_n(&st->busy.prepCount, __ATOMIC_ACQUIRE) != 0u);
    st->busy.setPreparing(keys, count);
    hwUnlock();
    if (wake) notifyGpuScanoutReleased();
}

static bool dpu9ScanoutBusy(void *ctx, uint64_t surfaceKey) {
    auto *st = static_cast<const Dpu9State *>(ctx);
    return st && st->busy.isBusy(surfaceKey);
}

static void dpu9ScanoutReleased(void *ctx) {
    (void)ctx;
    notifyGpuScanoutReleased();
}

static uint32_t dpu9ActiveScanoutKeys(void *ctx, native_dpu::SurfaceKey *outKeys, uint32_t maxKeys) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return 0u;
    hwLock();
    const uint32_t n = st->busy.copyActive(outKeys, maxKeys);
    hwUnlock();
    return n;
}

static void refreshSpin() {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

static uint64_t refreshBudgetAbs(const Dpu9State &st, uint64_t ns) {
    return st.io.nsToAbs ? st.io.nsToAbs(st.io.cookie, ns) : ns;
}

static bool refreshElapsed(const Dpu9State &st, uint64_t start, uint64_t budgetNs) {
    if (!st.io.nowAbs) return false;
    const uint64_t now = st.io.nowAbs(st.io.cookie);
    const uint64_t budget = refreshBudgetAbs(st, budgetNs);
    return now >= start && (now - start) >= budget;
}

static bool refreshWaitLineLocked(const Dpu9State &st) {
    const uint64_t start = st.io.nowAbs ? st.io.nowAbs(st.io.cookie) : 0u;
    for (unsigned spins = 0u; spins < 20000000u; ++spins) {
        const uint32_t line = st.io.rdMdp(st.io.cookie, sm8550_dpu9::kIntf1Base + kIntfLineCount);
        if (line >= kRefreshFirstLine && line <= kRefreshLastLine) return true;
        if (refreshElapsed(st, start, 50000000ull)) return false;
        refreshSpin();
    }
    return false;
}

static bool refreshWaitFrameEdgeLocked(const Dpu9State &st, uint64_t startFrame) {
    const uint64_t start = st.io.nowAbs ? st.io.nowAbs(st.io.cookie) : 0u;
    for (unsigned spins = 0u; spins < 20000000u; ++spins) {
        const uint64_t pair = readFramePairLocked(st);
        if (pair && pair != startFrame) return true;
        if (refreshElapsed(st, start, 50000000ull)) return false;
        refreshSpin();
    }
    return false;
}

static bool refreshDelayLocked(const Dpu9State &st, uint64_t ns) {
    if (!st.io.nowAbs) return true;
    const uint64_t start = st.io.nowAbs(st.io.cookie);
    for (unsigned spins = 0u; spins < 20000000u; ++spins) {
        if (refreshElapsed(st, start, ns)) return true;
        refreshSpin();
    }
    return false;
}

static bool refreshWaitFlushClearLocked(const Dpu9State &st, uint32_t ctl, uint64_t budgetNs) {
    const uint64_t start = st.io.nowAbs ? st.io.nowAbs(st.io.cookie) : 0u;
    for (unsigned spins = 0u; spins < 20000000u; ++spins) {
        if (!(st.io.rdMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFlush) & kCtlFlushIntfSummary)) return true;
        if (refreshElapsed(st, start, budgetNs)) return false;
        refreshSpin();
    }
    return false;
}

// Self-contained video-mode Dual-DSI high-speed batched DCS long-write TX under hwLock(),
// mirroring Linux msm_dsi_host_cmd_tx() / dsi_cmd_dma_tx() on DSI 6G v2.7 (REG_SHIFT=4).
static int dpu9PanelFrcSendSequenceLocked(Dpu9State &st, const uint8_t (*cmds)[2], unsigned count) {
    if (!st.io.rdDsi || !st.io.wrDsi) return -1;
    if (!st.io.writeDsiCmdDma) {
#if defined(SHENG_DPU9_HOST_TEST)
        return 0;
#else
        return -1;
#endif
    }
    uint8_t packets[64]{};
    size_t used = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        const uint8_t payload[2] = {cmds[i][0], cmds[i][1]};
        const size_t n = dpu9PackDsiPacket(0u, kMipiDsiDcsLongWrite, payload, 2u,
                                           i + 1u == count, packets + used, sizeof(packets) - used);
        if (!n) return -2;
        used += n;
    }
    uint32_t pa32 = 0u;
    const uint32_t bytes = static_cast<uint32_t>(used);
    if (!st.io.writeDsiCmdDma(st.io.cookie, packets, bytes, &pa32) || !pa32) return -1;

    const unsigned links = st.topo.mixers >= 2u ? 2u : 1u;
    uint32_t savedDmaCtl[2] = {0u, 0u};
    uint32_t savedCtrl[2] = {0u, 0u};
    uint32_t savedTrig[2] = {0u, 0u};
    for (unsigned i = 0u; i < links; ++i) {
        savedDmaCtl[i] = st.io.rdDsi(st.io.cookie, i, kDsiCmdDmaCtrl);
        savedCtrl[i] = st.io.rdDsi(st.io.cookie, i, kDsiCtrl);
        savedTrig[i] = st.io.rdDsi(st.io.cookie, i, kDsiTrigCtrl);
        st.io.wrDsi(st.io.cookie, i, kDsiCmdDmaCtrl,
                    (savedDmaCtl[i] & ~kDsiCmdDmaBroadcastEn & ~kDsiCmdDmaLowPower) | kDsiCmdDmaFromFb);
        st.io.wrDsi(st.io.cookie, i, kDsiCtrl, savedCtrl[i] | kDsiCtrlEnable | kDsiCtrlCmdModeEn);
        st.io.wrDsi(st.io.cookie, i, kDsiTrigCtrl, savedTrig[i] | kDsiTrigBlockDmaWithinFrame);
        const uint32_t intr = st.io.rdDsi(st.io.cookie, i, kDsiIntrCtrl);
        st.io.wrDsi(st.io.cookie, i, kDsiIntrCtrl,
                    dpu9DsiIntrClearWord(intr, kDsiIrqCmdDmaDone | kDsiIrqVideoDone));
    }
    if (st.io.barrier) st.io.barrier(st.io.cookie);
    for (int i = int(links) - 1; i >= 0; --i) {
        const unsigned li = static_cast<unsigned>(i);
        if (st.io.rdDsi(st.io.cookie, li, kDsiStatus0) & kDsiStatus0VidBusy) {
            st.io.wrDsi(st.io.cookie, li, kDsiVideoDmaSchedCtrl,
                        kDsiDmaScheduleEnable | kShengDmaScheduleLine);
        }
        st.io.wrDsi(st.io.cookie, li, kDsiDmaBase, pa32);
        st.io.wrDsi(st.io.cookie, li, kDsiDmaLen, bytes);
        st.io.wrDsi(st.io.cookie, li, kDsiTrigDma, 1u);
    }
    if (st.io.barrier) st.io.barrier(st.io.cookie);

    bool done[2] = {false, links < 2u};
    for (unsigned poll = 0u; poll < 200u && !(done[0] && done[1]); ++poll) {
        for (unsigned i = 0u; i < links; ++i) {
            if (done[i]) continue;
            const uint32_t intr = st.io.rdDsi(st.io.cookie, i, kDsiIntrCtrl);
            if (intr & kDsiIrqCmdDmaDone) {
                st.io.wrDsi(st.io.cookie, i, kDsiIntrCtrl,
                            dpu9DsiIntrClearWord(intr, kDsiIrqCmdDmaDone));
                done[i] = true;
            }
        }
        if (done[0] && done[1]) break;
        if (st.io.delayUs) st.io.delayUs(st.io.cookie, poll < 40u ? 50u : 1000u);
    }

    for (unsigned i = 0u; i < links; ++i) {
        st.io.wrDsi(st.io.cookie, i, kDsiVideoDmaSchedCtrl, 0u);
        st.io.wrDsi(st.io.cookie, i, kDsiTrigCtrl, savedTrig[i]);
        st.io.wrDsi(st.io.cookie, i, kDsiCtrl, savedCtrl[i]);
        st.io.wrDsi(st.io.cookie, i, kDsiCmdDmaCtrl, savedDmaCtl[i]);
    }
    if (st.io.barrier) st.io.barrier(st.io.cookie);
    return (done[0] && done[1]) ? 0 : -3;
}

static int dpu9PanelFrcPreLocked(Dpu9State &st, uint32_t oldHz, uint32_t newHz) {
    if (oldHz != 60u || newHz == 120u) return 0;
    static const uint8_t cmds[3][2] = {{0xffu, 0x10u}, {0xfbu, 0x01u}, {0xb2u, 0x80u}};
    return dpu9PanelFrcSendSequenceLocked(st, cmds, 3u);
}

static int dpu9PanelFrcPostLocked(Dpu9State &st, uint32_t hz) {
    uint8_t b2 = 0x00u, b3 = 0x00u;
    if (hz == 60u || hz == 120u) {
        b2 = 0x91u;
        b3 = 0x40u;
    } else if (hz == 30u || hz == 48u || hz == 50u || hz == 90u) {
        b2 = 0x00u;
        b3 = 0x80u;
    }
    const uint8_t cmds[3][2] = {{0xffu, 0x10u}, {0xb2u, b2}, {0xb3u, b3}};
    return dpu9PanelFrcSendSequenceLocked(st, cmds, 3u);
}

struct RefreshLatch {
    bool pending;
    uint64_t frame0;
    uint32_t ctl;
    unsigned links;
    bool preCalled;
    int preRc;
};

static uint32_t dpu9SwitchRefreshLocked(Dpu9State &st, const RefreshMode &target, uint32_t oldHz,
                                        bool frcGroupChanged, RefreshLatch &latch) {
    latch = {};
    if (!st.io.rdMdp || !st.io.wrMdp || !st.io.rdDsi || !st.io.wrDsi) return 2u;
    const uint32_t ctl = sm8550_dpu9::ctlBase(0u);
    const bool dual = st.topo.mixers >= 2u;
    const unsigned links = dual ? 2u : 1u;

    const uint64_t flushStart = st.io.nowAbs ? st.io.nowAbs(st.io.cookie) : 0u;
    for (unsigned spins = 0u; spins < 20000000u; ++spins) {
        if (st.io.rdMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFlush) == 0u) break;
        if (refreshElapsed(st, flushStart, 50000000ull)) return 4u;
        refreshSpin();
    }
    if (st.io.rdMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFlush) != 0u) return 4u;

    const uint32_t base1 = sm8550_dpu9::kIntf1Base;
    const uint32_t hsync = st.io.rdMdp(st.io.cookie, base1 + kIntfHsyncCtl);
    const uint32_t currentHtotal = hsync >> 16;
    const uint32_t period = st.io.rdMdp(st.io.cookie, base1 + kIntfVsyncPeriod);
    if (!currentHtotal || !period || period % currentHtotal) return 5u;
    const uint32_t currentVtotal = period / currentHtotal;
    if (!refreshModeForTiming(currentHtotal, currentVtotal)) return 5u;
    for (unsigned l = 0u; l < links; ++l) {
        const uint32_t total = st.io.rdDsi(st.io.cookie, l, kDsiTotal);
        if (((total & 0xffffu) + 1u) != currentHtotal || ((total >> 16) + 1u) != currentVtotal) return 5u;
    }
    if (dual) {
        const uint32_t h2 = st.io.rdMdp(st.io.cookie, sm8550_dpu9::kIntf2Base + kIntfHsyncCtl) >> 16;
        const uint32_t p2 = st.io.rdMdp(st.io.cookie, sm8550_dpu9::kIntf2Base + kIntfVsyncPeriod);
        if (h2 != currentHtotal || p2 != period) return 5u;
    }
    if (currentHtotal == target.htotal && currentVtotal == target.vtotal) return 0u;

    if (!refreshWaitLineLocked(st)) return 6u;
    uint64_t frame0 = readFramePairLocked(st);

    if (frcGroupChanged && oldHz == 60u && target.hz != 120u) {
        latch.preCalled = true;
        latch.preRc = dpu9PanelFrcPreLocked(st, oldHz, target.hz);
        if (!refreshWaitFrameEdgeLocked(st, frame0)) return 7u;
        if (!refreshWaitLineLocked(st)) return 6u;
        frame0 = readFramePairLocked(st);
    }

    uint32_t dsiActiveH[2]{}, dsiActiveV[2]{}, dsiTotal[2]{}, dsiActiveHsync[2]{}, dsiVsyncHpos[2]{}, dsiVsyncVpos[2]{};
    for (unsigned l = 0u; l < links; ++l) {
        dsiActiveH[l] = st.io.rdDsi(st.io.cookie, l, kDsiActiveH);
        dsiActiveV[l] = st.io.rdDsi(st.io.cookie, l, kDsiActiveV);
        dsiTotal[l] = st.io.rdDsi(st.io.cookie, l, kDsiTotal);
        dsiActiveHsync[l] = st.io.rdDsi(st.io.cookie, l, kDsiActiveHsync);
        dsiVsyncHpos[l] = st.io.rdDsi(st.io.cookie, l, kDsiVsyncHpos);
        dsiVsyncVpos[l] = st.io.rdDsi(st.io.cookie, l, kDsiVsyncVpos);
        if (((dsiTotal[l] & 0xffffu) + 1u) != currentHtotal || ((dsiTotal[l] >> 16) + 1u) != currentVtotal) {
            for (unsigned c = 0u; c < l; ++c) {
                st.io.wrDsi(st.io.cookie, c, kDsiTimingFlush, 0u);
                st.io.wrDsi(st.io.cookie, c, kDsiTimingDb, 0u);
            }
            return 5u;
        }
        st.io.wrDsi(st.io.cookie, l, kDsiTimingDb, 1u);
        if (st.io.barrier) st.io.barrier(st.io.cookie);
        st.io.wrDsi(st.io.cookie, l, kDsiActiveH, dsiActiveH[l]);
        st.io.wrDsi(st.io.cookie, l, kDsiActiveV, dsiActiveV[l]);
        st.io.wrDsi(st.io.cookie, l, kDsiTotal, ((target.vtotal - 1u) << 16) | (target.htotal - 1u));
        st.io.wrDsi(st.io.cookie, l, kDsiActiveHsync, dsiActiveHsync[l]);
        st.io.wrDsi(st.io.cookie, l, kDsiVsyncHpos, dsiVsyncHpos[l]);
        st.io.wrDsi(st.io.cookie, l, kDsiVsyncVpos, dsiVsyncVpos[l]);
        st.io.wrDsi(st.io.cookie, l, kDsiTimingFlush, 1u);
    }

    for (unsigned i = 0u; i < links; ++i) {
        const uint32_t base = i ? sm8550_dpu9::kIntf2Base : sm8550_dpu9::kIntf1Base;
        const uint32_t savedHsync = st.io.rdMdp(st.io.cookie, base + kIntfHsyncCtl);
        const uint32_t savedPeriod = st.io.rdMdp(st.io.cookie, base + kIntfVsyncPeriod);
        if ((savedHsync >> 16) != currentHtotal || savedPeriod != period) {
            for (unsigned l = 0u; l < links; ++l) {
                st.io.wrDsi(st.io.cookie, l, kDsiTimingFlush, 0u);
                st.io.wrDsi(st.io.cookie, l, kDsiTimingDb, 0u);
            }
            return 5u;
        }
    }
    const uint32_t vsyncPulse = kShengVsyncWidth * target.htotal;
    const uint32_t displayVStart = kShengVblankLines * target.htotal;
    const uint32_t displayVEnd = (kShengPanelHeight + kShengVblankLines) * target.htotal - 1u;
    const uint32_t progFetchStart = (target.vtotal - 1u) * target.htotal + 1u;
    for (unsigned i = 0u; i < links; ++i) {
        const uint32_t base = i ? sm8550_dpu9::kIntf2Base : sm8550_dpu9::kIntf1Base;
        const uint32_t savedHsync = st.io.rdMdp(st.io.cookie, base + kIntfHsyncCtl);
        st.io.wrMdp(st.io.cookie, base + kIntfHsyncCtl, (target.htotal << 16) | (savedHsync & 0xffffu));
        st.io.wrMdp(st.io.cookie, base + kIntfVsyncPeriod, target.vtotal * target.htotal);
        st.io.wrMdp(st.io.cookie, base + kIntfVsyncPulseWidth, vsyncPulse);
        st.io.wrMdp(st.io.cookie, base + kIntfDisplayVStart, displayVStart);
        st.io.wrMdp(st.io.cookie, base + kIntfDisplayVEnd, displayVEnd);
        st.io.wrMdp(st.io.cookie, base + kIntfProgFetchStart, progFetchStart);
    }
    if (st.io.barrier) st.io.barrier(st.io.cookie);
    st.io.wrMdp(st.io.cookie, ctl + kCtlIntfFlush, dual ? ((1u << 1) | (1u << 2)) : (1u << 1));
    st.io.wrMdp(st.io.cookie, ctl + sm8550_dpu9::kCtlFlush, kCtlFlushIntfSummary);
    if (st.io.barrier) st.io.barrier(st.io.cookie);
    latch.pending = true;
    latch.frame0 = frame0;
    latch.ctl = ctl;
    latch.links = links;
    return 0u;
}

static uint32_t dpu9FinishRefreshLocked(Dpu9State &st, const RefreshLatch &latch) {
    if (!latch.pending) return 0u;
    bool ok = true;
    if (!refreshWaitFrameEdgeLocked(st, latch.frame0)) ok = false;
    if (ok && !refreshWaitFlushClearLocked(st, latch.ctl, 50000000ull)) ok = false;
    if (ok && !refreshDelayLocked(st, 2000000ull)) ok = false;
    for (unsigned l = 0u; l < latch.links; ++l) {
        st.io.wrDsi(st.io.cookie, l, kDsiTimingDb, 0u);
    }
    if (st.io.barrier) st.io.barrier(st.io.cookie);
    if (!ok) return 7u;
    st.refreshLastPeriod = st.io.rdMdp(st.io.cookie, sm8550_dpu9::kIntf1Base + kIntfVsyncPeriod);
    st.refreshLastDsiTotal = st.io.rdDsi(st.io.cookie, 0u, kDsiTotal);
    return 0u;
}

static void syncRefreshDiagLocked(const Dpu9State &st) {
    native_dpu9_refresh_diag[0] = st.refreshSwitches + st.refreshFailures;
    native_dpu9_refresh_diag[1] = st.refreshSwitches;
    native_dpu9_refresh_diag[2] = st.refreshFailures;
    native_dpu9_refresh_diag[3] = st.refreshLastErr;
    native_dpu9_refresh_diag[4] = st.refreshLastHz;
    native_dpu9_refresh_diag[5] = st.refreshLastPeriod;
    native_dpu9_refresh_diag[6] = st.refreshLastDsiTotal;
    native_dpu9_refresh_diag[7] = st.refreshHz;
    native_dpu9_refresh_diag[8] = st.refreshFrcOk;
    native_dpu9_refresh_diag[9] = st.refreshFrcFail;
    native_dpu9_refresh_diag[10] = st.refreshFrcLastErr;
}

static bool dpu9SetRefreshRate(void *ctx, uint32_t hz) {
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st) return false;
    hwLock();
    const RefreshMode *target = refreshModeForHz(hz);
    const bool allowed = st->started && !st->blanked && target != nullptr;
    const uint32_t oldHz = st->refreshHz;
    if (!allowed) {
        ++st->refreshFailures;
        st->refreshLastErr = 1u;
        st->refreshLastHz = hz;
        syncRefreshDiagLocked(*st);
        hwUnlock();
        return false;
    }

    const bool switching = hz != oldHz;
    const bool frcGroupChanged = switching && refreshFrcGroup(oldHz) != refreshFrcGroup(hz);
    bool ok = true;
    uint32_t err = 0u;
    RefreshLatch latch{};
    int postRc = 0;
    bool postCalled = false;
    if (switching) {
        err = dpu9SwitchRefreshLocked(*st, *target, oldHz, frcGroupChanged, latch);
        ok = (err == 0u);
    }
    if (ok && frcGroupChanged) {
        postCalled = true;
        postRc = dpu9PanelFrcPostLocked(*st, hz);
    }
    if (ok && latch.pending) {
        err = dpu9FinishRefreshLocked(*st, latch);
        ok = (err == 0u);
    }
    const bool currentMatchesOld = st->refreshHz == oldHz;
    if (ok) {
        if (switching && currentMatchesOld) ++st->refreshSwitches;
        st->refreshHz = hz;
    } else {
        ++st->refreshFailures;
    }
    st->refreshLastErr = ok ? 0u : (err ? err : 8u);
    st->refreshLastHz = hz;
    if (latch.preCalled) {
        if (latch.preRc == 0) ++st->refreshFrcOk;
        else {
            ++st->refreshFrcFail;
            st->refreshFrcLastErr = latch.preRc < 0 ? uint32_t(-latch.preRc) : uint32_t(latch.preRc);
        }
    }
    if (postCalled) {
        if (postRc == 0) ++st->refreshFrcOk;
        else {
            ++st->refreshFrcFail;
            st->refreshFrcLastErr = postRc < 0 ? uint32_t(-postRc) : uint32_t(postRc);
        }
    }
    syncRefreshDiagLocked(*st);
    hwUnlock();

#if defined(SHENG_DPU9_HOST_TEST)
    if (ok && switching) sheng_touch_refresh_changed();
#else
    if (ok && switching && &sheng_touch_refresh_changed) {
        sheng_touch_refresh_changed();
    }
#endif
    return ok;
}

static uint32_t dpu9GetRefreshRate(void *ctx) {
    auto *st = static_cast<const Dpu9State *>(ctx);
    return st ? st->refreshHz : kShengDefaultHz;
}

static bool dpu9ScheduleVfpDcs(void *ctx, const uint8_t *packet, uint32_t length, uint32_t flags) {
    (void)flags;
    auto *st = static_cast<Dpu9State *>(ctx);
    if (!st || !st->started || !packet || !length || length > 256u) return false;
    const uint32_t sched = sm8550_dpu9::computeVfpDcsSchedule(kNt36532eVpw, kNt36532eVbp,
                                                              st->topo.height, !st->blanked);
    if (!sched) return false;
    for (unsigned d = 0; d < st->topo.mixers && d < 2u; ++d) {
        st->io.wrDsi(st->io.cookie, d, kDsiDmaSchedCtrl, sched);
    }
    st->io.barrier(st->io.cookie);
    st->lastDsiSched = sched;
    ++st->vfpDcsCount;
    return true;
}

const NativeDpuBackendOps gShengDpu9Ops = {
    native_dpu::kBackendAbiVersionV2,
    sizeof(NativeDpuBackendOps),
    native_dpu::kCapMultiLayer |
        native_dpu::kCapDefaultMultiLayer |
        native_dpu::kCapSmartDma |
        native_dpu::kCapQseed4 |
        native_dpu::kCapYuvNv12P010 |
        native_dpu::kCap10BitL10r |
        native_dpu::kCapFp16Rgha |
        native_dpu::kCapUbwcDirect |
        native_dpu::kCapUbwcCompanion |
        native_dpu::kCapFastFlip |
#if defined(NATIVE_DPU_HAS_CURSOR_POSITION)
        native_dpu::kCapCursorPosition |
#endif
#if defined(NATIVE_DPU_HAS_DEDICATED_CURSOR) && defined(SHENG_DPU_PHYSICAL_DISPLAY) && SHENG_DPU_PHYSICAL_DISPLAY
        native_dpu::kCapDedicatedCursor |
#endif
#if defined(NATIVE_DPU_HAS_VIDEO_CPU_STORE) && defined(SHENG_DPU_PHYSICAL_DISPLAY) && SHENG_DPU_PHYSICAL_DISPLAY
        native_dpu::kCapVideoCpuStore |
#endif
#if defined(NATIVE_DPU_HAS_OPAQUE_RGB_BASE)
        native_dpu::kCapOpaqueRgbBase |
#endif
#if defined(NATIVE_DPU_HAS_WAKE_COUNTERS)
        native_dpu::kCapWakeCounters |
#endif
        native_dpu::kCapSmmuLeafAudit |
        native_dpu::kCapDynamicRefresh |
        native_dpu::kCapVfpDcs,
    "sm8550-dpu9-sheng",
    &gDpu9,
    dpu9Start,
    dpu9Stop,
    dpu9CanScanout,
    dpu9Present,
    dpu9Blank,
    dpu9PollLatched,
    // Delegate per-surface producer fence waiting to NativeLegacyDisplay's OPT-E1
    // native_adreno_surface_fence() path (with lock-free ring-done fallback and IRQ wakes).
    nullptr,
    dpu9ScanoutBusy,
    dpu9ScanoutReleased,
    dpu9ActiveScanoutKeys,
    dpu9SetRefreshRate,
    dpu9GetRefreshRate,
    dpu9ScheduleVfpDcs,
    dpu9PresentWithBackground,
    dpu9FrameCounter,
    dpu9ReserveScanout,
    native_dpu::kDefaultSlotMaskMultiDpSafe, // slots 0..3 & 8..11 (preserves DP slots 4..7 and WB slot 12)
    native_dpu::kMaxLayers,
};

} // namespace

#if defined(NATIVE_DPU_HAS_WAKE_COUNTERS)
extern "C" uint64_t native_dpu_wake_counters(const NativeDpuBackendOps *ops) {
    return ops == &gShengDpu9Ops ? dpu9FrameCounters(ops->context) : 0ull;
}
#endif

// Fixed-size UBWC surface/companion registry (128 entries, never evicts an active entry mid-stream;
// direct entries are refcounted; companion descriptors support both legacy unowned "UBWC" and
// UniXNU-sheng#335 owner/generation-isolated "UBWP"/"UBWR"/"UBWI"/"UBWQ" state transitions).
namespace {
constexpr unsigned kUbwcMaxEntries  = 128u;
constexpr unsigned kScanoutMaxSlots = 16u;

struct UbwcRegistryEntry {
    uint64_t physical = 0u;
    void *compDesc = nullptr;
    uint32_t totalBytes = 0u;
    uint32_t pixelOffset = 0u;
    uint32_t pixelPitch = 0u;
    uint32_t flagPitch = 0u;
    uint32_t users = 0u;
    uint64_t compGen = 0u;
    uint64_t ownerId = 0u;
    bool ready = true;
    uint64_t compPa = 0u;
};

UbwcRegistryEntry gUbwcEntries[kUbwcMaxEntries];
uint64_t gScanoutSlotPa[kScanoutMaxSlots];
uint32_t gUbwcEntryCount = 0u;
#ifndef SHENG_DPU9_HOST_TEST
IOLock *gUbwcLock = nullptr;

void ubwcLock() {
    if (!gUbwcLock) return;
    IOLockLock(gUbwcLock);
}
void ubwcUnlock() {
    if (!gUbwcLock) return;
    IOLockUnlock(gUbwcLock);
}
#else
void *gHostUbwcCookie = nullptr;
void (*gHostUbwcLock)(void *cookie) = nullptr;
void (*gHostUbwcUnlock)(void *cookie) = nullptr;
void (*gHostUbwcRetain)(void *cookie, void *comp_desc) = nullptr;
void (*gHostUbwcRelease)(void *cookie, void *comp_desc) = nullptr;
using HostCompPaFn = uint64_t (*)(void *);
using HostCompRefFn = void (*)(void *);
using HostCompPrepareFn = bool (*)(void *);
HostCompPaFn gHostCompPaFn = nullptr;
HostCompRefFn gHostCompRetainFn = nullptr;
HostCompRefFn gHostCompReleaseFn = nullptr;
HostCompPrepareFn gHostCompPrepareFn = nullptr;
void ubwcLock() { if (gHostUbwcLock) gHostUbwcLock(gHostUbwcCookie); }
void ubwcUnlock() { if (gHostUbwcUnlock) gHostUbwcUnlock(gHostUbwcCookie); }
#endif

void ubwcRetainComp(void *comp) {
    if (!comp) return;
#ifndef SHENG_DPU9_HOST_TEST
    static_cast<IOMemoryDescriptor *>(comp)->retain();
#else
    if (gHostCompRetainFn) gHostCompRetainFn(comp);
    else if (gHostUbwcRetain) gHostUbwcRetain(gHostUbwcCookie, comp);
#endif
}

void ubwcReleaseComp(void *comp) {
    if (!comp) return;
#ifndef SHENG_DPU9_HOST_TEST
    static_cast<IOMemoryDescriptor *>(comp)->release();
#else
    if (gHostCompReleaseFn) gHostCompReleaseFn(comp);
    else if (gHostUbwcRelease) gHostUbwcRelease(gHostUbwcCookie, comp);
#endif
}

bool ubwcQueryCompPa(void *comp, uint64_t *outPa) {
    if (!comp || !outPa) return false;
#ifdef SHENG_DPU9_HOST_TEST
    const uint64_t pa = gHostCompPaFn
        ? gHostCompPaFn(comp)
        : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(comp));
    if (pa == 0u) return false;
    *outPa = pa;
    return true;
#else
    IOByteCount seg0Len = 0;
    const uint64_t pa = static_cast<IOMemoryDescriptor *>(comp)->getPhysicalSegment(0, &seg0Len, kIOMemoryMapperNone);
    if (seg0Len == 0 || pa == 0u) return false;
    *outPa = pa;
    return true;
#endif
}

bool ubwcPrepareComp(void *comp) {
    if (!comp) return true;
#ifndef SHENG_DPU9_HOST_TEST
    return static_cast<IOMemoryDescriptor *>(comp)->prepare() == kIOReturnSuccess;
#else
    return !gHostCompPrepareFn || gHostCompPrepareFn(comp);
#endif
}

bool ubwcStoreEntry(uint64_t physical, void *compDesc, uint32_t totalBytes,
                    uint32_t pixelOffset, uint32_t pixelPitch, uint32_t flagPitch) {
    if (!physical || (physical & 4095u) ||
        !sm8550_dpu9::ubwcCovers(totalBytes, pixelOffset, pixelPitch, flagPitch, pixelPitch / 4u, 1u))
        return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    bool ok = false;
    uint64_t compPa = 0u;
    if (compDesc && !ubwcQueryCompPa(compDesc, &compPa)) return false;
    ubwcLock();
    int emptyIdx = -1;
    bool matched = false;
    for (unsigned i = 0; i < kUbwcMaxEntries; ++i) {
        auto &e = gUbwcEntries[i];
        if (!e.physical) {
            if (emptyIdx < 0) emptyIdx = int(i);
            continue;
        }
        if (e.physical != physical) {
            if (compDesc && (e.compDesc == compDesc || (compPa && e.compPa == compPa))) { matched = true; break; }
            continue;
        }
        matched = true;
        // Legacy unowned writes must never match, increment, or overwrite an owner-bound entry.
        if (e.ownerId == 0u && e.compDesc == compDesc && e.compPa == compPa && e.totalBytes == totalBytes &&
            e.pixelOffset == pixelOffset && e.pixelPitch == pixelPitch &&
            e.flagPitch == flagPitch && e.users != UINT32_MAX) {
            if (!e.compDesc) ++e.users;
            ok = true;
        }
        break;
    }
    if (!matched && emptyIdx >= 0) {
        if (compDesc) ubwcRetainComp(compDesc);
        auto &e = gUbwcEntries[emptyIdx];
        e = {physical, compDesc, totalBytes, pixelOffset, pixelPitch, flagPitch, 1u, 0u, 0u, true, compPa};
        ++gUbwcEntryCount;
        ok = true;
    }
    ubwcUnlock();
    return ok;
}

} // namespace

extern "C" {
// [0] registered (1=yes, 0=off, -1=failed), [1] presents, [2] fastFlips, [3] fullPrograms,
// [4] latches, [5] ubwcHbb, [6] ubwcErrorEvents, [7] vfpDcsCount
volatile int32_t native_dpu9_stats[8];
// [0] ready, [1] decVer, [2] mdss144, [3] ctrl2, [4] pred,
// [5] ubwcFlips, [6] uerrEvents, [7] lastErr, [8] regEntries, [9] hbb
volatile uint32_t native_dpu9_ubwc_diag[10];
volatile uint32_t native_dpu9_live_diag[16];
volatile uint32_t native_dpu9_lm1_diag[2];
#ifdef SHENG_DPU9_HOST_TEST
volatile int32_t native_dpu9_ubwc_mode = 2;
#else
volatile int32_t native_dpu9_ubwc_mode = 0;
#endif

int sheng_dpu9_set_matrix(uint32_t loc, const void *mat72) {
    native_dpu9_color_diag[0] = native_dpu9_color_diag[0] + 1u;
    native_dpu9_color_diag[2] = loc;
    const unsigned slot = (loc < kMaxMatrixLocs) ? loc : (kMaxMatrixLocs - 1u);
    if (!mat72) {
        gLocMask &= ~(1u << slot);
    } else {
        sm8550_dpu9::Matrix m{};
        memcpy(&m, mat72, sizeof(m));
        if (!sm8550_dpu9::validMatrix(m)) return 22;
        gLocAffine[slot] = {m, {0, 0, 0}};
        gLocMask |= 1u << slot;
    }
    return recomposeAndStagePcc();
}

int sheng_dpu9_get_matrix(uint32_t loc, void *mat72) {
    if (!mat72) return 22;
    const unsigned slot = (loc < kMaxMatrixLocs) ? loc : (kMaxMatrixLocs - 1u);
    if (gLocMask & (1u << slot))
        memcpy(mat72, &gLocAffine[slot].m, sizeof(sm8550_dpu9::Matrix));
    else
        memcpy(mat72, &sm8550_dpu9::kUnityMatrix, sizeof(sm8550_dpu9::Matrix));
    return 0;
}

int sheng_dpu9_set_swap_matrix(const void *mat120, uint32_t func, uint32_t flags) {
    native_dpu9_color_diag[1] = native_dpu9_color_diag[1] + 1u;
    native_dpu9_color_diag[3] = func;
    native_dpu9_color_diag[4] = flags;
    if (!mat120) {
        gSwapSet = false;
    } else {
        sm8550_dpu9::SwapMatrix sm{};
        memcpy(&sm, mat120, sizeof(sm));
        sm8550_dpu9::AffineMatrix aff{};
        if (!sm8550_dpu9::swapToAffine(sm, aff)) return 22;
        gSwapAffine = aff;
        gSwapSet = true;
    }
    return recomposeAndStagePcc();
}

int sheng_dpu9_set_pcc_gamma(int32_t enable) {
    __atomic_store_n(&native_dpu9_pcc_gamma, enable ? 1 : 0, __ATOMIC_RELEASE);
    return recomposeAndStagePcc();
}

int sheng_dpu9_set_pcc_mask(int32_t mask) {
    __atomic_store_n(&native_dpu9_pcc_mask, mask & 3, __ATOMIC_RELEASE);
    return recomposeAndStagePcc();
}

bool sheng_dpu9_dp_scaler(bool acquire) {
#ifndef SHENG_DPU9_HOST_TEST
    if (!gDpu9HwLock) return false;
#endif
    hwLock();
    if (acquire && (gDpScalerHeld || !gDpu9.started || (gDpu9.usedPipeMask & kDpScalerPipes))) {
        hwUnlock();
        return false;
    }
    gDpScalerHeld = acquire;
    gDpu9.initedPipeMask &= ~kDpScalerPipes;
    hwUnlock();
    return true;
}

void syncUbwcDiag(void) {
    native_dpu9_stats[1] = int32_t(gDpu9.presents);
    native_dpu9_stats[2] = int32_t(gDpu9.fastFlips);
    native_dpu9_stats[3] = int32_t(gDpu9.fullPrograms);
    native_dpu9_stats[4] = int32_t(gDpu9.latches);
    native_dpu9_stats[5] = int32_t(gDpu9.ubwc.highestBankBit);
    native_dpu9_stats[6] = int32_t(gDpu9.ubwcErrors.totalEvents);
    native_dpu9_stats[7] = int32_t(gDpu9.vfpDcsCount);
    native_dpu9_ubwc_diag[0] = gDpu9.ubwcReady ? 1u : 0u;
    native_dpu9_ubwc_diag[1] = gDpu9.ubwcDecVer;
    native_dpu9_ubwc_diag[2] = gDpu9.ubwcMdss144;
    native_dpu9_ubwc_diag[3] = gDpu9.ubwcCtrl2;
    native_dpu9_ubwc_diag[4] = gDpu9.ubwcPred;
    native_dpu9_ubwc_diag[5] = gDpu9.ubwcFlips;
    native_dpu9_ubwc_diag[6] = gDpu9.ubwcErrors.totalEvents;
    native_dpu9_ubwc_diag[7] = gDpu9.ubwcErrors.lastMask;
    native_dpu9_ubwc_diag[8] = __atomic_load_n(&gUbwcEntryCount, __ATOMIC_RELAXED);
    native_dpu9_ubwc_diag[9] = gDpu9.ubwc.highestBankBit;
    native_dpu9_live_diag[0] = gDpu9.srcSplit ? 1u : 0u;
    native_dpu9_live_diag[1] = gDpu9.bootLm0Op;
    native_dpu9_live_diag[2] = gDpu9.bootLm1Op;
    native_dpu9_live_diag[3] = gDpu9.bootLm0B3Op;
    native_dpu9_live_diag[4] = gDpu9.bootLm0B3Const;
    native_dpu9_live_diag[5] = gDpu9.bootVig1OutXy;
    native_dpu9_live_diag[6] = gDpu9.bootCtl0L0;
    native_dpu9_live_diag[7] = gDpu9.bootCtl0L1;
    native_dpu9_live_diag[8] = gDpu9.lastCtl0L0;
    native_dpu9_live_diag[9] = gDpu9.lastCtl0L1;
    native_dpu9_live_diag[10] = gDpu9.lastPlan.activeMask;
    native_dpu9_live_diag[11] = gDpu9.lastPlan.pipeMask;
    native_dpu9_live_diag[12] = gDpu9.curLm0B3Op;
    native_dpu9_live_diag[13] = gDpu9.curLm0B4Op;
    native_dpu9_live_diag[14] = gDpu9.bootVig0Fmt;
    native_dpu9_live_diag[15] = gDpu9.bootVig0Op;
    native_dpu9_lm1_diag[0] = gDpu9.curLm1B3Op;
    native_dpu9_lm1_diag[1] = gDpu9.curLm1B4Op;
}

// Called by ShengDp.cpp before external DP takes over DMA4/DMA5 on CTL_1.
// Waits on any unlatched video/present owning DMA4/DMA5 so a blank or exit never hands the route early.
bool sheng_dpu9_try_release_dma45(void) {
    hwLock();
    if (!gDpu9.started) { hwUnlock(); return true; }
    bool wake = false;
    const bool videoOwnsRoute = gDpu9.video.pending && (gDpu9.usedPipeMask & kDma45PipeMask);
    if (videoOwnsRoute ||
        (gDpu9.pendingFlushMask && gDpu9.pendingLayers != Dpu9State::kNoPresent &&
         (gDpu9.lastPlan.pipeMask & kDma45PipeMask))) {
        bool latched = flushLatched(gDpu9);
#ifndef SHENG_DPU9_HOST_TEST
        for (unsigned t = 0; !latched && t < 35u; ++t) {
            hwUnlock();
            IOSleep(1);
            hwLock();
            if (!gDpu9.started) { hwUnlock(); return true; }
            latched = flushLatched(gDpu9);
        }
#endif
        if (!latched) {
            hwUnlock();
            return false;
        }
        completeLatchedCommitLocked(gDpu9, wake);
    }

    const bool hadDma45 = (gDpu9.usedPipeMask & kDma45PipeMask) != 0u;
    gDpu9.hasLayout = false;
    gDpu9.initedPipeMask &= ~kDma45PipeMask;
    if (!hadDma45) {
        gDpu9.usedMrMask &= ~kDma45PipeMask;
        gDpu9.ubwcPipeMask &= ~kDma45PipeMask;
        gDpu9.cpPipeMask &= ~kDma45PipeMask;
        syncUbwcDiag();
        hwUnlock();
        if (wake) notifyGpuScanoutReleased();
        return true;
    }

    const uint32_t ctl = sm8550_dpu9::ctlBase(0u);
    for (unsigned s = 0; s < gDpu9.topo.mixers && s < 2u; ++s) {
        gDpu9.io.wrMdp(gDpu9.io.cookie, ctl + sm8550_dpu9::kCtlLayerExt4 + s * 4u, 0u);
    }
    const uint32_t curFetch = gDpu9.io.rdMdp(gDpu9.io.cookie, ctl + sm8550_dpu9::kCtlFetchPipeActive);
    const uint32_t dma45Fetch = sm8550_dpu9::rm::fetchActiveBit(8u) | sm8550_dpu9::rm::fetchActiveBit(9u);
    gDpu9.io.wrMdp(gDpu9.io.cookie, ctl + sm8550_dpu9::kCtlFetchPipeActive, curFetch & ~dma45Fetch);

    for (unsigned pi = 8u; pi <= 9u; ++pi) {
        const uint32_t bit = 1u << pi;
        const uint32_t base = sm8550_dpu9::ssppBase(pi);
        if (gDpu9.usedMrMask & bit) {
            gDpu9.io.wrMdp(gDpu9.io.cookie, base + kSsppMultirectOp, 0u);
            gDpu9.usedMrMask &= ~bit;
        }
        if (gDpu9.cpPipeMask & bit) {
            gDpu9.io.wrMdp(gDpu9.io.cookie, base + sm8550_dpu9::kSsppFp16Rec0Offset, 0u);
            gDpu9.cpPipeMask &= ~bit;
        }
        if (gDpu9.ubwcPipeMask & bit) {
            resetPipeUbwcState(gDpu9, pi);
        }
    }

    const uint32_t dma45Flush = sm8550_dpu9::rm::ctlFlushBit(8u) | sm8550_dpu9::rm::ctlFlushBit(9u);
    const uint32_t mask = gDpu9.pendingFlushMask | dma45DetachMask(gDpu9);
    gDpu9.io.barrier(gDpu9.io.cookie);
    gDpu9.io.wrMdp(gDpu9.io.cookie, ctl + sm8550_dpu9::kCtlFlush, mask);
    gDpu9.io.barrier(gDpu9.io.cookie);

    for (unsigned t = 0; t < 35u; ++t) {
        if ((gDpu9.io.rdMdp(gDpu9.io.cookie, ctl + sm8550_dpu9::kCtlFlush) & dma45Flush) == 0u) break;
#ifndef SHENG_DPU9_HOST_TEST
        IOSleep(1);
#endif
    }

    gDpu9.usedPipeMask &= ~kDma45PipeMask;
    gDpu9.pendingFlushMask &= ~dma45Flush;
    ++gDpu9.dma45Releases;
    syncUbwcDiag();
    hwUnlock();
    if (wake) notifyGpuScanoutReleased();
    return true;
}

void sheng_dpu9_release_dma45(void) {
    (void)sheng_dpu9_try_release_dma45();
}

void sheng_dpu9_invalidate_layout(void) {
    hwLock();
    gDpu9.hasLayout = false;
    gDpu9.lmBlendInited = false;
    gDpu9.hasAppliedBg = false;
    gDpu9.initedPipeMask = 0u;
    gDpu9.ubwcPipeMask = 0u;
    gDpu9.cscPipeMask = 0u;
    gDpu9.cpPipeMask = 0u;
    hwUnlock();
}

bool native_dpu_ubwc_ready(void) {
    return (__atomic_load_n(&native_dpu9_ubwc_mode, __ATOMIC_ACQUIRE) > 0) &&
           __atomic_load_n(&gDpu9.ubwcReady, __ATOMIC_ACQUIRE);
}

bool native_adreno_dpu_ubwc_ready(void) {
    return native_dpu_ubwc_ready();
}

uint32_t native_adreno_dpu_ubwc_mode(void) {
    if (!native_dpu_ubwc_ready()) return 0u;
    const int32_t m = __atomic_load_n(&native_dpu9_ubwc_mode, __ATOMIC_ACQUIRE);
    return (m >= 2) ? 2u : ((m == 1) ? 1u : 0u);
}

uint32_t native_dpu_ubwc_hbb(void) {
    return __atomic_load_n(&gDpu9.ubwcReady, __ATOMIC_ACQUIRE)
        ? gDpu9.ubwc.highestBankBit
        : sm8550_dpu9::kUbwcDefaultHbb;
}

void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) {
    if (slot < kScanoutMaxSlots) __atomic_store_n(&gScanoutSlotPa[slot], physical, __ATOMIC_RELEASE);
}

bool native_adreno_is_dpu_scanout_surface(uint64_t first_pa) {
    if (!first_pa) return false;
    for (unsigned i = 0; i < kScanoutMaxSlots; ++i) {
        if (__atomic_load_n(&gScanoutSlotPa[i], __ATOMIC_ACQUIRE) == first_pa) return true;
    }
    return false;
}

bool native_adreno_note_ubwc_surface(uint64_t first_pa, uint32_t bytes,
                                     uint32_t m0, uint32_t m1, uint32_t m2) {
    const bool ok = ubwcStoreEntry(first_pa, nullptr, bytes, m0, m1, m2);
    syncUbwcDiag();
    return ok;
}

bool native_adreno_note_ubwc_companion(uint64_t anchor_pa, void *companion_desc,
                                       uint32_t bytes, uint32_t m0, uint32_t m1, uint32_t m2) {
    const bool ok = companion_desc && ubwcStoreEntry(anchor_pa, companion_desc, bytes, m0, m1, m2);
    syncUbwcDiag();
    return ok;
}

bool native_adreno_ubwc_companion_state_ready(void) {
    return true;
}

bool native_adreno_note_ubwc_companion_pending_owned(uint64_t owner_id, uint64_t anchor_pa,
                                                     void *companion_desc, uint32_t bytes,
                                                     uint32_t m0, uint32_t m1, uint32_t m2,
                                                     uint64_t gen) {
    if (!owner_id || !anchor_pa || (anchor_pa & 4095u) || !companion_desc || gen == 0u ||
        !sm8550_dpu9::ubwcCovers(bytes, m0, m1, m2, m1 / 4u, 1u))
        return false;
    uint64_t compPa = 0u;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    if (!ubwcQueryCompPa(companion_desc, &compPa)) return false;
    bool ok = false;
    void *oldComp = nullptr;
    ubwcLock();
    int emptyIdx = -1;
    int anchorIdx = -1;
    bool conflict = false;
    for (unsigned i = 0; i < kUbwcMaxEntries; ++i) {
        auto &e = gUbwcEntries[i];
        if (!e.physical) {
            if (emptyIdx < 0) emptyIdx = int(i);
            continue;
        }
        if (e.ownerId == owner_id && e.compGen == gen && e.compDesc != companion_desc) {
            conflict = true;
            break;
        }
        if (e.physical == anchor_pa) {
            anchorIdx = int(i);
        } else if (e.compDesc == companion_desc || (compPa && e.compPa == compPa)) {
            conflict = true;
            break;
        }
    }
    if (!conflict) {
        if (anchorIdx >= 0) {
            auto &e = gUbwcEntries[anchorIdx];
            if (e.ownerId == owner_id && e.compDesc != nullptr) {
                const bool layoutParity = (e.compPa == compPa && e.totalBytes == bytes &&
                                           e.pixelOffset == m0 && e.pixelPitch == m1 &&
                                           e.flagPitch == m2);
                if (e.compDesc == companion_desc && e.compGen == gen) {
                    if (layoutParity) ok = true;
                } else if (gen > e.compGen) {
                    if (e.compDesc == companion_desc) {
                        if (layoutParity) {
                            e.compGen = gen;
                            e.ready = false;
                            ok = true;
                        }
                    } else {
                        oldComp = e.compDesc;
                        ubwcRetainComp(companion_desc);
                        e = {anchor_pa, companion_desc, bytes, m0, m1, m2, 1u, gen, owner_id, false, compPa};
                        ok = true;
                    }
                }
            }
        } else if (emptyIdx >= 0) {
            ubwcRetainComp(companion_desc);
            auto &e = gUbwcEntries[emptyIdx];
            e = {anchor_pa, companion_desc, bytes, m0, m1, m2, 1u, gen, owner_id, false, compPa};
            ++gUbwcEntryCount;
            ok = true;
        }
    }
    ubwcUnlock();
    if (oldComp) ubwcReleaseComp(oldComp);
    syncUbwcDiag();
    return ok;
}

bool native_adreno_commit_ubwc_companion_owned(uint64_t owner_id, uint64_t anchor_pa,
                                               void *companion_desc, uint64_t gen) {
    if (!owner_id || !anchor_pa || !companion_desc || gen == 0u) return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    bool ok = false;
    ubwcLock();
    for (auto &e : gUbwcEntries) {
        if (e.ownerId == owner_id && e.physical == anchor_pa &&
            e.compDesc == companion_desc && e.compGen == gen) {
            e.ready = true;
            ok = true;
            break;
        }
    }
    ubwcUnlock();
    if (ok) syncUbwcDiag();
    return ok;
}

bool native_adreno_invalidate_ubwc_companion_owned(uint64_t owner_id, uint64_t anchor_pa,
                                                   void *companion_desc, uint64_t gen) {
    if (!owner_id || !anchor_pa || !companion_desc || gen == 0u) return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    void *oldComp = nullptr;
    ubwcLock();
    for (auto &e : gUbwcEntries) {
        if (e.ownerId == owner_id && e.physical == anchor_pa &&
            e.compDesc == companion_desc && e.compGen == gen) {
            oldComp = e.compDesc;
            e = {};
            if (gUbwcEntryCount) --gUbwcEntryCount;
            break;
        }
    }
    ubwcUnlock();
    if (oldComp) ubwcReleaseComp(oldComp);
    if (oldComp) syncUbwcDiag();
    return oldComp != nullptr;
}

bool native_adreno_ubwc_companion_ready(uint64_t anchor_pa, uint64_t comp_pa,
                                        uint32_t bytes, uint32_t m0,
                                        uint32_t m1, uint32_t m2) {
    if (!anchor_pa || !comp_pa) return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    bool ok = false;
    ubwcLock();
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa && e.ready && e.compDesc != nullptr &&
            e.compPa == comp_pa && e.totalBytes == bytes &&
            e.pixelOffset == m0 && e.pixelPitch == m1 && e.flagPitch == m2) {
            ok = true;
            break;
        }
    }
    ubwcUnlock();
    return ok;
}

bool native_dpu_query_ubwc_surface(uint64_t anchor_pa, uint32_t *out_total_bytes,
                                   uint32_t *out_pixel_offset, uint32_t *out_pixel_pitch,
                                   uint32_t *out_flag_pitch) {
    if (!anchor_pa) return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    bool found = false;
    uint32_t total = 0u, off = 0u, pitch = 0u, flag = 0u;
    ubwcLock();
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa && e.ready) {
            total = e.totalBytes;
            off = e.pixelOffset;
            pitch = e.pixelPitch;
            flag = e.flagPitch;
            found = true;
            break;
        }
    }
    ubwcUnlock();
    if (!found) return false;
    if (out_total_bytes) *out_total_bytes = total;
    if (out_pixel_offset) *out_pixel_offset = off;
    if (out_pixel_pitch) *out_pixel_pitch = pitch;
    if (out_flag_pitch) *out_flag_pitch = flag;
    return true;
}

void native_adreno_clear_ubwc_surface(uint64_t first_pa) {
    if (!first_pa) return;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return;
#endif
    ubwcLock();
    for (auto &e : gUbwcEntries) {
        if (e.physical == first_pa && !e.compDesc && e.users) {
            if (!--e.users) { e = {}; if (gUbwcEntryCount) --gUbwcEntryCount; }
            break;
        }
    }
    ubwcUnlock();
    syncUbwcDiag();
}

void native_adreno_clear_ubwc_by_anchor(uint64_t anchor_pa) {
    if (!anchor_pa) return;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return;
#endif
    void *compToRelease = nullptr;
    bool cleared = false;
    ubwcLock();
    for (auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa) {
            // Restrict legacy anchor-wide clear strictly to unowned companion entries (ownerId == 0).
            if (e.ownerId == 0u && e.compDesc) {
                compToRelease = e.compDesc;
                e = {};
                if (gUbwcEntryCount) --gUbwcEntryCount;
                cleared = true;
            }
            break;
        }
    }
    ubwcUnlock();
    if (compToRelease) ubwcReleaseComp(compToRelease);
    if (cleared) syncUbwcDiag();
}

void native_adreno_clear_ubwc_by_companion(void *companion_desc) {
    if (!companion_desc) return;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return;
#endif
    bool found = false;
    ubwcLock();
    for (auto &e : gUbwcEntries) {
        if (e.compDesc == companion_desc) {
            e = {};
            if (gUbwcEntryCount) --gUbwcEntryCount;
            found = true;
            break;
        }
    }
    ubwcUnlock();
    if (found) ubwcReleaseComp(companion_desc);
    syncUbwcDiag();
}

#ifndef SHENG_DPU9_HOST_TEST
bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
                                      uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
                                      uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) {
    if (!out_comp) return false;
    *out_comp = nullptr;
#else
bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, void **out_comp,
                                      uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
                                      uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) {
    if (!out_comp) return false;
    *out_comp = nullptr;
#endif
    if (!anchor_pa) return false;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return false;
#endif
    bool found = false;
    void *comp = nullptr;
    uint32_t total = 0u, off = 0u, pitch = 0u, flag = 0u;
    ubwcLock();
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa && e.ready) {
            comp = e.compDesc;
            total = e.totalBytes;
            off = e.pixelOffset;
            pitch = e.pixelPitch;
            flag = e.flagPitch;
            if (comp) ubwcRetainComp(comp);
            found = true;
            break;
        }
    }
    ubwcUnlock();
    if (!found) return false;
    if (comp && !ubwcPrepareComp(comp)) {
        ubwcReleaseComp(comp);
        return false;
    }
#ifndef SHENG_DPU9_HOST_TEST
    *out_comp = static_cast<IOMemoryDescriptor *>(comp);
#else
    *out_comp = comp;
#endif
    if (out_total_bytes) *out_total_bytes = total;
    if (out_pixel_offset) *out_pixel_offset = off;
    if (out_pixel_pitch) *out_pixel_pitch = pitch;
    if (out_flag_pitch) *out_flag_pitch = flag;
    syncUbwcDiag();
    return true;
}

#ifndef SHENG_DPU9_HOST_TEST
bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc, bool cur_active) {
#else
bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const void *comp_desc, bool cur_active) {
#endif
    if (!anchor_pa) return !cur_active;
#ifndef SHENG_DPU9_HOST_TEST
    if (!gUbwcLock) return !cur_active;
#endif
    bool found = false;
    const void *cur = nullptr;
    ubwcLock();
    for (const auto &e : gUbwcEntries) {
        if (e.physical == anchor_pa && e.ready) {
            found = true;
            cur = e.compDesc;
            break;
        }
    }
    ubwcUnlock();
    return (found == cur_active) && (!found || cur == comp_desc);
}

#ifdef SHENG_DPU9_HOST_TEST
void sheng_dpu9_host_set_ubwc_hooks(void (*lock_fn)(void *cookie),
                                    void (*unlock_fn)(void *cookie),
                                    void (*retain_fn)(void *cookie, void *comp_desc),
                                    void (*release_fn)(void *cookie, void *comp_desc),
                                    void *cookie) {
    gHostUbwcCookie = cookie;
    gHostUbwcLock = lock_fn;
    gHostUbwcUnlock = unlock_fn;
    gHostUbwcRetain = retain_fn;
    gHostUbwcRelease = release_fn;
}
#endif

int sheng_parse_dpu_ubwc_mode(unsigned scanout, bool hasUbwcArg, unsigned ubwcArg) {
    if (scanout < 2u) return 0;
    if (!hasUbwcArg) return 1;
    if (ubwcArg == 0u) return 0;
    return (ubwcArg == 1u) ? 1 : 2;
}

void sheng_dpu9_backend_probe(void) {
#ifndef SHENG_DPU9_HOST_TEST
    unsigned enabled = 1u;
    if (PE_parse_boot_argn("dpu9", &enabled, sizeof(enabled)) && enabled == 0u) {
        __atomic_store_n(&native_dpu9_ubwc_mode, 0, __ATOMIC_RELEASE);
        return;
    }
    // Preserve xnu_gop linear GOP fallback when dpu-scanout is absent or < 2 (board.toml passes dpu-scanout=2 on macOS 27.3).
    unsigned scanout = 0u;
    if (!PE_parse_boot_argn("dpu-scanout", &scanout, sizeof(scanout)) || scanout < 2u) {
        __atomic_store_n(&native_dpu9_ubwc_mode, 0, __ATOMIC_RELEASE);
        return;
    }
    if (!gUbwcLock) gUbwcLock = IOLockAlloc();
    if (!gDpu9HwLock) gDpu9HwLock = IOLockAlloc();
    unsigned ubwcArg = 0u;
    const bool hasUbwcArg = PE_parse_boot_argn("dpu-ubwc", &ubwcArg, sizeof(ubwcArg)) != 0;
    __atomic_store_n(&native_dpu9_ubwc_mode,
                     sheng_parse_dpu_ubwc_mode(scanout, hasUbwcArg, ubwcArg),
                     __ATOMIC_RELEASE);
    if (!native_dpu_register_backend) {
        native_dpu9_stats[0] = -1;
        return;
    }
    const int rc = native_dpu_register_backend(&gShengDpu9Ops);
    native_dpu9_stats[0] = (rc == 0) ? 1 : -2;
#endif
}

const NativeDpuBackendOps *sheng_dpu9_backend_ops(void) {
    return &gShengDpu9Ops;
}
}
