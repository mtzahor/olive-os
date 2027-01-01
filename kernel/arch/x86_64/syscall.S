.section .text
.global syscall_entry
.type syscall_entry, @function
syscall_entry:
    /* Interrupts masked by IA32_FMASK. Swap user GS with per-CPU CpuLocal* in KERNEL_GS_BASE. */
    swapgs
    mov %rsp, %gs:16    /* CpuLocal.syscall_scratch_rsp */
    mov %gs:8, %rsp     /* CpuLocal.kstack_top */

    /* Push 16 qwords (128 bytes) -> RSP stays 16-byte aligned for C call */
    pushq %gs:16
    pushq %rcx /* user RIP */
    pushq %r11 /* user RFLAGS */
    pushq %r15
    pushq %r14
    pushq %r13
    pushq %r12
    pushq %rbp
    pushq %rbx
    pushq %r9
    pushq %r8
    pushq %r10
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rax

    mov %rsp, %rdi
    cld
    sti
    call syscall_dispatch
    /* Return value is in %rax; skip saved rax slot */
    addq $8, %rsp

    popq %rdi
    popq %rsi
    popq %rdx
    popq %r10
    popq %r8
    popq %r9
    popq %rbx
    popq %rbp
    popq %r12
    popq %r13
    popq %r14
    popq %r15

    cli
    popq %r11
    popq %rcx
    popq %rsp
    swapgs
    sysretq
.size syscall_entry, . - syscall_entry
