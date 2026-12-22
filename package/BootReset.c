// SPDX-License-Identifier: MIT
// Board power transitions and opt-in reset diagnostics. Normal macOS shutdown
// uses the platform callback; BootLog arguments control diagnostic reset paths.
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/sched.h>
#include <pexpert/pexpert.h>
#include "BootResetCore.h"
#include "BabylonBootGuard.h"
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include "BootPower.h"
#endif

#define BR_DC __attribute__((section("__DATA_CONST,__const")))
extern volatile uint32_t native_legacy_transfer_calls __attribute__((weak_import));
static void babylon_boot_guard_start(void);
static void babylon_clear_stale_fastboot(void);

// Physical windows from the sheng devicetree (spmi@c400000 reg, reg-names core/chnls/obsrvr/cnfg).
enum {SpmiCore = 0xc400000, SpmiCoreSize = 0x3000, SpmiObsrvr = 0xc440000, SpmiChnls = 0xc500000, SpmiCnfg = 0xc42d000, SpmiCnfgSize = 0x4000};
enum {PsciVersion = 0x84000000u, PsciFeatures = 0x8400000au, PsciSystemReset = 0x84000009u, PsciSystemReset2_32 = 0x84000012u,
      PsciSystemReset2_64 = 0xc4000012u};

// SMCCC call with two arguments; x0 and x2 come back (the Gunyah watchdog's status reports the time since the last ping in x2).
static uint64_t smc2(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t *r2) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
  if (r2) *r2 = x2;
  return x0;
}

static uint64_t psci(uint64_t fid, uint64_t a1) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
  return x0;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
