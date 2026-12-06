/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-11-21, M9 Task 2。原档位 🔴(线程表/选线程/切换策略承载 M9 概念);
 *            队员「接着来」走效率出口, 由 AI 代写并代跑验收。
 *            2026-11-21, M9 Task 3: 抢占自检(A/B 自旋) + thread_create 的
 *            irq_save/irq_restore 临界区(修复编译期重排引发的 #DF 竞态)。
 *            2026-11-21, M9 Task 4: 主线程恢复自检(main resumed) + coop 退出后
 *            额外 yield 一次, 专门验证 pick_next 跳过 DEAD。
 *            2026-11-21 复查(M9 Task 5): main resumed 自检增加 dead_count == 2,
 *            防止 worker 未真正执行 thread_exit 时假通过。
 *
 * 本文件只回答一个问题: 现在该跑哪个线程?
 *   - 它不懂硬件节拍(那是 timer.c/pit.c);
 *   - 它不懂寄存器现场怎么压栈(那是 switch.asm);
 *   - 它只维护线程状态, 并在切换点调用 context_switch。
 */
#include "sched.h"
#include "heap.h"
#include "timer.h"
#include "vga.h"
#include "vm.h"
#include "gdt.h"
#include "usermode.h"

static thread_t threads[SCHED_MAX_THREADS];
static thread_t *current;

/* IRQ 上下文写、线程上下文读。 */
static volatile int need_resched;

static uint64_t switches;

/* M10: ring3 被 IRQ0 打断的次数(probe 自检用)。tick 在 IF=0 的路径不增。 */
static volatile uint64_t user_timer_count;

static volatile uint64_t coop_count;
static volatile int coop_done;

static volatile uint64_t spin_a;
static volatile uint64_t spin_b;
static volatile int sched_stop;
static volatile int a_done;
static volatile int b_done;
static volatile int dead_count;   /* thread_exit 里、state=DEAD 之后累加 */

/*
 * 保存并关闭中断。thread_create 期间必须原子:
 * 若定时器在"预 fault 完成/字段填好/state 置 RUNNABLE"之间抢占,
 * pick_next 可能看到一个栈页还没映射的新线程 → 新线程第一次 pop 就 #PF,
 * 异常帧又落在同一个未映射栈 → #DF → triple fault。
 */
static inline uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    __asm__ volatile ("push %0; popfq" :: "r"(flags) : "memory");
}

void sched_init(void) {
    user_timer_count = 0;
    for (size_t i = 0; i < SCHED_MAX_THREADS; i++) {
        threads[i].rsp = 0;
        threads[i].stack_base = NULL;
        threads[i].stack_size = 0;
        threads[i].fn = NULL;
        threads[i].name = NULL;
        threads[i].state = THREAD_UNUSED;
        threads[i].id = i;
        threads[i].is_user = 0;
        threads[i].space = NULL;
        threads[i].user_entry = 0;
        threads[i].user_stack_top = 0;
        threads[i].exit_cause = 0;
        threads[i].exit_code = 0;
    }

    /* 线程 0 = main, 用 .bootstrap 的 16KB 启动栈, 永不退出。 */
    threads[0].name = "main";
    threads[0].state = THREAD_RUNNING;

    current = &threads[0];
    need_resched = 0;
    switches = 0;
}

/*
 * 从 current 的下一个槽开始环形扫描, 取第一个 RUNNABLE。
 * RUNNING(自己)/UNUSED/DEAD 都跳过; 找不到就继续跑当前线程。
 */
static thread_t *pick_next(void) {
    size_t cur = (size_t)(current - threads);

    for (size_t step = 1; step < SCHED_MAX_THREADS; step++) {
        thread_t *t = &threads[(cur + step) % SCHED_MAX_THREADS];
        if (t->state == THREAD_RUNNABLE) {
            return t;
        }
    }

    return current;
}

