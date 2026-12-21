/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Zero-relocation AArch64 pre-boot dual-boot selector for Xiaomi MIX Fold 3 (babylon).
 *
 * Decision tree (zero UFS, zero SMMU, pure SPMI SDAM 0x071:0x49):
 *   1. Non-EL1 / MMU-on -> fallback to stock HyperOS (handled in selector_entry.S)
 *   2. Invalid FDT or charger/poweroff_cg/recovery bootargs -> stock HyperOS
 *   3. Vol-Up held (PM8550 GPIO6 PPID 0x18D active-low) -> stock HyperOS
 *   4. Vol-Down held (PMK8550 PON PPID 0x013 bit 6) -> write SDAM 0x7148=0x04 + PSCI SYSTEM_RESET -> Fastboot
 *   5. SDAM 0x071:0x49 dual-boot flag (BootFlag.h):
 *        - ONCE_ANDROID (0xA1): consume flag -> stock HyperOS
 *        - ONCE_MACOS   (0xA2): consume flag -> UEFI (macOS)
 *        - DEFAULT_ANDROID (0xA4): -> stock HyperOS
 *        - 0x00 / default -> UEFI (macOS)
 *   6. When booting UEFI (macOS):
 *        - Patch FDT /chosen/linux,initrd-{start,end} in-place to embedded UNXNFAT1 ramdisk
 *        - Write UNXNRDK1 mailbox at 0xA70FF000
 *        - Clean modified cache lines + cont_splash PoC barrier -> branch to BootShim + SILICIUM_UEFI.fd
 */

#define UNIXNU_SELECTOR_BUILD 1
#include <stdint.h>
#include "selector_fdt.h"
#include "bootflag.h"

#define SEL_PPID_PON         0x013U
#define SEL_PPID_GPIO6       0x18DU
#define SEL_REG_RT_STS       0x10U
#define SEL_PON_RESIN_BIT    (1U << 6)  /* Volume Down (active high) */

#define SEL_MAILBOX_PA       0xA70FF000ULL
#define SEL_MAILBOX_MAGIC    0x314B44524E584E55ULL  /* "UNXNRDK1" */
#define SEL_PSCI_SYS_RESET   0x84000009ULL

typedef struct {
  uint32_t  BranchInsn;
  uint32_t  Magic;
  uint32_t  OrigCode1;
  uint32_t  OrigImageSize;
  uint64_t  SelectorOffset;
  uint64_t  UefiRelOffset;
  uint64_t  RamdiskRelOffset;
  uint64_t  RamdiskSize;
  uint64_t  OrigKernelSize;
  uint64_t  Flags;
} SEL_HEADER;

static uint32_t
SelMmioRd32 (
  void      *Ctx,
  uint64_t  PhysAddr
  )
{
  uint32_t  Val;

  (void)Ctx;
  __asm__ volatile ("ldr %w0, [%1]" : "=r" (Val) : "r" (PhysAddr) : "memory");
  __asm__ volatile ("dmb sy" ::: "memory");
  return Val;
}

