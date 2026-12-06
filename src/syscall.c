/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 🔴(系统调用分发与 copyin 校验承载
 *            M10 的安全边界), 按 2026-11-01 约定由 AI 实现并代跑验收。
 *            Task 3 在这里加入 user_fault_kill(CPL3 异常只杀进程)。
 *
 * 本文件只回答一个问题: 用户通过 int 0x80 请求什么, 内核代它做什么?
 *   - 它不懂页表怎么走(调用 vm_user_check);
 *   - 它不懂怎么切线程(调用 sched 的接口);
 *   - 它不懂 ring3 入口帧(那是 user_entry.asm)。
 */

#include "syscall.h"
#include "syscall_abi.h"
#include "vm.h"
#include "sched.h"
#include "vga.h"

/* isr.asm 里的 128 号 stub(不入 48 项分发表)。 */
extern void isr_stub_128(void);

static long syscall_write(const void *ubuf, unsigned long len);
static void syscall_exit(long code) __attribute__((noreturn));

static int last_cpl;

void syscall_init(void) {
    /* 0xEE: P=1, DPL=3, 64 位中断门。中断门自动清 IF。 */
    idt_set_gate(0x80, (uint64_t)(uintptr_t)isr_stub_128, 0xEE);
}

/*
 * write(ubuf, len):
 *   1. len 封顶 4096; 0 直接成功;
 *   2. 用户的 buf/len 一律先过 vm_user_check(用户区 + 四级 U/S),
 *      坏指针返回 -1, 绝不让内核在 CPL0 解引用未映射地址;
 *   3. 分块拷进 256B 内核栈缓冲, 逐字符走 VGA。
 */
static long syscall_write(const void *ubuf, unsigned long len) {
    if (len == 0) {
        return 0;
    }
    if (len > 4096) {
        return -1;
    }
    if (vm_user_check(vm_current_space(), (uint64_t)(uintptr_t)ubuf, len) != 0) {
        return -1;
    }

    const uint8_t *p = (const uint8_t *)ubuf;
    char kbuf[256];
    unsigned long done = 0;

    while (done < len) {
        unsigned long n = len - done;
        if (n > sizeof(kbuf)) {
            n = sizeof(kbuf);
        }
        for (unsigned long i = 0; i < n; i++) {
            kbuf[i] = (char)p[done + i];
        }
        for (unsigned long i = 0; i < n; i++) {
            vga_putchar(kbuf[i]);
        }
        done += n;
    }

    return (long)done;
}

/* exit(code): 打印退出信息, 走统一的用户终止路径(不返回用户态)。 */
static void syscall_exit(long code) {
    vga_printf("M10/USER: exit pid=%lu code=%ld\n",
               (unsigned long)sched_current_id(), code);
    thread_terminate_current(1, code);
}

void syscall_dispatch(regs_t *r) {
    /* 记录进入 CPL: 自检断言首次系统调用确实来自 ring3。 */
    last_cpl = (int)(r->cs & 3);

    long ret;
    switch (r->rax) {
    case SYS_WRITE:
        ret = syscall_write((const void *)(uintptr_t)r->rdi, r->rsi);
        break;
    case SYS_GETPID:
        ret = (long)sched_current_id();
        break;
    case SYS_EXIT:
        syscall_exit((long)r->rdi);   /* noreturn */
        break;
    default:
        ret = -1;
        break;
    }

    r->rax = (uint64_t)ret;
}

int syscall_last_cpl(void) {
    return last_cpl;
}

/*
 * CPL3 的 #PF/#GP/#DE/#UD 等: 打印用户现场, 以 exit_cause=2 终止本进程。
 * 内核不 panic, 调度器随后切到下一个线程。
 */
void user_fault_kill(regs_t *r) {
    vga_printf("M10/USER: fault pid=%lu vec=0x%02lX err=0x%lx rip=0x%lx killed\n",
               (unsigned long)sched_current_id(), r->vector,
               r->error_code, r->rip);
    thread_terminate_current(2, (long)r->vector);
}
