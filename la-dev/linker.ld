OUTPUT_ARCH(loongarch)
ENTRY(_start)

SECTIONS
{
    . = 0x200000;
    .text.start : { *(.text.start) }

    . = 0x201000;
    .text.trap : { *(.text.trap) }

    . = 0x202000;
    .text.tlbr : { *(.text.tlbr) }

    . = 0x203000;
    .text : { *(.text .text.*) }

    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .got : { *(.got) *(.got.*) }

    . = ALIGN(8);
    __bss_start = .;
    .bss : { *(.bss .bss.*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    kernel_end = .;

    /* 内嵌用户 ELF：固定 3MB，避开 QEMU 的 boot_info(0-1MB) 和 FDT(1-2MB) */
    . = 0x300000;
    .userbin : { *(.userbin) }
}
