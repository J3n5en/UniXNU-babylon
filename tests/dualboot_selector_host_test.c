/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#define UNIXNU_HOST_TEST 1
#include "../firmware/selector/bootflag.h"
#include "../firmware/selector/selector_fdt.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* ---------------- Software model of SM8550 SPMI PMIC Arbiter v7 ---------------- */
typedef struct {
  uint32_t  Version;
  uint32_t  Apids;
  uint32_t  ApidMap[64];
  uint32_t  CnfgOwner[64];
  uint8_t   Sdam[256];
  uint32_t  LastRdata;
  uint32_t  LastWdata;
  int       FailNext;
  int       CorruptVerify;
} MOCK_SPMI;

static uint32_t mock_rd32(void *ctx, uint64_t pa) {
  MOCK_SPMI *m = (MOCK_SPMI *)ctx;
  if (pa == BF_SPMI_CORE_BASE + 0x00U) return m->Version;
  if (pa == BF_SPMI_CORE_BASE + BF_SPMI_FEATURES) return m->Apids;
  if (pa >= BF_SPMI_CORE_BASE + BF_SPMI_APID_MAP && pa < BF_SPMI_CORE_BASE + BF_SPMI_APID_MAP + 64U * 4U) {
    return m->ApidMap[(pa - (BF_SPMI_CORE_BASE + BF_SPMI_APID_MAP)) / 4U];
  }
  if (pa >= BF_SPMI_CNFG_BASE && pa < BF_SPMI_CNFG_BASE + 64U * 4U) {
    return m->CnfgOwner[(pa - BF_SPMI_CNFG_BASE) / 4U];
  }
  if (pa >= BF_SPMI_OBSRVR_BASE && pa < BF_SPMI_OBSRVR_BASE + 0x8000U) {
    uint64_t off = (pa - BF_SPMI_OBSRVR_BASE) % BF_SPMI_OBS_STRIDE;
    if (off == BF_SPMI_STATUS) return BF_SPMI_STATUS_DONE | (m->FailNext ? 2U : 0U);
    if (off == BF_SPMI_RDATA0) return m->LastRdata;
  }
  if (pa >= BF_SPMI_CHNLS_BASE && pa < BF_SPMI_CHNLS_BASE + 64U * BF_SPMI_CHNL_STRIDE) {
    uint64_t off = (pa - BF_SPMI_CHNLS_BASE) % BF_SPMI_CHNL_STRIDE;
    if (off == BF_SPMI_STATUS) return BF_SPMI_STATUS_DONE | (m->FailNext ? 2U : 0U);
  }
  return 0U;
}

static void mock_wr32(void *ctx, uint64_t pa, uint32_t val) {
  MOCK_SPMI *m = (MOCK_SPMI *)ctx;
  if (pa >= BF_SPMI_OBSRVR_BASE && pa < BF_SPMI_OBSRVR_BASE + 0x8000U) {
    uint64_t off = (pa - BF_SPMI_OBSRVR_BASE) % BF_SPMI_OBS_STRIDE;
    if (off == BF_SPMI_CMD) {
      uint8_t addr = (uint8_t)((val >> 4) & 0xFFU);
      m->LastRdata = m->Sdam[addr];
    }
    return;
  }
  if (pa >= BF_SPMI_CHNLS_BASE && pa < BF_SPMI_CHNLS_BASE + 64U * BF_SPMI_CHNL_STRIDE) {
    uint64_t off = (pa - BF_SPMI_CHNLS_BASE) % BF_SPMI_CHNL_STRIDE;
    if (off == BF_SPMI_WDATA0) {
      m->LastWdata = val;
    } else if (off == BF_SPMI_CMD) {
      uint8_t addr = (uint8_t)((val >> 4) & 0xFFU);
      if (!m->CorruptVerify) {
        m->Sdam[addr] = (uint8_t)(m->LastWdata & 0xFFU);
      }
    }
  }
}

