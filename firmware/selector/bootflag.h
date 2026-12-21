/** @file
  SM8550 SPMI PMIC Arbiter v7 dual-boot flag (SDAM 0x071:0x49) and fastboot
  reboot-reason (SDAM 0x071:0x48) protocol.

  Zero UFS / zero SMMU: pure register-callback implementation shared across
  UEFI (SpmiBootFlag.c), bare-metal AArch64 selector (selector.c), and host
  unit tests.

  Hardware register map (verified by BootResetCore.h & BoardClock.h on SM8550):
    SPMI Core   : 0x0C400000 (version, features, APID map +0x2000)
    SPMI Cnfg   : 0x0C42D000 (EE owner +4*apid)
    SPMI Obsrvr : 0x0C440000 (read channel +0x8000*EE + 0x20*APID)
    SPMI Chnls  : 0x0C500000 (write channel +0x1000*APID)
    EE          : 0 (APPS)
    PPID        : 0x071 (pmk8550@0:sdam@7100)
    Byte 0x48   : ABL reboot reason (bits 7:1, bootloader = 2 << 1 = 0x04)
    Byte 0x49   : Dual-boot flag (0x00 baseline, 0xA0 | bits when active)

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef UNIXNU_BOOT_FLAG_H_
#define UNIXNU_BOOT_FLAG_H_

#if defined (UNIXNU_HOST_TEST) || defined (UNIXNU_SELECTOR_BUILD)
#include <stdint.h>
typedef uint8_t   BF_U8;
typedef uint32_t  BF_U32;
typedef uint64_t  BF_U64;
#else
#include <Base.h>
typedef UINT8   BF_U8;
typedef UINT32  BF_U32;
typedef UINT64  BF_U64;
#endif

#define BF_SPMI_CORE_BASE     0x0C400000ULL
#define BF_SPMI_CNFG_BASE     0x0C42D000ULL
#define BF_SPMI_OBSRVR_BASE   0x0C440000ULL
#define BF_SPMI_CHNLS_BASE    0x0C500000ULL

#define BF_SPMI_V7_MIN        0x70000000U
#define BF_SPMI_V8_MIN        0x80000000U
#define BF_SPMI_FEATURES      0x04U
#define BF_SPMI_APIDS_MASK    0x7FFU
#define BF_SPMI_APID_MAP      0x2000U
#define BF_SPMI_OBS_EE_STRIDE 0x8000U
#define BF_SPMI_OBS_STRIDE    0x20U
#define BF_SPMI_CHNL_STRIDE   0x1000U

#define BF_SPMI_CMD           0x00U
#define BF_SPMI_STATUS        0x08U
#define BF_SPMI_WDATA0        0x10U
#define BF_SPMI_RDATA0        0x18U
#define BF_SPMI_OP_EXT_WRITEL 0U
#define BF_SPMI_OP_EXT_READL  1U
#define BF_SPMI_STATUS_DONE   (1U << 0)
#define BF_SPMI_STATUS_ERR    0x0EU
#define BF_SPMI_POLLS         100000U

#define BF_EE_APPS            0U
#define BF_SDAM_PPID          0x071U
#define BF_REBOOT_CELL        0x48U
#define BF_REBOOT_MASK        0xFEU
#define BF_REBOOT_SHIFT       1U
#define BF_REBOOT_BOOTLOADER  2U

#define BF_FLAG_CELL          0x49U
#define BF_MAGIC_MASK         0xF0U
#define BF_MAGIC_VAL          0xA0U
#define BF_ONCE_ANDROID       0x01U
#define BF_ONCE_MACOS         0x02U
#define BF_DEFAULT_ANDROID    0x04U
#define BF_VALID_BITS         0x07U

/* Status codes */
#define BF_OK                 0
#define BF_ERR_VERSION        1
#define BF_ERR_APIDS          2
#define BF_ERR_NOT_FOUND      3
#define BF_ERR_NOT_OWNER      4
#define BF_ERR_TIMEOUT        5
#define BF_ERR_ARB_STATUS     6
#define BF_ERR_FOREIGN_BYTE   7
#define BF_ERR_VERIFY         8