static int platform_off_available, platform_reset_available;
static int platform_power_invoke(uint32_t fid) {
  const int64_t status = (int64_t)psci(fid, 0);
  // A completed PSCI transition never returns to this kernel.
  IOLog("[power] PSCI %x returned %lld\n", fid, (long long)status);
  return -1;
}
static int platform_halt_restart(unsigned type) {
  IOLog("[power] platform request %u off=%d reset=%d\n", type,
        platform_off_available, platform_reset_available);
  return boot_power_dispatch(type, platform_off_available, platform_reset_available,
                             platform_power_invoke);
}
void boot_reset_install_platform(void) {
  platform_off_available = (int32_t)psci(PsciFeatures, BootPowerOff) >= 0;
  platform_reset_available = (int32_t)psci(PsciFeatures, BootPowerReset) >= 0;
  int (*expected)(unsigned) = NULL;
  const int installed = __atomic_compare_exchange_n(&PE_halt_restart, &expected,
      platform_halt_restart, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  IOLog("[power] platform handler %s off=%d reset=%d\n",
        installed ? "installed" : "retained", platform_off_available, platform_reset_available);
  babylon_clear_stale_fastboot();
  babylon_boot_guard_start();
}
#endif

// ml_io_map hands out permanent mappings (io_submap, KMA_PERMANENT) that ml_io_unmap cannot free: its kmem_free on kernel_map panics with the
// map lock held (int-105 hung launchd that way). Mappings that are unmapped again must be unmappable ones (flags 7 = VM_WIMG_IO).
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
struct io_win {
  vm_offset_t raw;
  vm_size_t len;
};
static volatile uint32_t *map_win(struct io_win *w, uint64_t phys, uint64_t size) {
  const uint64_t mask = (uint64_t)PAGE_SIZE - 1u;
  const uint64_t off = phys & mask;
  const vm_offset_t base = (vm_offset_t)(phys - off);
  const vm_size_t len = (vm_size_t)((off + size + mask) & ~mask);
  const vm_offset_t raw = ml_io_map_unmappable(base, len, 7);
  if (!raw) return NULL;
  w->raw = raw;
  w->len = len;
  return (volatile uint32_t *)(raw + (vm_offset_t)off);
}
static void unmap_win(struct io_win *w) {
  if (w->raw) ml_io_unmap(w->raw, w->len);
  w->raw = 0;
  w->len = 0;
}

struct reset_maps {
  struct br_arbiter a;
  struct br_found f;
  volatile uint32_t *obs, *chn;
  struct io_win core_w, cnfg_w, obs_w, chn_w;
  int find;   // br_find's result, -1 before it ran
};
static void unmap_all(struct reset_maps *m) {
  unmap_win(&m->core_w);
  unmap_win(&m->cnfg_w);
  unmap_win(&m->obs_w);
  unmap_win(&m->chn_w);
  memset(m, 0, sizeof *m);
}
// Maps the arbiter, finds the SDAM's APID and maps its observer (and, when asked, read/write) channels. 0 = ready.
static int open_maps(struct reset_maps *m, int want_write) {
  memset(m, 0, sizeof *m);
  m->find = -1;
  m->a.ee = 0;   // qcom,ee = <0>
  m->a.core = map_win(&m->core_w, SpmiCore, SpmiCoreSize);
  m->a.cnfg = map_win(&m->cnfg_w, SpmiCnfg, SpmiCnfgSize);
  if (!m->a.core || !m->a.cnfg) return 1;
  m->find = br_find(&m->a, &m->f);
  if (m->find) return 2;
  m->obs = map_win(&m->obs_w, SpmiObsrvr, (uint64_t)BR_OBS_APID_STRIDE * ((uint64_t)m->f.apid + 1));
  if (!m->obs) return 3;
  if (want_write) {
    m->chn = map_win(&m->chn_w, SpmiChnls, (uint64_t)BR_CHNL_APID_STRIDE * ((uint64_t)m->f.apid + 1));
    if (!m->chn) return 4;
  }
  return 0;
}

// The arbiter and the SDAM cell, read only. Fills text; returns 0 when the cell can be written (version known, APID found, owned by this EE).
int boot_reset_probe(char *text, unsigned cap) {
  const uint64_t ver = psci(PsciVersion, 0);
  const int64_t f_reset = (int64_t)psci(PsciFeatures, PsciSystemReset), f2_32 = (int64_t)psci(PsciFeatures, PsciSystemReset2_32),
                f2_64 = (int64_t)psci(PsciFeatures, PsciSystemReset2_64);
  struct reset_maps m;
  uint8_t cell = 0xff;
  int open_rc = open_maps(&m, 0), read_rc = -1;
  if (!open_rc) read_rc = br_read8(m.obs, &m.a, m.f.apid, BR_REBOOT_CELL, &cell);
  const int writable = !open_rc && !read_rc && m.f.owner == m.a.ee;
  snprintf(text, cap, "psci v%x reset=%lld reset2_32=%lld reset2_64=%lld | spmi v%08x apids=%u open=%d find=%d apid=%d owner=%d sdam48=%02x read=%d ok=%d",
           (unsigned)ver, (long long)f_reset, (long long)f2_32, (long long)f2_64, m.a.core ? m.f.version : 0, m.a.core ? m.f.apids : 0, open_rc,
           m.find, m.find ? -1 : m.f.apid, m.find ? -1 : m.f.owner, cell, read_rc, writable);
  unmap_all(&m);
  return writable ? 0 : 1;
}

// Writes "bootloader" into the reboot-reason cell and verifies it, without restarting. Done once early in an unattended run, it sends every
// later restart to fastboot: the timed one below, a watchdog bite, or a long press of the power key.
int boot_reset_mark_bootloader(char *text, unsigned cap) {
  struct reset_maps m;
  uint8_t before = 0xff, after = 0xff;
  int rc = open_maps(&m, 1);
  if (rc) {snprintf(text, cap, "mark refused: open=%d find=%d", rc, m.find); unmap_all(&m); return rc;}
  if (m.f.owner != m.a.ee) {snprintf(text, cap, "mark refused: apid %d is owned by EE %d", m.f.apid, m.f.owner); unmap_all(&m); return 5;}
  rc = br_set_bootloader(m.obs, m.chn, &m.a, m.f.apid, &before, &after);
  snprintf(text, cap, "mark: cell %02x -> %02x rc=%d", before, after, rc);
  unmap_all(&m);
  return rc ? 10 + rc : 0;
}

// Gunyah accepts watchdog timeouts up to 32000 ms. Firmware hands over an armed 30000 ms timer;
// this kernel pings it every 10 s until the unattended deadline. A zero deadline keeps it running.
_Static_assert(BR_WDT_TIMEOUT_MS <= 32000, "Gunyah watchdog timeout exceeds the hypervisor limit");
volatile int32_t boot_reset_wdt_stats[4];   // [0] status call result, [1] set-time result, [2] enable result, [3] pings sent
static uint32_t wdt_deadline;
static unsigned wdt_stopped;
static unsigned wdt_pinging;   // 1 while wdt_thread pings
void boot_reset_watchdog_stop(void) {
  __atomic_store_n(&wdt_stopped, 1, __ATOMIC_RELEASE);
}
static uint64_t watchdog_ticks(void) {
  uint64_t value;
  __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(value));
  return value;
}
static void wdt_thread(void *arg, wait_result_t wr) {
  (void)arg; (void)wr;
  thread_set_thread_name(current_thread(), "boot_watchdog");
  uint64_t f = 0; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); if (!f) f = 19200000;
  const uint64_t start = watchdog_ticks();
  __atomic_store_n(&wdt_pinging, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&wdt_stopped, __ATOMIC_ACQUIRE) &&
         (!wdt_deadline || (watchdog_ticks() - start) / f < wdt_deadline)) {
    smc2(BR_WDT_PING, 0, 0, NULL);
    boot_reset_wdt_stats[3] = boot_reset_wdt_stats[3] + 1;
    IOSleep(10000);
  }
  __atomic_store_n(&wdt_pinging, 0, __ATOMIC_RELEASE);
}
// Platform sleep (ShengSleep.cpp, through ArmCpu's board tick every 10 s): the ping wdt_thread cannot send while the system sleeps, sent
// from the boot core with interrupts masked. Nothing unless that thread is pinging (the watchdog taken over, not stopped, its deadline
// not passed).
void boot_reset_watchdog_ping(void) {
  if (!__atomic_load_n(&wdt_pinging, __ATOMIC_ACQUIRE) || __atomic_load_n(&wdt_stopped, __ATOMIC_ACQUIRE)) return;
  smc2(BR_WDT_PING, 0, 0, NULL);
  boot_reset_wdt_stats[3] = boot_reset_wdt_stats[3] + 1;
}
// Platform sleep's deep wait (ArmCpu platform-sleep-psci): the boot core may lose power, and after a power-down every timer wake is a full
// system wake, so the 10 s ping cannot continue. The hypervisor watchdog is turned off for the sleep and back on, pinged, after it.
// Returns 0 when nothing needs pinging until the resume (also when this kernel does not ping the watchdog), else the refusal.
volatile int32_t boot_reset_wdt_sleep[3];   // [0] turned off for a sleep, [1] turned back on, [2] last control result
static unsigned wdt_sleep_off;
int boot_reset_watchdog_sleep_suspend(void) {
  if (!__atomic_load_n(&wdt_pinging, __ATOMIC_ACQUIRE) || __atomic_load_n(&wdt_stopped, __ATOMIC_ACQUIRE)) return 0;
  const int32_t rc = (int32_t)smc2(BR_WDT_CONTROL, BR_WDT_DISABLE, 0, NULL);
  boot_reset_wdt_sleep[2] = rc;
  if (rc != 0) return rc;
  wdt_sleep_off = 1;
  boot_reset_wdt_sleep[0] = boot_reset_wdt_sleep[0] + 1;
  return 0;
}
void boot_reset_watchdog_sleep_resume(void) {
  if (!wdt_sleep_off) return;
  wdt_sleep_off = 0;
  boot_reset_wdt_sleep[2] = (int32_t)smc2(BR_WDT_CONTROL, BR_WDT_ENABLE, 0, NULL);
  smc2(BR_WDT_PING, 0, 0, NULL);
  boot_reset_wdt_sleep[1] = boot_reset_wdt_sleep[1] + 1;
}
int boot_reset_watchdog(uint32_t deadline, char *text, unsigned cap) {
  uint64_t since = 0;
  const int64_t status = (int64_t)smc2(BR_WDT_STATUS, 0, 0, &since);
  boot_reset_wdt_stats[0] = (int32_t)status;
  if (status != 0) {snprintf(text, cap, "watchdog: status %lld, not armed", (long long)status); return 1;}
  uint32_t inherited = 0;
  PE_parse_boot_argn("uefi-watchdog", &inherited, sizeof inherited);
  if (inherited) {
    boot_reset_wdt_stats[1] = (int32_t)smc2(BR_WDT_PING, 0, 0, NULL);
  } else {
    smc2(BR_WDT_CONTROL, BR_WDT_DISABLE, 0, NULL);
    boot_reset_wdt_stats[1] = (int32_t)smc2(BR_WDT_SET_TIME, BR_WDT_TIMEOUT_MS, BR_WDT_TIMEOUT_MS, NULL);
  }
  if (boot_reset_wdt_stats[1]) {snprintf(text, cap, "watchdog: prepare %d", boot_reset_wdt_stats[1]); return 2;}
  boot_reset_wdt_stats[2] = inherited ? 0 : (int32_t)smc2(BR_WDT_CONTROL, BR_WDT_ENABLE, 0, NULL);
  if (boot_reset_wdt_stats[2]) {snprintf(text, cap, "watchdog: enable %d", boot_reset_wdt_stats[2]); return 4;}
  wdt_deadline = deadline;
  thread_t thread;
  if (kernel_thread_start_priority(wdt_thread, NULL, MAXPRI_KERNEL, &thread) != KERN_SUCCESS) {snprintf(text, cap, "watchdog: no thread"); return 3;}
  thread_deallocate(thread);
  snprintf(text, cap, "watchdog: armed=1 inherited=%u timeout=%u ms deadline=%us last-ping=%llu ms", inherited,
           BR_WDT_TIMEOUT_MS, deadline, (unsigned long long)since);
  return 0;
}

