# M10 — 用户态与系统调用 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 让 8GodOS 第一次拥有真正的特权级边界：用户程序在 ring3、独立地址空间中运行，只能通过 `int 0x80` 使用 `write/getpid/exit`；用户态异常只杀进程，不拖垮内核。

**Architecture:** GDT 增加用户段与 TSS；`vm_map_user` 在每进程独立的 PML4[129] 建立全链路 U/S 的用户映射，flat binary 构建期嵌入内核；`thread_t` 扩展用户字段，调度切换时同时切 CR3 与 `TSS.RSP0`；`user_entry.asm` 用 `iretq` 下 ring3；0x80 中断门进入 `syscall_dispatch`，内核侧 `syscall_write` 必须经 `vm_user_check`；CPL=3 异常走 `user_fault_kill`。

**Tech Stack:** NASM 2.16 / GCC 13.3 / GNU ld 2.42 / objcopy / QEMU 8.2.2 / GRUB multiboot2 / WSL2 Ubuntu 24.04

**Spec:** `docs/superpowers/specs/2026-11-26-m10-user-mode-syscall-design.md`（2026-12-04 已获队员批准）

---

## 0. 范围与执行口径

### 0.1 本计划覆盖什么

- M10 全部：GDT/TSS、用户段、ring3、独立用户地址空间、flat binary 装载、`write/getpid/exit`、用户态异常隔离、ring3 抢占计数、全量回归与 5 条负对照。
- 只按 spec 实现。M11 的 PCB/作业表、多作业、周转时间统计不在本计划；地址空间与物理帧回收也不做。

### 0.2 执行约定（2026-11-01 起）

- M10 代码由 **AI 实现并代跑验收**，队员审阅。不写 `M10-串联.md`，不做前置提问/「埋错找 bug」。
- 每个任务完成后给**五段汇报**：1 改动；2 验收（原样命令与输出，FAIL 照贴）；3 三个概念点；4 408 考点（只写代码真正对应的）；5 StarryOS 对照（没有对应就写「无」）。
- 每个新源文件头必须有 `来源声明 —— 详见 docs/AI-使用记录.md`，写清本文件哪部分由 AI 生成、原档位与效率出口。
- 每个 commit 带一句 `AI 辅助: ...` 披露；`docs/AI-使用记录.md` 第三节补逐次记录，第二节补新文件来源。

### 0.3 验收取证方式（沿用 M9，不新增脚本）

