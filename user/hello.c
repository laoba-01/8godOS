/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 🔴(第一个 ring3 程序)。
 *
 * 槽 4: 输出一行、两次 getpid 必须相等且 >0、以 pid 作为退出码。
 * 没有 .data/.bss: 所有状态在栈上, 字符串在 .rodata。
 */

#include "syscall_abi.h"

static const char msg[] = "M10/USER: hello from ring3\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(msg, sizeof(msg) - 1);

    long a = sys_getpid();
    long b = sys_getpid();
    if (a <= 0 || a != b) {
        sys_exit(-1);
    }
    sys_exit(a);
}
