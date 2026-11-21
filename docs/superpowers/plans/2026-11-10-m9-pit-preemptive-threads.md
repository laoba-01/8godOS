# M9 — PIT 定时器与抢占式内核线程 实施计划

> **执行者**:项目作者本人。项目约定:**内核代码由作者亲手写**,AI 只做设计/审阅/验收标准。
> **档位**:🔴 作者写 / 🟡 AI 骨架 + 作者填空 / ⚪ AI 写样板(判据:这段代码是否承载 M9 要教的概念)。
> **步骤**:每个任务末尾是验收动作与期望输出,不是"跑测试套件"。
> **效率出口**:可随时说"你直接写",但要报一句原档位,并记入 `docs/AI-使用记录.md`。

**Goal:** 让内核第一次拥有时间感(100Hz PIT tick)和并发执行能力(抢占式 round-robin 内核线程),为 M10 的用户态/系统调用打基础。

**Architecture:** 分三层,依赖单向:
1. `pit.c` 只负责把 8259A 的 IRQ0 变成 100Hz 的硬件节拍;
2. `timer.c` 只负责 IRQ0 的中断处理与 tick 计数,并通知调度器"该考虑切换了";
3. `sched.c` 只负责线程结构、每线程内核栈、round-robin 选线程与上下文切换;`switch.asm` 只做寄存器现场的保存/恢复。

抢占点只有一个:**`irq_dispatch` 在 `pic_send_eoi()` 之后调用 `sched_preempt()`**。协作让出是第二个入口 `thread_yield()`。两者都最终落到 `context_switch()`。

**Tech Stack:** NASM 2.16 / GCC 13.3(`-ffreestanding -nostdlib -mno-sse -mno-red-zone -mcmodel=large -O2`)/ ld / QEMU 8.2.2 / GRUB multiboot2 / WSL2 Ubuntu 24.04

**Spec:** 本计划 §0「范围与目标」+ `计划书.md` 附录第 4 项「定时器/多任务/系统调用/用户态」的**前半部分**。M9 只做定时器 + 抢占式内核线程;用户态、系统调用、TSS/ring3 留给 M10。M9 完成后,把 §0 回填进 `计划书.md` 作为 §M9。

---

## 0. 范围与目标(本计划的 spec)

### 0.1 做什么

- **PIT**:8259A 的 IRQ0 接到 8254 PIT 通道 0,频率 100Hz;解屏蔽 IRQ0(IMR 从 `0xFD` 变为 `0xFC`);tick 计数。
- **调度器**:静态线程表(上限 8)、每线程 16KB 内核栈(从 M8 的 `kmalloc` 分配)、`thread_create` / `thread_yield` / `thread_exit`、round-robin。
- **上下文切换**:`switch.asm` 保存/恢复 callee-saved 寄存器;新线程从 `thread_entry_trampoline` 起步。
- **抢占**:IRQ0 处理函数只置 `need_resched`;`irq_dispatch` 在 **EOI 之后**调用 `sched_preempt()`,在本次中断返回前完成切换;显式 `thread_yield()` 是另一个入口。
- **自检**:PIT tick、协作切换、双线程抢占、线程退出/主线程恢复;M6/M7/M8 全量回归。

### 0.2 明确不做

- 用户态/ring3、TSS、系统调用、`syscall`/`int 0x80`
- 高半区内核重构、GDT 修改(当前 GDT 3 项够用,ring0 线程不需要 TSS)
- SMP、APIC/IOAPIC、多核调度
- 优先级、CFS、sleep/wake、阻塞/信号量/锁、原子等待队列
- 每线程地址空间/CR3 切换(所有线程共享 `kernel_space`)
- FPU/SSE 上下文保存(编译选项 `-mno-sse`,本里程碑不碰 FPU)
- 线程栈回收、guard page、栈溢出检测
- 内核堆/控制台的可重入保护(工作线程不得调用 `kmalloc`/`kfree`/`vga_*`,自检遵守)
- 定时器作为墙钟/RTC、纳秒级精度、tickless
- 看门狗/死锁检测

### 0.3 现状事实(已核实)

| 事实 | 值/位置 | 对本计划的影响 |
|---|---|---|
| GDT | `boot.asm` 3 项:null / 0x08 code / 0x10 data | ring0 线程够用,不改 |
| TSS | 无 | 不切 ring3,不需要 `TSS.RSP0` |
| IDT | 256 项,32~47 已填中断门(`0x8E`),stub 48 个 | IRQ0 的门和 stub 已存在 |
| IRQ0 | 已注册在向量 32,当前被 PIC 屏蔽 | M9 只解屏蔽,不改 IDT/stub |
| `regs_t` | 20 qword;完整栈帧 22 qword;`isr.asm` 不动 | 中断现场保存在**当前线程的内核栈**上 |
| 内核栈 | `.bootstrap` 里 16KB,`stack_top` 在 `_start64` 设置 | 主线程(线程 0)继续用这条栈 |
| 堆 | `VM_HEAP_BASE = 0xFFFF800000000000`,16MB,按需分页 | 线程栈从这里分配,第一次写会 `#PF` |
| 地址空间 | 所有代码共享 `kernel_space`;高半区堆已映射 | 调度器**不切 CR3** |
| 编译选项 | `-mno-sse -mno-red-zone -mcmodel=large` | 不保存 FPU/SSE;栈向下生长,无 red zone 顾虑 |
| `irq_dispatch` | handler → `pic_send_eoi()` | M9 在 EOI 之后插入 `sched_preempt()` |

### 0.4 调度模型

```
状态: UNUSED → RUNNABLE → RUNNING → DEAD
                 ↑           │
                 └───────────┘   (被抢占/让出)

线程 0 = 主线程(kmain 的执行流),状态 RUNNING,永不退出。
线程 1..7 = thread_create 创建,初始 RUNNABLE。
```

- **选线程**:从当前线程下标 +1 开始环形扫描,取第一个 `RUNNABLE`;跳过 `RUNNING`(自己)和 `DEAD`;找不到就继续跑当前线程。
- **抢占粒度**:每个 tick 都置 `need_resched`(`SCHED_QUANTUM_TICKS = 1`)。100Hz 下最多 10ms 一个时间片。
- **切换点**:
  1. `irq_dispatch()` 发完 EOI → `sched_preempt()`;
  2. 线程主动 `thread_yield()`;
  3. 线程 `thread_exit()`。
- **不切换点**:任何异常 panic 路径、`cli` 临界区、`timer_irq` 内部(它只置标志)。

### 0.5 关键常量