// Writes "bootloader" into the reboot-reason cell, verifies it, then PSCI SYSTEM_RESET. Returns only when something refused (text says what);
// the cell is left as it was in every refusal before the write.
int boot_reset_bootloader(char *text, unsigned cap) {
  struct reset_maps m;
  uint8_t before = 0xff, after = 0xff;
  int rc = open_maps(&m, 1);
  if (rc) {
    snprintf(text, cap, "reset refused: open=%d find=%d", rc, m.find);
    unmap_all(&m);
    return rc;
  }
  if (m.f.owner != m.a.ee) {
    snprintf(text, cap, "reset refused: apid %d is owned by EE %d", m.f.apid, m.f.owner);
    unmap_all(&m);
    return 5;
  }
  rc = br_set_bootloader(m.obs, m.chn, &m.a, m.f.apid, &before, &after);
  snprintf(text, cap, "reset: cell %02x -> %02x rc=%d", before, after, rc);
  unmap_all(&m);
  if (rc) return 10 + rc;
  psci(PsciSystemReset, 0);
  return 99;   // SYSTEM_RESET returned
}

static int sdam_read_range(volatile uint32_t *obs, const struct br_arbiter *a, int apid, uint8_t base, uint8_t *buf, unsigned n) {
  for (unsigned i = 0; i < n; ++i) {
    if (br_read8(obs, a, apid, (uint8_t)(base + i), &buf[i])) return -1;
  }
  return 0;
}

