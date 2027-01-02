#include <olive/bootinfo.h>
#include <olive/syscall.h>
#include "console/serial.h"
#include "console/fb.h"
#include "console/bootsplash.h"
#include "console/bootlog.h"
#include "console/kprintf.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "acpi/pm.h"
#include "pci/pci.h"
#include "gpu/intel_xe.h"
#include "audio/intel_hda.h"
#include "storage/blk.h"
#include "storage/ufs.h"
#include "storage/nvme.h"
#include "input/kbd.h"
#include "input/hid_parse.h"
#include "input/pointer.h"
#include "input/ps2.h"
#include "input/i2c_hid.h"
#include "usb/xhci.h"
#include "net/wifi_crypto.h"
#include "net/rtw89.h"
#include "net/rtw89_probe.h"
#include "time/timer.h"
#include "smp/smp.h"
#include "cap/cap.h"
#include "proc/process.h"
#include "proc/elf_load.h"
#include "cap/ipc.h"
#include "acpi/apic.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "lib/string.h"

extern void syscall_init(void);
extern void syscalls_set_fb_info(const OliveFramebuffer *fb);
extern void syscalls_set_shell_module(u64 phys, u64 size);
extern void syscalls_set_ramfs_module(u64 phys, u64 size);
extern void syscalls_set_desktop_module(u64 phys, u64 size);
extern void syscalls_set_netd_module(u64 phys, u64 size);
extern void syscalls_set_wallpaper_module(u64 phys, u64 size);
extern void syscalls_set_apps_module(u64 phys, u64 size);
extern void syscalls_set_extra_modules(u64 k_phys, u64 k_sz, u64 i_phys, u64 i_sz,
                                       u64 fw_phys, u64 fw_sz, u64 b_phys, u64 b_sz,
                                       u64 id_phys, u64 id_sz);
extern CapObject g_cap_console;
extern CapObject g_cap_sysinfo;