| 常量 | 值 | 来源/理由 |
|---|---|---|
| PIT 基准频率 | `1193182` | 8254 的输入时钟(经典值) |
| 调度频率 | `100` Hz | 10ms 时间片,QEMU 下 tick 足够密 |
| PIT 分频值 | `11932` | `(1193182 + 100/2) / 100`,实际 99.9985Hz |
| PIT 命令口 | `0x43` | 通道 0,先低字节后高字节,模式 3,二进制 |
| PIT 通道 0 数据口 | `0x40` | 写入分频值低/高字节 |
| PIT 命令字 | `0x36` | `00 11 011 0`:ch0 / lobyte-hibyte / mode 3 / binary |
| IRQ0 向量 | `32` (`0x20`) | `IDT_IRQ_BASE + 0` |
| 期望 IMR | `0xFC` | IRQ0 + IRQ1 解屏蔽,其余保持屏蔽 |
| 最大线程数 | `8` | 线程 0 + 7 个创建槽;静态数组 |
| 线程栈大小 | `0x4000`(16KB) | 4 页;足够自检,不回收 |
| 栈分配大小 | `0x5000`(20KB) | 16KB + 4KB 对齐余量,保证栈顶/栈底页对齐 |
| 抢占时间片 | `1` tick | `SCHED_QUANTUM_TICKS` |
| 自检等待 | `25` ticks | 250ms,足够两次以上轮转 |

### 0.6 新线程初始栈布局

`thread_create()` 分配的栈顶按 4KB 对齐。初始帧从高地址往低地址摆:

```
高地址(栈顶, 4096 对齐)
top          ┌────────────────┐
top - 8      │ trampoline     │ ← context_switch 的 ret 目标
top - 16     │ 0              │ ← rbp
top - 24     │ 0              │ ← rbx
top - 32     │ 0              │ ← r12
top - 40     │ 0              │ ← r13
top - 48     │ 0              │ ← r14
top - 56     │ 0              │ ← r15; 初始 t->rsp = top - 56
             │ ......         │
stack_base   └────────────────┘
低地址
```

`context_switch` 的寄存器契约:

- 参数:`rdi = &prev->rsp`,`rsi = next->rsp`;
- 压栈顺序:**`rbp` → `rbx` → `r12` → `r13` → `r14` → `r15`**(6 个 callee-saved,48 字节);
- `mov [rdi], rsp` 保存旧栈;`mov rsp, rsi` 换新栈;
- 恢复顺序相反:`r15` → `r14` → `r13` → `r12` → `rbx` → `rbp`;最后 `ret`;
- **不保存/恢复 RFLAGS**;IF 由调用点管理(见 §0.7);
- 新线程第一次运行时,`ret` 弹出 `trampoline`,此时 `rsp = top`,16 字节对齐。

`thread_entry_trampoline` 的契约:

1. `sti` —— 新线程第一次运行必须开中断,否则永远不会被 tick 抢占;
2. `call thread_entry` —— C 侧读 `current->fn` 并调用;
3. 函数返回后 `thread_entry` 调 `thread_exit()`;若意外返回,`cli; hlt` 死循环兜底。

### 0.7 IF 规则表

| 场景 | 进入时 IF | 谁恢复 IF | 说明 |
|---|---|---|---|
| 中断门进入 `isr_common` | 0 | `iretq` 恢复被打断代码的 RFLAGS | `0x8E` 中断门自动清 IF |
| `sched_preempt()`(从 `irq_dispatch`) | 0 | 旧线程:返回后 `iretq`;新线程:trampoline `sti` | 抢占路径**不要**在 `sched_preempt` 里 `sti` |
| `thread_yield()`(线程主动) | 1 | 自己 `cli` 切换,恢复后 `sti` | 只允许线程上下文、IF=1 时调用 |
| 新线程第一次运行 | 0(刚从 `ret` 进来) | trampoline 的 `sti` | 见 §0.6 |
| `thread_exit()` | 1 | 不再恢复(线程已死) | `cli` 后切换,永不返回 |
| 异常 panic | 0 | 不恢复 | `cli; hlt` 停机 |

**最容易踩的坑**:在抢占路径里顺手加 `sti`,会让中断处理重入;在 trampoline 里漏掉 `sti`,新线程会一直关中断跑,主线程再也回不来。

### 0.8 EOI 顺序(本里程碑的核心约束)

```
timer IRQ0
  → isr_common 保存现场到当前线程栈
  → irq_dispatch()
      → timer_irq(): ticks++; sched_tick()  // 只置 need_resched
      → pic_send_eoi(0)                    // 先向 PIC 交收据
      → sched_preempt()                    // 后切栈
  → 旧线程的 irq_dispatch/isr_common 帧留在旧栈
  → 新线程从自己的栈继续
```

**EOI 必须在 `sched_preempt()` 之前**。若先切栈再发 EOI,新线程恢复时不会替旧线程补发;PIC 的 ISR 位一直亮着,IRQ0 从此不再进来,系统只剩第一个线程在跑。负对照见 Task 3 Step 4。

---

## Global Constraints

- 所有构建与运行**在 WSL 里**执行(`cd /mnt/d/8GodOS`)。Windows 侧只编辑文件。
- `make` 必须**零警告**通过(`-Wall -Wextra`);`ld` 仍只有 M5 那两条(`boot.o` 缺 `.note.GNU-stack`;`kernel.elf` 有 RWX LOAD 段),**不新增**。新增 `switch.asm` 必须带 `section .note.GNU-stack noalloc noexec nowrite progbits`。
- **初始化顺序不可颠倒**:
  `idt_init()` → `vm_init()` → `pmm_init()` → `heap_init()` → `sched_init()` → `pic_init()` → `timer_init(100)` → `pic_unmask(1)` → `keyboard_init()` → M8 自检 → `timer_self_test()` → `sched_self_test()` → `Hello` → 主循环 `sti; hlt`。
  - `sched_init` 在 `timer_init` 之前:任何 IRQ0 到来前线程 0 必须已存在。
  - `heap_init` 在 `sched_init` 之前:线程栈要从 `kmalloc` 分配。
  - `pic_init` 在 `timer_init` 之前:`timer_init` 内部会调 `pic_unmask(0)`。
  - M8 自检在 `timer_self_test` 之前:前者在 IF=0 下跑,不希望被 tick 打断。
- 中断路径(M6 stub/common、`regs_t` 20 qword、完整 22 qword 栈帧、16 字节对齐)**原样继承**;本里程碑不改 `isr.asm`、不改 `regs_t`、不改 IDT 门。
- 所有线程共享 `kernel_space` 与同一个 CR3;调度器**不切换 CR3**。
- 所有线程共享内核堆和控制台,但 **M9 不提供可重入保护**:
  - 工作线程(非主线程)不得调用 `kmalloc` / `kfree` / `vga_*`;
  - 自检遵守:worker 只读写自己的 `volatile` 计数器和 `volatile` 停止标志;
  - 主线程打印自检结果时,worker 已停止或不再输出。