static int sdam_write_verify_range(volatile uint32_t *obs, volatile uint32_t *chn, const struct br_arbiter *a,
                                   int apid, uint8_t base, const uint8_t *buf, unsigned n) {
  for (unsigned i = 0; i < n; ++i) {
    if (br_write8(chn, apid, (uint8_t)(base + i), buf[i])) return -1;
  }
  for (unsigned i = 0; i < n; ++i) {
    uint8_t rb = 0;
    if (br_read8(obs, a, apid, (uint8_t)(base + i), &rb) || rb != buf[i]) return -2;
  }
  return 0;
}

static int sdam_write_verify_byte(volatile uint32_t *obs, volatile uint32_t *chn, const struct br_arbiter *a,
                                  int apid, uint8_t cell, uint8_t val) {
  if (br_write8(chn, apid, cell, val)) return -1;
  uint8_t rb = 0;
  if (br_read8(obs, a, apid, cell, &rb) || rb != val) return -2;
  return 0;
}

size_t babylon_reboot_format_status(char *out, size_t cap) {
  struct reset_maps m;
  uint8_t c48 = 0xff, c49 = 0xff;
  const int open_rc = open_maps(&m, 0);
  int ok = 0;
  if (!open_rc) {
    if (!br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, &c48) &&
        !br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_BOOTFLAG_CELL, &c49) &&
        m.f.owner == m.a.ee) {
      ok = 1;
    }
  }
  unmap_all(&m);
  static const char kFmt[] BR_DC = "ready=%d targets=hyperos,macos,fastboot sdam48=0x%02x sdam49=0x%02x";
  const int n = snprintf(out, cap, kFmt, ok, (unsigned)c48, (unsigned)c49);
  if (n < 0) { if (cap) out[0] = '\0'; return 0; }
  return ((size_t)n >= cap) ? (cap - 1) : (size_t)n;
}

