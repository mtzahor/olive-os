.section .text.start, "ax"
.global _start
.type _start, @function
_start:
    /* rdi = arg0 (unused for init main) */
    xor %rbp, %rbp
    call main
    mov %rax, %rdi
    mov $3, %rax /* SYS_EXIT */
    syscall
1:
    jmp 1b
.size _start, . - _start
