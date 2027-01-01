// SPDX-License-Identifier: MIT
// Seven-issue latency export: command/pass phases, allocation/release, CPU,
// render thread waits, display arrival, fault and unnest evidence, and the
// touch report times that bound the analysed windows; with shots=<s>,
// scene screenshots for the colour checks.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#define BDE_DC __attribute__((section("__DATA_CONST,__const")))
static int unixnu_require_root(const struct sysctl_req *req) {
  if (!req->newptr) return 0;
  return kauth_cred_getuid(kauth_cred_get()) == 0 ? 0 : EPERM;
}

extern int boot_diag_request;
extern volatile int boot_diag_status;
SYSCTL_DECL(_kern);
SYSCTL_INT(_kern, OID_AUTO, unixnu_diag_request, CTLFLAG_RW | CTLFLAG_LOCKED,
           &boot_diag_request, 0, "Request one enabled diagnostic export");
SYSCTL_INT(_kern, OID_AUTO, unixnu_diag_status, CTLFLAG_RD | CTLFLAG_LOCKED,
           (int *)&boot_diag_status, 0, "Diagnostic export state");
// The previous run's UFS log (BootLog.c prev_log_copy): its header, message area, newest slots and startup checkpoints, copied before
// this run's writer first wrote over them; ENOENT when nothing was kept. Read with `sysctl -b kern.unixnu_prev_log > prev.bin` and
// decode with scripts/read-sheng-log.py --prev prev.bin. Readable by every local user, like the board's other diagnostics.
extern uint8_t *volatile boot_log_prev;
extern volatile uint32_t boot_log_prev_bytes;
static int unixnu_prev_log SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  const uint8_t *blob = __atomic_load_n(&boot_log_prev, __ATOMIC_ACQUIRE);
  if (!blob) return ENOENT;
  return SYSCTL_OUT(req, blob, boot_log_prev_bytes);
}
SYSCTL_PROC(_kern, OID_AUTO, unixnu_prev_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_prev_log, "S",
            "The previous run's UFS log, copied before this run's log writer started");

// Read-only telemetry for SoftwareAES hardware-key selectors and per-process hv_vmm_present filtering.
// Read with `sysctl -n kern.unixnu_fairplay_diag`.
#include "FairPlayDiagExport.h"
extern volatile uint32_t native_aes_registered __attribute__((weak_import));
extern volatile uint32_t native_aes_fairplay_key_uses __attribute__((weak_import));
extern volatile uint32_t native_aes_nonce_key_uses __attribute__((weak_import));
extern volatile uint32_t native_aes_unsupported_key __attribute__((weak_import));
extern volatile uint32_t native_aes_last_unsupported_selector __attribute__((weak_import));
extern volatile uint32_t native_vmm_hide_hits __attribute__((weak_import));
static int unixnu_fairplay_diag SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  char hide[256];
  char text[SHENG_FAIRPLAY_DIAG_TEXT];
  if (!PE_parse_boot_argn("vmm-hide", hide, sizeof hide)) hide[0] = 0;
  hide[sizeof hide - 1] = 0;
  const uint32_t reg = &native_aes_registered ? __atomic_load_n(&native_aes_registered, __ATOMIC_RELAXED) : 0;
  const uint32_t hits = &native_vmm_hide_hits ? __atomic_load_n(&native_vmm_hide_hits, __ATOMIC_RELAXED) : 0;
  const uint32_t fp = &native_aes_fairplay_key_uses ? __atomic_load_n(&native_aes_fairplay_key_uses, __ATOMIC_RELAXED) : 0;
  const uint32_t nonce = &native_aes_nonce_key_uses ? __atomic_load_n(&native_aes_nonce_key_uses, __ATOMIC_RELAXED) : 0;
  const uint32_t unsup = &native_aes_unsupported_key ? __atomic_load_n(&native_aes_unsupported_key, __ATOMIC_RELAXED) : 0;
  const uint32_t last_sel = &native_aes_last_unsupported_selector ? __atomic_load_n(&native_aes_last_unsupported_selector, __ATOMIC_RELAXED) : 0;
  const size_t length = sheng_fairplay_diag_text(reg, hits, fp, nonce, unsup, last_sel, hide, text, sizeof text);
  return SYSCTL_OUT(req, text, length);
}
SYSCTL_PROC(_kern, OID_AUTO, unixnu_fairplay_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_fairplay_diag, "A",
            "SoftwareAES selector counters and vmm-hide telemetry");

extern volatile int32_t native_als_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_als_ev_stats[16] __attribute__((weak_import));
extern char native_als_pkt_log[640] __attribute__((weak_import));
extern volatile int32_t native_qrtr_stats[16] __attribute__((weak_import));
extern char native_qrtr_text[96] __attribute__((weak_import));
extern volatile int32_t native_tftp_stats[8] __attribute__((weak_import));
extern volatile int32_t native_fastrpc_stats[16] __attribute__((weak_import));
extern char native_fastrpc_misses[192] __attribute__((weak_import));
extern volatile int32_t native_als_cct_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_als_cct_bits[8] __attribute__((weak_import));
extern volatile int32_t native_als_cct_milli[8] __attribute__((weak_import));
extern volatile uint8_t native_als_cct_raw[32] __attribute__((weak_import));
extern volatile int32_t native_als_cct_raw_len __attribute__((weak_import));
extern volatile int32_t native_als_hid_stats[16] __attribute__((weak_import));
static int unixnu_als_diag SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  const size_t cap = 3072u;
  char *text = (char *)IOMallocData(cap);
  if (!text) return ENOMEM;
  int32_t a[16] = {0}, q[16] = {0}, t[8] = {0}, f[16] = {0}, h[16] = {0};
  uint32_t ev[16] = {0};
  char qtxt[96] = {0}, fmiss[192] = {0}, apkt[640] = {0};
  if (native_als_stats) for (unsigned i = 0; i < 16; ++i) a[i] = native_als_stats[i];
  if (native_als_ev_stats) for (unsigned i = 0; i < 16; ++i) ev[i] = native_als_ev_stats[i];
  if (native_als_pkt_log) { memcpy(apkt, native_als_pkt_log, sizeof(apkt) - 1); apkt[sizeof(apkt) - 1] = '\0'; }
  if (native_qrtr_stats) for (unsigned i = 0; i < 16; ++i) q[i] = native_qrtr_stats[i];
  if (native_qrtr_text) { memcpy(qtxt, native_qrtr_text, sizeof(qtxt) - 1); qtxt[sizeof(qtxt) - 1] = '\0'; }
  if (native_tftp_stats) for (unsigned i = 0; i < 8; ++i) t[i] = native_tftp_stats[i];
  if (native_fastrpc_stats) for (unsigned i = 0; i < 16; ++i) f[i] = native_fastrpc_stats[i];
  if (native_fastrpc_misses) { memcpy(fmiss, native_fastrpc_misses, sizeof(fmiss) - 1); fmiss[sizeof(fmiss) - 1] = '\0'; }
  if (native_als_hid_stats) for (unsigned i = 0; i < 16; ++i) h[i] = native_als_hid_stats[i];
  static const char BDE_DC fmt[] =
      "als: mode=%d qrtr=%d srv=%d:%d suid=%d/%d en=%d samp=%d mlux=%d bl=%d tx=%d/%d rx=%d disp=%d\n"
      "als-ev: qmi_rx=%u resp=%u/%u/%u ind=%u dec_fail=%u ev_tot=%u id774=%u id140=%u id128=%u id_oth=%u(%u) flt_n=%u st=%u\n"
      "als-pkt: %s\n"
      "qrtr: open=%d rx=%d tx=%d txerr=%d srv=%d bye=%d cli=%d data=%d drop=%d resume=%d cmd=%x len=%d unrt=%d last=%x res=%d\n"
      "qrtr-svc: %s\n"
      "tftp: stage=%d srv=%d:%d rrq=%d wrq=%d blk=%d err=%d bytes=%d\n"
      "fastrpc: stage=%d glink=%d tx=%d/%d rx=%d up=%d/%d cb=%d flis=%d/%d open=%d/%d rd=%d wr=%d err=%d reg=%d\n"
      "fastrpc-miss: %s\n"
      "als-hid: alloc=%d init=%d start=%d reg=%d disp=%d fail=%d mlux=%d disp_lux=%d";
  const int n = snprintf(
      text, cap, fmt,
      (int)a[0], (int)a[1], (int)a[2], (int)a[3], (int)a[4], (int)a[5], (int)a[6], (int)a[7],
      (int)a[8], (int)a[9], (int)a[10], (int)a[11], (int)a[12], (int)a[13],
      (unsigned)ev[0], (unsigned)ev[1], (unsigned)ev[2], (unsigned)ev[3], (unsigned)ev[4],
      (unsigned)ev[5], (unsigned)ev[6], (unsigned)ev[7], (unsigned)ev[8], (unsigned)ev[9],
      (unsigned)ev[10], (unsigned)ev[11], (unsigned)ev[12], (unsigned)ev[13],
      apkt[0] ? apkt : "-",
      (int)q[0], (int)q[1], (int)q[2], (int)q[3], (int)q[4], (int)q[5], (int)q[6], (int)q[7],
      (int)q[8], (int)q[9], (unsigned)q[10], (int)q[11], (int)q[12], (unsigned)q[13], (int)q[14],
      qtxt[0] ? qtxt : "-",
      (int)t[0], (int)t[1], (int)t[2], (int)t[3], (int)t[4], (int)t[5], (int)t[6], (int)t[7],
      (int)f[0], (int)f[1], (int)f[2], (int)f[3], (int)f[4], (int)f[5], (int)f[6], (int)f[7],
      (int)f[8], (int)f[9], (int)f[10], (int)f[11], (int)f[12], (int)f[13], (int)f[14], (int)f[15],
      fmiss[0] ? fmiss : "-",
      (int)h[0], (int)h[1], (int)h[2], (int)h[3], (int)h[4], (int)h[5], (int)h[6], (int)h[7]);
  size_t len = n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
  if (&native_als_hid_stats && len + 1u < cap) {
    static const char BDE_DC f_hid_color[] = " cct=%d cin=%d ctx=%d\n";
    int nh = snprintf(text + len, cap - len, f_hid_color, (int)h[7], (int)h[8], (int)h[9]);
    if (nh > 0) len += (size_t)nh < cap - len ? (size_t)nh : cap - len - 1u;
  }
  if (&native_als_cct_stats && len + 1u < cap) {
    static const char BDE_DC f_cct[] =
      "cct: st=%d suid=%x:%x rx=%d err=%d smp=%d n=%d src=%x ec=%d acc=%d K=%d\n";
    const volatile int32_t *r = native_als_cct_stats;
    int nc = snprintf(text + len, cap - len, f_cct,
                      r[0], (unsigned)r[1], (unsigned)r[2], r[3], r[4], r[5], r[6],
                      (unsigned)r[7], r[8], r[9], r[11]);
    if (nc > 0) len += (size_t)nc < cap - len ? (size_t)nc : cap - len - 1u;
  }
  if (&native_als_cct_stats && native_als_cct_stats[5] > 0 &&
      &native_als_cct_bits && &native_als_cct_milli && len + 1u < cap) {
    static const char BDE_DC f_cctd[] =
      "cct-data: bits=%08x,%08x,%08x,%08x,%08x,%08x milli=%d,%d,%d,%d,%d,%d\n";
    const volatile uint32_t *rb = native_als_cct_bits;
    const volatile int32_t *rm = native_als_cct_milli;
    int nd = snprintf(text + len, cap - len, f_cctd,
                      (unsigned)rb[0], (unsigned)rb[1], (unsigned)rb[2],
                      (unsigned)rb[3], (unsigned)rb[4], (unsigned)rb[5],
                      rm[0], rm[1], rm[2], rm[3], rm[4], rm[5]);
    if (nd > 0) len += (size_t)nd < cap - len ? (size_t)nd : cap - len - 1u;
  }
  if (&native_als_cct_raw_len && native_als_cct_raw_len > 0 && &native_als_cct_raw && len + 1u < cap) {
    static const char hexd[] = "0123456789abcdef";
    char raw_hex[65];
    const int raw_len = native_als_cct_raw_len < 32 ? native_als_cct_raw_len : 32;
    for (int i = 0; i < raw_len; ++i) {
      const unsigned b = native_als_cct_raw[i];
      raw_hex[i * 2] = hexd[(b >> 4) & 15u];
      raw_hex[i * 2 + 1] = hexd[b & 15u];
    }
    raw_hex[raw_len * 2] = 0;
    static const char BDE_DC f_cctraw[] = "cct-raw: len=%d hex=%s\n";
    int nr = snprintf(text + len, cap - len, f_cctraw, native_als_cct_raw_len, raw_hex);
    if (nr > 0) len += (size_t)nr < cap - len ? (size_t)nr : cap - len - 1u;
  }
  const int rc = SYSCTL_OUT(req, text, len + 1);
  IOFreeData(text, cap);
  return rc;
}
static const char BDE_DC d_als_diag[] = "QSH ALS, QRTR, TFTP, FastRPC, and native IOHIDEventService telemetry";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_als_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_als_diag, "A",
            d_als_diag);

