ENTRY(_start)
PHDRS {
    text PT_LOAD FILEHDR PHDRS FLAGS(5);
    data PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC FLAGS(6);
}
SECTIONS {
    . = SIZEOF_HEADERS;
    .text : { *(.text .text.*) *(.rodata .rodata.*) } :text
    .dynsym : { *(.dynsym) } :text
    .dynstr : { *(.dynstr) } :text
    .gnu.hash : { *(.gnu.hash) } :text
    .hash : { *(.hash) } :text
    . = ALIGN(4096);
    .dynamic : { *(.dynamic) } :data :dynamic
}
