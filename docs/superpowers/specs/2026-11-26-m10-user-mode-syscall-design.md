# M10 设计 — 用户态与系统调用

- 日期：2026-11-26
- 里程碑：M10（路线见 2026-11-25 会话：方案 A，M10 用户态 + M11 进程/多道批处理）
- 状态：已批准（2026-12-04，方案 A）
- 前置：M0~M9 已完成；内核线程、抢占式调度、每线程 16KB 内核栈、地址空间与按需分页均可用

## 1. 意图与为什么

M9 的“线程”全部是 ring0 内核线程：共享同一个 CR3、没有 TSS、没有系统调用，任何代码都能直接碰内核数据和端口。
M10 要让内核第一次拥有**真正的特权级边界**：用户程序在 ring3 运行，只能通过 `int 0x80` 进入内核；
内核据此校验参数、代用户完成输出/退出，并在用户程序出错时**只杀进程，不拖垮内核**。

这一步是 M11（PCB/作业表、多道批处理、周转时间统计）的地基：
M11 需要在进程间切换 CR3 与 `TSS.RSP0`，而这两件事在 M10 就会打通并单独验收。

## 2. 目标 / 非目标 / 反目标

### 目标

1. GDT 增加 user code/data 段，加载 TSS；ring3 可进入、可返回。
2. 用户进程拥有**独立地址空间**（独立 PML4、独立用户页），能装载 flat binary 并运行；运行期间被 IRQ0 抢占后能正确恢复（CR3 与 `TSS.RSP0` 都切对）。
3. 系统调用 `write` / `getpid` / `exit` 可用；参数来自用户寄存器，返回值回到用户 `rax`。
4. 用户态异常（#PF/#GP/#DE/#UD…）只终止当前进程，内核继续运行。
5. M8/M9 全量回归不退化；键盘、定时器、抢占、堆、分页全部保持 PASS。

### 非目标（M10 不做）

- 进程/作业表、多作业并发、周转时间统计（M11）。
- 文件系统、ELF 解析、GRUB module 加载；用户程序以**构建期嵌入的 flat binary** 提供。
- `syscall`/`sysret` 指令路径（需 EFER.SCE + STAR/LSTAR/FMASR，且绕开 IDT；M10 只做 `int 0x80`）。
- 用户栈按需增长、`mmap`/`brk`、进程间通信、`fork`/`exec`/`wait`。
- 地址空间与物理帧回收（M9 已允许泄漏；M10 继续，M11 作业表再处理）。
- NX/SMEP/SMAP、用户态 FPU/SSE 上下文、多核。

### 反目标（技术做成了也算失败）

- 用户程序实际仍在 ring0 运行（只加了个 `int 0x80` 壳）。
- 用户能读写内核页（U/S 位漏设或只设在叶子层）。
- 用户态异常导致内核 panic 或 triple fault。
- 系统调用直接解引用用户指针，坏指针把内核打崩。
- 为了跑通 demo 改坏 M8/M9 的既有验收语义。

## 3. 现状与约束

| 现状 | 位置 | 对 M10 的影响 |
|---|---|---|
| GDT 只有 3 项（null/kcode/kdata），在 `.rodata` | `src/boot.asm:124` | 需在 C 里另建可写 GDT；引导期 GDT 保留不动 |
| IDT 48 个 stub（0~47），无 0x80 | `src/isr.asm:24`、`src/idt.c:102` | 新增 stub 128 与 DPL=3 的门 |
| `isr_handler` 先判 IRQ 再判异常 | `src/idt.c:139` | 0x80 必须在 IRQ 分支之前分流 |
| `thread_t` 无地址空间/用户字段 | `src/sched.h:36` | 扩展字段，不新建进程表 |
| `sched_preempt` 只换栈，不换 CR3 | `src/sched.c:181` | 加 CR3 与 `TSS.RSP0` 切换 |
| `thread_entry` 只调 `current->fn()` | `src/sched.c:238` | 用户线程改为 `iretq` 下 ring3 |
| `vm_map` 拒绝低 1GB，且中间页表不带 U/S | `src/vm.c:139`、`src/vm.c:89` | 新增 `vm_map_user`，用户区放在 PML4[129] |
| `vm_create_space` 复制 PML4[0] 与 [256..511] | `src/vm.c:185` | 用户区 PML4[129] 每空间独立，可直接复用 |
| `vm_handle_page_fault` 只管内核堆区 | `src/vm.c:228` | 用户态缺页不走它，走杀进程 |
| 线程槽 DEAD 后不回收（1~3 已被 M9 自检占用） | `src/sched.c:97` | M10 自检最多再用 4/5/6 槽，够用；回收留 M11 |

