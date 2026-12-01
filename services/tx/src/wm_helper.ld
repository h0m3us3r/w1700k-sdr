ENTRY(wm_helper)
MEMORY { SRAM (rwx) : ORIGIN = 0x0090d000, LENGTH = 1024 }
SECTIONS {
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.* .rodata .rodata.*)
    } > SRAM
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