typedef struct {
  void    *Ctx;
  BF_U32  (*Rd32)(void *Ctx, BF_U64 PhysAddr);
  void    (*Wr32)(void *Ctx, BF_U64 PhysAddr, BF_U32 Value);
} BF_IO;

typedef struct {
  BF_U32  Version;
  BF_U32  Apids;
  int     Apid;
  int     Owner;
} BF_SDAM_INFO;

static inline BF_U32
BfCmdWord (
  BF_U8  Op,
  BF_U8  ByteAddr,
  BF_U8  ByteCountMinus1
  )
{
  return ((BF_U32)Op << 27) | ((BF_U32)ByteAddr << 4) | ((BF_U32)ByteCountMinus1 & 7U);
}

static inline int
BfIsOurs (
  BF_U8  Val
  )
{
  if (Val == 0x00U) {
    return 1;
  }

  return ((Val & BF_MAGIC_MASK) == BF_MAGIC_VAL) && ((Val & ~(BF_MAGIC_MASK | BF_VALID_BITS)) == 0U);
}

static inline int
BfFindPpid (
  const BF_IO   *Io,
  BF_U8         Ee,
  BF_U32        Ppid,
  BF_SDAM_INFO  *Info
  )
{
  BF_U32  I;

  Info->Version = Io->Rd32 (Io->Ctx, BF_SPMI_CORE_BASE + 0x00U);
  Info->Apids   = Io->Rd32 (Io->Ctx, BF_SPMI_CORE_BASE + BF_SPMI_FEATURES) & BF_SPMI_APIDS_MASK;
  Info->Apid    = -1;
  Info->Owner   = -1;

  if ((Info->Version < BF_SPMI_V7_MIN) || (Info->Version >= BF_SPMI_V8_MIN)) {
    return BF_ERR_VERSION;
  }

  if ((Info->Apids == 0U) || (Info->Apids > 1024U)) {
    return BF_ERR_APIDS;
  }

  for (I = 0U; I < Info->Apids; I++) {
    BF_U32  Map = Io->Rd32 (Io->Ctx, BF_SPMI_CORE_BASE + BF_SPMI_APID_MAP + 4ULL * I);
    int     Owner;

    if ((Map == 0U) || (((Map >> 8) & 0xFFFU) != Ppid)) {
      continue;
    }

    Owner = (int)(Io->Rd32 (Io->Ctx, BF_SPMI_CNFG_BASE + 4ULL * I) & 7U);
    if ((Info->Apid < 0) || (Owner == (int)Ee)) {
      Info->Apid  = (int)I;
      Info->Owner = Owner;
    }
  }

  return (Info->Apid < 0) ? BF_ERR_NOT_FOUND : BF_OK;
}

static inline int
BfPollStatus (
  const BF_IO  *Io,
  BF_U64       ChanBase
  )
{
  BF_U32  N;

  for (N = 0U; N < BF_SPMI_POLLS; N++) {
    BF_U32  St = Io->Rd32 (Io->Ctx, ChanBase + BF_SPMI_STATUS);
    if ((St & BF_SPMI_STATUS_DONE) != 0U) {
      return ((St & BF_SPMI_STATUS_ERR) != 0U) ? BF_ERR_ARB_STATUS : BF_OK;
    }
  }

  return BF_ERR_TIMEOUT;
}

static inline int
BfRead8 (
  const BF_IO  *Io,
  BF_U8        Ee,
  int          Apid,
  BF_U8        ByteAddr,
  BF_U8        *ValueOut
  )
{
  BF_U64  Ch = BF_SPMI_OBSRVR_BASE + (BF_U64)BF_SPMI_OBS_EE_STRIDE * Ee + (BF_U64)BF_SPMI_OBS_STRIDE * (BF_U32)Apid;
  int     Rc;

  Io->Wr32 (Io->Ctx, Ch + BF_SPMI_CMD, BfCmdWord (BF_SPMI_OP_EXT_READL, ByteAddr, 0U));
  Rc = BfPollStatus (Io, Ch);
  if (Rc != BF_OK) {
    return Rc;
  }

  *ValueOut = (BF_U8)Io->Rd32 (Io->Ctx, Ch + BF_SPMI_RDATA0);
  return BF_OK;
}