**硬约束**

- 恒等映射：内核指针 == 物理地址；用户页帧由 `pmm_alloc_frame` 分配后可直接写。
- 内核代码/栈/堆在所有地址空间共享：`vm_create_space` 已复制 PML4[0] 与 [256..511]，这是切换 CR3 后内核仍能取指、压栈的前提。
- 单核、中断门进入时 IF=0；系统调用处理期间不可被定时器抢占。
- 用户程序编译参数必须与内核一致地关闭 red zone / SSE / stack protector。

## 4. 方案取舍

### 4.1 用户程序如何交付（选定：构建期嵌入 flat binary）

| 方案 | 做法 | 代价 | 结论 |
|---|---|---|---|
| A. 嵌入镜像 | 用户程序编译成 flat binary，`objcopy -I binary` 转 `.o` 链进内核，符号表给出起止地址 | 换程序要重链内核；但 `make run` / `qemu -kernel` 都无需改参数 | **选 A** |
| B. GRUB module | `module2 /boot/hello.bin`，`mb2.c` 解析 module tag | 改 grub.cfg、QEMU 参数；多一层 tag 解析，M10 用不上 | 不选 |
| C. 内置 initramfs | 自造打包格式 + 目录 | 过度设计 | 不选 |

M11 的“多个作业”同样用 A：多编几个 blob、在表里加项即可。

### 4.2 进程模型（选定：扩展 `thread_t`，M11 再引入 PCB/作业表）

| 方案 | 做法 | 代价 | 结论 |
|---|---|---|---|
| A. 扩线程表 | `thread_t` 加 `is_user`/`space`/`user_entry`/`user_stack_top`；一个用户进程 = 一个线程 | M11 需要重构/包一层作业表 | **选 A**（改动小、复用 M9 抢占与栈管理） |
| B. 现在就建 `process_t` | 进程表 + 线程指向进程 + 作业表 | M10 并发只有一个用户进程，收益低、风险大 | 不选 |

### 4.3 进入内核的入口（选定：`int 0x80`）

| 方案 | 做法 | 代价 | 结论 |
|---|---|---|---|
| A. `int 0x80` | IDT 128 号门 DPL=3；与现有 stub/regs_t 体系完全一致 | 比 syscall 指令慢（M10 不在意） | **选 A**（2026-11-25 已定） |
| B. `syscall`/`sysret` | 写 EFER/STAR/LSTAR/FMASK，入口不经 IDT | 需要另一套入口栈与返回路径；M10 无收益 | 不选 |

### 4.4 出错策略（选定：按 CPL 分叉）

- CPL=3 的异常：打印现场 → 当前进程标 DEAD → 调度走。
- CPL=0 的异常：维持 M6/M8 语义，能补页的补页，否则 panic。
- 判据用 `regs_t.cs & 3`，不用错误码的 U/S 位（后者在取指缺页等情况下语义不同）。

## 5. 设计

### 5.1 总览

**新增文件**

