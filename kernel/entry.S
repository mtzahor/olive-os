.section .text.boot, "ax"
.global _start
.type _start, @function
_start:
    cli
    cld
    /* Preserve OliveBootInfo* in rdi across stack setup */
    lea __boot_stack_top(%rip), %rsp
    xor %rbp, %rbp
    call kmain
.hang:
    cli
    hlt
    jmp .hang
.size _start, . - _start

.section .bss
.align 16
__boot_stack_bottom:
    .skip 65536
.global __boot_stack_top
__boot_stack_top:
