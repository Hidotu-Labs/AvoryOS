ENTRY(__kernel_vsyscall)

PHDRS
{
  text PT_LOAD FILEHDR PHDRS FLAGS(5);
  dynamic PT_DYNAMIC FLAGS(4);
  eh_frame_hdr PT_GNU_EH_FRAME FLAGS(4);
  stack PT_GNU_STACK FLAGS(6); /* without it libc assumes an executable stack */
}

SECTIONS
{
  . = SIZEOF_HEADERS;

  .hash           : { *(.hash) } :text
  .gnu.hash       : { *(.gnu.hash) } :text
  .dynsym         : { *(.dynsym) } :text
  .dynstr         : { *(.dynstr) } :text
  .gnu.version    : { *(.gnu.version) } :text
  .gnu.version_d  : { *(.gnu.version_d) } :text
  .dynamic        : { *(.dynamic) } :text :dynamic
  .rodata         : { *(.rodata*) } :text
  .eh_frame_hdr   : { *(.eh_frame_hdr) } :text :eh_frame_hdr
  .eh_frame       : { KEEP(*(.eh_frame)) } :text
  .text           : { *(.text*) } :text
  /* The clock data starts here. */
  ASSERT(. <= 0xE00, "32-bit vDSO is too large")
  /DISCARD/       : { *(.note*) *(.comment*) *(.got*) *(.data*) *(.bss*) }
}
