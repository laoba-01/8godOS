/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 2。原档位 ⚪(ABI 常量与内联包装)。
 *
 * 内核与用户程序共享的系统调用 ABI:
 *   入口  int $0x80
 *   调用号 rax
 *   参数   rdi, rsi, rdx(第 4~6 个暂不使用)
 *   返回   rax; 负数表示错误
 *
 * 注意: 内核侧的实现函数叫 syscall_write/syscall_exit(见 syscall.c),
 * 避开这里的用户内联名, 否则同一翻译单元里会重定义。
 */

#ifndef SYSCALL_ABI_H
#define SYSCALL_ABI_H

#define SYS_WRITE  1
#define SYS_GETPID 2
#define SYS_EXIT   3

/* 把用户缓冲区写到内核终端; 返回实际字节数, 坏指针返回 -1。 */
static inline long sys_write(const void *buf, unsigned long len) {
    long ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "a"((long)SYS_WRITE), "D"(buf), "S"(len)
                      : "memory", "cc");
    return ret;
}

/* 返回当前线程号(槽号), >0。 */
static inline long sys_getpid(void) {
    long ret;
    __asm__ volatile ("int $0x80" : "=a"(ret) : "a"((long)SYS_GETPID)
                      : "memory", "cc");
    return ret;
}

/* 终止当前进程; 不返回用户态。 */
static inline __attribute__((noreturn)) void sys_exit(long code) {
    __asm__ volatile ("int $0x80" :: "a"((long)SYS_EXIT), "D"(code)
                      : "memory", "cc");
    __builtin_unreachable();
}

#endif /* SYSCALL_ABI_H */
