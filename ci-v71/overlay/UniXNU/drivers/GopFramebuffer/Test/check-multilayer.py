#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run NativeLegacyDisplay's actual multi-layer methods (directSlot, directToBoot,
validateSwapMultiLayer, kickOnceMultiLayer, latchTick, slot pinning, and SMMU slot mask
isolation) under ASan/UBSan."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

repo = Path(sys.argv[1]).resolve().parent if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
source = Path(sys.argv[1]) if len(sys.argv) > 1 else repo / 'NativeLegacyDisplay.cpp'
text = source.read_text()

def extract(start_marker, end_marker):
    if start_marker not in text:
        raise SystemExit(f'FAIL: missing {start_marker!r}')
    s = text.index(start_marker)
    if end_marker not in text[s:]:
        raise SystemExit(f'FAIL: missing {end_marker!r} after {start_marker!r}')
    e = text.index(end_marker, s)
    return text[s:e].replace(' override', '')

ml_types_and_helpers = extract('    struct MultiLayerLayerPlan {', '    IOMemoryMap *mdpMap=nullptr;')
fullframe_helper_method = extract('    static bool multiLayerFullFrameRequired() {', '    void publishInitialLayerProperties() {')
hw_vblank_tick_method = extract('    void hwVblankTick() {', '    static constexpr uint32_t kVig')
flip_layers_method = extract('    // Multi-layer DPU backend flip:', '    static bool validUbwcCoverage(')
direct_slot_method = extract('    static bool validUbwcCoverage(', '    // Multi-layer GPU fence wait')
fence_tick_method = extract('    void fenceTick(bool fromIrq=false) {', '    void flipStagedNow() {')
arm_latch_timer_method = extract('    void armLatchTimer(bool initial) {', '    static void latchFired(')
latch_tick_method = extract('    void latchTick() {', '    // Back to the boot loader')
direct_to_boot_method = extract('    void directToBoot() {', '    bool vsyncWanted() const {')
vsync_tick_method = extract('    void vsyncTick() {', '    void startVsync() {')
kick_ml_method = extract('    // Multi-layer direct scanout execution path.', '    void kickOnce() {')
validate_ml_method = extract('    bool mlBuildSwapPlan(', '    bool validateSwap(')

methods_code = '\n'.join([
    ml_types_and_helpers,
    fullframe_helper_method,
    hw_vblank_tick_method,
    flip_layers_method,
    direct_slot_method,
    fence_tick_method,
    arm_latch_timer_method,
    latch_tick_method,
    direct_to_boot_method,
    vsync_tick_method,
    kick_ml_method,
    validate_ml_method,
]).replace('__asm__ volatile("dsb sy" ::: "memory");', '')

