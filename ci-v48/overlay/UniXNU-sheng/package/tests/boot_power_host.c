// SPDX-License-Identifier: MIT
// Host behavioral test for BootPower.h + BootReset.c macOS platform_halt_restart & boot_reset_install_platform.
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum {
  kPEHaltCPU, kPERestartCPU, kPEHangCPU, kPEUPSDelayHaltCPU,
  kPEPanicRestartCPU, kPEPanicSync, kPEPagingOff, kPEPanicBegin,
  kPEPanicEnd, kPEPanicRestartCPUNoCallouts, kPEPanicDiagnosticsDone,
  kPEPanicDiagnosticsInProgress
};

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;

static int (*PE_halt_restart)(unsigned type);
static void IOLog(const char *fmt, ...) { (void)fmt; }

// Software SPMI v7 arbiter + mock permanent/unmappable kernel IO mappings (supports APIDs 0..255 across multiple 4 KiB observer pages)
static volatile uint32_t g_core[0x3000 / 4], g_cnfg[0x4000 / 4];
static volatile uint32_t g_obs[0x8000 / 4];
static volatile uint32_t g_chn[0x1000 * 256 / 4];
static uint8_t g_sdam[256];
static volatile int g_dev_stop, g_dev_ready;

static unsigned g_perm_maps, g_temp_maps, g_temp_unmaps;
static uint64_t g_last_perm_phys[4];
static vm_size_t g_last_perm_size[4];

static vm_offset_t translate_spmi(uint64_t phys, vm_size_t size) {
  if (phys == 0xc400000ull && size == 0x3000) return (vm_offset_t)g_core;
  if (phys == 0xc42d000ull && size == 0x4000) return (vm_offset_t)g_cnfg;
  if (phys >= 0xc440000ull && size <= sizeof(g_obs) && phys - 0xc440000ull <= sizeof(g_obs) - size)
    return (vm_offset_t)g_obs + (vm_offset_t)(phys - 0xc440000ull);
  if (phys >= 0xc500000ull && size <= sizeof(g_chn) && phys - 0xc500000ull <= sizeof(g_chn) - size)
    return (vm_offset_t)g_chn + (vm_offset_t)(phys - 0xc500000ull);
  return 0;
}

static vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size) {
  assert(size == 0x1000 && (phys_addr & 0xfffull) == 0);
  if (g_perm_maps < 4) {
    g_last_perm_phys[g_perm_maps] = (uint64_t)phys_addr;
    g_last_perm_size[g_perm_maps] = size;
  }
  ++g_perm_maps;
  return translate_spmi((uint64_t)phys_addr, size);
}

vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags) {
  assert(flags == 7);
  ++g_temp_maps;
  return translate_spmi((uint64_t)phys_addr, size);
}

static void ml_io_unmap(vm_offset_t virt_addr, vm_size_t size) {
  assert(virt_addr != 0 && size > 0);
  ++g_temp_unmaps;
}

static unsigned g_wdt_disable_calls, g_psci_off_calls, g_psci_reset_calls;
static uint64_t smc2(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t *r2) {
  (void)a2;
  if (r2) *r2 = 0;
  if (fid == 0x86000005u && a1 == 2) ++g_wdt_disable_calls;
  return 0;
}

static uint64_t psci(uint64_t fid, uint64_t a1) {
  if (fid == 0x8400000au) return (a1 == 0x84000008u || a1 == 0x84000009u) ? 0 : (uint64_t)-1ll;
  if (fid == 0x84000008u) { ++g_psci_off_calls; return (uint64_t)-1ll; }
  if (fid == 0x84000009u) { ++g_psci_reset_calls; return (uint64_t)-1ll; }
  if (fid == 0x84000000u) return 0x10001u;
  return (uint64_t)-1ll;
}

#define BOOT_RESET_HOST_TEST 1
#define BOOT_RESET_HOST_YIELD() sched_yield()
#undef XNU_TARGET_OS_OSX
#define XNU_TARGET_OS_OSX 1
#include "../BootReset.c"

static void serve_spmi_ch(volatile uint32_t *ch, int is_write, int apid) {
  uint32_t cmd = __atomic_load_n(&ch[BR_CMD / 4], __ATOMIC_ACQUIRE);
  if (!cmd) return;
  __atomic_store_n(&ch[BR_CMD / 4], 0, __ATOMIC_RELEASE);
  uint8_t op = cmd >> 27, addr = (cmd >> 4) & 0xff;
  if (is_write) {
    assert(op == BR_OP_EXT_WRITEL && (cmd & 7) == 0);
    g_sdam[addr] = (uint8_t)ch[BR_WDATA0 / 4];
    __atomic_store_n(&g_obs[(0x20 * apid) / 4 + BR_STATUS / 4], 0, __ATOMIC_RELEASE);
  } else {
    assert(op == BR_OP_EXT_READL && (cmd & 7) == 0);
    ch[BR_RDATA0 / 4] = g_sdam[addr];
  }
  __atomic_store_n(&ch[BR_STATUS / 4], BR_STATUS_DONE, __ATOMIC_RELEASE);
}