- 线程栈必须从 `kmalloc` 分配并**预 fault 整段**:分配 `0x5000`,按 4KB 向上对齐出 16KB 的栈,然后对 4 个页各写一个字节。原因:栈也在按需分页的堆区,若第一次使用某页时恰好在中断/函数调用压栈,CPU 压异常帧会再次落到未映射页 → `#DF` → triple fault。预 fault 在**主线程的启动栈**上完成,那里已映射。
- 线程 0 是主线程,永不退出;`thread_exit()` 发现 `current->id == 0` 应打印错误并停机。
- 工作线程不打印、不分配;自检输出只由主线程在 worker 停止后产生。
- 取证一律复用:`sendkey` / `memsave 0xb8000 4000` + `python3 tools/decode_vga.py` / `-d int` / QEMU monitor。**不新增取证脚本**。
- 不要跑 `make clean`:它会删掉整个 `build/`;用 `make -B` 强制重编。
- 每个任务结束提交一次;commit message 用 `M9: ...` 前缀。作者本人提交,AI 生成的代码也以作者名义提交,来源以文件头声明与 `docs/AI-使用记录.md` 为准。
- 每个新增源文件开头必须有 `来源声明 —— 详见 docs/AI-使用记录.md`,写清本文件哪部分由谁写、哪部分走了效率出口。
- `Makefile` 里每个新 `.o` 规则照现有风格列出该 `.c` 的 `#include` 头文件依赖;Task 3 给 `irq.o` / `timer.o` 的依赖各加 `src/sched.h`。

---

## Review Focus

规格没写、但最可能咬到人的五类失败模式,各自在所属任务里钉一条验收:

1. **EOI 与切栈的顺序** —— 先 `sched_preempt()` 再 `pic_send_eoi()`,IRQ0 的 ISR 位永远不清,定时器只来一次;症状是"第一个线程跑飞,主线程再也不回来"。→ Task 3 Step 2/4。
2. **新线程初始栈布局/对齐错** —— `ret` 目标不是 trampoline、少摆一个 callee-saved 槽、`rsp` 不是 `top-56`,第一次 `ret` 就跳 0 或 `#GP`。→ Task 2 Step 3/5。
3. **IF 状态跨切换丢失** —— trampoline 漏 `sti` → 新线程关中断跑,永远不被抢占;抢占路径多 `sti` → 中断重入。→ Task 2 Step 3、Task 3 Step 3。
4. **线程栈没有预 fault** —— 栈页在第一次压栈时才缺页,CPU 的异常帧也落在未映射页 → `#DF`/triple fault,症状是"线程刚开始跑就黑屏重启"。→ Task 2 Step 2/5。
5. **调度器选到 DEAD / 没有可跑线程** —— `pick_next` 不跳过 DEAD,会把死线程的栈再装回 RSP;线程 0 退出则系统无主。→ Task 4 Step 1。

---

## File Structure

| 文件 | 动作 | 档 | 职责 |
|---|---|---|---|
| `src/pit.h` | 新增 | ⚪ | PIT 端口、命令字、`pit_init` 原型 |
| `src/pit.c` | 新增 | 🔴 | 8254 通道 0 编程(写 `0x43`/`0x40`),不碰中断 |
| `src/timer.h` | 新增 | ⚪ | `timer_init` / `timer_ticks` / `timer_self_test` 原型 |
| `src/timer.c` | 新增 | 🔴 | IRQ0 handler、tick 计数、注册 IRQ0、`sched_tick()` 调用、自检(🟡) |
| `src/sched.h` | 新增 | ⚪ | 线程状态/结构、常量、`thread_*`/`sched_*` 原型 |
| `src/sched.c` | 新增 | 🔴 | 线程表、`thread_create`、`thread_yield`、`thread_exit`、`sched_preempt`、`pick_next`、自检(🟡) |
| `src/switch.asm` | 新增 | 🔴 | `context_switch` 的压栈/换栈/弹栈/`ret`;`thread_entry_trampoline` |
| `src/irq.c` | 改 | 🔴 | `irq_dispatch` 在 `pic_send_eoi()` 之后加一行 `sched_preempt()` |
| `src/kernel.c` | 改 | 🟡 | `sched_init()`/`timer_init(100)` 初始化顺序;调用 `timer_self_test`/`sched_self_test`;主循环不变 |
| `Makefile` | 改 | ⚪ | `pit.o` / `timer.o` / `sched.o` / `switch.o` 规则与链接项 |
| `计划书.md` | 改 | 🟡 | 新增 §M9;进度改 M0~M9;订正 M7 的 IMR 期望 |
| `README.md` | 改 | 🟡 | 进度表加 M9 行 |
| `docs/AI-使用记录.md` | 改 | 🟡 | 逐文件表 + 本次会话记录 |
| `docs/superpowers/plans/2026-10-09-m7-pic-keyboard.md` | 改 | ⚪ | 订正 M7 的 IMR 期望:`0xFD` → `0xFC` |

**分层的理由(要能讲出来)**:
- `pit.c` 只懂 8254 的端口和分频,不懂 IRQ 分发;
- `timer.c` 只懂"IRQ0 来了要计数并通知调度器",不懂怎么选线程;
- `sched.c` 只懂线程状态和选线程,不懂硬件节拍;
- `switch.asm` 只懂寄存器现场,不懂调度策略。
换定时器频率只动 `timer.c` 的调用参数;换调度算法只动 `sched.c`;换上下文保存范围只动 `switch.asm`。

---

## Task 1: PIT 100Hz + IRQ0 tick

**Files:**
- Create: `src/pit.h`、`src/pit.c`
- Create: `src/timer.h`、`src/timer.c`
- Modify: `src/kernel.c`(初始化顺序 + 调用 `timer_self_test()`)
- Modify: `Makefile`(`pit.o` / `timer.o` 规则与链接项)

**Interfaces:**
- Produces:
  - `void pit_init(uint32_t hz);`
  - `void timer_init(uint32_t hz);`
  - `uint64_t timer_ticks(void);`
  - `int timer_self_test(void);`
  - 常量:`PIT_BASE_FREQ 1193182U`、`PIT_HZ 100U`、`PIT_DIVISOR 11932U`、`PIT_CMD_PORT 0x43`、`PIT_CH0_PORT 0x40`、`PIT_MODE3 0x36`、`TIMER_IRQ 0`。
- Consumes:`irq_register()`(irq.h)、`pic_unmask()`(pic.h)、`outb()`/`inb()`(io.h)、`IDT_IRQ_BASE`(idt.h)。