| 文件 | 内容 |
|---|---|
| `src/gdt.c` / `gdt.h` | 运行时 GDT（7 项）+ TSS（104B）+ `sgdt`/`str` 自检 |
| `src/syscall.c` / `syscall.h` | 0x80 门安装、`syscall_dispatch`、`sys_write/getpid/exit` |
| `src/syscall_abi.h` | 内核与用户程序共享的调用号/寄存器约定 |
| `src/usermode.c` / `usermode.h` | flat binary 装载、用户空间创建、`user_self_test` |
| `src/user_entry.asm` | `user_enter(rip, rsp)`：设数据段 + 构造 iretq 帧 |
| `user/hello.c` / `user/crash.c` / `user/user.ld` | 两个用户程序与链接脚本 |

**修改文件**

`src/idt.c/h`（0x80 门 + 用户异常分流）、`src/isr.asm`（stub 128）、
`src/sched.c/h`（线程字段、`thread_create_user`、CR3/RSP0 切换、退出信息）、
`src/vm.c/h`（`vm_map_user`、`vm_user_check`）、`src/kernel.c`（初始化与自检顺序）、`Makefile`。

**GDT 不变的部分**：`boot.asm` 的引导期 GDT 保留；新 GDT 中 0x08/0x10 与旧值完全一致，`lgdt` 后 CS 不需要重新加载。

### 5.2 GDT 与 TSS

GDT 7 项（56 字节），放在 `.data`（可写，TSS 描述符要在运行时填 base）：

| 索引 | 选择子 | 含义 | 描述符高 8 字节（参考值） |
|---|---|---|---|
| 0 | 0x00 | null | 0 |
| 1 | 0x08 | 内核代码 DPL0 | `0x00AF9A000000FFFF` |
| 2 | 0x10 | 内核数据 DPL0 | `0x00AF92000000FFFF` |
| 3 | 0x18 | 用户代码 DPL3 | `0x00AFFA000000FFFF` |
| 4 | 0x20 | 用户数据 DPL3 | `0x00AFF2000000FFFF` |
| 5~6 | 0x28 | TSS（16 字节描述符） | type=0x89，base=运行时 `&tss` |