static inline int
BfWrite8 (
  const BF_IO  *Io,
  int          Apid,
  BF_U8        ByteAddr,
  BF_U8        Value
  )
{
  BF_U64  Ch = BF_SPMI_CHNLS_BASE + (BF_U64)BF_SPMI_CHNL_STRIDE * (BF_U32)Apid;

  Io->Wr32 (Io->Ctx, Ch + BF_SPMI_WDATA0, (BF_U32)Value);
  Io->Wr32 (Io->Ctx, Ch + BF_SPMI_CMD, BfCmdWord (BF_SPMI_OP_EXT_WRITEL, ByteAddr, 0U));
  return BfPollStatus (Io, Ch);
}

/*
 * Safely write ONCE_ANDROID (0xA1, preserving DEFAULT_ANDROID bit if set) to
 * SDAM 0x071:0x49. Refuses if the existing byte is neither 0x00 nor ours.
 */
static inline int
BfSetOnceAndroid (
  const BF_IO   *Io,
  BF_U8         Ee,
  BF_SDAM_INFO  *InfoOut,
  BF_U8         *BeforeOut,
  BF_U8         *AfterOut
  )
{
  BF_SDAM_INFO  Info;
  BF_U8         Before = 0U;
  BF_U8         After  = 0U;
  BF_U8         Next;
  int           Rc;

  Rc = BfFindPpid (Io, Ee, BF_SDAM_PPID, &Info);
  if (InfoOut != (BF_SDAM_INFO *)0) {
    *InfoOut = Info;
  }
  if (Rc != BF_OK) {
    return Rc;
  }

  if (Info.Owner != (int)Ee) {
    return BF_ERR_NOT_OWNER;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_FLAG_CELL, &Before);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (BeforeOut != (BF_U8 *)0) {
    *BeforeOut = Before;
  }

  if (!BfIsOurs (Before)) {
    return BF_ERR_FOREIGN_BYTE;
  }

  Next = (BF_U8)(BF_MAGIC_VAL | (Before & BF_DEFAULT_ANDROID) | BF_ONCE_ANDROID);
  Rc   = BfWrite8 (Io, Info.Apid, BF_FLAG_CELL, Next);
  if (Rc != BF_OK) {
    return Rc;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_FLAG_CELL, &After);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (AfterOut != (BF_U8 *)0) {
    *AfterOut = After;
  }

  return (After == Next) ? BF_OK : BF_ERR_VERIFY;
}

/*
 * Selector boot-time decision & one-shot flag consumption on SDAM 0x071:0x49.
 * Sets *BootAndroidOut = 1 for HyperOS, 0 for macOS (UEFI).
 */
static inline int
BfConsumeOnBoot (
  const BF_IO  *Io,
  BF_U8        Ee,
  int          *BootAndroidOut,
  BF_U8        *FlagBeforeOut
  )
{
  BF_SDAM_INFO  Info;
  BF_U8         Val = 0U;
  int           Rc;

  *BootAndroidOut = 0;
  Rc              = BfFindPpid (Io, Ee, BF_SDAM_PPID, &Info);
  if (Rc != BF_OK) {
    return Rc;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_FLAG_CELL, &Val);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (FlagBeforeOut != (BF_U8 *)0) {
    *FlagBeforeOut = Val;
  }

  if (!BfIsOurs (Val) || (Val == 0x00U)) {
    *BootAndroidOut = 0;
    return BF_OK;
  }

  if ((Val & BF_ONCE_ANDROID) != 0U) {
    BF_U8  Next = ((Val & BF_DEFAULT_ANDROID) != 0U) ? (BF_U8)(BF_MAGIC_VAL | BF_DEFAULT_ANDROID) : 0x00U;
    if (Info.Owner == (int)Ee) {
      (void)BfWrite8 (Io, Info.Apid, BF_FLAG_CELL, Next);
    }
    *BootAndroidOut = 1;
    return BF_OK;
  }

  if ((Val & BF_ONCE_MACOS) != 0U) {
    BF_U8  Next = ((Val & BF_DEFAULT_ANDROID) != 0U) ? (BF_U8)(BF_MAGIC_VAL | BF_DEFAULT_ANDROID) : 0x00U;
    if (Info.Owner == (int)Ee) {
      (void)BfWrite8 (Io, Info.Apid, BF_FLAG_CELL, Next);
    }
    *BootAndroidOut = 0;
    return BF_OK;
  }

  *BootAndroidOut = ((Val & BF_DEFAULT_ANDROID) != 0U) ? 1 : 0;
  return BF_OK;
}