// The cached CPU sampler is independent of diagnostic export; reading never polls hardware or starts the governor.
#include "CpuFreqSnapshot.h"
extern size_t sheng_cpufreq_snapshot_text(char *, size_t) __attribute__((weak_import));
static int unixnu_cpufreq SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!sheng_cpufreq_snapshot_text) return ENOTSUP;
  char text[SHENG_CPUFREQ_SNAPSHOT_TEXT];
  const size_t length = sheng_cpufreq_snapshot_text(text, sizeof text);
  return SYSCTL_OUT(req, text, length);
}
SYSCTL_PROC(_kern, OID_AUTO, unixnu_cpufreq, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_cpufreq, "A",
            "Cached EPSS domain state and CPU governor sample (kHz, per mille, nanoseconds)");

// Raw LUT rows are returned from the lock-protected cache; this read path never touches EPSS.
extern size_t sheng_cpufreq_lut_snapshot_copy(void *, size_t) __attribute__((weak_import));
static int unixnu_cpufreq_lut SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!sheng_cpufreq_lut_snapshot_copy) return ENOTSUP;
  sheng_cpufreq_lut_snapshot snapshot;
  const size_t length = sheng_cpufreq_lut_snapshot_copy(&snapshot, sizeof snapshot);
  if (length != sizeof snapshot) return EOVERFLOW;
  return SYSCTL_OUT(req, &snapshot, length);
}
SYSCTL_PROC(_kern, OID_AUTO, unixnu_cpufreq_lut, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_cpufreq_lut, "S",
            "Cached raw SM8550 EPSS frequency LUT snapshot, version 2");

extern size_t sheng_dp_format_report(char *out, size_t capacity) __attribute__((weak_import));
extern int sheng_dp_control(int set, int value) __attribute__((weak_import));
static int unixnu_dp_status SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!&sheng_dp_format_report) return ENOTSUP;
  const size_t capacity = 2048u;
  char *text = IOMallocData(capacity);
  if (!text) return ENOMEM;
  const size_t length = sheng_dp_format_report(text, capacity);
  const int error = SYSCTL_OUT(req, text, length);
  IOFreeData(text, capacity);
  return error;
}
static const char d_dp_status[] BDE_DC = "USB-C DisplayPort Alt-Mode status, DPCD, link training, and EDID modes (dp=1/2/3)";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_dp_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, unixnu_dp_status, "A", d_dp_status);

static int unixnu_dp_ctrl SYSCTL_HANDLER_ARGS {
#pragma unused(arg1, arg2)
  if (!&sheng_dp_control) return ENOTSUP;
  const int auth = unixnu_require_root(req);
  if (auth) return auth;
  int value = sheng_dp_control(0, 0);
  if (value < 0) return ENOTSUP;
  const int error = sysctl_handle_int(oidp, &value, 0, req);
  if (error || !req->newptr) return error;
  const int rc = sheng_dp_control(1, value);
  return rc == -2 ? EINVAL : rc < 0 ? ENOTSUP : 0;
}
static const char d_dp_ctrl[] BDE_DC = "USB-C DP ctrl: 1=reprobe 2=hw 3=off 4=train+TPG 5=TPG-off 6=flip-lanemap 7=next-mode";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_dp_ctrl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, unixnu_dp_ctrl, "I", d_dp_ctrl);

extern size_t qcom_dwc3_format_diag(char *out, size_t capacity) __attribute__((weak_import));
static int unixnu_usb_diag SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!&qcom_dwc3_format_diag) return ENOTSUP;
  const size_t capacity = 4096u;
  char *text = (char *)IOMallocData(capacity);
  if (!text) return ENOMEM;
  const size_t length = qcom_dwc3_format_diag(text, capacity);
  const int error = SYSCTL_OUT(req, text, length);
  IOFreeData(text, capacity);
  return error;
}
static const char d_usb_diag[] BDE_DC = "QcomDwc3 device and host state, xHCI interrupters and first failed transfers";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_usb_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, unixnu_usb_diag, "A", d_usb_diag);

extern volatile uint32_t native_touch_wake_diag[6] __attribute__((weak_import));
extern volatile uint32_t native_touch_detect[3] __attribute__((weak_import));
extern uint32_t native_touch_pin_level(void) __attribute__((weak_import));
extern volatile uint32_t native_keyboard_lid_closed __attribute__((weak_import));
static int unixnu_touch_diag SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  const size_t cap = 256u;
  char *text = (char *)IOMallocData(cap);
  if (!text) return ENOMEM;
  uint32_t w[6] = {0}, det[3] = {0};
  if (&native_touch_wake_diag) for (unsigned i = 0; i < 6; ++i) w[i] = native_touch_wake_diag[i];
  if (&native_touch_detect) for (unsigned i = 0; i < 3; ++i) det[i] = native_touch_detect[i];
  const uint32_t pin = &native_touch_pin_level ? native_touch_pin_level() : 2u;
  const uint32_t lid = &native_keyboard_lid_closed ? native_keyboard_lid_closed : 0u;
  static const char BDE_DC t_fmt[] = "wake=%u/%u/%u/%u rc=%u fw=0x%x hit=%u ref=%u palm=%u lid=%u pin=%u\n";
  int n = snprintf(text, cap, t_fmt, w[0], w[1], w[2], w[3], w[4], w[5], det[0], det[1], det[2], lid, pin);
  if (n < 0) n = 0;
  if ((size_t)n >= cap) n = (int)(cap - 1u);
  const int rc = SYSCTL_OUT(req, text, (size_t)n + 1u);
  IOFreeData(text, cap);
  return rc;
}
static const char d_touch_diag[] BDE_DC = "TDDI touch wake check, finger/ref/palm counters, and IRQ pin state";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_touch_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, unixnu_touch_diag, "A", d_touch_diag);

extern void native_wifi_logf(int, const char *, ...) __attribute__((weak_import));
/* Opt-in capture of the cache loader's own error log. Runs on the log writer,
 * reads one fixed file and stops after two minutes; ordinary boots do no I/O. */
void boot_cache_loader_log_capture(unsigned now) {
  static int enabled = -1, last_error = -1;
  static unsigned next_read;
  static uint64_t last_size = UINT64_MAX;
  static struct timespec last_modified;
  static char *buffer;
  enum {capacity = 8192};
  if (enabled < 0) {
    uint32_t value = 0;
    enabled = PE_parse_boot_argn("cache-log", &value, sizeof value) && value == 1;
  }
  if (!enabled || !&native_wifi_logf) return;
  if (now > 120) { if (buffer) {IOFreeData(buffer, capacity); buffer = NULL;} return; }
  if (now < 10 || now < next_read) return;
  next_read = now + 4;
  vfs_context_t ctx = vfs_context_kernel();
  vnode_t vp = NULLVP;
  const char *path = "/private/var/log/com.apple.xpc.launchd/launchd_cache_loader.log";
  int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
  struct vnode_attr va;
  VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size); VATTR_WANTED(&va, va_modify_time);
  if (!error) error = vnode_getattr(vp, &va, ctx);
  if (!error && (va.va_data_size != last_size ||
      va.va_modify_time.tv_sec != last_modified.tv_sec || va.va_modify_time.tv_nsec != last_modified.tv_nsec)) {
    if (!buffer) buffer = IOMallocData(capacity);
    if (!buffer) error = ENOMEM;
    else {
      uint64_t offset = va.va_data_size > capacity ? va.va_data_size - capacity : 0;
      int length = (int)(va.va_data_size - offset), resid = length;
      error = vn_rdwr(UIO_READ, vp, buffer, length, (off_t)offset, UIO_SYSSPACE,
          IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
      if (!error && resid >= 0 && resid <= length) {
        length -= resid; last_size = va.va_data_size; last_modified = va.va_modify_time;
        native_wifi_logf(6, "cache-loader-file: size %llu offset %llu bytes %d mtime %llu.%09u", last_size, offset, length,
            (unsigned long long)last_modified.tv_sec, (unsigned)last_modified.tv_nsec);
        for (int at = 0; at < length;) {
          int n = 0;
          while (at + n < length && n < 76 && buffer[at + n] != '\n') ++n;
          if (n) native_wifi_logf(6, "cache-loader-file %u: %.*s", (unsigned)(offset + at), n, buffer + at);
          at += n;
          if (at < length && buffer[at] == '\n') ++at;
        }
      } else if (!error) error = EIO;
    }
  }
  if (vp) vnode_close(vp, FREAD, ctx);
  if (error != last_error) {last_error = error; native_wifi_logf(6, "cache-loader-file: read status %d", error);}
}

enum {DiagMaxFiles = 128, DiagPath = 192, DiagDepth = 0, DiagChunk = 256 * 1024, DiagNote = 32768};
struct diag_file {char path[DiagPath]; uint64_t size, offset; uint32_t mode, uid, gid, root, keep;};
static struct diag_file *diag_files;
static uint32_t diag_count, diag_skipped_count;
static void *cache_input;
static uint32_t cache_input_size, cache_keep;
uint32_t boot_cache_input_ready(void) {return __atomic_load_n(&cache_input_size,__ATOMIC_ACQUIRE);}
void boot_cache_input_capture(user_addr_t address,uint64_t size) {
  uint32_t enabled=0;
  if(!PE_parse_boot_argn("cache-log",&enabled,sizeof enabled) || enabled!=1 ||
      !address || size<32 || size>4*1024*1024 || boot_cache_input_ready())return;
  void *data=IOMallocAligned((size_t)size,PAGE_SIZE);
  if(!data)return;
  if(copyin(address,data,(size_t)size)){IOFreeAligned(data,(size_t)size);return;}
  cache_input=data;
  __atomic_store_n(&cache_input_size,(uint32_t)size,__ATOMIC_RELEASE);
}
static const char *const cache_paths[]={
  "/System/Library/xpc/launchd.plist", "/private/var/ngpu/xpc/launchd.plist",
  "/private/var/log/com.apple.xpc.launchd/launchd_cache_loader.log"
};
static int cache_path(const char *path) {
  if(!boot_cache_input_ready())return 0;
  for(unsigned i=0;i<sizeof cache_paths/sizeof cache_paths[0];++i)if(!strcmp(path,cache_paths[i]))return 1;
  return 0;
}

static char *diag_note;   // diag-skipped.txt
static size_t diag_note_used;
volatile uint32_t boot_diag_files, boot_diag_skipped, boot_diag_errors;
volatile uint32_t boot_diag_alloc;   // the scan's allocations that failed: 1 the file table, 2 the note

#include "BootLatencyTrace.h"
#include "BootLatencyFiles.h"
static void *latency_data;static uint32_t latency_size;
enum {LatencyCapacity=16+524288*72};