TSS（64 位，104 字节）：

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
```

- `gdt_init()`：填 7 项 → 填 TSS 描述符 base/limit（limit = 103）→ `lgdt` → 重载 DS/ES/FS/GS/SS=0x10（CS 保持 0x08）→ `ltr 0x28`。
- `tss_set_rsp0(uint64_t)`：只写 `tss.rsp0`。每次调度到用户线程前必须写成本线程内核栈顶。
- 自检：`sgdt` 的 limit == 55；`str` 低 16 位 == 0x28；读回 `tss.rsp0` 与写入值一致。

### 5.3 用户地址空间与装载

**虚拟布局**（每进程独立，PML4[129]）：

| 区域 | 地址 | 大小 | 权限 |
|---|---|---|---|
| 用户代码 | `0x0000408000000000` | 装载长度向上取整到页，上限 64KB | P + U（只读） |
| 用户栈 | 顶 `0x0000408000200000`，向下 1 页 | 4KB | P + U + W |

用 PML4[129] 而不是 M8 自检用的 PML4[128]，避免与 `VM_SPACE_TEST_BASE` 语义混用。

**`vm_map_user(space, va, pa, flags)`**

- 与 `vm_map` 相同的对齐/越界/重复映射检查（含 `va < PMM_MAX_PHYS` 拒绝）。
- 与 `vm_map` 的关键差别：**沿途新建的 PML4E/PDPTE/PDE 一律 `PRESENT|WRITE|USER`**，叶子带 `flags | USER`。
- 若沿途已有中间项但缺 USER，直接返回 -1（不悄悄改已有表）。
- 新增 `vm_user_check(space, va, len)`：先检查 `va`/`va+len` 落在 `[USER_BASE, USER_TOP)` 且不溢出，
  再逐页走 `vm_walk(create=0)`，检查每一级 PRESENT+USER，供 `copyin` 使用。

**装载流程**（`usermode.c`）

1. `vm_create_space()` 得新地址空间。
2. 按页遍历嵌入的 blob：`pmm_alloc_frame` → 清零 → `memcpy` 一页 → `vm_map_user(..., P|U)`。
3. 分配一帧当用户栈，清零，`vm_map_user(USER_STACK_TOP-4096, P|U|W)`。
4. 调用 `thread_create_user()`。
5. 失败路径只允许泄漏，不做回收（与 M9/M10 约定一致）。

**嵌入方式**

- 用户程序：`gcc -c` → `ld -T user/user.ld` → `objcopy -O binary` 得 `build/hello.bin` / `build/crash.bin`。
- 再 `objcopy -I binary -O elf64-x86-64 -B i386:x86-64` 转 `build/hello_blob.o`，链进内核。
- 内核声明 `_binary_build_hello_bin_start/_end`（`crash` 同理），`usermode.c` 用这两个符号。
- 链接脚本把 `.text.entry` 放在最前，保证 `_start` 落在 `USER_CODE_BASE`。

**M10 的用户程序内存模型（限制）**

M10 只支持 **text + rodata + 用户栈**，不支持可写全局变量：

- `user/user.ld` 只放 `.text`/`.rodata`，用 `ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0)` 在**链接期**拒绝 `.data`/`.bss`；
- 编译加 `-fno-common`，程序状态放栈上；
- flat binary 只含文件字节；装载时每页仍清零（防御性），但 M10 不承诺映射文件末尾之后的 `.bss`；
- 64KB 上限同时约束**文件大小**与**内存镜像大小**（M10 两者相等）；
- 需要可写数据段时在 M11 扩展：链接脚本导出 `__data_start`/`__bss_start`/`__bss_end`，装载器按段设置权限并清零。M10 不做。

### 5.4 线程表扩展与调度器

```c
typedef struct {
    /* M9 原有字段 */
    uint64_t rsp;
    uint8_t *stack_base;
    size_t stack_size;
    void (*fn)(void);
    const char *name;
    thread_state_t state;
    uint64_t id;
    /* M10 新增 */
    int is_user;
    page_table_t *space;        /* NULL = 内核空间 */
    uint64_t user_entry;        /* 用户态入口 VA（is_user 时有效） */
    uint64_t user_stack_top;
    int exit_cause;             /* 0=在跑, 1=exit 系统调用, 2=异常被杀 */
    long exit_code;
} thread_t;
```

- `thread_create_user(name, entry, stack_top, space)`：复用 `thread_create` 的栈分配/预 fault/初始帧逻辑，只把 `is_user=1`、`fn=NULL`，返回槽号。
- `thread_entry()`：
  ```c
  if (current->is_user) user_enter(current->user_entry, current->user_stack_top);
  else current->fn();
  thread_exit();
  ```
- `sched_preempt()` 在 `context_switch()` **之前**：
  ```c
  if (next->space != prev->space)
      vm_switch(next->space ? next->space : vm_kernel_space());
  tss_set_rsp0(next->is_user ? (uint64_t)(next->stack_base + next->stack_size)
                             : 0 /* 内核线程不用 */);
  ```
  顺序理由：当前执行流在 `prev` 的内核栈上，而内核栈/内核代码在所有空间都共享，所以先换 CR3 再换栈是安全的；`RSP0` 必须在下次 ring3→ring0 之前就位。
- 统一终止路径：新增 `thread_terminate_current(int cause, long code)`（sched.c）：
  写 `exit_cause/exit_code` → `state=DEAD` → `need_resched=1` → `sched_preempt()` → `cli;hlt` 兜底。
  `sys_exit` 与 `user_fault_kill` 都走它；**不要漏 `need_resched=1`**——`sched_preempt()` 开头
  见到 0 会直接返回，而 `int 0x80` 期间 IF=0，没有 tick 能替它置位。
  M9 的 `thread_exit()`（内核线程）与 `dead_count` 保持原语义，用户终止不碰 `dead_count`。
- 用户态抢占观测：`isr_handler` 在分发前，若 `vector == IDT_IRQ_BASE` 且 `(r->cs & 3) == 3`，
  调 `sched_note_user_timer()`；`sched_user_timer_count()` 供自检断言“ring3 期间确实被 IRQ0 打断过”。
- 退出信息自检通过 `sched_exit_info(id, &cause, &code)` 读取。
- **不改** M9 的 EOI 顺序、`thread_create` 临界区、DEAD 跳过规则。

### 5.5 进入 ring3

`src/user_entry.asm`：

```asm
; void user_enter(uint64_t rip /*rdi*/, uint64_t rsp /*rsi*/)
user_enter:
    mov ax, 0x23          ; 用户数据选择子（RPL=3）
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    push qword 0x23       ; SS
    push rsi              ; RSP
    push qword 0x202      ; RFLAGS: IF=1, IOPL=0
    push qword 0x1B       ; CS（用户代码，RPL=3）
    push rdi              ; RIP
    iretq
