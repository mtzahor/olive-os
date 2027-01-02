#pragma once

#include <olive/types.h>

#define IRQ_VEC_TIMER          32
#define IRQ_VEC_GPU            40
#define IRQ_VEC_WAKE           0xFC
#define IRQ_VEC_TLB_SHOOTDOWN  0xFD
#define IRQ_VEC_HALT           0xFE
#define IRQ_VEC_SPURIOUS       0xFF

typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector;
    u64 err_code;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
} InterruptFrame;

typedef void (*IrqHandler)(InterruptFrame *frame);

void idt_init(void);
void idt_load(void);
void idt_register_handler(u8 vector, IrqHandler handler);