int babylon_reboot_target(const char *target_str) {
  const int target = babylon_reboot_parse_target(target_str);
  if (target == BABYLON_REBOOT_INVALID) return 22; /* EINVAL */
  struct reset_maps m;
  const int open_rc = open_maps(&m, 1);
  if (open_rc) { unmap_all(&m); return 19; /* ENODEV */ }
  if (m.f.owner != m.a.ee) { unmap_all(&m); return 1; /* EPERM */ }

  if (target == BABYLON_REBOOT_FASTBOOT) {
    uint8_t before = 0, after = 0;
    const int rc = br_set_bootloader(m.obs, m.chn, &m.a, m.f.apid, &before, &after);
    unmap_all(&m);
    if (rc) return 5; /* EIO */
    IOSleep(100);
    psci(PsciSystemReset, 0);
    return 5;
  }

  uint8_t before49 = 0, next49 = 0, before48 = 0;
  if (br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_BOOTFLAG_CELL, &before49) ||
      br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, &before48)) {
    unmap_all(&m);
    return 5; /* EIO */
  }
  if (babylon_bootflag_next(before49, target, &next49) != BABYLON_BG_OK) {
    unmap_all(&m);
    return 1; /* EPERM: foreign byte in SDAM 0x49 */
  }
  const uint8_t next48 = babylon_reboot_cell_clear(before48);
  if (sdam_write_verify_byte(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_BOOTFLAG_CELL, next49) ||
      sdam_write_verify_byte(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, next48)) {
    unmap_all(&m);
    return 5; /* EIO */
  }
  unmap_all(&m);
  IOSleep(100);
  psci(PsciSystemReset, 0);
  return 5;
}

static volatile uint32_t g_bg_enabled, g_bg_state, g_bg_fails, g_bg_foreign, g_bg_elapsed, g_bg_disarmed;

static void babylon_bg_write_state(uint8_t state, uint8_t fails, int fallback_hyperos) {
  struct reset_maps m;
  if (open_maps(&m, 1) || m.f.owner != m.a.ee) { unmap_all(&m); return; }
  uint8_t cur[4] = {0, 0, 0, 0};
  if (sdam_read_range(m.obs, &m.a, m.f.apid, BABYLON_SDAM_BOOTGUARD_BASE, cur, 4) == 0) {
    BabylonBootGuardRecord rec;
    babylon_bg_decode(cur, &rec);
    if (!rec.foreign) {
      uint8_t next[4];
      babylon_bg_encode(state, fails, next);
      (void)sdam_write_verify_range(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_BOOTGUARD_BASE, next, 4);
    }
  }
  if (fallback_hyperos) {
    uint8_t b49 = 0, n49 = 0, b48 = 0;
    if (!br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_BOOTFLAG_CELL, &b49) &&
        !br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, &b48) &&
        babylon_bootflag_next(b49, BABYLON_REBOOT_HYPEROS, &n49) == BABYLON_BG_OK) {
      (void)sdam_write_verify_byte(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_BOOTFLAG_CELL, n49);
      (void)sdam_write_verify_byte(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, babylon_reboot_cell_clear(b48));
    }
  }
  unmap_all(&m);
}

