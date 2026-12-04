/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 1。原档位 ⚪(常量与原型), 由 AI 实现并代跑验收。
 *
 * 运行时 GDT 与 TSS 的接口。引导期 GDT 只有 3 项(null/kcode/kdata)且住在
 * .rodata; M10 需要在运行时建一张可写 GDT, 加入 user 段与 TSS 描述符。
 */

#ifndef GDT_H
#define GDT_H

#include <stdint.h>

/* 选择子。低两位是 RPL: 内核 RPL=0, ring3 用 0x1B/0x23。 */
#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_CODE   0x18
#define GDT_USER_DATA   0x20
#define GDT_TSS         0x28

#define GDT_ENTRIES 7

/*
 * 建立新的 GDT + TSS 并 ltr。返回 0 成功; 失败已打印原因, 调用者停机。
 * 调用时 IF=0; 不依赖内存管理, 应在 vm_init() 之前调用。
 */
int gdt_init(void);

/* 写 TSS.RSP0。每次切到用户线程之前必须写成本线程内核栈顶; 内核线程写 0。 */
void tss_set_rsp0(uint64_t rsp0);

#endif /* GDT_H */