static const char *const diag_roots[] = {
  "/private/var/mobile/Library/Caches/com.apple.backboardd/m2v/frames.trace",
  "/private/var/root/Library/Caches/com.apple.backboardd/m2v/frames.trace",
  "/private/var/tmp/NativeAdrenoMetal.trace/frames.trace",
  "/private/var/tmp/NativeAdrenoMetal.cache",
  "/Users/Shared/unixnu-test",
  "/Library/Logs/DiagnosticReports",
  "/Library/Logs/DiagnosticReports/Retired",
  "/Users/unixnu/Library/Logs/DiagnosticReports",
  "/Users/unixnu/Library/Logs/DiagnosticReports/Retired",
  "/private/var/mobile/Library/Logs/CrashReporter",
  "/private/var/root/Library/Logs/CrashReporter",
};
extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
// The kernel's rings, as text (kernel.rings.txt), formatted at the scan so its length is known and emitted as it was then.
extern volatile uint64_t (*native_legacy_ring)[2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_ring_cap __attribute__((weak_import));
extern volatile uint32_t native_legacy_ring_count __attribute__((weak_import));
extern volatile uint64_t native_legacy_snap[64][2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_snap_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swapstat[16] __attribute__((weak_import));
extern volatile uint64_t (*native_adreno_tl)[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_tl_cap __attribute__((weak_import));
extern volatile uint32_t native_adreno_tl_count __attribute__((weak_import));
extern volatile uint32_t native_gop_wait_ring_count __attribute__((weak_import));
extern volatile uint64_t native_gop_wait_ring[64][3] __attribute__((weak_import));
extern volatile uint32_t native_gop_wait_reasons[4] __attribute__((weak_import));
extern char *PE_boot_args(void);
extern char boot_log_autoreset_text[200];
enum {DiagRings = 4194304};
static char *rings_text;
static size_t rings_len;
static uint32_t rings_keep;
extern uint32_t native_gpu_trace_snapshot(void *,uint32_t) __attribute__((weak_import));
static void *gpu_trace_data[1];
static uint32_t gpu_trace_size[1];
static const char *gpu_trace_name[1]={"gpu.trace.bin"};
static const uint32_t gpu_trace_capacity[1]={32+(65536+4096)*120};

static void note(const char *text, const char *path, int error) {
  if (!diag_note) return;
  int n = snprintf(diag_note + diag_note_used, DiagNote - diag_note_used, "%s %s %d\n", text, path, error);
  if (n > 0 && diag_note_used + (size_t)n < DiagNote) diag_note_used += (size_t)n;
}

static void add(const char *path, uint32_t root, vfs_context_t ctx) {
  const int phase1_ring=bl_phase1_path(path);
  if (phase1_ring && root != sizeof diag_roots/sizeof diag_roots[0]) return;
  const unsigned macos_limit=phase1_ring ? bl_phase1_limit(path) : bl_macos_file_limit(path);
  if(!bl_latency_file(path) && !cache_path(path) && !macos_limit)return;
  vnode_t file = NULLVP;
  int error = vnode_lookup(path,phase1_ring?VNODE_LOOKUP_NOFOLLOW_ANY:0,&file,ctx);
  if (!error && phase1_ring && vnode_vtype(file)!=VREG) {vnode_put(file);return;}
  if (error) {note("lookup", path, error); ++boot_diag_errors; return;}
  struct vnode_attr va;
  VATTR_INIT(&va);
  VATTR_WANTED(&va, va_data_size);
  VATTR_WANTED(&va, va_mode);
  VATTR_WANTED(&va, va_uid);
  VATTR_WANTED(&va, va_gid);
  error = vnode_getattr(file, &va, ctx);
  vnode_put(file);
  if (error) {note("getattr", path, error); ++boot_diag_errors; return;}
  if (phase1_ring && (!bl_phase1_uid_ok(path, (unsigned)va.va_uid) || !va.va_data_size || va.va_data_size > macos_limit)) return;
  if (diag_count >= DiagMaxFiles) {note("unlisted", path, (int)(va.va_data_size >> 10)); ++diag_skipped_count; return;}
  struct diag_file *f = &diag_files[diag_count++];
  strlcpy(f->path, path, sizeof f->path);
  f->size = va.va_data_size; f->mode = va.va_mode; f->uid = va.va_uid; f->gid = va.va_gid; f->root = root; f->keep = 0;
  f->offset=0;
  if(macos_limit && f->size>macos_limit){
    note("truncated",path,(int)(f->size>>10));
    const size_t length=strlen(path);
    if(length>=4 && !strcmp(path+length-4,".png")){--diag_count;return;}
    if(length>=4 && !strcmp(path+length-4,".log"))f->offset=f->size-macos_limit;
    f->size=macos_limit;
  }
}

static void scan(const char *path, unsigned depth, uint32_t root, vfs_context_t ctx) {
  vnode_t dir = NULLVP;
  int error = vnode_lookup(path, 0, &dir, ctx);
  if (error) {note("lookup", path, error); ++boot_diag_errors; return;}
  if (vnode_vtype(dir) == VREG) {vnode_put(dir); add(path, root, ctx); return;}
  if (vnode_vtype(dir) != VDIR) {vnode_put(dir); return;}
  char *buffer = IOMallocData(8192);
  char *child = IOMallocData(DiagPath);
  if (!buffer || !child) {vnode_put(dir); if (buffer) IOFreeData(buffer, 8192); if (child) IOFreeData(child, DiagPath); return;}
  off_t offset = 0;
  for (int eof = 0; !eof;) {
    uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
    if (!uio) break;
    uio_addiov(uio, CAST_USER_ADDR_T(buffer), 8192);
    int count = 0;
    error = VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
    const size_t got = 8192 - (size_t)uio_resid(uio);
    offset = uio_offset(uio);
    uio_free(uio);
    if (error) {note("readdir", path, error); ++boot_diag_errors; break;}
    if (!got) break;
    for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
      const struct dirent *d = (const struct dirent *)(buffer + at);
      if (!d->d_reclen) {eof = 1; break;}
      at += d->d_reclen;
      if (!d->d_ino || (d->d_namlen == 1 && d->d_name[0] == '.') || (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
      if ((size_t)snprintf(child, DiagPath, "%s/%.*s", path, (int)d->d_namlen, d->d_name) >= DiagPath) {note("long", path, 0); continue;}
      if (d->d_type == DT_DIR) {
        if (depth < DiagDepth) scan(child, depth + 1, root, ctx);
        continue;
      }
      if (d->d_type != DT_REG) continue;
      add(child, root, ctx);
    }
  }
  IOFreeData(child, DiagPath);
  IOFreeData(buffer, 8192);
  vnode_put(dir);
}

// Root order first; inside a root the later name first (log files are numbered upward, so the newest comes first).
static int worth(const void *a, const void *b) {
  const struct diag_file *x = a, *y = b;
  if (x->root != y->root) return x->root < y->root ? -1 : 1;
  return -strcmp(x->path, y->path);
}

// Touch reports: kernel.touch.bin, the time of every report the touch driver handed to the HID event driver (HidInputProbe.cpp).
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
extern volatile uint64_t *native_touch_report_ring __attribute__((weak_import));
extern volatile uint32_t native_touch_report_count __attribute__((weak_import));
enum {TouchRing = 65536};
// Display refresh ticks (LegacyDisplayProbe.cpp), kernel.vsync.bin: header "VSY1", total, kept, 0; then u64 (microseconds << 3) | event
// (0 armed, 1 sent, 2 idle stop, 3 late, 4 started, 5 refresh reported), oldest first.
#include "TouchTrace.h"
_Static_assert(sizeof(struct touch_trace_row) == 48, "TPR1 row");
extern const struct touch_trace_row *sheng_touch_trace_freeze(uint32_t *) __attribute__((weak_import));
extern unsigned native_legacy_prepare_report(char *,unsigned) __attribute__((weak_import));
static const struct touch_trace_row *path_trace;
static uint32_t path_total, path_kept;
extern uint64_t *native_legacy_vsync_ring __attribute__((weak_import));
extern volatile uint32_t native_legacy_vsync_count __attribute__((weak_import));
enum {VsyncRing = 65536};
// CPU frequency governor windows (CpuFreqProbe.cpp), kernel.cpufreq.bin: header "CPF1", total, kept, 0; then 32-byte records
// {u64 microseconds, u16 voted MHz[3], u16 running MHz[3], u16 busiest CPU per mille[3], u16 flags (1 touch boost, 2 frame floor), u32 0},
// domains 0 the A510s, 1 the A715/A710s, 2 the X3.
struct cpufreq_rec {uint64_t abs; uint16_t vote_mhz[3], state_mhz[3], busy_pm[3]; uint16_t flags; uint32_t reserved;};
_Static_assert(sizeof(struct cpufreq_rec) == 32, "cpufreq record");
extern struct cpufreq_rec *native_cpufreq_ring __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_count __attribute__((weak_import));
enum {CpuFreqRing = 32768};
// The client sampler (BootUiTraceProbe.c): kernel.client.bin is its ring in time order (16-byte header "CLI1", u32 total, u32 kept, u32 flags;
// then 128-byte records {u64 microseconds, i32 pid, u16 state, i16 priority, u32 context switches, i32 mach_msg peer pid, u64 CPU time
// (mach units), u64 wait event, u64 frames[11] (pc, lr, nine callers)}); kernel.rings.txt has a C row per target (pid, shared cache
// slide, main image address, name). A record lasts until the next one of the same pid (unchanged blocked threads are not repeated).
// Flag 1: records with peer -2 carry the interrupted CPU number in the wait slot and the time observed on that CPU.
struct cs_rec {uint64_t abs; int32_t pid; uint16_t state; int16_t pri; uint32_t cs; int32_t peer; uint64_t cpu, wait, frames[11];};
struct cs_target {int pid; unsigned slide; uint64_t image, seen; char name[32];};
// CPU occupancy (BootUiTraceProbe.c), kernel.cpus.bin: header "CPU1", total, kept, 0; then 40-byte records {u64 microseconds, i16 priority
// of what runs on CPU 0..7, u8 idle thread on CPU 0..7 (2: the sampler itself), u8 processor state 0..7}.
struct cs_cpu {uint64_t abs; int16_t pri[8]; uint8_t idle[8], state[8];};
extern struct cs_cpu *boot_cpu_ring __attribute__((weak_import));
extern volatile uint32_t boot_cpu_count __attribute__((weak_import));
enum {CpuRing = 65536};
static uint32_t cpu_kept, cpu_keep;
// Process CPU time (BootUiTraceProbe.c), kernel.ptime.bin: header "PTM1", total, kept, 0; then 24-byte records {u64 microseconds of the
// pass, i32 pid, u32 user microseconds, u32 system microseconds since the pid's last pass (100 ms apart), i16 base priority, u16 0}.
struct cs_ptime {uint64_t abs; int32_t pid; uint32_t user_us, system_us; int16_t priority; uint16_t reserved;};
extern struct cs_ptime *boot_ptime_ring __attribute__((weak_import));
extern const char *boot_ptime_name(int) __attribute__((weak_import));   // the name the CPU time pass saw: a process gone by the export has none
extern volatile uint32_t boot_ptime_count __attribute__((weak_import));
enum {PtimeRing = 131072};   // BootUiTraceProbe.c CS_PTIME_RING
static uint32_t ptime_kept, ptime_keep;
// Large GPU allocations (the driver's BoAlloc hook, NativeAdrenoPublish.cpp), kernel.boalloc.bin: header "BOA1", total, kept, 0; then
// 256-byte records {the driver's 56-byte phase record (u64 microseconds entered; u32 KiB, flags, then microseconds: limit lock, create,
// wire, clean, lock, dispatch, discard; u32 spans, i32 status, u32 0), i32 pid, u32 0, then the caller's user stack: u64 shared cache
// slide, u64 frames[16], two images {u64 Mach-O header address, u8 uuid[16]}, u32 frame count, u32 walk error}.
struct bo_trace {uint64_t entered; uint32_t kib, flags, limit_us, create_us, wire_us, clean_us, lock_us, dispatch_us, discard_us, spans;
  int32_t status; uint32_t reserved;};
struct boot_user_image {uint64_t base; uint8_t uuid[16];};
struct boot_user_stack {uint64_t slide, frames[16]; struct boot_user_image images[2]; uint32_t count, error;};
struct boalloc_rec {struct bo_trace trace; int32_t pid; uint32_t reserved; struct boot_user_stack stack;};
_Static_assert(sizeof(struct boalloc_rec) == 256, "boalloc record");
extern void (*native_adreno_bo_hook)(const struct bo_trace *) __attribute__((weak_import));
extern void boot_user_stack_here(struct boot_user_stack *) __attribute__((weak_import));
enum {BoAllocRing = 8192};
static struct boalloc_rec *boalloc_ring;
static volatile uint32_t boalloc_count;
static uint32_t boalloc_kept, boalloc_keep;
static void boalloc_hook(const struct bo_trace *trace) {
  struct boalloc_rec r;
  memset(&r, 0, sizeof r);
  r.trace = *trace; r.pid = proc_selfpid();
  if (&boot_user_stack_here) boot_user_stack_here(&r.stack);
  const uint32_t n = __atomic_fetch_add(&boalloc_count, 1, __ATOMIC_RELAXED);
  boalloc_ring[n & (BoAllocRing - 1)] = r;
}
extern void boot_client_sampler_start(void) __attribute__((weak_import));
extern struct cs_rec *boot_client_ring __attribute__((weak_import));
extern volatile uint32_t boot_client_count __attribute__((weak_import));
extern struct cs_target boot_client_targets[32] __attribute__((weak_import));
extern volatile unsigned boot_client_target_count __attribute__((weak_import));
enum {ClientRing = 262144};   // BootUiTraceProbe.c CS_RING
static uint32_t client_kept, client_keep;
static uint32_t touch_kept,touch_keep;
static uint32_t vsync_kept,vsync_keep,cpufreq_kept,cpufreq_keep;

static void latency_tick(void) {
  if (!&native_legacy_swapstat || native_legacy_swapstat[9] < 50) return;   // the home screen draws
  boot_latency_start();
  if (&boot_client_sampler_start) boot_client_sampler_start();
  // Everything below allocates only now, once the home screen draws: nothing of this trace runs during startup.
  if (&native_adreno_bo_hook && !boalloc_ring) {
    boalloc_ring = IOMallocAligned(sizeof(struct boalloc_rec) * BoAllocRing, PAGE_SIZE);
    if (boalloc_ring) {memset(boalloc_ring, 0, sizeof(struct boalloc_rec) * BoAllocRing); native_adreno_bo_hook = boalloc_hook;}
  }
  if (&native_legacy_vsync_ring && !native_legacy_vsync_ring) {
    uint64_t *ticks = IOMallocAligned(sizeof(uint64_t) * VsyncRing, PAGE_SIZE);
    if (ticks) {memset(ticks, 0, sizeof(uint64_t) * VsyncRing); native_legacy_vsync_ring = ticks;}
  }
  if (&native_cpufreq_ring && !native_cpufreq_ring) {
    struct cpufreq_rec *windows = IOMallocAligned(sizeof(struct cpufreq_rec) * CpuFreqRing, PAGE_SIZE);
    if (windows) {memset(windows, 0, sizeof(struct cpufreq_rec) * CpuFreqRing); native_cpufreq_ring = windows;}
  }
  if (&native_touch_report_ring && !native_touch_report_ring) {
    uint64_t *touches = IOMallocAligned(sizeof(uint64_t) * TouchRing, PAGE_SIZE);
    if (touches) {memset(touches, 0, sizeof(uint64_t) * TouchRing); native_touch_report_ring = touches;}
  }
}

// Scene screenshots (boot-arg shots=<first second of log time>, absent or 0: none): bursts of DiagBurst shots 50 ms apart (about six
// frames at 120 Hz), one burst every DiagBurstEvery seconds from that second on, up to DiagShots, of the panel at quarter resolution (every
// fourth pixel of every fourth row), kept in memory and exported as screen-<seconds>-<index in the burst>.bgrx (16-byte header "SHOT", u32
// width, height, stride, then BGRX rows). Shots of one burst show a picture that alternates between frames; a static scene repeats. They are
// analysed by code only.
enum {DiagShots = 24, DiagBurst = 6, DiagBurstEvery = 10};
extern volatile uint64_t native_gop_virtual __attribute__((weak_import));
extern void native_legacy_direct_snapshot(void) __attribute__((weak_import));   // direct scanout: the surface on screen into the boot memory
extern uint32_t native_legacy_phase1_latch_snapshot(void *, uint32_t) __attribute__((weak_import));
extern uint32_t native_legacy_phase1_e1_snapshot(void *, uint32_t) __attribute__((weak_import));
enum { Phase1DisplayCapacity = 32 + 32768 * 48, Phase1E1Capacity = 32 + 8192 * 48 };
static void *phase1_display_data;
static uint32_t phase1_display_size;
static void *phase1_e1_data;
static uint32_t phase1_e1_size;
static const char phase1_e1_name[] __attribute__((section("__DATA_CONST,__const"))) = "kernel.phase1.e1.bin";
static const char phase1_e1_note[] __attribute__((section("__DATA_CONST,__const"))) = "phase1-e1-budget";

extern _Bool native_legacy_phase1_snapshot(uint64_t *, unsigned) __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_lag[8] __attribute__((weak_import));
extern volatile uint32_t native_legacy_scan_return[3] __attribute__((weak_import));
extern volatile uint64_t native_legacy_e1_stats[16] __attribute__((weak_import));
extern volatile uint64_t native_legacy_c2_stats[8] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern volatile uint32_t native_adreno_method_stats[22][4] __attribute__((weak_import));
extern volatile uint64_t native_adreno_submit_us[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_bo_memory[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_bo_contig[2] __attribute__((weak_import));
extern volatile uint32_t native_adreno_freed_outside __attribute__((weak_import));
extern volatile uint64_t native_adreno_obs3_stats[2][26] __attribute__((weak_import));
extern volatile uint32_t native_adreno_maint_scoped __attribute__((weak_import));
extern volatile uint32_t native_adreno_impw_seed_skip __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs_extra[5] __attribute__((weak_import));
extern volatile uint32_t native_gpu_llcc[16] __attribute__((weak_import));
extern volatile int32_t native_dpu9_stats[8] __attribute__((weak_import));
extern volatile uint32_t native_dpu9_refresh_diag[11] __attribute__((weak_import));
extern volatile uint32_t native_dpu9_color_diag[8] __attribute__((weak_import));
extern volatile uint32_t native_dpu9_pcc_diag[8] __attribute__((weak_import));
extern volatile int32_t native_dpu9_pcc_gamma __attribute__((weak_import));
extern volatile int32_t native_dpu9_pcc_mask __attribute__((weak_import));
extern int sheng_dpu9_set_pcc_gamma(int32_t enable) __attribute__((weak_import));
extern int sheng_dpu9_set_pcc_mask(int32_t mask) __attribute__((weak_import));
extern volatile int32_t native_backlight_request[6] __attribute__((weak_import));
extern volatile uint32_t native_backlight_req_total[4] __attribute__((weak_import));
extern volatile uint32_t native_backlight_suppressed[2] __attribute__((weak_import));
extern volatile uint32_t native_backlight_jump_log[8][6] __attribute__((weak_import));
extern char native_backlight_jump_name[8][20] __attribute__((weak_import));
extern volatile uint32_t native_backlight_jump_seq __attribute__((weak_import));
extern volatile uint32_t native_dpu9_ubwc_diag[10] __attribute__((weak_import));
extern volatile uint32_t native_dpu9_live_diag[16] __attribute__((weak_import));
extern uint32_t native_dpu9_layer_stats[2][5] __attribute__((weak_import));
extern uint32_t native_dpu9_video_stats[15] __attribute__((weak_import));
extern volatile int32_t native_dpu9_ubwc_mode __attribute__((weak_import));
extern unsigned sheng_thermal_row(unsigned index, char *row, unsigned size) __attribute__((weak_import));

// Live read-only display/GPU telemetry snapshot for SSH 120 Hz A/B benchmarking without rebooting into linux-log.
// Read with `sysctl -n kern.unixnu_disp_diag` and `sysctl -b kern.unixnu_p1disp01 > p1disp01.bin`.
static int unixnu_p1disp01 SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!&native_legacy_phase1_latch_snapshot) return ENOENT;
  void *buf = IOMallocAligned(Phase1DisplayCapacity, PAGE_SIZE);
  if (!buf) return ENOMEM;
  const uint32_t bytes = native_legacy_phase1_latch_snapshot(buf, Phase1DisplayCapacity);
  const int error = bytes ? SYSCTL_OUT(req, buf, bytes) : ENOENT;
  IOFreeAligned(buf, Phase1DisplayCapacity);
  return error;
}
static const char d_p1disp01[] BDE_DC = "Live snapshot of GopFramebuffer P1DISP01 latch ring (requires phase1-obs=1)";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_p1disp01, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_p1disp01, "S",
            d_p1disp01);

#define DD_PUT(...) do { \
  if (len + 420 < DispDiagCap) { \
    int n_ = snprintf(text + len, DispDiagCap - len, __VA_ARGS__); \
    if (n_ > 0 && len + (size_t)n_ < DispDiagCap) len += (size_t)n_; \
  } \
} while (0)

static int unixnu_disp_diag SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  enum { DispDiagCap = 8192 };
  char *text = IOMallocData(DispDiagCap);
  uint64_t *dobs = IOMallocData(40 * sizeof(uint64_t));
  if (!text || !dobs) {
    if (text) IOFreeData(text, DispDiagCap);
    if (dobs) IOFreeData(dobs, 40 * sizeof(uint64_t));
    return ENOMEM;
  }
  size_t len = 0;
  const uint64_t now_abs = mach_absolute_time();
  uint64_t now_ns = 0;
  absolutetime_to_nanoseconds(now_abs, &now_ns);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
  static const char f_time[] BL_DC_STR = "[disp clock] uptime_us=%llu mach_abs=%llu\n";
  DD_PUT(f_time, (unsigned long long)(now_ns / 1000), (unsigned long long)now_abs);
  if (&native_legacy_frame_lag) {
    static const char f_lag[] BL_DC_STR = "[mfb lag] -2=%u -1=%u 0=%u +1=%u +2=%u +3=%u 4+=%u unk=%u\n";
    const volatile uint32_t *l = native_legacy_frame_lag;
    DD_PUT(f_lag, l[0], l[1], l[2], l[3], l[4], l[5], l[6], l[7]);
  }
  if (&native_legacy_scan_return) {
    static const char f_scan[] BL_DC_STR = "[mfb scan] chk=%u hand=%u ovl=%u\n";
    const volatile uint32_t *s = native_legacy_scan_return;
    DD_PUT(f_scan, s[0], s[1], s[2]);
  }
  if (&native_legacy_e1_stats) {
    static const char f_e1[] BL_DC_STR =
      "[mfb e1] mode=%llu q=%llu r0=%llu r1=%llu z=%llu fb=%llu cont=%llu/%lluus/%lluus early=%llu sw=%lluus gw=%lluus irq=%u tfb=%u\n";
    const volatile uint64_t *e = native_legacy_e1_stats;
    DD_PUT(f_e1,
           (unsigned long long)e[0], (unsigned long long)e[1], (unsigned long long)e[2],
           (unsigned long long)e[3], (unsigned long long)e[4], (unsigned long long)e[5],
           (unsigned long long)e[6], (unsigned long long)e[7], (unsigned long long)e[8],
           (unsigned long long)e[9], (unsigned long long)e[10], (unsigned long long)e[11],
           (unsigned)e[12], (unsigned)e[13]);
  }
  if (&native_legacy_c2_stats) {
    static const char f_c2[] BL_DC_STR = "[mfb c2] sfi=%llu sm=%llu/%llx col=%llu/%llu dsi=%llu/%llu err=0x%x\n";
    const volatile uint64_t *c = native_legacy_c2_stats;
    DD_PUT(f_c2,
           (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2],
           (unsigned long long)c[3], (unsigned long long)c[4], (unsigned long long)c[5],
           (unsigned long long)c[7], (unsigned)c[6]);
  }
  if (&native_legacy_direct) {
    static const char f_dir[] BL_DC_STR =
      "[direct scanout] flips=%u mapped=%u mapfail=%u latch>50ms=%u max=%uus mean=%uus released=%u copied=%u to_boot=%u held=%u total=%uus longest=%uus waits>=250ms=%u waits>=8ms=%u\n";
    const volatile uint32_t *d = native_legacy_direct;
    DD_PUT(f_dir, d[0], d[1], d[2], d[3], d[4], d[0] ? d[5] / d[0] : 0, d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13]);
  }
  if (&native_legacy_swapstat) {
    static const char f_sw[] BL_DC_STR =
      "[swap stats] validated=%u kicks=%u in_flight=%u not_ready=%u no_head=%u latch=%u fence_waits=%u copy=%u blank=%u flips=%u latches=%u retires=%u slow=%u longest=%uus max_depth=%u\n";
    const volatile uint32_t *w = native_legacy_swapstat;
    DD_PUT(f_sw, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[15]);
  }
  if (&native_dpu9_stats && native_dpu9_stats[0] != 0) {
    static const char f_dpu9[] BL_DC_STR =
      "[dpu9] reg=%d pres=%d fast=%d full=%d lat=%d hbb=%d err=%d dcs=%d\n";
    const volatile int32_t *s = native_dpu9_stats;
    DD_PUT(f_dpu9, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]);
    if (&native_dpu9_refresh_diag) {
      static const char f_ref[] BL_DC_STR =
        "[dpu9 refresh] attempts=%u ok=%u fail=%u err=%u req=%u intf_vp=%u dsi_total=0x%x cur=%u frc=%u/%u/%u\n";
      const volatile uint32_t *r = native_dpu9_refresh_diag;
      DD_PUT(f_ref, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10]);
    }
    if (&native_dpu9_ubwc_diag) {
      static const char f_ubwc[] BL_DC_STR =
        "[dpu9 ubwc] mode=%d ready=%u dec=%x mdss144=%x ctrl2=%u pred=%u flips=%u uerr=%u last=%x reg=%u hbb=%u\n";
      const volatile uint32_t *u = native_dpu9_ubwc_diag;
      const int32_t m = &native_dpu9_ubwc_mode ? native_dpu9_ubwc_mode : 0;
      DD_PUT(f_ubwc, m, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9]);
    }
    if (&native_dpu9_live_diag) {
      static const char f_live[] BL_DC_STR =
        "[dpu9 hw] split=%u boot_lm=%x/%x boot_b3=%x/%x boot_v1x=%u boot_ctl=%x/%x ctl=%x/%x am=%x pm=%x b3=%x b4=%x v0fmt=%x v0op=%x\n";
      const volatile uint32_t *v = native_dpu9_live_diag;
      DD_PUT(f_live, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
    }
    if (&native_dpu9_video_stats) {
      static const char f_video[] BL_DC_STR =
        "[dpu9 video] armed=%u done=%u exit=%u skew=%u wait_left=%u wait_right=%u catchup=%u unavailable=%u reset=%u wait_both=%u periods=%u/%u/%u/%u superseded=%u\n";
      uint32_t v[15];
      for (unsigned i = 0; i < 15; ++i)
        v[i] = __atomic_load_n(&native_dpu9_video_stats[i], __ATOMIC_RELAXED);
      DD_PUT(f_video, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14]);
    }
    if (&native_dpu9_layer_stats) {
      static const char f_layers[] BL_DC_STR =
        "[dpu9 layers] n=0/1/2/3/4 present=%u/%u/%u/%u/%u latched=%u/%u/%u/%u/%u\n";
      uint32_t counts[2][5];
      for (unsigned row = 0; row < 2; ++row)
        for (unsigned n = 0; n < 5; ++n)
          counts[row][n] = __atomic_load_n(&native_dpu9_layer_stats[row][n], __ATOMIC_RELAXED);
      DD_PUT(f_layers, counts[0][0], counts[0][1], counts[0][2], counts[0][3], counts[0][4],
             counts[1][0], counts[1][1], counts[1][2], counts[1][3], counts[1][4]);
    }
    if (&native_dpu9_color_diag && &native_dpu9_pcc_diag) {
      static const char f_color[] BL_DC_STR =
        "[dpu9 color] set=%u swap=%u loc=%u fn=%u fl=%u apply=%u r10k=%u b10k=%u pcc=%x/%x/%x/%x/%x/%x/%x err=%u gamma=%d mask=%d\n";
      const volatile uint32_t *c = native_dpu9_color_diag;
      const volatile uint32_t *p = native_dpu9_pcc_diag;
      const int gamma = &native_dpu9_pcc_gamma ? __atomic_load_n(&native_dpu9_pcc_gamma, __ATOMIC_ACQUIRE) : 0;
      const int mask = &native_dpu9_pcc_mask ? __atomic_load_n(&native_dpu9_pcc_mask, __ATOMIC_ACQUIRE) : 0;
      DD_PUT(f_color, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
             p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], gamma, mask);
    }
  }
  if (&native_legacy_phase1_snapshot && native_legacy_phase1_snapshot(dobs, 40)) {
    static const char f_dobs[] BL_DC_STR = "[direct obs] %02x %016llx %016llx %016llx %016llx\n";
    for (unsigned i = 0; i < 40; i += 4) {
      DD_PUT(f_dobs, i,
             (unsigned long long)dobs[i], (unsigned long long)dobs[i + 1],
             (unsigned long long)dobs[i + 2], (unsigned long long)dobs[i + 3]);
    }
  }
  if (&native_adreno_method_stats) {
    static const char f_mh[] BL_DC_STR = "[adreno methods]";
    static const char f_mi[] BL_DC_STR = " %u:%u/%u/%u";
    static const char f_nl[] BL_DC_STR = "\n";
    DD_PUT(f_mh);
    for (unsigned m = 0; m < 22; ++m) {
      DD_PUT(f_mi, m, native_adreno_method_stats[m][0], native_adreno_method_stats[m][1], native_adreno_method_stats[m][3]);
    }
    DD_PUT(f_nl);
  }
  if (&native_adreno_submit_us) {
    static const char f_su[] BL_DC_STR =
      "[submit us] n=%llu validate=%llu audit=%llu publish=%llu log=%llu ring=%llu total=%llu\n";
    const volatile uint64_t *u = native_adreno_submit_us;
    DD_PUT(f_su, (unsigned long long)u[0], (unsigned long long)u[1], (unsigned long long)u[2],
           (unsigned long long)u[3], (unsigned long long)u[4], (unsigned long long)u[5], (unsigned long long)u[6]);
  }
  if (&native_adreno_bo_memory) {
    static const char f_bo[] BL_DC_STR =
      "[bo memory] system=%u spans=%u refused=%u last=%x live_mib=%u peak_mib=%u kernel=%u import_spans=%u contig=%u contig_refused=%u freed_outside=%u\n";
    DD_PUT(f_bo,
           native_adreno_bo_memory[0], native_adreno_bo_memory[1], native_adreno_bo_memory[2], native_adreno_bo_memory[3],
           native_adreno_bo_memory[4], native_adreno_bo_memory[5], native_adreno_bo_memory[6], native_adreno_bo_memory[7],
           &native_adreno_bo_contig ? native_adreno_bo_contig[0] : 0, &native_adreno_bo_contig ? native_adreno_bo_contig[1] : 0,
           &native_adreno_freed_outside ? native_adreno_freed_outside : 0);
  }
  if (&native_adreno_obs3_stats) {
    static const char f_o3[] BL_DC_STR =
      "[obs3 %s] sub=%llu/%llu/%llu inc=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
      "skib=%llu/%llu/%llu/%llu ckib=%llu/%llu am=%llu ma=%llu mc=%llu pid=%llu skip=%llu/%llu scoped=%u sskip=%llu/%llu smode=%u\n";
    static const char o3_tag[2][4] BL_DC_STR = {"all", "ws"};
    const unsigned scoped = (&native_adreno_maint_scoped && native_adreno_maint_scoped != ~0u) ? native_adreno_maint_scoped : 0u;
    const unsigned smode = (&native_adreno_impw_seed_skip && native_adreno_impw_seed_skip != ~0u) ? native_adreno_impw_seed_skip : 0u;
    for (unsigned slot = 0; slot < 2; ++slot) {
      const volatile uint64_t *o = native_adreno_obs3_stats[slot];
      if (!o[0]) continue;
      DD_PUT(f_o3, o3_tag[slot],
             (unsigned long long)o[0], (unsigned long long)o[1], (unsigned long long)o[2],
             (unsigned long long)o[3], (unsigned long long)o[4], (unsigned long long)o[5],
             (unsigned long long)o[6], (unsigned long long)o[7], (unsigned long long)o[8],
             (unsigned long long)o[9], (unsigned long long)o[10], (unsigned long long)o[11],
             (unsigned long long)o[12], (unsigned long long)o[13], (unsigned long long)o[14],
             (unsigned long long)o[15], (unsigned long long)o[16], (unsigned long long)o[17],
             (unsigned long long)o[18], (unsigned long long)o[19], (unsigned long long)o[20],
             (unsigned long long)o[21], (unsigned long long)o[22], (unsigned long long)o[23], scoped,
             (unsigned long long)o[24], (unsigned long long)o[25], smode);
    }
  }
  if (&native_gpu_dcvs && native_gpu_dcvs[0]) {
    static const char f_dcvs[] BL_DC_STR =
      "[gpu dcvs] level=%u changes=%u failed=%u busy=%u%% touch=%u wake=%u disp_hint=%u disp_wake=%u disp_boost=%u therm_cap=%u cool=%u\n";
    const volatile uint32_t *ex = &native_gpu_dcvs_extra ? native_gpu_dcvs_extra : NULL;
    DD_PUT(f_dcvs, native_gpu_dcvs[1], native_gpu_dcvs[2], native_gpu_dcvs[3], native_gpu_dcvs[4],
           native_gpu_dcvs[13], native_gpu_dcvs[14],
           ex ? ex[0] : 0u, ex ? ex[1] : 0u, ex ? ex[2] : 0u, ex ? ex[3] : 0u, ex ? ex[4] : 0u);
  }
  if (&native_gpu_llcc) {
    static const char f_llcc[] BL_DC_STR =
      "[gpu llcc] en=%u gpu=%u htw=%u rep=%u ver=0x%x banks=%u r0=0x%x r1=0x%x st=%x>%x/%x>%x fail=%u:0x%x:0x%x\n";
    const volatile uint32_t *lc = native_gpu_llcc;
    DD_PUT(f_llcc, lc[0], lc[1], lc[2], lc[3], lc[4], lc[5], lc[10], lc[11],
           lc[6], lc[7], lc[8], lc[9], lc[12], lc[13], lc[14]);
  }
  if (&sheng_thermal_row) {
    char trow[256];
    static const char f_row[] BL_DC_STR = "%s\n";
    for (unsigned ti = 0; ti < 2; ++ti) {
      if (sheng_thermal_row(ti, trow, sizeof trow)) DD_PUT(f_row, trow);
    }
  }
  if (&native_backlight_req_total) {
    static const char f_blreq[] BL_DC_STR =
      "[backlight req] total=%u nits=%u brightness=%u both=%u jumps=%u last_goal=%d fade=%d\n";
    const volatile uint32_t *rt = native_backlight_req_total;
    const volatile int32_t *rq = &native_backlight_request ? native_backlight_request : NULL;
    DD_PUT(f_blreq, rt[0], rt[1], rt[2], rt[3],
           &native_backlight_jump_seq ? (unsigned)native_backlight_jump_seq : 0u,
           rq ? rq[0] : -1, rq ? rq[1] : -1);
    if (&native_backlight_suppressed) {
      static const char f_blsup[] BL_DC_STR = "[backlight suppressed] count=%u raw=0x%x\n";
      DD_PUT(f_blsup, native_backlight_suppressed[0], native_backlight_suppressed[1]);
    }
    if (&native_backlight_jump_log && &native_backlight_jump_name && &native_backlight_jump_seq) {
      static const char f_bljump[] BL_DC_STR =
        "[backlight jump] seq=%u mask=0x%x raw=0x%x goal=%u old=%u pid=%u name=%.19s\n";
      const uint32_t total = native_backlight_jump_seq;
      const uint32_t n = total < 8u ? total : 8u;
      for (unsigned j = 0; j < n; ++j) {
        const uint32_t slot = (total - n + j) & 7u;
        const volatile uint32_t *r = native_backlight_jump_log[slot];
        DD_PUT(f_bljump, r[5], r[0], r[1], r[2], r[3], r[4], (const char *)native_backlight_jump_name[slot]);
      }
    }
  }
