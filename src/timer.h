/*
 * 来源声明 —— 详见 docs/AI-使用记录.md
 *   AI 生成: 本文件全部内容(2026-11-21, M9 Task 1), 原档位 ⚪(常量与原型)。
 *   队员验证: Task 1 验收时核对接口与自检输出。
 */

#ifndef TIMER_H
#define TIMER_H

#include <stdint.h>

/* 8259A 的 IRQ0 —— 8254 PIT 通道 0 占用的中断线。
   重映射后向量号 = IDT_IRQ_BASE + 0 = 0x20。 */
#define TIMER_IRQ 0

/* 编程 PIT + 注册 IRQ0 handler + 解屏蔽。调用时 IF=0。 */
void timer_init(uint32_t hz);

/* 自启动以来累计的 tick 数(单核 64 位读, 无需锁)。 */
uint64_t timer_ticks(void);

/* 100Hz 下等待至少 20 个 tick; 成功返回 0, 超时返回 -1。 */
int timer_self_test(void);

#endif /* TIMER_H */
