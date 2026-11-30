/*
 * nxlibc - user-level thread context switch (src/thread/thread.c).
 *
 * void __nxc_ctx_switch(void **save_sp, void *new_sp)
 *   Saves the System V callee-saved state of the running thread on its own
 *   stack (rbp, rbx, r12-r15, MXCSR, x87 control word), stores the stack
 *   pointer in *save_sp, switches to new_sp and restores the same state from
 *   there. Caller-saved registers need no saving: this is a function call.
 *
 * Frame on a saved stack, lowest address first (thread.c builds the same
 * frame for a new thread):
 *   +0  MXCSR (low 4 bytes), x87 control word (bytes 4-5)
 *   +8  r15   +16 r14   +24 r13   +32 r12   +40 rbx   +48 rbp
 *   +56 return address
 *
 * __nxc_thread_trampoline is the return address of a new thread's first
 * frame: r12 holds the thread, the stack is 16-byte aligned, and it calls
 * __nxc_thread_main(thread), which never returns.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

    .text
    .globl __nxc_ctx_switch
    .hidden __nxc_ctx_switch
    .type __nxc_ctx_switch, @function
__nxc_ctx_switch:
    push    %rbp
    push    %rbx
    push    %r12
    push    %r13
    push    %r14
    push    %r15
    sub     $8, %rsp
    stmxcsr (%rsp)
    fnstcw  4(%rsp)
    mov     %rsp, (%rdi)
    mov     %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw   4(%rsp)
    add     $8, %rsp
    pop     %r15
    pop     %r14
    pop     %r13
    pop     %r12
    pop     %rbx
    pop     %rbp
    ret
    .size __nxc_ctx_switch, .-__nxc_ctx_switch

    .globl __nxc_thread_trampoline
    .hidden __nxc_thread_trampoline
    .type __nxc_thread_trampoline, @function
__nxc_thread_trampoline:
    xor     %ebp, %ebp              /* end of stack traces */
    mov     %r12, %rdi
    call    __nxc_thread_main
    ud2                             /* __nxc_thread_main never returns */
    .size __nxc_thread_trampoline, .-__nxc_thread_trampoline

    .section .note.GNU-stack, "", @progbits
