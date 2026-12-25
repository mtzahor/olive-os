#include "cpu.h"
#include "gdt.h"

extern void syscall_entry(void);

void syscall_init(void) {
    /* IA32_STAR:
     *   bits 47:32 = kernel CS (0x08 -> SS = 0x10)
     *   bits 63:48 = sysret base (0x10 -> CS = 0x23, SS = 0x1B) */
    u64 star = ((u64)SEL_KERNEL_CS << 32) | ((u64)0x10 << 48);
    wrmsr(MSR_IA32_STAR, star);
    wrmsr(MSR_IA32_LSTAR, (u64)syscall_entry);
    /* Clear TF (8), IF (9), DF (10), and AC (18, SMAP bypass prevention) on syscall entry */
    wrmsr(MSR_IA32_FMASK, (1ULL << 8) | (1ULL << 9) | (1ULL << 10) | (1ULL << 18));
}
