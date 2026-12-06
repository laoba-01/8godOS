/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 🔴(flat binary 装载与用户线程生命周期)。
 *            Task 3 加 crash, Task 4 加 probe(坏指针 + ring3 抢占计数)。
 *
 * 本文件只回答一个问题: 怎么把一个构建期嵌入的 flat binary 变成一个
 * 可被调度器接管的用户线程?
 *   - 它不懂页表项格式(那是 vm.c);
 *   - 它不懂上下文切换(那是 sched.c);
 *   - 它不懂系统调用的参数校验(那是 syscall.c)。
 */

#include "usermode.h"
#include "pmm.h"
#include "vm.h"
#include "sched.h"
#include "timer.h"
#include "syscall.h"
#include "vga.h"

/* 单个用户程序上限: spec 的 64KB。 */
#define USER_MAX_IMAGE  0x10000ULL
#define USER_STACK_SIZE VM_PAGE_SIZE

/* 构建期嵌进内核的 flat binary(objcopy -I binary 生成的符号)。 */
extern const uint8_t _binary_build_hello_bin_start[];
extern const uint8_t _binary_build_hello_bin_end[];
extern const uint8_t _binary_build_probe_bin_start[];
extern const uint8_t _binary_build_probe_bin_end[];
extern const uint8_t _binary_build_crash_bin_start[];
extern const uint8_t _binary_build_crash_bin_end[];

static void zero_frame(uint64_t pa) {
    volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)pa;
    for (int i = 0; i < 512; i++) {
        p[i] = 0;
    }
}

/*
 * 把 blob 装进一个新的用户地址空间, 并建一个用户线程。
 * 成功返回线程 id; 失败返回 -1, 已分配的帧/页表允许泄漏(M9/M10 约定)。
 */
static int user_load(const uint8_t *start, const uint8_t *end, const char *name) {
    size_t size = (size_t)(end - start);
    if (size == 0 || size > USER_MAX_IMAGE) {
        return -1;
    }

    page_table_t *space = vm_create_space();
    if (space == NULL) {
        return -1;
    }

    /* 代码/只读数据: 每页一帧, 先清零再拷, 映射成 P|U(只读)。 */
    for (size_t off = 0; off < size; off += VM_PAGE_SIZE) {
        uint64_t frame = pmm_alloc_frame();
        if (frame == 0) {
            return -1;
        }
        zero_frame(frame);

        uint8_t *p = (uint8_t *)(uintptr_t)frame;
        size_t n = size - off;
        if (n > VM_PAGE_SIZE) {
            n = VM_PAGE_SIZE;
        }
        for (size_t i = 0; i < n; i++) {
            p[i] = start[off + i];
        }

        if (vm_map_user(space, VM_USER_BASE + off, frame,
                        VM_PTE_PRESENT | VM_PTE_USER) != 0) {
            return -1;
        }
    }

    /* 用户栈: 固定 1 页, P|U|W。 */
    uint64_t stack = pmm_alloc_frame();
    if (stack == 0) {
        return -1;
    }
    zero_frame(stack);
    if (vm_map_user(space, VM_USER_TOP - USER_STACK_SIZE, stack,
                    VM_PTE_PRESENT | VM_PTE_USER | VM_PTE_WRITE) != 0) {
        return -1;
    }

    return thread_create_user(name, VM_USER_BASE, VM_USER_TOP, space);
}

/*
 * main 在 IF=1 下自旋等用户线程终止; 期间 IRQ0 会在 main 和用户线程之间轮转。
 * 返回 0 = 已终止; -1 = 超时/迭代上限。
 */
static int wait_user(int id, int *cause, long *code) {
    uint64_t t0 = timer_ticks();

    for (uint64_t i = 0; i < 1000000000ULL; i++) {
        if (sched_exit_info((uint64_t)id, cause, code) == 0) {
            return 0;
        }
        if (timer_ticks() - t0 >= 6000) {
            return -1;
        }
        __asm__ volatile ("pause");
    }

    return -1;
}

int user_self_test(void) {
    int cause = 0;
    long code = 0;

    /* hello: 槽 4(M9 自检已占用 1~3) */
    int id = user_load(_binary_build_hello_bin_start,
                       _binary_build_hello_bin_end, "hello");
    if (id < 0) {
        vga_printf("M10/USER: FAIL load hello\n");
        return -1;
    }

    if (wait_user(id, &cause, &code) != 0) {
        vga_printf("M10/USER: FAIL hello timeout\n");
        return -1;
    }

    if (cause != 1 || code != id) {
        vga_printf("M10/USER: hello FAIL cause=%d code=%ld\n", cause, code);
        return -1;
    }

    if (syscall_last_cpl() != 3) {
        vga_printf("M10/USER: hello FAIL cpl=%d\n", syscall_last_cpl());
        return -1;
    }

    vga_printf("M10/USER: hello PASS\n");

    /* probe: 槽 5, 坏指针必须被拒; 自旋期间 ring3 必须被 IRQ0 打断过 */
    id = user_load(_binary_build_probe_bin_start,
                   _binary_build_probe_bin_end, "probe");
    if (id < 0) {
        vga_printf("M10/USER: FAIL load probe\n");
        return -1;
    }

    if (wait_user(id, &cause, &code) != 0) {
        vga_printf("M10/USER: FAIL probe timeout\n");
        return -1;
    }

    if (cause != 1 || code != id) {
        vga_printf("M10/USER: probe FAIL cause=%d code=%ld\n", cause, code);
        return -1;
    }

    if (sched_user_timer_count() == 0) {
        vga_printf("M10/USER: probe FAIL no ring3 preempt\n");
        return -1;
    }

    vga_printf("M10/USER: probe PASS\n");
    vga_printf("M10/USER: ring3 preempt count=%lu PASS\n",
               (unsigned long)sched_user_timer_count());

    /* crash: 槽 6, 用户态 #PF 必须只杀进程 */
    id = user_load(_binary_build_crash_bin_start,
                   _binary_build_crash_bin_end, "crash");
    if (id < 0) {
        vga_printf("M10/USER: FAIL load crash\n");
        return -1;
    }

    if (wait_user(id, &cause, &code) != 0) {
        vga_printf("M10/USER: FAIL crash timeout\n");
        return -1;
    }

    if (cause != 2 || code != 0x0E) {
        vga_printf("M10/USER: crash FAIL cause=%d code=%ld\n", cause, code);
        return -1;
    }

    vga_printf("M10/USER: fault killed PASS\n");
    vga_printf("M10/USER: self-test PASS\n");
    return 0;
}