所有构建与 QEMU 运行都在 WSL 执行，从 Windows 侧统一用 `wsl.exe -e bash -lc '...'` 调用。屏幕取证：

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep <N>; echo "memsave 0xb8000 4000 build/<name>.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/<name>.bin'
```

- 用 `make -B` 强制重编；**不要 `make clean`**（会删掉整个 `build/`）。
- 快速任务（GDT、hello）`N=20`；crash `N=25`；probe 与全量回归 `N=90`（probe 的 `5×10^7` 次 `pause` 在 QEMU TCG 下可能超过 20 秒）。
- `-d int` 日志与 `sendkey` 的用法沿用 M9。

### 0.4 五条负对照（spec §5.10，执行后必须还原并复验 GREEN）

| # | 故意改坏 | 预测症状 | 归属任务 |
|---|---|---|---|
| 1 | `vm_map_user` 只给叶子加 USER，中间层不加 | 用户第一条取指 #PF（P=1,U=1），进程被杀，无 hello 输出 | Task 3 |
| 2 | 0x80 门用 `0x8E`（DPL=0） | 用户 `int $0x80` → #GP，进程被杀，无 hello 输出 | Task 3 |
| 3 | 切到用户线程前不写 `TSS.RSP0`（保持 0） | 用户第一次系统调用/中断换栈到 0 → #DF/triple fault，黑屏/重启 | Task 2 |
| 4 | `syscall_write` 去掉 `vm_user_check`，probe 传用户区内未映射地址 | 内核 CPL0 缺页 → panic，probe 不打印 `bad pointer rejected` | Task 4 |
| 5 | 用户异常改回 panic 分支 | crash 把内核停死，无 `fault killed PASS` | Task 3 |

---

## Global Constraints

### 常量（照抄 spec 附录，不得改）

| 项 | 值 |
|---|---|
| 内核代码/数据选择子 | `0x08` / `0x10` |
| 用户代码/数据选择子（RPL3） | `0x1B` / `0x23`（描述符 `0x18`/`0x20`） |
| TSS 选择子 | `0x28` |
| GDT 项数 / limit | `7` / `55` |
| TSS 大小 / `iomap_base` | `104` / `104` |
| 系统调用向量 / 门属性 | `0x80` / `0xEE` |
| 调用号 | `1=write`、`2=getpid`、`3=exit` |
| 用户代码基址 | `0x0000408000000000`（PML4[129]） |
| 用户区上界 / 栈顶 | `0x0000408000200000` |
| 用户栈 | `[USER_TOP-4096, USER_TOP)`，1 页，`P|U|W` |
| 用户代码页权限 | `P|U`（只读），单程序上限 64KB |
| 用户请求 RFLAGS | `0x202` |
| `write` 单次上限 | 4096 字节 |
| 自检等待上限 | 6000 ticks（60s，计划取的值；失败才用到） |
| probe 自旋 | `5×10^7` 次 `pause` |

### 硬规则

- 所有构建与运行在 WSL 里执行（`cd /mnt/d/8GodOS`）。`make` 必须**零 gcc 警告**（`-Wall -Wextra`）；`ld` 仍只有 M5 那两条（`boot.o` 缺 `.note.GNU-stack`；`kernel.elf` 有 RWX LOAD 段），**不新增**。新增 `user_entry.asm` 必须带 `section .note.GNU-stack noalloc noexec nowrite progbits`。
- **初始化顺序不可颠倒**：
  `idt_init()` → `gdt_init()` → `syscall_init()` → `vm_init()` → `pmm_init()` → `heap_init()` → `sched_init()` → `pic_init()` → `timer_init(100)` → `pic_unmask(1)` → `keyboard_init()` → M8 自检 → `timer_self_test()` → `sched_self_test()` → `user_self_test()` → `Hello` → 主循环。
  - `gdt_init` 不依赖内存管理，放在 `vm_init` 之前；`syscall_init` 只改 IDT 第 128 项，必须在 `idt_init` 之后。
  - `user_self_test` 在 `sched_self_test` 之后：M9 自检占用槽 1~3 并留下 DEAD；M10 自检用槽 4/5/6，**同一次启动不重跑 `sched_self_test`**。
- **U/S 位逐级生效**：PML4E/PDPTE/PDE/PTE 任一层缺 USER，CPL3 访问都 #PF。`vm_map_user` 新建的中间表一律 `PRESENT|WRITE|USER`；已有中间项缺 USER 直接失败，不悄悄改。
- **`TSS.RSP0` 必须在每次切到用户线程之前写成本线程内核栈顶**（`stack_base + stack_size`）；切回内核线程写 0。顺序：`vm_switch` → `tss_set_rsp0` → `context_switch`。
- 系统调用期间 IF=0（0xEE 中断门），`write` 长度封顶 4096；内核不得直接解引用未校验的用户指针。
- 用户程序内存模型：只允许 text + rodata + 用户栈；`.data`/`.bss` 由 `user/user.ld` 的 `ASSERT` 在链接期拒绝；用户 CFLAGS 必须关 red zone / SSE / stack protector，并加 `-fno-common`。
- VGA 不可重入：main 只在「创建用户线程之前」或「该线程已 DEAD 之后」打印；用户线程的输出只经 `write`（处理期间 IF=0）。
- 线程终止统一走 `thread_terminate_current()`；它内部必须置 `need_resched=1`（`int 0x80` 期间 IF=0，没有 tick 能替它置位）。
- 地址空间、用户页帧、内核线程栈按 M9 约定允许泄漏；M10 不做回收。
- 不切换 `CR3` 时不要调用 `vm_switch`；`space == NULL` 表示内核空间。
- 回归口径：M8/M9 自检在 `user_self_test` 之前已跑完；同一次启动不重跑 `sched_self_test`。完整回归用同一份代码的独立启动核对。

---

## Review Focus

规格没写、但最可能咬到人的五类失败模式，各自在所属任务里钉一条验收：

1. **用户指针被内核直接信任** —— `write` 的 `buf/len` 来自用户：`buf` 必须在 `[USER_BASE, USER_TOP)`、`len <= 4096`、`buf+len` 不溢出、逐页 `vm_user_check` 通过；任何坏指针返回 -1，内核不 panic。→ Task 2 `syscall_write` 契约、Task 4 probe 与负对照 4。
2. **特权级边界漏 U/S** —— 中间页表缺 USER 时，用户第一条取指就 #PF；用户还必须不能读写内核低 1GB。→ Task 2 hello、Task 3 crash（写地址 0）、负对照 1。
3. **`TSS.RSP0` 没在每次切到用户线程前更新** —— 用户第一次系统调用/中断换栈到 0 → #DF/triple fault，黑屏重启。→ Task 2 负对照 3。
4. **用户态异常拖垮内核** —— CPL=3 的 #PF/#GP/#DE/#UD 必须打印现场、终止当前进程、调度走；不能落到内核 #PF 恢复或 panic。→ Task 3 crash 与负对照 2/5。
5. **CR3/RSP0 在抢占往返中切错** —— main↔用户线程来回切换（用户被 IRQ0 打断、main 等待、再切回用户）时，CR3 与 RSP0 必须成对正确；否则用户恢复后取指 #PF 或下次进内核换错栈。→ Task 4 `ring3 preempt count` 与 hello/probe 的多次往返。

---

## File Structure

| 文件 | 动作 | 档位 | 职责 |
|---|---|---|---|
| `src/gdt.h` / `src/gdt.c` | 新增 | 🔴 | 运行时 GDT 7 项 + TSS 104B + `gdt_init`/`tss_set_rsp0` + `sgdt`/`str` 自检 |
| `src/syscall.h` / `src/syscall.c` | 新增 | 🔴 | 0x80 门安装、`syscall_dispatch`、`write/getpid/exit`、`user_fault_kill`、最近 CPL |
| `src/syscall_abi.h` | 新增 | ⚪ | 调用号与用户态 `sys_*` 内联包装（内核/用户共用） |
| `src/usermode.h` / `src/usermode.c` | 新增 | 🔴 | flat binary 装载、用户空间创建、`user_enter` 原型、`user_self_test` |
| `src/user_entry.asm` | 新增 | 🔴 | `user_enter(rip, rsp)`：设数据段 + 构造 iretq 帧 |
| `user/user.ld` | 新增 | ⚪ | 用户程序链接脚本：`USER_CODE_BASE` 起、只留 text/rodata、ASSERT 拒绝 data/bss |
| `user/hello.c` | 新增 | 🔴 | 第一个 ring3 程序：write + getpid×2 + exit(pid) |
| `user/probe.c` | 新增 | 🔴 | 坏指针 write 期望 -1；自旋给 IRQ0 抢占机会；exit(pid) |
| `user/crash.c` | 新增 | 🔴 | 写地址 0 触发 #PF，验证只杀进程 |
| `src/vm.h` / `src/vm.c` | 改 | 🔴 | 用户区常量；`vm_map_user`（全链路 U/S）；`vm_user_check`（逐级校验） |
| `src/idt.h` / `src/idt.c` | 改 | 🔴 | `idt_set_gate`；`isr_handler` 的 0x80 分流、CPL3 异常分流、ring3 IRQ0 计数 |
| `src/isr.asm` | 改 | 🟡 | 新增 128 号 stub（`isr_stub_128`）；48 项分发表不变 |
| `src/sched.h` / `src/sched.c` | 改 | 🔴 | 用户字段、`thread_create_user`、CR3/RSP0 切换、`thread_terminate_current`、退出信息 |
| `src/kernel.c` | 改 | 🟡 | 初始化顺序；调用 `user_self_test()` |
| `Makefile` | 改 | ⚪ | 新对象、用户程序构建管线、blob 链入内核 |

**分层理由（要能讲出来）**：
- `gdt.c` 只懂描述符/TSS 布局，不懂调度；
- `vm.c` 只懂页表与权限，不懂进程；
- `sched.c` 只懂线程状态与切换，不懂页表内容，只负责「切到 next 前把 CR3/RSP0 配对」；
- `syscall.c` 只懂系统调用 ABI 与参数校验，不碰调度策略；
- `usermode.c` 只懂「把 blob 变成一个可运行的用户线程」，不碰 syscall 实现。

---

## Task 0: 基线回归、工具链确认与文档入库

**Files:**
- Modify: `docs/superpowers/specs/2026-11-26-m10-user-mode-syscall-design.md:5`（状态改为已批准）
- Create: `docs/superpowers/plans/2026-12-04-m10-user-mode-syscall.md`（本文件）

**Interfaces:**
- Consumes: 无（基线）
- Produces: 后续任务可依赖「M9 基线全 PASS」这一事实

- [ ] **Step 1: 确认工具链**

```bash
wsl.exe -e bash -lc 'nasm -v; gcc --version | head -1; ld --version | head -1; objcopy --version | head -1; qemu-system-x86_64 --version | head -1; python3 --version'
```

Expected: NASM 2.16、GCC 13.3、binutils 2.42、QEMU 8.2.2、Python 3.12；任一缺失先停。

- [ ] **Step 2: 基线构建**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
```

Expected: 编译零 gcc 警告；`ld` 只有 M5 已知的两条警告；生成 `build/os.iso`。

