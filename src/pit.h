/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 本文件全部内容(2026-11-21, M9 Task 1), 原档位 ⚪(常量与原型)。
 *   队员验证: Task 1 验收时核对常量与 QEMU 实测 tick 频率。
 */

#ifndef PIT_H
#define PIT_H

#include <stdint.h>

/*
 * 8254 PIT(Programmable Interval Timer)通道 0。
 * 它只负责"每隔多久发一个脉冲", 不负责中断分发 —— 脉冲走 IRQ0。
 *
 * 输入时钟是固定的 1193182 Hz(经典值), 输出频率 = 输入 / 分频值。
 * 100Hz 的分频值: (1193182 + 100/2) / 100 = 11932, 实际 99.9985Hz。
 */
#define PIT_BASE_FREQ 1193182U
#define PIT_HZ        100U
#define PIT_DIVISOR   11932U

/*
 * 命令口 0x43, 通道 0 数据口 0x40。
 * 命令字 0x36 = 00 11 011 0:
 *   通道 0 / 先低字节后高字节 / 方式 3(方波) / 二进制计数。
 */
#define PIT_CMD_PORT  0x43
#define PIT_CH0_PORT  0x40
#define PIT_MODE3     0x36

/* 按 hz 编程通道 0。调用时 IF=0(初始化阶段), 内部不关中断。 */
void pit_init(uint32_t hz);

#endif /* PIT_H */
