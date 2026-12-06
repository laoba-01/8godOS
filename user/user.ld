/*
 * 用户程序链接脚本 —— M10。
 * 来源声明见 docs/AI-使用记录.md：2026-12-04, M10 Task 2, AI 生成。
 *
 * 固定装载在 USER_CODE_BASE(0x408000000000, PML4[129])。
 * M10 只支持 text + rodata + 用户栈；.data/.bss 用 ASSERT 在链接期拒绝，
 * 避免"程序看起来跑起来了，但可写全局其实是空的"。
 */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
SECTIONS
{
  . = 0x0000408000000000;

  .text : {
    *(.text.entry)
    *(.text*)
  }

  .rodata : {
    *(.rodata*)
  }

  .data : {
    *(.data*)
  }

  .bss : {
    *(.bss*)
    *(COMMON)
  }

  /DISCARD/ : {
    *(.comment)
    *(.note*)
    *(.eh_frame*)
  }

  ASSERT(SIZEOF(.data) == 0, "user program must not have .data")
  ASSERT(SIZEOF(.bss) == 0, "user program must not have .bss")
}
