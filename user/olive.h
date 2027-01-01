#pragma once

#include <olive/syscall.h>
#include <olive/input.h>
#include <olive/net.h>
#include <olive/gpu.h>
#include <olive/audio.h>
#include <olive/storage.h>
#include <olive/acpi.h>

static inline i64 syscall4(u64 num, u64 a0, u64 a1, u64 a2, u64 a3) {
    i64 ret;
    register u64 r10 __asm__("r10") = a3;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num), "D"(a0), "S"(a1), "d"(a2), "r"(r10)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline i64 syscall5(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4) {
    i64 ret;
    register u64 r10 __asm__("r10") = a3;
    register u64 r8  __asm__("r8")  = a4;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline usize u_strlen(const char *s) {
    usize n = 0;
    while (s[n]) n++;
    return n;
}

static inline i64 sys_debug_write(u32 cap, const char *buf, usize len) {
    return syscall4(SYS_DEBUG_WRITE, cap, (u64)buf, len, 0);
}

static inline void u_print(const char *s) {
    sys_debug_write(INIT_CAP_CONSOLE, s, u_strlen(s));
}

static inline void u_print_u64(u64 val) {
    char buf[24];
    int n = 0;
    if (val == 0) {
        buf[n++] = '0';
    } else {
        char tmp[24];
        int t = 0;
        while (val > 0) {
            tmp[t++] = (char)('0' + (val % 10));
            val /= 10;
        }
        while (t > 0) buf[n++] = tmp[--t];
    }
    buf[n] = 0;
    u_print(buf);
}

static inline void u_print_hex(u64 val) {
    static const char h[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) buf[2 + i] = h[(val >> ((15 - i) * 4)) & 0xF];
    buf[18] = 0;
    u_print(buf);
}

static inline i64 sys_yield(void) { return syscall4(SYS_YIELD, 0, 0, 0, 0); }
static inline i64 sys_sleep_ms(u64 ms) { return syscall4(SYS_SLEEP_MS, ms, 0, 0, 0); }
static inline NORETURN void sys_exit(i64 code) {
    syscall4(SYS_EXIT, (u64)code, 0, 0, 0);
    for (;;) {}
}
static inline u64 sys_get_time_ns(void) { return (u64)syscall4(SYS_GET_TIME_NS, 0, 0, 0, 0); }
static inline u64 sys_get_wall_time_sec(void) {
    return (u64)syscall4(SYS_GET_WALL_TIME, 0, 0, 0, 0);
}
static inline i64 sys_get_time_info(OliveTimeInfo *out) {
    return syscall4(SYS_TIME_CTL, 0, OLIVE_TIME_OP_GET_INFO, (u64)out, 0);
}
static inline i64 sys_set_timezone(u32 sysinfo_cap, const char *tz_spec) {
    return syscall4(SYS_TIME_CTL, sysinfo_cap, OLIVE_TIME_OP_SET_TZ, (u64)tz_spec, 0);
}
static inline i64 sys_set_wall_time(u32 sysinfo_cap, u64 unix_sec) {
    return syscall4(SYS_TIME_CTL, sysinfo_cap, OLIVE_TIME_OP_SET_WALL, unix_sec, 0);
}
static inline i64 sys_watchdog_pet(u32 sysinfo_cap, u64 timeout_ms) {
    return syscall4(SYS_WATCHDOG_PET, sysinfo_cap, timeout_ms, 0, 0);
}
static inline i64 sys_sysinfo(u32 cap, OliveSysInfo *out) {
    return syscall4(SYS_SYSINFO, cap, (u64)out, 0, 0);
}
static inline i64 sys_cap_dup(u32 src, u32 rights) {
    return syscall4(SYS_CAP_DUP, src, rights, 0, 0);
}
static inline i64 sys_cap_close(u32 cap) {
    return syscall4(SYS_CAP_CLOSE, cap, 0, 0, 0);
}
static inline i64 sys_cap_stat(u32 cap, OliveCapStat *out) {
    return syscall4(SYS_CAP_STAT, cap, (u64)out, 0, 0);
}
static inline i64 sys_chan_create(u32 *a, u32 *b) {
    return syscall4(SYS_CHAN_CREATE, (u64)a, (u64)b, 0, 0);
}
static inline i64 sys_chan_send(u32 cap, const OliveMsg *msg) {
    return syscall4(SYS_CHAN_SEND, cap, (u64)msg, 0, 0);
}
static inline i64 sys_chan_recv(u32 cap, OliveMsg *out) {
    return syscall4(SYS_CHAN_RECV, cap, (u64)out, 0, 0);
}
static inline i64 sys_chan_try_recv(u32 cap, OliveMsg *out) {
    return syscall4(SYS_CHAN_TRY_RECV, cap, (u64)out, 0, 0);
}
static inline i64 sys_notify_create(void) { return syscall4(SYS_NOTIFY_CREATE, 0, 0, 0, 0); }
static inline i64 sys_notify_signal(u32 cap, u64 bits) {
    return syscall4(SYS_NOTIFY_SIGNAL, cap, bits, 0, 0);
}
static inline i64 sys_notify_wait(u32 cap, u64 *bits) {
    return syscall4(SYS_NOTIFY_WAIT, cap, (u64)bits, 0, 0);
}
static inline i64 sys_ep_create(void) { return syscall4(SYS_EP_CREATE, 0, 0, 0, 0); }
static inline i64 sys_ep_call(u32 cap, const OliveIpcMsg *req, OliveIpcMsg *resp) {
    return syscall4(SYS_EP_CALL, cap, (u64)req, (u64)resp, 0);
}
static inline i64 sys_ep_recv(u32 cap, OliveIpcMsg *out) {
    return syscall4(SYS_EP_RECV, cap, (u64)out, 0, 0);
}
static inline i64 sys_ep_reply(u32 cap, const OliveIpcMsg *resp) {
    return syscall4(SYS_EP_REPLY, cap, (u64)resp, 0, 0);
}
static inline i64 sys_vmo_create(usize size) { return syscall4(SYS_VMO_CREATE, size, 0, 0, 0); }
static inline i64 sys_vmo_map(u32 cap, u64 hint, u64 prot, u64 *out_va) {
    return syscall4(SYS_VMO_MAP, cap, hint, prot, (u64)out_va);
}
static inline i64 sys_vmo_unmap(u64 va, usize size) {
    return syscall4(SYS_VMO_UNMAP, va, size, 0, 0);
}
static inline i64 sys_thread_create(void (*entry)(u64), u64 stack_top, u64 arg, u32 *cap_out) {
    return syscall4(SYS_THREAD_CREATE, (u64)entry, stack_top, arg, (u64)cap_out);
}
static inline i64 sys_thread_join(u32 cap) { return syscall4(SYS_THREAD_JOIN, cap, 0, 0, 0); }
static inline i64 sys_thread_id(void) { return syscall4(SYS_THREAD_ID, 0, 0, 0, 0); }

static inline i64 sys_proc_kill(u32 proc_cap, i64 exit_code) {
    return syscall4(SYS_PROC_KILL, proc_cap, (u64)exit_code, 0, 0);
}
static inline i64 sys_proc_status(u32 proc_cap, OliveProcStatus *out) {
    return syscall4(SYS_PROC_STATUS, proc_cap, (u64)out, 0, 0);
}
static inline i64 sys_proc_create(const char *name, u32 *proc_cap_out) {
    return syscall4(SYS_PROC_CREATE, (u64)name, (u64)proc_cap_out, 0, 0);
}
static inline i64 sys_proc_load_elf(u32 proc_cap, const void *elf, usize len, u64 *entry_out) {
    return syscall4(SYS_PROC_LOAD_ELF, proc_cap, (u64)elf, len, (u64)entry_out);
}
static inline i64 sys_proc_start(u32 proc_cap, u64 entry_va, u64 arg, u32 *thr_cap_out) {
    return syscall4(SYS_PROC_START, proc_cap, entry_va, arg, (u64)thr_cap_out);
}
static inline i64 sys_proc_grant_cap(u32 proc_cap, u32 src_cap, u32 dst_slot, u32 rights) {
    return syscall4(SYS_PROC_GRANT_CAP, proc_cap, src_cap, dst_slot, rights);
}
static inline i64 sys_boot_mod_info(u32 sysinfo_cap, u32 idx, u64 *size_out) {
    return syscall4(SYS_BOOT_MOD_INFO, sysinfo_cap, idx, (u64)size_out, 0);
}
static inline i64 sys_boot_mod_read(u32 sysinfo_cap, u32 idx, void *buf, usize max_len) {
    return syscall4(SYS_BOOT_MOD_READ, sysinfo_cap, idx, (u64)buf, max_len);
}
static inline i64 sys_console_read(u32 console_cap, char *buf, usize max_len) {
    return syscall4(SYS_CONSOLE_READ, console_cap, (u64)buf, max_len, 0);
}
static inline i64 sys_console_clear(u32 console_cap) {
    return syscall4(SYS_CONSOLE_CLEAR, console_cap, 0, 0, 0);
}
static inline i64 sys_diag_text(u32 sysinfo_cap, u32 kind, char *buf, usize max_len) {
    return syscall4(SYS_DIAG_TEXT, sysinfo_cap, kind, (u64)buf, max_len);
}
static inline NORETURN void sys_reboot_mode(u32 sysinfo_cap, u64 mode) {
    syscall4(SYS_REBOOT, sysinfo_cap, mode, 0, 0);
    for (;;) {}
}
static inline NORETURN void sys_reboot(u32 sysinfo_cap) {
    sys_reboot_mode(sysinfo_cap, OLIVE_REBOOT_NORMAL);
}
static inline NORETURN void sys_poweroff(u32 sysinfo_cap) {
    syscall4(SYS_POWEROFF, sysinfo_cap, 0, 0, 0);
    for (;;) {}
}
static inline i64 sys_fb_map(u32 sysinfo_cap, OliveFbMapInfo *out) {
    return syscall4(SYS_FB_MAP, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_fb_set_gui(u32 sysinfo_cap, bool enable) {
    return syscall4(SYS_FB_SET_GUI, sysinfo_cap, enable ? 1ULL : 0ULL, 0, 0);
}
static inline i64 sys_input_poll(u32 console_cap, OliveInputEvent *out, u32 max_ev, u64 timeout_ms) {
    return syscall4(SYS_INPUT_POLL, console_cap, (u64)out, max_ev, timeout_ms);
}
static inline i64 sys_net_info(u32 sysinfo_cap, OliveNetInfo *out) {
    return syscall4(SYS_NET_INFO, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_net_tx(u32 sysinfo_cap, const u8 *frame, usize len) {
    return syscall4(SYS_NET_TX, sysinfo_cap, (u64)frame, len, 0);
}
static inline i64 sys_net_rx(u32 sysinfo_cap, u8 *frame, usize max_len, u64 timeout_ms) {
    return syscall4(SYS_NET_RX, sysinfo_cap, (u64)frame, max_len, timeout_ms);
}
static inline i64 sys_entropy(u8 *buf, usize len) {
    return syscall4(SYS_ENTROPY, (u64)buf, len, 0, 0);
}
static inline i64 sys_wifi_ctl(u32 sysinfo_cap, OliveWifiCtl *ctl) {
    return syscall4(SYS_WIFI_CTL, sysinfo_cap, (u64)ctl, 0, 0);
}
static inline i64 sys_gpu_info(u32 sysinfo_cap, OliveGpuInfo *out) {
    return syscall4(SYS_GPU_INFO, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_gpu_ctl(u32 sysinfo_cap, u32 op, u64 arg1, u64 arg2) {
    return syscall4(SYS_GPU_CTL, sysinfo_cap, op, arg1, arg2);
}
static inline i64 sys_audio_info(u32 sysinfo_cap, OliveAudioInfo *out) {
    return syscall4(SYS_AUDIO_INFO, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_audio_ctl(u32 sysinfo_cap, u32 op, u64 arg1, u64 arg2) {
    return syscall4(SYS_AUDIO_CTL, sysinfo_cap, op, arg1, arg2);
}
static inline i64 sys_storage_info(u32 sysinfo_cap, OliveStorageInfo *out) {
    return syscall4(SYS_STORAGE_INFO, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_storage_ctl(u32 sysinfo_cap, u32 op, u64 req_ptr) {
    return syscall4(SYS_STORAGE_CTL, sysinfo_cap, op, req_ptr, 0);
}
static inline i64 sys_acpi_info(u32 sysinfo_cap, OliveAcpiInfo *out) {
    return syscall4(SYS_ACPI_INFO, sysinfo_cap, (u64)out, 0, 0);
}
static inline i64 sys_acpi_ctl(u32 sysinfo_cap, u32 op, u64 arg1, u64 arg2) {
    return syscall4(SYS_ACPI_CTL, sysinfo_cap, op, arg1, arg2);
}
static inline i64 sys_mmio_create(u32 sysinfo_cap, u64 phys_addr, usize size_bytes) {
    return syscall4(SYS_MMIO_CREATE, sysinfo_cap, phys_addr, size_bytes, 0);
}
static inline i64 sys_mmio_map(u32 mmio_cap, u64 hint_va, u64 *out_va) {
    return syscall4(SYS_MMIO_MAP, mmio_cap, hint_va, (u64)out_va, 0);
}
static inline i64 sys_irq_bind(u32 sysinfo_cap, u32 gsi, u8 vector, u32 notify_cap, u64 bit) {
    return syscall5(SYS_IRQ_BIND, sysinfo_cap, gsi, vector, notify_cap, bit);
}

static inline int u_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(u8)*a - (int)(u8)*b;
}

static inline int u_strncmp(const char *a, const char *b, usize n) {
    for (usize i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == 0) return (int)(u8)a[i] - (int)(u8)b[i];
    }
    return 0;
}
