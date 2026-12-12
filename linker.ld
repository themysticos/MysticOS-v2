ENTRY(_start)

SECTIONS
{
    . = 0x10000;
    /* Multiboot1-заголовок ОБЯЗАН быть в первых 8 КБ образа и в LOAD-сегменте. */
    .multiboot : { *(.multiboot) }
    .text : { *(.text) }
    .rodata : { *(.rodata*) }
    .data : { *(.data) }
    __bss_start = .;
    .bss  : { *(.bss)  *(COMMON) }
    __bss_end = .;
}
