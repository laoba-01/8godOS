/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 3。原档位 🔴(用户态异常隔离的负向载体)。
 *
 * 槽 5: 先输出一行, 然后写地址 0。低 1GB 是内核恒等映射、U/S=0,
 * 所以 CPL3 写 0 必然 #PF(P=1,U=1); 预期内核只杀本进程, 不 panic。
 */

#include "syscall_abi.h"

static const char msg[] = "M10/USER: crash will fault\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(msg, sizeof(msg) - 1);
    *(volatile unsigned long *)0 = 1;   /* 低 1GB 是内核恒等映射, U/S=0 */
    sys_exit(0);                        /* 不应到达 */
}
