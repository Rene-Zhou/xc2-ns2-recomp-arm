// SPDX-License-Identifier: GPL-3.0-or-later
// A cooperative switch is an ordinary ABI call. Save the nonvolatile registers,
// floating-point control environment and stack pointer. Never change pthread TLS.
#ifdef __APPLE__
#define C(name) _##name
#else
#define C(name) name
#endif

.text
.p2align 4
.globl C(nxrt_fiber_make)
.globl C(nxrt_fiber_swap)
#if defined(__aarch64__)
// void* make(void* top, void (*entry)()); top points just beyond a zeroed stack.
C(nxrt_fiber_make):
    sub x0, x0, #176
    str x1, [x0, #88]       // x30 returned to by the first swap
    mrs x2, fpcr
    mrs x3, fpsr
    stp x2, x3, [x0, #160]
    ret

// void swap(void** previous_sp, void* next_sp)
C(nxrt_fiber_swap):
    sub sp, sp, #176
    stp x19, x20, [sp]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x2, fpcr
    mrs x3, fpsr
    stp x2, x3, [sp, #160]
    mov x2, sp
    str x2, [x0]
    mov sp, x1
    ldp x19, x20, [sp]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x2, x3, [sp, #160]
    msr fpcr, x2
    msr fpsr, x3
    add sp, sp, #176
    ret
#elif defined(__x86_64__)
// The Linux development host uses the SysV ABI (rsp % 16 == 8 on entry).
C(nxrt_fiber_make):
    leaq -80(%rdi), %rax
    movq %rsi, 64(%rax)
    stmxcsr (%rax)
    fnstcw 4(%rax)
    ret

C(nxrt_fiber_swap):
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $16, %rsp
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    addq $16, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
#else
#error Unsupported POSIX fiber ABI
#endif
#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