#pragma clang diagnostic pop
  text[len] = 0;
  const int error = SYSCTL_OUT(req, text, len);
  IOFreeData(dobs, 40 * sizeof(uint64_t));
  IOFreeData(text, DispDiagCap);
  return error;
}
#undef DD_PUT
static const char d_disp_diag[] BDE_DC = "Live GopFramebuffer and Adreno740 telemetry snapshot";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_disp_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, unixnu_disp_diag, "A",
            d_disp_diag);

static int unixnu_dpu9_pcc_gamma SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!&native_dpu9_pcc_gamma) return ENOTSUP;
  int value = (int)__atomic_load_n(&native_dpu9_pcc_gamma, __ATOMIC_ACQUIRE);
  const int error = sysctl_handle_int(oidp, &value, 0, req);
  if (error || !req->newptr) return error;
  const int auth = unixnu_require_root(req);
  if (auth) return auth;
  if (value < 0 || value > 1) return EINVAL;
  if (!&sheng_dpu9_set_pcc_gamma) return ENOTSUP;
  return sheng_dpu9_set_pcc_gamma((int32_t)value) == 0 ? 0 : EINVAL;
}
static const char d_dpu9_pcc_gamma[] BDE_DC =
  "DPU9 DSPP PCC gamma adaptation (1=linear->sRGB LUT, 0=raw linear)";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_dpu9_pcc_gamma, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
            unixnu_dpu9_pcc_gamma, "I", d_dpu9_pcc_gamma);

