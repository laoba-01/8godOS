/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-12-04, M10 Task 1。原档位 🔴(GDT/TSS 布局与 ring3 边界承载
 *            M10 概念), 按 2026-11-01 约定由 AI 实现并代跑验收, 队员审阅。
 *
 * 本文件只回答一个问题: 特权级边界怎么描述?
 *   - GDT 给出内核/用户代码数据段与 TSS 描述符;
 *   - TSS 只在 ring3→ring0 换栈时提供 RSP0;
 *   - 它不懂调度(那是 sched.c), 也不懂系统调用(那是 syscall.c)。
 */

#include "gdt.h"
#include "vga.h"

/*
 * 64 位 TSS(Intel 手册 Vol.3 图 7-11), 104 字节。
 * 只用到 rsp0: ring3→ring0 时 CPU 从 TSS.RSP0 取新栈顶。
 * iomap_base = 104 == TSS 大小: 没有 I/O 位图, ring3 的 in/out 一律 #GP。
 */
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed)) tss_t;

_Static_assert(sizeof(tss_t) == 104, "TSS 必须是 104 字节");

/* 7 项, 每项 8 字节; TSS 描述符占 5/6 两项(16 字节)。 */
static uint64_t gdt[GDT_ENTRIES] __attribute__((aligned(16)));
static tss_t tss;

/* 读 GDTR / TR 用于自检。 */
static uint16_t read_tr(void) {
    uint16_t sel;
    __asm__ volatile ("str %0" : "=r"(sel));
    return sel;
}

void tss_set_rsp0(uint64_t rsp0) {
    tss.rsp0 = rsp0;
}

int gdt_init(void) {
    /* TSS 必须整体清零: 未用的 IST/RSP1/2 若带垃圾, 将来开 IST 会踩坑。 */
    uint8_t *tp = (uint8_t *)(uintptr_t)&tss;
    for (unsigned i = 0; i < sizeof(tss); i++) {
        tp[i] = 0;
    }
    tss.iomap_base = (uint16_t)sizeof(tss_t);   /* 104 */

    /* 项 0~4: null / kcode / kdata / ucode / udata。 */
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFULL;   /* 0x08  DPL0, code, L=1 */
    gdt[2] = 0x00AF92000000FFFFULL;   /* 0x10  DPL0, data */
    gdt[3] = 0x00AFFA000000FFFFULL;   /* 0x18  DPL3, code, L=1 */
    gdt[4] = 0x00AFF2000000FFFFULL;   /* 0x20  DPL3, data */

    /* 项 5/6: 64 位 TSS 描述符, base 在运行时填。 */
    uint64_t base = (uint64_t)(uintptr_t)&tss;
    uint64_t limit = sizeof(tss_t) - 1;             /* 103 */
    gdt[5] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16)
           | (0x89ULL << 40) | (((limit >> 16) & 0xF) << 48)
           | (((base >> 24) & 0xFF) << 56);
    gdt[6] = base >> 32;

    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr = {
        .limit = (uint16_t)(sizeof(gdt) - 1),       /* 55 */
        .base  = (uint64_t)(uintptr_t)&gdt[0],
    };

    __asm__ volatile ("lgdt %0" :: "m"(gdtr));

    /*
     * 新 GDT 里 0x08/0x10 与引导期完全一致, 所以 CS 不必重载(隐藏描述符缓存
     * 仍然有效); 但 DS/ES/FS/GS/SS 必须重新加载, 让可见选择子与新表一致。
     */
    __asm__ volatile (
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        "mov %%ax, %%ss\n"
        ::: "ax", "memory");

    __asm__ volatile ("ltr %0" :: "r"((uint16_t)GDT_TSS));

    /* 自检: GDTR limit、TR、TSS.RSP0 回读。 */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) check;
    __asm__ volatile ("sgdt %0" : "=m"(check));

    uint16_t tr = read_tr();
    tss_set_rsp0(0x1122334455667788ULL);
    uint64_t rsp0 = tss.rsp0;
    tss_set_rsp0(0);

    if (check.limit != (uint16_t)(sizeof(gdt) - 1) || tr != GDT_TSS ||
        rsp0 != 0x1122334455667788ULL) {
        vga_printf("M10/GDT: FAIL limit=%u str=0x%04X rsp0=0x%lx\n",
                   (unsigned)check.limit, (unsigned)tr,
                   (unsigned long)rsp0);
        return -1;
    }

    vga_printf("M10/GDT: user segs + TSS PASS\n");
    return 0;
}