static void kernel_selftest(void) {
    /* PMM test */
    u64 free_before = pmm_free_bytes();
    u64 f1 = pmm_alloc_zero();
    u64 f2 = pmm_alloc_zero();
    kassert(f1 != 0 && f2 != 0 && f1 != f2);
    u64 *p1 = (u64 *)phys_to_virt(f1);
    kassert(p1[0] == 0 && p1[511] == 0);
    p1[0] = 0xDEADBEEF12345678ULL;
    pmm_free_frame(f1);
    pmm_free_frame(f2);
    kassert(pmm_free_bytes() == free_before);

    /* Heap test + coalescing */
    u64 used_before = heap_used_bytes();
    void *a = kmalloc(128);
    void *b = kmalloc(512);
    void *c = kmalloc(2048);
    kassert(a && b && c);
    memset(a, 0xAA, 128);
    memset(b, 0xBB, 512);
    memset(c, 0xCC, 2048);
    kfree(b);
    kfree(a);
    kfree(c);
    kassert(heap_used_bytes() == used_before);

    /* VMM & Heap bounds tests */
    kassert(!vmm_validate_user_range(vmm_kernel_pml4(), KERNEL_BASE, 8, false));
    kassert(!vmm_validate_user_range(vmm_kernel_pml4(), 0x00007FFFFFFFF000ULL, 0x2000, false));
    kassert(kmalloc(~(usize)0) == NULL);
    kassert(kmalloc(256ULL * 1024ULL * 1024ULL) == NULL);

    /* HID Report Descriptor parser self-test (Mouse + Precision Touchpad) */
    kassert(hid_parse_selftest());

    /* WiFi WPA2-PSK/CCMP crypto self-test (RFC 6070, RFC 3394, PRF-384, CCMP-128) */
    kassert(wifi_crypto_selftest());
    kprintf("[TEST] WiFi crypto (PBKDF2, PRF-384, AES-KW, AES-CCMP): PASS\n");

    /* RTW89 EFUSE decoder + MFW/FW parser self-test */
    kassert(rtw89_selftest());
    kprintf("[TEST] rtw89 self-tests: PASS\n");

    /* Intel Xe-LP / Display 13 register & GGTT self-test */
    kassert(intel_xe_selftest());
    kprintf("[TEST] Intel Xe GPU self-tests: PASS\n");

    /* Intel HDA audio verb/Q15 synthesizer self-test */
    kassert(intel_hda_selftest());
    kprintf("[TEST] Intel HDA audio self-tests: PASS\n");

    /* Block layer, FAT32 (LFN + 8.3), and UFSHCI descriptor self-test */
    kassert(blk_selftest());
    kprintf("[TEST] Storage/FAT32/UFS self-tests: PASS\n");

    /* ACPI table descriptor/checksum/telemetry self-test */
    kassert(acpi_selftest());
    kprintf("[TEST] ACPI self-tests: PASS\n");

    /* PM / lid switch self-test */
    kassert(pm_selftest());
    kprintf("[TEST] PM/Lid self-tests: PASS\n");

    /* IPC channel self-send rejection, deep chain destroy, and IOAPIC GSI bounds
     * (uses stack Process cap tables so init keeps pid=1 and selftest-pf keeps pid=2) */
    {
        ChannelObj *a = NULL, *b = NULL;
        kassert(channel_create_pair(&a, &b) == OLIVE_OK);
        Process tp;
        memset(&tp, 0, sizeof(tp));
        cap_table_init(&tp.caps);
        cap_obj_ref(&b->header);
        u32 hb = cap_table_insert(&tp.caps, &b->header, RIGHT_SEND | RIGHT_RECV | RIGHT_GRANT);
        kassert(hb != 0);
        OliveMsg sm;
        memset(&sm, 0, sizeof(sm));
        sm.cap_count = 1;
        sm.caps[0] = hb;
        kassert(channel_send(a, &tp, &sm) == OLIVE_ERR_INVAL);
        cap_table_destroy(&tp.caps);
        cap_obj_unref(&a->header);
        cap_obj_unref(&b->header);

        /* 32-deep nested channel chain destroy (verifies iterative non-recursive destroy) */
        ChannelObj *prev_a = NULL;
        Process cp;
        memset(&cp, 0, sizeof(cp));
        cap_table_init(&cp.caps);
        for (int i = 0; i < 32; i++) {
            ChannelObj *ca = NULL, *cb = NULL;
            kassert(channel_create_pair(&ca, &cb) == OLIVE_OK);
            if (prev_a) {
                /* cap_table_insert takes ownership of prev_a's ref */
                u32 hprev = cap_table_insert(&cp.caps, &prev_a->header, RIGHT_GRANT);
                kassert(hprev != 0);
                OliveMsg cm;
                memset(&cm, 0, sizeof(cm));
                cm.cap_count = 1;
                cm.caps[0] = hprev;
                kassert(channel_send(cb, &cp, &cm) == OLIVE_OK);
                cap_table_close(&cp.caps, hprev);
                prev_a = NULL;
            }
            cap_obj_unref(&cb->header);
            prev_a = ca;
        }
        if (prev_a) cap_obj_unref(&prev_a->header);
        cap_table_destroy(&cp.caps);
        kassert(!ioapic_gsi_valid(9999U));
        kprintf("[TEST] IPC self-send, deep chain destroy, IOAPIC GSI bounds: PASS\n");
    }

    kprintf("[TEST] Kernel self-tests passed (PMM, VMM, Heap, HID, WiFiCrypto, RTW89, IntelXe, HDA, Storage, ACPI)\n");
}

static void format_uptime(u64 secs, char *buf, usize cap) {
    /* Build "UP <secs>s" without snprintf */
    const char *prefix = "READY  UP ";
    usize p = 0;
    while (prefix[p] && p + 2 < cap) {
        buf[p] = prefix[p];
        p++;
    }
    char tmp[24];
    int n = 0;
    if (secs == 0) {
        tmp[n++] = '0';
    } else {
        while (secs > 0) {
            tmp[n++] = (char)('0' + (secs % 10));
            secs /= 10;
        }
    }
    while (n > 0 && p + 2 < cap) buf[p++] = tmp[--n];
    if (p + 2 <= cap) {
        buf[p++] = 's';
        buf[p] = 0;
    } else {
        buf[cap - 1] = 0;
    }
}

