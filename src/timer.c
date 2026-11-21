/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-11-21, M9 Task 1。原档位 🔴(IRQ0 handler 与 tick 计数承载 M9 概念);
 *            队员「做吧」走效率出口, 由 AI 代写并代跑验收。
 *            2026-11-21, M9 Task 3: timer_irq 在 ticks++ 之后调 sched_tick()。
 *
 * 本文件只回答一个问题: IRQ0 来了要记一笔, 并让内核知道时间过了多少。
 *   - 它不懂 8254 的端口(那是 pit.c);
 *   - 它不懂怎么选线程(那是 M9 Task 2/3 的 sched.c);
 *   - handler 里不打印、不分配、不碰 VGA —— 中断上下文只做最短的事。
 */
#include "timer.h"
#include "pit.h"
#include "irq.h"
#include "pic.h"
#include "sched.h"
#include "vga.h"

/* IRQ 上下文写、线程上下文读, 必须 volatile, 否则 -O2 会把读取提到循环外。 */
static volatile uint64_t ticks = 0;

static void timer_irq(regs_t *r) {
    (void)r;

    /*
     * 这里只记账 + 置 need_resched。
     * 真正的切栈不在这里 —— irq_dispatch 会在 pic_send_eoi() 之后调 sched_preempt()。
     * 绝不能在这里打印/分配/碰 VGA —— 中断上下文只做最短的事。
     */
    ticks++;
    sched_tick();
}

void timer_init(uint32_t hz) {
    ticks = 0;
    pit_init(hz);
    irq_register(TIMER_IRQ, timer_irq);
    pic_unmask(TIMER_IRQ);
}

uint64_t timer_ticks(void) {
    return ticks;
}

/*
 * 100Hz 下等够 20 个 tick(约 200ms)即算通过。
 * 注意: 本自检只证明"tick 在前进", 并不单独证明频率恰好 100Hz ——
 * 实际频率由 `-d int` 的 v=20 计数(约 100 次/秒)与 IMR=0xfc 共同验证。
 * 这里会 sti 并保持 IF=1 —— 后续初始化/主循环依赖这一点。
 * 循环上限只是保险: IRQ0 若因 EOI/屏蔽问题停摆, 自检要能退出并报错, 而不是挂死。
 */
int timer_self_test(void) {
    __asm__ volatile ("sti" ::: "memory");

    uint64_t start = timer_ticks();

    for (uint64_t i = 0; i < 100000000ULL; i++) {
        __asm__ volatile ("pause");
        if (timer_ticks() - start >= 20) {
            vga_printf("M9/PIT: hz=100 ticks=%lu PASS\n",
                       (unsigned long)timer_ticks());
            return 0;
        }
    }

    vga_printf("M9/PIT: FAIL ticks=%lu\n", (unsigned long)timer_ticks());
    return -1;
}