static void
SelMmioWr32 (
  void      *Ctx,
  uint64_t  PhysAddr,
  uint32_t  Value
  )
{
  (void)Ctx;
  __asm__ volatile ("dmb sy" ::: "memory");
  __asm__ volatile ("str %w0, [%1]" :: "r" (Value), "r" (PhysAddr) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void
SelCacheClean (
  uint64_t  Addr,
  uint64_t  Bytes
  )
{
  uint64_t  Ctr;
  uint64_t  Line;
  uint64_t  Cur;
  uint64_t  End;

  __asm__ volatile ("mrs %0, ctr_el0" : "=r" (Ctr));
  Line = 4ULL << ((Ctr >> 16) & 0xFU);
  if ((Line < 16ULL) || (Line > 256ULL)) {
    Line = 64ULL;
  }

  Cur = Addr & ~(Line - 1ULL);
  End = (Addr + Bytes + Line - 1ULL) & ~(Line - 1ULL);
  while (Cur < End) {
    __asm__ volatile ("dc civac, %0" :: "r" (Cur) : "memory");
    Cur += Line;
  }

  __asm__ volatile ("dsb sy; isb" ::: "memory");
}

static void
SelPsciSystemReset (
  void
  )
{
  register uint64_t  X0 __asm__ ("x0") = SEL_PSCI_SYS_RESET;
  register uint64_t  X1 __asm__ ("x1") = 0;
  register uint64_t  X2 __asm__ ("x2") = 0;
  register uint64_t  X3 __asm__ ("x3") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17"
  );
}

static uint64_t
SelOrigHyperOsEntry (
  const SEL_HEADER  *Hdr,
  uint64_t          SelBase
  )
{
  uint64_t  KernelBase = SelBase - Hdr->SelectorOffset;
  int64_t   Imm26      = (int64_t)((int32_t)(Hdr->OrigCode1 << 6) >> 6);

  return KernelBase + 4ULL + (uint64_t)(Imm26 * 4);
}

static int
SelSampleKeys (
  const BF_IO  *Io,
  int          *VolUpOut,
  int          *VolDownOut
  )
{
  BF_SDAM_INFO  PonInfo;
  BF_SDAM_INFO  GpioInfo;
  uint8_t       Val = 0U;

  *VolUpOut   = 0;
  *VolDownOut = 0;

  if (BfFindPpid (Io, BF_EE_APPS, SEL_PPID_PON, &PonInfo) == BF_OK) {
    if (BfRead8 (Io, BF_EE_APPS, PonInfo.Apid, SEL_REG_RT_STS, &Val) == BF_OK) {
      if ((Val & SEL_PON_RESIN_BIT) != 0U) {
        *VolDownOut = 1;
      }
    }
  }

  if (BfFindPpid (Io, BF_EE_APPS, SEL_PPID_GPIO6, &GpioInfo) == BF_OK) {
    if (BfRead8 (Io, BF_EE_APPS, GpioInfo.Apid, SEL_REG_RT_STS, &Val) == BF_OK) {
      if ((Val & 1U) == 0U) {
        *VolUpOut = 1; /* Active low */
      }
    }
  }

  return 0;
}

uint64_t
selector_main (
  uint64_t          FdtPa,
  const SEL_HEADER  *Hdr,
  uint64_t          SelBase
  )
{
  uint64_t      HyperOsEntry = SelOrigHyperOsEntry (Hdr, SelBase);
  uint64_t      UefiEntry    = SelBase + Hdr->UefiRelOffset;
  uint64_t      RamdiskPa    = SelBase + Hdr->RamdiskRelOffset;
  uint64_t      RamdiskSize  = Hdr->RamdiskSize;
  SEL_FDT_INFO  FdtInfo;
  BF_IO         Io;
  int           VolUp        = 0;
  int           VolDown      = 0;
  int           BootAndroid  = 0;
  uint8_t       FlagVal      = 0U;

  /* 1. FDT sanity + charger / recovery auto-fallback to HyperOS */
  SelFdtInspect ((uint8_t *)(uintptr_t)FdtPa, &FdtInfo);
  if (!FdtInfo.Valid || FdtInfo.AndroidOnly) {
    return HyperOsEntry;
  }

  Io.Ctx  = (void *)0;
  Io.Rd32 = SelMmioRd32;
  Io.Wr32 = SelMmioWr32;

  /* 2. Hardware key override via SPMI PMIC Arbiter v7 */
  (void)SelSampleKeys (&Io, &VolUp, &VolDown);
  if (VolUp) {
    return HyperOsEntry;
  }

  if (VolDown) {
    if (BfSetFastboot (&Io, BF_EE_APPS, (BF_SDAM_INFO *)0, (uint8_t *)0, (uint8_t *)0) == BF_OK) {
      SelPsciSystemReset ();
    }
    /* If PSCI reset ever returns, fall back safely to HyperOS */
    return HyperOsEntry;
  }

  /* 3. SDAM 0x071:0x49 dual-boot flag (consumes ONCE_ANDROID / ONCE_MACOS) */
  if ((BfConsumeOnBoot (&Io, BF_EE_APPS, &BootAndroid, &FlagVal) == BF_OK) && (BootAndroid != 0)) {
    return HyperOsEntry;
  }

  /* 4. Boot UEFI (macOS): pass embedded UNXNFAT1 ramdisk via both FDT & 0xA70FF000 mailbox */
  if (RamdiskSize > 0ULL) {
    volatile uint64_t  *Mailbox = (volatile uint64_t *)(uintptr_t)SEL_MAILBOX_PA;

    if (SelFdtPatchInitrd (&FdtInfo, RamdiskPa, RamdiskPa + RamdiskSize)) {
      SelCacheClean ((uint64_t)(uintptr_t)FdtInfo.InitrdStartVal, 16ULL);
      SelCacheClean ((uint64_t)(uintptr_t)FdtInfo.InitrdEndVal, 16ULL);
    }

    Mailbox[0] = SEL_MAILBOX_MAGIC;
    Mailbox[1] = RamdiskPa;
    Mailbox[2] = RamdiskSize;
    SelCacheClean (SEL_MAILBOX_PA, 64ULL);
  }

  __asm__ volatile ("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
  return UefiEntry;
}