- [ ] **Step 1: 先写 RED 自检与桩**

`timer_self_test()` 先写成:
1. `sti`;
2. 记 `start = timer_ticks()`;
3. 循环最多 `100000000` 次(每次 `pause`),直到 `timer_ticks() - start >= 20`;
4. 成功打印 `M9/PIT: hz=100 ticks=%lu PASS`,返回 0;
5. 超时打印 `M9/PIT: FAIL ticks=%lu`,返回 -1。

同时 `pit_init()` 先留空(参数用 `(void)hz;` 消掉 `-Wextra` 的未使用警告),`timer_irq()` 先写成空实现(不累加 tick,参数用 `(void)r;`),`timer_init()` 照常注册 handler、`pic_unmask(0)`。这样即使有杂散 IRQ0 也不会累加 tick,也不会打出 `unhandled IRQ`。

- [ ] **Step 2: 跑 RED**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
{ sleep 10; echo 'memsave 0xb8000 4000 build/m9_t1_red.bin'; sleep 0.5; echo quit; } \
  | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256
python3 tools/decode_vga.py build/m9_t1_red.bin
```

Expected:屏幕出现 `M9/PIT: FAIL ticks=0`,随后 `M9/PIT: self-test failed, halt`。

> **订正(2026-11-21 实测)**:RED 的超时循环是 1 亿次 `pause`,QEMU TCG 下约需 30~45 秒;按上面 `sleep 10` 取屏只能看到 M8 自检后的空白,会误判为挂死。RED 取证请用 `sleep 45`(外层 `timeout 70s`)。GREEN 一旦 tick 达到 20 就提前退出,`sleep 15` 足够。

- [ ] **Step 3: 实现 PIT 与 IRQ0 handler**

契约:
- `pit_init(hz)`:
  - 计算 `divisor = (PIT_BASE_FREQ + hz / 2) / hz`;`hz == 0` 或 `divisor > 65535` 时直接返回(或停机),不要写非法分频;
  - 写 `0x43 ← 0x36`;
  - 写 `0x40 ← divisor & 0xFF`,再写 `0x40 ← divisor >> 8`;
  - 调用时 IF=0(初始化阶段),不需要额外 `cli`。
- `timer_init(hz)`:
  - `ticks = 0`;
  - `pit_init(hz)`;
  - `irq_register(TIMER_IRQ, timer_irq)`;
  - `pic_unmask(TIMER_IRQ)`。
- `timer_irq(regs_t *r)`:
  - `(void)r;`
  - `ticks++;`(`ticks` 声明为 `static volatile uint64_t`)
  - **不打印、不分配、不调 `vga_*`**;
  - 本任务先不调 `sched_tick()`(Task 3 再加)。
- `timer_ticks()`:返回 `ticks`(单核 64 位读,无需锁)。
- `timer_self_test()` 会 `sti` 并**保持 IF=1**;调用点之后的中断是开着的,后面的 `sched_self_test()` 依赖这一点。
- `kernel.c` 顺序:`pic_init()` → `timer_init(100)` → `pic_unmask(1)` → `keyboard_init()`;`timer_self_test()` 放在 `heap_self_test()` 之后、`Hello` 之前。自检返回 -1 时打印 `M9/PIT: self-test failed, halt` 并 `cli; hlt` 停机。

- [ ] **Step 4: 跑 GREEN**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
{ sleep 10; echo 'memsave 0xb8000 4000 build/m9_t1_green.bin'; sleep 0.5; echo quit; } \
  | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256
python3 tools/decode_vga.py build/m9_t1_green.bin
```

Expected:
- `M9/PIT: hz=100 ticks=<n> PASS`,其中 `<n> >= 20`(自检在 tick 越过 20 后才退出,通常是 20~22,不要求恰好 20)
- 后续 M8 自检仍全 PASS,`Hello, kernel!` 正常。

- [ ] **Step 5: 核 IMR 与 IRQ 向量**

1. IMR:在 monitor 里 `i /b 0x21`,期望 `0xfc`(IRQ0+IRQ1 解屏蔽);或临时在 `pic_unmask(1)` 后 `vga_printf("M9: IMR=0x%02x\n", inb(0x21));`,测完删除。
2. `-d int` 计数:

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 10; echo quit; } | \
  qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 -d int -D build/m9_t1_int.log'
grep -c 'v=20' build/m9_t1_int.log
```

Expected:`grep -c` 输出接近 1000(10 秒 × 100Hz),至少 > 100。

- [ ] **Step 6: 负对照(可选但推荐)**

临时把 `timer_init()` 里的 `pic_unmask(TIMER_IRQ)` 改成 `pic_mask(TIMER_IRQ)`(或删掉 `pit_init` 的写端口),重跑 Step 2。Expected:`M9/PIT: FAIL ticks=0`,自检在有限循环内退出,不挂死。取证等待同 Step 2 的订正(`sleep 45`)。测完还原并复验 PASS。

- [ ] **Step 7: Commit**

```bash
git add src/pit.h src/pit.c src/timer.h src/timer.c src/kernel.c Makefile \
        docs/superpowers/plans/2026-11-10-m9-pit-preemptive-threads.md
