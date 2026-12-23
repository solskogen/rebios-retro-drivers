ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5); /* PF_R | PF_X */
    data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

SECTIONS
{
    . = 1M;
    .multiboot : { KEEP(*(.multiboot)) } :text
    .text   ALIGN(16) : { *(.text*) } :text
    .rodata ALIGN(16) : { *(.rodata*) } :text
    . = ALIGN(4096);
    .data   ALIGN(16) : { *(.data*) } :data
    .bss    ALIGN(16) : { *(COMMON) *(.bss*) } :data
    _kernel_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
