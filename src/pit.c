/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 2026-11-21, M9 Task 1。原档位 🔴(8254 端口编程承载 M9 概念);
 *            队员「做吧」走效率出口, 由 AI 代写并代跑验收。
 *
 * 本文件只懂 8254 的端口与分频, 不懂 IRQ 分发(那是 irq.c/timer.c)。
 */
#include "pit.h"
#include "io.h"

void pit_init(uint32_t hz) {
    if (hz == 0) {
        return;
    }

    /*
     * 输出频率 = 输入时钟 / 分频值。
     * 加 hz/2 是四舍五入, 避免整除截断带来的频率偏差;
     * 100Hz → (1193182 + 50) / 100 = 11932, 实际 99.9985Hz。
     */
    uint32_t divisor = (PIT_BASE_FREQ + hz / 2U) / hz;

    /* 16 位计数器装不下 >65535 的分频值; 非法参数直接拒绝, 不写坏硬件。 */
    if (divisor > 65535U) {
        return;
    }

    /*
     * 命令字 0x36: 通道 0 / 先低字节后高字节 / 方式 3(方波) / 二进制。
     * 写入顺序不能反 —— 8254 按这个字节序拼 16 位计数值。
     */
    outb(PIT_CMD_PORT, PIT_MODE3);
    outb(PIT_CH0_PORT, (uint8_t)(divisor & 0xFFU));
    outb(PIT_CH0_PORT, (uint8_t)(divisor >> 8));
}
