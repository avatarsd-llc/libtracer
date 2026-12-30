/* SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The one-region image layout both chips of this compile-only project link with; memory.ld, in the
 * family's folder, names the regions. The symbols are the ones ST's startup file reads.
 */
INCLUDE memory.ld
ENTRY(Reset_Handler)
_estack = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
  .isr_vector : { KEEP(*(.isr_vector)) } > FLASH
  .text : {
    *(.text .text*)
    *(.rodata .rodata*)
    KEEP(*(.init)) KEEP(*(.fini))
    . = ALIGN(4);
    _etext = .;
  } > FLASH
  .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } > FLASH
  .ARM.exidx : { __exidx_start = .; *(.ARM.exidx*) __exidx_end = .; } > FLASH
  .preinit_array : { __preinit_array_start = .; KEEP(*(.preinit_array*)) __preinit_array_end = .; } > FLASH
  .init_array : {
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array*))
    __init_array_end = .;
  } > FLASH
  .fini_array : { __fini_array_start = .; KEEP(*(.fini_array*)) __fini_array_end = .; } > FLASH
  _sidata = LOADADDR(.data);
  /* .tdata follows .data in RAM and in flash, so the startup file's one copy loop fills both;
     ALIGN_WITH_INPUT keeps the gap before it the same in the two. */
  .data : { _sdata = .; *(.data .data*) . = ALIGN(8); } > RAM AT> FLASH
  .tdata : ALIGN_WITH_INPUT { *(.tdata .tdata.*) . = ALIGN(4); _edata = .; } > RAM AT> FLASH
  .tbss (NOLOAD) : ALIGN(4) { *(.tbss .tbss.*) . = ALIGN(4); } > RAM
  /* .tbss takes no room of its own: this is the image main() uses before the first task. */
  .tbss_space (NOLOAD) : { _sbss = .; . = . + SIZEOF(.tbss); } > RAM
  /* What libtracer_stm32_tls.h copies for each task, under picolibc's names. */
  __tdata_source = LOADADDR(.tdata);
  __tdata_size = SIZEOF(.tdata);
  __tls_base = ADDR(.tdata);
  __tls_size = ADDR(.tbss) + SIZEOF(.tbss) - ADDR(.tdata);
  __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss));
  __arm32_tls_tcb_offset = MAX(8, __tls_align);
  .bss (NOLOAD) : {
    __bss_start__ = .;
    *(.bss .bss* COMMON)
    . = ALIGN(4);
    _ebss = .; __bss_end__ = .;
  } > RAM
  end = .;
  _end = .;
  /* Room for the interrupt stack and newlib's own heap. */
  ASSERT(_estack - end >= 8K, "RAM is full")
}
