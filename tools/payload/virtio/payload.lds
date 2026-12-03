/* tools/payload/virtio/payload.lds — 链接到 64 MiB，位置的理由见 lib.h。
 * 分成只读可执行和可写两段，ld 不会对 RWX 段报警告 */
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
    . = 0x04000000;
    .text   : { *(.text.start) *(.text .text.*) *(.rodata .rodata.*) } :text
    . = ALIGN(4096);
    .data   : { *(.data .data.*) } :data
    .bss    : { *(.bss .bss.*) *(COMMON) } :data
    /DISCARD/ : { *(.comment) *(.eh_frame) *(.note .note.*) }
}