static int unixnu_dpu9_pcc_mask SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
  if (!&native_dpu9_pcc_mask) return ENOTSUP;
  int value = (int)__atomic_load_n(&native_dpu9_pcc_mask, __ATOMIC_ACQUIRE);
  const int error = sysctl_handle_int(oidp, &value, 0, req);
  if (error || !req->newptr) return error;
  const int auth = unixnu_require_root(req);
  if (auth) return auth;
  if (value < 0 || value > 3) return EINVAL;
  if (!&sheng_dpu9_set_pcc_mask) return ENOTSUP;
  return sheng_dpu9_set_pcc_mask((int32_t)value) == 0 ? 0 : EINVAL;
}
static const char d_dpu9_pcc_mask[] BDE_DC =
  "DPU9 DSPP PCC address mask (bit0=DSPP0@0x54000, bit1=DSPP1)";
SYSCTL_PROC(_kern, OID_AUTO, unixnu_dpu9_pcc_mask, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
            unixnu_dpu9_pcc_mask, "I", d_dpu9_pcc_mask);
static uint8_t *shot_data[DiagShots];
static uint32_t shot_time[DiagShots], shot_index[DiagShots], shot_w, shot_h, shot_taken, shot_first, shot_first_read, shots_kept;
static void shot_tick(unsigned now) {
  if (!shot_first_read) {shot_first_read = 1; if (!PE_parse_boot_argn("shots", &shot_first, sizeof shot_first)) shot_first = 0;}
  if (!shot_first || shot_taken >= DiagShots || now < shot_first + (shot_taken / DiagBurst) * DiagBurstEvery) return;
  for (unsigned k = 0; k < DiagBurst && shot_taken < DiagShots; ++k) {
    if (k) IOSleep(50);
    PE_Video video = {};
    if (!(&native_gop_virtual && native_gop_virtual && !PE_current_console(&video) && video.v_depth == 32 && video.v_width >= 4 &&
          video.v_height >= 4 && video.v_width <= 16384 && video.v_height <= 16384 && video.v_rowBytes >= video.v_width * 4)) {
      ++shot_taken;
      continue;
    }
    const uint32_t w = (uint32_t)video.v_width / 4, h = (uint32_t)video.v_height / 4;
    const unsigned n = shot_taken++;
    shot_data[n] = IOMallocAligned((size_t)w * h * 4, PAGE_SIZE);
    if (!shot_data[n]) continue;
    if (&native_legacy_direct_snapshot) native_legacy_direct_snapshot();
    for (uint32_t y = 0; y < h; ++y) {
      uint32_t *out = (uint32_t *)(shot_data[n] + (size_t)y * w * 4);
      const uint32_t *in = (const uint32_t *)(uintptr_t)(native_gop_virtual + (uint64_t)y * 4 * video.v_rowBytes);
      for (uint32_t x = 0; x < w; ++x) out[x] = in[x * 4];
    }
    shot_w = w; shot_h = h; shot_time[n] = now; shot_index[n] = k;
  }
}

