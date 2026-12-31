/* SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One flash region and one RAM region, at the addresses Cortex-M boards and QEMU's use. The
 * baremetal platform asks one thing of it: __libtracer_tp, the thread pointer of the image's one
 * copy of the thread_local objects, which board.cpp fills with the rest of .data and .bss.
 */
MEMORY
{
  FLASH (rx) : ORIGIN = 0x00000000, LENGTH = 256K
  RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 64K
}
ENTRY(reset)
_stack_top = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text .text*) *(.rodata .rodata*) } > FLASH
  .ARM.extab : { *(.ARM.extab*) } > FLASH
  .ARM.exidx : { __exidx_start = .; *(.ARM.exidx*) __exidx_end = .; } > FLASH
  .init_array : {
    __init_array_start = .;
    KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) .init_array))
    __init_array_end = .;
  } > FLASH
  .data : { _data = .; *(.data .data*) . = ALIGN(8); } > RAM AT> FLASH
  .tdata : ALIGN_WITH_INPUT { *(.tdata .tdata.*) . = ALIGN(4); _edata = .; } > RAM AT> FLASH
  .tbss (NOLOAD) : ALIGN(4) { *(.tbss .tbss.*) . = ALIGN(4); } > RAM
  /* .tbss takes no room of its own: this is where it lies. */
  .tbss_space (NOLOAD) : { _bss = .; . = . + SIZEOF(.tbss); } > RAM
  .bss (NOLOAD) : { *(.bss .bss* COMMON) . = ALIGN(4); _ebss = .; } > RAM
  _data_image = LOADADDR(.data);
  /* The ABI's 8 bytes before the first object, or its alignment when that is larger. */
  __libtracer_tp = ADDR(.tdata) - MAX(8, MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)));
  end = .;
  ASSERT(_stack_top - end >= 4K, "RAM is full")
}
