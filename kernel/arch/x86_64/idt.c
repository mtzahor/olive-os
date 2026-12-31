#include "idt.h"
#include "gdt.h"
#include "cpu.h"
#include "console/kprintf.h"
#include "sched/sched.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/elf_load.h"
#include "lib/string.h"

#ifndef OLIVE_BUILD_COMMIT
#define OLIVE_BUILD_COMMIT "unknown"
#endif

typedef struct {
    u16 offset_lo;
    u16 selector;
    u8  ist;
    u8  type_attr;
    u16 offset_mid;
    u32 offset_hi;
    u32 reserved;
} PACKED IdtEntry;

typedef struct {
    u16 limit;
    u64 base;
} PACKED Idtr;

static IdtEntry g_idt[256] __attribute__((aligned(16)));
static IrqHandler g_handlers[256];

extern u64 isr_stub_table[256];

static const char *const g_exc_names[32] = {
    "Divide Error (#DE)", "Debug (#DB)", "NMI", "Breakpoint (#BP)",
    "Overflow (#OF)", "Bound Range (#BR)", "Invalid Opcode (#UD)", "Device Not Available (#NM)",
    "Double Fault (#DF)", "Coprocessor Segment", "Invalid TSS (#TS)", "Segment Not Present (#NP)",
    "Stack Fault (#SS)", "General Protection (#GP)", "Page Fault (#PF)", "Reserved",
    "x87 FPU (#MF)", "Alignment Check (#AC)", "Machine Check (#MC)", "SIMD FP (#XM)",
    "Virtualization (#VE)", "Control Protection (#CP)", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor Injection", "VMM Communication", "Security Exception", "Reserved"
};

static void set_gate(u8 vec, u64 handler, u8 ist, u8 type_attr) {
    g_idt[vec].offset_lo = (u16)(handler & 0xFFFF);
    g_idt[vec].selector = SEL_KERNEL_CS;
    g_idt[vec].ist = ist & 0x7;
    g_idt[vec].type_attr = type_attr;
    g_idt[vec].offset_mid = (u16)((handler >> 16) & 0xFFFF);
    g_idt[vec].offset_hi = (u32)((handler >> 32) & 0xFFFFFFFF);
    g_idt[vec].reserved = 0;
}

void idt_load(void) {
    Idtr idtr = {
        .limit = sizeof(g_idt) - 1,
        .base = (u64)g_idt,
    };
    __asm__ volatile("lidt %0" :: "m"(idtr) : "memory");
}

void idt_init(void) {
    memset(g_idt, 0, sizeof(g_idt));
    memset(g_handlers, 0, sizeof(g_handlers));

    for (u32 i = 0; i < 256; i++) {
        u8 ist = (i == 8) ? 1 : 0; /* Double Fault uses IST1 */
        set_gate((u8)i, isr_stub_table[i], ist, 0x8E); /* Interrupt gate, DPL 0 */
    }

    idt_load();
}

void idt_register_handler(u8 vector, IrqHandler handler) {
    g_handlers[vector] = handler;
}

void isr_dispatch(InterruptFrame *frame) {
    if (cpu_features()->has_smap) clac();
    u8 vec = (u8)frame->vector;
    if (g_handlers[vec]) {
        g_handlers[vec](frame);
        if ((frame->cs & 3) == 3) {
            Thread *cur = sched_current();
            if (cur && (cur->kill_pending || (cur->proc && cur->proc->killed))) {
                i64 code = cur->kill_pending ? cur->exit_code : cur->proc->exit_code;
                thread_exit_current(code);
            }
        }
        return;
    }

    if (vec < 32) {
        u64 cr2 = read_cr2();
        u64 cr3 = read_cr3();
        bool from_user = (frame->cs & 3) == 3;
        if (vec == 14 && !from_user) {
            Thread *cur = sched_current();
            if (cur && cur->uaccess_fault_rip != 0) {
                frame->rip = cur->uaccess_fault_rip;
                cur->uaccess_fault_rip = 0;
                return;
            }
        }
        if (from_user) {
            Thread *cur = sched_current();
            Process *p = cur ? cur->proc : NULL;
            char sym[96];
            u64 sym_off = 0;
            bool has_sym = elf_resolve_proc_symbol(p, frame->rip, sym, sizeof(sym), &sym_off);
            kprintf("\n[FAULT] pid=%u (%s) tid=%u %s (vec=%u err=0x%lx) RIP=%p (%s+0x%lx) CR2=0x%lx RSP=%p commit=%s — terminating process\n",
                    p ? p->pid : 0U, p ? p->name : "?", cur ? cur->tid : 0U,
                    g_exc_names[vec], (u32)vec, frame->err_code,
                    (void *)frame->rip, has_sym ? sym : "<unknown>", has_sym ? sym_off : 0ULL,
                    cr2, (void *)frame->rsp, OLIVE_BUILD_COMMIT);
            if (p) {
                process_fault_current(p, (u32)vec, frame->rip, cr2);
            } else {
                thread_exit_current(-(i64)(128U + vec));
            }
        }
        char ksym[96];
        u64 ksym_off = 0;
        bool has_ksym = elf_resolve_kernel_symbol(frame->rip, ksym, sizeof(ksym), &ksym_off);
        u64 pml4_e = ((u64 *)((cr3 & 0x000FFFFFFFFFF000ULL) + HHDM_BASE))[(cr2 >> 39) & 0x1FF];
        kprintf("\n[EXCEPTION] %s (vec=%u err=0x%lx cr2=0x%lx cr3=0x%lx pml4e=0x%lx user=%u commit=%s)\n",
                g_exc_names[vec], (u32)vec, frame->err_code, cr2, cr3, pml4_e, 0U, OLIVE_BUILD_COMMIT);
        kprintf("  RIP=%p (%s+0x%lx) CS=0x%lx RFLAGS=0x%lx RSP=%p SS=0x%lx\n",
                (void *)frame->rip, has_ksym ? ksym : "<unknown>", has_ksym ? ksym_off : 0ULL,
                frame->cs, frame->rflags, (void *)frame->rsp, frame->ss);
        kprintf("  RAX=%p RBX=%p RCX=%p RDX=%p\n",
                (void *)frame->rax, (void *)frame->rbx, (void *)frame->rcx, (void *)frame->rdx);
        kprintf("  RSI=%p RDI=%p RBP=%p\n",
                (void *)frame->rsi, (void *)frame->rdi, (void *)frame->rbp);
        kpanic("Unhandled CPU exception: %s", g_exc_names[vec]);
    }
}