static void *spmi_device_thread(void *arg) {
  (void)arg;
  __atomic_store_n(&g_dev_ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&g_dev_stop, __ATOMIC_ACQUIRE)) {
    for (int apid = 0; apid < 256; ++apid) {
      serve_spmi_ch(&g_obs[(0x20 * apid) / 4], 0, apid);
      serve_spmi_ch(&g_chn[(0x1000 * apid) / 4], 1, apid);
    }
    sched_yield();
  }
  return NULL;
}

static void rearm_apid(int apid) {
  __atomic_store_n(&g_obs[(0x20 * apid) / 4 + BR_CMD / 4], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_obs[(0x20 * apid) / 4 + BR_STATUS / 4], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_chn[(0x1000 * apid) / 4 + BR_CMD / 4], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_chn[(0x1000 * apid) / 4 + BR_STATUS / 4], 0, __ATOMIC_RELEASE);
}

static void setup_spmi_apid(int sdam_apid) {
  memset((void *)g_core, 0, sizeof g_core);
  memset((void *)g_cnfg, 0, sizeof g_cnfg);
  memset((void *)g_obs, 0, sizeof g_obs);
  memset((void *)g_chn, 0, sizeof g_chn);
  memset(g_sdam, 0, sizeof g_sdam);
  g_core[0] = 0x70000000u;
  g_core[BR_FEATURES / 4] = 240;
  g_core[(BR_APID_MAP + 4 * 5) / 4] = (BR_SDAM_PPID << 8) | 1;
  g_cnfg[5] = 1; // owned by EE 1 (decoy)
  g_core[(BR_APID_MAP + 4 * sdam_apid) / 4] = (BR_SDAM_PPID << 8) | 1 | (1u << 24);
  g_cnfg[sdam_apid] = 0; // owned by EE 0
  g_sdam[0x47] = 0xaa;
  g_sdam[0x49] = 0xbb;
  PE_halt_restart = NULL;
  platform_obs_ch = NULL;
  platform_chn_ch = NULL;
  platform_sdam_apid = -1;
  wdt_stopped = 0;
  g_perm_maps = g_temp_maps = g_temp_unmaps = 0;
  g_wdt_disable_calls = g_psci_off_calls = g_psci_reset_calls = 0;
}

static unsigned calls;
static uint32_t last;
static int invoke(uint32_t fid) { ++calls; last = fid; return -7; }