- [ ] **Step 3: 基线屏幕**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 20; echo "memsave 0xb8000 4000 build/m10_t0_base.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t0_base.bin'
```

Expected: 屏幕含 M8/PMM、M8/VM、M8/HEAP、M9/PIT、M9/SCHED 的全部 PASS，以及 `Hello, kernel!`。把这份 dump 留作回归对照。

- [ ] **Step 4: 文档入库**

把 spec 第 5 行改为 `- 状态：已批准（2026-12-04，方案 A）`，然后：

```bash
git add docs/superpowers/specs/2026-11-26-m10-user-mode-syscall-design.md \
        docs/superpowers/plans/2026-12-04-m10-user-mode-syscall.md
git commit -m "docs: 批准 M10 设计并提交实施计划

AI 辅助: 设计文档与实施计划由 AI 起草，队员于 2026-12-04 批准。详见 docs/AI-使用记录.md。"
```

---

## Task 1: 运行时 GDT + TSS

**Files:**
- Create: `src/gdt.h`、`src/gdt.c`
- Modify: `src/kernel.c`（`idt_init()` 之后调用 `gdt_init()`）
- Modify: `Makefile`（`gdt.o` 规则与链接项；`kernel.o` 依赖加 `src/gdt.h`）

**Interfaces:**
- Consumes: `vga_printf()`（vga.h）
- Produces:
  - `int gdt_init(void);` —— 0 成功；失败已打印原因，调用者停机
  - `void tss_set_rsp0(uint64_t rsp0);`
  - 常量：`GDT_KERNEL_CODE 0x08`、`GDT_KERNEL_DATA 0x10`、`GDT_USER_CODE 0x18`、`GDT_USER_DATA 0x20`、`GDT_TSS 0x28`、`GDT_ENTRIES 7`

- [ ] **Step 1: 先写 RED 自检与桩**

创建 `src/gdt.h` 声明上述接口与常量。`src/gdt.c` 先只实现：

- `gdt_init()`：用 `sgdt`/`str` 读当前（引导期）GDT，打印
  `M10/GDT: FAIL limit=%u str=0x%04X`，返回 -1；
- `tss_set_rsp0()`：空实现（参数 `(void)rsp0;`）。

`kernel.c` 在 `idt_init()` 之后插入：

```c
if (gdt_init() != 0) {
    vga_printf("M10/GDT: init failed, halt\n");
    for (;;) { __asm__ volatile ("cli; hlt"); }
}
```

构建并运行：

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 20; echo "memsave 0xb8000 4000 build/m10_t1_red.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t1_red.bin'
```

Expected: `M10/GDT: FAIL limit=23 str=0x0000`（引导期 GDT 只有 3 项，limit=23），随后 `M10/GDT: init failed, halt`。

- [ ] **Step 2: 实现 TSS 与 GDT**

契约（照 spec §5.2）：

```c
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;      /* = 104：无 I/O 位图 → ring3 的 in/out 一律 #GP */
} __attribute__((packed)) tss_t;

_Static_assert(sizeof(tss_t) == 104, "TSS 必须是 104 字节");
```

- `static uint64_t gdt[7] __attribute__((aligned(16)))` 放 `.data`（TSS 描述符要在运行时填 base）。
- 项 0~4 直接写死：`0`、`0x00AF9A000000FFFF`、`0x00AF92000000FFFF`、`0x00AFFA000000FFFF`、`0x00AFF2000000FFFF`。
- 项 5/6 是 TSS 的 16 字节描述符：`limit = 103`，`type_attr = 0x89`，`base = (uint64_t)&tss`。按 x86 布局拆：

```c
uint64_t base = (uint64_t)(uintptr_t)&tss;
uint64_t limit = sizeof(tss_t) - 1;
gdt[5] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16)
       | (0x89ULL << 40) | (((limit >> 16) & 0xF) << 48)
       | (((base >> 24) & 0xFF) << 56);
gdt[6] = base >> 32;
```

- `gdt_init()` 顺序：填 7 项 → 填 TSS 描述符 → `lgdt`（10 字节 packed 结构 `{limit=55, base=&gdt}`）→ 重载 `DS/ES/FS/GS/SS = 0x10`（`CS` 保持 0x08，不重载）→ `ltr 0x28`。
- `tss.iomap_base = 104`（初始化时清零整个 TSS 后写这一项）。
- 自检：`sgdt.limit == 55`；`str` 低 16 位 == `0x28`；`tss_set_rsp0(0x1122334455667788ULL)` 后读回一致；最后 `tss_set_rsp0(0)`。三项全过打印
  `M10/GDT: user segs + TSS PASS`，返回 0；任一失败打印 `M10/GDT: FAIL ...` 并返回 -1。
- 不要在 `gdt_init` 里 `sti`；调用时 IF=0。

- [ ] **Step 3: 跑 GREEN**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 20; echo "memsave 0xb8000 4000 build/m10_t1_green.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t1_green.bin'
```

Expected: `M10/GDT: user segs + TSS PASS`，M8/M9 全部 PASS，`Hello, kernel!` 正常。

- [ ] **Step 4: 负对照（`ltr` 缺失）**

临时注释掉 `ltr 0x28`，重跑 Step 3。Expected: `M10/GDT: FAIL str=0x0000`，随后停机。还原并复验 GREEN。

- [ ] **Step 5: Commit**

```bash
git add src/gdt.h src/gdt.c src/kernel.c Makefile
git commit -m "M10: 运行时 GDT + TSS (user segs, RSP0)

AI 辅助: Task 1 由 AI 实现并代跑验收，队员审阅。详见 docs/AI-使用记录.md。"
```

---

## Task 2: 第一次 ring3 —— hello（用户构建管线 + 地址空间 + 调度 + 系统调用）

这是 M10 的核心任务：一次打通「flat binary → 用户地址空间 → 用户线程 → ring3 → `int 0x80` → write/getpid/exit」。内部的步骤有依赖，必须按顺序做；任务级验收是 hello 端到端。

**Files:**
- Create: `user/user.ld`、`user/hello.c`、`src/syscall_abi.h`、`src/syscall.h`、`src/syscall.c`、`src/usermode.h`、`src/usermode.c`、`src/user_entry.asm`
- Modify: `src/vm.h`、`src/vm.c`、`src/sched.h`、`src/sched.c`、`src/idt.h`、`src/idt.c`、`src/isr.asm`、`src/kernel.c`、`Makefile`

**Interfaces:**
- Consumes: Task 1 的 `gdt_init`/`tss_set_rsp0`；M8 的 `vm_create_space`、`vm_switch`、`vm_kernel_space`、`pmm_alloc_frame`；M9 的 `kmalloc`、`timer_ticks`、`thread_*`。
- Produces（后续任务与 Task 3/4 依赖）:
  - `vm_map_user`、`vm_user_check`、`VM_USER_BASE`、`VM_USER_TOP`
  - `thread_create_user`、`thread_terminate_current`、`sched_exit_info`、`sched_current_id`
  - `syscall_init`、`syscall_dispatch`、`syscall_last_cpl`
  - `user_enter(rip, rsp)`（`usermode.h`）
  - `user_self_test()`（本任务只跑 hello）

- [ ] **Step 1: 用户程序构建管线 + hello**

`user/user.ld`（已在计划前用 WSL 实测通过，照抄）：

```ld
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
SECTIONS
{
  . = 0x0000408000000000;
  .text : { *(.text.entry) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
  ASSERT(SIZEOF(.data) == 0, "user program must not have .data")
  ASSERT(SIZEOF(.bss) == 0, "user program must not have .bss")
}
```

`src/syscall_abi.h`（内核与用户共用；`int $0x80`，`rax` 调用号，`rdi/rsi/rdx` 参数，`rax` 返回值）：

```c
#ifndef SYSCALL_ABI_H
#define SYSCALL_ABI_H

#define SYS_WRITE  1
#define SYS_GETPID 2
#define SYS_EXIT   3

static inline long sys_write(const void *buf, unsigned long len) {
    long ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "a"((long)SYS_WRITE), "D"(buf), "S"(len)
                      : "memory", "cc");
    return ret;
}