static void test_bootflag(void) {
  MOCK_SPMI m;
  memset(&m, 0, sizeof(m));
  m.Version = 0x70010000U;
  m.Apids = 32U;
  m.ApidMap[5] = (BF_SDAM_PPID << 8) | 1U;
  m.CnfgOwner[5] = 2U; /* non-EE0 first */
  m.ApidMap[12] = (BF_SDAM_PPID << 8) | 1U;
  m.CnfgOwner[12] = 0U; /* EE0 owns APID 12 -> must prefer APID 12 */

  BF_IO io = { &m, mock_rd32, mock_wr32 };
  BF_SDAM_INFO info;
  uint8_t before = 0xFF, after = 0xFF;

  /* 1. Baseline 0x00 -> BfSetOnceAndroid writes 0xA1 and verifies */
  assert(BfSetOnceAndroid(&io, 0, &info, &before, &after) == BF_OK);
  assert(info.Apid == 12 && info.Owner == 0 && before == 0x00 && after == 0xA1);
  assert(m.Sdam[BF_FLAG_CELL] == 0xA1);

  /* 2. Consume ONCE_ANDROID -> BootAndroid=1, clears cell back to 0x00 */
  int boot_android = -1;
  uint8_t flag_before = 0;
  assert(BfConsumeOnBoot(&io, 0, &boot_android, &flag_before) == BF_OK);
  assert(boot_android == 1 && flag_before == 0xA1 && m.Sdam[BF_FLAG_CELL] == 0x00);

  /* 3. Subsequent boot on 0x00 -> BootAndroid=0 (macOS) */
  assert(BfConsumeOnBoot(&io, 0, &boot_android, &flag_before) == BF_OK);
  assert(boot_android == 0 && flag_before == 0x00);

  /* 4. DEFAULT_ANDROID (0xA4) preserved when setting/consuming ONCE_MACOS or ONCE_ANDROID */
  m.Sdam[BF_FLAG_CELL] = BF_MAGIC_VAL | BF_DEFAULT_ANDROID; /* 0xA4 */
  assert(BfSetOnceAndroid(&io, 0, &info, &before, &after) == BF_OK);
  assert(after == 0xA5);
  assert(BfConsumeOnBoot(&io, 0, &boot_android, &flag_before) == BF_OK);
  assert(boot_android == 1 && m.Sdam[BF_FLAG_CELL] == 0xA4);
  m.Sdam[BF_FLAG_CELL] = BF_MAGIC_VAL | BF_DEFAULT_ANDROID | BF_ONCE_MACOS; /* 0xA6 */
  assert(BfConsumeOnBoot(&io, 0, &boot_android, &flag_before) == BF_OK);
  assert(boot_android == 0 && m.Sdam[BF_FLAG_CELL] == 0xA4);

  /* 5. Foreign byte in 0x49 (e.g. 0x55) MUST be refused by BfSetOnceAndroid and default macOS on boot */
  m.Sdam[BF_FLAG_CELL] = 0x55;
  assert(BfSetOnceAndroid(&io, 0, &info, &before, &after) == BF_ERR_FOREIGN_BYTE);
  assert(m.Sdam[BF_FLAG_CELL] == 0x55);
  assert(BfConsumeOnBoot(&io, 0, &boot_android, &flag_before) == BF_OK);
  assert(boot_android == 0 && m.Sdam[BF_FLAG_CELL] == 0x55);

  /* 6. Fastboot reboot cell 0x48 preserves bit 0 and writes 2<<1 = 0x04 */
  m.Sdam[BF_REBOOT_CELL] = 0x01;
  assert(BfSetFastboot(&io, 0, &info, &before, &after) == BF_OK);
  assert(before == 0x01 && after == 0x05 && m.Sdam[BF_REBOOT_CELL] == 0x05);

  /* 6b. Clear reboot reason preserves bit 0 (0x05 -> 0x01) and clears 0x04 -> 0x00 */
  assert(BfClearRebootReason(&io, 0, &info, &before, &after) == BF_OK);
  assert(before == 0x05 && after == 0x01 && m.Sdam[BF_REBOOT_CELL] == 0x01);
  m.Sdam[BF_REBOOT_CELL] = 0x04;
  assert(BfClearRebootReason(&io, 0, &info, &before, &after) == BF_OK);
  assert(before == 0x04 && after == 0x00 && m.Sdam[BF_REBOOT_CELL] == 0x00);

  /* 7. Readback mismatch caught (both SetOnceAndroid and ClearRebootReason) */
  m.Sdam[BF_FLAG_CELL] = 0x00;
  m.CorruptVerify = 1;
  assert(BfSetOnceAndroid(&io, 0, &info, &before, &after) == BF_ERR_VERIFY);
  m.Sdam[BF_REBOOT_CELL] = 0x04;
  assert(BfClearRebootReason(&io, 0, &info, &before, &after) == BF_ERR_VERIFY);
  m.CorruptVerify = 0;

  /* 8. Wrong EE owner refused */
  m.CnfgOwner[12] = 3U;
  assert(BfSetOnceAndroid(&io, 0, &info, &before, &after) == BF_ERR_NOT_OWNER);
}

