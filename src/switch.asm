; 来源声明 —— 详见 docs/AI-使用记录.md
;   AI 生成: 2026-11-21, M9 Task 2。原档位 🔴(上下文现场的保存/恢复承载 M9 概念);
;            队员「接着来」走效率出口, 由 AI 代写并代跑验收。
;
; 本文件只懂寄存器现场, 不懂调度策略(那是 sched.c)。
;
; context_switch(uint64_t *save_rsp, uint64_t new_rsp)
;   rdi = &prev->rsp   rsi = next->rsp
;
; 栈上布局(从高地址往低):
;   [返回地址][rbp][rbx][r12][r13][r14][r15] ← rsp 保存点
; 恢复时反序弹出, 最后 ret。
; 不保存/恢复 RFLAGS —— IF 由调用点管理(见计划 §0.7)。
;
; .note.GNU-stack: 告诉链接器本文件不需要可执行栈, 避免新增 ld 警告。

bits 64

section .text

global context_switch
context_switch:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15

    mov qword [rdi], rsp    ; 保存旧线程的栈指针
    mov rsp, rsi            ; 换到新线程的栈

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

extern thread_entry
global thread_entry_trampoline
thread_entry_trampoline:
    ; 新线程第一次运行: 此刻 IF=0(刚从 context_switch 的 ret 进来),
    ; 必须开中断, 否则永远不会被 tick 抢占。
    sti
    call thread_entry
    ; thread_entry 正常不会返回; 万一返回, 停机兜底。
    cli
    hlt
    jmp $

section .note.GNU-stack noalloc noexec nowrite progbits
