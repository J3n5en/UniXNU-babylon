/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Minimal freestanding Flattened Device Tree (FDT) inspection and in-place
 * /chosen/linux,initrd-{start,end} patching for babylon-selector.
 *
 * Zero libc dependencies; host-testable under ASan+UBSan.
 */
#ifndef BABYLON_SELECTOR_FDT_H_
#define BABYLON_SELECTOR_FDT_H_

#include <stdint.h>
#include <stddef.h>

#define FDT_MAGIC       0xD00DFEEDU
#define FDT_BEGIN_NODE  0x00000001U
#define FDT_END_NODE    0x00000002U
#define FDT_PROP        0x00000003U
#define FDT_NOP         0x00000004U
#define FDT_END         0x00000009U

static inline uint32_t
SelBe32 (
  const uint8_t  *P
  )
{
  return ((uint32_t)P[0] << 24) |
         ((uint32_t)P[1] << 16) |
         ((uint32_t)P[2] << 8) |
         ((uint32_t)P[3]);
}

static inline void
SelPutBe32 (
  uint8_t   *P,
  uint32_t  V
  )
{
  P[0] = (uint8_t)(V >> 24);
  P[1] = (uint8_t)(V >> 16);
  P[2] = (uint8_t)(V >> 8);
  P[3] = (uint8_t)V;
}

static inline void
SelPutBe64 (
  uint8_t   *P,
  uint64_t  V
  )
{
  SelPutBe32 (P, (uint32_t)(V >> 32));
  SelPutBe32 (P + 4, (uint32_t)V);
}

static inline int
SelStrEq (
  const char  *A,
  const char  *B
  )
{
  while ((*A != '\0') && (*B != '\0')) {
    if (*A != *B) {
      return 0;
    }
    A++;
    B++;
  }
  return (*A == '\0') && (*B == '\0');
}

/* Match exact whitespace-delimited token inside a NUL-terminated bootargs string. */
static inline int
SelBootargsHasToken (
  const char  *Args,
  uint32_t    MaxLen,
  const char  *Token
  )
{
  uint32_t  I = 0U;

  if ((Args == (const char *)0) || (Token == (const char *)0)) {
    return 0;
  }

  while ((I < MaxLen) && (Args[I] != '\0')) {
    uint32_t  Start;
    uint32_t  Len;
    uint32_t  J;

    while ((I < MaxLen) && ((Args[I] == ' ') || (Args[I] == '\t') || (Args[I] == '\r') || (Args[I] == '\n'))) {
      I++;
    }
    Start = I;
    while ((I < MaxLen) && (Args[I] != '\0') && (Args[I] != ' ') && (Args[I] != '\t') && (Args[I] != '\r') && (Args[I] != '\n')) {
      I++;
    }
    Len = I - Start;
    if (Len == 0U) {
      break;
    }

    J = 0U;
    while ((J < Len) && (Token[J] != '\0') && (Args[Start + J] == Token[J])) {
      J++;
    }
    if ((J == Len) && (Token[J] == '\0')) {
      return 1;
    }
  }

  return 0;
}

/* Substring match (e.g. "poweroff_cg" inside "androidboot.mode=poweroff_cg" or standalone). */
static inline int
SelBootargsContains (
  const char  *Args,
  uint32_t    MaxLen,
  const char  *Needle
  )
{
  uint32_t  I;
  uint32_t  NLen = 0U;

  if ((Args == (const char *)0) || (Needle == (const char *)0)) {
    return 0;
  }

  while (Needle[NLen] != '\0') {
    NLen++;
  }
  if (NLen == 0U) {
    return 0;
  }

  for (I = 0U; (I + NLen <= MaxLen) && (Args[I] != '\0'); I++) {
    uint32_t  J = 0U;
    while ((J < NLen) && (Args[I + J] != '\0') && (Args[I + J] == Needle[J])) {
      J++;
    }
    if (J == NLen) {
      return 1;
    }
  }

  return 0;
}

typedef struct {
  int         Valid;
  int         AndroidOnly;       /* 1 if charger / poweroff_cg / recovery detected */
  uint8_t     *InitrdStartVal;   /* In-place pointer inside FDT, or NULL */
  uint32_t    InitrdStartLen;    /* 4 or 8 */
  uint8_t     *InitrdEndVal;     /* In-place pointer inside FDT, or NULL */
  uint32_t    InitrdEndLen;      /* 4 or 8 */
  uint32_t    TotalSize;
} SEL_FDT_INFO;