static inline long sys_getpid(void) {
    long ret;
    __asm__ volatile ("int $0x80" : "=a"(ret) : "a"((long)SYS_GETPID)
                      : "memory", "cc");
    return ret;
}

static inline __attribute__((noreturn)) void sys_exit(long code) {
    __asm__ volatile ("int $0x80" :: "a"((long)SYS_EXIT), "D"(code)
                      : "memory", "cc");
    __builtin_unreachable();
}

#endif /* SYSCALL_ABI_H */
```

`user/hello.c`：

```c
#include "syscall_abi.h"

static const char msg[] = "M10/USER: hello from ring3\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(msg, sizeof(msg) - 1);

    long a = sys_getpid();
    long b = sys_getpid();
    if (a <= 0 || a != b) {
        sys_exit(-1);
    }
    sys_exit(a);
}
```

`Makefile` 增加（`-Isrc` 让用户程序找到 `syscall_abi.h`）：

```make
USER_CFLAGS := -ffreestanding -fno-stack-protector -fno-pie -no-pie -m64 \
               -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mcmodel=large \
               -fno-common -fno-asynchronous-unwind-tables -fno-unwind-tables \
               -Wall -Wextra -O2 -Isrc

$(BUILD_DIR)/hello.o: user/hello.c src/syscall_abi.h user/user.ld | $(BUILD_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/hello.elf: $(BUILD_DIR)/hello.o user/user.ld
	$(LD) -nostdlib -z max-page-size=0x1000 -T user/user.ld -o $@ $<

$(BUILD_DIR)/hello.bin: $(BUILD_DIR)/hello.elf
	objcopy -O binary $< $@

$(BUILD_DIR)/hello_blob.o: $(BUILD_DIR)/hello.bin
	objcopy -I binary -O elf64-x86-64 -B i386:x86-64 $< $@
```

构建并核对：

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B build/hello.bin build/hello_blob.o && stat -c %s build/hello.bin && nm build/hello_blob.o'
```

Expected: `hello.bin` 大小 ≤ 0x10000；`nm` 出现
`_binary_build_hello_bin_start/_end/_size`；`hello.elf` 的 `_start` 在 `0x408000000000`。

- [ ] **Step 2: `vm_map_user` / `vm_user_check`**

`src/vm.h` 增加：

```c
#define VM_USER_BASE 0x0000408000000000ULL
#define VM_USER_TOP  0x0000408000200000ULL

int vm_map_user(page_table_t *space, uint64_t va, uint64_t pa, uint64_t flags);
int vm_user_check(page_table_t *space, uint64_t va, uint64_t len);
```

`src/vm.c` 契约：

- 把现有 `vm_walk` 改成 `static uint64_t *vm_walk_flags(page_table_t *space, uint64_t va, int create, uint64_t mid_flags)`：
  - 新建中间表时用 `mid_flags` 代替原来的 `P|W`；
  - 已有中间项时要求 `(entry & mid_flags) == mid_flags`，否则返回 NULL；大页仍返回 NULL。
- 原 `vm_walk` 变成 `return vm_walk_flags(space, va, create, VM_PTE_PRESENT | VM_PTE_WRITE);`，`vm_map`/`vm_unmap` 行为不变。
- `vm_map_user(space, va, pa, flags)`：
  - `space != 0`、`va`/`pa` 4KB 对齐、`pa < PMM_MAX_PHYS`；
  - `va >= VM_USER_BASE && va <= VM_USER_TOP - VM_PAGE_SIZE`（超出用户区直接 -1）；
  - 用 `vm_walk_flags(space, va, 1, P|W|U)`；叶子已存在返回 -1；
  - `*pte = (pa & VM_ADDR_MASK) | flags | VM_PTE_USER;` 然后 `invlpg`。
- `vm_user_check(space, va, len)`：
  - `space == 0` → -1；`len == 0` → 0；
  - `va >= VM_USER_BASE && va < VM_USER_TOP && len <= VM_USER_TOP - va`，否则 -1；
  - 从 `va & ~4095` 到 `va + len` 逐页手工走四级：每一级都要求 `PRESENT|USER`，PDPTE/PDE 遇大页返回 -1；任一页失败返回 -1；全过返回 0。
- 不改 `vm_create_space`（它本来就不复制 PML4[129]）。

- [ ] **Step 3: 线程表扩展、`thread_create_user` 与 CR3/RSP0 切换**

`src/sched.h`：include `vm.h`（为了 `page_table_t`），`thread_t` 增加：

```c
int is_user;                /* 0 = 内核线程, 1 = 用户线程 */
page_table_t *space;        /* NULL = 内核空间 */
uint64_t user_entry;        /* ring3 入口 VA */
uint64_t user_stack_top;    /* 用户栈顶 VA */
int exit_cause;             /* 0=在跑, 1=exit 系统调用, 2=异常被杀 */
long exit_code;
```

并声明：

```c
int thread_create_user(const char *name, uint64_t entry, uint64_t stack_top,
                       page_table_t *space);
void thread_terminate_current(int cause, long code) __attribute__((noreturn));
int sched_exit_info(uint64_t id, int *cause, long *code);
uint64_t sched_current_id(void);
```

`src/sched.c` 契约：

- `sched_init()` 把新字段全部清零：`is_user=0`、`space=NULL`、`user_entry=0`、`user_stack_top=0`、`exit_cause=0`、`exit_code=0`；线程 0 同样。
- 把现有 `thread_create` 的槽位分配/`kmalloc`/4 页预 fault/初始帧抽取为
  `static int thread_create_common(const char *name, void (*fn)(void), int is_user, uint64_t entry, uint64_t stack_top, page_table_t *space)`；
  - `thread_create(name, fn)` → `common(name, fn, 0, 0, 0, NULL)`；
  - `thread_create_user(name, entry, stack_top, space)` → `common(name, NULL, 1, entry, stack_top, space)`；
  - `common` 在 `state=RUNNABLE` 前写全部字段并保留 M9 的 `irq_save/irq_restore` 与发布屏障。
- `thread_entry()`：

```c
if (current->is_user) {
    user_enter(current->user_entry, current->user_stack_top);
} else {
    current->fn();
}
thread_exit();
```

- `sched_preempt()` 在 `context_switch()` **之前**插入：

```c
if (next->space != prev->space) {
    vm_switch(next->space ? next->space : vm_kernel_space());
}
tss_set_rsp0(next->is_user
             ? (uint64_t)(uintptr_t)(next->stack_base + next->stack_size)
             : 0);
```

- `thread_terminate_current(cause, code)`：`cli` → 写 `exit_cause/exit_code` → `state=THREAD_DEAD` → `need_resched=1` → `sched_preempt()` → `cli; hlt` 兜底。**不碰 `dead_count`**；若 `current->id == 0` 先打印并停机。
- `sched_exit_info(id, &cause, &code)`：`id >= SCHED_MAX_THREADS`、`state != THREAD_DEAD` 或 `exit_cause == 0` 返回 -1；否则写回并返回 0。
- `sched_current_id()`：返回 `current->id`。
- `src/sched.c` 需要 include `vm.h`、`gdt.h`、`usermode.h`（拿 `user_enter` 原型）。

`src/usermode.h` 先声明：

```c
void user_enter(uint64_t rip, uint64_t rsp) __attribute__((noreturn));
int user_self_test(void);
```

`src/user_entry.asm`：

```asm
bits 64
section .text
global user_enter
user_enter:
    mov ax, 0x23
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    push qword 0x23          ; SS
    push rsi                 ; RSP
    push qword 0x202         ; RFLAGS: IF=1, IOPL=0
    push qword 0x1B          ; CS
    push rdi                 ; RIP
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits
```

`Makefile` 给 `sched.o` 依赖加 `src/vm.h src/gdt.h src/usermode.h`，新增 `user_entry.o` 规则与链接项。

- [ ] **Step 4: 装载器 + RED 自检桩 + kernel 接线**

`src/usermode.c` 先实现常量、blob 声明、装载器，`user_self_test()` 写成桩：

```c
int user_self_test(void) {
    vga_printf("M10/USER: FAIL not implemented\n");
    return -1;
}
```

装载器契约（`static int user_load(const uint8_t *start, const uint8_t *end, const char *name)`）：

```c
extern const uint8_t _binary_build_hello_bin_start[];
extern const uint8_t _binary_build_hello_bin_end[];
```

1. `size = end - start`；`size == 0 || size > 0x10000` → -1。
2. `vm_create_space()`；失败 -1。
3. 按页遍历 blob：`pmm_alloc_frame` → 整页清零 → 拷 `min(4096, size-off)` 字节 → `vm_map_user(space, VM_USER_BASE+off, frame, VM_PTE_PRESENT | VM_PTE_USER)`。
4. 分配一帧当用户栈，整页清零，`vm_map_user(space, VM_USER_TOP-4096, frame, VM_PTE_PRESENT | VM_PTE_USER | VM_PTE_WRITE)`。
5. `thread_create_user(name, VM_USER_BASE, VM_USER_TOP, space)`；返回槽号；失败 -1。
6. 失败路径只允许泄漏，不回收。

`kernel.c` 在 `sched_self_test()` 之后、`Hello` 之前：

```c
if (user_self_test() != 0) {
    vga_printf("M10/USER: self-test failed, halt\n");
    for (;;) { __asm__ volatile ("cli; hlt"); }
}
```

`Makefile` 新增 `usermode.o` 规则；`kernel.o` 依赖加 `src/usermode.h`；内核链接项加入 `usermode.o`、`user_entry.o`、`hello_blob.o`。构建并跑 RED：

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 20; echo "memsave 0xb8000 4000 build/m10_t2_red.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t2_red.bin'
```

Expected: `M10/GDT: ... PASS` + M8/M9 全 PASS + `M10/USER: FAIL not implemented` + `M10/USER: self-test failed, halt`。

- [ ] **Step 5: 0x80 门、stub 与 `syscall.c`**

- `src/idt.h` 增加 `void idt_set_gate(int vec, uint64_t handler, uint8_t type_attr);`
- `src/idt.c` 把 `set_gate` 拆成 `static void set_gate_attr(int vec, uint64_t handler, uint8_t type_attr)` + 原 `set_gate` 包装（仍用 `0x8E`）；新增公开的 `idt_set_gate`，越界直接返回。
- `src/isr.asm` 在 47 号之后加 `global isr_stub_128` 和 `ISR_NOERR 128`；**48 项的 `isr_stub_table` 不动**。
- `src/syscall.h`：

```c
void syscall_init(void);
void syscall_dispatch(regs_t *r);
int syscall_last_cpl(void);
```

- `src/syscall.c`（静态函数先声明，避免隐式声明警告）：

```c
extern void isr_stub_128(void);
static long syscall_write(const void *ubuf, unsigned long len);
static void syscall_exit(long code) __attribute__((noreturn));
static int last_cpl;

void syscall_init(void) {
    idt_set_gate(0x80, (uint64_t)(uintptr_t)isr_stub_128, 0xEE);
}

void syscall_dispatch(regs_t *r) {
    last_cpl = (int)(r->cs & 3);
    long ret;
    switch (r->rax) {
    case SYS_WRITE:  ret = syscall_write((const void *)(uintptr_t)r->rdi, r->rsi); break;
    case SYS_GETPID: ret = (long)sched_current_id(); break;
    case SYS_EXIT:   syscall_exit((long)r->rdi); /* noreturn */ break;
    default:         ret = -1; break;
    }
    r->rax = (uint64_t)ret;
}

int syscall_last_cpl(void) { return last_cpl; }
```

- `syscall_write` 契约（内核侧函数名避开 `syscall_abi.h` 里的用户内联 `sys_write`）：
  - `len == 0` → 0；`len > 4096` → -1；
  - `vm_user_check(vm_current_space(), (uint64_t)(uintptr_t)ubuf, len) != 0` → -1；
  - 用 256B 内核栈缓冲区分块拷贝并逐字符 `vga_putchar`，返回实际输出字节数；期间 IF=0，不分配、不睡眠。
- `syscall_exit(code)`：先打印 `M10/USER: exit pid=%lu code=%ld`，再 `thread_terminate_current(1, code)`。
- `syscall.c` include `idt.h`、`syscall.h`、`syscall_abi.h`、`vm.h`、`sched.h`、`vga.h`。
- `src/idt.c` 的 `isr_handler()` 在现有 IRQ 分支**之前**加：

```c
if (r->vector == 0x80) {
    syscall_dispatch(r);
    return;
}
```

- `kernel.c` 在 `gdt_init()` 之后调用 `syscall_init()`。
- `Makefile` 新增 `syscall.o` 规则与链接项；`idt.o` 依赖加 `src/syscall.h src/sched.h`。

- [ ] **Step 6: 装载 hello 并跑 GREEN**

把 `user_self_test()` 改成 hello 阶段：

```c
static int wait_user(int id, int *cause, long *code) {
    uint64_t t0 = timer_ticks();
    for (uint64_t i = 0; i < 1000000000ULL; i++) {
        if (sched_exit_info(id, cause, code) == 0) return 0;
        if (timer_ticks() - t0 >= 6000) return -1;
        __asm__ volatile ("pause");
    }
    return -1;
}
```

`user_self_test()`：

1. `user_load(hello_start, hello_end, "hello")`，失败打印 `M10/USER: FAIL load hello` 返回 -1；本阶段起 `user_self_test` 在 IF=1 下运行（`timer_self_test` 留下的状态，`thread_yield` 与 tick 计数都依赖它）；
2. `wait_user(id, &cause, &code)`；失败打印 `M10/USER: FAIL hello timeout`；
3. 要求 `cause == 1 && code == id`，否则打印 `M10/USER: hello FAIL cause=%d code=%ld` 并返回 -1；
4. `syscall_last_cpl() == 3` 否则打印 `M10/USER: hello FAIL cpl=%d` 并返回 -1；
5. 打印 `M10/USER: hello PASS` 与 `M10/USER: self-test PASS`，返回 0。

构建并运行 GREEN：

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 20; echo "memsave 0xb8000 4000 build/m10_t2_green.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t2_green.bin'
```

Expected（顺序如此，M8/M9 行省略）：

```
M10/GDT: user segs + TSS PASS
...
M10/USER: hello from ring3
M10/USER: exit pid=4 code=4
M10/USER: hello PASS
M10/USER: self-test PASS
Hello, kernel!
This is 8GodOS
```

- [ ] **Step 7: 负对照 3（不写 `TSS.RSP0`）**

临时把 `sched_preempt()` 里的 `tss_set_rsp0(...)` 改成只在内核线程时写 0（用户线程不更新）。重跑 Step 6。Expected: hello 第一次 `int 0x80` 换栈到 0 → #DF/triple fault；QEMU `-no-reboot` 下退出或黑屏，屏幕无 `hello from ring3`。记录后还原并复验 GREEN。

- [ ] **Step 8: Commit**

```bash
git add user/user.ld user/hello.c src/syscall_abi.h src/syscall.c src/syscall.h \
        src/usermode.c src/usermode.h src/user_entry.asm \
        src/vm.c src/vm.h src/sched.c src/sched.h src/idt.c src/idt.h \
        src/isr.asm src/kernel.c Makefile
git commit -m "M10: 第一次 ring3 + write/getpid/exit (hello 端到端)

AI 辅助: Task 2 由 AI 实现并代跑验收，队员审阅。详见 docs/AI-使用记录.md。"
```

---

## Task 3: 用户态异常只杀进程（crash）

**Files:**
- Create: `user/crash.c`
- Modify: `src/syscall.h`、`src/syscall.c`（`user_fault_kill`）
- Modify: `src/idt.c`（CPL3 异常分支）
- Modify: `src/usermode.c`（crash 阶段）
- Modify: `Makefile`（`crash.o`/`crash.elf`/`crash.bin`/`crash_blob.o` 规则与链接项）

**Interfaces:**
- Consumes: Task 2 的 `thread_terminate_current`、`user_load`、`wait_user`、`sched_current_id`
- Produces: `void user_fault_kill(regs_t *r) __attribute__((noreturn));`

- [ ] **Step 1: 先写 crash 程序与 RED**

`user/crash.c`：

```c
#include "syscall_abi.h"

static const char msg[] = "M10/USER: crash will fault\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(msg, sizeof(msg) - 1);
    *(volatile unsigned long *)0 = 1;   /* 低 1GB 是内核恒等映射, U/S=0 */
    sys_exit(0);                        /* 不应到达 */
}
```

`Makefile` 照 hello 的四条规则复制成 crash。`user_self_test()` 在 hello 之后加 crash 阶段（此时先不加 `user_fault_kill`）。构建运行。Expected: crash 写地址 0 → 用户态 #PF，但 `isr_handler` 还没有 CPL3 分支 → `vm_handle_page_fault` 因 `err & 1`（页存在，保护错误）返回 0 → panic：

```
EXCEPTION 0x0E #PF
error=0x0000000000000007
cr2=0x0000000000000000
rip=0x00004080000000xx ...
```

随后停机，无 `fault killed PASS`。这就是 RED。

- [ ] **Step 2: 实现 `user_fault_kill` 与 CPL3 分流**

`syscall.h` 增加 `void user_fault_kill(regs_t *r) __attribute__((noreturn));`。

`syscall.c`：

```c
void user_fault_kill(regs_t *r) {
    vga_printf("M10/USER: fault pid=%lu vec=0x%02lX err=0x%lx rip=0x%lx killed\n",
               (unsigned long)sched_current_id(), r->vector,
               r->error_code, r->rip);
    thread_terminate_current(2, (long)r->vector);
}
```

`idt.c` 的 `isr_handler()`：在 0x80 与 IRQ 分支之后、`vm_handle_page_fault` 之前加：

```c
if ((r->cs & 3) == 3) {
    user_fault_kill(r);
}
```

判据用 `r->cs & 3`，不用错误码的 U/S 位。

- [ ] **Step 3: crash 阶段 GREEN**

`user_self_test()` crash 阶段：load crash → wait → 要求 `cause == 2 && code == 0x0E` → 打印 `M10/USER: fault killed PASS`。构建运行。Expected（Task 3 时 crash 是第二个用户程序，槽号 5）：

```
M10/USER: crash will fault
M10/USER: fault pid=5 vec=0x0E err=0x7 rip=0x4080000000xx killed
M10/USER: fault killed PASS
M10/USER: self-test PASS
Hello, kernel!
This is 8GodOS
```

- [ ] **Step 4: 负对照 1（中间页表缺 USER）**

临时把 `vm_map_user` 的 `mid_flags` 改成 `VM_PTE_PRESENT | VM_PTE_WRITE`（叶子仍带 USER），重跑。Expected: hello 第一条取指 #PF（P=1,U=1），`fault pid=4 vec=0x0E ... killed`，无 `hello from ring3`；main 的 hello 检查失败并停机。记录后还原并复验 GREEN。

- [ ] **Step 5: 负对照 2（0x80 门 DPL=0）**

临时把 `syscall_init` 的 `0xEE` 改成 `0x8E`，重跑。Expected: hello 第一次 `int $0x80` → #GP（vec=0x0D），`fault pid=4 vec=0x0D ... killed`，无 `hello from ring3`。记录后还原并复验 GREEN。

- [ ] **Step 6: 负对照 5（用户异常改回 panic）**

临时注释掉 `idt.c` 的 CPL3 分支，重跑 crash。Expected: 与 Step 1 的 RED 相同，内核停在 `EXCEPTION 0x0E`，无 `fault killed PASS`。记录后还原并复验 GREEN。

- [ ] **Step 7: Commit**

```bash
git add user/crash.c src/syscall.c src/syscall.h src/idt.c src/usermode.c Makefile
git commit -m "M10: 用户态异常只杀进程 (crash + user_fault_kill)

AI 辅助: Task 3 由 AI 实现并代跑验收，队员审阅。详见 docs/AI-使用记录.md。"
```

---

## Task 4: 坏指针校验与 ring3 抢占计数（probe）

**Files:**
- Create: `user/probe.c`
- Modify: `src/sched.h`、`src/sched.c`（`sched_note_user_timer` / `sched_user_timer_count`）
- Modify: `src/idt.c`（IRQ0 + CPL3 计数钩子）
- Modify: `src/usermode.c`（probe 阶段）
- Modify: `Makefile`（probe 四条规则与链接项）

**Interfaces:**
- Consumes: Task 2 的 `vm_user_check`、`syscall_write`、`sched_current_id`；Task 3 的 `user_fault_kill`
- Produces:
  - `void sched_note_user_timer(void);`
  - `uint64_t sched_user_timer_count(void);`

- [ ] **Step 1: 加 ring3 定时器计数**

`src/sched.h` 声明上述两个函数。`src/sched.c` 增加 `static volatile uint64_t user_timer_count;`，在 `sched_init()` 清零；`sched_note_user_timer()` 只自增，`sched_user_timer_count()` 返回它。

`src/idt.c` 的 IRQ 分支改成：

```c
if (r->vector >= IDT_IRQ_BASE) {
    if (r->vector == IDT_IRQ_BASE && (r->cs & 3) == 3) {
        sched_note_user_timer();
    }
    irq_dispatch(r);
    return;
}
```

- [ ] **Step 2: 写 probe 程序与阶段**

`user/probe.c`：

```c
#include "syscall_abi.h"

#define USER_CODE_BASE 0x0000408000000000UL
#define BAD_PTR        (USER_CODE_BASE + 0x180000UL)

static const char m1[] = "M10/USER: probe bad pointer\n";
static const char m2[] = "M10/USER: bad pointer rejected\n";

__attribute__((section(".text.entry"), used))
void _start(void) {
    sys_write(m1, sizeof(m1) - 1);

    long r = sys_write((const void *)BAD_PTR, 4);
    if (r == -1) {
        sys_write(m2, sizeof(m2) - 1);
    } else {
        sys_exit(-1);
    }

    /* 5×10^7 次 pause: 给 IRQ0 多次打断 ring3 的机会 */
    for (volatile unsigned long i = 0; i < 50000000UL; i++) {
        __asm__ volatile ("pause");
    }

    sys_exit(sys_getpid());
}
```

`Makefile` 照 hello 复制 probe 四条规则。`user_self_test()` 在 hello 与 crash 之间插入 probe 阶段：

1. load probe → wait；
2. 要求 `cause == 1 && code == id`；
3. 要求 `sched_user_timer_count() > 0`；
4. 打印 `M10/USER: probe PASS` 与 `M10/USER: ring3 preempt count=%lu PASS`。

- [ ] **Step 3: 跑 GREEN**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 90; echo "memsave 0xb8000 4000 build/m10_t4_green.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_t4_green.bin'
```

Expected（此时 probe=5、crash=6）：

```
M10/USER: hello from ring3
M10/USER: exit pid=4 code=4
M10/USER: hello PASS
M10/USER: probe bad pointer
M10/USER: bad pointer rejected
M10/USER: exit pid=5 code=5
M10/USER: probe PASS
M10/USER: ring3 preempt count=N PASS     (N > 0)
M10/USER: crash will fault
M10/USER: fault pid=6 vec=0x0E err=0x7 rip=0x4080000000xx killed
M10/USER: fault killed PASS
M10/USER: self-test PASS
Hello, kernel!
This is 8GodOS
```

- [ ] **Step 4: 负对照 4（去掉 `vm_user_check`）**

临时把 `syscall_write` 里的 `vm_user_check` 调用删掉（或恒返回 0），重跑。Expected: probe 的坏指针在 CPL0 被解引用 → 内核 #PF（`cs=0x08`），`vm_handle_page_fault` 不认该地址 → panic；屏幕无 `bad pointer rejected`。记录后还原并复验 GREEN。

- [ ] **Step 5: Commit**

```bash
git add user/probe.c src/sched.c src/sched.h src/idt.c src/usermode.c Makefile
git commit -m "M10: 坏指针校验 + ring3 抢占计数 (probe)

AI 辅助: Task 4 由 AI 实现并代跑验收，队员审阅。详见 docs/AI-使用记录.md。"
```

---

## Task 5: 全量回归、负对照汇总与文档回填

**Files:**
- Modify: `计划书.md`（新增 §M10；进度改 M0~M10）
- Modify: `README.md`（进度表加 M10 行；目录加新文件）
- Modify: `docs/AI-使用记录.md`（逐文件来源表 + 第三节逐次记录）
- Modify: `docs/superpowers/specs/2026-11-26-m10-user-mode-syscall-design.md`（如实施中有订正，补「订正」注记）

**Interfaces:**
- Consumes: 前四个任务的全部接口
- Produces: M10 的最终验收记录与文档

- [ ] **Step 1: 最终构建**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && make -B'
```

Expected: gcc 零警告；`ld` 只有 M5 两条已登记警告；无新增 `.note.GNU-stack` 警告。

- [ ] **Step 2: 256MB 最终屏幕**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 90; echo "sendkey h"; sleep 0.5; echo "memsave 0xb8000 4000 build/m10_final_256.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 && python3 tools/decode_vga.py build/m10_final_256.bin'
```

Expected: M8/M9/M10 全部 PASS；`M10/USER: ring3 preempt count` > 0；`M10/USER: fault killed PASS`；`Hello, kernel!`；屏幕末尾出现 `h`（键盘仍可用）。

- [ ] **Step 3: `-d int` 核对**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 90; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 256 -d int -D build/m10_final_int.log'
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && grep -c "v=08" build/m10_final_int.log; grep -c "v=80" build/m10_final_int.log; grep -c "v=20" build/m10_final_int.log'
```

Expected: `v=08` 为 0（没有 double fault）；`v=80` > 0（系统调用确实走了 0x80 门）；`v=20` 约等于运行秒数 × 100。

- [ ] **Step 4: M6 异常回归**

分别把 `src/kernel.c` 的 `M6_CASE` 置 1 和 4，`make -B` 后各跑一次：

- `M6_CASE=1` → `EXCEPTION 0x00 #DE`，error=0x0，rip 在 kmain 内；
- `M6_CASE=4` → `EXCEPTION 0x0E #PF`，`cr2=0x40000000`。

两次都只验证 panic 现场，不要求系统继续运行。测完把 `M6_CASE` 复位为 0 并复验 Step 2。

- [ ] **Step 5: 512MB 回归**

```bash
wsl.exe -e bash -lc 'cd /mnt/d/8GodOS && { sleep 90; echo "memsave 0xb8000 4000 build/m10_final_512.bin"; sleep 0.5; echo quit; } | qemu-system-x86_64 -cdrom build/os.iso -display none -monitor stdio -no-reboot -m 512 && python3 tools/decode_vga.py build/m10_final_512.bin'
```

Expected: M8/PMM 的 `total` 仍为 262144（1GB 封顶）；`free` 比 M9 的 130754 少若干帧（M10 用户空间/页表泄漏所致），但 M8/M9/M10 全 PASS。

- [ ] **Step 6: 负对照汇总**

把 Task 2~4 的 5 条负对照结果整理成表（改坏点、预测、实测、是否还原复验），写进 `docs/AI-使用记录.md`。每条都必须有「还原后 GREEN 复验」记录；没有复验的不算通过。

- [ ] **Step 7: 文档回填**

- `计划书.md`：新增 §M10，包含范围、常量、设计要点（GDT/TSS、PML4[129]、syscall ABI、CPL3 异常分流）、5 条负对照、已知缺口；进度改为 `M0~M10 已完成`。
- `README.md`：进度表加 `M10 | 用户态与系统调用 | ✅ 完成`；目录树补 `gdt/syscall/usermode/user_entry/user/*`。
- `docs/AI-使用记录.md`：第二节逐文件表补 12 个新文件（`gdt.*`、`syscall.*`、`syscall_abi.h`、`usermode.*`、`user_entry.asm`、`user/*`）与 9 个改动文件（`vm.*`、`idt.*`、`isr.asm`、`sched.*`、`kernel.c`、`Makefile`）的来源；第三节加 Task 0~5 的逐次记录（含原档位与效率出口）；第四节如有新发现（如 iretq 栈对齐、TSS 描述符拆分）补上。
- 如实施与 spec 有出入（例如等待上限、probe 自旋次数），在 spec 末尾加「实施订正（2026-12-XX）」注记，不静默改设计。

- [ ] **Step 8: Commit**

```bash
git add 计划书.md README.md docs/AI-使用记录.md docs/superpowers/specs/2026-11-26-m10-user-mode-syscall-design.md
git commit -m "M10: 全量回归 + 文档回填

AI 辅助: 回归取证与文档由 AI 执行，队员审阅。详见 docs/AI-使用记录.md。"
```

---

## Self-Review

**1. Spec 覆盖检查**

| Spec 条目 | 任务 |
|---|---|
| GDT user segs + TSS + `RSP0` | Task 1 |
| 独立地址空间 + flat binary 装载 | Task 2 Step 1/2/4 |
| ring3 进入/返回 | Task 2 Step 3 |
| `write/getpid/exit` | Task 2 Step 5 |
| 用户态异常只杀进程 | Task 3 |
| 坏指针校验 | Task 2 Step 5 + Task 4 |
| ring3 被 IRQ0 抢占并恢复 | Task 4 |
| M8/M9 全量回归 | Task 0 / Task 5 |
| 5 条负对照 | Task 2/3/4 + Task 5 汇总 |
| 初始化顺序、VGA 不可重入、泄漏口径 | Global Constraints |

**2. 步骤扫描**：每个 Step 都有可执行命令或明确契约；没有 TBD；负对照都要求还原并复验。Task 2 的步骤多，但每一步都有独立的构建/取证检查点。

**3. 类型/命名一致性**：`vm_map_user`、`vm_user_check`、`thread_create_user`、`thread_terminate_current`、`sched_exit_info`、`sched_current_id`、`sched_note_user_timer`、`sched_user_timer_count`、`syscall_init`、`syscall_dispatch`、`syscall_last_cpl`、`user_enter`、`user_self_test` 在首次定义处与后续引用处签名一致。

**4. Review Focus 对应**：五类失败模式分别落在 Task 2/3/4 的验收与负对照；没有遗漏。

**5. 比例**：本计划是 spec 的落地拆解，代码块只保留签名、常量和不可推导的汇编/链接脚本；函数体留给实现者。

**计划中由我拍板、spec 未写死的决定**（执行前请队员过目）：
- `vm_walk` 重构成带 `mid_flags` 的 `vm_walk_flags`，而不是复制一份用户版遍历；
- `user_fault_kill` 放在 `syscall.c`，原型在 `syscall.h`；
- 用户区常量 `VM_USER_BASE/VM_USER_TOP` 放在 `vm.h`；
- `user_enter` 原型放在 `usermode.h`；
- 等待上限取 6000 ticks（60s），失败才用到；
- 新增 `sched_current_id()` 访问器（spec 接口表没列，但 `getpid`/故障打印需要）。

---

## 已知缺口（照 spec §7）

- 线程槽 DEAD 不回收（M9 的 1~3 槽已占用；M10 自检用 4/5/6）；同一次启动不重跑 `sched_self_test`。
- 用户地址空间的页表页与数据帧不回收；进程退出后泄漏。
- `getpid` 返回槽号，不保证从 1 开始、不复用。
- 用户程序不支持可写数据段（`.data`/`.bss`），M11 需要时再扩展装载器。
- 用户栈固定 4KB，无按需增长/guard page。
- 无 NX：用户栈可执行；无 SMEP/SMAP：copyin 校验是纯软件。
- 无 `wait`：父（main）轮询退出信息。
- 单 TSS、单核；M11 多作业时仍是「每次切换改 RSP0」，不启用多 TSS/IST。
- 用户程序固定装载在 `0x408000000000`，不支持重定位/ELF。

---

## 执行方式

按 2026-11-01 约定，**AI 是执行者**：逐任务实现、代跑验收、还原负对照、提交 commit；队员在每个任务后审阅五段汇报。任务必须按 Task 0 → 5 顺序执行，**每个任务先跑 GREEN 再进下一个**；Task 2 内部也按 Step 顺序，不要在 syscall 没接通时先写 crash。

M10 的调试重点只有四个：**U/S 逐级、`TSS.RSP0` 每次切换、0x80 门 DPL、用户异常分流顺序**——四处任一错，症状都是「用户第一条指令 #PF / 黑屏重启 / 内核 panic」。负对照必须真的做，并且每次还原后重跑 GREEN。