/*
 * Write ABL reboot-reason "bootloader" (2 << 1 = 0x04, preserving bit 0) to
 * SDAM 0x071:0x48 and verify readback (identical to BootResetCore.h).
 */
static inline int
BfSetFastboot (
  const BF_IO   *Io,
  BF_U8         Ee,
  BF_SDAM_INFO  *InfoOut,
  BF_U8         *BeforeOut,
  BF_U8         *AfterOut
  )
{
  BF_SDAM_INFO  Info;
  BF_U8         Before = 0U;
  BF_U8         After  = 0U;
  BF_U8         Next;
  int           Rc;

  Rc = BfFindPpid (Io, Ee, BF_SDAM_PPID, &Info);
  if (InfoOut != (BF_SDAM_INFO *)0) {
    *InfoOut = Info;
  }
  if (Rc != BF_OK) {
    return Rc;
  }

  if (Info.Owner != (int)Ee) {
    return BF_ERR_NOT_OWNER;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_REBOOT_CELL, &Before);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (BeforeOut != (BF_U8 *)0) {
    *BeforeOut = Before;
  }

  Next = (BF_U8)((Before & (BF_U8)(~BF_REBOOT_MASK)) | (BF_REBOOT_BOOTLOADER << BF_REBOOT_SHIFT));
  Rc   = BfWrite8 (Io, Info.Apid, BF_REBOOT_CELL, Next);
  if (Rc != BF_OK) {
    return Rc;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_REBOOT_CELL, &After);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (AfterOut != (BF_U8 *)0) {
    *AfterOut = After;
  }

  return (After == Next) ? BF_OK : BF_ERR_VERIFY;
}

/*
 * Clear ABL reboot-reason bits 7:1 in SDAM 0x071:0x48 (preserving bit 0) and
 * verify readback. Needed because ShengPlatformSecLib BootGuard arms 0x04
 * (bootloader/fastboot) during SEC; without clearing it, EfiResetCold enters
 * fastboot instead of rebooting cleanly into HyperOS or normal Restart.
 */
static inline int
BfClearRebootReason (
  const BF_IO   *Io,
  BF_U8         Ee,
  BF_SDAM_INFO  *InfoOut,
  BF_U8         *BeforeOut,
  BF_U8         *AfterOut
  )
{
  BF_SDAM_INFO  Info;
  BF_U8         Before = 0U;
  BF_U8         After  = 0U;
  BF_U8         Next;
  int           Rc;

  Rc = BfFindPpid (Io, Ee, BF_SDAM_PPID, &Info);
  if (InfoOut != (BF_SDAM_INFO *)0) {
    *InfoOut = Info;
  }
  if (Rc != BF_OK) {
    return Rc;
  }

  if (Info.Owner != (int)Ee) {
    return BF_ERR_NOT_OWNER;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_REBOOT_CELL, &Before);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (BeforeOut != (BF_U8 *)0) {
    *BeforeOut = Before;
  }

  Next = (BF_U8)(Before & (BF_U8)(~BF_REBOOT_MASK));
  Rc   = BfWrite8 (Io, Info.Apid, BF_REBOOT_CELL, Next);
  if (Rc != BF_OK) {
    return Rc;
  }

  Rc = BfRead8 (Io, Ee, Info.Apid, BF_REBOOT_CELL, &After);
  if (Rc != BF_OK) {
    return Rc;
  }
  if (AfterOut != (BF_U8 *)0) {
    *AfterOut = After;
  }

  return (After == Next) ? BF_OK : BF_ERR_VERIFY;
}

#endif /* UNIXNU_BOOT_FLAG_H_ */