static int thread_create_common(const char *name, void (*fn)(void),
                                int is_user, uint64_t entry,
                                uint64_t stack_top, page_table_t *space) {
    uint64_t flags = irq_save();

    size_t slot = 0;
    for (size_t i = 1; i < SCHED_MAX_THREADS; i++) {
        if (threads[i].state == THREAD_UNUSED) {
            slot = i;
            break;
        }
    }
    if (slot == 0) {
        irq_restore(flags);
        return -1;
    }

    uint8_t *raw = (uint8_t *)kmalloc(THREAD_STACK_ALLOC);
    if (raw == NULL) {
        irq_restore(flags);
        return -1;
    }

    /*
     * 从 kmalloc 的块里向上对齐出一个 4KB 对齐的 16KB 栈。
     * 分配 0x5000(20KB) 保证对齐后仍剩得下 16KB; 余量不回收(M9 允许泄漏)。
     */
    uint8_t *base = (uint8_t *)(((uintptr_t)raw + 4095U) & ~(uintptr_t)4095U);
    uint8_t *top = base + THREAD_STACK_SIZE;

    /*
     * 预 fault 4 个页: 栈也在按需分页的堆区, 若第一次使用某页时恰好在
     * 中断/函数调用压栈, CPU 压异常帧会再次落到未映射页 → #DF → triple fault。
     * 这里在主线程的启动栈上完成, 那几条 #PF 由 vm.c 的处理器补页。
     */
    for (size_t off = 0; off < THREAD_STACK_SIZE; off += 4096) {
        ((volatile uint8_t *)base)[off] = 0;
    }

    /*
     * 初始帧(从高地址往低):
     *   top-8   trampoline    ← context_switch 的 ret 目标
     *   top-16  0             ← rbp
     *   top-24  0             ← rbx
     *   top-32  0             ← r12
     *   top-40  0             ← r13
     *   top-48  0             ← r14
     *   top-56  0             ← r15; 初始 t->rsp = top - 56
     * context_switch 恢复时按 r15→rbp 反序弹出, 最后 ret 到 trampoline。
     */
    uint64_t *sp = (uint64_t *)top;
    sp[-1] = (uint64_t)(uintptr_t)thread_entry_trampoline;
    sp[-2] = 0;
    sp[-3] = 0;
    sp[-4] = 0;
    sp[-5] = 0;
    sp[-6] = 0;
    sp[-7] = 0;

    thread_t *t = &threads[slot];
    t->rsp = (uint64_t)(uintptr_t)&sp[-7];
    t->stack_base = base;
    t->stack_size = THREAD_STACK_SIZE;
    t->fn = fn;
    t->name = name;
    t->id = slot;
    t->is_user = is_user;
    t->space = space;
    t->user_entry = entry;
    t->user_stack_top = stack_top;
    t->exit_cause = 0;
    t->exit_code = 0;

    /*
     * release 屏障: 保证调度器看到 state == RUNNABLE 时,
     * rsp/栈页/fn 等字段都已经写好。单核 + IF=0 已经足够, 这道屏障是给编译器的。
     */
    __asm__ volatile ("" ::: "memory");
    t->state = THREAD_RUNNABLE;

    irq_restore(flags);
    return (int)slot;
}

int thread_create(const char *name, void (*fn)(void)) {
    return thread_create_common(name, fn, 0, 0, 0, NULL);
}

int thread_create_user(const char *name, uint64_t entry, uint64_t stack_top,
                       page_table_t *space) {
    return thread_create_common(name, NULL, 1, entry, stack_top, space);
}

void thread_yield(void) {
    /*
     * 只允许线程上下文、IF=1 时调用。
     * 切到别的线程后, 这里的 sti 要等本线程被切回来才执行 —— 这正是想要的:
     * 新线程由 trampoline 的 sti 开中断, 老线程恢复时由这里开中断。
     */
    __asm__ volatile ("cli" ::: "memory");
    need_resched = 1;
    sched_preempt();
    __asm__ volatile ("sti" ::: "memory");
}