static void halt_ipi_handler(InterruptFrame *frame) {
    (void)frame;
    apic_eoi();
    wbinvd();
    for (;;) {
        cli();
        hlt();
    }
}

static void wake_ipi_handler(InterruptFrame *frame) {
    (void)frame;
    apic_eoi();
}

static void serial_rx_thread(void *arg) {
    (void)arg;
    int esc_state = 0;
    for (;;) {
        int c;
        while ((c = serial_try_getc()) >= 0) {
            if (esc_state == 0) {
                if (c == 27) { esc_state = 1; continue; }
                kbd_push_char((char)c);
                input_push_key((u32)(u8)c, 0);
            } else if (esc_state == 1) {
                if (c == '[') { esc_state = 2; continue; }
                kbd_push_char(27);
                input_push_key(OLIVE_KEY_ESC, 0);
                kbd_push_char((char)c);
                input_push_key((u32)(u8)c, 0);
                esc_state = 0;
            } else {
                esc_state = 0;
                if (c == 'A') { kbd_push_char(27); kbd_push_char('['); kbd_push_char('A'); input_push_key(OLIVE_KEY_UP, 0); }
                else if (c == 'B') { kbd_push_char(27); kbd_push_char('['); kbd_push_char('B'); input_push_key(OLIVE_KEY_DOWN, 0); }
                else if (c == 'C') { kbd_push_char(27); kbd_push_char('['); kbd_push_char('C'); input_push_key(OLIVE_KEY_RIGHT, 0); }
                else if (c == 'D') { kbd_push_char(27); kbd_push_char('['); kbd_push_char('D'); input_push_key(OLIVE_KEY_LEFT, 0); }
            }
        }
        sched_sleep_ms(10);
    }
}

#ifndef OLIVE_BUILD_COMMIT
#define OLIVE_BUILD_COMMIT "unknown"
#endif

static void heartbeat_thread(void *arg) {
    (void)arg;
    u64 secs = 0;
    char status[40];
    for (;;) {
        bootlog_watchdog_pet();
        (void)sched_reap_deferred();
        format_uptime(secs, status, sizeof(status));
        fb_draw_status(status);
        sched_sleep_ms(1000);
        secs++;
    }
}

