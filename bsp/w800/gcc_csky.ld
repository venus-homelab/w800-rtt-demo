/*
 * Copyright (C) 2017 C-SKY Microsystems Co., Ltd. All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/******************************************************************************
 * @file     gcc_csky.h
 * @brief    csky linker file for PHOBOS
 * @version  V1.0
 * @date     02. June 2017
 ******************************************************************************/
MEMORY
{
	/* W800 (HH-SLNPT100)：launcher 方案——full 链到 ota 区（XIP 0x080131400），
	 * 由 app 区的 temp_rtt launcher 启动后跳转（bootloader 只认 app 区镜像）。
	 * 回 app 区布局：XIP ORIGIN 0x0800f400 LENGTH 0x1d0c00 */
	XIP    : ORIGIN = 0x0800f400 , LENGTH = 0x1d0c00   /* 2026-12-10 重链到 app 区基址：BootROM 拒跳疑因 vector/入口地址不在 app 区范围 */
	SRAM   : ORIGIN = 0x20000000 , LENGTH = 0x48000   /* on-chip SRAM 288KB */
}

PROVIDE (__StackTop = 0x20048000 - 0x8);
PROVIDE (Stack_Size = 0x1000);
/* 2026-12-11(修): 官方语义——._shared_ram_ 段为空，_sshram=_eshram=DRAM 起点
 * (0x20028000)。wm_heap_init 用 _eshram 重算 DRAM 堆：start=_eshram、
 * size=DRAM_LENGTH-(eshram-dram_base)-4。设 0x20028000 → wm_heap 独占
 * 0x20028000~0x20047FFC；smoke 里再覆写 wm_soc_memory[1].size=0x1F000-4
 * 收到 0x20046FF8，给主栈(0x20047000~0x20048000)留 4KB。
 * RTT 主堆(board.c)=__bss_end__~0x20028000，两堆分区不撞。 */
_sshram = 0x20028000 ;
_eshram = 0x20028000 ;
/* 2026-12-11: csky newlib 的 malloc 路径引用的堆边界（官方活链 malloc 被
 * GC 从未用到）。我们由 sdk_shim 提供 malloc→rt_malloc 替身，此处 PROVIDE
 * 仅兜底（万一 newlib 内部仍拉 malloc，区间与 RTT 主堆一致，不与 wm_heap
 * shared-heap 相碰）。 */
__heap_start = __bss_end__ ;
__heap_end   = 0x20040000 ;

REGION_ALIAS("REGION_TEXT",    XIP);
REGION_ALIAS("REGION_RODATA",  XIP);
REGION_ALIAS("REGION_CUSTOM1", SRAM);
REGION_ALIAS("REGION_CUSTOM2", SRAM);
REGION_ALIAS("REGION_DATA",    SRAM);
REGION_ALIAS("REGION_BSS",     SRAM);