git commit -m "M9: PIT 100Hz + IRQ0 tick"
```

---

## Task 2: 调度器骨架、线程栈与上下文切换(协作式)

**Files:**
- Create: `src/sched.h`、`src/sched.c`
- Create: `src/switch.asm`
- Modify: `src/kernel.c`(调用 `sched_init()`、调用 `sched_self_test()`;失败时打印 `M9/SCHED: self-test failed, halt` 并停机)
- Modify: `Makefile`(`sched.o` / `switch.o` 规则与链接项)

**Interfaces:**
- Produces:
  - `void sched_init(void);`
  - `int thread_create(const char *name, void (*fn)(void));`
  - `void thread_yield(void);`
  - `void thread_exit(void) __attribute__((noreturn));`
  - `void sched_tick(void);`(置 `need_resched`,本任务先不被 IRQ 调用)
  - `void sched_preempt(void);`(检查 `need_resched`,选下一个线程并切换)
  - `uint64_t sched_switches(void);`
  - `int sched_self_test(void);`(本任务只含协作测试;Task 3 再加抢占测试)
  - `void context_switch(uint64_t *save_rsp, uint64_t new_rsp);`
  - `void thread_entry_trampoline(void);`
  - `void thread_entry(void);`(C 侧,由 trampoline 调用)
  - 常量:`SCHED_MAX_THREADS 8`、`THREAD_STACK_SIZE 0x4000`、`THREAD_STACK_ALLOC 0x5000`、`SCHED_QUANTUM_TICKS 1`。
- Consumes:`kmalloc()`(heap.h)、`vga_printf()`(vga.h)、`timer_ticks()`(timer.h,自检用)。

- [ ] **Step 1: 先写 RED 自检与桩**

`sched_self_test()` 的协作部分:
1. 记 `sw0 = sched_switches()`(**在创建之前** —— Task 3 的 tick 可能在 `thread_create` 返回前就抢先跑完 coop,把差值吃掉);
2. 创建 `coop` 线程;失败则打印 `M9/SCHED: FAIL create`;
3. `coop_fn`:循环 3 次,`coop_count++` 后 `thread_yield()`;循环结束置 `coop_done = 1`,调 `thread_exit()`;
4. 主线程循环最多 `100000` 次:若 `coop_done` 未置,则 `thread_yield()`;
5. 检查 `coop_done == 1`、`coop_count == 3`、`sched_switches() - sw0 >= 6`;
6. 成功打印 `M9/SCHED: coop count=3 switches=%lu PASS`,返回 0;否则打印 `M9/SCHED: coop FAIL count=%lu switches=%lu`,返回 -1。

先让 `thread_create()` 返回 -1(参数用 `(void)name; (void)fn;` 消警告)、`thread_yield()` 空操作、`sched_init()` 只建线程 0。RED 期望 `M9/SCHED: FAIL create`。

- [ ] **Step 2: 实现线程表与栈分配**

`sched.h` 先 `#include <stdint.h>` 与 `<stddef.h>`(后面要用 `size_t`),再定义结构:

```c
typedef enum {
    THREAD_UNUSED = 0,
    THREAD_RUNNABLE,
    THREAD_RUNNING,
    THREAD_DEAD,
} thread_state_t;

typedef struct {
    uint64_t rsp;              /* context_switch 保存的栈指针 */
    uint8_t *stack_base;       /* 对齐后的 16KB 栈底;线程 0 为 NULL */
    size_t stack_size;
    void (*fn)(void);
    const char *name;          /* 指向调用者持有的字符串字面量, 不拷贝 */
    thread_state_t state;
    uint64_t id;
} thread_t;
```

`thread_create()` 契约:
1. 从下标 1 开始找 `THREAD_UNUSED` 槽;没有返回 -1;
2. `raw = kmalloc(THREAD_STACK_ALLOC)`;NULL 返回 -1;
3. `stack_base = (uint8_t *)(((uintptr_t)raw + 4095U) & ~(uintptr_t)4095U)`;`stack_size = THREAD_STACK_SIZE`;栈顶 `top = stack_base + THREAD_STACK_SIZE`,4KB 对齐;
4. **预 fault 4 个页**:`for (i = 0; i < THREAD_STACK_SIZE; i += 4096) ((volatile uint8_t *)stack_base)[i] = 0;` —— 这几次写会在主线程的启动栈上触发 `#PF`,把栈页全部映射;
5. 摆初始帧:见 §0.6,`top-8 = trampoline`,`top-16..top-56 = 0`,`t->rsp = top - 56`;
6. 填 `fn`/`name`/`id`/`state = RUNNABLE`;
7. 返回 `id`。
   - 栈块不回收;`THREAD_STACK_ALLOC - THREAD_STACK_SIZE` 的对齐余量也不回收。M9 允许泄漏。

> **订正(2026-11-21 实测)**:M8 的 `heap_self_test()` 末尾用 `fill = kmalloc(free_total)` 占满堆尾部且不释放,16MB 堆在 M8 自检后可用空间为 0 —— `thread_create()` 的 `kmalloc(0x5000)` 必然失败,症状是 `M9/SCHED: FAIL create`。Task 2 已在该自检末尾、合并测试**之后**补 `kfree(fill)` / `kfree(d)`。释放不能提前:提前释放会让 first-fit 直接从尾部大块满足 `d`,合并测试再次假通过。

- [ ] **Step 3: 实现调度核心与 `switch.asm`**

`sched_init()`:
- 全部槽清零(`THREAD_UNUSED`);
- 线程 0:`id = 0`,`name = "main"`,`state = RUNNING`,`rsp = 0`,`stack_base = NULL`,`fn = NULL`;
- `current = &threads[0]`;`need_resched = 0`;`switches = 0`;
- `current` 是指向静态 `threads[]` 的指针,`need_resched` 声明为 `static volatile int`(IRQ 上下文写、线程上下文读)。

`pick_next()`:
- 从 `current` 的下标 +1 开始环形扫描;
- 返回第一个 `THREAD_RUNNABLE`;
- 跳过 `THREAD_RUNNING` 与 `THREAD_DEAD`;
- 找不到返回 `current`。

`thread_yield()`:
- 只允许线程上下文、IF=1 时调用;
- `cli`;`need_resched = 1`;`sched_preempt()`;`sti`。
  - 若切换到别的线程,`sti` 在本线程恢复执行时才执行;这正是想要的。

`sched_preempt()`:
- `if (!need_resched) return; need_resched = 0;`
- `next = pick_next(); if (next == current) return;`
- `thread_t *prev = current;`(必须在改 `current` 之前留旧指针,`context_switch` 要存进 `prev->rsp`)
- 若 `current->state == THREAD_RUNNING`,改 `THREAD_RUNNABLE`;
- `next->state = THREAD_RUNNING`;`current = next`;`switches++`;
- `context_switch(&prev->rsp, next->rsp);`
- 返回时 `current` 已是切回来的线程(由切回它的那次 `sched_preempt` 设置)。

`sched_tick()`:
- `need_resched = 1;`(本任务还没有调用者;Task 3 让 `timer_irq` 调它)。

`thread_exit()`:
- 若 `current->id == 0`:打印 `M9: main thread exit`,`cli; hlt` 停机(线程 0 不允许退出);
- **先 `cli`**,再 `current->state = THREAD_DEAD`(顺序反了会给 tick 一个窗口,让它从已死线程切走);
- `need_resched = 1`;`sched_preempt()`;
- 兜底 `for (;;) { cli; hlt; }`(死线程不会再被选中)。

`thread_entry()`:
- `current->fn();`
- `thread_exit();`

`switch.asm`:
- 按 §0.6 的寄存器契约实现 `context_switch`;
- `thread_entry_trampoline`:`sti; call thread_entry; cli; hlt; jmp $`;
- 文件末尾加 `section .note.GNU-stack noalloc noexec nowrite progbits`。

- [ ] **Step 4: 跑 GREEN(协作)**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
{ sleep 10; echo 'memsave 0xb8000 4000 build/m9_t2_green.bin'; sleep 0.5; echo quit; } \
  | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256