// Called once per diagnostic log round; starts the latency collectors and takes the scene screenshots.
void boot_diag_shot_tick(unsigned now) {latency_tick();shot_tick(now);}

#define RT(...) do {if (rings_len + 160 < DiagRings) {int n_ = snprintf(rings_text + rings_len, DiagRings - rings_len, __VA_ARGS__); if (n_ > 0) rings_len += (size_t)n_;}} while (0)
// One text file with every kernel ring of the batch: lines are "<tag> fields", 64-bit microseconds on the uptime clock the render
// server's traces use (CLOCK_UPTIME_RAW), so rows join by time.
static void rings_build(void) {
  if (!rings_text) rings_text = IOMallocAligned(DiagRings, PAGE_SIZE);
  rings_len = 0;
  if (!rings_text) return;
  const char *args = PE_boot_args();
  const size_t alen = args ? strlen(args) : 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
  static const char f_args[] BL_DC_STR = "# boot-args seen by the kernel: length %lu first32 [%.32s] last32 [%s]\n";
  RT(f_args, (unsigned long)alen, args ? args : "", alen > 32 ? args + alen - 32 : (args ? args : ""));
  static const char f_auto[] BL_DC_STR = "# autoreset: %s\n";
  RT(f_auto, boot_log_autoreset_text);
  if (&native_legacy_prepare_report) {
    char status[256];
    native_legacy_prepare_report(status, sizeof status);
    static const char f_disp[] BL_DC_STR = "# display: %s; vsync ring allocated=%u recorded=%u\n";
    RT(f_disp, status,
       (unsigned)(&native_legacy_vsync_ring && native_legacy_vsync_ring != NULL),
       &native_legacy_vsync_count ? native_legacy_vsync_count : 0);
  }
  if (&native_legacy_ring_count && &native_legacy_ring_cap && native_legacy_ring_cap) {
    const uint32_t n = native_legacy_ring_count;
    static const char f_swap[] BL_DC_STR = "# swap ring: S <us> <event 1 validated 2 fence wait 3 fence passed 4 flip 5 latch 6 retire 7 copy offer 8 blank> <slot or -1> <validated depth> <fences out> <tag> (total %u)\n";
    RT(f_swap, n);
    const uint32_t cap = native_legacy_ring_cap;
    for (uint32_t i = n > cap ? n - cap : 0; i < n; ++i) {
      const uint64_t t = native_legacy_ring[i & (cap - 1)][0], v = native_legacy_ring[i & (cap - 1)][1];
      RT("S %llu %u %d %u %u %x\n", t, (unsigned)(v >> 56), (int)((v >> 48) & 0xff) - 1, (unsigned)((v >> 40) & 0xff), (unsigned)((v >> 24) & 0xff), (unsigned)(v & 0xffffff));
    }
    if (&native_legacy_snap_count && native_legacy_snap_count) {
      static const char f_snap[] BL_DC_STR = "# swap snapshot: the 64 events before the first validation to flip over 100 ms\n";
      RT(f_snap);
      for (unsigned i = 0; i < 64; ++i) {
        const uint64_t t = native_legacy_snap[i][0], v = native_legacy_snap[i][1];
        RT("N %llu %u %d %u %u %x\n", t, (unsigned)(v >> 56), (int)((v >> 48) & 0xff) - 1, (unsigned)((v >> 40) & 0xff), (unsigned)((v >> 24) & 0xff), (unsigned)(v & 0xffffff));
      }
    }
    static const char f_stat[] BL_DC_STR = "# swap stats: validated %u kicks %u refused(transferred %u not ready %u no head %u latch in flight %u) fence waits %u copy %u blank %u flips %u latches %u retires %u slow(>100ms) %u longest %uus total %uus max depth %u\n";
    RT(f_stat,
       native_legacy_swapstat[0], native_legacy_swapstat[1], native_legacy_swapstat[2], native_legacy_swapstat[3], native_legacy_swapstat[4], native_legacy_swapstat[5],
       native_legacy_swapstat[6], native_legacy_swapstat[7], native_legacy_swapstat[8], native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[11],
       native_legacy_swapstat[12], native_legacy_swapstat[13], native_legacy_swapstat[14], native_legacy_swapstat[15]);
  }
  if (&native_adreno_tl_count && &native_adreno_tl_cap && native_adreno_tl_cap) {
    const uint32_t n = native_adreno_tl_count;
    static const char f_gput[] BL_DC_STR = "# gpu timeline: T <fence> <buffers> <submit us> <cp start ticks> <cp end ticks> (19.2 MHz) <level at submit> <ring status 1 attached 2 stamps 4 page 8 acquired 16 read> <pid> <seen retired us> <ring> <priority+1> <gpu role> <ring the CP ran> <switch in flight> <restarts that replayed it> <replay us> (total %u; raw words, zero when the CP wrote nothing)\n";
    RT(f_gput, n);
    const uint32_t cap = native_adreno_tl_cap;
    for (uint32_t i = n > cap ? n - cap : 0; i < n; ++i) {
      const volatile uint64_t *r = native_adreno_tl[i & (cap - 1)];
      RT("T %u %u %llu %llu %llu %u %u %d %llu %u %u %u %u %u %u %llu\n", (unsigned)(r[0] & 0xffffffffu), (unsigned)((r[0] >> 32) & 0x03ffffffu), r[1], r[2], r[3], (unsigned)(r[4] & 0xffffffffu),
         (unsigned)(r[0] >> 58), (int)(r[4] >> 32), r[5], (unsigned)(r[6] & 15), (unsigned)((r[6] >> 4) & 15), (unsigned)((r[6] >> 8) & 255),
         (unsigned)((r[6] >> 16) & 15), (unsigned)((r[6] >> 20) & 15), (unsigned)((r[6] >> 24) & 255), r[7]);
    }
  }
  if (&boot_client_target_count && boot_client_target_count) {
    static const char f_clnt[] BL_DC_STR = "# client sampler targets: C <pid> <shared cache slide hex> <main image address hex> <name> <first seen us> (samples %u, kernel.client.bin)\n";
    RT(f_clnt, client_kept);
    for (unsigned i = 0; i < boot_client_target_count && i < 32; ++i) {
      uint64_t seen = 0;
      absolutetime_to_nanoseconds(boot_client_targets[i].seen, &seen);
      RT("C %d %x %llx %s %llu\n", boot_client_targets[i].pid, boot_client_targets[i].slide, boot_client_targets[i].image, boot_client_targets[i].name, seen / 1000);
    }
  }
  {
    // Names of every pid in the allocation and CPU time rings: N <pid> <name>.
    int seen[512]; unsigned seen_n = 0;   // every process that ran: the CPU time ring names them all
    #define NOTE_PID(p_) do {const int p__ = (p_); unsigned k_ = 0; while (k_ < seen_n && seen[k_] != p__) ++k_; \
      if (k_ == seen_n && seen_n < 512 && p__ > 0) {seen[seen_n++] = p__; char nm_[32] = {0}; proc_name(p__, nm_, sizeof nm_); \
        if (!nm_[0] && &boot_ptime_name && boot_ptime_name(p__)) strlcpy(nm_, boot_ptime_name(p__), sizeof nm_); RT("N %d %s\n", p__, nm_);}} while (0)
    static const char f_pidn[] BL_DC_STR = "# pid names (allocation and CPU time rings): N <pid> <name>; kernel reference boot_diag_shot_tick=%llx (unslides unnest frames)\n";
    RT(f_pidn,
       (unsigned long long)(uintptr_t)&boot_diag_shot_tick);
    if (boalloc_kept) {const uint32_t kept = boalloc_kept > BoAllocRing ? BoAllocRing : boalloc_kept; for (uint32_t i = 0; i < kept; ++i) NOTE_PID(boalloc_ring[(boalloc_kept - kept + i) & (BoAllocRing - 1)].pid);}
    if (ptime_kept) {const uint32_t kept = ptime_kept > PtimeRing ? PtimeRing : ptime_kept; for (uint32_t i = 0; i < kept; ++i) NOTE_PID(boot_ptime_ring[(ptime_kept - kept + i) & (PtimeRing - 1)].pid);}
    #undef NOTE_PID
  }
  if (&native_gop_wait_ring_count) {
    const uint32_t n = native_gop_wait_ring_count;
    static const char f_wait[] BL_DC_STR = "# scanout waits that ended without a swap after 100 ms or more (the object waited on is the presenter's swap slot): W <us> <waited ms> <reason 0 deadline 1 interrupted 2 other> <pid> <swap offered> <delivered> <online> <requested ms> (total %u; reasons: deadline %u interrupted %u other %u woken with a swap %u)\n";
    RT(f_wait,
       n, native_gop_wait_reasons[0], native_gop_wait_reasons[1], native_gop_wait_reasons[2], native_gop_wait_reasons[3]);
#pragma clang diagnostic pop
    for (uint32_t i = n > 64 ? n - 64 : 0; i < n; ++i) {
      const volatile uint64_t *r = native_gop_wait_ring[i & 63];
      RT("W %llu %llu %u %u %u %u %u %u\n", r[0], (r[1] & 0xffffffffffffffull) / 1000000, (unsigned)(r[1] >> 56), (unsigned)(r[2] & 0xffffffffu), (unsigned)((r[2] >> 32) & 1),
         (unsigned)((r[2] >> 33) & 1), (unsigned)((r[2] >> 34) & 1), (unsigned)(r[2] >> 40));
    }
  }
}

// Lifecycle state shared by boot_diag_scan() and boot_diag_stream() so scan never races free/stream
// and a second stream after staging release cannot emit a shorter length than boot_diag_scan() returned:
// 0=idle, 1=scanning, 2=ready, 3=streaming.
static volatile int diag_state = 0;