```

- iretq 弹完 5 项后，CPU 按 `TSS.RSP0` 在**下一次**中断/异常时换栈；M10 不依赖 iretq 之后的旧内核 RSP。
- 用户栈顶 16 字节对齐；入口不压返回地址。
- 用户段寄存器在 CPL0 加载 DPL=3 的数据段是合法的（数据段检查 `max(CPL,RPL) <= DPL`）。

### 5.6 系统调用

**ABI**（`src/syscall_abi.h`，内核与用户共用）

| 项 | 约定 |
|---|---|
| 入口 | `int $0x80` |
| 调用号 | `rax` |
| 参数 | `rdi`, `rsi`, `rdx`（第 4~6 个暂不使用） |
| 返回 | `rax`；负数表示错误 |
| 调用号 | 1=`write`, 2=`getpid`, 3=`exit` |

**门**：`idt_init()` 后由 `syscall_init()` 填 128 号门；`type_attr=0xEE`（P=1, DPL=3, 64 位中断门），选择子 0x08。中断门自动清 IF，与异常/IRQ 路径一致。

**分流**：`isr_handler` 的顺序改为

```c
if (r->vector == 0x80) { syscall_dispatch(r); return; }
if (r->vector >= IDT_IRQ_BASE) { irq_dispatch(r); return; }
if ((r->cs & 3) == 3) { user_fault_kill(r); /* 不返回 */ }
if (r->vector == 14 && vm_handle_page_fault(r)) return;
/* 原 panic 打印 */
```

**`syscall_dispatch`**

- `write(ubuf, len)`：
  1. 检查 `ubuf` 落在用户区、`len <= 4096`、`ubuf+len` 不溢出、`vm_user_check` 全通过；任一失败返回 -1。
  2. 分块拷到内核缓冲区（256B），逐字符 `vga_putchar`。
  3. 返回实际输出字节数。
- `getpid()`：返回当前线程 `id`（M10 不做独立 pid 分配；M11 作业表再规范）。
- `exit(code)`：打印 `M10/USER: exit pid=%lu code=%ld`，然后调 `thread_terminate_current(1, code)`；
  内部已含 `need_resched=1` 与 `sched_preempt()`，本路径不再返回用户态。
- 记录 `last_syscall_cpl = r->cs & 3`，自检断言首次系统调用确实来自 CPL=3。
- 未知调用号返回 -1，不 panic。

**为什么必须 `copyin`**：内核在 CPL0 读用户指针时 U/S 位不生效（SMAP 未开），不校验就会把内核地址当用户缓冲区读，或在内核态触发缺页而 panic。这是 M10 的安全边界，也是 408/OS 里“用户态指针不能直接信任”的落点。

### 5.7 用户态异常

`user_fault_kill(regs_t *r)`：

1. 打印 `M10/USER: fault pid=%lu vec=0x%02lX err=0x%lx rip=0x%lx killed`。
2. 调 `thread_terminate_current(2, r->vector)`（内部写退出信息、标 DEAD、置 `need_resched`、调度走）。
3. 不返回 common stub；万一被切回来，`cli; hlt` 兜底。

不在用户缺页上做按需分页：M10 的用户页在装载时全部映射，缺页一律视为程序错误。

### 5.8 初始化顺序（kmain）

```
idt_init()
gdt_init()            // 新 GDT + TSS + ltr；必须在任何 ring3 之前
syscall_init()        // 0x80 门（依赖 idt_init 之后的 IDT）
vm_init()
pmm_init(mb_info)
heap_init()
sched_init()
pic_init()
timer_init(100)
pic_unmask(1)
keyboard_init()
pmm_self_test() → vm_self_test() → heap_self_test()
timer_self_test() → sched_self_test()
user_self_test()      // 新增，IF=1
Hello, kernel! / 主循环
```

`gdt_init` 提前到 `vm_init` 之前：不依赖内存管理，越早越安全。
`syscall_init` 只改 IDT 第 128 项，放在 `idt_init` 之后即可。

### 5.9 用户程序与自检

**`user/hello.c`**（槽 4）

1. `write("M10/USER: hello from ring3\n")`。
2. `getpid()` 两次，必须相等且 >0。
3. `exit(pid)`。

**`user/probe.c`**（槽 5）

1. `write("M10/USER: probe bad pointer\n")`。
2. `long r = write((void *)(USER_CODE_BASE + 0x180000), 4);`
   该地址在用户区内、但代码区（≤64KB）与栈页（`USER_TOP-4096`）之间，未映射；期望返回 -1。
3. `r == -1` 时 `write("M10/USER: bad pointer rejected\n")`；否则 `exit(-1)`。
4. 自旋约 `5×10^7` 次 `pause`（足够跨过多个 10ms tick，给 IRQ0 抢占 ring3 的机会），
   然后 `exit(getpid())`。

**`user/crash.c`**（槽 6）

1. `write("M10/USER: crash will fault\n")`。
2. **写**地址 0：`*(volatile long *)0 = 1;`
   低 1GB 是内核恒等映射（U/S=0），CPL3 下触发 #PF（P=1, U/S=1, W=1）。
3. 不应返回；若返回则 `exit(0)`。

**`user_self_test()` 验收输出（期望）**

```
M10/GDT: user segs + TSS PASS
M10/USER: hello from ring3
M10/USER: exit pid=4 code=4
M10/USER: hello PASS
M10/USER: probe bad pointer
M10/USER: bad pointer rejected
M10/USER: exit pid=5 code=5
M10/USER: probe PASS
M10/USER: ring3 preempt count=N PASS
M10/USER: crash will fault
M10/USER: fault pid=6 vec=0x0E err=0x... rip=0x... killed
M10/USER: fault killed PASS
M10/USER: self-test PASS
```

判定条件：

- GDT：`sgdt.limit==55`、`str==0x28`、TSS.rsp0 回读一致。
- hello：用户行出现；`exit_cause==1`、`exit_code==4`；`last_syscall_cpl==3`。
- probe：坏指针 `write` 返回 -1，进程继续运行到 `exit`；`exit_cause==1`、`exit_code==5`；
  `sched_user_timer_count() > 0`（ring3 期间确实被 IRQ0 打断并恢复过）。
- crash：`exit_cause==2`、`exit_code==0x0E`；之后内核仍打印 `Hello, kernel!`、键盘可用。
- 主线程在三次等待中都不能被死线程卡住（沿用 M9 的自旋 + tick 超时）。

**回归口径**：M8/M9 自检在 `user_self_test()` **之前**已经跑完并通过，同一次启动里**不重跑**
`sched_self_test()`——它要再建 3 个线程，而槽 1~3 是 M9 留下的 DEAD、4~6 已被 M10 占用，
槽位回收是 M11 的事。崩溃后的“内核还活着”用同一启动里的 `Hello, kernel!` + `sendkey h` 证明；
完整的 M8/M9 回归用**同一份代码的独立启动**（输出在 M10 行之前）核对。

**VGA 输出顺序**：VGA 不可重入。main 只在“创建用户线程之前”或“该线程已 DEAD 之后”打印；
用户线程 RUNNABLE 期间 main 只轮询、不打印（syscall 内的打印发生在 IF=0、且只有一个用户线程在跑）。

### 5.10 负对照（实施计划里逐条执行）

| # | 故意改坏 | 预测症状 | 验证点 |
|---|---|---|---|
| 1 | `vm_map_user` 只给叶子加 USER，中间层不加 | 用户第一条取指 #PF（P=1,U=1），进程被杀，无 hello 输出 | 全链路 U/S 必须都置位 |
| 2 | 0x80 门用 `0x8E`（DPL=0） | 用户 `int $0x80` 触发 #GP，进程被杀，无 hello 输出 | 门 DPL=3 |
| 3 | 调度到用户线程前不写 `TSS.RSP0`（保持 0） | 用户第一次系统调用/中断 → 换栈到 0 → #DF/triple fault（黑屏/重启） | RSP0 必须每切换更新 |
| 4 | `sys_write` 去掉 `vm_user_check`，由 `probe.c` 传 `USER_CODE_BASE+0x180000`（用户区内未映射） | 内核 CPL0 缺页 → `vm_handle_page_fault` 不管 → panic，probe 不打印 `bad pointer rejected` | copyin 必须校验 |
| 5 | 用户异常改回 panic 分支 | crash 程序把内核停死，无 `fault killed PASS` | 按 CPL 分叉 |

每次负对照后必须还原并复验全 PASS；结果与预测写进实施记录。

## 6. 硬规则与易踩坑

1. **U/S 位是逐级的**：PML4E/PDPTE/PDE/PTE 任一层缺 USER，CPL3 访问都 #PF。这是 M10 最容易“看起来映射了却跑不起来”的坑。
2. **`TSS.RSP0` 必须在每次切到用户线程前更新**，且指向该线程内核栈顶；否则用户态第一次进内核就换栈到旧值/0。
3. **先换 CR3，再 `context_switch`**：当前内核栈在共享高半区，换 CR3 不影响正在执行的代码；反过来在旧空间里跳进新线程栈也可以，但会让“哪些映射必须共享”变得依赖时序，不采用。
4. **系统调用期间 IF=0**（中断门），`write` 的长度必须封顶，不能在内核里长时间关中断。
5. **用户异常分流必须在 IRQ 分支之后、#PF 恢复之前**：0x80 先于 IRQ；CPL3 的 #PF 不能交给内核堆区的按需分页。
6. **用户线程退出后不能回到用户态**：`sys_exit`/`user_fault_kill` 都不能返回 common stub；兜底 `cli; hlt`。
7. **内核线程的 `space == NULL`** 表示内核空间；不要为 NULL 调 `vm_switch`。
8. **用户程序编译必须关 SSE/red zone/stack protector**，否则用户态第一条 SSE 指令可能 #NM/#UD（内核没开 OSFXSR）。
9. **`thread_create_user` 仍是 IF=0 临界区**，沿用 M9 的 release 屏障；新线程栈页必须预 fault。
10. **用户程序内存模型有限制**：M10 只允许 text+rodata+栈；`.data`/`.bss` 由链接脚本 `ASSERT` 拒绝。装载仍清零每页，防止读到上一使用者的数据。
11. **`sys_exit`/用户异常必须走 `thread_terminate_current()`**：它含 `need_resched=1`；手抄步骤漏掉这句会导致进程标 DEAD 后切不走、内核停在 `cli;hlt`。
12. **VGA 不可重入**：main 不要在用户线程 RUNNABLE 时打印；用户线程的输出只经 `write` 系统调用，处理期间 IF=0。

## 7. 已知缺口（明确留给 M11）

- 线程槽 DEAD 不回收（M9 的 1~3 槽已被占用；M10 自检用 4/5/6，够用）。因此**同一次启动不重跑**
  `sched_self_test`，全量回归用独立启动。
- 用户地址空间的页表页与数据帧不回收；进程退出后泄漏。
- `getpid` 返回槽号，不保证从 1 开始、不复用。
- 用户程序不支持可写数据段（`.data`/`.bss`），M11 需要时再扩展装载器。
- 用户栈固定 4KB，无按需增长/guard page。
- 无 NX：用户栈可执行；无 SMEP/SMAP：copyin 校验是纯软件。
- 无 `wait`：父（main）轮询退出信息。
- 单 TSS、单核；M11 多作业时仍是“每次切换改 RSP0”，不启用多 TSS/IST。
- 用户程序固定装载在 `0x408000000000`，不支持重定位/ELF。

## 8. 附录：常量与接口速查

| 常量 | 值 |
|---|---|
| 内核代码/数据选择子 | 0x08 / 0x10 |
| 用户代码/数据选择子 | 0x18 / 0x20（RPL3 用 0x1B / 0x23） |
| TSS 选择子 | 0x28 |
| GDT 项数 / limit | 7 / 55 |
| TSS 大小 / iomap_base | 104 / 104 |
| 系统调用向量 | 0x80（门 type_attr=0xEE） |
| 调用号 | 1=write, 2=getpid, 3=exit |
| 用户代码基址 | 0x0000408000000000（PML4[129]） |
| 用户栈顶 / 用户区上界 | 0x0000408000200000（栈占 1 页） |
| 用户程序上限 | 64KB（文件与内存镜像同尺寸） |
| 用户请求 RFLAGS | 0x202 |
| write 单次上限 | 4096 字节 |

**新增/变更接口**

```c
/* gdt.h */
int  gdt_init(void);
void tss_set_rsp0(uint64_t rsp0);