void sched_preempt(void) {
    if (!need_resched) {
        return;
    }
    need_resched = 0;

    thread_t *next = pick_next();
    if (next == current) {
        return;
    }

    /* 必须先留旧指针: context_switch 要把旧栈存进 prev->rsp。 */
    thread_t *prev = current;

    if (prev->state == THREAD_RUNNING) {
        prev->state = THREAD_RUNNABLE;
    }
    next->state = THREAD_RUNNING;
    current = next;
    switches++;

    /*
     * M10: 切栈之前先切地址空间与 TSS.RSP0。
     * 当前执行流在 prev 的内核栈上, 而内核代码/栈在所有地址空间共享,
     * 所以先换 CR3、再 context_switch 是安全的。
     * RSP0 必须在下次 ring3→ring0 之前就位: 切到用户线程写它的内核栈顶,
     * 切到内核线程写 0(内核线程用不到)。
     */
    if (next->space != prev->space) {
        vm_switch(next->space ? next->space : vm_kernel_space());
    }
    tss_set_rsp0(next->is_user
                 ? (uint64_t)(uintptr_t)(next->stack_base + next->stack_size)
                 : 0);

    /*
     * 返回时 current 已经是切回来的线程(由切回它的那次 sched_preempt 设置)。
     * 调用点保证 IF=0: 抢占路径由中断门清 IF, 协作路径由 thread_yield 的 cli。
     */
    context_switch(&prev->rsp, next->rsp);
}

void sched_tick(void) {
    /* timer_irq 每个 tick 调它; 这里只置标志, 真正切栈在 irq_dispatch 的 EOI 之后。 */
    need_resched = 1;
}

void thread_exit(void) {
    if (current->id == 0) {
        vga_printf("M9: main thread exit\n");
        for (;;) {
            __asm__ volatile ("cli; hlt");
        }
    }

    /*
     * 先 cli 再标 DEAD: 顺序反了会给 tick 一个窗口,
     * 让它从已经死掉的线程切走。
     */
    __asm__ volatile ("cli" ::: "memory");
    current->state = THREAD_DEAD;
    dead_count++;
    need_resched = 1;
    sched_preempt();

    /* 死线程不会再被选中; 万一回来了, 停机兜底。 */
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}

void thread_entry(void) {
    if (current->is_user) {
        /* ring3 入口: 正常不会返回; 用户 exit/异常都走 thread_terminate_current。 */
        user_enter(current->user_entry, current->user_stack_top);
    } else {
        current->fn();
    }
    thread_exit();
}

void thread_terminate_current(int cause, long code) {
    /* 线程 0 是 main, 不允许被用户路径终止。 */
    if (current->id == 0) {
        vga_printf("M10: main thread terminated\n");
        for (;;) {
            __asm__ volatile ("cli; hlt");
        }
    }

    /*
     * 先 cli 再写字段/标 DEAD: 与 M9 的 thread_exit 同样的顺序,
     * 不给 tick 一个看到半写状态再切走的窗口。
     * 用户终止不累加 M9 的 dead_count。
     */
    __asm__ volatile ("cli" ::: "memory");
    current->exit_cause = cause;
    current->exit_code = code;
    current->state = THREAD_DEAD;
    need_resched = 1;
    sched_preempt();

    /* 死线程不会再被选中; 万一回来了, 停机兜底。 */
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}

int sched_exit_info(uint64_t id, int *cause, long *code) {
    if (id >= (uint64_t)SCHED_MAX_THREADS) {
        return -1;
    }

    thread_t *t = &threads[id];
    if (t->state != THREAD_DEAD || t->exit_cause == 0) {
        return -1;
    }

    if (cause != NULL) {
        *cause = t->exit_cause;
    }
    if (code != NULL) {
        *code = t->exit_code;
    }
    return 0;
}

uint64_t sched_current_id(void) {
    return current->id;
}

void sched_note_user_timer(void) {
    user_timer_count++;
}

uint64_t sched_user_timer_count(void) {
    return user_timer_count;
}

uint64_t sched_switches(void) {
    return switches;
}

static void coop_fn(void) {
    for (int i = 0; i < 3; i++) {
        coop_count++;
        thread_yield();
    }
    coop_done = 1;
    thread_exit();
}