ENTRY(Reset_Handler)
SECTIONS
{
 .vdata : {
  __vdata_start__ = . ;
  KEEP(*(.vdata))
  __vdata_end__ = . ;
 } > REGION_DATA
 .text : AT(ADDR(.text)){
  . = ALIGN(0x4) ;
  *(.vectors)
  __stext = . ;
  /* 2026-12-11: SDK 组件自动初始化段（wm_component.h 宏机制，锚点符号由
   * 调用方编译单元生成；SORT 按 phase 序）。官方 chip_layout.ld 同款。 */
  KEEP(*(SORT(.wm_component_init0_* )))
  KEEP(*(SORT(.wm_component_init_* )))
  *(.text)
  *(.text*)
  *(.text.*)
  *(.gnu.warning)
  *(.stub)
  *(.gnu.linkonce.t*)
  *(.glue_7t)
  *(.glue_7)
  *(.jcr)
  *(.init)
  *(.fini)

  . = ALIGN (4) ;
  PROVIDE(__ctbp = .);
  *(.call_table_data)
  *(.call_table_text)

	/* section information for finsh shell */
	. = ALIGN(4);
	__fsymtab_start = .;
	KEEP(*(FSymTab))
	__fsymtab_end = .;
	. = ALIGN(4);
	__vsymtab_start = .;
	KEEP(*(VSymTab))
	__vsymtab_end = .;
	. = ALIGN(4);

	/* section information for initial. */
	. = ALIGN(4);
	__rt_init_start = .;
	KEEP(*(SORT(.rti_fn*)))
	__rt_init_end = .;
	. = ALIGN(4);
  . = ALIGN(0x10) ;
  __etext = . ;
 } > REGION_TEXT
 .rodata : AT(LOADADDR(.text) + SIZEOF(.text)){
  . = ALIGN(0x4) ;
  __srodata = .;
  *(.rdata)
  *(.rdata*)
  *(.rdata1)
  *(.rdata.*)
  *(.rodata)
  *(.rodata1)
  *(.rodata*)
  *(.rodata.*)
  *(.rodata.str1.4)
  . = ALIGN(0x4) ;
  wm_dt_table_start = . ;        /* 2026-12-11: wm_dt 库设备表段（官方 chip_layout.ld 同款，KEEP 防_gc） */
  KEEP (*(.wm_dt_table))
  wm_dt_table_end = . ;
  . = ALIGN(0x4) ;
  __erodata = .;
 } > REGION_RODATA
 .data 0x20000110 : AT(LOADADDR(.rodata) + SIZEOF(.rodata)){
  . = ALIGN(0x4) ;
  __sdata = . ;
  __data_start__ = . ;
  data_start = . ;
  *(.got.plt)
  *(.got)
  *(.gnu.linkonce.r*)
  *(.data)
  *(.data*)
  *(.data1)
  *(.data.*)
  *(.gnu.linkonce.d*)
  *(.data1)
  *(.gcc_except_table)
  *(.gcc_except_table*)
  __start_init_call = .;
  *(.initcall.init)
  __stop_init_call = .;
  __start_cmd = .;
  *(.bootloaddata.cmd)
  . = ALIGN(4) ;
  __stop_cmd = .;
  *(.sdata)
  *(.sdata.*)
  *(.gnu.linkonce.s.*)
  *(__libc_atexit)
  *(__libc_subinit)
  *(__libc_subfreeres)
  *(.note.ABI-tag)
  . = ALIGN(0x4) ;
  __edata = .;
  __data_end__ = .;
 } > REGION_DATA
 /* B案 RAM 自搬更新器：VMA=RAM（紧跟 .data），LMA=flash（.data 镜像之后）。
  * 运行时按需 memcpy(LMA→VMA) 后调用——段内代码禁止一切外部函数调用
  * （bsr/jbsr 为 PC 相对，搬移后失效）；字面池装数据常数，重定位安全。 */
 .ramcode : AT(LOADADDR(.data) + SIZEOF(.data))
 {
  . = ALIGN(0x4) ;
  __ramcode_start = . ;
  KEEP(*(.ramcode))
  KEEP(*(.ramcode.*))
  . = ALIGN(0x4) ;
  __ramcode_end = . ;
 } > REGION_DATA
 __ramcode_load = LOADADDR(.ramcode);
 .bss : {
  . = ALIGN(0x4) ;
  __sbss = ALIGN(0x4) ;
  __bss_start__ = . ;
  *(.dynsbss)
  *(.sbss)
  *(.sbss.*)
  *(.scommon)
  *(.dynbss)
  *(.bss)
  *(.bss.*)
  *(COMMON)
  . = ALIGN(0x4) ;
  __ebss = . ;
  __end = . ;
  end = . ;
  __bss_end__ = .;
 } > REGION_BSS
 .eh_frame : ONLY_IF_RO { KEEP (*(.eh_frame)) } > REGION_BSS
 .gcc_except_table : ONLY_IF_RO { *(.gcc_except_table .gcc_except_table.*) } > REGION_BSS
 .eh_frame : ONLY_IF_RW { KEEP (*(.eh_frame)) }
 .gcc_except_table : ONLY_IF_RW { *(.gcc_except_table .gcc_except_table.*) }
 .eh_frame_hdr : { *(.eh_frame_hdr) }
 .preinit_array :
 {
  PROVIDE_HIDDEN (__preinit_array_start = .);
  KEEP (*(.preinit_array))
  PROVIDE_HIDDEN (__preinit_array_end = .);
 }
 .init_array :
 {
  PROVIDE_HIDDEN (__init_array_start = .);
  KEEP (*(SORT(.init_array.*)))
  KEEP (*(.init_array))
  PROVIDE_HIDDEN (__init_array_end = .);
 }
 .fini_array :
 {
  PROVIDE_HIDDEN (__fini_array_start = .);
  KEEP (*(.fini_array))
  KEEP (*(SORT(.fini_array.*)))
  PROVIDE_HIDDEN (__fini_array_end = .);
 }
 .ctors :
 {
  __ctor_start__ = . ;           /* 2026-12-11: libxt804(libc_port) 遍历构造表用；当前表为空 */
  KEEP (*crtbegin.o(.ctors))
  KEEP (*crtbegin?.o(.ctors))
  KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .ctors))
  KEEP (*(SORT(.ctors.*)))
  KEEP (*(.ctors))
  __ctor_end__ = . ;
 } > REGION_BSS
 .dtors :
 {
  KEEP (*crtbegin.o(.dtors))
  KEEP (*crtbegin?.o(.dtors))
  KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .dtors))
  KEEP (*(SORT(.dtors.*)))
  KEEP (*(.dtors))
 } > REGION_BSS
 .junk 0 : { *(.rel*) *(.rela*) }
 .stab 0 : { *(.stab) }
 .stabstr 0 : { *(.stabstr) }
 .stab.excl 0 : { *(.stab.excl) }
 .stab.exclstr 0 : { *(.stab.exclstr) }
 .stab.index 0 : { *(.stab.index) }
 .stab.indexstr 0 : { *(.stab.indexstr) }
 .comment 0 : { *(.comment) }
 .debug 0 : { *(.debug) }
 .line 0 : { *(.line) }
 .debug_srcinfo 0 : { *(.debug_srcinfo) }
 .debug_sfnames 0 : { *(.debug_sfnames) }
 .debug_aranges 0 : { *(.debug_aranges) }
 .debug_pubnames 0 : { *(.debug_pubnames) }
 .debug_info 0 : { *(.debug_info .gnu.linkonce.wi.*) }
 .debug_abbrev 0 : { *(.debug_abbrev) }
 .debug_line 0 : { *(.debug_line) }
 .debug_frame 0 : { *(.debug_frame) }
 .debug_str 0 : { *(.debug_str) }
 .debug_loc 0 : { *(.debug_loc) }
 .debug_macinfo 0 : { *(.debug_macinfo) }
 .debug_weaknames 0 : { *(.debug_weaknames) }
 .debug_funcnames 0 : { *(.debug_funcnames) }
 .debug_typenames 0 : { *(.debug_typenames) }
 .debug_varnames 0 : { *(.debug_varnames) }
 .debug_pubtypes 0 : { *(.debug_pubtypes) }
 .debug_ranges 0 : { *(.debug_ranges) }
 .gnu.attributes 0 : { KEEP (*(.gnu.attributes)) }
 /DISCARD/ : { *(.note.GNU-stack) *(.gnu_debuglink) *(.gnu.lto_*) }
}
