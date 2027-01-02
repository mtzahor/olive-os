#include <olive/syscall.h>
#include <olive/input.h>
#include <olive/net.h>
#include <olive/gpu.h>
#include <olive/audio.h>
#include <olive/storage.h>
#include <olive/acpi.h>
#include "cap/cap.h"
#include "cap/ipc.h"
#include "cap/irq.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "acpi/pm.h"
#include "proc/process.h"
#include "proc/elf_load.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/heap.h"
#include "arch/x86_64/cpu.h"
#include "console/kprintf.h"
#include "console/bootlog.h"
#include "console/fb.h"
#include "input/kbd.h"
#include "input/pointer.h"
#include "pci/pci.h"
#include "gpu/intel_xe.h"
#include "gpu/intel_xe_internal.h"
#include "audio/intel_hda.h"
#include "storage/blk.h"
#include "usb/xhci.h"
#include "net/rtw89.h"
#include "net/rtw89_probe.h"
#include "smp/smp.h"
#include "time/timer.h"
#include "lib/string.h"

typedef struct {
    u64 rax; /* num */
    u64 rdi; /* arg0 */
    u64 rsi; /* arg1 */
    u64 rdx; /* arg2 */
    u64 r10; /* arg3 */
    u64 r8;  /* arg4 */
    u64 r9;  /* arg5 */
    u64 rbx, rbp, r12, r13, r14, r15;
    u64 r11, rcx, user_rsp;
} SyscallFrame;

/* Global singleton capability objects (immortal, never freed) */
CapObject g_cap_console = { .type = CAP_CONSOLE, .refcount = 1, .immortal = true, .destroy = NULL };
CapObject g_cap_sysinfo = { .type = CAP_SYSINFO, .refcount = 1, .immortal = true, .destroy = NULL };

static OliveFramebuffer g_fb_snapshot;
static u64 g_shell_mod_phys = 0;
static u64 g_shell_mod_size = 0;
static u64 g_ramfs_mod_phys = 0;
static u64 g_ramfs_mod_size = 0;
static u64 g_desktop_mod_phys = 0;
static u64 g_desktop_mod_size = 0;
static u64 g_netd_mod_phys = 0;
static u64 g_netd_mod_size = 0;
static u64 g_wp_mod_phys = 0;
static u64 g_wp_mod_size = 0;
static u64 g_apps_mod_phys = 0;
static u64 g_apps_mod_size = 0;
static u64 g_kernel_mod_phys = 0;
static u64 g_kernel_mod_size = 0;
static u64 g_init_mod_phys = 0;
static u64 g_init_mod_size = 0;
static u64 g_rtw_fw_mod_phys = 0;
static u64 g_rtw_fw_mod_size = 0;
static u64 g_bootx64_mod_phys = 0;
static u64 g_bootx64_mod_size = 0;
static u64 g_buildid_mod_phys = 0;
static u64 g_buildid_mod_size = 0;

void syscalls_set_fb_info(const OliveFramebuffer *fb) {
    if (fb) g_fb_snapshot = *fb;
}

void syscalls_set_shell_module(u64 phys, u64 size) {
    g_shell_mod_phys = phys;
    g_shell_mod_size = size;
}

void syscalls_set_ramfs_module(u64 phys, u64 size) {
    g_ramfs_mod_phys = phys;
    g_ramfs_mod_size = size;
}

void syscalls_set_desktop_module(u64 phys, u64 size) {
    g_desktop_mod_phys = phys;
    g_desktop_mod_size = size;
}

void syscalls_set_netd_module(u64 phys, u64 size) {
    g_netd_mod_phys = phys;
    g_netd_mod_size = size;
}

void syscalls_set_wallpaper_module(u64 phys, u64 size) {
    g_wp_mod_phys = phys;
    g_wp_mod_size = size;
}

void syscalls_set_apps_module(u64 phys, u64 size) {
    g_apps_mod_phys = phys;
    g_apps_mod_size = size;
}

void syscalls_set_extra_modules(u64 k_phys, u64 k_sz, u64 i_phys, u64 i_sz,
                                u64 fw_phys, u64 fw_sz, u64 b_phys, u64 b_sz,
                                u64 id_phys, u64 id_sz) {
    g_kernel_mod_phys = k_phys;   g_kernel_mod_size = k_sz;
    g_init_mod_phys = i_phys;     g_init_mod_size = i_sz;
    g_rtw_fw_mod_phys = fw_phys;  g_rtw_fw_mod_size = fw_sz;
    g_bootx64_mod_phys = b_phys;  g_bootx64_mod_size = b_sz;
    g_buildid_mod_phys = id_phys; g_buildid_mod_size = id_sz;
}

static bool lookup_boot_module(u64 idx, u64 *out_phys, u64 *out_size) {
    u64 p = 0, s = 0;
    switch (idx) {
    case OLIVE_MOD_SHELL:      p = g_shell_mod_phys;   s = g_shell_mod_size;   break;
    case OLIVE_MOD_RAMFS:      p = g_ramfs_mod_phys;   s = g_ramfs_mod_size;   break;
    case OLIVE_MOD_DESKTOP:    p = g_desktop_mod_phys; s = g_desktop_mod_size; break;
    case OLIVE_MOD_NETD:       p = g_netd_mod_phys;    s = g_netd_mod_size;    break;
    case OLIVE_MOD_WALLPAPERS: p = g_wp_mod_phys;      s = g_wp_mod_size;      break;
    case OLIVE_MOD_APPS:       p = g_apps_mod_phys;    s = g_apps_mod_size;    break;
    case OLIVE_MOD_KERNEL:     p = g_kernel_mod_phys;  s = g_kernel_mod_size;  break;
    case OLIVE_MOD_INIT:       p = g_init_mod_phys;    s = g_init_mod_size;    break;
    case OLIVE_MOD_RTW_FW:     p = g_rtw_fw_mod_phys;  s = g_rtw_fw_mod_size;  break;
    case OLIVE_MOD_BOOTX64:    p = g_bootx64_mod_phys; s = g_bootx64_mod_size; break;
    case OLIVE_MOD_BUILDID:    p = g_buildid_mod_phys; s = g_buildid_mod_size; break;
    default: return false;
    }
    if (p == 0 || s == 0) return false;
    *out_phys = p;
    *out_size = s;
    return true;
}

static u64 g_rng_state = 0x9E3779B97F4A7C15ULL;

static u64 next_entropy_u64(void) {
    u32 a = 0, b = 0, c = 0, d = 0;
    cpuid(1, 0, &a, &b, &c, &d);
    u64 hw = 0;
    if (c & (1U << 30)) {
        u8 ok = 0;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(hw), "=qm"(ok));
        if (!ok) hw = 0;
    }
    u64 x = g_rng_state ^ hw ^ rdtsc() ^ (timer_now_ns() * 0xBF58476D1CE4E5B9ULL);
    x += 0x9E3779B97F4A7C15ULL;
    g_rng_state = x;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

typedef struct {
    CapObject header;
    u64 phys_base;
    usize size_bytes;
} MmioCapObj;

static void mmio_cap_destroy(CapObject *obj) {
    kfree(obj);
}

static MmioCapObj *mmio_cap_create(u64 phys, usize size) {
    if (!IS_ALIGNED(phys, PAGE_SIZE) || size == 0) return NULL;
    if (size > (16 * 1024 * 1024)) return NULL;
    size = ALIGN_UP(size, PAGE_SIZE);
    if ((phys & ~PTE_ADDR_MASK) != 0) return NULL;
    if (size > (PTE_ADDR_MASK + PAGE_SIZE) - phys) return NULL;
    if (pmm_overlaps_ram(phys, size) || !pci_is_valid_mmio_bar(phys, size)) return NULL;
    MmioCapObj *m = (MmioCapObj *)kzalloc(sizeof(MmioCapObj));
    if (!m) return NULL;
    cap_obj_init(&m->header, CAP_MMIO, mmio_cap_destroy);
    m->phys_base = phys;
    m->size_bytes = size;
    return m;
}

static inline void user_access_begin(void) {
    if (cpu_features()->has_smap) stac();
}

static inline void user_access_end(void) {
    if (cpu_features()->has_smap) clac();
}