/* syscall.h */
void syscall_init(void);
void syscall_dispatch(regs_t *r);
int  syscall_last_cpl(void);          /* 自检用 */

/* vm.h */
int  vm_map_user(page_table_t *space, uint64_t va, uint64_t pa, uint64_t flags);
int  vm_user_check(page_table_t *space, uint64_t va, uint64_t len);

/* sched.h */
int  thread_create_user(const char *name, uint64_t entry, uint64_t stack_top,
                        page_table_t *space);
void thread_terminate_current(int cause, long code) __attribute__((noreturn));
void sched_note_user_timer(void);
uint64_t sched_user_timer_count(void);
int  sched_exit_info(uint64_t id, int *cause, long *code);

/* usermode.h */
int  user_self_test(void);
```

---

## 实施订正（2026-12-06）

实施与设计无行为分歧；以下为落地时补充的接口与取证口径，不改变 §5 的设计：

- **接口补充**：实施新增 `sched_current_id()`（`getpid` 与故障打印需要）、`user_fault_kill()`（原型在 `syscall.h`）、`idt_set_gate()`（`idt.h`），`user_enter` 原型放在 `usermode.h`。
- **链接细节**：`user_entry.asm` 与 objcopy 生成的 blob 均补 `.note.GNU-stack`，避免新增 ld 的可执行栈警告；构建仍只有 M5 登记的两条 ld 警告。
- **负对照 3 取证**：QEMU 在 triple fault 后会直接退出（`-no-reboot` 下 `memsave` 来不及执行），实际用 `-no-shutdown -d int` 取证 —— 屏幕无 `hello from ring3`、`v=08` 计数为 1；还原后 GREEN。
- **512MB 回归的 free**：`M8/PMM: total=262144 free=130753`，比 M9 的 130754 少 1 帧，来自内核镜像（嵌入 hello/probe/crash 三个 blob）变大；该行在 `pmm_self_test` 开始时打印，M10 用户空间的帧泄漏发生在此之后，不体现在这个数上。
