; 来源声明 —— 详见 docs/AI-使用记录.md
;   AI 生成: 2026-12-04, M10 Task 2。原档位 🔴(ring3 入口帧承载 M10 概念)。
;
; void user_enter(uint64_t rip /*rdi*/, uint64_t rsp /*rsi*/)
;
; iretq 帧从高到低: SS, RSP, RFLAGS, CS, RIP。
;   0x23 = 用户数据(RPL3), 0x1B = 用户代码(RPL3), 0x202 = IF=1 + 保留位。
; iretq 弹完这 5 项后 CPU 进入 ring3; 下一次中断/异常时 CPU 从 TSS.RSP0
; 取内核栈顶(由 sched_preempt 在切到用户线程前写好)。
;
; 数据段在 CPL0 加载 DPL=3 的选择子是合法的: 数据段检查 max(CPL,RPL) <= DPL。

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
