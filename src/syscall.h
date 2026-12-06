/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 🔴(系统调用入口与参数校验承载 M10 概念)。
 */

#ifndef SYSCALL_H
#define SYSCALL_H

#include "idt.h"   /* regs_t */

/* 装 0x80 门(DPL=3, 0xEE)。必须在 idt_init 之后调用。 */
void syscall_init(void);

/* isr_handler 在 IRQ 分支之前调用; 参数是完整中断现场。 */
void syscall_dispatch(regs_t *r);

/* 最近一次系统调用进入时的 CPL(自检用; 正常应为 3)。 */
int syscall_last_cpl(void);

/* CPL3 异常(非 0x80、非 IRQ): 打印现场并终止当前进程, 不返回。 */
void user_fault_kill(regs_t *r) __attribute__((noreturn));

#endif /* SYSCALL_H */