static uint64_t boot_diag_scan_locked(uint64_t budget) {
  // The scan's only zero return is a failed allocation ([diag] status=-8 in i84edf75a1 and, with the table from page memory,
  // in id02fe1633): both come from page allocations, as the export's staging does (IOMallocAligned, 256 KiB, which works), and
  // boot_diag_alloc names the one that failed.
  if (!diag_files) diag_files = IOMallocAligned(sizeof(struct diag_file) * DiagMaxFiles, PAGE_SIZE);
  if (!diag_note) diag_note = IOMallocAligned(DiagNote, PAGE_SIZE);
  boot_diag_alloc = (diag_files ? 0 : 1) | (diag_note ? 0 : 2);
  if (!diag_files || !diag_note) return 0;
  diag_count = diag_skipped_count = 0; diag_note_used = 0; diag_note[0] = 0;
  const char *note_name = "diag-skipped.txt";
  uint64_t used = 8 + 4 + 1 + 4 + 24 + strlen(note_name) + DiagNote;   // head with root "/", the note file at its full size
  cache_keep=boot_cache_input_ready();
  if(cache_keep) {
    used+=24+strlen("launchd-parser-input.plist")+cache_keep;
    if(used>budget){cache_keep=0;return 0;}
    vfs_context_t ctx=vfs_context_kernel();
    for(unsigned i=0;i<sizeof cache_paths/sizeof cache_paths[0];++i)add(cache_paths[i],0,ctx);
    boot_diag_files=0;
    for(uint32_t i=0;i<diag_count;++i) {
      struct diag_file *f=&diag_files[i];uint64_t cost=24+strlen(f->path+1)+f->size;
      if(f->size>4*1024*1024 || cost>budget-used){note("cache-budget",f->path,(int)f->size);continue;}
      f->keep=1;used+=cost;++boot_diag_files;
    }
    return used;
  }
  phase1_display_size = 0;
  phase1_e1_size = 0;
  unsigned phase1=0, diag=0, trace=0;
  PE_parse_boot_argn("phase1-obs",&phase1,sizeof phase1);
  PE_parse_boot_argn("diag",&diag,sizeof diag);
  PE_parse_boot_argn("gpu-trace",&trace,sizeof trace);
  if (phase1==1 && &native_legacy_phase1_latch_snapshot) {
    if (!phase1_display_data) phase1_display_data = IOMallocAligned(Phase1DisplayCapacity, PAGE_SIZE);
    if (phase1_display_data) {
      uint32_t n = native_legacy_phase1_latch_snapshot(phase1_display_data, Phase1DisplayCapacity);
      if (n && used + 24 + strlen("kernel.phase1.display.bin") + n <= budget) {
        phase1_display_size = n;
        used += 24 + strlen("kernel.phase1.display.bin") + n;
      } else if (n) {
        note("phase1-display-budget", "kernel.phase1.display.bin", (int)n);
      }
    }
  }
  if (phase1==1 && &native_legacy_phase1_e1_snapshot) {
    if (!phase1_e1_data) phase1_e1_data = IOMallocAligned(Phase1E1Capacity, PAGE_SIZE);
    if (phase1_e1_data) {
      uint32_t n = native_legacy_phase1_e1_snapshot(phase1_e1_data, Phase1E1Capacity);
      if (n && used + 24 + strlen(phase1_e1_name) + n <= budget) {
        phase1_e1_size = n;
        used += 24 + strlen(phase1_e1_name) + n;
      } else if (n) {
        note(phase1_e1_note, phase1_e1_name, (int)n);
      }
    }
  }
  if (phase1==1 && diag!=1 && trace!=1) {
    vfs_context_t ctx=vfs_context_kernel();
    for (unsigned i=0;i<sizeof bl_phase1_paths/sizeof bl_phase1_paths[0];++i)
      add(bl_phase1_paths[i],sizeof diag_roots/sizeof diag_roots[0],ctx);
    boot_diag_files=0;
    for (uint32_t i=0;i<diag_count;++i) {
      struct diag_file *f=&diag_files[i];
      uint64_t cost=24+strlen(f->path+1)+f->size;
      if (used + cost > budget) continue;
      f->keep=1; used+=cost; ++boot_diag_files;
    }
    return (boot_diag_files || phase1_display_size || phase1_e1_size) ? used : 0;
  }
  latency_size=0;
  if(!latency_data)latency_data=IOMallocAligned(LatencyCapacity,PAGE_SIZE);
  if(latency_data) {
    uint32_t n=boot_latency_snapshot(latency_data,LatencyCapacity);
    if(n && used+24+strlen("kernel.latency.bin")+n<=budget){latency_size=n;used+=24+strlen("kernel.latency.bin")+n;}
    else if(n)note("latency-budget","kernel.latency.bin",(int)n);
  }
  // Freeze the GPU data before scanning other files, and reserve its export budget first.
  for(unsigned i=0;i<1;++i) {
    gpu_trace_size[i]=0;
    if(!&native_gpu_trace_snapshot)continue;
    if(!gpu_trace_data[i])gpu_trace_data[i]=IOMallocAligned(gpu_trace_capacity[i],PAGE_SIZE);
    if(!gpu_trace_data[i]){note("gpu-allocate",gpu_trace_name[i],-1);continue;}
    uint32_t n=native_gpu_trace_snapshot(gpu_trace_data[i],gpu_trace_capacity[i]);
    if(n && used+24+strlen(gpu_trace_name[i])+n<=budget){gpu_trace_size[i]=n;used+=24+strlen(gpu_trace_name[i])+n;}
    else if(n)note("gpu-budget",gpu_trace_name[i],(int)n);
  }
  // The scene screenshots, which a run asks for by shots, come before the files: they are what such a run is for.
  shots_kept = 0;
  for (unsigned i = 0; i < DiagShots; ++i) {
    if (!shot_data[i]) continue;
    const uint64_t cost = 24 + strlen("screen-000-0.bgrx") + 16 + (uint64_t)shot_w * shot_h * 4;
    if (used + cost <= budget) {++shots_kept; used += cost;} else shot_time[i] = 0xffffffffu;
  }
  path_total = 0;
  path_trace = sheng_touch_trace_freeze ? sheng_touch_trace_freeze(&path_total) : NULL;
  path_kept = path_total > TouchTraceCapacity ? TouchTraceCapacity : path_total;
  if (path_trace) {
    const uint64_t cost = 24 + strlen("kernel.touchpath.bin") + 16 + (uint64_t)path_kept * sizeof(*path_trace);
    if (used + cost <= budget) used += cost;
    else {note("touch-budget", "kernel.touchpath.bin", (int)path_kept); path_trace = NULL;}
  }
  rings_keep=0;
  // Files are scanned before optional exports. Frame records have first claim
  // on the budget, so fast IPC and scene data cannot displace the causal trace.
  vfs_context_t ctx = vfs_context_kernel();
  // dasd aborts on a nil path for this bundle resource: whether the kernel sees it (diag-skipped.txt "resource <path> <errno>").
  {
    static const char dasd_model[]="/usr/libexec/freezer_app_ranking_model.mlmodelc";
    vnode_t model=NULLVP;const int error=vnode_lookup(dasd_model,0,&model,ctx);
    if(!error)vnode_put(model);
    note("resource",dasd_model,error);
  }
  for(unsigned i=0;i<sizeof diag_roots/sizeof diag_roots[0];++i)scan(diag_roots[i],0,i,ctx);
  if (phase1==1)
    for (unsigned i=0;i<sizeof bl_phase1_paths/sizeof bl_phase1_paths[0];++i)
      add(bl_phase1_paths[i],sizeof diag_roots/sizeof diag_roots[0],ctx);
  qsort(diag_files,diag_count,sizeof diag_files[0],worth);
  unsigned crash_count[BlCrashProcessCount]={0};uint64_t crash_bytes=0;uint32_t files_kept=0;
  for(uint32_t i=0;i<diag_count;++i) {
    struct diag_file *f=&diag_files[i];int process=bl_crash_process(f->path);
    uint64_t cost=24+strlen(f->path)-1+f->size;
    if(process>=0 && (crash_count[process]>=2 || f->size>4*1024*1024 || crash_bytes+f->size>8*1024*1024))continue;
    if(used+cost>budget){note("skipped",f->path,(int)(f->size>>10));++diag_skipped_count;continue;}
    f->keep=1;used+=cost;++files_kept;
    if(process>=0){++crash_count[process];crash_bytes+=f->size;}
  }
  boot_diag_files=files_kept;
  client_kept = (&boot_client_count && &boot_client_ring && boot_client_ring) ? boot_client_count : 0;
  cpu_kept = (&boot_cpu_count && &boot_cpu_ring && boot_cpu_ring) ? boot_cpu_count : 0;
  ptime_kept = (&boot_ptime_count && &boot_ptime_ring && boot_ptime_ring) ? boot_ptime_count : 0;
  boalloc_kept = boalloc_ring ? boalloc_count : 0;
  rings_build();
  if (rings_text && rings_len) {
    const uint64_t cost = 24 + strlen("kernel.rings.txt") + rings_len;
    if (used + cost <= budget) {rings_keep = 1; used += cost;}
  }
  client_keep = 0;
  touch_keep = 0;
  ptime_keep = 0;
  if (ptime_kept) {
    const uint32_t kept = ptime_kept > PtimeRing ? PtimeRing : ptime_kept;
    const uint64_t cost = 24 + strlen("kernel.ptime.bin") + 16 + (uint64_t)kept * sizeof(struct cs_ptime);
    if (used + cost <= budget) {ptime_keep = 1; used += cost;}
  }
  cpu_keep = 0;
  if (cpu_kept) {
    const uint32_t kept = cpu_kept > CpuRing ? CpuRing : cpu_kept;
    const uint64_t cost = 24 + strlen("kernel.cpus.bin") + 16 + (uint64_t)kept * sizeof(struct cs_cpu);
    if (used + cost <= budget) {cpu_keep = 1; used += cost;}
  }
  boalloc_keep = 0;
  if (boalloc_kept) {
    const uint32_t kept = boalloc_kept > BoAllocRing ? BoAllocRing : boalloc_kept;
    const uint64_t cost = 24 + strlen("kernel.boalloc.bin") + 16 + (uint64_t)kept * sizeof(struct boalloc_rec);
    if (used + cost <= budget) {boalloc_keep = 1; used += cost;}
  }
  vsync_keep = cpufreq_keep = 0;
  vsync_kept = (&native_legacy_vsync_count && &native_legacy_vsync_ring && native_legacy_vsync_ring) ? native_legacy_vsync_count : 0;
  if (&native_legacy_vsync_ring && native_legacy_vsync_ring) {
    const uint32_t kept = vsync_kept > VsyncRing ? VsyncRing : vsync_kept;
    const uint64_t cost = 24 + strlen("kernel.vsync.bin") + 16 + (uint64_t)kept * 8;
    if (used + cost <= budget) {vsync_keep = 1; used += cost;}
  }
  cpufreq_kept = (&native_cpufreq_count && &native_cpufreq_ring && native_cpufreq_ring) ? native_cpufreq_count : 0;
  if (cpufreq_kept) {
    const uint32_t kept = cpufreq_kept > CpuFreqRing ? CpuFreqRing : cpufreq_kept;
    const uint64_t cost = 24 + strlen("kernel.cpufreq.bin") + 16 + (uint64_t)kept * sizeof(struct cpufreq_rec);
    if (used + cost <= budget) {cpufreq_keep = 1; used += cost;}
  }
  touch_kept = (&native_touch_report_count && &native_touch_report_ring && native_touch_report_ring) ? native_touch_report_count : 0;
  if (touch_kept) {
    const uint32_t kept = touch_kept > TouchRing ? TouchRing : touch_kept;
    const uint64_t cost = 24 + strlen("kernel.touch.bin") + 16 + (uint64_t)kept * 8;
    if (used + cost <= budget) {touch_keep = 1; used += cost;}
  }
  if (client_kept) {
    const uint32_t kept = client_kept > ClientRing ? ClientRing : client_kept;
    const uint64_t cost = 24 + strlen("kernel.client.bin") + 16 + (uint64_t)kept * sizeof(struct cs_rec);
    if (used + cost <= budget) {client_keep = 1; used += cost;}
  }
  boot_diag_skipped = diag_skipped_count;
  return used;
}