static void spin_a_fn(void) {
    while (!sched_stop) {
        spin_a++;
    }
    a_done = 1;
    thread_exit();
}

static void spin_b_fn(void) {
    while (!sched_stop) {
        spin_b++;
    }
    b_done = 1;
    thread_exit();
}

int sched_self_test(void) {
    /* 在创建之前记 sw0: Task 3 的 tick 可能在 thread_create 返回前就抢先跑完 coop。 */
    uint64_t sw0 = sched_switches();

    int id = thread_create("coop", coop_fn);
    if (id < 0) {
        vga_printf("M9/SCHED: FAIL create\n");
        return -1;
    }

    for (uint64_t i = 0; i < 100000; i++) {
        if (coop_done) {
            break;
        }
        thread_yield();
    }

    /*
     * 再让出一次: 此时 coop 已经 DEAD。
     * 正常实现下 pick_next 跳过 DEAD、找不到 RUNNABLE, 返回 main, 不产生切换;
     * 若 pick_next 不跳过 DEAD, 这里就会把死线程的栈装回 RSP。
     */
    thread_yield();

    uint64_t sw = sched_switches() - sw0;

    if (coop_done == 1 && coop_count == 3 && sw >= 6) {
        vga_printf("M9/SCHED: coop count=3 switches=%lu PASS\n",
                   (unsigned long)sw);
    } else {
        vga_printf("M9/SCHED: coop FAIL count=%lu switches=%lu\n",
                   (unsigned long)coop_count, (unsigned long)sw);
        return -1;
    }

    /*
     * 抢占部分: A/B 只自旋, 谁也不让出; 只有 IRQ0 的 sched_tick/sched_preempt
     * 能把它们轮转起来。RED 阶段(还没接抢占路径)期望 A=B=0, 主线程仍能打印 FAIL。
     */
    spin_a = 0;
    spin_b = 0;
    sched_stop = 0;
    a_done = 0;
    b_done = 0;
    dead_count = 0;

    uint64_t psw0 = sched_switches();

    int ida = thread_create("spinA", spin_a_fn);
    int idb = thread_create("spinB", spin_b_fn);
    if (ida < 0 || idb < 0) {
        vga_printf("M9/SCHED: preempt FAIL create\n");
        return -1;
    }

    uint64_t t0 = timer_ticks();
    for (uint64_t i = 0; i < 100000000ULL; i++) {
        __asm__ volatile ("pause");
        if (timer_ticks() - t0 >= 25) {
            break;
        }
    }
    if (timer_ticks() - t0 < 25) {
        vga_printf("M9/SCHED: preempt FAIL ticks=%lu\n",
                   (unsigned long)(timer_ticks() - t0));
        return -1;
    }

    sched_stop = 1;

    uint64_t t1 = timer_ticks();
    for (uint64_t i = 0; i < 100000000ULL; i++) {
        if (a_done && b_done && dead_count == 2) {
            break;
        }
        if (timer_ticks() - t1 >= 25) {
            break;
        }
        __asm__ volatile ("pause");
    }

    uint64_t psw = sched_switches() - psw0;

    if (a_done && b_done && dead_count == 2 &&
        spin_a > 0 && spin_b > 0 && psw >= 20) {
        vga_printf("M9/SCHED: preempt A=%lu B=%lu switches=%lu PASS\n",
                   (unsigned long)spin_a, (unsigned long)spin_b,
                   (unsigned long)psw);

        /*
         * 这行必须由主线程打出来, 它同时证明三件事:
         *   1. A/B 都真的执行了 thread_exit()(dead_count == 2, 不是只看 done 标志);
         *   2. pick_next 没有选到 DEAD, 否则主线程不会回到这里;
         *   3. 主线程的栈和上下文完好。
         */
        vga_printf("M9/SCHED: main resumed PASS\n");
        return 0;
    }

    vga_printf("M9/SCHED: preempt A=%lu B=%lu dead=%lu switches=%lu FAIL\n",
               (unsigned long)spin_a, (unsigned long)spin_b,
               (unsigned long)dead_count, (unsigned long)psw);
    return -1;
}