python3 tools/decode_vga.py build/m9_t2_green.bin
```

Expected:
- 输出格式 `M9/SCHED: coop count=3 switches=%lu PASS`,检查 `switches >= 6`(Task 2 阶段通常正好是 8;Task 3 之后 timer 抢占也会计入,值会更大);
- `M9/PIT` 与 M8 自检仍 PASS,`Hello, kernel!` 正常。

- [ ] **Step 5: 负对照(可选但推荐)**

把 `thread_create()` 的 `t->rsp = top - 56` 临时改成 `t->rsp = top`(少摆 7 个 qword)。重跑 Step 4。Expected:第一次切到新线程时 `#GP`/triple fault,屏幕停在异常或黑屏重启,**没有** `coop PASS`。测完还原并复验 PASS。

- [ ] **Step 6: 核栈对齐**

在 `thread_entry_trampoline` 的 `call thread_entry` **之前**临时加:

```asm
test rsp, 15
jnz .align_bad
```

`.align_bad` 里 `cli; hlt`。Expected:新线程第一次运行不触发 `.align_bad`(trampoline 入口 `rsp = top`,16 字节对齐;`call` 压 8 字节后 C 函数入口 `rsp % 16 == 8`,符合 SysV)。测完删除这段临时检查。

- [ ] **Step 7: Commit**

```bash
git add src/sched.h src/sched.c src/switch.asm src/kernel.c Makefile
git commit -m "M9: scheduler + context switch + cooperative thread"
```

---

## Task 3: 抢占式轮转(IRQ0 → 调度器)

**Files:**
- Modify: `src/timer.c`(`timer_irq` 调 `sched_tick()`)
- Modify: `src/irq.c`(`irq_dispatch` 在 EOI 后调 `sched_preempt()`)
- Modify: `src/sched.c`(自检加抢占部分)
- Modify: `src/kernel.c`(无新调用;确认自检顺序)
- Modify: `Makefile`(`irq.o` / `timer.o` 的依赖各加 `src/sched.h`)

**Interfaces:**
- Consumes:`sched_tick()` / `sched_preempt()`(Task 2 已产出)、`timer_ticks()`。
- Produces:抢占路径;`sched_self_test()` 增加 `M9/SCHED: preempt ... PASS`。

- [ ] **Step 1: 先写 RED 自检**

在 `sched_self_test()` 里追加抢占部分:
1. 置 `spin_a = 0`,`spin_b = 0`,`sched_stop = 0`;记 `sw0 = sched_switches()`(在创建 A/B 之前);
2. 创建 `spinA` / `spinB` 两个线程;失败打印 `M9/SCHED: preempt FAIL create`;
3. `spin_a_fn`:`while (!sched_stop) spin_a++;` 循环结束置 `a_done = 1`,调 `thread_exit()`;
4. `spin_b_fn` 同理;
5. 主线程记录 `t0 = timer_ticks()`(等待循环之前),循环最多 `100000000` 次(`pause`),直到 `timer_ticks() - t0 >= 25`;
6. 若 25 tick 没等到:打印 `M9/SCHED: preempt FAIL ticks=...`,返回 -1;
7. `sched_stop = 1`;
8. 记 `t1 = timer_ticks()`;循环最多 `100000000` 次(`pause`),直到 `a_done && b_done` 或 `timer_ticks() - t1 >= 25`(给 A/B 最多 25 tick 收尾,同时避免 RED 下空转太久);
9. 检查 `spin_a > 0`、`spin_b > 0`、`sched_switches() - sw0 >= 20`;
10. 成功打印 `M9/SCHED: preempt A=%lu B=%lu switches=%lu PASS`;否则打印 `... FAIL ...`。

先不改 `timer_irq`/`irq_dispatch`。RED 期望:A/B 都是 0,主线程因 tick 仍在跑而能打印 `M9/SCHED: preempt FAIL A=0 B=0 ...`,不挂死。

- [ ] **Step 2: 接上抢占路径**

- `timer_irq()`:在 `ticks++` 之后调 `sched_tick();`。
- `irq_dispatch()`:把顺序固定为

```c
if (fn != NULL) {
    fn(r);
} else {
    vga_printf("unhandled IRQ %lu\n", (unsigned long)irq);
}

pic_send_eoi((uint8_t)irq);   /* 先交收据 */
sched_preempt();              /* 后切栈 */
```

- 不要在 `sched_preempt()` 里加 `sti`;不要在 `timer_irq()` 里切栈。
- `irq.c` 增加 `#include "sched.h"`。

> **订正(2026-11-21 实测)**:接上抢占后 `thread_create()` 必须做成 IF=0 的临界区。编译器会把 `t->state = THREAD_RUNNABLE`(非 volatile)排到 4 个栈页的预 fault 之间;定时器若在这个窗口抢占,`pick_next` 会选中新线程,而它的初始帧 `top-56` 所在页还没映射 → `context_switch` 的 `pop` 触发 `#PF`,异常帧又落在同一页 → `#DF` → triple fault。修法:`thread_create` 全程 `irq_save`/`irq_restore`(保存/恢复 IF),并在 `state=RUNNABLE` 前加 `__asm__ volatile ("" ::: "memory")` 发布屏障。Step 5 的 `-d int` 正是靠 `v=08` 抓到这次竞态;修复后需跑多轮确认 `v=08=0`。

- [ ] **Step 3: 跑 GREEN(抢占)**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
{ sleep 10; echo 'memsave 0xb8000 4000 build/m9_t3_green.bin'; sleep 0.5; echo quit; } \
  | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256
python3 tools/decode_vga.py build/m9_t3_green.bin
```

Expected:
- `M9/SCHED: coop ... PASS`
- 输出格式 `M9/SCHED: preempt A=%lu B=%lu switches=%lu PASS`,检查 `A > 0`、`B > 0`、`switches >= 20`
- M8 自检与 `Hello` 正常。

- [ ] **Step 4: 负对照(EOI 顺序)**

临时把 `irq_dispatch()` 改成先 `sched_preempt()`、后 `pic_send_eoi(irq)`,重跑 Step 3。Expected:第一次 tick 切走后 IRQ0 不再来,主线程无法等到 25 tick;屏幕没有 `preempt PASS`,QEMU 需超时退出(命令加 `timeout 15s`)。记录"卡死/无 PASS"作为证据,测完还原并复验 PASS。

> 若不方便制造超时,也可以把 `pic_send_eoi` 整行临时删掉,效果相同。**不要**把这条负对照留到提交里。

- [ ] **Step 5: `-d int` 核对**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 10; echo quit; } | \
  qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 -d int -D build/m9_t3_int.log'
grep -c 'v=20' build/m9_t3_int.log
grep -c 'v=08' build/m9_t3_int.log
```

