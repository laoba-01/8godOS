/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 ⚪(原型) / 🔴(user_enter 的 iretq 契约)。
 */

#ifndef USERMODE_H
#define USERMODE_H

#include <stdint.h>

/*
 * 从内核线程上下文进入 ring3。rip = 用户入口, rsp = 用户栈顶。
 * 构造 iretq 帧(SS/RSP/RFLAGS/CS/RIP), 不返回。
 * 调用前 sched_preempt 必须已经把 TSS.RSP0 设成本线程内核栈顶。
 */
void user_enter(uint64_t rip, uint64_t rsp) __attribute__((noreturn));

/* M10 用户态自检: hello(本任务); crash/probe 在后续任务扩展。 */
int user_self_test(void);

#endif /* USERMODE_H */
