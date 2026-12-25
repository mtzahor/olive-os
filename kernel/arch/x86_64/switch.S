.section .text

.global context_switch
.type context_switch, @function
context_switch:
    /* rdi = &prev->context_rsp, rsi = next->context_rsp */
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    mov %rsp, (%rdi)
    mov %rsi, %rsp

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
.size context_switch, . - context_switch

.global thread_entry_trampoline
.type thread_entry_trampoline, @function
thread_entry_trampoline:
    andq $-16, %rsp
    cld
    call thread_start_current
1:
    cli
    hlt
    jmp 1b
.size thread_entry_trampoline, . - thread_entry_trampoline

.global enter_usermode
.type enter_usermode, @function
enter_usermode:
    /* rdi = entry_va, rsi = user_rsp, rdx = arg */
    cli
    /* Swap GS BEFORE loading %gs selector (writing %gs zeros IA32_GS_BASE!). */
    swapgs
    mov $0x1B, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs

    pushq $0x1B      /* SS = SEL_USER_DS */
    pushq %rsi       /* RSP */
    pushq $0x202     /* RFLAGS (IF=1) */
    pushq $0x23      /* CS = SEL_USER_CS */
    pushq %rdi       /* RIP */

    mov %rdx, %rdi   /* pass arg as first C parameter */
    xor %rax, %rax
    xor %rbx, %rbx
    xor %rcx, %rcx
    xor %rdx, %rdx
    xor %rsi, %rsi
    xor %rbp, %rbp
    xor %r8, %r8
    xor %r9, %r9
    xor %r10, %r10
    xor %r11, %r11
    xor %r12, %r12
    xor %r13, %r13
    xor %r14, %r14
    xor %r15, %r15
    iretq
.size enter_usermode, . - enter_usermode