Expected:`v=20` 计数 > 100;`v=08`(double fault)为 0。

- [ ] **Step 6: Commit**

```bash
git add src/timer.c src/irq.c src/sched.c src/kernel.c Makefile
git commit -m "M9: preemptive round-robin on IRQ0"
```

---

## Task 4: 线程退出、主线程恢复与全量回归

**Files:**
- Modify: `src/sched.c`(`thread_exit` 的线程 0 守卫、`main resumed` 自检输出)
- Modify: `src/kernel.c`(无新逻辑;确认 `sched_self_test` 返回后主循环照常)

**Interfaces:**
- Consumes:Task 2/3 的 `thread_exit()`、`sched_self_test()`。
- Produces:`M9/SCHED: main resumed PASS`;全量回归证据。

- [ ] **Step 1: 主线程恢复自检**

在抢占测试 A/B 都 `a_done && b_done` 之后,主线程打印 `M9/SCHED: main resumed PASS`。这行必须是**主线程**打的,证明:
- A/B 的 `thread_exit()` 把控制权交回了线程 0;
- `pick_next` 没有选到 DEAD;
- 主线程的栈和上下文完好。

> **订正(2026-11-21 复查)**:只看 `a_done && b_done` 会假通过 —— 两个标志在 `thread_exit()` **之前**置位,worker 被 tick 抢占时仍可能是 RUNNABLE,主线程照样打印 `main resumed PASS`。自检改为在 `thread_exit()` 里 `state = THREAD_DEAD` 之后累加 `dead_count`,并等待 `dead_count == 2`;模拟"worker 只置 done、不退出"时,自检应打印 `dead=1 ... FAIL`,不打印 `main resumed`。

同时检查 `thread_exit()` 的守卫(二选一,做一条即可):
- **负对照 A**:临时让 `pick_next()` 不跳过 `THREAD_DEAD`(把 `state == THREAD_RUNNABLE` 的判据改成 `state != THREAD_UNUSED`)。coop 退出后主线程再 `thread_yield()`,调度器会把 DEAD 的 coop 再装回 RSP。Expected:跳死栈/`#GP`/挂死,没有 `coop PASS`。
- **负对照 B**:临时在 `sched_self_test()` 开头加一句 `thread_exit()`,并把 `thread_exit()` 的 `id == 0` 守卫去掉。Expected:主线程把自己标成 DEAD 后无人可跑,系统停机/挂死。

测完还原,复验正常 PASS。**不要**把负对照留到提交里。

- [ ] **Step 2: 键盘回归**

```bash
{ sleep 10; echo 'sendkey h'; sleep 0.5; echo 'memsave 0xb8000 4000 build/m9_t4_kb.bin'; sleep 0.5; echo quit; } \
  | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256
python3 tools/decode_vga.py build/m9_t4_kb.bin
```

Expected:屏幕出现 `h`;M9/M8 自检全 PASS;没有 `unhandled IRQ`。定时器持续 tick 不应影响键盘字符的最终显示。

- [ ] **Step 3: M8 全量回归**

正常启动,Expected:
- `M8/PMM` 全 PASS;
- `M8/VM` 全 PASS(含 `demand fault`、`space A/B`);
- `M8/HEAP` 全 PASS(含 `coalesce free=0xf0`);
- `Hello, kernel!`。

- [ ] **Step 4: M6 异常回归**

1. `src/kernel.c` 的 `M6_CASE` 改 `1`,重编运行,Expected:`EXCEPTION 0x00 #DE Divide Error` 后停机;测完改回 0。
2. `M6_CASE` 改 `4`,重编运行,Expected:`EXCEPTION 0x0E #PF`、`cr2=0x0000000040000000` 后停机;测完改回 0。
3. 改回 0 后再正常启动一次,确认 M9 自检仍 PASS。

- [ ] **Step 5: 内存大小回归**

分别用 `-m 256` 和 `-m 512` 启动,Expected:
- PMM 的 `total/free` 随内存变化(512MB 时 free 明显更大);
- M9 自检仍 PASS;
- `Hello` 正常。

> **订正(2026-11-21 实测)**:`total` 是 PMM 跟踪上限(1GB 封顶, `PMM_MAX_PHYS`), 256MB 与 512MB 都是 **262144**; 变化的是 `free`(256MB: 65218, 512MB: 130754)。比 M8 记录的 65220/130756 各少 2 帧 —— M9 内核变大, `pmm_init` 保留的内核镜像/页表帧多用了 2 个。

- [ ] **Step 6: Commit**

```bash
git add src/sched.c src/kernel.c
git commit -m "M9: thread exit + main resume + regression"
```

---

## Task 5: 收尾与文档

**Files:**
- Modify: `计划书.md`(新增 §M9;进度改 M0~M9;订正 M7 的 IMR 期望)
- Modify: `README.md`(进度表加 M9 行)
- Modify: `docs/AI-使用记录.md`(逐文件表 + 本次会话记录 + AI 错误)
- Modify: `docs/superpowers/plans/2026-10-09-m7-pic-keyboard.md`(加一行 2026-11-10 订正:M9 解屏蔽 IRQ0 后 IMR 期望为 `0xFC`)
- Modify: `Makefile` 顶部来源声明(加 M9 的 `pit.o`/`timer.o`/`sched.o`/`switch.o`)

- [ ] **Step 1: 零警告 + `ld` 不新增**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B 2>&1 | grep -i warning'
```

Expected:只有 M5 的两条 `ld` 警告;`gcc`/`nasm` 零警告。

- [ ] **Step 2: 全量回归**

按 Task 4 的 Step 2~5 再跑一遍,保留一份最终屏幕 dump(`build/m9_final.bin`)与 `-d int` 日志。Expected:M9/M8/M7/M6 全部通过。

- [ ] **Step 3: 回填文档**

`计划书.md` §M9 至少写清:
- 范围:PIT 100Hz、IRQ0、tick、线程表、16KB 内核栈、round-robin 抢占;
- 关键常量:§0.5 的 PIT 分频/命令字/IMR/栈大小;
- 关键规则:EOI 在切栈**前**;trampoline 必须 `sti`;抢占路径不 `sti`;
- 线程栈预 fault 的原因(否则 `#DF`);
- 不做:用户态/TSS/syscall/优先级/SMP/栈回收/堆与 console 锁;
- 实测结果与负对照结论;
- **订正 M7 文档里的 `IMR = 0xFD`**:M9 解屏蔽 IRQ0 后应为 `0xFC`。

`README.md`:进度表加 `| M9 | 定时器与抢占式内核线程 | ✅ 完成 |`;目录结构补 `pit.c/h`、`timer.c/h`、`sched.c/h`、`switch.asm`。