harness = r'''
#include "NativeLegacyRequest.h"
#include "NativeDpuBackend.h"
#include "NativeGOPWire.h"
#include "NativeLatchSchedule.h"
#include "NativeScanReturn.h"
#include "NativeSnapshotPin.h"
#include "NativeTimedPresent.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <vector>

using IOReturn = int32_t;
using IOByteCount = uint64_t;
using IOInterruptState = int;
using addr64_t = uint64_t;
struct IOSimpleLock { int dummy; };

static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOReturn kIOReturnBadArgument = -536870206;
static constexpr IOReturn kIOReturnNoMemory = -536870211;
static constexpr IOReturn kIOReturnNotReady = -536870184;
static constexpr uint32_t kIOMemoryMapperNone = 0;

static constexpr unsigned kRequestRect0 = 17, kRequestRect1 = 81;
static constexpr unsigned kRequestMasks = 1144, kRequestOptions = 1156, kRequestDims = 1168;
static constexpr unsigned kRequestSurfaces = 3336;
static uint64_t mach_continuous_time() { return 0; }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
static constexpr unsigned kRequestSwapInfoA = 1200;
static uint32_t native_legacy_frame_lag[8];
#endif

struct IOLock { int dummy; };
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static IOLock *gPhase1LatchLock = nullptr;
struct Phase1DisplayLatchRecord {
    uint64_t latch_confirm_us, flip_submit_us, validated_us, content_hash64;
    uint32_t content_gen, obs5_frame_id, fence_wait_us;
    uint16_t vsync_hz;
    uint8_t slot, flags;
};
struct Phase1E1Record {
    uint64_t flip_submit_us, flush_cleared_us;
    uint32_t validated_delta_us, fence_start_delta_us, surf_wait_us, global_wait_us;
    uint32_t global_target, surf_target0, surf_target1;
    uint16_t flags, slot;
};
static constexpr uint32_t kPhase1LatchRingCap = 16;
static constexpr uint32_t kPhase1E1RingCap = 16;
static Phase1DisplayLatchRecord *gPhase1LatchRing = nullptr;
static Phase1E1Record *gPhase1E1Ring = nullptr;
static uint64_t gPhase1LatchWritten = 0, gPhase1E1Written = 0;
struct Phase1Write { Phase1Write() {} ~Phase1Write() {} };
static void obsInc(unsigned, uint64_t = 1) {}
static void obsSet(unsigned, uint64_t) {}
static uint64_t native_legacy_latch_stats[3];
enum { GpuTraceDisplayLatch = 21 };
template <class... Args> static void gpuTraceEvent(unsigned, unsigned, Args...) {}
static unsigned native_legacy_refresh_hz() { return 120u; }

static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}

struct OriginalLegacySwapRequest {
    unsigned char raw[4096];
};

struct PE_Video {
    uint64_t v_baseAddr;
    uint64_t v_rowBytes;
    uint64_t v_width;
    uint64_t v_height;
    uint64_t v_depth;
    uint64_t v_display;
    uint64_t v_rotate;
};

struct OSObject {
    const char *cls;
    unsigned retains = 1;
    explicit OSObject(const char *c) : cls(c) {}
    bool metaCast(const char *name) const { return cls && std::strcmp(cls, name) == 0; }
    void retain() { ++retains; }
    void release() { assert(retains > 0); --retains; }
};
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)

struct IOMemoryMap {
    void *va;
    uint64_t pa;
    uint64_t len;
    uint64_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(va); }
    uint64_t getPhysicalAddress() const { return pa; }
    uint64_t getLength() const { return len; }
};

struct IOMemoryDescriptor : OSObject {
    uint64_t basePa;
    uint64_t len;
    int prepared = 0;
    unsigned prepareCount = 0;
    unsigned completeCount = 0;
    IOMemoryDescriptor(uint64_t pa, uint64_t l) : OSObject("IOMemoryDescriptor"), basePa(pa), len(l) {}
    uint64_t getLength() const { return len; }
    IOReturn prepare() { ++prepared; ++prepareCount; return kIOReturnSuccess; }
    IOReturn complete() { assert(prepared > 0); --prepared; ++completeCount; return kIOReturnSuccess; }
    addr64_t getPhysicalSegment(IOByteCount off, IOByteCount *outLen, uint32_t) const {
        if (off >= len) { *outLen = 0; return 0; }
        *outLen = len - off;
        return basePa + off;
    }
};

struct FakeSurface : OSObject {
    IOMemoryDescriptor *mem;
    uint64_t w, h, stride, alloc;
    uint32_t fmt, planes;
    FakeSurface(IOMemoryDescriptor *m, uint64_t ww, uint64_t hh, uint64_t st, uint64_t al, uint32_t f, uint32_t pl)
        : OSObject("IOSurface"), mem(m), w(ww), h(hh), stride(st), alloc(al), fmt(f), planes(pl) {}
};

static IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *o) { return static_cast<FakeSurface *>(o)->mem; }
static uint64_t native_legacy_surface_width(OSObject *o) { return static_cast<FakeSurface *>(o)->w; }
static uint64_t native_legacy_surface_height(OSObject *o) { return static_cast<FakeSurface *>(o)->h; }
static uint64_t native_legacy_surface_stride(OSObject *o) { return static_cast<FakeSurface *>(o)->stride; }
static uint64_t native_legacy_surface_allocation(OSObject *o) { return static_cast<FakeSurface *>(o)->alloc; }
static uint32_t native_legacy_surface_format(OSObject *o) { return static_cast<FakeSurface *>(o)->fmt; }
static uint32_t native_legacy_surface_planes(OSObject *o) { return static_cast<FakeSurface *>(o)->planes; }
static uint64_t nativeSurfaceStride(OSObject *o) { return native_legacy_surface_stride(o); }
static bool nativeBgra(uint32_t f, uint32_t p) { return (f == 0x42475241U && !p) || (f == 0x26424741U && p <= 1); }
static bool nativeHalf(uint32_t f, uint32_t p) { return f == 0x52476841U && !p; }
static bool nativeScanoutFormat(uint32_t f, uint32_t p) { return nativeBgra(f, p) || nativeHalf(f, p); }
static bool nativeDirectRgbFormat(uint32_t f, uint32_t p, bool a10, bool a16) {
    return nativeBgra(f, p) || (a10 && f == native_dpu::kFmtL10r && !p) || (a16 && nativeHalf(f, p));
}
static uint8_t nativeReadSurfaceTransfer(OSObject *, uint32_t, uint32_t) { return 0; }
static bool nativeReadSurfaceVideo(OSObject *, uint32_t, const native_dpu::Geometry &, native_dpu::VideoInfo &, uint32_t = native_dpu::kMaxSlotPages) { return false; }

static uint32_t native_legacy_formats[10];
static uint32_t native_legacy_swapstat[16];
static uint32_t native_legacy_direct[14];
static uint64_t native_legacy_e1_stats[16];
static uint32_t native_legacy_panel_off;
static unsigned gLastValReason = 99;
static bool gLastValAccepted = false;
static unsigned gStandbyNotifyOff = 0, gStandbyNotifyOn = 0;
static bool gPanelBlanked = false;
static const NativeDpuBackendOps *gDpuBackendOps = nullptr;
static PE_Video gVideo = {};
static uint32_t gMappedSlotMask = 0;
static uint32_t gLastBootFlipIova = 0, gLastBootFlipStride = 0;
static unsigned gBootFlipCalls = 0;

static struct BackendMock {
    unsigned presentCalls = 0;
    unsigned canScanoutCalls = 0;
    unsigned lastLayerCount = 0;
    uint32_t lastBg = 0;
    uint32_t lastActiveMask = 0;
    bool lastFastFlip = false;
    unsigned reserveCalls = 0;
    uint32_t lastReserveCount = 0;
    uint32_t lastNonZeroReserveCount = 0;
    unsigned blankCalls = 0;
    bool lastBlank = false;
    uint32_t fc = 100;
    uint32_t ctlFlushReg = 0;
    uint32_t pendingFlushMask = 0;
    unsigned pollLatchedCalls = 0;
    unsigned pollLatchedTrueCalls = 0;
    unsigned scanoutReleasedCalls = 0;
    uint64_t armedKeys[native_dpu::kMaxLayers] = {};
    uint64_t shownKeys[native_dpu::kMaxLayers] = {};
    bool ubwcReady = true;
    uint64_t ubwcAnchor = 0;
    IOMemoryDescriptor *ubwcComp = nullptr;
    uint32_t ubwcTotal = 0, ubwcOff = 0, ubwcPitch = 0, ubwcFlag = 0;
    bool ubwcForceRetainFail = false;
    bool ubwcForceMatch = false;
    bool canScanoutEnforceSmartDma = false;
    bool presentForceFail = false;
    native_dpu::LayerDesc lastDryLayers[native_dpu::kMaxLayers] = {};
} gB;

static bool native_dpu_ubwc_ready(void) { return gB.ubwcReady; }
static bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
    uint32_t *out_total, uint32_t *out_off, uint32_t *out_pitch, uint32_t *out_flag) {
    if (out_comp) *out_comp = nullptr;
    if (!gB.ubwcAnchor || anchor_pa != gB.ubwcAnchor || gB.ubwcForceRetainFail) return false;
    if (gB.ubwcComp) { gB.ubwcComp->retain(); gB.ubwcComp->prepare(); }
    if (out_comp) *out_comp = gB.ubwcComp;
    if (out_total) *out_total = gB.ubwcTotal;
    if (out_off) *out_off = gB.ubwcOff;
    if (out_pitch) *out_pitch = gB.ubwcPitch;
    if (out_flag) *out_flag = gB.ubwcFlag;
    return true;
}
static bool native_dpu_query_ubwc_surface(uint64_t anchor_pa, uint32_t *out_total,
    uint32_t *out_off, uint32_t *out_pitch, uint32_t *out_flag) {
    if (!gB.ubwcAnchor || anchor_pa != gB.ubwcAnchor) return false;
    if (out_total) *out_total = gB.ubwcTotal;
    if (out_off) *out_off = gB.ubwcOff;
    if (out_pitch) *out_pitch = gB.ubwcPitch;
    if (out_flag) *out_flag = gB.ubwcFlag;
    return true;
}
static bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc, bool cur_active) {
    if (gB.ubwcForceMatch) return true;
    const bool found = (gB.ubwcAnchor != 0u && anchor_pa == gB.ubwcAnchor);
    return (found == cur_active) && (!found || gB.ubwcComp == comp_desc);
}
static void native_dpu_set_scanout_slot(unsigned, uint64_t) {}
static uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *, unsigned count) {
    assert(slot < 12u); // WB slot 12 MUST NEVER be mapped!
    assert(count > 0u);
    gMappedSlotMask |= (1u << slot);
    return 0x10000000U + slot * 0x04000000U;
}
static uint64_t gNowUs = 1000;
static uint64_t mach_absolute_time() { return gNowUs * 24ULL; }
static void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *outNs) { *outNs = (abs * 1000ULL) / 24ULL; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *outAbs) { *outAbs = (ns * 24ULL) / 1000ULL; }
static bool gVblankArmed = false;
static unsigned gVblankArmTrueCalls = 0, gVblankArmFalseCalls = 0, gStandbyWaitCalls = 0;
static unsigned gEventSeq = 0, gLastStandbySeq = 0, gFirstVblankArmTrueSeq = 0, gLastFcSeq = 0, gLastPresentSeq = 0;
static uint64_t gHwVblankLastAbs = 0;
static bool gFcRequiresVblankArmed = false;
static uint64_t gFcMaxAgeUs = 33333ULL; // ~4 * 8.333 ms (matches QCOM_DPU9_VBLANK_STALE_NS)
static uint64_t gFcLastVblankUs = 0;
static void sheng_dpu_vblank_arm(bool en) {
    if (en) {
        const bool wasArmed = gVblankArmed;
        gVblankArmed = true;
        ++gVblankArmTrueCalls;
        if (!wasArmed && gFirstVblankArmTrueSeq == 0u) gFirstVblankArmTrueSeq = ++gEventSeq;
    } else {
        gVblankArmed = false;
        ++gVblankArmFalseCalls;
    }
}
static uint64_t sheng_dpu_vblank_last_abs(void) { return gHwVblankLastAbs; }
static void sheng_display_standby_notify(bool off) {
    if (off) ++gStandbyNotifyOff; else ++gStandbyNotifyOn;
}
static bool sheng_display_standby_wait_awake(void) {
    ++gStandbyWaitCalls;
    gLastStandbySeq = ++gEventSeq;
    return true;
}
static void native_adreno_disarm_display_watch(void) {}
static void native_legacy_vsync_notify(void *, uint64_t, uint64_t, uint64_t) {}
static void native_legacy_vsync_observed(unsigned, unsigned) {}
static int PE_current_console(PE_Video *v) { *v = gVideo; return 0; }
static int gBootArgDpuFullFrame = -1; // -1 = unset, 0 = dpu-fullframe=0, 1 = dpu-fullframe=1
static bool PE_parse_boot_argn(const char *name, void *out, int len) {
    assert(len == 4);
    if (name && std::strcmp(name, "dpu-fullframe") == 0) {
        if (gBootArgDpuFullFrame < 0) return false;
        unsigned fv = unsigned(gBootArgDpuFullFrame);
        std::memcpy(out, &fv, 4);
        return true;
    }
    unsigned v = 1;
    std::memcpy(out, &v, 4);
    return true;
}
static bool native_legacy_prepare_scanout() { return true; }
static void native_legacy_swap_stage(unsigned) {}
static void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
static void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *) {
    gLastValAccepted = accepted;
    gLastValReason = reason;
}
static void native_legacy_surface_rejected(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t) {}
static void native_legacy_transfer_observed(IOReturn, const void *, uint64_t) {}
static void noteSurface(OSObject *, IOMemoryDescriptor *) {}
static void countFormat(unsigned i) { ++native_legacy_formats[i]; }

static bool mockCanScanout(void *, const native_dpu::LayerDesc *layers, uint32_t count) {
    ++gB.canScanoutCalls;
    for (unsigned i = 0; i < native_dpu::kMaxLayers; ++i) {
        gB.lastDryLayers[i] = (layers && i < count) ? layers[i] : native_dpu::LayerDesc{};
    }
    if (gB.canScanoutEnforceSmartDma && layers) {
        unsigned activeCount = 0, mrCount = 0;
        for (uint32_t i = 0; i < count && i < native_dpu::kMaxLayers; ++i) {
            if (!layers[i].active) continue;
            ++activeCount;
            if (layers[i].ubwc.active) assert(!layers[i].mrEligible);
            if (layers[i].mrEligible && !layers[i].ubwc.active && !layers[i].geom.scaled()) ++mrCount;
        }
        // Mimics 3-pipe RM needing at least one SmartDMA pair (>=2 mrEligible layers) to pack 4 layers.
        if (activeCount >= 4u && mrCount < 2u) return false;
    }
    return true;
}
static bool mockPresentBg(void *, const native_dpu::LayerDesc *layers, uint32_t count,
                          uint32_t bg, bool fastFlip, uint64_t *) {
    ++gB.presentCalls;
    gLastPresentSeq = ++gEventSeq;
    if (gB.presentForceFail) return false;
    gB.lastLayerCount = count;
    gB.lastBg = bg;
    gB.lastFastFlip = fastFlip;
    gB.lastActiveMask = 0;
    for (unsigned i = 0; i < native_dpu::kMaxLayers; ++i) gB.armedKeys[i] = 0;
    unsigned armed = 0;
    for (uint32_t i = 0; i < count && i < native_dpu::kMaxLayers; ++i) {
        if (layers[i].active) {
            gB.lastActiveMask |= (1u << i);
            gB.armedKeys[armed++] = layers[i].surface.first ? layers[i].surface.first : uint64_t(layers[i].iova);
        }
    }
    // Full reprogram asserts CTL_FLUSH_MASK_CTL (1<<17) | LM0 (1<<6) | active pipes; fast flip asserts pipe bits only.
    const uint32_t flushMask = fastFlip ? (gB.lastActiveMask ? gB.lastActiveMask : 1u)
                                        : ((1u << 17) | (1u << 6) | gB.lastActiveMask);
    gB.pendingFlushMask = flushMask;
    gB.ctlFlushReg = flushMask;
    return true;
}
static bool mockPollLatched(void *, uint64_t *outConfirmAbs) {
    ++gB.pollLatchedCalls;
    if ((gB.ctlFlushReg & gB.pendingFlushMask) != 0u) return false;
    ++gB.pollLatchedTrueCalls;
    gB.pendingFlushMask = 0u;
    // Mirrors QcomDpu9FuxiScanout fuxiDpu9PollLatched: promotes armedKeys -> shownKeys and zeroes armedKeys!
    // Calling pollLatched() a second time before a new present() would wipe shownKeys to 0!
    for (unsigned i = 0; i < native_dpu::kMaxLayers; ++i) {
        gB.shownKeys[i] = gB.armedKeys[i];
        gB.armedKeys[i] = 0u;
    }
    if (outConfirmAbs) *outConfirmAbs = mach_absolute_time();
    return true;
}
static void mockScanoutReleased(void *) { ++gB.scanoutReleasedCalls; }
static uint32_t mockFrameCounter(void *) {
    gLastFcSeq = ++gEventSeq;
    if (gFcRequiresVblankArmed) {
        if (!gVblankArmed || gB.fc == 0u || gFcLastVblankUs == 0u) return 0u;
        if (gNowUs > gFcLastVblankUs && (gNowUs - gFcLastVblankUs) > gFcMaxAgeUs) return 0u;
    }
    return gB.fc;
}
static void mockReserveScanout(void *, const native_dpu::SurfaceKey *, uint32_t count) {
    ++gB.reserveCalls;
    gB.lastReserveCount = count;
    if (count > 0u) gB.lastNonZeroReserveCount = count;
}
static bool mockBlank(void *, bool on) {
    ++gB.blankCalls;
    gB.lastBlank = on;
    if (on) {
        gB.pendingFlushMask = (1u << 17) | (1u << 6);
        gB.ctlFlushReg = gB.pendingFlushMask;
        for (unsigned i = 0; i < native_dpu::kMaxLayers; ++i) {
            gB.armedKeys[i] = 0;
            gB.shownKeys[i] = 0;
        }
    }
    return true;
}

struct Timer {
    unsigned armCalls = 0, cancelCalls = 0;
    bool armed = false;
    uint64_t lastDeadline = 0;
    unsigned lastTimeoutUs = 0;
    void cancelTimeout() { ++cancelCalls; armed = false; }
    void setTimeoutUS(unsigned us) { ++armCalls; armed = true; lastTimeoutUs = us; lastDeadline = 0; }
    void wakeAtTime(uint64_t d) { ++armCalls; armed = true; lastDeadline = d; lastTimeoutUs = 0; }
};

// Copy-only property stub. Same bytes and block names as the kernel.
struct OSData {
    std::vector<uint8_t> v;
    static OSData *withBytes(const void *p,unsigned n) {
        auto *b=new OSData;
        b->v.assign((const uint8_t *)p,(const uint8_t *)p+n);
        return b;
    }
    void release(){delete this;}
};
struct Display {
    bool setProperty(const char *key,OSData *blob) {
        if(std::strcmp(key,"V71CursorStats")==0) {
            assert(blob->v.size()==18u*8u);
            assert(std::memcmp(blob->v.data(),&ml->v71.stats,blob->v.size())==0);
            assert(ml->v71.stats.version==1);
            return true;
        }
        assert(std::strncmp(key,"V70CursorTrace",14)==0);
        assert(std::strlen(key)==16u && key[14]=='0'+int(ml->v70.blockIndex/10u)
               && key[15]=='0'+int(ml->v70.blockIndex%10u));
        assert(!blob->v.empty() && blob->v.size()<=64u*80u && blob->v.size()%80u==0);
        return true;
    }
    static constexpr uint32_t kBootIova = 0xb8000000U, kBootStride = 0x2fa0U, kCtlFlush = 0x15018U;
    uint32_t dispW = 1206, dispH = 2622;
    IOMemoryMap *bootMapping = nullptr;
    volatile uint32_t *mdp = nullptr;
    bool primary = true, logicalPM = true, transferred = false, gpuBypass = false, shadowValid = false;
    bool directOn = true, directBoot = false, backendActive = true, hasBackendLayout = false, gopHwVblank = false, phase1 = false, latchCoarseWake = false;
    bool gopVsyncPll = false, gopLatch2Stage = false, vsyncArmed = false, vsyncWantedFlag = false;
    bool fenceWatchArmed = false, fenceCaptured = false, fenceSlow = false;
    bool timedKickDeferred = false, stagedReady = false, hasPrevConfirmedHash = false;
    int shownSlot = -1, pendingSlot = -1, stagedSlot = -1;
    uint32_t shownStride = 0, pendingObs5FrameId = 0, pendingFenceWaitUs = 0, obsContentGen = 0, hwVblankWatchdogMisses = 0;
    uint32_t fenceTarget = 0, fenceTarget1 = 0;
    uint8_t pendingDigestFlags = 0;
    unsigned vsyncHz = 120u;
    uint64_t directClock = 0, traceNextRequest = 0, latchStart = 0, vsyncPllAnchor = 0, lastConfirmedLatchUs = 0;
    uint64_t vsyncInterval = 200000ULL, vsyncNext = 0, vsyncPllMaxSlew = 12000ULL, measuredPeriod = 0, lastConfirmedLatchAbs = 0;
    uint64_t latchLeadAbs = 7200ULL, latchPollAbs = 3600ULL;
    uint64_t latchCoarseSleeps = 0, latchFinePolls = 0, latchCoarseOvershoots = 0;
    uint64_t obsValidatedUs = 0, pendingFlipSubmitUs = 0, pendingContentHash = 0, prevConfirmedHash = 0, fenceSince = 0;
    native_timed_present::PeriodEstimator periodEst = {};
    std::vector<const OriginalLegacySwapRequest *> mockQueue;
    const OriginalLegacySwapRequest *mockCurrent = nullptr;
    const OriginalLegacySwapRequest *pendingReq = nullptr;
    const OriginalLegacySwapRequest *latchRequest = nullptr;
    const OriginalLegacySwapRequest *fenceFor = nullptr;
    const OriginalLegacySwapRequest *gpuRequest = nullptr;
    const OriginalLegacySwapRequest *stagedRequest = nullptr;
    const OriginalLegacySwapRequest *chainKickReq = nullptr;
    Timer latchTimerObj;
    Timer *latchTimer = &latchTimerObj;
    Timer vsyncTimerObj;
    Timer *vsyncTimer = &vsyncTimerObj;
    Timer fenceTimerObj;
    Timer *fenceTimer = &fenceTimerObj;
    native_dpu::FetchLayout lastBackendLayout = {};
    native_display::ScanReturn scanReturn;
    native_display::SnapshotPin snapshotPin;
    static inline const char scanBlank = 0;
    struct E1Snapshot {
        bool valid = false;
        uint32_t globalTarget = 0, surfTarget[2] = {};
        uint64_t startUs = 0, surfReadyUs = 0, globalReadyUs = 0;
        uint16_t flags = 0;
        uint32_t fenceWaitUs = 0;
    } pendingE1;
    struct DirectSlot {
        OSObject *surface;
        IOMemoryDescriptor *memory;
        IOMemoryDescriptor *compMemory;
        uint32_t iova;
        uint32_t pages;
        uint64_t used;
        uint64_t physical;
        uint64_t midPhysical;
        uint64_t lastPhysical;
        uint64_t anchorPhysical;
        native_dpu::UbwcInfo ubwc;
    };
    static constexpr unsigned kDirectSlots = 4;
    DirectSlot directSlots[kDirectSlots] = {};
    std::vector<uint64_t> directPagesBuf = std::vector<uint64_t>(16384, 0);
    uint64_t *directPages = directPagesBuf.data();
    void handOffConsole() {}
    unsigned finishCalls = 0, retireCalls = 0, kickCalls = 0;
    unsigned &armLatchCalls = latchTimerObj.armCalls;
    bool gpuLayersReady = true;

    void getDisplayDimensions(uint32_t *w, uint32_t *h) const { *w = dispW; *h = dispH; }
    static uint32_t halfOfferFormat() { return NGP_RGBA16F_LINEAR; }
    uint64_t nowUs() const { return gNowUs; }
    bool vsyncWanted() const { return vsyncWantedFlag; }
    void disarmFenceWatch() { fenceWatchArmed = false; }
    void advanceStagedFence() {}
    const OriginalLegacySwapRequest *pendingSwapRequest() const {
        return !mockQueue.empty() ? mockQueue.front() : pendingReq;
    }
    mutable unsigned queuedAfterCalls = 0;
    const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *r) const {
        ++queuedAfterCalls;
        if (!r || mockQueue.empty()) return nullptr;
        for (size_t i = 0; i + 1 < mockQueue.size(); ++i) {
            if (mockQueue[i] == r) return mockQueue[i + 1];
        }
        return nullptr;
    }
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *r) {
        if (!r || mockCurrent) return false;
        if (!mockQueue.empty()) {
            if (mockQueue.front() != r) return false;
            mockQueue.erase(mockQueue.begin());
            mockCurrent = r;
            return true;
        }
        if (pendingReq == r) {
            pendingReq = nullptr;
            mockCurrent = r;
            return true;
        }
        return false;
    }
    bool activateQueuedPendingSwap(const OriginalLegacySwapRequest *r) {
        if (!r || mockCurrent) return false;
        if (!mockQueue.empty()) {
            auto it = std::find(mockQueue.begin(), mockQueue.end(), r);
            if (it == mockQueue.end()) return false;
            mockQueue.erase(it);
            mockCurrent = r;
            return true;
        }
        if (pendingReq == r) {
            pendingReq = nullptr;
            mockCurrent = r;
            return true;
        }
        return false;
    }
    uint64_t traceId(const OriginalLegacySwapRequest *) const { return 1; }
    uint64_t seqOf(const OriginalLegacySwapRequest *) const { return 0; }
    void confirmObservedLatch(uint64_t) {}
    void flipStagedNow() {}
    void kickSwapQueue() {
        ++kickCalls;
        if (chainKickReq && !transferred && !latchRequest) {
            const OriginalLegacySwapRequest *next = chainKickReq;
            chainKickReq = nullptr;
            gNowUs += 20ULL; // realistic work-loop time between latch finish and next flip arm
            (void)kickOnceMultiLayer(next);
        }
    }
    std::vector<const OriginalLegacySwapRequest *> completed;
    const OriginalLegacySwapRequest *failOne=nullptr;
    const OriginalLegacySwapRequest *reenter=nullptr;
    bool retireSwap(const OriginalLegacySwapRequest *r, bool, uint64_t) {
        if(r==failOne){failOne=nullptr;return false;}
        if (ml && ml->activeRequest == r) {
            if (mockCurrent != r) { ml->activeRequest = nullptr; return false; }
            ml->activeRequest = nullptr;
            mockCurrent = nullptr;
        } else if (!mockQueue.empty()) {
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            if (!(ml ? activateQueuedPendingSwap(r) : activateOnlyPendingSwap(r))) return false;
#else
            if (!activateOnlyPendingSwap(r)) return false;
#endif
            mockCurrent = nullptr;
        }
        ++retireCalls;
        completed.push_back(r);
        removeValidated(r);
        if(reenter) {
            const auto *q=reenter;reenter=nullptr;
            assert(kickOnceMultiLayer(q));
            assert(!latchRequest && !mockCurrent);
        }
        return true;
    }
    void stat(unsigned i) { ++native_legacy_swapstat[i]; }
    void note(unsigned, int, const OriginalLegacySwapRequest *r) {
        if (r) {
            OSObject *s = nullptr;
            std::memcpy(&s, r->raw + kRequestSurfaces, sizeof(s));
            (void)s;
        }
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *) {}
    void noteScanTaken(const OriginalLegacySwapRequest *, const void *) {}
    void removeValidated(const OriginalLegacySwapRequest *r) { if (ml) mlRemoveValidated(r); }
    unsigned validatedCount() const { return ml ? mlValidatedCount() : 0; }
    void finishTransfer(const OriginalLegacySwapRequest *r, bool, uint64_t) {
        ++finishCalls;
        removeValidated(r);
        transferred = false;
    }
    void flip(uint32_t iova, uint32_t stride, const DirectSlot * = nullptr) {
        ++gBootFlipCalls;
        gLastBootFlipIova = iova;
        gLastBootFlipStride = stride;
    }
    const OriginalLegacySwapRequest *fencePendingReq = nullptr;
    bool gpuWroteLayers(const OriginalLegacySwapRequest *r, const int *, unsigned, E1Snapshot *) {
        return gpuLayersReady && r != fencePendingReq;
    }
    bool mlContentFenceReady(const OriginalLegacySwapRequest *r) const {
        return gpuLayersReady && r != fencePendingReq;
    }
#include "methods.inc"
};

static OriginalLegacySwapRequest makeMlReq(OSObject *s[4], const uint32_t srect[4][4],
    const uint32_t drect[4][4], uint32_t upd, uint32_t comp, uint32_t bg,
    uint32_t dw = 1206, uint32_t dh = 2622) {
    OriginalLegacySwapRequest r = {};
    std::memcpy(r.raw + kRequestSurfaces, s, sizeof(OSObject *) * 4);
    for (unsigned l = 0; l < 4; ++l) {
        std::memcpy(r.raw + kRequestRect0 + l * 16, srect[l], 16);
        std::memcpy(r.raw + kRequestRect1 + l * 16, drect[l], 16);
    }
    uint32_t masks[3] = {upd, comp, bg};
    std::memcpy(r.raw + kRequestMasks, masks, 12);
    uint32_t dims[2] = {dw, dh};
    std::memcpy(r.raw + kRequestDims, dims, 8);
    return r;
}

int main() {
    static NativeDpuBackendOps v2Ops{};
    v2Ops.abiVersion = native_dpu::kBackendAbiVersionV2;
    v2Ops.structSize = sizeof(NativeDpuBackendOps);
    v2Ops.capabilities = native_dpu::kCapMultiLayer | native_dpu::kCapDefaultMultiLayer |
                         native_dpu::kCapUbwcCompanion | native_dpu::kCapFastFlip;
    v2Ops.name = "mock-fuxi-v2";
    v2Ops.canScanout = mockCanScanout;
    v2Ops.presentWithBackground = mockPresentBg;
    v2Ops.pollLatched = mockPollLatched;
    v2Ops.scanoutReleased = mockScanoutReleased;
    v2Ops.frameCounter = mockFrameCounter;
    v2Ops.reserveScanout = mockReserveScanout;
    v2Ops.blank = mockBlank;
    v2Ops.internalSlotMask = 0x0fffU;
    v2Ops.defaultMaxLayers = 4U;
    gDpuBackendOps = &v2Ops;

    std::vector<unsigned char> bootFb((1206 * 4 + 64) * 2622, 0);
    IOMemoryMap bootMap{bootFb.data(), 0xd4000000ULL, bootFb.size()};
    gVideo = PE_Video{0xd4000000ULL, 1206 * 4 + 64, 1206, 2622, 32, 1, 0};

    Display d;
    d.bootMapping = &bootMap;
    d.directPagesCap = 16384u;

    /* 1. directToBoot uses actual bootMapping PA and video.v_rowBytes (NOT hardcoded sheng 0xb8000000/0x2fa0)! */
    d.directToBoot();
    assert(gLastBootFlipIova == 0xd4000000U);
    assert(gLastBootFlipStride == 1206U * 4U + 64U);

    /* Initialize MultiLayerState with DP-safe mask 0x0f0fU first to test slot isolation. */
    IOSimpleLock lock{};
    Display::MultiLayerState state{};
    state.maxLayers = 4;
    state.slotMask = native_dpu::kDefaultSlotMaskMultiDpSafe; // 0x0f0fU: slots 4..7 & 12 FORBIDDEN!
    state.ubwcEnabled = true;
    state.planLock = &lock;
    for (unsigned l = 0; l < 4; ++l) {
        state.shownSlots[l] = state.pendingSlots[l] = state.stagedSlots[l] = -1;
    }
    d.ml = &state;

    /* 2. Allocate 8 surfaces -> MUST only use {0..3, 8..11}, NEVER {4..7} or 12! */
    std::vector<IOMemoryDescriptor *> mems;
    std::vector<FakeSurface *> surfs;
    gMappedSlotMask = 0;
    for (unsigned i = 0; i < 8; ++i) {
        auto *m = new IOMemoryDescriptor(0x90000000ULL + i * 0x100000ULL, 64 * 4096);
        auto *s = new FakeSurface(m, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
        mems.push_back(m);
        surfs.push_back(s);
        int sl = d.directSlot(s, m, 256, 256, false);
        assert(sl >= 0 && sl < 12);
        assert(sl < 4 || sl >= 8); // slots 4..7 NEVER allocated!
        if (i < 4) state.shownSlots[i] = sl;      // pin first 4 allocated slots as live shownSlots[0..3]
        else state.pendingSlots[i - 4] = sl;      // pin remaining 4 allocated slots as pendingSlots[0..3]
    }
    assert((gMappedSlotMask & 0x10f0U) == 0U);
    assert(gMappedSlotMask == 0x0f0fU);

    /* 3. Pinning test: evicting with 4 shownSlots + 4 pendingSlots pinned MUST fail (-1), never evicting a live slot! */
    IOMemoryDescriptor extraMem(0xa0000000ULL, 64 * 4096);
    FakeSurface extraSurf(&extraMem, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
    assert(d.directSlot(&extraSurf, &extraMem, 256, 256, false) == -1);
    for (unsigned l = 0; l < 4; ++l) state.pendingSlots[l] = -1;

    /* 4. Non-DP mask 0x0fffU (fuxi) allows all 12 slots 0..11, still NEVER slot 12! */
    state.slotMask = 0x0fffU;
    int slExtra = d.directSlot(&extraSurf, &extraMem, 256, 256, false);
    assert(slExtra >= 4 && slExtra <= 7);

    /* 5. Multi-layer validate + kick with 4 active layers, completed=0x1 (NOT disabled!), arbitrary ARGB bg,
          plus scaled layer triggering reserveScanout BEFORE gpuWroteLayers! */
    const uint32_t fullS[4] = {0, 0, 1206, 2622};
    const uint32_t subS[4]  = {0, 0, 256, 256};
    const uint32_t d0[4] = {0, 0, 1206, 2622};
    const uint32_t d1[4] = {10, 20, 256, 256};
    const uint32_t d2[4] = {300, 400, 512, 512}; // scaled 2x -> triggers reserveScanout!
    const uint32_t d3[4] = {800, 100, 256, 256};
    IOMemoryDescriptor mFull(0xb0000000ULL, 1206ULL * 4 * 2622 + 4096);
    FakeSurface sFull(&mFull, 1206, 2622, 1206 * 4, 1206ULL * 4 * 2622, 0x42475241U, 0);
    OSObject *lSurfs[4] = {&sFull, surfs[1], surfs[2], surfs[3]};
    uint32_t sRects[4][4], dRects[4][4];
    std::memcpy(sRects[0], fullS, 16); std::memcpy(dRects[0], d0, 16);
    std::memcpy(sRects[1], subS, 16);  std::memcpy(dRects[1], d1, 16);
    std::memcpy(sRects[2], subS, 16);  std::memcpy(dRects[2], d2, 16);
    std::memcpy(sRects[3], subS, 16);  std::memcpy(dRects[3], d3, 16);

    /* Note: completed=0x80000001 has bit 0 set, but surfaces[0]!=nullptr -> MUST stay active! */
    auto req4 = makeMlReq(lSurfs, sRects, dRects, 0x8000000fU, 0x80000001U, 0xff112233U);
    assert(d.validateSwapMultiLayer(&req4));
    /* Verify multiLayerFullFrameRequired() default (1 on macOS, 0 on iPadOS) and dpu-fullframe=0/1 override! */
    gBootArgDpuFullFrame = -1;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    assert(Display::multiLayerFullFrameRequired());
#else
    assert(!Display::multiLayerFullFrameRequired());
#endif
    gBootArgDpuFullFrame = 0;
    assert(!Display::multiLayerFullFrameRequired());
    gBootArgDpuFullFrame = 1;
    assert(Display::multiLayerFullFrameRequired());
    gBootArgDpuFullFrame = -1;

    gB.presentCalls = 0; gB.reserveCalls = 0; gB.lastNonZeroReserveCount = 0; d.armLatchCalls = 0;
    assert(d.kickOnceMultiLayer(&req4));
    assert(gB.presentCalls == 1);
    assert(gB.lastActiveMask == 0x0fU);
    assert(gB.lastBg == 0xff112233U);
    assert(gB.reserveCalls == 2 && gB.lastNonZeroReserveCount == 4u); // ALL 4 active layers reserved before fence + released after flip!
    assert(d.latchRequest == &req4 && d.armLatchCalls == 1);
    assert(state.pendingHasCounter && state.pendingStartCounter == 100);

    /* Simulate real latchTick() with CMD-mode frameCounter + CTL_FLUSH ordering (no double-pollLatched wipe!). */
    const unsigned pollBefore = gB.pollLatchedCalls;
    /* Case A: CTL_FLUSH cleared to 0 early while frameCounter has NOT advanced -> pollLatched MUST NOT run! */
    gB.ctlFlushReg = 0u;
    gNowUs += 1000;
    d.latchTick();
    assert(gB.pollLatchedCalls == pollBefore);
    assert(d.latchRequest == &req4);
    assert(gB.armedKeys[0] != 0u);
    /* Case B: frameCounter advances, but CTL_FLUSH is still pending -> pollLatched returns false, armedKeys intact! */
    gB.fc = 101;
    gB.ctlFlushReg = gB.pendingFlushMask;
    gNowUs += 1000;
    d.latchTick();
    assert(gB.pollLatchedCalls == pollBefore + 1);
    assert(gB.pollLatchedTrueCalls == 0);
    assert(d.latchRequest == &req4);
    assert(gB.armedKeys[0] != 0u);
    /* Case C: CTL_FLUSH clears -> pollLatched returns true ONCE, promotes armedKeys -> shownKeys (NON-ZERO!), retires req4! */
    gB.ctlFlushReg = 0u;
    gNowUs += 1000;
    d.latchTick();
    assert(gB.pollLatchedTrueCalls == 1);
    assert(gB.shownKeys[0] == 0xb0000000ULL);
    assert(d.latchRequest == nullptr && !d.transferred);
    assert(d.shownSlot == state.shownSlots[0]);

    /* 6. Disable layers 2..3 (surfaces[2]=surfaces[3]=nullptr) and verify cursor/layer-1-only update
          MUST still wait for hardware CTL_FLUSH latch before retiring (no mid-frame CTL_0/pendingFlushMask race)! */
    OSObject *only01[4] = {nullptr, surfs[1], nullptr, nullptr};
    auto reqDrop23 = makeMlReq(only01, sRects, dRects, 0x0000000cU, 0x0000000cU, 0);
    assert(d.validateSwapMultiLayer(&reqDrop23));
    gB.lastNonZeroReserveCount = 0;
    assert(d.kickOnceMultiLayer(&reqDrop23));
    assert(gB.lastNonZeroReserveCount == 2u); // Both unscaled active layers 0 & 1 reserved!
    assert(!gB.lastFastFlip);
    assert(gB.lastActiveMask == 0x03U);
    assert(d.latchRequest == &reqDrop23);
    gB.fc = 102; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(d.latchRequest == nullptr && !d.transferred);

    /* Move cursor/overlay (layer 1 only updated, same slot, layers 2..3 inactive):
       MUST arm latchRequest, MUST NOT call finishTransfer early, and MUST hold off any next swap until latch! */
    dRects[1][0] = 50; dRects[1][1] = 60;
    auto reqCursor = makeMlReq(only01, sRects, dRects, 0x00000002U, 0x00000000U, 0);
    assert(d.validateSwapMultiLayer(&reqCursor));
    const unsigned finBefore = d.finishCalls;
    const unsigned armBefore = d.armLatchCalls;
    const unsigned presBefore = gB.presentCalls;
    assert(d.kickOnceMultiLayer(&reqCursor));
    assert(d.latchRequest == &reqCursor);
    assert(d.transferred);
    assert(d.finishCalls == finBefore);
    assert(d.armLatchCalls == armBefore + 1);
    assert(gB.presentCalls == presBefore + 1);
    assert(!gB.lastFastFlip); // layer 1 geometry moved -> full reprogram with CTL_FLUSH_MASK_CTL!
    assert(state.pendingHasCounter && state.pendingStartCounter == 102);
    assert(state.nextLayerState[1].geom.dx == 50 && state.nextLayerState[1].geom.dy == 60);
    assert(state.curLayerState[1].geom.dx == 10 && state.curLayerState[1].geom.dy == 20); // not yet latched!

    /* A subsequent rotation swap arriving while cursor CTL_FLUSH is still pending MUST be held off (no CTL_0 overwrite!). */
    const uint32_t heldBefore = native_legacy_swapstat[5];
    auto reqRotDuringCursor = makeMlReq(lSurfs, sRects, dRects, 0x00000004U, 0x00000000U, 0);
    assert(d.validateSwapMultiLayer(&reqRotDuringCursor));
    assert(d.kickOnceMultiLayer(&reqRotDuringCursor));
    assert(native_legacy_swapstat[5] == heldBefore + 1);
    assert(gB.presentCalls == presBefore + 1); // MUST NOT overwrite CTL_0 / pendingFlushMask mid-frame!
    assert(d.latchRequest == &reqCursor);

    /* Complete cursor latch -> promotes curLayerState[1] and retires cleanly. */
    gB.fc = 103; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(d.latchRequest == nullptr && !d.transferred);
    assert(state.curLayerState[1].geom.dx == 50 && state.curLayerState[1].geom.dy == 60);

    /* 6b. Rotation layer-count & geometry transition: 2 layers -> 3 layers -> 2 layers -> 3 layers + fast-flip ping-pong! */
    /* Kick reqRotDuringCursor (re-enables layer 2: 2 -> 3 layers) -> MUST NOT fastFlip! */
    assert(d.kickOnceMultiLayer(&reqRotDuringCursor));
    assert(!gB.lastFastFlip && gB.lastActiveMask == 0x07U);
    gB.fc = 104; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(d.latchRequest == nullptr);

    /* Background-only update (updated=0x80000000, layer 0 unchanged) MUST also wait for latch! */
    OSObject *noSurfs[4] = {nullptr, nullptr, nullptr, nullptr};
    auto reqBgOnly = makeMlReq(noSurfs, sRects, dRects, 0x80000000U, 0x80000000U, 0xff445566U);
    assert(d.validateSwapMultiLayer(&reqBgOnly));
    assert(d.kickOnceMultiLayer(&reqBgOnly));
    assert(d.latchRequest == &reqBgOnly && !gB.lastFastFlip && gB.lastBg == 0xff445566U);
    gB.fc = 105; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(d.latchRequest == nullptr && state.curBackground == 0xff445566U);

    /* Abandoned speculative swap changing background to white MUST NOT leak into next partial swap without bit 31! */
    auto reqSpecBg = makeMlReq(noSurfs, sRects, dRects, 0x80000000U, 0x80000000U, 0xffffffffU);
    assert(d.validateSwapMultiLayer(&reqSpecBg));
    /* Never kick reqSpecBg; validate & kick a partial layer-1 swap without bit 31 instead. */
    dRects[1][0] = 64;
    auto reqPartialAfterSpec = makeMlReq(only01, sRects, dRects, 0x00000002U, 0x00000000U, 0);
    assert(d.validateSwapMultiLayer(&reqPartialAfterSpec));
    assert(d.kickOnceMultiLayer(&reqPartialAfterSpec));
    assert(gB.lastBg == 0xff445566U); // inherited curBackground, NOT abandoned white 0xffffffff!
    gB.fc = 106; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    d.removeValidated(&reqSpecBg);

    /* Same 3-layer layout with only layer-0 buffer swapped -> MUST fastFlip! */
    IOMemoryDescriptor mFullB(0xb4000000ULL, 1206ULL * 4 * 2622 + 4096);
    FakeSurface sFullB(&mFullB, 1206, 2622, 1206 * 4, 1206ULL * 4 * 2622, 0x42475241U, 0);
    OSObject *swap0Only[4] = {&sFullB, nullptr, nullptr, nullptr};
    auto reqPingPong = makeMlReq(swap0Only, sRects, dRects, 0x00000001U, 0x00000000U, 0);
    assert(d.validateSwapMultiLayer(&reqPingPong));
    assert(d.kickOnceMultiLayer(&reqPingPong));
    assert(gB.lastFastFlip && gB.lastActiveMask == 0x07U);
    gB.fc = 107; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(gB.shownKeys[0] == 0xb4000000ULL);

    /* 6c. Black blank swap: fills bootMapping with black and calls ops->blank(true) ONCE without a spurious boot flip! */
    std::memset(bootFb.data(), 0xaa, bootFb.size());
    const unsigned bootFlipsBeforeBlank = gBootFlipCalls;
    const unsigned blankBefore = gB.blankCalls;
    auto reqBlackBlank = makeMlReq(noSurfs, sRects, dRects, 0x8000000fU, 0x8000000fU, 0xff000000U);
    assert(d.validateSwapMultiLayer(&reqBlackBlank));
    assert(d.kickOnceMultiLayer(&reqBlackBlank));
    assert(gBootFlipCalls == bootFlipsBeforeBlank); // NO redundant directToBoot flip racing ops->blank(true)!
    assert(gB.blankCalls == blankBefore + 1 && gB.lastBlank);
    assert(d.directBoot && !d.hasBackendLayout);
    uint32_t blankPx = 0;
    std::memcpy(&blankPx, bootFb.data(), 4);
    assert(blankPx == 0xff000000U);

    /* Wake from blank into a 0-layer solid-color backdrop -> calls blank(false), samples frameCounter, forces full program! */
    auto reqSolidWake = makeMlReq(noSurfs, sRects, dRects, 0x80000000U, 0x80000000U, 0xff223344U);
    assert(d.validateSwapMultiLayer(&reqSolidWake));
    assert(d.kickOnceMultiLayer(&reqSolidWake));
    assert(gB.blankCalls == blankBefore + 2 && !gB.lastBlank);
    assert(!gB.lastFastFlip && gB.lastBg == 0xff223344U && !d.hasBackendLayout);
    assert(d.latchRequest == &reqSolidWake && state.pendingHasCounter && state.pendingStartCounter == 107);
    gB.fc = 108; gB.ctlFlushReg = 0u; gNowUs += 1000;
    d.latchTick();
    assert(d.latchRequest == nullptr && state.curBackground == 0xff223344U);

    /* 7b. Disassembly-proven per-layer field checks on BOTH iOS 27 and macOS 26:
           - Normal kern_SwapSetLayer defaults (rotation=0, uiEdgeMode=1, uiSoftEdgeCoverage=0.0f/-0.0f,
             flagBit9=1 on layers 0 & 2, EDRCompensation.enable=0) MUST be ACCEPTED.
           - Non-zero rotation[l] (1..7 at +0x268+l*4), uiEdgeMode[l] > 1 (+0x214+l*4),
             non-zero uiSoftEdgeCoverage[l] (+0x258+l*4), or EDRCompensation[l].enable=1 (+0x22d+l*9+8)
             MUST be REJECTED on BOTH iOS 27 and macOS 26. */
    {
        auto reqNormalIos = req4;
        for (unsigned l = 0; l < 4u; ++l) {
            const uint32_t edgeDefault = 1u;
            const uint32_t negZero = (l & 1u) ? 0x80000000u : 0x00000000u;
            std::memcpy(reqNormalIos.raw + 0x214u + l * 4u, &edgeDefault, 4);
            std::memcpy(reqNormalIos.raw + 0x258u + l * 4u, &negZero, 4);
        }
        reqNormalIos.raw[0x229u + 0u] = 1u; // QuartzCore unconditionally sets flags&0x200 on layers 0 & 2!
        reqNormalIos.raw[0x229u + 2u] = 1u;
        assert(d.validateSwapMultiLayer(&reqNormalIos));
        d.removeValidated(&reqNormalIos);

        for (uint32_t rot = 1u; rot <= 7u; ++rot) {
            auto reqRot = reqNormalIos;
            std::memcpy(reqRot.raw + 0x268u + 1u * 4u, &rot, 4);
            assert(!d.validateSwapMultiLayer(&reqRot));
        }

        auto reqBadEdge = reqNormalIos;
        const uint32_t badEdge = 2u;
        std::memcpy(reqBadEdge.raw + 0x214u + 2u * 4u, &badEdge, 4);
        assert(!d.validateSwapMultiLayer(&reqBadEdge));

        auto reqSoftEdge = reqNormalIos;
        const uint32_t negHalf = 0xbf000000u; // -0.5f
        std::memcpy(reqSoftEdge.raw + 0x258u + 0u * 4u, &negHalf, 4);
        assert(!d.validateSwapMultiLayer(&reqSoftEdge));

        auto reqEdrComp = reqNormalIos;
        reqEdrComp.raw[0x22du + 3u * 9u + 8u] = 1u; // EDRCompensation[3].enable = 1
        assert(!d.validateSwapMultiLayer(&reqEdrComp));

        // Non-updated or disabled layer carrying non-zero bytes in +0x268/+0x214/+0x258/+0x22d MUST NOT reject!
        OSObject *onlyLayer0[4] = {&sFull, nullptr, nullptr, nullptr};
        auto reqDisabledDirty = makeMlReq(onlyLayer0, sRects, dRects, 0x00000003U, 0x00000002U, 0);
        const uint32_t rot3 = 3u;
        std::memcpy(reqDisabledDirty.raw + 0x268u + 1u * 4u, &rot3, 4); // layer 1 disabled (surf==nullptr)
        std::memcpy(reqDisabledDirty.raw + 0x268u + 2u * 4u, &rot3, 4); // layer 2 not updated (!upd)
        assert(d.validateSwapMultiLayer(&reqDisabledDirty));
        d.removeValidated(&reqDisabledDirty);
        d.mlSyncValidatedState();
    }

    /* 7. UBWC coverage check uses layer source (256x256), NOT display dims (1206x2622),
          and hard-rejects (-2) when companion is registered but fails coverage/retain! */
    IOMemoryDescriptor ubwcSrc(0xc0000000ULL, 256 * 256 * 4);
    IOMemoryDescriptor ubwcComp(0xc1000000ULL, 4096 + 256 * 1024);
    FakeSurface ubwcSurf(&ubwcSrc, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
    gB.ubwcAnchor = 0xc0000000ULL;
    gB.ubwcComp = &ubwcComp;
    gB.ubwcTotal = 4096 + 256 * 1024;
    gB.ubwcOff = 4096;
    gB.ubwcPitch = 1024; // covers 256 px, would FAIL display width 1206!
    gB.ubwcFlag = 64;    // covers 256x256 (16*64=1024 <= 4096)!
    int slUbwc = d.directSlot(&ubwcSurf, &ubwcSrc, 256, 256, false);
    assert(slUbwc >= 0);
    assert(state.slots[slUbwc].ubwc.active);
    assert(state.slots[slUbwc].anchorPhysical == 0xc0000000ULL);
    assert(state.slots[slUbwc].physical == 0xc1000000ULL);
    assert(ubwcSrc.prepared == 0);  // matches caihong: linear memory completed immediately when companion used!
    assert(ubwcComp.prepared == 1);

    /* 7c. UBWC pixelOffset change on re-layout MUST force directSlot() staleness AND flipLayers() full reprogram! */
    native_dpu::LayerDesc ubwcL[native_dpu::kMaxLayers] = {};
    ubwcL[0].active = true;
    ubwcL[0].format = native_dpu::kFmtBgra8;
    ubwcL[0].stride = gB.ubwcPitch;
    ubwcL[0].iova = state.slots[slUbwc].iova;
    ubwcL[0].geom = {0, 0, 256, 256, 0, 0, 256, 256};
    ubwcL[0].ubwc = state.slots[slUbwc].ubwc;
    assert(d.flipLayers(ubwcL, 1, 0xff000000U));
    assert(!gB.lastFastFlip);
    /* Identical UBWC layout with different IOVA matches fast-flip. */
    ubwcL[0].iova += 0x04000000U;
    assert(d.flipLayers(ubwcL, 1, 0xff000000U));
    assert(gB.lastFastFlip);
    /* Different UBWC pixelOffset (8192 vs 4096) with identical pitch/flagPitch/geom MUST break fast-flip! */
    IOMemoryDescriptor ubwcComp2(0xc1800000ULL, 8192 + 256 * 1024);
    gB.ubwcComp = &ubwcComp2;
    gB.ubwcTotal = 8192 + 256 * 1024;
    gB.ubwcOff = 8192;
    /* directSlot() MUST detect pixelOffset change via native_dpu_query_ubwc_surface even if forceMatch=true! */
    gB.ubwcForceMatch = true;
    int slUbwc2 = d.directSlot(&ubwcSurf, &ubwcSrc, 256, 256, false);
    gB.ubwcForceMatch = false;
    assert(slUbwc2 >= 0 && state.slots[slUbwc2].ubwc.pixelOffset == 8192);
    ubwcL[0].iova = state.slots[slUbwc2].iova;
    ubwcL[0].ubwc = state.slots[slUbwc2].ubwc;
    assert(d.flipLayers(ubwcL, 1, 0xff000000U));
    assert(!gB.lastFastFlip); // MUST NOT reuse stale SSPP UBWC fetch layout when pixelOffset changed!

    /* Registered UBWC surface whose retain fails -> hard reject (-2), NEVER silently linear! */
    IOMemoryDescriptor ubwcBad(0xc2000000ULL, 256 * 256 * 4);
    FakeSurface ubwcBadSurf(&ubwcBad, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
    gB.ubwcAnchor = 0xc2000000ULL;
    gB.ubwcForceRetainFail = true;
    assert(d.directSlot(&ubwcBadSurf, &ubwcBad, 256, 256, false) == -2);
    gB.ubwcForceRetainFail = false;

    /* 7d. validateSwapMultiLayer() UBWC dry-run parity:
           - Populates dry[l].ubwc, dry[l].stride=ubwc.pixelPitch, dry[l].mrEligible=false with zero prepare() leak.
           - Propagates ubwc through valLayerState across partial updates.
           - Rejects SmartDMA-incompatible UBWC multi-layer combos at validateSwap (no silent kick drop!).
           - Rejects invalid UBWC coverage / in-place pitch mismatch at validateSwap (matching directSlot hard-reject). */
    {
        IOMemoryDescriptor ubwcValSrc(0xc4000000ULL, 256 * 256 * 4);
        IOMemoryDescriptor ubwcValComp(0xc5000000ULL, 4096 + 256 * 1280);
        FakeSurface ubwcValSurf(&ubwcValSrc, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
        gB.ubwcAnchor = 0xc4000000ULL;
        gB.ubwcComp = &ubwcValComp;
        gB.ubwcTotal = 4096 + 256 * 1280;
        gB.ubwcOff = 4096;
        gB.ubwcPitch = 1280; // wider than linear stride 1024 (valid for companion UBWC!)
        gB.ubwcFlag = 64;

        uint32_t uSRects[4][4], uDRects[4][4];
        std::memcpy(uSRects, sRects, sizeof(sRects));
        std::memcpy(uDRects, dRects, sizeof(dRects));
        uDRects[1][0] = 10; uDRects[1][1] = 20; uDRects[1][2] = 256; uDRects[1][3] = 256; // unscaled UBWC on layer 1
        uDRects[2][0] = 300; uDRects[2][1] = 400; uDRects[2][2] = 512; uDRects[2][3] = 512; // scaled 2x on layer 2
        uDRects[3][0] = 650; uDRects[3][1] = 100; uDRects[3][2] = 512; uDRects[3][3] = 512; // scaled 2x on layer 3 (650+512=1162 <= 1206)

        // 4 layers: layer 0 (unscaled linear -> mrEligible=true), layer 1 (unscaled UBWC -> mrEligible=false!),
        // layers 2 & 3 (scaled -> mrEligible=false). Only 1 mrEligible layer -> SmartDMA 4-layer pack MUST REJECT!
        OSObject *uSurfs4[4] = {&sFull, &ubwcValSurf, surfs[2], surfs[3]};
        auto reqUbwcSmartDmaFail = makeMlReq(uSurfs4, uSRects, uDRects, 0x0000000fU, 0x00000000U, 0);
        gB.canScanoutEnforceSmartDma = true;
        const unsigned scanBefore = gB.canScanoutCalls;
        assert(!d.validateSwapMultiLayer(&reqUbwcSmartDmaFail));
        assert(gB.canScanoutCalls == scanBefore + 1);
        assert(ubwcValSrc.prepared == 0);
        assert(gB.lastDryLayers[1].ubwc.active);
        assert(gB.lastDryLayers[1].ubwc.pixelOffset == 4096u);
        assert(gB.lastDryLayers[1].ubwc.pixelPitch == 1280u);
        assert(gB.lastDryLayers[1].stride == 1280u);
        assert(!gB.lastDryLayers[1].mrEligible);
        assert(gB.lastDryLayers[0].mrEligible);

        // Same 4 layers with layer 1 NON-UBWC (linear) -> 2 mrEligible layers (0 & 1) -> SmartDMA pack ACCEPTS!
        OSObject *linSurfs4[4] = {&sFull, surfs[1], surfs[2], surfs[3]};
        auto reqLinSmartDmaOk = makeMlReq(linSurfs4, uSRects, uDRects, 0x0000000fU, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqLinSmartDmaOk));
        assert(!gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].mrEligible);
        d.removeValidated(&reqLinSmartDmaOk);
        d.mlSyncValidatedState();

        // 2 layers (layer 0 linear + layer 1 UBWC) -> ACCEPTED, populates valLayerState[1].ubwc,
        // and propagates ubwc + mrEligible=false into a subsequent partial swap updating only layer 0!
        OSObject *uSurfs2[4] = {&sFull, &ubwcValSurf, nullptr, nullptr};
        auto reqUbwc2 = makeMlReq(uSurfs2, uSRects, uDRects, 0x0000000fU, 0x0000000cU, 0);
        assert(d.validateSwapMultiLayer(&reqUbwc2));
        assert(ubwcValSrc.prepared == 0);
        assert(state.valLayerState[1].ubwc.active && state.valLayerState[1].stride == 1280u);

        OSObject *uSwap0Only[4] = {&sFullB, nullptr, nullptr, nullptr};
        auto reqUbwcPartial0 = makeMlReq(uSwap0Only, uSRects, uDRects, 0x00000001U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqUbwcPartial0));
        assert(gB.lastDryLayers[1].ubwc.active);
        assert(gB.lastDryLayers[1].stride == 1280u);
        assert(!gB.lastDryLayers[1].mrEligible);

        // Partial swap adding scaled layers 2 & 3 on top of inherited UBWC layer 1 -> STILL REJECTED!
        OSObject *addScaled23[4] = {nullptr, nullptr, surfs[2], surfs[3]};
        auto reqAddScaled23 = makeMlReq(addScaled23, uSRects, uDRects, 0x0000000cU, 0x00000000U, 0);
        assert(!d.validateSwapMultiLayer(&reqAddScaled23));
        assert(gB.lastDryLayers[1].ubwc.active && !gB.lastDryLayers[1].mrEligible);

        d.removeValidated(&reqUbwcPartial0);
        d.removeValidated(&reqUbwc2);
        d.mlSyncValidatedState();
        gB.canScanoutEnforceSmartDma = false;

        // Invalid UBWC coverage (ubwcPitch=512 < 256*4=1024) -> hard rejected at validateSwapMultiLayer()!
        gB.ubwcPitch = 512;
        assert(!d.validateSwapMultiLayer(&reqUbwc2));
        assert(ubwcValSrc.prepared == 0);

        // In-place UBWC (ubwcComp == nullptr) with stride (1024) != ubwcPitch (1280) -> rejected at validateSwap!
        gB.ubwcComp = nullptr;
        gB.ubwcPitch = 1280;
        assert(!d.validateSwapMultiLayer(&reqUbwc2));
        assert(ubwcValSrc.prepared == 0);

        // In-place UBWC with matching pitch & sufficient buffer length -> ACCEPTED!
        IOMemoryDescriptor ubwcInPlace(0xc6000000ULL, 4096 + 256 * 1024);
        FakeSurface ubwcInPlaceSurf(&ubwcInPlace, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
        gB.ubwcAnchor = 0xc6000000ULL;
        gB.ubwcComp = nullptr;
        gB.ubwcTotal = 4096 + 256 * 1024;
        gB.ubwcOff = 4096;
        gB.ubwcPitch = 1024;
        gB.ubwcFlag = 64;
        OSObject *uInPlace2[4] = {&sFull, &ubwcInPlaceSurf, nullptr, nullptr};
        auto reqInPlace = makeMlReq(uInPlace2, uSRects, uDRects, 0x0000000fU, 0x0000000cU, 0);
        assert(d.validateSwapMultiLayer(&reqInPlace));
        assert(ubwcInPlace.prepared == 0);
        assert(gB.lastDryLayers[1].ubwc.active && !gB.lastDryLayers[1].mrEligible);
        d.removeValidated(&reqInPlace);
        d.mlSyncValidatedState();
        gB.ubwcAnchor = 0;
    }

    /* 7e. kickOnceMultiLayer() failure while another swap is STILL queued MUST resync valLayerState
           (purging the failed swap's unlatched layer edits while preserving the queued swap's updated layers). */
    {
        // Latch a known 2-layer baseline: layer 0 = sFull (1206x2622), layer 1 = surfs[1] at dx=10.
        uint32_t bSRects[4][4], bDRects[4][4];
        std::memcpy(bSRects, sRects, sizeof(sRects));
        std::memcpy(bDRects, dRects, sizeof(dRects));
        bDRects[1][0] = 10; bDRects[1][1] = 20; bDRects[1][2] = 256; bDRects[1][3] = 256;
        OSObject *baseSurfs[4] = {&sFull, surfs[1], nullptr, nullptr};
        auto reqBase = makeMlReq(baseSurfs, bSRects, bDRects, 0x8000000fU, 0x8000000cU, 0xff010203U);
        assert(d.validateSwapMultiLayer(&reqBase));
        assert(d.kickOnceMultiLayer(&reqBase));
        gB.fc = 109; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(state.curLayerState[0].active && state.curLayerState[1].active && !state.curLayerState[2].active);
        assert(state.curLayerState[1].geom.dx == 10u);

        // Queue swap A (enables layer 2) followed by swap B (updates only layer 1 to dx=123, inherits layer 2 from A).
        OSObject *surfsA[4] = {nullptr, nullptr, surfs[2], nullptr};
        auto reqFailA = makeMlReq(surfsA, bSRects, bDRects, 0x00000004U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqFailA));
        assert(state.valLayerState[2].active);

        bDRects[1][0] = 123;
        OSObject *surfsB[4] = {nullptr, surfs[1], nullptr, nullptr};
        auto reqQueuedB = makeMlReq(surfsB, bSRects, bDRects, 0x00000002U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqQueuedB));
        assert(state.valLayerState[2].active && state.valLayerState[1].geom.dx == 123u);
        assert(d.mlValidatedCount() == 2u);

        // Force swap A to fail at kickOnceMultiLayer() while swap B is still queued!
        gB.presentForceFail = true;
        assert(d.kickOnceMultiLayer(&reqFailA));
        gB.presentForceFail = false;
        assert(d.mlValidatedCount() == 1u); // reqQueuedB still queued!
        // valLayerState[2] MUST be purged back to curLayerState[2] (inactive), while reqQueuedB's dx=123 is preserved!
        assert(!state.valLayerState[2].active);
        assert(state.valLayerState[1].active && state.valLayerState[1].geom.dx == 123u);

        d.removeValidated(&reqQueuedB);
        d.mlSyncValidatedState();
    }

    /* 7f. P1 #1 regression: steady-state 120 Hz swaps on cached companion-UBWC (and linear) surfaces
           MUST perform 0 prepare()/complete() calls in validateSwapMultiLayer(), while still observing
           live native_dpu_query_ubwc_surface() metadata updates and falling back cleanly on cache miss
           or after slot eviction / stop(). */
    {
        IOMemoryDescriptor ubwcHotSrc(0xc8000000ULL, 256 * 256 * 4);
        IOMemoryDescriptor ubwcHotComp(0xc9000000ULL, 4096 + 256 * 1280);
        FakeSurface ubwcHotSurf(&ubwcHotSrc, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
        gB.ubwcAnchor = 0xc8000000ULL;
        gB.ubwcComp = &ubwcHotComp;
        gB.ubwcTotal = 4096 + 256 * 1280;
        gB.ubwcOff = 4096;
        gB.ubwcPitch = 1280;
        gB.ubwcFlag = 64;

        uint32_t hSRects[4][4], hDRects[4][4];
        std::memcpy(hSRects, sRects, sizeof(sRects));
        std::memcpy(hDRects, dRects, sizeof(dRects));
        hDRects[1][0] = 10; hDRects[1][1] = 20; hDRects[1][2] = 256; hDRects[1][3] = 256;

        OSObject *hotSurfs[4] = {&sFull, &ubwcHotSurf, nullptr, nullptr};
        auto reqHotFirst = makeMlReq(hotSurfs, hSRects, hDRects, 0x8000000fU, 0x8000000cU, 0xff000000U);

        // First swap (cache miss before directSlot): exactly 1 prepare/complete on ubwcHotSrc, 0 leaked.
        assert(ubwcHotSrc.prepareCount == 0u && ubwcHotSrc.completeCount == 0u);
        assert(d.validateSwapMultiLayer(&reqHotFirst));
        assert(ubwcHotSrc.prepareCount == 1u && ubwcHotSrc.completeCount == 1u && ubwcHotSrc.prepared == 0);
        assert(gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].ubwc.pixelOffset == 4096u);
        assert(gB.lastDryLayers[1].ubwc.pixelPitch == 1280u && gB.lastDryLayers[1].stride == 1280u);
        assert(!gB.lastDryLayers[1].mrEligible);

        // Kick + latch installs ubwcHotSurf into ml->slots[] + ml->slotAnchors[] (companion keeps ubwcHotSrc.prepared == 0!).
        assert(d.kickOnceMultiLayer(&reqHotFirst));
        gB.fc = 110; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(ubwcHotSrc.prepared == 0); // companion-UBWC unwired linear descriptor (wireCount == 0)!
        assert(d.mlLookupSlotAnchor(&ubwcHotSurf, &ubwcHotSrc) == 0xc8000000ULL);
        assert(d.mlLookupSlotAnchor(&sFull, &mFull) == 0xb0000000ULL);

        // 10 steady-state repeated swaps on cached companion-UBWC + cached linear: ZERO prepare()/complete() churn!
        const unsigned hotPrepSteady = ubwcHotSrc.prepareCount;
        const unsigned hotCompSteady = ubwcHotSrc.completeCount;
        const unsigned fullPrepSteady = mFull.prepareCount;
        const unsigned fullCompSteady = mFull.completeCount;
        for (unsigned frame = 0; frame < 10u; ++frame) {
            auto reqSteady = makeMlReq(hotSurfs, hSRects, hDRects, 0x00000003U, 0x00000000U, 0);
            assert(d.validateSwapMultiLayer(&reqSteady));
            assert(gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].ubwc.pixelOffset == 4096u);
            assert(gB.lastDryLayers[1].stride == 1280u && !gB.lastDryLayers[1].mrEligible);
            assert(d.kickOnceMultiLayer(&reqSteady));
            gB.fc = 111u + frame; gB.ctlFlushReg = 0u; gNowUs += 1000;
            d.latchTick();
        }
        assert(ubwcHotSrc.prepareCount == hotPrepSteady && ubwcHotSrc.completeCount == hotCompSteady);
        assert(mFull.prepareCount == fullPrepSteady && mFull.completeCount == fullCompSteady);
        assert(ubwcHotSrc.prepared == 0);

        // Live UBWC metadata update on cached surface: still 0 prepare()/complete(), immediately reflected in dry-run!
        gB.ubwcOff = 8192;
        gB.ubwcPitch = 1536;
        gB.ubwcTotal = 8192 + 256 * 1536;
        auto reqLiveMeta = makeMlReq(hotSurfs, hSRects, hDRects, 0x00000003U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqLiveMeta));
        assert(ubwcHotSrc.prepareCount == hotPrepSteady && ubwcHotSrc.completeCount == hotCompSteady);
        assert(gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].ubwc.pixelOffset == 8192u);
        assert(gB.lastDryLayers[1].ubwc.pixelPitch == 1536u && gB.lastDryLayers[1].stride == 1536u);
        d.removeValidated(&reqLiveMeta);
        d.mlSyncValidatedState();

        // Live UBWC metadata regression (invalid pitch 512 < 1024): rejected immediately with 0 prepare()/complete()!
        gB.ubwcPitch = 512;
        assert(!d.validateSwapMultiLayer(&reqLiveMeta));
        assert(ubwcHotSrc.prepareCount == hotPrepSteady && ubwcHotSrc.completeCount == hotCompSteady);

        // Live UBWC unregister on cached surface: immediately seen as linear (mrEligible=true) with 0 prepare()/complete()!
        gB.ubwcAnchor = 0;
        assert(d.validateSwapMultiLayer(&reqLiveMeta));
        assert(ubwcHotSrc.prepareCount == hotPrepSteady && ubwcHotSrc.completeCount == hotCompSteady);
        assert(!gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].mrEligible);
        assert(gB.lastDryLayers[1].stride == 1024u);
        d.removeValidated(&reqLiveMeta);
        d.mlSyncValidatedState();

        // Slot eviction clears ml->slotAnchors[]: unpin ubwcHotSurf, evict all 12 slots, migrate basePa -> clean miss!
        OSObject *unpinSurfs[4] = {&sFull, nullptr, nullptr, nullptr};
        auto reqUnpin = makeMlReq(unpinSurfs, hSRects, hDRects, 0x00000003U, 0x00000002U, 0);
        assert(d.validateSwapMultiLayer(&reqUnpin));
        assert(d.kickOnceMultiLayer(&reqUnpin));
        gB.fc = 130; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        // Also clear shownSlots[0] via directToBoot so all 12 slots can be evicted cleanly.
        d.directToBoot();
        std::vector<IOMemoryDescriptor *> evictMems;
        std::vector<FakeSurface *> evictSurfs;
        for (unsigned i = 0; i < 12u; ++i) {
            auto *em = new IOMemoryDescriptor(0xd0000000ULL + i * 0x100000ULL, 64 * 4096);
            auto *es = new FakeSurface(em, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
            evictMems.push_back(em);
            evictSurfs.push_back(es);
            assert(d.directSlot(es, em, 256, 256, false) >= 0);
        }
        assert(d.mlLookupSlotAnchor(&ubwcHotSurf, &ubwcHotSrc) == 0u);
        // Simulate page-0 migration after eviction: fallback prepare() MUST observe the new anchor PA!
        ubwcHotSrc.basePa = 0xca000000ULL;
        gB.ubwcAnchor = 0xca000000ULL;
        gB.ubwcOff = 4096;
        gB.ubwcPitch = 1280;
        gB.ubwcTotal = 4096 + 256 * 1280;
        const unsigned prepBeforeMiss = ubwcHotSrc.prepareCount;
        const unsigned compBeforeMiss = ubwcHotSrc.completeCount;
        auto reqAfterEvict = makeMlReq(hotSurfs, hSRects, hDRects, 0x8000000fU, 0x8000000cU, 0xff000000U);
        assert(d.validateSwapMultiLayer(&reqAfterEvict));
        assert(ubwcHotSrc.prepareCount == prepBeforeMiss + 1u);
        assert(ubwcHotSrc.completeCount == compBeforeMiss + 1u);
        assert(ubwcHotSrc.prepared == 0);
        assert(gB.lastDryLayers[1].ubwc.active && gB.lastDryLayers[1].ubwc.pixelPitch == 1280u);
        d.removeValidated(&reqAfterEvict);
        d.mlSyncValidatedState();
        // Verify mlClearAllSlotAnchors() (invoked in stop()) clears every anchor cleanly.
        d.mlClearAllSlotAnchors();
        assert(d.mlLookupSlotAnchor(evictSurfs[0], evictMems[0]) == 0u);
        gB.ubwcAnchor = 0;
        // Release eviction slots cleanly before freeing eviction descriptors/surfaces.
        for (unsigned k = 0; k < 12u; ++k) {
            if (state.slots[k].surface) {
                if (state.slots[k].compMemory) { state.slots[k].compMemory->complete(); OSSafeReleaseNULL(state.slots[k].compMemory); }
                else if (state.slots[k].memory) { state.slots[k].memory->complete(); }
                OSSafeReleaseNULL(state.slots[k].memory);
                OSSafeReleaseNULL(state.slots[k].surface);
                state.slots[k] = {};
            }
        }
        for (auto *es : evictSurfs) delete es;
        for (auto *em : evictMems) delete em;
    }

    /* 7g. P1 #2 regression: mlPruneStaleValidated() and directToBoot() / single-layer GPU/CPU fallback
           MUST resync valLayerState and valBackground cleanly across subsequent partial swaps. */
    {
        // Re-establish a clean 1-layer DPU baseline (layer 0 = sFull, bg = 0xff0a0b0c, directBoot = false).
        uint32_t pSRects[4][4], pDRects[4][4];
        std::memcpy(pSRects, sRects, sizeof(sRects));
        std::memcpy(pDRects, dRects, sizeof(dRects));
        pDRects[1][0] = 10; pDRects[1][1] = 20; pDRects[1][2] = 256; pDRects[1][3] = 256;
        pDRects[2][0] = 333; pDRects[2][1] = 400; pDRects[2][2] = 256; pDRects[2][3] = 256;
        OSObject *base1[4] = {&sFull, nullptr, nullptr, nullptr};
        auto reqPBase = makeMlReq(base1, pSRects, pDRects, 0x8000000fU, 0x8000000eU, 0xff0a0b0cU);
        assert(d.validateSwapMultiLayer(&reqPBase));
        assert(d.kickOnceMultiLayer(&reqPBase));
        gB.fc = 140; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(!d.directBoot);
        assert(state.curLayerState[0].active && !state.curLayerState[1].active && !state.curLayerState[2].active);
        assert(state.curBackground == 0xff0a0b0cU);

        // Part A: mlPruneStaleValidated() drops abandoned UBWC layer-1 + background swap >20 ms old
        //         while preserving a newer live queued swap on layer 2!
        IOMemoryDescriptor pUbwcSrc(0xcc000000ULL, 256 * 256 * 4);
        IOMemoryDescriptor pUbwcComp(0xcd000000ULL, 4096 + 256 * 1280);
        FakeSurface pUbwcSurf(&pUbwcSrc, 256, 256, 1024, 256 * 1024, 0x42475241U, 0);
        gB.ubwcAnchor = 0xcc000000ULL;
        gB.ubwcComp = &pUbwcComp;
        gB.ubwcTotal = 4096 + 256 * 1280;
        gB.ubwcOff = 4096;
        gB.ubwcPitch = 1280;
        gB.ubwcFlag = 64;
        OSObject *abandonedSurfs[4] = {nullptr, &pUbwcSurf, nullptr, nullptr};
        auto reqAbandoned = makeMlReq(abandonedSurfs, pSRects, pDRects, 0x80000002U, 0x00000000U, 0xffdeadbeU);
        assert(d.validateSwapMultiLayer(&reqAbandoned));
        assert(state.valLayerState[1].active && state.valLayerState[1].ubwc.active);
        assert(state.valBackground == 0xffdeadbeU);

        // Queue a live swap updating ONLY layer 2 (inherits layer 1 from abandoned plan until pruned).
        OSObject *queuedSurfs[4] = {nullptr, nullptr, surfs[2], nullptr};
        auto reqQueued = makeMlReq(queuedSurfs, pSRects, pDRects, 0x00000004U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqQueued));
        d.pendingReq = &reqQueued; // marks reqQueued as live/queued; reqAbandoned is neither live nor queued!
        assert(d.mlValidatedCount() == 2u);
        assert(state.valLayerState[1].active && state.valLayerState[2].active);

        // Advance >20 ms and prune -> reqAbandoned deleted AND valLayerState resynced atomically!
        gNowUs += 25000;
        d.mlPruneStaleValidated();
        assert(d.mlValidatedCount() == 1u && d.mlIsValidated(&reqQueued) && !d.mlIsValidated(&reqAbandoned));
        assert(state.valLayerState[0].active);
        assert(!state.valLayerState[1].active && !state.valLayerState[1].ubwc.active); // purged!
        assert(state.valLayerState[2].active && state.valLayerState[2].geom.dx == 333u); // preserved!
        assert(state.valBackground == 0xff0a0b0cU); // restored to curBackground!

        // Subsequent partial swap updating ONLY layer 0 sees clean post-prune state (no phantom UBWC layer 1)!
        OSObject *partial0[4] = {&sFullB, nullptr, nullptr, nullptr};
        auto reqPartialPostPrune = makeMlReq(partial0, pSRects, pDRects, 0x00000001U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqPartialPostPrune));
        assert(gB.lastDryLayers[0].active && !gB.lastDryLayers[1].active && gB.lastDryLayers[2].active);
        d.pendingReq = nullptr;
        d.removeValidated(&reqPartialPostPrune);
        d.removeValidated(&reqQueued);
        d.mlSyncValidatedState();
        gB.ubwcAnchor = 0;

        // Part B: directToBoot() alone zeroes both curLayerState and valLayerState / valBackground!
        d.directToBoot();
        assert(d.directBoot);
        for (unsigned l = 0; l < 4u; ++l) {
            assert(!state.curLayerState[l].active);
            assert(!state.valLayerState[l].active);
        }
        assert(state.curBackground == 0u && state.valBackground == 0u);

        // Part C: kickOnceMultiLayer() returning false (single-layer GPU/CPU fallback -> directToBoot() -> finishTransfer())
        //         MUST leave valLayerState[0] inactive after retiring the fallback swap!
        assert(d.validateSwapMultiLayer(&reqPBase));
        assert(d.kickOnceMultiLayer(&reqPBase));
        gB.fc = 141; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(!d.directBoot && state.curLayerState[0].active && state.valLayerState[0].active);

        auto reqSingleFb = makeMlReq(base1, pSRects, pDRects, 0x8000000fU, 0x8000000eU, 0xff111111U);
        assert(d.validateSwapMultiLayer(&reqSingleFb));
        assert(state.valLayerState[0].active && state.valBackground == 0xff111111U);
        gB.presentForceFail = true;
        assert(!d.kickOnceMultiLayer(&reqSingleFb)); // returns false -> kickOnce() single-layer fallback!
        gB.presentForceFail = false;
        d.directToBoot();
        d.finishTransfer(&reqSingleFb, false, mach_absolute_time());
        assert(d.directBoot && d.mlValidatedCount() == 0u);
        assert(!state.curLayerState[0].active && !state.valLayerState[0].active);
        assert(state.curBackground == 0u && state.valBackground == 0u);

        // Subsequent partial swap updating ONLY layer 1 MUST NOT see phantom layer 0 from reqSingleFb!
        OSObject *partial1Only[4] = {nullptr, surfs[1], nullptr, nullptr};
        auto reqPartialAfterFb = makeMlReq(partial1Only, pSRects, pDRects, 0x00000002U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqPartialAfterFb));
        assert(!gB.lastDryLayers[0].active && gB.lastDryLayers[1].active);
        d.removeValidated(&reqPartialAfterFb);

        // Part D: Second consecutive single-layer fallback while directBoot is ALREADY true, with a queued
        //         swap reqQueued2 behind it: retireSwap() (GPU early-retire path) purges reqFb2 from valLayerState[0]
        //         while preserving reqQueued2's layer-1 update!
        assert(d.directBoot);
        auto reqFb2 = makeMlReq(base1, pSRects, pDRects, 0x00000001U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqFb2));
        pDRects[1][0] = 77;
        auto reqQueued2 = makeMlReq(partial1Only, pSRects, pDRects, 0x00000002U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqQueued2));
        assert(state.valLayerState[0].active && state.valLayerState[1].active && state.valLayerState[1].geom.dx == 77u);
        gB.presentForceFail = true;
        assert(!d.kickOnceMultiLayer(&reqFb2));
        gB.presentForceFail = false;
        d.directToBoot(); // already directBoot == true
        assert(d.retireSwap(&reqFb2, true, 0)); // GPU early-retire path
        assert(d.mlValidatedCount() == 1u);
        assert(!state.valLayerState[0].active); // reqFb2 purged!
        assert(state.valLayerState[1].active && state.valLayerState[1].geom.dx == 77u); // reqQueued2 preserved!
        d.removeValidated(&reqQueued2);
        assert(!state.valLayerState[1].active);
    }

    /* 7h. HW-VBlank latch-scheduling & idle-burst frameCounter hygiene regressions:
           1. Genuine HW VBlank IRQ beating Stage-1 coarse latchTimer MUST clear latchCoarseWake before
              latchTick() so finishLatch() locks vsyncPllAnchor (never CoarseOvershoot / never resets anchor to 0)
              and preserves latchCoarseWake==true for any chained swap kicked synchronously inside latchTick().
           2. Waking from short idle (< 33.3 ms after hwVblankTick disarmed VBlank) MUST arm sheng_dpu_vblank_arm(true)
              AFTER sheng_display_standby_wait_awake() and BEFORE ops->frameCounter() so frame 1 of a burst gets
              pendingHasCounter==true (while long idle > 33.3 ms still safely falls back to CTL_FLUSH).
           3. flipLayers() failure clears pendingHasCounter and disarms VBlank only when !vsyncWanted();
              ABI v1 backends (sheng/macOS without frameCounter) do NOT call sheng_dpu_vblank_arm before flipLayers(). */
    {
        d.gopVsyncPll = true;
        d.gopLatch2Stage = true;
        d.gopHwVblank = true;
        d.vsyncInterval = 200000ULL; // 120 Hz @ 24 MHz (8333.33 us)
        d.latchLeadAbs = 7200ULL;    // 300 us
        d.latchPollAbs = 3600ULL;    // 150 us
        d.latchCoarseSleeps = 0;
        d.latchFinePolls = 0;
        d.latchCoarseOvershoots = 0;
        native_legacy_latch_stats[0] = native_legacy_latch_stats[1] = native_legacy_latch_stats[2] = 0;
        d.vsyncWantedFlag = false;
        d.vsyncArmed = false;

        gNowUs = 100000ULL;
        const uint64_t v0Us = gNowUs;
        d.vsyncPllAnchor = v0Us * 24ULL;
        gVblankArmed = true;
        gFcRequiresVblankArmed = true;
        gFcLastVblankUs = v0Us;
        gB.fc = 200u;

        OSObject *hvSurfsA[4] = {&sFull, nullptr, nullptr, nullptr};
        OSObject *hvSurfsB[4] = {&sFullB, nullptr, nullptr, nullptr};

        // Part 1A: Genuine HW VBlank beats Stage-1 coarse wake -> 0 CoarseOvershoot, anchor stays locked, next frame stays Stage-1!
        gNowUs = v0Us + 2000ULL; // 2 ms into frame -> Stage-1 coarse sleep (latchCoarseWake == true)
        auto reqHv1 = makeMlReq(hvSurfsA, sRects, dRects, 0x8000000fU, 0x8000000eU, 0xff000000U);
        assert(d.validateSwapMultiLayer(&reqHv1));
        assert(d.kickOnceMultiLayer(&reqHv1));
        assert(d.latchRequest == &reqHv1);
        assert(d.latchCoarseWake && d.latchTimerObj.armed);
        assert(d.latchCoarseSleeps == 1u && d.latchFinePolls == 0u);
        assert(state.pendingHasCounter && state.pendingStartCounter == 200u);

        // HW VBlank IRQ fires at v0 + 8333 us before coarse timer fires!
        const unsigned cancelsBefore = d.latchTimerObj.cancelCalls;
        gNowUs = v0Us + 8353ULL;
        gHwVblankLastAbs = (v0Us + 8333ULL) * 24ULL;
        gFcLastVblankUs = v0Us + 8333ULL;
        gB.fc = 201u;
        gB.ctlFlushReg = 0u;
        d.hwVblankTick();
        assert(d.latchTimerObj.cancelCalls == cancelsBefore + 1u);
        assert(d.latchRequest == nullptr && !d.transferred);
        assert(!d.latchCoarseWake);
        assert(d.latchCoarseOvershoots == 0u && native_legacy_latch_stats[2] == 0u);
        assert(d.vsyncPllAnchor == gNowUs * 24ULL); // locked, NOT reset to 0!
        // Because !vsyncWanted() && !latchRequest, hwVblankTick() disarmed HW VBlank on idle.
        assert(!gVblankArmed);

        // Part 1B: Short idle gap (18.666 ms < 33.3 ms stale window) after hwVblankTick() disarmed VBlank:
        //          kickOnceMultiLayer() MUST arm VBlank AFTER standby_wait_awake() and BEFORE frameCounter(),
        //          capturing pendingHasCounter==true on frame 1 of the burst AND still entering Stage-1 coarse sleep!
        gNowUs = gFcLastVblankUs + 16666ULL + 2000ULL; // 18.666 ms (< 33.333 ms stale), ~2 ms past v3 edge!
        gLastStandbySeq = gFirstVblankArmTrueSeq = gLastFcSeq = gLastPresentSeq = 0;
        const unsigned standbyBefore = gStandbyWaitCalls;
        auto reqBurst1 = makeMlReq(hvSurfsB, sRects, dRects, 0x00000001U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqBurst1));
        assert(d.kickOnceMultiLayer(&reqBurst1));
        assert(gVblankArmed && gStandbyWaitCalls == standbyBefore + 1u);
        assert(gLastStandbySeq > 0u && gFirstVblankArmTrueSeq > gLastStandbySeq);
        assert(gLastFcSeq > gFirstVblankArmTrueSeq && gLastPresentSeq > gLastFcSeq);
        assert(state.pendingHasCounter && state.pendingStartCounter == 201u);
        // Because vsyncPllAnchor stayed locked (non-zero, <= 16 frames old), frame 1 uses Stage-1 coarse sleep!
        assert(d.latchCoarseWake && d.latchCoarseSleeps == 2u && d.latchFinePolls == 0u);

        // Verify premature CTL_FLUSH==0 before next TE does NOT call pollLatched() or wipe armedKeys!
        const unsigned pollsBeforeBurst = gB.pollLatchedCalls;
        gB.ctlFlushReg = 0u;
        d.latchTick();
        assert(gB.pollLatchedCalls == pollsBeforeBurst);
        assert(d.latchRequest == &reqBurst1 && gB.armedKeys[0] != 0u);
        // Re-arm Stage-1 coarse wake to test chained swap kicked synchronously inside hwVblankTick() -> latchTick()!
        d.latchCoarseWake = true;
        auto reqChained = makeMlReq(hvSurfsA, sRects, dRects, 0x00000001U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqChained));
        d.chainKickReq = &reqChained;
        gNowUs = gFcLastVblankUs + 25000ULL + 500ULL; // 500 us past TE -> chained flip has rem ~7.8 ms > 450 us!
        gHwVblankLastAbs = (gFcLastVblankUs + 25000ULL) * 24ULL;
        gFcLastVblankUs += 25000ULL;
        gB.fc = 202u;
        gB.ctlFlushReg = 0u;
        d.hwVblankTick();
        // reqBurst1 latched with 0 overshoots, and reqChained was kicked inside latchTick():
        // hwVblankTick() cleared latchCoarseWake BEFORE latchTick(), so reqChained's latchCoarseWake==true is preserved,
        // and hwVblankTick() sees latchRequest!=nullptr so VBlank stays armed!
        assert(d.latchCoarseOvershoots == 0u && d.vsyncPllAnchor != 0u);
        assert(d.latchRequest == &reqChained && d.latchCoarseWake);
        assert(gVblankArmed);
        // Complete reqChained on next HW VBlank -> disarms VBlank cleanly when idle.
        gNowUs = gFcLastVblankUs + 8353ULL;
        gHwVblankLastAbs = (gFcLastVblankUs + 8333ULL) * 24ULL;
        gFcLastVblankUs += 8333ULL;
        gB.fc = 203u;
        gB.ctlFlushReg = 0u;
        d.hwVblankTick();
        assert(d.latchRequest == nullptr && !d.latchCoarseWake && d.latchCoarseOvershoots == 0u && !gVblankArmed);

        // Part 1C: 0-layer solid-color backdrop wake from short idle (< 33.3 ms) ALSO arms VBlank before frameCounter!
        OSObject *hvNoSurfs[4] = {nullptr, nullptr, nullptr, nullptr};
        gNowUs = gFcLastVblankUs + 16000ULL;
        gLastStandbySeq = gFirstVblankArmTrueSeq = gLastFcSeq = gLastPresentSeq = 0;
        auto reqSolidShortIdle = makeMlReq(hvNoSurfs, sRects, dRects, 0x8000000fU, 0x8000000fU, 0xff334455U);
        assert(d.validateSwapMultiLayer(&reqSolidShortIdle));
        assert(d.kickOnceMultiLayer(&reqSolidShortIdle));
        assert(gVblankArmed);
        assert(gLastStandbySeq > 0u && gFirstVblankArmTrueSeq > gLastStandbySeq);
        assert(gLastFcSeq > gFirstVblankArmTrueSeq && gLastPresentSeq > gLastFcSeq);
        assert(state.pendingHasCounter && state.pendingStartCounter == 203u);
        // Finish on HW VBlank -> disarms VBlank.
        gNowUs = gFcLastVblankUs + 16686ULL;
        gHwVblankLastAbs = (gFcLastVblankUs + 16666ULL) * 24ULL;
        gFcLastVblankUs += 16666ULL;
        gB.fc = 204u;
        gB.ctlFlushReg = 0u;
        d.hwVblankTick();
        assert(d.latchRequest == nullptr && !gVblankArmed && d.latchCoarseOvershoots == 0u);

        // Part 1D: Long idle gap (> 33.3 ms) -> VBlank armed, frameCounter returns 0 (stale) -> safe CTL_FLUSH fallback!
        gNowUs = gFcLastVblankUs + 50000ULL;
        auto reqLongIdle = makeMlReq(hvSurfsA, sRects, dRects, 0x8000000fU, 0x8000000eU, 0xff000000U);
        assert(d.validateSwapMultiLayer(&reqLongIdle));
        assert(d.kickOnceMultiLayer(&reqLongIdle));
        assert(gVblankArmed);
        assert(!state.pendingHasCounter && state.pendingStartCounter == 0u);
        // Also verify genuine timer-only CoarseOvershoot (direct latchTick() without hwVblankTick()) STILL self-heals!
        d.latchCoarseWake = true;
        d.vsyncPllAnchor = gNowUs * 24ULL;
        gNowUs += 1000ULL;
        gB.ctlFlushReg = 0u;
        d.latchTick();
        assert(d.latchRequest == nullptr && !d.latchCoarseWake);
        assert(d.latchCoarseOvershoots == 1u && native_legacy_latch_stats[2] == 1u);
        assert(d.vsyncPllAnchor == 0u);

        // Part 1E: flipLayers() failure cleans up armed VBlank when !vsyncWanted(), preserves VBlank when vsyncWanted()!
        gVblankArmed = false;
        d.vsyncWantedFlag = false;
        gFcLastVblankUs = gNowUs;
        gNowUs += 2000ULL;
        OSObject *hvSurfs2[4] = {&sFull, surfs[1], nullptr, nullptr};
        auto reqFailActive = makeMlReq(hvSurfs2, sRects, dRects, 0x00000003U, 0x00000000U, 0);
        const unsigned disarmBeforeActiveFail = gVblankArmFalseCalls;
        assert(d.validateSwapMultiLayer(&reqFailActive));
        gB.presentForceFail = true;
        assert(d.kickOnceMultiLayer(&reqFailActive));
        gB.presentForceFail = false;
        assert(!gVblankArmed && gVblankArmFalseCalls == disarmBeforeActiveFail + 1u);
        assert(!state.pendingHasCounter && state.pendingStartCounter == 0u);

        // 0-layer solid backdrop failure also disarms VBlank when !vsyncWanted().
        auto reqFailSolid = makeMlReq(hvNoSurfs, sRects, dRects, 0x8000000fU, 0x8000000fU, 0xff556677U);
        const unsigned disarmBeforeSolidFail = gVblankArmFalseCalls;
        assert(d.validateSwapMultiLayer(&reqFailSolid));
        gB.presentForceFail = true;
        assert(d.kickOnceMultiLayer(&reqFailSolid));
        gB.presentForceFail = false;
        assert(!gVblankArmed && gVblankArmFalseCalls == disarmBeforeSolidFail + 1u);
        assert(!state.pendingHasCounter && state.pendingStartCounter == 0u);

        // When vsyncWanted() == true, flipLayers() failure MUST NOT disarm VBlank!
        gVblankArmed = true;
        d.vsyncWantedFlag = true;
        const unsigned disarmBeforeVsyncFail = gVblankArmFalseCalls;
        assert(d.validateSwapMultiLayer(&reqFailActive));
        gB.presentForceFail = true;
        assert(d.kickOnceMultiLayer(&reqFailActive));
        gB.presentForceFail = false;
        assert(gVblankArmed && gVblankArmFalseCalls == disarmBeforeVsyncFail);

        // Part 1F: ABI v1 backend (sheng video-mode / macOS, frameCounter == nullptr) MUST NOT arm VBlank before flipLayers!
        static NativeDpuBackendOps v1Ops{};
        v1Ops.abiVersion = native_dpu::kBackendAbiVersion;
        v1Ops.structSize = offsetof(NativeDpuBackendOps, presentWithBackground);
        v1Ops.capabilities = native_dpu::kCapMultiLayer | native_dpu::kCapFastFlip;
        v1Ops.name = "mock-sheng-v1";
        v1Ops.canScanout = mockCanScanout;
        v1Ops.present = [](void *c, const native_dpu::LayerDesc *l, uint32_t n, bool f, uint64_t *h) {
            return mockPresentBg(c, l, n, 0u, f, h);
        };
        v1Ops.pollLatched = mockPollLatched;
        v1Ops.scanoutReleased = mockScanoutReleased;
        v1Ops.blank = mockBlank;
        gDpuBackendOps = &v1Ops;
        gVblankArmed = false;
        d.vsyncWantedFlag = false;
        const unsigned armTrueBeforeV1Fail = gVblankArmTrueCalls;
        assert(d.validateSwapMultiLayer(&reqFailActive));
        gB.presentForceFail = true;
        assert(d.kickOnceMultiLayer(&reqFailActive));
        gB.presentForceFail = false;
        assert(gVblankArmTrueCalls == armTrueBeforeV1Fail && !gVblankArmed);
        // On v1 success, VBlank is armed ONLY inside flipLayers() AFTER ops->present()!
        gLastPresentSeq = gFirstVblankArmTrueSeq = 0;
        assert(d.validateSwapMultiLayer(&reqFailActive));
        assert(d.kickOnceMultiLayer(&reqFailActive));
        assert(gVblankArmed && gFirstVblankArmTrueSeq > gLastPresentSeq);
        assert(!state.pendingHasCounter);
        gB.ctlFlushReg = 0u;
        gNowUs += 1000ULL;
        d.latchTick();
        assert(d.latchRequest == nullptr);

        // Restore v2Ops and clean flags.
        gDpuBackendOps = &v2Ops;
        gFcRequiresVblankArmed = false;
        d.gopVsyncPll = false;
        d.gopLatch2Stage = false;
        d.gopHwVblank = false;
        d.vsyncWantedFlag = false;
    }

    /* 8. Regression (PR #27): macOS TAILQ_INSERT_HEAD priority cursor preemption during latchRequest wait! */
    gFcRequiresVblankArmed = false;
    d.gopHwVblank = false;
    d.gopVsyncPll = false;
    {
        auto reqDeskA = makeMlReq(lSurfs, sRects, dRects, 0x80000003U, 0x80000000U, 0xff000000U);
        auto reqCurB = makeMlReq(only01, sRects, dRects, 0x00000002U, 0x00000000U, 0);
        d.mockQueue.clear();
        d.mockCurrent = nullptr;
        assert(d.validateSwapMultiLayer(&reqDeskA));
        d.mockQueue.push_back(&reqDeskA);
        assert(d.kickOnceMultiLayer(&reqDeskA));
        assert(d.latchRequest == &reqDeskA);
        assert(d.validateSwapMultiLayer(&reqCurB));
        d.mockQueue.insert(d.mockQueue.begin(), &reqCurB);
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        assert(state.activeRequest == &reqDeskA && d.mockCurrent == &reqDeskA);
        assert(d.mockQueue.size() == 1 && d.mockQueue.front() == &reqCurB);
        const unsigned retBeforePreempt = d.retireCalls;
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.retireCalls == retBeforePreempt + 1);
        assert(d.mockCurrent == nullptr && state.activeRequest == nullptr);
        assert(d.mockQueue.size() == 1 && d.mockQueue.front() == &reqCurB);
        assert(d.kickOnceMultiLayer(&reqCurB));
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.retireCalls == retBeforePreempt + 2 && d.mockQueue.empty() && d.mockCurrent == nullptr);
#else
        const unsigned retBeforePreempt = d.retireCalls;
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.retireCalls == retBeforePreempt);
        assert(d.mlIsValidated(&reqDeskA));
        assert(d.kickOnceMultiLayer(&reqCurB));
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.mockQueue.size() == 1 && d.mockQueue.front() == &reqDeskA);
        assert(d.mlIsValidated(&reqDeskA));
        assert(d.kickOnceMultiLayer(&reqDeskA));
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.mockQueue.empty());
#endif

        /* 9. Regression (PR #27 + #366): TAILQ_INSERT_HEAD cursor preserves queued fenceFor; cancellation clears it! */
        d.gpuLayersReady = false;
        auto reqFenceDesk = makeMlReq(lSurfs, sRects, dRects, 0x00000004U, 0x00000000U, 0);
        assert(d.validateSwapMultiLayer(&reqFenceDesk));
        d.mockQueue.push_back(&reqFenceDesk);
        assert(d.kickOnceMultiLayer(&reqFenceDesk));
        assert(d.transferred && state.reservedSlotMask != 0u);
        d.fenceFor = &reqFenceDesk;
        d.mockQueue.insert(d.mockQueue.begin(), &reqCurB);
        const unsigned kicksBeforeFence = d.kickCalls;
        d.fenceTick(true);
        assert(d.fenceFor == &reqFenceDesk && state.reservedSlotMask != 0u && !d.transferred);
        assert(d.kickCalls == kicksBeforeFence + 1);
        d.mockQueue = {&reqCurB};
        d.fenceTick(true);
        assert(d.fenceFor == nullptr && state.reservedSlotMask == 0u && !d.transferred);
        assert(d.kickCalls == kicksBeforeFence + 2);
        d.gpuLayersReady = true;
        d.mockQueue.clear();
        d.removeValidated(&reqFenceDesk);

        /* 10. Regression (PR #27): mlAdoptUnvalidatedSwap handles unvalidated all-NULL layer-disable swap! */
        auto reqUnvalDisableL1 = makeMlReq(noSurfs, sRects, dRects, 0x00000002U, 0x00000000U, 0);
        assert(!d.mlIsValidated(&reqUnvalDisableL1));
        assert(d.mlAdoptUnvalidatedSwap(&reqUnvalDisableL1));
        assert(d.mlIsValidated(&reqUnvalDisableL1));
        d.mockQueue.push_back(&reqUnvalDisableL1);
        assert(d.kickOnceMultiLayer(&reqUnvalDisableL1));
        assert((gB.lastActiveMask & 0x02U) == 0U);
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(d.mockQueue.empty());

        /* 11. Regression (PR #27): latchCanceled keeps pendingSlots pinned until latch & zero ASan UAF on freed request! */
        auto *reqCancelLatch = new OriginalLegacySwapRequest(makeMlReq(lSurfs, sRects, dRects, 0x00000003U, 0x00000000U, 0));
        assert(d.validateSwapMultiLayer(reqCancelLatch));
        d.mockQueue.push_back(reqCancelLatch);
        assert(d.kickOnceMultiLayer(reqCancelLatch));
        assert(d.latchRequest == reqCancelLatch);
        state.latchCanceled = true;
        state.activeRequest = nullptr;
        d.mockQueue.clear();
        d.mockCurrent = nullptr;
        delete reqCancelLatch;
        const unsigned retBeforeCancel = d.retireCalls;
        const unsigned kickBeforeCancel = d.kickCalls;
        gB.fc += 1u; gB.ctlFlushReg = 0u; gNowUs += 1000;
        d.latchTick();
        assert(!state.latchCanceled && d.latchRequest == nullptr && !d.transferred);
        assert(d.retireCalls == retBeforeCancel);
        assert(d.kickCalls == kickBeforeCancel + 1);

        /* 12. Regression (PR #27): timedKickDeferred + !vsyncWanted() flush & 2-miss HW VBlank watchdog self-heal! */
        d.gopHwVblank = true;
        d.vsyncArmed = true;
        d.vsyncWantedFlag = false;
        d.timedKickDeferred = true;
        d.latchRequest = nullptr;
        gVblankArmed = true;
        const unsigned kicksBeforeVb = d.kickCalls;
        d.hwVblankTick();
        assert(!d.timedKickDeferred && !d.vsyncArmed && d.kickCalls == kicksBeforeVb + 1 && !gVblankArmed);

        d.vsyncArmed = true;
        d.vsyncWantedFlag = false;
        d.timedKickDeferred = true;
        const unsigned kicksBeforeVs = d.kickCalls;
        d.vsyncTick();
        assert(!d.timedKickDeferred && d.kickCalls == kicksBeforeVs + 1);

        d.vsyncArmed = true;
        d.vsyncWantedFlag = true;
        d.hwVblankWatchdogMisses = 0;
        gVblankArmed = false;
        d.vsyncTick();
        assert(gVblankArmed && d.hwVblankWatchdogMisses == 1u);
        d.vsyncTick();
        assert(d.hwVblankWatchdogMisses == 2u && d.vsyncTimerObj.lastDeadline == d.vsyncNext);
        d.hwVblankTick();
        assert(d.hwVblankWatchdogMisses == 0u);
        d.gopHwVblank = false;

        /* 13. Regression (PR #27): off-workloop validateSwapMultiLayer() full-table eviction NEVER walks swapQueue! */
        std::vector<OriginalLegacySwapRequest> floodReqs(Display::MultiLayerState::kPlanSlots + 2);
        d.mockQueue.push_back(&reqDeskA);
        d.mockQueue.push_back(&reqCurB);
        d.queuedAfterCalls = 0;
        for (auto &fr : floodReqs) {
            fr = makeMlReq(lSurfs, sRects, dRects, 0x00000001U, 0x00000000U, 0);
            assert(d.validateSwapMultiLayer(&fr));
        }
        assert(d.queuedAfterCalls == 0u);
        for (auto &fr : floodReqs) d.removeValidated(&fr);
        d.mockQueue.clear();

        /* 14. Regression (PR #27 + #29): non-black 0-layer solid wake reports reason==0 (not 5), and directToBoot
               preserves newer queued validated plans via mlSyncValidatedStateLocked()! */
        auto reqBlackA = makeMlReq(noSurfs, sRects, dRects, 0x8000000fU, 0x8000000fU, 0xff000000U);
        assert(d.validateSwapMultiLayer(&reqBlackA));
        assert(gLastValAccepted && gLastValReason == 5u);
        auto reqSolidNonBlack = makeMlReq(noSurfs, sRects, dRects, 0x80000000U, 0x80000000U, 0xff223344U);
        assert(d.validateSwapMultiLayer(&reqSolidNonBlack));
        assert(gLastValAccepted && gLastValReason == 0u && !gPanelBlanked && native_legacy_panel_off == 0u);
        d.removeValidated(&reqSolidNonBlack);
        auto reqNextActive = makeMlReq(lSurfs, sRects, dRects, 0x80000003U, 0x80000000U, 0xff000000U);
        assert(d.validateSwapMultiLayer(&reqNextActive));
        assert(state.valLayerState[0].active && state.valLayerState[1].active);
        assert(d.kickOnceMultiLayer(&reqBlackA));
        assert(state.valLayerState[0].active && state.valLayerState[1].active);
        d.directBoot = false;
        d.directToBoot();
        assert(state.valLayerState[0].active && state.valLayerState[1].active);
        d.removeValidated(&reqNextActive);
        d.mlSyncValidatedState();

        /* 15. V63 sheng 32 MiB SMMU slot cap (directPagesCap = 8192 pages = 32 MiB):
               must reject a >32 MiB 'RGhA' FP16 layer cleanly in validateSwapMultiLayer (reason=4)
               when directPagesCap == 8192, while accepting it when directPagesCap == 16384! */
        const uint32_t savedCap = d.directPagesCap;
        const bool savedFp16 = state.fp16Enabled;
        state.fp16Enabled = true;
        const uint64_t bigStride = uint64_t(d.dispW) * 8ULL;
        const uint64_t bigAlloc = bigStride * uint64_t(d.dispH);
        const uint64_t bigDescLen = (bigAlloc > (40ULL << 20)) ? bigAlloc : (40ULL << 20); // >= 40 MiB (> 32 MiB, <= 64 MiB)
        IOMemoryDescriptor bigFp16Mem(0xe0000000ULL, bigDescLen);
        FakeSurface bigFp16Surf(&bigFp16Mem, d.dispW, d.dispH, bigStride, bigAlloc, 0x52476841U, 0);
        OSObject *fpSurfs[4] = {&bigFp16Surf, nullptr, nullptr, nullptr};
        auto reqBigFp16 = makeMlReq(fpSurfs, sRects, dRects, 0x8000000fU, 0x8000000eU, 0xff000000U);
        d.directPagesCap = 8192u; // sheng NativeUfs kDpuSlotBytes = 32 MiB
        assert(!d.validateSwapMultiLayer(&reqBigFp16) && gLastValReason == 4u);
        d.directPagesCap = 16384u; // 64 MiB slot cap accepts the exact same surface
        assert(d.validateSwapMultiLayer(&reqBigFp16) && gLastValReason == 0u);
        d.removeValidated(&reqBigFp16);
        d.mlSyncValidatedState();
        state.fp16Enabled = savedFp16;
        d.directPagesCap = savedCap;
    }

    /* Cleanup allocated mock slots cleanly for LeakSanitizer. */
    for (unsigned k = 0; k < 12; ++k) {
        if (state.slots[k].compMemory) state.slots[k].compMemory->complete();
        else if (state.slots[k].memory) state.slots[k].memory->complete();
    }
    for (auto *s : surfs) delete s;
    for (auto *m : mems) delete m;
    // #366 Regression: 120 Hz TAILQ_INSERT_HEAD cursor flood must NEVER starve queued desktop flips
    // or wipe fenceFor when a cursor move lands ahead of a fence-waiting content swap.
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    {
        Display d;
        Display::MultiLayerState mls = {};
        mls.maxLayers = 4;
        mls.slotMask = native_dpu::kDefaultSlotMaskMultiDpSafe;
        mls.ubwcEnabled = true;
        mls.fp16Enabled = true;
        mls.tenBitEnabled = true;
        d.ml = &mls;
        uint32_t bootBuf[64] = {};
        IOMemoryMap bmap{bootBuf, Display::kBootIova, sizeof(bootBuf)};
        d.bootMapping = &bmap;
        gVideo = {Display::kBootIova, Display::kBootStride, 1206, 2622, 32, 1, 0};

        IOMemoryDescriptor deskMemA(0x810000000ULL, 1206ULL * 2622ULL * 4ULL);
        IOMemoryDescriptor deskMemB(0x820000000ULL, 1206ULL * 2622ULL * 4ULL);
        IOMemoryDescriptor curMem1(0x830000000ULL, 64ULL * 64ULL * 4ULL);
        IOMemoryDescriptor curMem2(0x840000000ULL, 64ULL * 64ULL * 4ULL);
        IOMemoryDescriptor curMem3(0x850000000ULL, 64ULL * 64ULL * 4ULL);
        FakeSurface deskSurfA(&deskMemA, 1206, 2622, 1206 * 4, 1206ULL * 2622ULL * 4ULL, 0x42475241U, 0);
        FakeSurface deskSurfB(&deskMemB, 1206, 2622, 1206 * 4, 1206ULL * 2622ULL * 4ULL, 0x42475241U, 0);
        FakeSurface curSurf1(&curMem1, 64, 64, 64 * 4, 64ULL * 64ULL * 4ULL, 0x42475241U, 0);
        FakeSurface curSurf2(&curMem2, 64, 64, 64 * 4, 64ULL * 64ULL * 4ULL, 0x42475241U, 0);
        FakeSurface curSurf3(&curMem3, 64, 64, 64 * 4, 64ULL * 64ULL * 4ULL, 0x42475241U, 0);

        auto buildReq = [&](OriginalLegacySwapRequest &req, uint32_t updMask,
                            OSObject *s0, uint32_t w0, uint32_t h0,
                            OSObject *s1, uint32_t x1, uint32_t y1, uint32_t w1, uint32_t h1) {
            std::memset(&req, 0, sizeof(req));
            uint32_t masks[3] = {updMask, updMask, 0xff000000U};
            std::memcpy(req.raw + kRequestMasks, masks, sizeof(masks));
            uint32_t dims[2] = {1206, 2622};
            std::memcpy(req.raw + kRequestDims, dims, sizeof(dims));
            if (s0) {
                uint32_t r0[4] = {0, 0, w0, h0};
                std::memcpy(req.raw + kRequestRect0, r0, 16);
                std::memcpy(req.raw + kRequestRect1, r0, 16);
                std::memcpy(req.raw + kRequestSurfaces, &s0, sizeof(s0));
            }
            if (s1) {
                uint32_t sr1[4] = {0, 0, w1, h1};
                uint32_t dr1[4] = {x1, y1, w1, h1};
                std::memcpy(req.raw + kRequestRect0 + 16, sr1, 16);
                std::memcpy(req.raw + kRequestRect1 + 16, dr1, 16);
                std::memcpy(req.raw + kRequestSurfaces + sizeof(OSObject *), &s1, sizeof(s1));
            }
        };

        OriginalLegacySwapRequest initReq{}, c1Req{}, b1Req{}, c2Req{};
        buildReq(initReq, 0x3u, &deskSurfA, 1206, 2622, &curSurf1, 10, 10, 64, 64);
        assert(d.validateSwapMultiLayer(&initReq));
        d.mockQueue = {&initReq};
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        gB.ctlFlushReg = 0; ++gB.fc;
        d.latchTick();
        d.mockCurrent = nullptr;

        // Sub-check A: when desktop swap B1's GPU fence is ALREADY ready (cursorStreak == 0),
        // mlSelectNextSwap probes B1's fence and selects B1 immediately ahead of C1!
        buildReq(b1Req, 0x1u, &deskSurfB, 1206, 2622, nullptr, 0, 0, 0, 0);
        buildReq(c1Req, 0x2u, nullptr, 0, 0, &curSurf2, 20, 20, 64, 64);
        assert(d.validateSwapMultiLayer(&b1Req));
        assert(d.validateSwapMultiLayer(&c1Req));
        d.mockQueue = {&c1Req, &b1Req};
        mls.cursorStreak = 0u;
        assert(d.mlSelectNextSwap(d.pendingSwapRequest()) == &b1Req);
        d.removeValidated(&b1Req);
        d.removeValidated(&c1Req);

        // Re-validate desktop drag B1 + cursor moves C1, C2 for the rendering-in-progress streak test.
        buildReq(b1Req, 0x1u, &deskSurfB, 1206, 2622, nullptr, 0, 0, 0, 0);
        buildReq(c1Req, 0x2u, nullptr, 0, 0, &curSurf2, 20, 20, 64, 64);
        buildReq(c2Req, 0x2u, nullptr, 0, 0, &curSurf3, 30, 30, 64, 64);
        assert(d.validateSwapMultiLayer(&b1Req));
        assert(d.validateSwapMultiLayer(&c1Req));
        assert(d.validateSwapMultiLayer(&c2Req));

        // Verify fenceTick() does NOT wipe fenceFor when B1 is behind C1 in mockQueue!
        d.mockQueue = {&c1Req, &b1Req};
        d.fenceFor = &b1Req;
        d.fenceCaptured = true;
        d.fenceTarget = 77u;
        d.transferred = true;
        d.fenceTick(true);
        assert(d.fenceFor == &b1Req && d.fenceCaptured && d.fenceTarget == 77u);
        d.fenceFor = nullptr; d.fenceCaptured = false; d.fenceTarget = 0u;

        // Frame 1: queue is [C1, B1], B1 GPU fence NOT ready yet, cursorStreak == 0 -> C1 runs once (cursorStreak -> 1).
        d.fencePendingReq = &b1Req;
        d.mockQueue = {&c1Req, &b1Req};
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        assert(d.latchRequest == &c1Req && mls.cursorStreak == 1u);
        // While C1 is latching, C2 lands at head via TAILQ_INSERT_HEAD -> queue is [C2, B1], and B1 finishes GPU work.
        d.mockQueue.insert(d.mockQueue.begin(), &c2Req);
        d.fencePendingReq = nullptr;
        gB.ctlFlushReg = 0; ++gB.fc;
        d.latchTick();
        d.mockCurrent = nullptr;

        // Frame 2: queue is [C2, B1] and cursorStreak == 1 -> anti-starvation MUST select B1 from mid-queue!
        assert(d.mockQueue.size() == 2u && d.mockQueue[0] == &c2Req && d.mockQueue[1] == &b1Req);
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        assert(d.latchRequest == &b1Req && mls.cursorStreak == 0u);
        assert(d.mockQueue.size() == 1u && d.mockQueue[0] == &c2Req);
        gB.ctlFlushReg = 0; ++gB.fc;
        d.latchTick();
        d.mockCurrent = nullptr;

        // Frame 3: C2 (still at head) now runs and inherits B1's newly latched deskSurfB on layer 0!
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        assert(d.latchRequest == &c2Req && mls.cursorStreak == 1u);
        assert(d.mockQueue.empty());
        gB.ctlFlushReg = 0; ++gB.fc;
        d.latchTick();
        d.mockCurrent = nullptr;
        assert(mls.shownSlots[0] >= 0 && mls.slots[mls.shownSlots[0]].surface == &deskSurfB);
        assert(mls.shownSlots[1] >= 0 && mls.slots[mls.shownSlots[1]].surface == &curSurf3);
        // V70: the family prepends new cursor moves, including shape changes.
        // Exercise an entire 40-request burst (larger than the old plan cache).
        const auto retiredBefore=d.retireCalls;
        std::vector<OriginalLegacySwapRequest> moves(40);
        for(unsigned i=0;i<moves.size();++i) {
            auto &r=moves[i];
            buildReq(r,2u,nullptr,0,0,i%2?&curSurf2:&curSurf3,80u+8u*i,130u,64u,64u);
            assert(d.validateSwapMultiLayer(&r));
            d.mockQueue.insert(d.mockQueue.begin(),&r);
        }
        const auto initial=mls.v70.serial;
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&moves[0]);
        d.fenceFor=&moves[12];
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&moves[12]);
        d.fenceFor=nullptr;
        for(unsigned i=0;i<moves.size();++i) {
            assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
            assert(d.latchRequest==&moves[i] && d.mockCurrent==&moves[i]);
            assert(mls.v70.flight.submit==initial+i+1 && mls.v70.flight.mask==2u);
            assert(mls.v70.flight.x==80u+8u*i && mls.v70.flight.y==130u);
            assert(mls.v70.flight.plan!=0u && (mls.v70.flight.flags&3u)==3u);
            assert(bool(mls.v70.flight.flags&4u)==(i+1u<moves.size()));
            gB.ctlFlushReg=3;
            d.latchTick();
            assert(mls.v70.flight.polls==1u && d.latchRequest==&moves[i]);
            ++gB.fc;gB.ctlFlushReg=0;gNowUs+=1000;
            d.latchTick();
            assert(!d.latchRequest && !mls.v70.flight.submit);
            const auto &rec=mls.v70.block[(mls.v70.used+63u)%64u];
            assert(rec.submit==initial+i+1 && rec.polls==2u && rec.end>=rec.start);
            assert((rec.flags&96u)==96u && !(rec.flags&(8u|16u)));
            assert(mls.curLayerState[1].geom.dx==80u+8u*i);
        }
        assert(d.mockQueue.empty() && d.retireCalls==retiredBefore+40);
        assert(mls.slots[mls.shownSlots[0]].surface==&deskSurfB);
        // A newer hide cannot displace an older move, or vice versa.
        OriginalLegacySwapRequest beforeHide{},hide{},afterHide{};
        buildReq(beforeHide,2u,nullptr,0,0,&curSurf1,100,120,64,64);
        buildReq(hide,2u,nullptr,0,0,nullptr,0,0,0,0);
        buildReq(afterHide,2u,nullptr,0,0,&curSurf2,700,120,64,64);
        for(auto *q:{&beforeHide,&hide,&afterHide})assert(d.validateSwapMultiLayer(q));
        d.mockQueue={&afterHide,&hide,&beforeHide};
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&beforeHide);
        d.mockQueue={&afterHide,&hide};
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&hide);
        d.mockQueue={&beforeHide,&hide};
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&beforeHide);
        uint64_t future=20000000;
        std::memcpy(beforeHide.raw+kRequestSwapInfoA,&future,sizeof(future));
        d.mockQueue={&afterHide,&beforeHide};
        assert(d.mlSelectNextSwap(d.pendingSwapRequest())==&afterHide);
        d.mockQueue={&afterHide};
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        mls.latchCanceled=true;mls.activeRequest=nullptr;d.mockCurrent=nullptr;
        gB.ctlFlushReg=0;++gB.fc;d.latchTick();
        assert((mls.v70.block[(mls.v70.used+63u)%64u].flags&16u)!=0u);
        for(auto *q:{&beforeHide,&hide,&afterHide})d.removeValidated(q);
        d.mockQueue.clear();
        OriginalLegacySwapRequest lateReq{};
        buildReq(lateReq,2u,nullptr,0,0,&curSurf2,900,120,64,64);
        assert(d.validateSwapMultiLayer(&lateReq));
        d.mockQueue={&lateReq};
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()) && d.latchRequest==&lateReq);
        gB.ctlFlushReg=gB.pendingFlushMask;gNowUs+=51000;
        d.latchTick();
        const auto &slow=mls.v70.block[(mls.v70.used+63u)%64u];
        assert(!d.latchRequest && !mls.v70.flight.submit && (slow.flags&264u)==264u);
        assert(!(slow.flags&(16u|64u)));
        const auto used0=mls.v70.used,index0=mls.v70.blockIndex;
        for(unsigned i=0;i<1024u;++i){
            mls.v70.flight.submit=++mls.v70.serial;
            d.v70End(mach_absolute_time(),0);
        }
        assert(mls.v70.used==used0 && mls.v70.blockIndex==index0);
        std::puts("PASS: V70 validated cursor FIFO, content, barrier, fence, submit and latch");
        // V71: use the real scheduler, reservation, present, latch and retirement wrapper.
        auto put=[&](OriginalLegacySwapRequest &r,unsigned x=0,OSObject *s=nullptr) {
            buildReq(r,2u,nullptr,0,0,s,x,120,64,64);
            assert(d.validateSwapMultiLayer(&r));
            d.mockQueue.insert(d.mockQueue.begin(),&r);
        };
        auto confirm=[&](){
            assert(d.latchRequest);
            gB.ctlFlushReg=0;++gB.fc;gNowUs+=8333;
            d.latchTick();
            assert(!d.latchRequest && !d.mockCurrent);
        };
        auto kick=[&](const OriginalLegacySwapRequest *want,unsigned pos) {
            assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
            assert(d.latchRequest==want && d.mockCurrent==want);
            assert(mls.v70.flight.x==pos);
        };
        auto &bs=mls.v71.stats;
        OriginalLegacySwapRequest start{};
        put(start,40,&curSurf2);kick(&start,40);confirm();
        std::vector<OriginalLegacySwapRequest> burst(17);
        for(unsigned i=0;i<burst.size();++i) {
            gNowUs+=1000;
            put(burst[i],100+i*10,&curSurf2);
        }
        const auto pre=d.retireCalls;
        const auto serial=mls.v70.serial;
        kick(&burst[0],260);
        assert(mls.v71.n==17 && bs.lastCount==17 && bs.lastSeq==bs.firstSeq+16);
        assert(bs.lastSubmit==serial+1 && bs.firstSeq==mls.v70.flight.plan);
        assert(bs.firstValidated<bs.lastValidated && bs.firstValidated==mls.v70.flight.validated);
        assert(d.retireCalls==pre && d.mockQueue.size()==16);
        gB.ctlFlushReg=gB.pendingFlushMask;++gB.fc;gNowUs+=200;
        d.latchTick();
        assert(d.latchRequest==&burst[0] && d.retireCalls==pre);
        d.reenter=&burst.back();
        confirm();
        assert(d.retireCalls==pre+17 && d.mockQueue.empty() && !mls.v71.n);
        for(unsigned i=0;i<burst.size();++i)assert(d.completed[pre+i]==&burst[i]);
        assert(mls.v70.serial==serial+1 && mls.curLayerState[1].geom.dx==260);
        assert(bs.retired>=16 && bs.version==1 && !d.validatedCount());
        std::puts("PASS: V71 17 same-surface moves, 1 armed frame, 17 ordered family completions after ack");

        OriginalLegacySwapRequest a{},b{},cc{},desk{},gap{},off{},on{};
        put(a,270,&curSurf2);put(b,280,&curSurf2);
        d.fencePendingReq=&b;
        const auto fstop=bs.fenceStops;
        kick(&a,270);assert(bs.fenceStops==fstop+1 && !mls.v71.n);confirm();
        d.fencePendingReq=nullptr;kick(&b,280);confirm();
        put(a,281,&curSurf2);put(b,282,&curSurf2);
        uint32_t zero=0,mask=2;
        std::memcpy(b.raw+kRequestMasks+4,&zero,4);
        kick(&a,281);assert(!mls.v71.n);confirm();
        std::memcpy(b.raw+kRequestMasks+4,&mask,4);
        kick(&b,282);confirm();
        put(a,283,&curSurf2);put(b,284,&curSurf2);
        d.fenceFor=&a;kick(&a,283);assert(!mls.v71.n);
        d.fenceFor=nullptr;confirm();kick(&b,284);confirm();

        // Unqueued validation between requests forbids crossing the gap.
        put(a,285,&curSurf2);
        buildReq(gap,2u,nullptr,0,0,nullptr,0,0,0,0);
        assert(d.validateSwapMultiLayer(&gap));
        put(b,286,&curSurf2);
        kick(&a,285);assert(!mls.v71.n);confirm();
        d.removeValidated(&gap);kick(&b,286);confirm();
        // A changed source crop/dimension is a real frame.
        put(a,287,&curSurf2);
        buildReq(b,2u,nullptr,0,0,&curSurf2,288,120,60,64);
        assert(d.validateSwapMultiLayer(&b));d.mockQueue.insert(d.mockQueue.begin(),&b);
        kick(&a,287);assert(!mls.v71.n);confirm();kick(&b,288);confirm();
        put(a,289,&curSurf2);put(b,290,&curSurf2);
        kick(&a,289);assert(!mls.v71.n);confirm();kick(&b,290);confirm();
        // Visible -> explicit disable before a newer L0 -> visible.
        // A desktop-only update inherits exactly what latched, including off.
        const auto hides0=bs.hides,shows0=bs.shows,ahead0=bs.hideAhead;
        put(off);
        buildReq(desk,1u,&deskSurfA,1206,2622,nullptr,0,0,0,0);
        assert(d.validateSwapMultiLayer(&desk));d.mockQueue.push_back(&desk);
        kick(&off,0);confirm();
        assert(bs.hides==hides0+1 && bs.hideAhead==ahead0+1 && mls.shownSlots[1]<0);
        kick(&desk,0);confirm();assert(!mls.curLayerState[1].active);
        put(on,291,&curSurf2);put(b,292,&curSurf2);
        kick(&on,291);assert(!mls.v71.n);confirm();
        assert(bs.shows==shows0+1);kick(&b,292);confirm();
        const auto inherit=bs.desktopInherit;
        assert(d.validateSwapMultiLayer(&desk));d.mockQueue.push_back(&desk);
        put(a,294,&curSurf2);put(b,296,&curSurf2);
        kick(&desk,292);confirm();assert(bs.desktopInherit==inherit+1);
        kick(&a,296);confirm();assert(d.mockQueue.empty());
        std::puts("PASS: V71 ready fences, generation gaps, crop, hide/show, L0 inheritance and desktop fairness");

        // Timeout charges only the owner; followers must retry the armed
        // position, with no backwards replay and no guessed completion.
        put(a,300,&curSurf2);put(b,310,&curSurf2);put(cc,320,&curSurf2);
        const auto r0=d.retireCalls;
        kick(&a,320);assert(mls.v71.n==3);
        gB.ctlFlushReg=gB.pendingFlushMask;gNowUs+=51000;d.latchTick();
        assert(d.retireCalls==r0+1 && !mls.v71.n && d.mockQueue.size()==2);
        kick(&b,320);confirm();kick(&cc,320);confirm();
        assert(d.retireCalls==r0+3 && bs.retries>=2);
        put(a,330,&curSurf2);put(b,340,&curSurf2);put(cc,350,&curSurf2);
        d.failOne=&b;kick(&a,350);confirm();
        assert(d.mockQueue.size()==2 && !mls.v71.n);
        kick(&b,350);confirm();kick(&cc,350);confirm();

        // Reused address, distinct generation. Retire only the still-matching
        // family requests and leave the replacement for a normal later arm.
        put(a,360,&curSurf2);put(b,370,&curSurf2);put(cc,380,&curSurf2);
        kick(&a,380);
        d.mockQueue.erase(d.mockQueue.begin()+1);d.removeValidated(&b);
        put(b,390,&curSurf2);confirm();
        assert(d.mockQueue.size()==2 && !mls.v71.n);
        kick(&cc,380);confirm();kick(&b,390);confirm();
        const auto r1=d.retireCalls;
        put(a,400,&curSurf2);put(b,410,&curSurf2);kick(&a,410);
        mls.latchCanceled=true;mls.activeRequest=nullptr;d.mockCurrent=nullptr;
        d.mockQueue.clear();d.removeValidated(&a);d.removeValidated(&b);
        confirm();
        assert(d.retireCalls==r1 && !mls.v71.n && !d.validatedCount());
        std::puts("PASS: V71 pending timeout, failed retirement, pointer reuse, cancel and retry without reverse replay");

        put(a,420,&curSurf2);
        buildReq(b,2u,nullptr,0,0,&curSurf2,430,120,64,64);
        b.raw[0x218]=1; // Default edge mode is legal, but differs from the owner.
        assert(d.validateSwapMultiLayer(&b));d.mockQueue.insert(d.mockQueue.begin(),&b);
        kick(&a,420);assert(!mls.v71.n);confirm();kick(&b,430);confirm();
        put(a,440,&curSurf2);put(b,450,&curSurf2);
        assert(d.snapshotPin.begin(d.shownSlot,&deskSurfA));
        kick(&a,440);assert(!mls.v71.n);d.snapshotPin.end();confirm();
        kick(&b,450);confirm();
        put(a,460,&curSurf2);put(b,470,&curSurf2);
        const auto groups0=bs.groups;
        gB.presentForceFail=true;
        assert(d.kickOnceMultiLayer(d.pendingSwapRequest()));
        assert(!d.latchRequest && !mls.v71.n && bs.groups==groups0);
        for(const auto &p:mls.plans)assert(!p.v71Reserved && !p.v71CoveredBy);
        gB.presentForceFail=false;
        // The harness's finishTransfer stub forgets the rejected owner only.
        d.mockQueue.erase(d.mockQueue.begin()+1);
        kick(&b,470);confirm();

        // Fill the validation table while this group awaits hardware. Neither
        // the owner nor its followers may lose the covered-position guard.
        put(a,480,&curSurf2);put(b,490,&curSurf2);put(cc,500,&curSurf2);
        kick(&a,500);assert(mls.v71.n==3);
        std::vector<OriginalLegacySwapRequest> flood71(70);
        for(auto &extra:flood71) {
            buildReq(extra,1u,&deskSurfA,1206,2622,nullptr,0,0,0,0);
            assert(d.validateSwapMultiLayer(&extra));
        }
        for(auto *r:{&a,&b,&cc}) {
            Display::ValidatedPlan p={};
            assert(d.mlCopyValidatedPlan(r,&p) && p.v71CoveredBy==bs.lastSeq && !p.v71Reserved);
        }
        confirm();assert(d.mockQueue.empty());
        for(auto &extra:flood71)d.removeValidated(&extra);
        assert(!d.validatedCount());
        std::puts("PASS: V71 style, snapshot pin, failed present rollback and validation pressure");
        d.directToBoot();
    }
#endif
    std::puts("PASS: NativeLegacyDisplay multi-layer frontend (4-layer validate/kick, latchTick frameCounter/pollLatched ordering, cursor/bg latch serialization, UBWC pixelOffset/staleness, rotation transitions, slot mask isolation, blank/wake, directToBoot, #366 anti-starvation)");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='gop-multilayer-') as directory:
    root = Path(directory)
    (root / 'methods.inc').write_text(methods_code)
    (root / 'test.cpp').write_text(harness)
    san = [] if os.environ.get('GOP_TEST_NO_SAN') == '1' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-address',
                    *san,
                    '-I', str(repo),
                    str(root / 'test.cpp'), '-o', str(root / 'test')], check=True)
    subprocess.run([str(root / 'test')], check=True)
    # Also verify macOS mode (NATIVE_LEGACY_MACOS=1) transform guard + source invariants for CursorPlane / slot 470/471 / block 65.
    assert 'setProperty("CursorPlane",1ULL,32);' in text, 'FAIL: missing CursorPlane=1 property for macOS multi-layer'
    assert 'setProperty("IOMFBSupportsRotation",kOSBooleanFalse)' in text, 'FAIL: missing IOMFBSupportsRotation=false (PR #31)'
    assert 'layers->setObject("FullFrameRequired",full)' in text, 'FAIL: missing FullFrameRequired=1 in publishOneLayer/MultiLayer'
    assert 'const bool fullReq=multiLayerFullFrameRequired();' in text, 'FAIL: missing multiLayerFullFrameRequired() in publishMultiLayerProperties'
    assert 'removeProperty("CursorPlane");' in text, 'FAIL: missing removeProperty("CursorPlane") in publishOneLayer'
    assert 'setProperty("PreferredTimingElements",timings)' in text, 'FAIL: missing PreferredTimingElements'
    assert 'bool are_timings_enabled() const override' in text, 'FAIL: missing macOS slot 470 are_timings_enabled'
    assert 'void clear_up_swap_queue_gated() override' in text, 'FAIL: missing macOS slot 471 clear_up_swap_queue_gated'
    assert 'IOReturn getDigitalModeBlock(' in text, 'FAIL: missing macOS slot 333 getDigitalModeBlock'
    assert 'd->mlClearAllSlotAnchors();' in text, 'FAIL: missing stop() mlClearAllSlotAnchors() cleanup'
    assert 'mlLookupSlotAnchor(surf,memory)' in text, 'FAIL: missing validateSwapMultiLayer() anchor cache lookup'
    assert 'if(latchRequest){if(latchTimer)latchTimer->cancelTimeout();latchCoarseWake=false;latchTick();}' in text, \
        'FAIL: missing hwVblankTick() latchCoarseWake=false before latchTick()'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-address',
                    '-DNATIVE_LEGACY_MACOS=1', *san,
                    '-I', str(repo),
                    str(root / 'test.cpp'), '-o', str(root / 'test-macos')], check=True)
    subprocess.run([str(root / 'test-macos')], check=True)
