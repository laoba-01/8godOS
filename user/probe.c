/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 4。原档位 🔴(坏指针校验与 ring3 抢占的载体)。
 *
 * 槽 5: 先用一个用户区内但未映射的地址调 write, 期望内核返回 -1 而不是
 * 在 CPL0 解引用它; 再自旋 5×10^7 次 pause, 给 IRQ0 多次打断 ring3 的机会。
 */

#include "syscall_abi.h"

#define USER_CODE_BASE 0x0000408000000000UL
#define BAD_PTR        (USER_CODE_BASE + 0x180000UL)

static const char m1[] = "M10/USER: probe bad pointer\n";
static const char m2[] = "M10/USER: bad pointer rejected\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(m1, sizeof(m1) - 1);

    long r = sys_write((const void *)BAD_PTR, 4);
    if (r == -1) {
        sys_write(m2, sizeof(m2) - 1);
    } else {
        sys_exit(-1);
    }

    /* 5×10^7 次 pause: 给 IRQ0 多次打断 ring3 的机会 */
    for (volatile unsigned long i = 0; i < 50000000UL; i++) {
        __asm__ volatile ("pause");
    }

    sys_exit(sys_getpid());
}