`docs/AI-使用记录.md`:
- 逐文件表加 `pit.c/h`、`timer.c/h`、`sched.c/h`、`switch.asm`,并注明 `irq.c`/`kernel.c`/`Makefile` 的改动;
- 记录每个 🔴 由谁写、哪里走了效率出口;
- 记录本次发现的 AI 错误(计划/代码/口径)与发现方式;
- 按 2026-11-01 约定,不写 `M9-串联.md`、不做"埋错找 bug"。

- [ ] **Step 4: Commit**

```bash
git add 计划书.md README.md docs/AI-使用记录.md Makefile \
        docs/superpowers/plans/2026-10-09-m7-pic-keyboard.md
git commit -m "docs: 里程碑更新到 M9 (PIT + 抢占式内核线程)"
```

---

## 分工表(默认)

| 文件/内容 | 档 | 谁写什么 |
|---|---|---|
| `src/pit.c` 的端口/命令字/分频 | 🔴 | 作者写;AI 只给 §0.5 的常量与写入顺序 |
| `src/timer.c` 的 IRQ0 handler/注册 | 🔴 | 作者写;AI 给 handler 契约 |
| `src/sched.c` 的线程表/选线程/切换策略 | 🔴 | 作者写 |
| `src/switch.asm` 的压栈/换栈/trampoline | 🔴 | 作者写;AI 给 §0.6 的寄存器与栈布局事实 |
| `src/irq.c` 的 EOI→`sched_preempt` 顺序 | 🔴 | 作者写(一行,但概念关键) |
| `src/kernel.c` 的初始化顺序与自检调用 | 🟡 | AI 骨架 + 注释,作者确认顺序 |
| `timer_self_test` / `sched_self_test` | 🟡 | AI 给检查项与输出格式,作者填 |
| 各头文件的常量与原型 | ⚪ | AI 写 |
| `Makefile` | ⚪ | AI 写 |
| 计划书/README/AI 记录 | 🟡 | AI 代笔,作者核对 |

**效率出口**:任何 🔴 都可以说"你直接写",但要报一句原档位,并记入 `docs/AI-使用记录.md` 第九节。

---

## Self-Review

**1. Spec coverage** —— 逐条对 §0:

| Spec 要求 | 落在哪个任务 |
|---|---|
| PIT 100Hz / 分频 11932 | Task 1 Step 3 |
| IRQ0 解屏蔽 / IMR=0xFC | Task 1 Step 3/5 |
| tick 计数 / `timer_ticks` | Task 1 Step 3 |
| 线程表 / 每线程 16KB 栈 | Task 2 Step 2 |
| 初始栈布局 / trampoline | Task 2 Step 2/3 |
| `context_switch` callee-saved | Task 2 Step 3 |
| 协作让出 `thread_yield` | Task 2 Step 3/4 |
| 抢占 `sched_tick` + `sched_preempt` | Task 3 Step 2 |
| EOI 在切栈之前 | Task 3 Step 2/4 |
| 线程退出 / 主线程恢复 | Task 4 Step 1 |
| 键盘 / M6 / M8 / 256MB+512MB 回归 | Task 4 Step 2~5 |
| 零警告 / 文档 / AI 留痕 | Task 5 |

**2. Step scan** —— 每个任务有 RED、实现契约、GREEN、负对照(可选)、提交;没有 "TBD"/"TODO";没有把 🔴 的完整函数体写成抄写练习。`pit.c` 给了端口/命令字/分频公式,不给完整文件;`sched.c` 给了结构、状态机和选线程规则,不给完整函数体;`switch.asm` 给了寄存器与栈布局契约,不给逐行汇编。

**3. Type consistency** —— `thread_create(const char *, void (*)(void)) -> int`、`thread_yield(void)`、`thread_exit(void) noreturn`、`sched_tick(void)`、`sched_preempt(void)`、`context_switch(uint64_t *, uint64_t)`、`timer_init(uint32_t)`、`timer_ticks(void) -> uint64_t` 在各任务中一致。

**4. Review Focus** —— 五条都在所属任务有验收:
1. EOI→Task 3 Step 4;
2. 初始栈→Task 2 Step 5;
3. IF→Task 2 Step 3/4 + Task 3 Step 3;
4. 栈预 fault→Task 2 Step 2/5;
5. DEAD/线程 0→Task 4 Step 1。

**5. Proportion** —— 本计划不提供 🔴 的完整函数体,只给接口、常量、状态机、寄存器契约与验收;这是与 writing-plans 默认"每步附完整代码"的**刻意偏差**,理由见项目约定(内核代码由作者亲手写)。

---

## 已知缺口(诚实登记)

- 没有每线程地址空间/CR3 切换:所有线程共享 `kernel_space`,线程间没有内存隔离。
- 没有 TSS/GDT 修改:不切 ring3,`TSS.RSP0` 不需要;用户态是 M10。
- 没有 FPU/SSE 上下文:`-mno-sse`,线程函数不能使用浮点/SSE;将来开 FPU 要加 `fxsave/fxrstor`。
- 没有内核堆/控制台锁:工作线程不得调用 `kmalloc`/`kfree`/`vga_*`;M9 自检遵守。
- 没有线程栈回收、guard page、栈溢出检测:16KB 用完就 triple fault;线程槽与栈泄漏。
- 没有 sleep/wake、优先级、阻塞、信号量、互斥锁:只有 round-robin。
- 没有 SMP/APIC:`sched_preempt` 假设单核、IF=0 时无人并发改线程表。
- 没有看门狗:IRQ0 若因 EOI 顺序错误停摆,系统会挂死,靠负对照发现。
- 没有墙钟/RTC:tick 只表示"过了多少个 10ms",不映射到真实时间。
- 线程 0 使用 `.bootstrap` 的 16KB 启动栈;它不在堆里,不预 fault 也没问题。
- `thread_create` 失败(槽满/`kmalloc` 失败)返回 -1,不回收已分配资源;自检按失败处理。

---

## 执行方式

按项目约定,**执行者是作者本人**;AI 在每个任务后做验收、找 bug、写文档,不代写 🔴 代码。若某块卡住,可以:

- 让 AI 逐行带写(报原档位 🔴,记入 `docs/AI-使用记录.md` 第九节);
- 或直接说"你直接写"(效率出口,同样记账)。

每个任务完成后先跑该任务的 GREEN,再进下一个;不要把所有任务写完再一起调。M9 的调试重点只有三个:**EOI 顺序、初始栈布局、IF 状态** —— 三处任一错,症状都是"跑飞/黑屏/主线程不回来",所以负对照要真的做。