static inline void
SelFdtInspect (
  uint8_t       *Fdt,
  SEL_FDT_INFO  *Out
  )
{
  uint32_t  TotalSize;
  uint32_t  OffStruct;
  uint32_t  OffStrings;
  uint32_t  SizeStruct;
  uint32_t  SizeStrings;
  uint32_t  Pos;
  uint32_t  EndStruct;
  int       Depth   = 0;
  int       InChosen = 0;

  Out->Valid          = 0;
  Out->AndroidOnly    = 0;
  Out->InitrdStartVal = (uint8_t *)0;
  Out->InitrdStartLen = 0U;
  Out->InitrdEndVal   = (uint8_t *)0;
  Out->InitrdEndLen   = 0U;
  Out->TotalSize      = 0U;

  if ((Fdt == (uint8_t *)0) || (((uintptr_t)Fdt & 3U) != 0U)) {
    return;
  }

  if (SelBe32 (Fdt + 0) != FDT_MAGIC) {
    return;
  }

  TotalSize   = SelBe32 (Fdt + 4);
  OffStruct   = SelBe32 (Fdt + 8);
  OffStrings  = SelBe32 (Fdt + 12);
  SizeStrings = SelBe32 (Fdt + 32);
  SizeStruct  = SelBe32 (Fdt + 36);

  if ((TotalSize < 40U) || (TotalSize > (8U * 1024U * 1024U)) ||
      (OffStruct < 40U) || (OffStruct >= TotalSize) || ((OffStruct & 3U) != 0U) ||
      (OffStrings >= TotalSize) ||
      (SizeStruct > TotalSize - OffStruct) ||
      (SizeStrings > TotalSize - OffStrings))
  {
    return;
  }

  Out->Valid     = 1;
  Out->TotalSize = TotalSize;
  Pos            = OffStruct;
  EndStruct      = OffStruct + SizeStruct;

  while (Pos + 4U <= EndStruct) {
    uint32_t  Tag = SelBe32 (Fdt + Pos);
    Pos += 4U;

    if (Tag == FDT_NOP) {
      continue;
    }

    if (Tag == FDT_END) {
      break;
    }

    if (Tag == FDT_BEGIN_NODE) {
      uint32_t    NameStart = Pos;
      const char  *Name     = (const char *)(Fdt + NameStart);
      while ((Pos < EndStruct) && (Fdt[Pos] != 0U)) {
        Pos++;
      }
      if (Pos >= EndStruct) {
        return;
      }
      Pos = (Pos + 4U) & ~3U; /* Skip NUL + align to 4 bytes */
      Depth++;
      if ((Depth == 2) && SelStrEq (Name, "chosen")) {
        InChosen = 1;
      }
      continue;
    }

    if (Tag == FDT_END_NODE) {
      if ((Depth == 2) && InChosen) {
        InChosen = 0;
      }
      if (Depth > 0) {
        Depth--;
      }
      continue;
    }

    if (Tag == FDT_PROP) {
      uint32_t  PropLen;
      uint32_t  NameOff;
      uint32_t  ValOff;

      if (Pos + 8U > EndStruct) {
        return;
      }
      PropLen = SelBe32 (Fdt + Pos);
      NameOff = SelBe32 (Fdt + Pos + 4U);
      Pos    += 8U;
      ValOff  = Pos;
      if ((PropLen > EndStruct - Pos) || (NameOff >= SizeStrings)) {
        return;
      }
      Pos = (Pos + PropLen + 3U) & ~3U;

      if (InChosen && (Depth == 2)) {
        const char  *PName = (const char *)(Fdt + OffStrings + NameOff);
        if (SelStrEq (PName, "bootargs")) {
          const char  *Args = (const char *)(Fdt + ValOff);
          if (SelBootargsContains (Args, PropLen, "poweroff_cg") ||
              SelBootargsHasToken (Args, PropLen, "androidboot.mode=charger") ||
              SelBootargsHasToken (Args, PropLen, "androidboot.mode=recovery") ||
              SelBootargsHasToken (Args, PropLen, "bootmode=recovery") ||
              SelBootargsHasToken (Args, PropLen, "recovery"))
          {
            Out->AndroidOnly = 1;
          }
        } else if (SelStrEq (PName, "linux,initrd-start") && ((PropLen == 4U) || (PropLen == 8U))) {
          Out->InitrdStartVal = Fdt + ValOff;
          Out->InitrdStartLen = PropLen;
        } else if (SelStrEq (PName, "linux,initrd-end") && ((PropLen == 4U) || (PropLen == 8U))) {
          Out->InitrdEndVal = Fdt + ValOff;
          Out->InitrdEndLen = PropLen;
        }
      }
      continue;
    }

    /* Unknown FDT token */
    return;
  }
}

/*
 * Patch /chosen/linux,initrd-start and linux,initrd-end in-place (zero resize).
 * Returns 1 if both properties were present and patched safely, 0 otherwise.
 */
static inline int
SelFdtPatchInitrd (
  const SEL_FDT_INFO  *Info,
  uint64_t            Start,
  uint64_t            End
  )
{
  if ((Info == (const SEL_FDT_INFO *)0) || !Info->Valid ||
      (Info->InitrdStartVal == (uint8_t *)0) || (Info->InitrdEndVal == (uint8_t *)0) ||
      (End <= Start))
  {
    return 0;
  }

  if ((Info->InitrdStartLen == 4U) && (Start > 0xFFFFFFFFULL)) {
    return 0;
  }
  if ((Info->InitrdEndLen == 4U) && (End > 0xFFFFFFFFULL)) {
    return 0;
  }

  if (Info->InitrdStartLen == 4U) {
    SelPutBe32 (Info->InitrdStartVal, (uint32_t)Start);
  } else {
    SelPutBe64 (Info->InitrdStartVal, Start);
  }

  if (Info->InitrdEndLen == 4U) {
    SelPutBe32 (Info->InitrdEndVal, (uint32_t)End);
  } else {
    SelPutBe64 (Info->InitrdEndVal, End);
  }

  return 1;
}

#endif /* BABYLON_SELECTOR_FDT_H_ */