// The stream's length (without the 16-byte blob header) for at most budget bytes, after scanning the roots; 0 when nothing could be read.
uint64_t boot_diag_scan(uint64_t budget) {
  int expected = 0;
  if (!__atomic_compare_exchange_n(&diag_state, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    expected = 2;
    if (!__atomic_compare_exchange_n(&diag_state, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      return 0;
    }
  }
  uint64_t used = boot_diag_scan_locked(budget);
  __atomic_store_n(&diag_state, used ? 2 : 0, __ATOMIC_RELEASE);
  return used;
}

typedef int (*boot_diag_emit_t)(const void *, uint32_t, void *);
static int put_head(boot_diag_emit_t emit, void *arg, const char *path, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t size) {
  uint8_t head[24];
  const uint32_t plen = (uint32_t)strlen(path), fields[4] = {plen, mode, uid, gid};
  memcpy(head, fields, 16); memcpy(head + 16, &size, 8);
  return emit(head, sizeof head, arg) || emit(path, plen, arg);
}

// Emits the stream the last scan measured; each file goes out at its scanned size (zero-filled when it shrank or could not be read, cut
// when it grew), so the length always equals boot_diag_scan's. Returns the first nonzero emit result.
int boot_diag_stream(boot_diag_emit_t emit, void *arg) {
  int expected = 2;
  if (!__atomic_compare_exchange_n(&diag_state, &expected, 3, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return -1;
  uint8_t *chunk = IOMallocAligned(DiagChunk, PAGE_SIZE);
  if (!chunk) {__atomic_store_n(&diag_state, 2, __ATOMIC_RELEASE); return -1;}
  vfs_context_t ctx = vfs_context_kernel();
  int rc = emit("M2VCACH1", 8, arg);
  const uint32_t root_len = 1, count = boot_diag_files + 1 + rings_keep + client_keep + touch_keep + !!path_trace + vsync_keep + cpufreq_keep + cpu_keep + boalloc_keep + ptime_keep + !!gpu_trace_size[0] + !!latency_size + !!phase1_display_size + !!phase1_e1_size + shots_kept + !!cache_keep;
  if (!rc) rc = emit(&root_len, 4, arg);
  if (!rc) rc = emit("/", 1, arg);
  if (!rc) rc = emit(&count, 4, arg);
  if(!rc && cache_keep) {
    rc=put_head(emit,arg,"launchd-parser-input.plist",0100644,0,0,cache_keep);
    for(uint32_t at=0;at<cache_keep && !rc;) {
      uint32_t n=cache_keep-at;if(n>65536)n=65536;
      rc=emit((const char *)cache_input+at,n,arg);at+=n;
    }
  }
  for(unsigned i=0;i<1 && !rc;++i)if(gpu_trace_size[i]) {
    rc=put_head(emit,arg,gpu_trace_name[i],0100644,0,0,gpu_trace_size[i]);
    for(uint32_t at=0;at<gpu_trace_size[i] && !rc;) {
      uint32_t n=gpu_trace_size[i]-at;if(n>65536)n=65536;
      rc=emit((const char *)gpu_trace_data[i]+at,n,arg);at+=n;
    }
  }
  if(!rc && latency_size) {
    rc=put_head(emit,arg,"kernel.latency.bin",0100644,0,0,latency_size);
    for(uint32_t at=0;at<latency_size && !rc;) {
      uint32_t n=latency_size-at;if(n>65536)n=65536;
      rc=emit((const char *)latency_data+at,n,arg);at+=n;
    }
  }
  if(!rc && phase1_display_size) {
    rc=put_head(emit,arg,"kernel.phase1.display.bin",0100644,0,0,phase1_display_size);
    for(uint32_t at=0;at<phase1_display_size && !rc;) {
      uint32_t n=phase1_display_size-at;if(n>65536)n=65536;
      rc=emit((const char *)phase1_display_data+at,n,arg);at+=n;
    }
  }
  if(!rc && phase1_e1_size) {
    rc=put_head(emit,arg,phase1_e1_name,0100644,0,0,phase1_e1_size);
    for(uint32_t at=0;at<phase1_e1_size && !rc;) {
      uint32_t n=phase1_e1_size-at;if(n>65536)n=65536;
      rc=emit((const char *)phase1_e1_data+at,n,arg);at+=n;
    }
  }
  if (!rc && rings_keep) {
    rc = put_head(emit, arg, "kernel.rings.txt", 0100644, 0, 0, rings_len);
    for (size_t at = 0; !rc && at < rings_len;) {
      const uint32_t n = rings_len - at < 65536 ? (uint32_t)(rings_len - at) : 65536;
      rc = emit(rings_text + at, n, arg);
      at += n;
    }
  }
  for (unsigned i = 0; !rc && i < DiagShots; ++i) {
    if (!shot_data[i] || shot_time[i] == 0xffffffffu) continue;
    char name[24];
    snprintf(name, sizeof name, "screen-%03u-%u.bgrx", shot_time[i] % 1000, shot_index[i] % 10);
    const uint32_t row = shot_w * 4, head[4] = {'S' | 'H' << 8 | 'O' << 16 | (uint32_t)'T' << 24, shot_w, shot_h, row};
    rc = put_head(emit, arg, name, 0100644, 0, 0, 16 + (uint64_t)row * shot_h);
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t y = 0; !rc && y < shot_h; ++y) rc = emit(shot_data[i] + (size_t)y * row, row, arg);
  }
  if (!rc && boalloc_keep) {
    const uint32_t total = boalloc_kept, kept = total > BoAllocRing ? BoAllocRing : total;
    const uint32_t head[4] = {'B' | 'O' << 8 | 'A' << 16 | (uint32_t)'1' << 24, total, kept, 0};
    rc = put_head(emit, arg, "kernel.boalloc.bin", 0100644, 0, 0, 16 + (uint64_t)kept * sizeof(struct boalloc_rec));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {
      const uint32_t n = kept - at < 512 ? kept - at : 512;
      for (uint32_t k = 0; k < n; ++k) {
        struct boalloc_rec out = boalloc_ring[(total - kept + at + k) & (BoAllocRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(out.trace.entered, &ns);
        out.trace.entered = ns / 1000;
        memcpy(chunk + (size_t)k * sizeof out, &out, sizeof out);
      }
      rc = emit(chunk, n * sizeof(struct boalloc_rec), arg);
      at += n;
    }
  }
  if (!rc && cpu_keep) {
    const uint32_t cpu_total = cpu_kept, kept = cpu_total > CpuRing ? CpuRing : cpu_total;
    const uint32_t head[4] = {'C' | 'P' << 8 | 'U' << 16 | (uint32_t)'1' << 24, cpu_total, kept, 0};
    rc = put_head(emit, arg, "kernel.cpus.bin", 0100644, 0, 0, 16 + (uint64_t)kept * sizeof(struct cs_cpu));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {
      const uint32_t n = kept - at < 4096 ? kept - at : 4096;
      for (uint32_t k = 0; k < n; ++k) {
        struct cs_cpu out = boot_cpu_ring[(cpu_total - kept + at + k) & (CpuRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(out.abs, &ns);
        out.abs = ns / 1000;
        memcpy(chunk + (size_t)k * sizeof out, &out, sizeof out);
      }
      rc = emit(chunk, n * sizeof(struct cs_cpu), arg);
      at += n;
    }
  }
  if (!rc && ptime_keep) {
    const uint32_t total = ptime_kept, kept = total > PtimeRing ? PtimeRing : total;
    const uint32_t head[4] = {'P' | 'T' << 8 | 'M' << 16 | (uint32_t)'1' << 24, total, kept, 0};
    rc = put_head(emit, arg, "kernel.ptime.bin", 0100644, 0, 0, 16 + (uint64_t)kept * sizeof(struct cs_ptime));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {
      const uint32_t n = kept - at < 8192 ? kept - at : 8192;
      for (uint32_t k = 0; k < n; ++k) {
        struct cs_ptime out = boot_ptime_ring[(total - kept + at + k) & (PtimeRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(out.abs, &ns);
        out.abs = ns / 1000;
        memcpy(chunk + (size_t)k * sizeof out, &out, sizeof out);
      }
      rc = emit(chunk, n * sizeof(struct cs_ptime), arg);
      at += n;
    }
  }
  if (!rc && touch_keep) {
    const uint32_t touch_total = touch_kept, kept = touch_total > TouchRing ? TouchRing : touch_total;
    const uint32_t head[4] = {'T' | 'C' << 8 | 'H' << 16 | (uint32_t)'1' << 24, touch_total, kept, 0};
    rc = put_head(emit, arg, "kernel.touch.bin", 0100644, 0, 0, 16 + (uint64_t)kept * 8);
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {   // oldest first, microseconds since boot
      const uint32_t n = kept - at < 8192 ? kept - at : 8192;
      for (uint32_t k = 0; k < n; ++k) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(native_touch_report_ring[(touch_total - kept + at + k) & (TouchRing - 1)], &ns);
        const uint64_t us = ns / 1000;
        memcpy(chunk + (size_t)k * 8, &us, 8);
      }
      rc = emit(chunk, n * 8, arg);
      at += n;
    }
  }
  if (!rc && path_trace) {
    const uint32_t head[4] = {'T' | 'P' << 8 | 'R' << 16 | (uint32_t)'1' << 24,
                              path_total, path_kept, sizeof(*path_trace)};
    rc = put_head(emit, arg, "kernel.touchpath.bin", 0100644, 0, 0, 16 + (uint64_t)path_kept * sizeof(*path_trace));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < path_kept;) {
      const uint32_t index = (path_total - path_kept + at) % TouchTraceCapacity;
      uint32_t n = path_kept - at;
      if (n > TouchTraceCapacity - index) n = TouchTraceCapacity - index;
      if (n > DiagChunk / sizeof(*path_trace)) n = DiagChunk / sizeof(*path_trace);
      rc = emit(path_trace + index, n * sizeof(*path_trace), arg);
      at += n;
    }
  }
  if (!rc && vsync_keep) {
    const uint32_t total = vsync_kept, kept = total > VsyncRing ? VsyncRing : total;
    const uint32_t head[4] = {'V' | 'S' << 8 | 'Y' << 16 | (uint32_t)'1' << 24, total, kept, 0};
    rc = put_head(emit, arg, "kernel.vsync.bin", 0100644, 0, 0, 16 + (uint64_t)kept * 8);
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {
      const uint32_t n = kept - at < 8192 ? kept - at : 8192;
      for (uint32_t k = 0; k < n; ++k) {
        const uint64_t v = native_legacy_vsync_ring[(total - kept + at + k) & (VsyncRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(v >> 3, &ns);
        const uint64_t out = ((ns / 1000) << 3) | (v & 7);
        memcpy(chunk + (size_t)k * 8, &out, 8);
      }
      rc = emit(chunk, n * 8, arg);
      at += n;
    }
  }
  if (!rc && cpufreq_keep) {
    const uint32_t total = cpufreq_kept, kept = total > CpuFreqRing ? CpuFreqRing : total;
    const uint32_t head[4] = {'C' | 'P' << 8 | 'F' << 16 | (uint32_t)'1' << 24, total, kept, 0};
    rc = put_head(emit, arg, "kernel.cpufreq.bin", 0100644, 0, 0, 16 + (uint64_t)kept * sizeof(struct cpufreq_rec));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {
      const uint32_t n = kept - at < 4096 ? kept - at : 4096;
      for (uint32_t k = 0; k < n; ++k) {
        struct cpufreq_rec r = native_cpufreq_ring[(total - kept + at + k) & (CpuFreqRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(r.abs, &ns);
        r.abs = ns / 1000;
        memcpy(chunk + (size_t)k * sizeof r, &r, sizeof r);
      }
      rc = emit(chunk, n * sizeof(struct cpufreq_rec), arg);
      at += n;
    }
  }
  if (!rc && client_keep) {
    const uint32_t client_total = client_kept, kept = client_total > ClientRing ? ClientRing : client_total;
    const uint32_t head[4] = {'C' | 'L' << 8 | 'I' << 16 | (uint32_t)'1' << 24, client_total, kept, 1};
    rc = put_head(emit, arg, "kernel.client.bin", 0100644, 0, 0, 16 + (uint64_t)kept * sizeof(struct cs_rec));
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t at = 0; !rc && at < kept;) {   // oldest first, microseconds since boot
      const uint32_t n = kept - at < 1024 ? kept - at : 1024;
      for (uint32_t k = 0; k < n; ++k) {
        struct cs_rec out = boot_client_ring[(client_total - kept + at + k) & (ClientRing - 1)];
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(out.abs, &ns);
        out.abs = ns / 1000;
        memcpy(chunk + (size_t)k * sizeof out, &out, sizeof out);
      }
      rc = emit(chunk, n * sizeof(struct cs_rec), arg);
      at += n;
    }
  }
  for (uint32_t i = 0; !rc && i < diag_count; ++i) {
    const struct diag_file *f = &diag_files[i];
    if (!f->keep) continue;
    rc = put_head(emit, arg, f->path + 1, f->mode, f->uid, f->gid, f->size);
    vnode_t vp = NULLVP;
    const int ring=bl_phase1_path(f->path);
    int error = rc ? 0 : vnode_open(f->path,ring?FREAD|O_NONBLOCK:FREAD,0,ring?VNODE_LOOKUP_NOFOLLOW_ANY:0,&vp,ctx);
    if (!error && vp && ring && vnode_vtype(vp)!=VREG) {vnode_close(vp,FREAD,ctx);vp=NULLVP;error=EINVAL;}
    if (error) {note("open", f->path, error); ++boot_diag_errors; vp = NULLVP;}
    for (uint64_t at = 0; !rc && at < f->size;) {
      const uint32_t want = f->size - at < DiagChunk ? (uint32_t)(f->size - at) : DiagChunk;
      int resid = (int)want;
      memset(chunk, 0, want);
      if (vp && (error = vn_rdwr(UIO_READ, vp, (caddr_t)chunk, (int)want, (off_t)(f->offset+at), UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                                 vfs_context_proc(ctx)))) {
        note("read", f->path, error); ++boot_diag_errors;
        vnode_close(vp, FREAD, ctx); vp = NULLVP;
      }
      rc = emit(chunk, want, arg);
      at += want;
    }
    if (vp) vnode_close(vp, FREAD, ctx);
  }
  // The note last, at the size the scan reserved.
  if (!rc) rc = put_head(emit, arg, "diag-skipped.txt", 0100644, 0, 0, DiagNote);
  if (!rc) {memset(diag_note + diag_note_used, 0, DiagNote - diag_note_used); rc = emit(diag_note, DiagNote, arg);}
  IOFreeAligned(chunk, DiagChunk);
  // Release ~48-50 MiB of temporary export staging buffers only after a clean stream (rc == 0);
  // failed streams keep staging intact for retry, and diag-keep-staging=1 always keeps them wired.
  uint32_t keep_staging = 0;
  PE_parse_boot_argn("diag-keep-staging", &keep_staging, sizeof keep_staging);
  int next_state = 2;
  if (rc == 0 && keep_staging != 1) {
    if (latency_data) {IOFreeAligned(latency_data, LatencyCapacity); latency_data = NULL; latency_size = 0;}
    for (unsigned i = 0; i < 1; ++i) {
      if (gpu_trace_data[i]) {IOFreeAligned(gpu_trace_data[i], gpu_trace_capacity[i]); gpu_trace_data[i] = NULL; gpu_trace_size[i] = 0;}
    }
    if (rings_text) {IOFreeAligned(rings_text, DiagRings); rings_text = NULL; rings_len = 0; rings_keep = 0;}
    if (phase1_display_data) {IOFreeAligned(phase1_display_data, Phase1DisplayCapacity); phase1_display_data = NULL; phase1_display_size = 0;}
    if (phase1_e1_data) {IOFreeAligned(phase1_e1_data, Phase1E1Capacity); phase1_e1_data = NULL; phase1_e1_size = 0;}
    next_state = 0;
  }
  __atomic_store_n(&diag_state, next_state, __ATOMIC_RELEASE);
  return rc;
}
