/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Zero-relocation AArch64 pre-boot dual-boot selector entry for Xiaomi MIX Fold 3 (babylon).
 *
 * Layout at selector base (patched branch target from ARM64 kernel header code1 @ +0x4):
 *   +0x00: b _sel_entry
 *   +0x04: uint32 magic              = 0x314C5342 ("BSL1")
 *   +0x08: uint32 orig_code1         = original HyperOS kernel code1 instruction
 *   +0x0C: uint32 orig_image_size    = original HyperOS kernel ARM64 image_size
 *   +0x10: uint64 selector_offset    = offset of selector from start of boot.kernel
 *   +0x18: uint64 uefi_rel_offset    = offset of BootShim+UEFI from selector base
 *   +0x20: uint64 ramdisk_rel_offset = offset of UNXNFAT1 ramdisk from selector base
 *   +0x28: uint64 ramdisk_size       = exact byte length of UNXNFAT1 ramdisk
 *   +0x30: uint64 orig_kernel_size   = exact byte length of original stock HyperOS kernel
 *   +0x38: uint64 flags              = reserved (0)
 *
 * Strictly preserves x0..x3, sp, and DAIF across fallback to stock HyperOS.
 */

.section .text.head, "ax"
.global _sel_head
.global _sel_entry
.extern selector_main

_sel_head:
    b       _sel_entry              /* +0x00 */
    .word   0x314C5342              /* +0x04: "BSL1" */
    .word   0                       /* +0x08: orig_code1 (filled by packer) */
    .word   0                       /* +0x0C: orig_image_size (filled by packer) */
    .quad   0                       /* +0x10: selector_offset (filled by packer) */
    .quad   0                       /* +0x18: uefi_rel_offset (filled by packer) */
    .quad   0                       /* +0x20: ramdisk_rel_offset (filled by packer) */
    .quad   0                       /* +0x28: ramdisk_size (filled by packer) */
    .quad   0                       /* +0x30: orig_kernel_size (filled by packer) */
    .quad   0                       /* +0x38: flags */

_sel_entry:
    /*
     * Fast pre-check using ONLY x9..x16 (x0..x3, sp, DAIF untouched!):
     * Require EL1 (CurrentEL == 0x4) and MMU disabled (SCTLR_EL1.M == 0).
     * Otherwise immediately fall back to original stock HyperOS kernel entry.
     */
    mrs     x9, CurrentEL
    and     x9, x9, #0xC
    cmp     x9, #0x4
    b.ne    _sel_fallback_hyperos

    mrs     x9, sctlr_el1
    tbnz    x9, #0, _sel_fallback_hyperos

    /* Switch to private 4 KiB stack inside the selector image, preserving caller sp in x19. */
    adr     x9, _sel_stack_top
    mov     x10, sp
    mov     sp, x9
    stp     x0, x1, [sp, #-96]!
    stp     x2, x3, [sp, #16]
    stp     x10, x19, [sp, #32]
    stp     x20, x21, [sp, #48]
    stp     x22, x23, [sp, #64]
    stp     x29, x30, [sp, #80]

    /* Call C selector_main(x0 = fdt_pa, x1 = &_sel_head, x2 = sel_base_pa) -> target_pa in x0 */
    adr     x1, _sel_head
    mov     x2, x1
    bl      selector_main
    mov     x16, x0

    /* Restore x0..x3, callee-saved regs, and original caller sp */
    ldp     x29, x30, [sp, #80]
    ldp     x22, x23, [sp, #64]
    ldp     x20, x21, [sp, #48]
    ldp     x10, x19, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp], #96
    mov     sp, x10

    dsb     sy
    isb
    br      x16

_sel_fallback_hyperos:
    /* Compute orig_entry = (sel_base - selector_offset) + 4 + sign_ext26(orig_code1) * 4 */
    adr     x9, _sel_head
    ldr     x10, [x9, #0x10]        /* selector_offset */
    sub     x11, x9, x10            /* kernel_base */
    ldr     w12, [x9, #0x08]        /* orig_code1 (AArch64 B imm26) */
    sbfx    x12, x12, #0, #26       /* sign-extend imm26 */
    add     x11, x11, #4
    add     x16, x11, x12, lsl #2
    dsb     sy
    isb
    br      x16

.section .bss.stack, "aw"
.align 12
_sel_stack_bottom:
    .space  4096
_sel_stack_top:
