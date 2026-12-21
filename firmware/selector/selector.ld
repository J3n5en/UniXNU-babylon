/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(_sel_head)

SECTIONS
{
    . = 0x0;
    .text : {
        KEEP(*(.text.head))
        *(.text .text.*)
    }
    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    }
    .data : ALIGN(16) {
        *(.data .data.*)
    }
    .bss : ALIGN(4096) {
        *(.bss.stack)
        *(.bss .bss.* COMMON)
    }
    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note*)
    }
}