int main(void) {
  // 1. Original boot_power_dispatch + boot_power_is_orderly matrix
  const unsigned off[] = {kPEHaltCPU, kPEUPSDelayHaltCPU};
  const unsigned reset[] = {kPERestartCPU, kPEPanicRestartCPU, kPEPanicRestartCPUNoCallouts};
  for (unsigned i = 0; i < sizeof off / sizeof off[0]; ++i) {
    unsigned before = calls;
    assert(boot_power_is_orderly(off[i]) == 1);
    assert(boot_power_dispatch(off[i], 0, 1, invoke) == -1 && calls == before);
    assert(boot_power_dispatch(off[i], 1, 0, invoke) == -7 && calls == before + 1);
    assert(last == 0x84000008u);
  }
  assert(boot_power_is_orderly(kPERestartCPU) == 1);
  assert(boot_power_is_orderly(kPEPanicRestartCPU) == 0);
  assert(boot_power_is_orderly(kPEPanicRestartCPUNoCallouts) == 0);
  for (unsigned i = 0; i < sizeof reset / sizeof reset[0]; ++i) {
    unsigned before = calls;
    assert(boot_power_dispatch(reset[i], 1, 0, invoke) == -1 && calls == before);
    assert(boot_power_dispatch(reset[i], 0, 1, invoke) == -7 && calls == before + 1);
    assert(last == 0x84000009u);
  }
  const unsigned notifications[] = {kPEPanicSync, kPEPagingOff, kPEPanicBegin, kPEPanicEnd,
                                    kPEPanicDiagnosticsDone, kPEPanicDiagnosticsInProgress};
  unsigned before = calls;
  for (unsigned i = 0; i < sizeof notifications / sizeof notifications[0]; ++i) {
    assert(boot_power_is_orderly(notifications[i]) == 0);
    assert(boot_power_dispatch(notifications[i], 1, 1, invoke) == 0);
  }
  assert(boot_power_is_orderly(kPEHangCPU) == 0);
  assert(boot_power_dispatch(kPEHangCPU, 1, 1, invoke) == -1);
  assert(boot_power_dispatch(999, 1, 1, invoke) == -1 && calls == before);

  // 2. End-to-end BootReset.c boot_reset_install_platform() + PE_halt_restart() across page-0 (APID 7) and page-1 (APID 200)
  const int test_apids[] = {7, 200};
  for (unsigned ai = 0; ai < 2; ++ai) {
    const int apid = test_apids[ai];
    setup_spmi_apid(apid);
    __atomic_store_n(&g_dev_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dev_ready, 0, __ATOMIC_RELEASE);
    pthread_t dev_thr;
    assert(pthread_create(&dev_thr, NULL, spmi_device_thread, NULL) == 0);
    while (!__atomic_load_n(&g_dev_ready, __ATOMIC_ACQUIRE)) sched_yield();

    // Simulate EARLY_BOOT boot_reset_mark_bootloader() writing 0x04 (or 0x05 preserving bit 0)
    g_sdam[BR_REBOOT_CELL] = 0x01;
    char mark_txt[128];
    rearm_apid(apid);
    assert(boot_reset_mark_bootloader(mark_txt, sizeof mark_txt) == 0);
    assert(g_sdam[BR_REBOOT_CELL] == 0x05);
    assert(g_temp_maps == g_temp_unmaps); // all temporary mappings freed

    // Install platform handler at normal boot time (as SourceStorage.cpp now does)
    const unsigned temp_before = g_temp_maps;
    boot_reset_install_platform();
    assert(PE_halt_restart != NULL);
    assert(g_temp_maps == temp_before + 3 && g_temp_unmaps == g_temp_maps); // open_maps(0) unmapped cleanly
    assert(g_perm_maps == 2); // ONLY two 4 KiB permanent pages mapped!
    const uint64_t expected_obs_page = (0xc440000ull + 0x20ull * (uint64_t)apid) & ~0xfffull;
    const uint64_t expected_chn_page = 0xc500000ull + 0x1000ull * (uint64_t)apid;
    assert(g_last_perm_phys[0] == expected_obs_page && g_last_perm_size[0] == 0x1000);
    assert(g_last_perm_phys[1] == expected_chn_page && g_last_perm_size[1] == 0x1000);

    const unsigned maps_at_boot = g_perm_maps + g_temp_maps + g_temp_unmaps;

    // (a) Panic notifications & kPEPanicRestartCPU MUST NOT clear SDAM 0x48 or disable Gunyah WDT!
    assert(PE_halt_restart(kPEPanicBegin) == 0);
    assert(PE_halt_restart(kPEPanicSync) == 0);
    assert(PE_halt_restart(kPEPanicRestartCPU) == -1);
    assert(PE_halt_restart(kPEPanicRestartCPUNoCallouts) == -1);
    assert(g_psci_reset_calls == 2 && g_psci_off_calls == 0);
    assert(g_wdt_disable_calls == 0 && wdt_stopped == 0);
    assert(g_sdam[BR_REBOOT_CELL] == 0x05); // intact -> panic lands in Fastboot!
    assert(g_perm_maps + g_temp_maps + g_temp_unmaps == maps_at_boot); // ZERO VM calls during PE_halt_restart!

    // (b) Orderly Restart (kPERestartCPU): stops+disables WDT, clears SDAM 0x48 (0x05 -> 0x01), zero VM calls, invokes PSCI_SYSTEM_RESET
    rearm_apid(apid);
    assert(PE_halt_restart(kPERestartCPU) == -1);
    assert(wdt_stopped == 1 && g_wdt_disable_calls == 1);
    assert(g_sdam[BR_REBOOT_CELL] == 0x01 && g_sdam[0x47] == 0xaa && g_sdam[0x49] == 0xbb);
    assert(g_psci_reset_calls == 3 && g_psci_off_calls == 0);
    assert(g_perm_maps + g_temp_maps + g_temp_unmaps == maps_at_boot);

    // (c) Orderly Shutdown (kPEHaltCPU) & UPS Halt (kPEUPSDelayHaltCPU): clears 0x04 -> 0x00, disables WDT, invokes PSCI_SYSTEM_OFF
    g_sdam[BR_REBOOT_CELL] = 0x04;
    wdt_stopped = 0;
    rearm_apid(apid);
    assert(PE_halt_restart(kPEHaltCPU) == -1);
    assert(wdt_stopped == 1 && g_wdt_disable_calls == 2);
    assert(g_sdam[BR_REBOOT_CELL] == 0x00);
    assert(g_psci_off_calls == 1);

    g_sdam[BR_REBOOT_CELL] = 0x04;
    wdt_stopped = 0;
    rearm_apid(apid);
    assert(PE_halt_restart(kPEUPSDelayHaltCPU) == -1);
    assert(wdt_stopped == 1 && g_wdt_disable_calls == 3);
    assert(g_sdam[BR_REBOOT_CELL] == 0x00);
    assert(g_psci_off_calls == 2);
    assert(g_perm_maps + g_temp_maps + g_temp_unmaps == maps_at_boot);

    __atomic_store_n(&g_dev_stop, 1, __ATOMIC_RELEASE);
    pthread_join(dev_thr, NULL);
  }

  puts("PASS: platform power dispatch, pre-mapped 2x4K SPMI SDAM 0x48 orderly clear, WDT disable, and panic-to-Fastboot preservation");
  return 0;
}