NORETURN void kmain(const OliveBootInfo *bi) {
    serial_init();
    if (bi && bi->magic == OLIVE_BOOT_MAGIC) {
        fb_init(&bi->fb);
        if (bi->desktop_size > 0 && bi->fb.width >= 640 && bi->fb.height >= 480) {
            bootsplash_init(&bi->fb);
        }
    }

    fb_set_colors(0xA8C66C, 0x141712);
    kprintf("============================================================\n");
    kprintf("  Olive Microkernel (x86_64 UEFI, capability IPC, commit=%s)\n", OLIVE_BUILD_COMMIT);
    kprintf("============================================================\n");
    fb_set_colors(0xD8E2C8, 0x141712);

    if (!bi || bi->magic != OLIVE_BOOT_MAGIC || bi->version != OLIVE_BOOT_VERSION) {
        kpanic("Invalid OliveBootInfo magic/version");
    }

    kprintf("[CON]  Serial=%s  Framebuffer=%ux%u (%s, stride=%u)\n",
            serial_present() ? "COM1" : "absent",
            bi->fb.width, bi->fb.height,
            bi->fb.format == OLIVE_FB_BGRX ? "BGRX" : "RGBX",
            bi->fb.pixels_per_scanline);

    cpu_init();
    const CpuFeatures *cf = cpu_features();
    kprintf("[CPU]  %s (%s)\n", cf->vendor, cf->brand[0] ? cf->brand : "unknown");
    kprintf("[CPU]  Features: NX=%u SMEP=%u SMAP=%u UMIP=%u x2APIC=%u InvTSC=%u AVX2=%u\n",
            cf->has_nx, cf->has_smep, cf->has_smap, cf->has_umip,
            cf->has_x2apic, cf->has_invariant_tsc, cf->has_avx2);

    idt_init();
    idt_register_handler(IRQ_VEC_HALT, halt_ipi_handler);
    idt_register_handler(IRQ_VEC_WAKE, wake_ipi_handler);
    vmm_init_tlb_shootdown();
    syscall_init();
    kprintf("[ARCH] IDT (256 vectors), PAT(WC), SYSCALL/SYSRET ready\n");

    pmm_init(bi);
    vmm_init();
    heap_init();
    if (bi->kernel_elf_phys != 0 && bi->kernel_elf_size > 0) {
        elf_load_kernel_syms((const u8 *)phys_to_virt(bi->kernel_elf_phys), (usize)bi->kernel_elf_size);
    }
    bootlog_init(bi);
    if (bi->fb.virt_base != 0 && bi->fb.size_bytes != 0) {
        vmm_upgrade_fb_wc(bi->fb.virt_base, bi->fb.size_bytes);
    }
    kprintf("[MM]   RAM usable=%lu MiB  free=%lu MiB  heap=%lu KiB\n",
            pmm_total_bytes() / (1024 * 1024),
            pmm_free_bytes() / (1024 * 1024),
            heap_total_bytes() / 1024);

    kernel_selftest();
    bootsplash_stage(1);

    acpi_init(bi->rsdp_phys);
    pm_init();
    const AcpiInfo *ac = acpi_info();
    kprintf("[ACPI] valid=%u  MADT CPUs=%u  IOAPICs=%u  HPET=%u  MCFG=%u\n",
            ac->valid ? 1U : 0U, ac->cpu_count, ac->ioapic_count,
            ac->has_hpet ? 1U : 0U, ac->mcfg_count);
    kprintf("[ACPI] FADT=%u  8042=%u  HWRed=%u  S3=%u S0ix=%u S5=%u(%u,%u)  PM1a=0x%lx(%s)\n",
            ac->has_fadt ? 1U : 0U, ac->has_8042 ? 1U : 0U,
            ac->hw_reduced ? 1U : 0U, ac->has_s3 ? 1U : 0U,
            ac->low_power_s0_idle ? 1U : 0U, ac->has_s5 ? 1U : 0U,
            (u32)ac->s5_typa, (u32)ac->s5_typb,
            ac->pm1a_cnt_addr, ac->pm1a_cnt_mmio ? "MMIO" : "IO");
    if (ac->mcfg_count > 0) {
        kprintf("[PCIe] ECAM base=0x%lx (seg=%u bus=%u..%u)\n",
                ac->mcfg[0].base_addr, ac->mcfg[0].segment,
                ac->mcfg[0].start_bus, ac->mcfg[0].end_bus);
    }

    apic_init();
    smp_init_bsp();
    timer_init();
    timer_init_wall_clock(bi);
    bootsplash_stage(2);
    kprintf("[APIC] Mode=%s  BSP APIC ID=%u  Detected cores=%u\n",
            apic_is_x2apic() ? "x2APIC" : "xAPIC",
            smp_bsp_apic_id(), smp_cpu_count());
    kprintf("[TIME] HPET=%s  TSC=%lu MHz  SchedTick=%u Hz\n",
            timer_has_hpet() ? "active" : "absent",
            timer_tsc_freq_hz() / 1000000ULL,
            timer_freq_hz());
    kprintf("[TIME] Wall clock: %lu UTC (source=%s)\n",
            timer_wall_unix_sec(), timer_wall_clock_source());

    syscalls_set_fb_info(&bi->fb);
    syscalls_set_shell_module(bi->shell_phys_base, bi->shell_size);
    syscalls_set_ramfs_module(bi->ramfs_phys_base, bi->ramfs_size);
    syscalls_set_desktop_module(bi->desktop_phys_base, bi->desktop_size);
    syscalls_set_netd_module(bi->netd_phys_base, bi->netd_size);
    syscalls_set_wallpaper_module(bi->wallpaper_phys_base, bi->wallpaper_size);
    syscalls_set_apps_module(bi->apps_phys_base, bi->apps_size);
    syscalls_set_extra_modules(bi->kernel_elf_phys, bi->kernel_elf_size,
                               bi->init_phys_base, bi->init_size,
                               bi->rtw_fw_phys_base, bi->rtw_fw_size,
                               bi->bootx64_phys_base, bi->bootx64_size,
                               bi->buildid_phys_base, bi->buildid_size);
    sched_init_bsp();
    bootsplash_stage(3);

    pci_set_fb_range(bi->fb.phys_base, bi->fb.size_bytes);
    pci_init();
    intel_xe_init(&bi->fb);
    intel_hda_init();
    blk_init();
    ufs_init();
    nvme_init();
    net_hw_init(bi->rtw_fw_phys_base, bi->rtw_fw_size);
    kassert(acpi_post_pci_selftest());
    kprintf("[TEST] ACPI post-PCI BAR/MCFG exclusion self-test: PASS\n");
    kbd_init();
    input_init(bi->fb.width, bi->fb.height);
    ps2_init();
    xhci_init();
    i2c_hid_init();
    smp_start_aps();
    bootsplash_stage(4);

    /* Load Ring 3 bootstrap root server from boot RAM buffer */
    kassert(bi->init_phys_base != 0 && bi->init_size > 0);
    Process *init_proc = process_create("init");
    kassert(init_proc != NULL);

    kassert(cap_table_insert_at(&init_proc->caps, INIT_CAP_CONSOLE, &g_cap_console,
                                RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE | RIGHT_GRANT));
    kassert(cap_table_insert_at(&init_proc->caps, INIT_CAP_SYSINFO, &g_cap_sysinfo,
                                RIGHT_READ | RIGHT_WRITE | RIGHT_SEND | RIGHT_RECV |
                                RIGHT_MAP | RIGHT_MMIO | RIGHT_EC_CONFIG |
                                RIGHT_DUPLICATE | RIGHT_GRANT));
    cap_obj_ref(&init_proc->header);
    kassert(cap_table_insert_at(&init_proc->caps, INIT_CAP_SELF, &init_proc->header,
                                RIGHT_READ | RIGHT_DUPLICATE));

    u64 init_entry = 0;
    const u8 *init_elf = (const u8 *)phys_to_virt(bi->init_phys_base);
    if (!elf_load_user(init_proc, init_elf, bi->init_size, &init_entry)) {
        kpanic("Failed to load Ring 3 init ELF");
    }

    u64 init_stack_top = 0;
    kassert(process_alloc_user_stack(init_proc, 16, &init_stack_top));

    Thread *init_thr = thread_create_user("init-main", init_proc, init_entry, init_stack_top, 0);
    kassert(init_thr != NULL);

    kassert(thread_create_kernel("heartbeat", heartbeat_thread, NULL) != NULL);
    bootlog_watchdog_enable(30ULL * timer_freq_hz());
    intel_hda_start_thread();
    ps2_start_poll_thread();
    xhci_start_poll_thread();
    i2c_hid_start_poll_thread();
    if (serial_present()) {
        kassert(thread_create_kernel("serial-rx", serial_rx_thread, NULL) != NULL);
    }

    kprintf("[BOOT] Handing control to Ring 3 init (pid=%u cr3=0x%lx kcr3=0x%lx entry=%p stack=%p)\n",
            init_proc->pid, init_proc->pml4_phys, vmm_kernel_pml4(),
            (void *)init_entry, (void *)init_stack_top);
    bootsplash_stage(5);

    sched_start_bsp();
}
