/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 本文件全部内容(2026-11-21, M9 Task 2), 原档位 ⚪(结构/常量/原型)。
 *   队员验证: Task 2 验收时核对线程状态机与接口。
 */

#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>
#include <stddef.h>

#define SCHED_MAX_THREADS    8          /* 线程 0 + 7 个创建槽 */
#define THREAD_STACK_SIZE    0x4000U    /* 每线程 16KB = 4 页 */
#define THREAD_STACK_ALLOC   0x5000U    /* 16KB + 4KB 对齐余量 */
#define SCHED_QUANTUM_TICKS  1          /* M9 固定为 1: 每个 tick 都考虑切换 */

/*
 * 线程状态机:
 *   UNUSED → RUNNABLE → RUNNING → DEAD
 *                ↑          │
 *                └──────────┘  (被抢占/让出)
 *
 * 线程 0 = main, 永不退出; 新建线程从 RUNNABLE 开始。
 */
typedef enum {
    THREAD_UNUSED = 0,
    THREAD_RUNNABLE,
    THREAD_RUNNING,
    THREAD_DEAD,
} thread_state_t;

typedef struct {
    uint64_t rsp;              /* context_switch 保存的栈指针; 线程 0 初始为 0 */
    uint8_t *stack_base;       /* 对齐后的 16KB 栈底; 线程 0 为 NULL */
    size_t stack_size;
    void (*fn)(void);
    const char *name;          /* 指向调用者持有的字符串字面量, 不拷贝 */
    thread_state_t state;
    uint64_t id;
} thread_t;

/* 建线程 0(main), 清空线程表。必须在 timer_init 之前调用。 */
void sched_init(void);

/* 创建一个线程; 成功返回 id(>=1), 失败返回 -1。 */
int thread_create(const char *name, void (*fn)(void));

/* 协作让出: 只允许线程上下文、IF=1 时调用。 */
void thread_yield(void);

/* 结束当前线程; 线程 0 调用会打印错误并停机。 */
void thread_exit(void) __attribute__((noreturn));

/* IRQ 上下文: 只置 need_resched, 不切栈。 */
void sched_tick(void);

/* 检查 need_resched, 选下一个线程并切栈。 */
void sched_preempt(void);

/* 自启动以来的上下文切换次数。 */
uint64_t sched_switches(void);

/* 调度器自检(协作切换 + 抢占轮转 + 主线程恢复); 成功返回 0, 失败返回 -1。 */
int sched_self_test(void);

/* switch.asm: 保存 callee-saved 现场并换栈。 */
void context_switch(uint64_t *save_rsp, uint64_t new_rsp);

/* switch.asm: 新线程第一次运行时的入口。 */
void thread_entry_trampoline(void);

/* C 侧: 由 trampoline 调用, 执行 current->fn() 后退出。 */
void thread_entry(void);

#endif /* SCHED_H */