/* ---------------- Synthetic DTB builder for selector_fdt.h tests ---------------- */
static size_t build_test_fdt(uint8_t *buf, const char *bootargs, int cells64) {
  uint8_t strings[128];
  size_t s_off = 0;
  uint32_t off_bootargs = (uint32_t)s_off; memcpy(strings + s_off, "bootargs", 9); s_off += 9;
  uint32_t off_istart   = (uint32_t)s_off; memcpy(strings + s_off, "linux,initrd-start", 19); s_off += 19;
  uint32_t off_iend     = (uint32_t)s_off; memcpy(strings + s_off, "linux,initrd-end", 17); s_off += 17;

  uint8_t st[512];
  size_t p = 0;
  /* Root node "" */
  SelPutBe32(st + p, FDT_BEGIN_NODE); p += 4;
  SelPutBe32(st + p, 0); p += 4;
  /* Subnode "chosen" */
  SelPutBe32(st + p, FDT_BEGIN_NODE); p += 4;
  memcpy(st + p, "chosen\0\0", 8); p += 8;

  /* bootargs */
  uint32_t blen = (uint32_t)strlen(bootargs) + 1U;
  SelPutBe32(st + p, FDT_PROP); p += 4;
  SelPutBe32(st + p, blen); p += 4;
  SelPutBe32(st + p, off_bootargs); p += 4;
  memset(st + p, 0, (blen + 3U) & ~3U);
  memcpy(st + p, bootargs, blen);
  p += (blen + 3U) & ~3U;

  /* linux,initrd-start & end */
  uint32_t ilen = cells64 ? 8U : 4U;
  SelPutBe32(st + p, FDT_PROP); p += 4;
  SelPutBe32(st + p, ilen); p += 4;
  SelPutBe32(st + p, off_istart); p += 4;
  if (cells64) SelPutBe64(st + p, 0x90000000ULL); else SelPutBe32(st + p, 0x90000000U);
  p += ilen;

  SelPutBe32(st + p, FDT_PROP); p += 4;
  SelPutBe32(st + p, ilen); p += 4;
  SelPutBe32(st + p, off_iend); p += 4;
  if (cells64) SelPutBe64(st + p, 0x91000000ULL); else SelPutBe32(st + p, 0x91000000U);
  p += ilen;

  SelPutBe32(st + p, FDT_END_NODE); p += 4;
  SelPutBe32(st + p, FDT_END_NODE); p += 4;
  SelPutBe32(st + p, FDT_END); p += 4;

  uint32_t off_rsv = 40U;
  uint32_t off_st  = 56U;
  uint32_t off_str = off_st + (uint32_t)p;
  uint32_t total   = off_str + (uint32_t)s_off;
  memset(buf, 0, total);
  SelPutBe32(buf + 0, FDT_MAGIC);
  SelPutBe32(buf + 4, total);
  SelPutBe32(buf + 8, off_st);
  SelPutBe32(buf + 12, off_str);
  SelPutBe32(buf + 16, off_rsv);
  SelPutBe32(buf + 20, 17U);
  SelPutBe32(buf + 24, 16U);
  SelPutBe32(buf + 32, (uint32_t)s_off);
  SelPutBe32(buf + 36, (uint32_t)p);
  memcpy(buf + off_st, st, p);
  memcpy(buf + off_str, strings, s_off);
  return total;
}

static void test_selector_fdt(void) {
  uint8_t dtb[1024];
  SEL_FDT_INFO info;

  /* 1. Normal bootargs (including substring "crash_recovery" which MUST NOT trigger AndroidOnly) */
  build_test_fdt(dtb, "console=ttyMSM0 androidboot.slot_suffix=_a crash_recovery=1", 0);
  SelFdtInspect(dtb, &info);
  assert(info.Valid && !info.AndroidOnly);
  assert(info.InitrdStartVal != NULL && info.InitrdStartLen == 4);
  assert(info.InitrdEndVal != NULL && info.InitrdEndLen == 4);

  /* 2. In-place 32-bit initrd patch */
  assert(SelFdtPatchInitrd(&info, 0xAB105000ULL, 0xAF3AA000ULL) == 1);
  assert(SelBe32(info.InitrdStartVal) == 0xAB105000U);
  assert(SelBe32(info.InitrdEndVal) == 0xAF3AA000U);
  /* 32-bit overflow rejected */
  assert(SelFdtPatchInitrd(&info, 0x100000000ULL, 0x101000000ULL) == 0);

  /* 3. In-place 64-bit initrd patch */
  build_test_fdt(dtb, "androidboot.hardware=qcom", 1);
  SelFdtInspect(dtb, &info);
  assert(info.Valid && !info.AndroidOnly && info.InitrdStartLen == 8 && info.InitrdEndLen == 8);
  assert(SelFdtPatchInitrd(&info, 0x880000000ULL, 0x884200000ULL) == 1);
  assert(SelBe32(info.InitrdStartVal) == 0x8U && SelBe32(info.InitrdStartVal + 4) == 0x80000000U);
  assert(SelBe32(info.InitrdEndVal) == 0x8U && SelBe32(info.InitrdEndVal + 4) == 0x84200000U);

  /* 4. Charger / poweroff_cg / recovery auto-fallback */
  const char *android_cases[] = {
    "console=ttyMSM0 androidboot.mode=charger",
    "androidboot.mode=poweroff_cg slot=_a",
    "androidboot.mode=recovery",
    "bootmode=recovery quiet",
    "quiet recovery",
  };
  for (size_t i = 0; i < sizeof(android_cases) / sizeof(android_cases[0]); i++) {
    build_test_fdt(dtb, android_cases[i], 0);
    SelFdtInspect(dtb, &info);
    assert(info.Valid && info.AndroidOnly);
  }

  /* 5. Corrupt magic rejected cleanly */
  dtb[0] = 0x00;
  SelFdtInspect(dtb, &info);
  assert(!info.Valid);
}

int main(void) {
  test_bootflag();
  test_selector_fdt();
  printf("dualboot_selector_host_test: ALL SUITES PASS (bootflag 8/8 + selector_fdt 5/5)\n");
  return 0;
}
