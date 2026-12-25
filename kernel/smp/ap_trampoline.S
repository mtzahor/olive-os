/* Real-mode -> Protected-mode -> 64-bit Long-mode AP startup trampoline.
 * Copied verbatim to physical 0x8000; reads mailbox at physical 0x8F00:
 *   +0x00: u64 cr3 (temporary PML4 with identity map + higher half)
 *   +0x08: u64 stack_top
 *   +0x10: u64 entry_fn (ap_main)
 *   +0x18: u64 cpu_ptr  (CpuLocal *)
 */

.set TRAMP_BASE, 0x8000
.set MAILBOX,    0x8F00

.section .rodata
.align 16
.global ap_trampoline_start
.global ap_trampoline_end
ap_trampoline_start:
.code16
    cli
    cld
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss

    lgdt (TRAMP_BASE + (ap_gdt_ptr - ap_trampoline_start))

    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0

    ljmpl $0x08, $(TRAMP_BASE + (ap_pm32 - ap_trampoline_start))

.code32
ap_pm32:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov %ax, %fs
    mov %ax, %gs

    /* Enable PAE (CR4.PAE = bit 5) */
    mov %cr4, %eax
    or $(1 << 5), %eax
    mov %eax, %cr4

    /* Load temporary PML4 */
    mov (MAILBOX + 0), %eax
    mov %eax, %cr3

    /* Enable Long Mode (EFER.LME = bit 8) + NXE (bit 11) */
    mov $0xC0000080, %ecx
    rdmsr
    or $((1 << 8) | (1 << 11)), %eax
    wrmsr

    /* Enable Paging (CR0.PG = bit 31) */
    mov %cr0, %eax
    or $(1 << 31), %eax
    mov %eax, %cr0

    ljmpl $0x18, $(TRAMP_BASE + (ap_lm64 - ap_trampoline_start))

.code64
ap_lm64:
    mov $0x20, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov %ax, %fs
    mov %ax, %gs

    mov $(MAILBOX), %rbx
    mov 8(%rbx), %rsp
    mov 24(%rbx), %rdi
    mov 16(%rbx), %rax
    xor %rbp, %rbp
    jmp *%rax

.align 8
ap_gdt:
    .quad 0x0000000000000000 /* 0x00: null */
    .quad 0x00CF9A000000FFFF /* 0x08: 32-bit code */
    .quad 0x00CF92000000FFFF /* 0x10: 32-bit data */
    .quad 0x00AF9A000000FFFF /* 0x18: 64-bit code */
    .quad 0x00CF92000000FFFF /* 0x20: 64-bit data */
ap_gdt_ptr:
    .word (ap_gdt_ptr - ap_gdt - 1)
    .long (TRAMP_BASE + (ap_gdt - ap_trampoline_start))
ap_trampoline_end:
.code64