static void babylon_bg_thread(void *arg, wait_result_t wr) {
  (void)arg; (void)wr;
  BabylonBootGuardWatchdog w;
  babylon_bg_watchdog_init(&w);
  for (;;) {
    IOSleep(BABYLON_BG_TICK_S * 1000);
    const uint32_t xfers = (&native_legacy_transfer_calls) ? native_legacy_transfer_calls : 0u;
    const int step = babylon_bg_watchdog_step(&w, BABYLON_BG_TICK_S, xfers);
    g_bg_elapsed = w.elapsed_s;
    if (step == 1) {
      babylon_bg_write_state(BABYLON_BG_STATE_DISARMED, 0u, 0);
      g_bg_state = BABYLON_BG_STATE_DISARMED;
      g_bg_fails = 0u;
      g_bg_disarmed = 1u;
      thread_terminate(current_thread());
      return;
    }
    if (step == 2) {
      const uint8_t fails = (uint8_t)(g_bg_fails < BABYLON_BG_MAX_FAILS ? g_bg_fails : BABYLON_BG_MAX_FAILS);
      g_bg_state = BABYLON_BG_STATE_TRIPPED;
      babylon_bg_write_state(BABYLON_BG_STATE_TRIPPED, fails, fails >= BABYLON_BG_FALLBACK_FAILS);
      IOSleep(100);
      psci(PsciSystemReset, 0);
      thread_terminate(current_thread());
      return;
    }
  }
}

static void babylon_clear_stale_fastboot(void) {
  uint32_t autoreset = 0, inherited = 0;
  PE_parse_boot_argn("autoreset", &autoreset, sizeof autoreset);
  PE_parse_boot_argn("uefi-watchdog", &inherited, sizeof inherited);
  if (autoreset || inherited) return;
  struct reset_maps m;
  if (open_maps(&m, 1) || m.f.owner != m.a.ee) { unmap_all(&m); return; }
  uint8_t before48 = 0;
  if (!br_read8(m.obs, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, &before48)) {
    const uint8_t next48 = babylon_reboot_cell_clear(before48);
    if (next48 != before48 &&
        sdam_write_verify_byte(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_REBOOT_CELL, next48) == 0) {
      static const char kClrFmt[] BR_DC = "[power] cleared stale sdam48 0x%02x -> 0x%02x\n";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
      IOLog(kClrFmt, (unsigned)before48, (unsigned)next48);
#pragma clang diagnostic pop
    }
  }
  unmap_all(&m);
}

static void babylon_boot_guard_start(void) {
  unsigned enabled = 0;
  if (!PE_parse_boot_argn("babylon-bootguard", &enabled, sizeof enabled) || enabled != 1) return;
  g_bg_enabled = 1u;
  struct reset_maps m;
  if (open_maps(&m, 1) || m.f.owner != m.a.ee) { unmap_all(&m); return; }
  uint8_t raw[4] = {0, 0, 0, 0}, armed[4] = {0, 0, 0, 0};
  BabylonBootGuardRecord rec;
  if (sdam_read_range(m.obs, &m.a, m.f.apid, BABYLON_SDAM_BOOTGUARD_BASE, raw, 4) != 0) {
    unmap_all(&m);
    return;
  }
  if (babylon_bg_arm_record(raw, armed, &rec) == BABYLON_BG_ERR_FOREIGN) {
    g_bg_foreign = 1u;
    unmap_all(&m);
    return;
  }
  if (sdam_write_verify_range(m.obs, m.chn, &m.a, m.f.apid, BABYLON_SDAM_BOOTGUARD_BASE, armed, 4) != 0) {
    unmap_all(&m);
    return;
  }
  unmap_all(&m);
  g_bg_state = rec.state;
  g_bg_fails = rec.fail_count;
  thread_t th = NULL;
  if (kernel_thread_start(babylon_bg_thread, NULL, &th) == KERN_SUCCESS) thread_deallocate(th);
}

size_t babylon_boot_guard_format_status(char *out, size_t cap) {
  static const char kFmt[] BR_DC = "enabled=%u state=%u fails=%u foreign=%u elapsed_s=%u disarmed=%u";
  const int n = snprintf(out, cap, kFmt,
                         (unsigned)g_bg_enabled, (unsigned)g_bg_state, (unsigned)g_bg_fails,
                         (unsigned)g_bg_foreign, (unsigned)g_bg_elapsed, (unsigned)g_bg_disarmed);
  if (n < 0) { if (cap) out[0] = '\0'; return 0; }
  return ((size_t)n >= cap) ? (cap - 1) : (size_t)n;
}