static bool uaccess_copy(void *dst, const void *src, usize len) {
    if (len == 0) return true;
    Thread *cur = sched_current();
    volatile u64 *slot = cur ? &cur->uaccess_fault_rip : NULL;
    u32 err = 0;
    user_access_begin();
    if (slot) {
        void *d = dst;
        const void *s = src;
        usize n = len;
        __asm__ volatile(
            "leaq 2f(%%rip), %%rax\n\t"
            "movq %%rax, (%[slot])\n\t"
            "rep movsb\n\t"
            "xorl %[err], %[err]\n\t"
            "jmp 3f\n\t"
            "2:\n\t"
            "movl $1, %[err]\n\t"
            "3:\n\t"
            "movq $0, (%[slot])\n\t"
            : "+D"(d), "+S"(s), "+c"(n), [err]"=&r"(err)
            : [slot]"r"(slot)
            : "rax", "memory", "cc");
    } else {
        memcpy(dst, src, len);
    }
    user_access_end();
    return err == 0;
}

static bool copy_from_user(Process *p, void *dst, u64 user_va, usize len) {
    if (!vmm_validate_user_range(p->pml4_phys, user_va, len, false)) return false;
    return uaccess_copy(dst, (const void *)user_va, len);
}

static bool copy_to_user(Process *p, u64 user_va, const void *src, usize len) {
    if (!vmm_validate_user_range(p->pml4_phys, user_va, len, true)) return false;
    return uaccess_copy((void *)user_va, src, len);
}

static NORETURN void do_acpi_poweroff(void) {
    bootlog_watchdog_disable();
    sched_shutdown_reap_all("poweroff");
    (void)blk_sync_all_for_shutdown("poweroff");
    cli();
    apic_broadcast_halt();

    const AcpiInfo *ac = acpi_info();
    /* 1. ACPI 5.0+ Hardware-Reduced Sleep Control Register */
    if (ac->hw_reduced && ac->has_sleep_ctrl) {
        u8 slp_typ = (u8)((ac->has_s5 ? ac->s5_typa : 5) & 0x07U);
        u8 val = (u8)((slp_typ << 2) | (1U << 5)); /* SLP_TYP | SLP_EN */
        if (ac->sleep_ctrl_space == 1) {
            outb((u16)ac->sleep_ctrl_addr, val);
        } else if (ac->sleep_ctrl_mmio) {
            *(volatile u8 *)ac->sleep_ctrl_mmio = val;
        }
        timer_busy_wait_us(50000);
    }

    /* 2. Enable ACPI mode via SMI_CMD if not yet enabled (SCI_EN == 0) */
    (void)acpi_enable_sci();

    /* 3. Standard ACPI S5 poweroff via DSDT _S5_ SLP_TYPa / SLP_TYPb */
    if (ac->has_s5 && ac->pm1a_cnt_addr != 0) {
        u16 val_a = (u16)(((u16)ac->s5_typa << 10) | (1U << 13));
        if (ac->pm1a_cnt_mmio && ac->pm1a_mmio) {
            *(volatile u16 *)ac->pm1a_mmio = val_a;
        } else if (!ac->pm1a_cnt_mmio) {
            outw((u16)ac->pm1a_cnt_addr, val_a);
        }
        if (ac->pm1b_cnt_addr != 0) {
            u16 val_b = (u16)(((u16)ac->s5_typb << 10) | (1U << 13));
            if (ac->pm1b_cnt_mmio && ac->pm1b_mmio) {
                *(volatile u16 *)ac->pm1b_mmio = val_b;
            } else if (!ac->pm1b_cnt_mmio) {
                outw((u16)ac->pm1b_cnt_addr, val_b);
            }
        }
        timer_busy_wait_us(50000);
    }

    /* 4. Hypervisor / fallback ACPI S5 ports */
    outw(0x604, 0x2000);  /* QEMU q35/PIIX4 */
    outw(0xB004, 0x2000); /* Bochs / older QEMU */
    outw(0x4004, 0x3400); /* VirtualBox */
    if (ac->pm1a_cnt_addr != 0 && !ac->pm1a_cnt_mmio) {
        outw((u16)ac->pm1a_cnt_addr, 0x3C00);
        outw((u16)ac->pm1a_cnt_addr, 0x3400);
        outw((u16)ac->pm1a_cnt_addr, 0x2000);
    }

    kprintf("[PWR] System halted (safe to power off).\n");
    for (;;) {
        cli();
        hlt();
    }
}

static NORETURN void do_acpi_reboot_mode(u64 mode) {
    bootlog_watchdog_disable();
    if (mode == OLIVE_REBOOT_TEST_PANIC) {
        kpanic("test panic requested via savelog/testpanic");
    }
    sched_shutdown_reap_all("reboot");
    (void)blk_sync_all_for_shutdown("reboot");
    if (mode == OLIVE_REBOOT_TEST_CORRUPT) {
        bootlog_test_corrupt_and_reset();
    }
    if (mode == OLIVE_REBOOT_TEST_PARTIAL) {
        bootlog_test_partial_and_reset();
    }
    bootlog_warm_reset(OLIVE_BOOTLOG_FLAG_CLEAN_REBOOT);
}

static NORETURN void do_acpi_reboot(void) {
    do_acpi_reboot_mode(OLIVE_REBOOT_NORMAL);
}

static i64 syscall_dispatch_inner(SyscallFrame *f, Thread *cur, Process *proc) {
    u64 num = f->rax;
    u64 a0 = f->rdi, a1 = f->rsi, a2 = f->rdx, a3 = f->r10;

    switch (num) {
    case SYS_DEBUG_WRITE: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_CONSOLE, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        if (a2 > 1024) a2 = 1024;
        char kbuf[1024];
        if (!copy_from_user(proc, kbuf, a1, (usize)a2)) return OLIVE_ERR_FAULT;
        kputs_raw(kbuf, (usize)a2);
        return (i64)a2;
    }

    case SYS_YIELD:
        sched_yield();
        return OLIVE_OK;

    case SYS_SLEEP_MS:
        if (a0 > 60000) a0 = 60000;
        sched_sleep_ms(a0);
        return OLIVE_OK;

    case SYS_EXIT:
        if (process_decrement_live_thread(cur)) {
            proc->exit_code = (i64)a0;
            cap_table_destroy(&proc->caps);
            process_kill_descendants(proc->pid, -15);
        }
        thread_exit_current((i64)a0);

    case SYS_GET_TIME_NS:
        return (i64)timer_now_ns();

    case SYS_SYSINFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;

        OliveSysInfo info;
        memset(&info, 0, sizeof(info));
        const CpuFeatures *cf = cpu_features();
        strncpy(info.cpu_vendor, cf->vendor, sizeof(info.cpu_vendor) - 1);
        strncpy(info.cpu_brand, cf->brand, sizeof(info.cpu_brand) - 1);
        info.cpu_count = smp_online_count();
        info.bsp_apic_id = smp_bsp_apic_id();
        info.total_mem_bytes = pmm_total_bytes();
        info.free_mem_bytes = pmm_free_bytes();
        info.timer_freq_hz = timer_freq_hz();
        info.tsc_freq_hz = timer_tsc_freq_hz();
        info.fb_width = g_fb_snapshot.width;
        info.fb_height = g_fb_snapshot.height;
        info.fb_format = g_fb_snapshot.format;
        info.features = cpu_feature_flags() | (timer_has_hpet() ? OLIVE_FEAT_HPET : 0);

        if (!copy_to_user(proc, a1, &info, sizeof(info))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_CAP_DUP: {
        u32 out_h = 0;
        i64 rc = cap_table_dup(&proc->caps, (u32)a0, (u32)a1, &out_h);
        if (rc != OLIVE_OK) return rc;
        return (i64)out_h;
    }

    case SYS_CAP_CLOSE:
        return cap_table_close(&proc->caps, (u32)a0);

    case SYS_CAP_STAT: {
        CapSlot s;
        i64 rc = cap_table_lookup_any_ref(&proc->caps, (u32)a0, &s);
        if (rc != OLIVE_OK) return rc;
        u32 sz_bytes = 0;
        if (s.obj->type == CAP_VMO) {
            usize bytes = ((VmoObj *)s.obj)->num_pages * PAGE_SIZE;
            sz_bytes = bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (u32)bytes;
        } else if (s.obj->type == CAP_MMIO) {
            usize bytes = ((MmioCapObj *)s.obj)->size_bytes;
            sz_bytes = bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (u32)bytes;
        }
        OliveCapStat st = {
            .type = (u32)s.obj->type,
            .rights = s.rights,
            .refcount = s.obj->refcount,
            .size_bytes = sz_bytes,
        };
        cap_obj_unref(s.obj);
        if (!copy_to_user(proc, a1, &st, sizeof(st))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_CHAN_CREATE: {
        ChannelObj *a = NULL, *b = NULL;
        i64 rc = channel_create_pair(&a, &b);
        if (rc != OLIVE_OK) return rc;
        u32 rights = RIGHT_READ | RIGHT_WRITE | RIGHT_SEND | RIGHT_RECV | RIGHT_GRANT | RIGHT_DUPLICATE;
        u32 ha = cap_table_insert(&proc->caps, &a->header, rights);
        u32 hb = cap_table_insert(&proc->caps, &b->header, rights);
        if (!ha || !hb) {
            if (ha) cap_table_close(&proc->caps, ha); else cap_obj_unref(&a->header);
            if (hb) cap_table_close(&proc->caps, hb); else cap_obj_unref(&b->header);
            return OLIVE_ERR_FULL;
        }
        if (!copy_to_user(proc, a0, &ha, sizeof(ha)) || !copy_to_user(proc, a1, &hb, sizeof(hb))) {
            cap_table_close(&proc->caps, ha);
            cap_table_close(&proc->caps, hb);
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_CHAN_SEND: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_CHANNEL, RIGHT_SEND, &s);
        if (rc != OLIVE_OK) return rc;
        OliveMsg msg;
        if (!copy_from_user(proc, &msg, a1, sizeof(msg))) {
            cap_obj_unref(s.obj);
            return OLIVE_ERR_FAULT;
        }
        rc = channel_send((ChannelObj *)s.obj, proc, &msg);
        cap_obj_unref(s.obj);
        return rc;
    }

    case SYS_CHAN_RECV: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_CHANNEL, RIGHT_RECV, &s);
        if (rc != OLIVE_OK) return rc;
        OliveMsg msg;
        rc = channel_recv((ChannelObj *)s.obj, proc, &msg);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (cur->kill_pending || proc->killed) {
            for (u32 i = 0; i < msg.cap_count && i < OLIVE_MSG_MAX_CAPS; i++) {
                if (msg.caps[i]) cap_table_close(&proc->caps, msg.caps[i]);
            }
            return OLIVE_ERR_CLOSED;
        }
        if (!copy_to_user(proc, a1, &msg, sizeof(msg))) {
            for (u32 i = 0; i < msg.cap_count && i < OLIVE_MSG_MAX_CAPS; i++) {
                if (msg.caps[i]) cap_table_close(&proc->caps, msg.caps[i]);
            }
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_CHAN_TRY_RECV: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_CHANNEL, RIGHT_RECV, &s);
        if (rc != OLIVE_OK) return rc;
        OliveMsg msg;
        rc = channel_try_recv((ChannelObj *)s.obj, proc, &msg);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (!copy_to_user(proc, a1, &msg, sizeof(msg))) {
            for (u32 i = 0; i < msg.cap_count && i < OLIVE_MSG_MAX_CAPS; i++) {
                if (msg.caps[i]) cap_table_close(&proc->caps, msg.caps[i]);
            }
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_NOTIFY_CREATE: {
        NotifyObj *n = notify_create();
        if (!n) return OLIVE_ERR_NOMEM;
        u32 h = cap_table_insert(&proc->caps, &n->header,
                                 RIGHT_SIGNAL | RIGHT_WAIT | RIGHT_DUPLICATE | RIGHT_GRANT);
        if (!h) {
            cap_obj_unref(&n->header);
            return OLIVE_ERR_FULL;
        }
        return (i64)h;
    }

    case SYS_NOTIFY_SIGNAL: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_NOTIFICATION, RIGHT_SIGNAL, &s);
        if (rc != OLIVE_OK) return rc;
        notify_signal((NotifyObj *)s.obj, a1);
        cap_obj_unref(s.obj);
        return OLIVE_OK;
    }

    case SYS_NOTIFY_WAIT: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_NOTIFICATION, RIGHT_WAIT, &s);
        if (rc != OLIVE_OK) return rc;
        u64 bits = 0;
        rc = notify_wait((NotifyObj *)s.obj, &bits);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        if (!copy_to_user(proc, a1, &bits, sizeof(bits))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_EP_CREATE: {
        EndpointObj *ep = endpoint_create();
        if (!ep) return OLIVE_ERR_NOMEM;
        u32 h = cap_table_insert(&proc->caps, &ep->header,
                                 RIGHT_SEND | RIGHT_RECV | RIGHT_DUPLICATE | RIGHT_GRANT);
        if (!h) {
            cap_obj_unref(&ep->header);
            return OLIVE_ERR_FULL;
        }
        return (i64)h;
    }

    case SYS_EP_CALL: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_ENDPOINT, RIGHT_SEND, &s);
        if (rc != OLIVE_OK) return rc;
        OliveIpcMsg req, resp;
        if (!copy_from_user(proc, &req, a1, sizeof(req))) {
            cap_obj_unref(s.obj);
            return OLIVE_ERR_FAULT;
        }
        rc = endpoint_call((EndpointObj *)s.obj, &req, &resp);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        if (!copy_to_user(proc, a2, &resp, sizeof(resp))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_EP_RECV: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_ENDPOINT, RIGHT_RECV, &s);
        if (rc != OLIVE_OK) return rc;
        OliveIpcMsg req;
        rc = endpoint_recv((EndpointObj *)s.obj, &req);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        if (!copy_to_user(proc, a1, &req, sizeof(req))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_EP_REPLY: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_ENDPOINT, RIGHT_RECV, &s);
        if (rc != OLIVE_OK) return rc;
        OliveIpcMsg resp;
        if (!copy_from_user(proc, &resp, a1, sizeof(resp))) {
            cap_obj_unref(s.obj);
            return OLIVE_ERR_FAULT;
        }
        rc = endpoint_reply((EndpointObj *)s.obj, &resp);
        cap_obj_unref(s.obj);
        return rc;
    }

    case SYS_VMO_CREATE: {
        VmoObj *vmo = vmo_create((usize)a0);
        if (!vmo) return OLIVE_ERR_NOMEM;
        u32 h = cap_table_insert(&proc->caps, &vmo->header,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_MAP | RIGHT_DUPLICATE | RIGHT_GRANT);
        if (!h) {
            cap_obj_unref(&vmo->header);
            return OLIVE_ERR_FULL;
        }
        return (i64)h;
    }

    case SYS_VMO_MAP: {
        CapSlot s;
        u32 req_rights = RIGHT_MAP | RIGHT_READ;
        if (a2 == 0 || (a2 & ~(VMO_PROT_READ | VMO_PROT_WRITE | VMO_PROT_EXEC)) != 0) {
            return OLIVE_ERR_INVAL;
        }
        if (a2 & VMO_PROT_WRITE) req_rights |= RIGHT_WRITE;
        if (a2 & VMO_PROT_EXEC)  req_rights |= RIGHT_EXEC;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_VMO, req_rights, &s);
        if (rc != OLIVE_OK) return rc;
        u64 out_va = 0;
        VmoObj *vmo = (VmoObj *)s.obj;
        usize vmo_sz = vmo->num_pages * PAGE_SIZE;
        rc = vmo_map(vmo, proc, a1, a2, &out_va);
        cap_obj_unref(s.obj);
        if (rc != OLIVE_OK) return rc;
        if (!copy_to_user(proc, a3, &out_va, sizeof(out_va))) {
            (void)process_unmap_vma(proc, out_va, vmo_sz);
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_VMO_UNMAP:
        return process_unmap_vma(proc, a0, (usize)a1);

    case SYS_THREAD_CREATE: {
        if (a0 == 0 || a0 >= 0x0000800000000000ULL) return OLIVE_ERR_INVAL;
        if (a1 == 0 || a1 >= 0x0000800000000000ULL) return OLIVE_ERR_INVAL;
        u64 sp = ALIGN_DOWN(a1, 16ULL);
        if (sp < 0x2000ULL) return OLIVE_ERR_INVAL;
        sp -= 8ULL;
        u64 guard_ret = 0ULL;
        if (!copy_to_user(proc, sp, &guard_ret, sizeof(guard_ret))) return OLIVE_ERR_FAULT;
        Thread *t = thread_create_user("user-worker", proc, a0, sp, a2);
        if (!t) return OLIVE_ERR_NOMEM;
        u32 h = cap_table_insert(&proc->caps, &t->header, RIGHT_WAIT | RIGHT_READ | RIGHT_DUPLICATE);
        if (!h) {
            t->kill_pending = true;
            cap_obj_unref(&t->header);
            return OLIVE_ERR_FULL;
        }
        if (!copy_to_user(proc, a3, &h, sizeof(h))) {
            t->kill_pending = true;
            cap_table_close(&proc->caps, h);
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_THREAD_JOIN: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_THREAD, RIGHT_WAIT, &s);
        if (rc != OLIVE_OK) return rc;
        rc = thread_join((Thread *)s.obj);
        cap_obj_unref(s.obj);
        return rc;
    }

    case SYS_THREAD_ID:
        return (i64)cur->tid;

    case SYS_PROC_KILL: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_PROCESS, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        Process *target = (Process *)s.obj;
        if (target == proc) {
            process_kill(target, (i64)a1);
            cap_obj_unref(s.obj);
            thread_exit_current((i64)a1);
        }
        process_kill(target, (i64)a1);
        cap_obj_unref(s.obj);
        return OLIVE_OK;
    }

    case SYS_PROC_STATUS: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_PROCESS, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        Process *target = (Process *)s.obj;
        OliveProcStatus pst = {
            .pid = target->pid,
            .alive = sched_process_has_live_threads(target, NULL) ? 1U : 0U,
            .crashed = target->crashed ? 1U : 0U,
            .fault_vec = target->fault_vec,
            .exit_code = target->exit_code,
            .fault_rip = target->fault_rip,
            .fault_cr2 = target->fault_cr2,
        };
        cap_obj_unref(s.obj);
        if (!copy_to_user(proc, a1, &pst, sizeof(pst))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_PROC_CREATE: {
        char name[32];
        memset(name, 0, sizeof(name));
        for (usize i = 0; i < 31; i++) {
            char ch = 0;
            if (!copy_from_user(proc, &ch, a0 + i, 1)) return OLIVE_ERR_FAULT;
            name[i] = ch;
            if (ch == 0) break;
        }
        Process *child = process_create(name);
        if (!child) return OLIVE_ERR_NOMEM;
        child->parent_pid = proc->pid;
        u32 h = cap_table_insert(&proc->caps, &child->header,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_GRANT | RIGHT_DUPLICATE);
        if (!h) {
            cap_obj_unref(&child->header);
            return OLIVE_ERR_FULL;
        }
        if (!copy_to_user(proc, a1, &h, sizeof(h))) {
            cap_table_close(&proc->caps, h);
            return OLIVE_ERR_FAULT;
        }
        return (i64)child->pid;
    }

    case SYS_PROC_LOAD_ELF: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_PROCESS, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        if (a2 == 0 || a2 > (12 * 1024 * 1024)) {
            cap_obj_unref(s.obj);
            return OLIVE_ERR_INVAL;
        }
        u8 *tmp = (u8 *)kmalloc((usize)a2);
        if (!tmp) {
            cap_obj_unref(s.obj);
            return OLIVE_ERR_NOMEM;
        }
        if (!copy_from_user(proc, tmp, a1, (usize)a2)) {
            kfree(tmp);
            cap_obj_unref(s.obj);
            return OLIVE_ERR_FAULT;
        }
        u64 entry = 0;
        bool ok = elf_load_user((Process *)s.obj, tmp, (usize)a2, &entry);
        kfree(tmp);
        cap_obj_unref(s.obj);
        if (!ok) return OLIVE_ERR_INVAL;
        if (!copy_to_user(proc, a3, &entry, sizeof(entry))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_PROC_GRANT_CAP: {
        CapSlot ps, src;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_PROCESS, RIGHT_WRITE, &ps);
        if (rc != OLIVE_OK) return rc;
        rc = cap_table_lookup_any_ref(&proc->caps, (u32)a1, &src);
        if (rc != OLIVE_OK) {
            cap_obj_unref(ps.obj);
            return rc;
        }
        if (!(src.rights & RIGHT_GRANT)) {
            cap_obj_unref(src.obj);
            cap_obj_unref(ps.obj);
            return OLIVE_ERR_ACCESS;
        }
        u32 req_rights = (u32)a3;
        if ((req_rights & ~src.rights) != 0) {
            cap_obj_unref(src.obj);
            cap_obj_unref(ps.obj);
            return OLIVE_ERR_ACCESS;
        }
        bool inserted = cap_table_insert_at(&((Process *)ps.obj)->caps, (u32)a2, src.obj, req_rights);
        if (!inserted) {
            cap_obj_unref(src.obj);
            cap_obj_unref(ps.obj);
            return OLIVE_ERR_BUSY;
        }
        cap_obj_unref(ps.obj);
        return OLIVE_OK;
    }

    case SYS_PROC_START: {
        CapSlot ps;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_PROCESS, RIGHT_WRITE, &ps);
        if (rc != OLIVE_OK) return rc;
        Process *child = (Process *)ps.obj;
        if (a1 == 0 || a1 >= 0x0000800000000000ULL) {
            cap_obj_unref(ps.obj);
            return OLIVE_ERR_INVAL;
        }
        u64 stack_top = 0;
        if (!process_alloc_user_stack(child, 16, &stack_top)) {
            cap_obj_unref(ps.obj);
            return OLIVE_ERR_NOMEM;
        }
        Thread *t = thread_create_user(child->name, child, a1, stack_top, a2);
        cap_obj_unref(ps.obj);
        if (!t) return OLIVE_ERR_NOMEM;
        u32 th = cap_table_insert(&proc->caps, &t->header, RIGHT_WAIT | RIGHT_READ | RIGHT_DUPLICATE);
        if (!th) {
            t->kill_pending = true;
            cap_obj_unref(&t->header);
            return OLIVE_ERR_FULL;
        }
        if (!copy_to_user(proc, a3, &th, sizeof(th))) {
            t->kill_pending = true;
            cap_table_close(&proc->caps, th);
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_BOOT_MOD_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        u64 mod_phys = 0, mod_size = 0;
        if (!lookup_boot_module(a1, &mod_phys, &mod_size)) return OLIVE_ERR_NOTFOUND;
        if (!copy_to_user(proc, a2, &mod_size, sizeof(mod_size))) {
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_BOOT_MOD_READ: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        u64 mod_phys = 0, mod_size = 0;
        if (!lookup_boot_module(a1, &mod_phys, &mod_size)) return OLIVE_ERR_NOTFOUND;
        if (a3 < mod_size) return OLIVE_ERR_NOMEM;
        if (!copy_to_user(proc, a2, phys_to_virt(mod_phys), (usize)mod_size)) {
            return OLIVE_ERR_FAULT;
        }
        return (i64)mod_size;
    }

    case SYS_CONSOLE_READ: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_CONSOLE, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        if (a2 == 0) return 0;
        if (a2 > 256) a2 = 256;
        if (!vmm_validate_user_range(proc->pml4_phys, a1, (usize)a2, true)) {
            return OLIVE_ERR_FAULT;
        }
        char tmp[256];
        tmp[0] = kbd_read_blocking();
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        usize n = 1;
        while (n < (usize)a2 && kbd_try_pop(&tmp[n])) n++;
        if (!copy_to_user(proc, a1, tmp, n)) return OLIVE_ERR_FAULT;
        return (i64)n;
    }

    case SYS_CONSOLE_CLEAR: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_CONSOLE, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        fb_clear();
        return OLIVE_OK;
    }

    case SYS_DIAG_TEXT: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        if (a3 == 0) return 0;
        if (a3 > 8192) a3 = 8192;
        if (!vmm_validate_user_range(proc->pml4_phys, a2, (usize)a3, true)) {
            return OLIVE_ERR_FAULT;
        }
        char *tmp = (char *)kzalloc((usize)a3);
        if (!tmp) return OLIVE_ERR_NOMEM;
        usize n = 0;
        switch (a1) {
        case OLIVE_DIAG_KLOG:  n = klog_copy(tmp, (usize)a3 - 1); break;
        case OLIVE_DIAG_PCI:   n = pci_snapshot_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_USB:   n = xhci_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_PROCS: n = sched_snapshot(tmp, (usize)a3); break;
        case OLIVE_DIAG_CPUS:  n = smp_cpus_snapshot_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_CAPS:  n = cap_table_snapshot_text(&proc->caps, tmp, (usize)a3); break;
        case OLIVE_DIAG_INPUT: n = input_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_NET:       n = net_hw_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_WIFI_SCAN: n = rtw89_wifi_scan_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_GPU:       n = intel_xe_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_AUDIO:     n = intel_hda_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_STORAGE:   n = blk_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_ACPI:      n = acpi_status_text(tmp, (usize)a3); break;
        case OLIVE_DIAG_BOOTLOG:   n = bootlog_status_text(tmp, (usize)a3); break;
        default:
            kfree(tmp);
            return OLIVE_ERR_INVAL;
        }
        bool ok = copy_to_user(proc, a2, tmp, n);
        kfree(tmp);
        if (!ok) return OLIVE_ERR_FAULT;
        return (i64)n;
    }

    case SYS_IRQ_BIND: {
        CapSlot sys_s, ntf_s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &sys_s);
        if (rc != OLIVE_OK) return rc;
        rc = cap_table_lookup_ref(&proc->caps, (u32)a3, CAP_NOTIFICATION, RIGHT_SIGNAL, &ntf_s);
        if (rc != OLIVE_OK) return rc;
        u64 sig_bit = f->r8;
        IrqCapObj *ic = irq_cap_create((u32)a1, (u8)a2, (NotifyObj *)ntf_s.obj, sig_bit);
        cap_obj_unref(ntf_s.obj);
        if (!ic) return OLIVE_ERR_INVAL;
        u32 h = cap_table_insert(&proc->caps, &ic->header, RIGHT_WAIT | RIGHT_WRITE | RIGHT_DUPLICATE);
        if (!h) {
            cap_obj_unref(&ic->header);
            return OLIVE_ERR_FULL;
        }
        return (i64)h;
    }

    case SYS_IRQ_ACK: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_IRQ, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        irq_cap_ack((IrqCapObj *)s.obj);
        cap_obj_unref(s.obj);
        return OLIVE_OK;
    }

    case SYS_MMIO_CREATE: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE | RIGHT_MMIO, &s);
        if (rc != OLIVE_OK) return rc;
        MmioCapObj *m = mmio_cap_create(a1, (usize)a2);
        if (!m) return OLIVE_ERR_INVAL;
        u32 h = cap_table_insert(&proc->caps, &m->header,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_MAP | RIGHT_DUPLICATE | RIGHT_GRANT);
        if (!h) {
            cap_obj_unref(&m->header);
            return OLIVE_ERR_FULL;
        }
        return (i64)h;
    }

    case SYS_MMIO_MAP: {
        CapSlot s;
        i64 rc = cap_table_lookup_ref(&proc->caps, (u32)a0, CAP_MMIO, RIGHT_MAP | RIGHT_READ | RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        MmioCapObj *m = (MmioCapObj *)s.obj;
        u64 flags = spin_lock_irqsave(&proc->lock);
        u64 va = a1 ? ALIGN_DOWN(a1, PAGE_SIZE) : proc->next_mmap_va;
        if (va < 0x1000 || va >= 0x00007FFF00000000ULL || m->size_bytes > 0x00007FFF00000000ULL - va) {
            spin_unlock_irqrestore(&proc->lock, flags);
            cap_obj_unref(s.obj);
            return OLIVE_ERR_INVAL;
        }
        if (process_vma_overlaps_locked(proc, va, m->size_bytes)) {
            spin_unlock_irqrestore(&proc->lock, flags);
            cap_obj_unref(s.obj);
            return OLIVE_ERR_BUSY;
        }
        i64 vma_rc = process_vma_add_locked(proc, va, m->size_bytes, &m->header,
                                            VMO_PROT_READ | VMO_PROT_WRITE);
        if (vma_rc != OLIVE_OK) {
            spin_unlock_irqrestore(&proc->lock, flags);
            cap_obj_unref(s.obj);
            return vma_rc;
        }
        u64 pte_flags = PTE_USER | PTE_RW | PTE_PCD | PTE_PWT | PTE_NX;
        for (usize off = 0; off < m->size_bytes; off += PAGE_SIZE) {
            if (!vmm_map_page(proc->pml4_phys, va + off, m->phys_base + off, pte_flags)) {
                for (usize j = 0; j < off; j += PAGE_SIZE) vmm_unmap_page(proc->pml4_phys, va + j);
                for (u32 k = 0; k < PROC_MAX_VMAS; k++) {
                    if (proc->vmas[k].used && proc->vmas[k].va == va && proc->vmas[k].size == m->size_bytes) {
                        proc->vmas[k].used = false;
                        proc->vmas[k].va = 0;
                        proc->vmas[k].size = 0;
                        proc->vmas[k].obj = NULL;
                        proc->vmas[k].prot = 0;
                        break;
                    }
                }
                spin_unlock_irqrestore(&proc->lock, flags);
                cap_obj_unref(&m->header);
                cap_obj_unref(s.obj);
                return OLIVE_ERR_NOMEM;
            }
        }
        if (!a1) proc->next_mmap_va += m->size_bytes + PAGE_SIZE;
        spin_unlock_irqrestore(&proc->lock, flags);
        usize map_sz = m->size_bytes;
        cap_obj_unref(s.obj);
        if (!copy_to_user(proc, a2, &va, sizeof(va))) {
            (void)process_unmap_vma(proc, va, map_sz);
            return OLIVE_ERR_FAULT;
        }
        return OLIVE_OK;
    }

    case SYS_FB_MAP: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE | RIGHT_MAP, &s);
        if (rc != OLIVE_OK) return rc;
        if (g_fb_snapshot.phys_base == 0 || g_fb_snapshot.size_bytes == 0 ||
            g_fb_snapshot.width < 320 || g_fb_snapshot.height < 200) {
            return OLIVE_ERR_NOTFOUND;
        }
        u64 fb_off = g_fb_snapshot.phys_base & (PAGE_SIZE - 1);
        u64 fb_pstart = ALIGN_DOWN(g_fb_snapshot.phys_base, PAGE_SIZE);
        usize map_size = ALIGN_UP(fb_off + g_fb_snapshot.size_bytes, PAGE_SIZE);
        u64 flags = spin_lock_irqsave(&proc->lock);
        u64 va = proc->next_mmap_va;
        while (va < 0x00007FFF00000000ULL && map_size <= 0x00007FFF00000000ULL - va &&
               process_vma_overlaps_locked(proc, va, map_size)) {
            va += map_size + PAGE_SIZE;
        }
        if (va >= 0x00007FFF00000000ULL || map_size > 0x00007FFF00000000ULL - va) {
            spin_unlock_irqrestore(&proc->lock, flags);
            return OLIVE_ERR_NOMEM;
        }
        proc->next_mmap_va = va + map_size + PAGE_SIZE;
        u64 pte_flags = PTE_USER | PTE_RW | PTE_PAT4K | PTE_NX;
        for (usize off = 0; off < map_size; off += PAGE_SIZE) {
            if (!vmm_map_page(proc->pml4_phys, va + off, fb_pstart + off, pte_flags)) {
                for (usize j = 0; j < off; j += PAGE_SIZE) vmm_unmap_page(proc->pml4_phys, va + j);
                spin_unlock_irqrestore(&proc->lock, flags);
                return OLIVE_ERR_NOMEM;
            }
        }
        spin_unlock_irqrestore(&proc->lock, flags);
        OliveFbMapInfo info = {
            .virt_base = va + fb_off,
            .width = g_fb_snapshot.width,
            .height = g_fb_snapshot.height,
            .pixels_per_scanline = g_fb_snapshot.pixels_per_scanline,
            .format = g_fb_snapshot.format,
            .reserved = 0,
        };
        if (!copy_to_user(proc, a1, &info, sizeof(info))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_FB_SET_GUI: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        fb_set_gui_active(a1 != 0);
        return OLIVE_OK;
    }

    case SYS_INPUT_POLL: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_CONSOLE, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        u32 max_ev = (u32)a2;
        if (max_ev == 0) return 0;
        if (max_ev > 64) max_ev = 64;
        OliveInputEvent evs[64];
        u32 n = input_poll(evs, max_ev, a3);
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        if (n > 0 && !copy_to_user(proc, a1, evs, (usize)n * sizeof(OliveInputEvent))) {
            return OLIVE_ERR_FAULT;
        }
        return (i64)n;
    }

    case SYS_NET_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        OliveNetInfo ni;
        net_hw_info(&ni);
        if (!copy_to_user(proc, a1, &ni, sizeof(ni))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_NET_TX: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_SEND, &s);
        if (rc != OLIVE_OK) return rc;
        if (a2 < 14 || a2 > OLIVE_NET_MAX_FRAME) return OLIVE_ERR_INVAL;
        u8 kframe[OLIVE_NET_MAX_FRAME];
        if (!copy_from_user(proc, kframe, a1, (usize)a2)) return OLIVE_ERR_FAULT;
        i64 sent = net_hw_tx(kframe, (usize)a2);
        return sent >= 0 ? sent : OLIVE_ERR_BUSY;
    }

    case SYS_NET_RX: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_RECV, &s);
        if (rc != OLIVE_OK) return rc;
        if (a2 == 0) return 0;
        if (a2 > OLIVE_NET_MAX_FRAME) a2 = OLIVE_NET_MAX_FRAME;
        u8 kframe[OLIVE_NET_MAX_FRAME];
        i64 got = net_hw_rx(kframe, (usize)a2, a3);
        if (cur->kill_pending || proc->killed) return OLIVE_ERR_CLOSED;
        if (got > 0 && !copy_to_user(proc, a1, kframe, (usize)got)) return OLIVE_ERR_FAULT;
        return got;
    }

    case SYS_ENTROPY: {
        usize len = (usize)a1;
        if (len == 0) return 0;
        if (len > 512) len = 512;
        u8 tmp[512];
        for (usize i = 0; i < len; ) {
            u64 v = next_entropy_u64();
            for (int b = 0; b < 8 && i < len; b++, i++) {
                tmp[i] = (u8)((v >> (b * 8)) & 0xFFU);
            }
        }
        if (!copy_to_user(proc, a0, tmp, len)) return OLIVE_ERR_FAULT;
        return (i64)len;
    }

    case SYS_WIFI_CTL: {
        OliveWifiCtl ctl;
        if (!copy_from_user(proc, &ctl, a1, sizeof(ctl))) return OLIVE_ERR_FAULT;
        u32 req_rights = (ctl.op == OLIVE_WIFI_OP_STATUS) ? RIGHT_READ : RIGHT_WRITE;
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, req_rights, &s);
        if (rc != OLIVE_OK) return rc;
        ctl.ssid[sizeof(ctl.ssid) - 1] = 0;
        ctl.pass[sizeof(ctl.pass) - 1] = 0;
        memset(ctl.status, 0, sizeof(ctl.status));
        i64 ret = OLIVE_OK;
        if (ctl.op == OLIVE_WIFI_OP_STATUS) {
            rtw89_wifi_fill_status(&ctl);
            ret = OLIVE_OK;
        } else if (ctl.op == OLIVE_WIFI_OP_CONNECT) {
            bool ok = rtw89_wifi_connect(ctl.ssid, ctl.pass, ctl.status, sizeof(ctl.status));
            ret = ok ? OLIVE_OK : OLIVE_ERR_AGAIN;
        } else if (ctl.op == OLIVE_WIFI_OP_DISCONNECT) {
            rtw89_wifi_disconnect();
            strncpy(ctl.status, "Disconnected", sizeof(ctl.status) - 1);
            ret = OLIVE_OK;
        } else {
            return OLIVE_ERR_INVAL;
        }
        /* Clear password before copying back to user */
        memset(ctl.pass, 0, sizeof(ctl.pass));
        if (!copy_to_user(proc, a1, &ctl, sizeof(ctl))) return OLIVE_ERR_FAULT;
        return ret;
    }

    case SYS_GPU_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        OliveGpuInfo gi;
        intel_xe_get_info(&gi);
        if (!copy_to_user(proc, a1, &gi, sizeof(gi))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_GPU_CTL: {
        CapSlot s;
        u32 req_rights = RIGHT_WRITE;
        switch ((u32)a1) {
        case OLIVE_GPU_OP_WAIT_VBLANK:
        case OLIVE_GPU_OP_BLIT_BENCH:
        case OLIVE_GPU_OP_RCS_BENCH:
            req_rights = RIGHT_READ;
            break;
        case OLIVE_GPU_OP_MAP_FLIP_BUF:
            req_rights = RIGHT_WRITE | RIGHT_MAP;
            break;
        case OLIVE_GPU_OP_FLIP:
        case OLIVE_GPU_OP_CURSOR_IMG:
        case OLIVE_GPU_OP_CURSOR_POS:
        case OLIVE_GPU_OP_CURSOR_ENABLE:
        case OLIVE_GPU_OP_SET_BRIGHTNESS:
        case OLIVE_GPU_OP_BLIT_FILL:
        case OLIVE_GPU_OP_BLIT_COPY:
        case OLIVE_GPU_OP_SURF_REG:
        case OLIVE_GPU_OP_SURF_UNREG:
        case OLIVE_GPU_OP_BLIT_BATCH:
        case OLIVE_GPU_OP_PLANE_SET:
        case OLIVE_GPU_OP_SET_COLOR:
            req_rights = RIGHT_WRITE;
            break;
        default:
            req_rights = RIGHT_READ;
            break;
        }
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, req_rights, &s);
        if (rc != OLIVE_OK) return rc;
        switch ((u32)a1) {
        case OLIVE_GPU_OP_WAIT_VBLANK:
            return intel_xe_wait_vblank();

        case OLIVE_GPU_OP_MAP_FLIP_BUF: {
            const u64 *pages = NULL;
            usize page_count = 0;
            if (!intel_xe_flip_buf_pages(&pages, &page_count)) return OLIVE_ERR_NOTFOUND;
            usize map_size = page_count * PAGE_SIZE;
            u64 flags = spin_lock_irqsave(&proc->lock);
            u64 va = proc->next_mmap_va;
            while (va < 0x00007FFF00000000ULL && map_size <= 0x00007FFF00000000ULL - va &&
                   process_vma_overlaps_locked(proc, va, map_size)) {
                va += map_size + PAGE_SIZE;
            }
            if (va >= 0x00007FFF00000000ULL || map_size > 0x00007FFF00000000ULL - va) {
                spin_unlock_irqrestore(&proc->lock, flags);
                return OLIVE_ERR_NOMEM;
            }
            proc->next_mmap_va = va + map_size + PAGE_SIZE;
            u64 pte_flags = PTE_USER | PTE_RW | PTE_PAT4K | PTE_NX; /* NOT PTE_OWNED */
            for (usize i = 0; i < page_count; i++) {
                if (!vmm_map_page(proc->pml4_phys, va + i * PAGE_SIZE, pages[i], pte_flags)) {
                    for (usize j = 0; j < i; j++) vmm_unmap_page(proc->pml4_phys, va + j * PAGE_SIZE);
                    spin_unlock_irqrestore(&proc->lock, flags);
                    return OLIVE_ERR_NOMEM;
                }
            }
            spin_unlock_irqrestore(&proc->lock, flags);
            if (!copy_to_user(proc, a2, &va, sizeof(va))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }

        case OLIVE_GPU_OP_FLIP:
            return intel_xe_page_flip((u32)a2);

        case OLIVE_GPU_OP_CURSOR_IMG: {
            usize bytes = OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ * sizeof(u32);
            u32 *tmp = (u32 *)kmalloc(bytes);
            if (!tmp) return OLIVE_ERR_NOMEM;
            if (!copy_from_user(proc, tmp, a2, bytes)) {
                kfree(tmp);
                return OLIVE_ERR_FAULT;
            }
            i64 r = intel_xe_cursor_set_image(tmp);
            kfree(tmp);
            return r;
        }

        case OLIVE_GPU_OP_CURSOR_POS: {
            i32 cx = (i32)(u32)(a2 & 0xFFFFFFFFULL);
            i32 cy = (i32)(u32)(a2 >> 32);
            return intel_xe_cursor_move(cx, cy);
        }

        case OLIVE_GPU_OP_CURSOR_ENABLE:
            return intel_xe_cursor_enable(a2 != 0);

        case OLIVE_GPU_OP_SET_BRIGHTNESS:
            return intel_xe_set_brightness((u32)a2);

        case OLIVE_GPU_OP_BLIT_FILL: {
            OliveGpuBlitReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return xe_bcs_fill(&req);
        }

        case OLIVE_GPU_OP_BLIT_COPY: {
            OliveGpuBlitReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return xe_bcs_copy(&req);
        }

        case OLIVE_GPU_OP_BLIT_BENCH: {
            OliveGpuBenchResult res;
            i64 r = xe_bcs_bench(&res);
            if (r != OLIVE_OK) return r;
            if (!copy_to_user(proc, a2, &res, sizeof(res))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }

        case OLIVE_GPU_OP_SURF_REG: {
            OliveGpuSurfReg req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            CapSlot vs;
            i64 vrc = cap_table_lookup_ref(&proc->caps, req.vmo_cap, CAP_VMO,
                                           RIGHT_READ | RIGHT_WRITE, &vs);
            if (vrc != OLIVE_OK) return vrc;
            u32 surf_id = 0;
            i64 r = xe_bcs_surf_reg(proc->pid, (VmoObj *)vs.obj, &req, &surf_id);
            cap_obj_unref(vs.obj);
            if (r != OLIVE_OK) return r;
            req.out_surf_id = surf_id;
            if (!copy_to_user(proc, a2, &req, sizeof(req))) {
                (void)xe_bcs_surf_unreg(proc->pid, surf_id);
                return OLIVE_ERR_FAULT;
            }
            return OLIVE_OK;
        }

        case OLIVE_GPU_OP_SURF_UNREG:
            return xe_bcs_surf_unreg(proc->pid, (u32)a2);

        case OLIVE_GPU_OP_BLIT_BATCH: {
            OliveGpuBlitBatch *batch = (OliveGpuBlitBatch *)kmalloc(sizeof(OliveGpuBlitBatch));
            if (!batch) return OLIVE_ERR_NOMEM;
            if (!copy_from_user(proc, batch, a2, sizeof(*batch))) {
                kfree(batch);
                return OLIVE_ERR_FAULT;
            }
            i64 r = xe_bcs_batch(proc->pid, batch);
            kfree(batch);
            return r;
        }

        case OLIVE_GPU_OP_PLANE_SET: {
            OliveGpuPlaneReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return intel_xe_plane_set(proc->pid, &req);
        }

        case OLIVE_GPU_OP_SET_COLOR: {
            OliveGpuColorCfg cfg;
            if (!copy_from_user(proc, &cfg, a2, sizeof(cfg))) return OLIVE_ERR_FAULT;
            return intel_xe_set_color(&cfg);
        }

        case OLIVE_GPU_OP_RCS_BENCH: {
            OliveGpuRcsBench res;
            i64 r = xe_rcs_bench(&res);
            if (r != OLIVE_OK) return r;
            if (!copy_to_user(proc, a2, &res, sizeof(res))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }

        default:
            return OLIVE_ERR_INVAL;
        }
    }

    case SYS_AUDIO_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        OliveAudioInfo ai;
        intel_hda_get_info(&ai);
        if (!copy_to_user(proc, a1, &ai, sizeof(ai))) return OLIVE_ERR_FAULT;
        return OLIVE_OK;
    }

    case SYS_AUDIO_CTL: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        u32 op = (u32)a1;
        if (op == OLIVE_AUDIO_OP_WRITE_PCM) {
            usize len = (usize)a3;
            if (len == 0) return 0;
            if (len > 8192U) len = 8192U;
            u8 *tmp = (u8 *)kmalloc(len);
            if (!tmp) return OLIVE_ERR_NOMEM;
            if (!copy_from_user(proc, tmp, a2, len)) {
                kfree(tmp);
                return OLIVE_ERR_FAULT;
            }
            i64 r = intel_hda_ctl(op, 0, 0, tmp, len);
            kfree(tmp);
            return r;
        }
        return intel_hda_ctl(op, a2, a3, NULL, 0);
    }

    case SYS_STORAGE_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        OliveStorageInfo *si = (OliveStorageInfo *)kzalloc(sizeof(OliveStorageInfo));
        if (!si) return OLIVE_ERR_NOMEM;
        blk_get_info(si);
        bool ok = copy_to_user(proc, a1, si, sizeof(*si));
        kfree(si);
        return ok ? OLIVE_OK : OLIVE_ERR_FAULT;
    }

    case SYS_STORAGE_CTL: {
        u32 op = (u32)a1;
        bool is_mut = (op >= OLIVE_STOR_OP_WRITE);
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO,
                                  is_mut ? RIGHT_WRITE : RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;

        if (op == OLIVE_STOR_OP_LIST) {
            OliveStorListReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            u32 max_e = req.max_entries;
            if (max_e == 0) return 0;
            if (max_e > 64U) max_e = 64U;
            OliveDirEntry *ents = (OliveDirEntry *)kzalloc((usize)max_e * sizeof(OliveDirEntry));
            if (!ents) return OLIVE_ERR_NOMEM;
            i64 cnt = blk_list_dir(req.vol_id, req.path, ents, max_e);
            if (cnt > 0 && !copy_to_user(proc, req.entries_ptr, ents, (usize)cnt * sizeof(OliveDirEntry))) {
                kfree(ents);
                return OLIVE_ERR_FAULT;
            }
            kfree(ents);
            return cnt;
        }
        if (op == OLIVE_STOR_OP_READ) {
            OliveStorReadReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            u32 max_l = req.max_len;
            if (max_l == 0) return 0;
            if (max_l > 262144U) max_l = 262144U;
            u8 *buf = (u8 *)kzalloc(max_l);
            if (!buf) return OLIVE_ERR_NOMEM;
            i64 got = blk_read_file(req.vol_id, req.path, req.offset, buf, max_l);
            if (got > 0 && !copy_to_user(proc, req.buf_ptr, buf, (usize)got)) {
                kfree(buf);
                return OLIVE_ERR_FAULT;
            }
            kfree(buf);
            return got;
        }
        if (op == OLIVE_STOR_OP_DISK_LAYOUT) {
            OliveStorLayoutReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            OliveDiskLayout *lay = (OliveDiskLayout *)kzalloc(sizeof(OliveDiskLayout));
            if (!lay) return OLIVE_ERR_NOMEM;
            i64 lrc = blk_disk_layout(req.dev_id, lay);
            if (lrc == OLIVE_OK && !copy_to_user(proc, req.layout_ptr, lay, sizeof(*lay))) {
                kfree(lay);
                return OLIVE_ERR_FAULT;
            }
            kfree(lay);
            return lrc;
        }
        if (op == OLIVE_STOR_OP_STAT) {
            OliveStorStatReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            OliveDirEntry ent;
            i64 src = blk_stat_path(req.vol_id, req.path, &ent);
            if (src == OLIVE_OK && !copy_to_user(proc, req.entry_ptr, &ent, sizeof(ent))) {
                return OLIVE_ERR_FAULT;
            }
            return src;
        }
        if (op == OLIVE_STOR_OP_WRITE) {
            OliveStorWriteReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            if (req.len > 262144U) return OLIVE_ERR_INVAL;
            u8 *buf = NULL;
            if (req.len > 0) {
                buf = (u8 *)kmalloc(req.len);
                if (!buf) return OLIVE_ERR_NOMEM;
                if (!copy_from_user(proc, buf, req.buf_ptr, req.len)) {
                    kfree(buf);
                    return OLIVE_ERR_FAULT;
                }
            }
            i64 wrc = blk_write_file(req.vol_id, req.path, req.offset, buf, req.len, req.flags);
            if (buf) kfree(buf);
            return wrc;
        }
        if (op == OLIVE_STOR_OP_MKDIR) {
            OliveStorPathReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            return blk_mkdir(req.vol_id, req.path);
        }
        if (op == OLIVE_STOR_OP_UNLINK) {
            OliveStorPathReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.path[sizeof(req.path) - 1] = 0;
            return blk_unlink(req.vol_id, req.path);
        }
        if (op == OLIVE_STOR_OP_RENAME) {
            OliveStorRenameReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.old_path[sizeof(req.old_path) - 1] = 0;
            req.new_path[sizeof(req.new_path) - 1] = 0;
            return blk_rename(req.vol_id, req.old_path, req.new_path);
        }
        if (op == OLIVE_STOR_OP_SYNC) {
            OliveStorSyncReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return blk_sync(req.vol_id, req.dev_id);
        }
        if (op == OLIVE_STOR_OP_PART_CREATE) {
            OlivePartCreateReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.name[sizeof(req.name) - 1] = 0;
            req.label[sizeof(req.label) - 1] = 0;
            return blk_part_create(&req);
        }
        if (op == OLIVE_STOR_OP_PART_DELETE) {
            OlivePartTargetReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return blk_part_delete(req.dev_id, req.part_idx);
        }
        if (op == OLIVE_STOR_OP_PART_FORMAT) {
            OlivePartFormatReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.label[sizeof(req.label) - 1] = 0;
            return blk_part_format(&req);
        }
        if (op == OLIVE_STOR_OP_INIT_GPT) {
            OliveInitGptReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            req.data_label[sizeof(req.data_label) - 1] = 0;
            return blk_init_blank_gpt(&req);
        }
        if (op == OLIVE_STOR_OP_RESCAN) {
            OlivePartTargetReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return blk_rescan_device(req.dev_id);
        }
        return OLIVE_ERR_INVAL;
    }

    case SYS_ACPI_INFO: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_READ, &s);
        if (rc != OLIVE_OK) return rc;
        OliveAcpiInfo *ai = (OliveAcpiInfo *)kzalloc(sizeof(OliveAcpiInfo));
        if (!ai) return OLIVE_ERR_NOMEM;
        acpi_get_user_info(ai);
        bool ok = copy_to_user(proc, a1, ai, sizeof(*ai));
        kfree(ai);
        return ok ? OLIVE_OK : OLIVE_ERR_FAULT;
    }

    case SYS_ACPI_CTL: {
        CapSlot s;
        u32 op = (u32)a1;
        u32 req_rights = RIGHT_READ;
        if (op == OLIVE_ACPI_OP_EC_INDEX_REG ||
            op == OLIVE_ACPI_OP_EC_MEM_MAP ||
            op == OLIVE_ACPI_OP_EC_LOCK) {
            req_rights = RIGHT_EC_CONFIG;
        } else if (op == OLIVE_ACPI_OP_CLEAR_PM1_STS ||
                   op == OLIVE_ACPI_OP_POWER_ACTION ||
                   op == OLIVE_ACPI_OP_PM_SUSPEND ||
                   op == OLIVE_ACPI_OP_LID_SET_MAP ||
                   op == OLIVE_ACPI_OP_LID_SET_CFG ||
                   op == OLIVE_ACPI_OP_DISPLAY_BLANK) {
            req_rights = RIGHT_WRITE;
        } else {
            req_rights = RIGHT_READ;
        }
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, req_rights, &s);
        if (rc != OLIVE_OK) return rc;
        switch (op) {
        case OLIVE_ACPI_OP_READ_TABLE: {
            OliveAcpiReadReq req;
            if (!copy_from_user(proc, &req, a3, sizeof(req))) return OLIVE_ERR_FAULT;
            if (req.max_len == 0) return 0;
            u32 want = req.max_len;
            if (want > OLIVE_ACPI_MAX_TABLE_READ) want = OLIVE_ACPI_MAX_TABLE_READ;
            u32 chunk_cap = want < 4096U ? want : 4096U;
            u8 *tmp = (u8 *)kmalloc(chunk_cap);
            if (!tmp) return OLIVE_ERR_NOMEM;
            u32 total = 0;
            while (total < want) {
                u32 ask = want - total;
                if (ask > chunk_cap) ask = chunk_cap;
                i64 got = acpi_read_table_bytes((u32)a2, req.offset + total, tmp, ask);
                if (got < 0) {
                    kfree(tmp);
                    return got;
                }
                if (got == 0) break;
                if (!copy_to_user(proc, req.buf_ptr + total, tmp, (usize)got)) {
                    kfree(tmp);
                    return OLIVE_ERR_FAULT;
                }
                total += (u32)got;
                if ((u32)got < ask) break;
            }
            kfree(tmp);
            return (i64)total;
        }
        case OLIVE_ACPI_OP_TELEMETRY: {
            OliveAcpiTelemetry tel;
            acpi_get_telemetry(&tel);
            if (!copy_to_user(proc, a2, &tel, sizeof(tel))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        case OLIVE_ACPI_OP_CLEAR_PM1_STS:
            return acpi_clear_pm1_sts((u16)a2);
        case OLIVE_ACPI_OP_EC_READ: {
            u8 val = 0;
            i64 r = acpi_ec_read_byte((u8)(a2 & 0xFFU), &val);
            if (r != OLIVE_OK) return r;
            if (!copy_to_user(proc, a3, &val, sizeof(val))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        case OLIVE_ACPI_OP_EC_MEM_READ: {
            u8 val = 0;
            i64 r = acpi_ec_mem_read_byte((u32)a2, &val);
            if (r != OLIVE_OK) return r;
            if (!copy_to_user(proc, a3, &val, sizeof(val))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        case OLIVE_ACPI_OP_EC_INDEX_READ: {
            OliveAcpiEcIndexReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            u32 val = 0;
            i64 r = acpi_ec_index_read(&req, &val);
            if (r != OLIVE_OK) return r;
            if (!copy_to_user(proc, a3, &val, sizeof(val))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        case OLIVE_ACPI_OP_EC_INDEX_REG: {
            OliveAcpiEcIndexRegReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return acpi_ec_index_reg(&req);
        }
        case OLIVE_ACPI_OP_EC_MEM_MAP: {
            OliveAcpiEcMapReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            return acpi_ec_mem_map(req.phys_addr, req.length);
        }
        case OLIVE_ACPI_OP_EC_LOCK:
            return acpi_ec_lock();
        case OLIVE_ACPI_OP_POWER_ACTION:
            if (a2 == OLIVE_ACPI_ACT_POWEROFF) do_acpi_poweroff();
            if (a2 == OLIVE_ACPI_ACT_REBOOT) do_acpi_reboot();
            if (a2 == OLIVE_ACPI_ACT_ENABLE_SCI) return acpi_enable_sci();
            return OLIVE_ERR_INVAL;
        case OLIVE_ACPI_OP_PM_INFO: {
            OlivePmInfo info;
            pm_get_info(&info);
            return copy_to_user(proc, a2, &info, sizeof(info)) ? OLIVE_OK : OLIVE_ERR_FAULT;
        }
        case OLIVE_ACPI_OP_PM_SUSPEND: {
            OlivePmSuspendReq req;
            if (!copy_from_user(proc, &req, a2, sizeof(req))) return OLIVE_ERR_FAULT;
            OlivePmResult res;
            i64 prc = pm_suspend(&req, &res);
            if (prc != OLIVE_OK) return prc;
            if (a3 != 0 && !copy_to_user(proc, a3, &res, sizeof(res))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        case OLIVE_ACPI_OP_LID_SET_MAP: {
            OliveAcpiLidMap map;
            if (!copy_from_user(proc, &map, a2, sizeof(map))) return OLIVE_ERR_FAULT;
            return pm_set_lid_map(&map);
        }
        case OLIVE_ACPI_OP_LID_SET_CFG:
            return pm_set_lid_cfg((u32)a2, (u32)a3);
        case OLIVE_ACPI_OP_DISPLAY_BLANK:
            pm_set_display_blank(a2 != 0);
            return OLIVE_OK;
        default:
            return OLIVE_ERR_INVAL;
        }
    }

    case SYS_POWEROFF: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        do_acpi_poweroff();
    }

    case SYS_REBOOT: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        if (a1 > OLIVE_REBOOT_TEST_PARTIAL) return OLIVE_ERR_INVAL;
        do_acpi_reboot_mode(a1);
    }

    case SYS_GET_WALL_TIME:
        return (i64)timer_wall_unix_sec();

    case SYS_WATCHDOG_PET: {
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        bootlog_desktop_watchdog_pet(a1);
        return OLIVE_OK;
    }

    case SYS_TIME_CTL: {
        u32 op = (u32)a1;
        if (op == OLIVE_TIME_OP_GET_INFO) {
            OliveTimeInfo ti;
            timer_get_time_info(&ti);
            if (!copy_to_user(proc, a2, &ti, sizeof(ti))) return OLIVE_ERR_FAULT;
            return OLIVE_OK;
        }
        CapSlot s;
        i64 rc = cap_table_lookup(&proc->caps, (u32)a0, CAP_SYSINFO, RIGHT_WRITE, &s);
        if (rc != OLIVE_OK) return rc;
        if (op == OLIVE_TIME_OP_SET_TZ) {
            char tzbuf[32];
            memset(tzbuf, 0, sizeof(tzbuf));
            for (usize i = 0; i < sizeof(tzbuf) - 1; i++) {
                if (!copy_from_user(proc, &tzbuf[i], a2 + i, 1)) return OLIVE_ERR_FAULT;
                if (tzbuf[i] == 0) break;
            }
            tzbuf[sizeof(tzbuf) - 1] = 0;
            return timer_set_timezone(tzbuf);
        }
        if (op == OLIVE_TIME_OP_SET_WALL) {
            return timer_set_wall_unix_sec(a2);
        }
        return OLIVE_ERR_INVAL;
    }

    default:
        return OLIVE_ERR_NOSYS;
    }
}

i64 syscall_dispatch(SyscallFrame *f) {
    Thread *cur = sched_current();
    Process *proc = cur ? cur->proc : NULL;
    if (!proc) return OLIVE_ERR_FAULT;

    if (f->rax != SYS_EXIT && (cur->kill_pending || proc->killed)) {
        i64 code = cur->kill_pending ? cur->exit_code : proc->exit_code;
        thread_exit_current(code);
    }

    i64 ret = syscall_dispatch_inner(f, cur, proc);

    if (cur->kill_pending || proc->killed) {
        i64 code = cur->kill_pending ? cur->exit_code : proc->exit_code;
        thread_exit_current(code);
    }

    /* Sanitize user RFLAGS (strip IOPL/NT/TF/AC/RF/VM, guarantee IF=1) */
    f->r11 = (f->r11 & 0x0000000000000DD5ULL) | 0x202ULL;
    /* Mitigate Intel SYSRET non-canonical RIP (CVE-2012-0217) */
    if (f->rcx >= 0x0000800000000000ULL) {
        process_fault_current(proc, 13, f->rcx, 0);
    }
    return ret;
}
