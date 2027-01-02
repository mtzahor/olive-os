#include "olive.h"
#include "lib/acpi_user.h"
#include <olive/ramfs.h>
#include <olive/net.h>
#include <olive/wm_proto.h>

static bool init_find_pci_mmio_bar(u32 sysinfo_cap, u64 *out_bar) {
    static char s_pci[4096];
    for (usize i = 0; i < sizeof(s_pci); i++) s_pci[i] = 0;
    i64 n = sys_diag_text(sysinfo_cap, OLIVE_DIAG_PCI, s_pci, sizeof(s_pci) - 1);
    if (n <= 0) return false;
    for (i64 i = 0; i + 7 < n; i++) {
        if (s_pci[i] == 'b' && s_pci[i + 1] == 'a' && s_pci[i + 2] == 'r' &&
            s_pci[i + 3] == '0' && s_pci[i + 4] == '=' && s_pci[i + 5] == '0' &&
            s_pci[i + 6] == 'x') {
            u64 v = 0;
            i64 p = i + 7;
            while (p < n) {
                char c = s_pci[p];
                u64 d;
                if (c >= '0' && c <= '9') d = (u64)(c - '0');
                else if (c >= 'a' && c <= 'f') d = (u64)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = (u64)(c - 'A' + 10);
                else break;
                v = (v << 4) | d;
                p++;
            }
            if (v >= 0x100000ULL) {
                *out_bar = v;
                return true;
            }
        }
    }
    return false;
}

static u8 g_worker_stack[16384] __attribute__((aligned(16)));
static u8 g_server_stack[16384] __attribute__((aligned(16)));

static u32 g_notify_cap = 0;
static u32 g_ep_cap = 0;

static void reap_service(u32 *proc_cap, u32 *thr_cap, const char *name) {
    if (!proc_cap || !thr_cap || *proc_cap == 0 || *thr_cap == 0) return;
    bool still_alive = false;
    for (u32 ms = 0; ms < 150; ms += 5) {
        OliveProcStatus pst;
        for (usize i = 0; i < sizeof(pst); i++) ((u8 *)&pst)[i] = 0;
        if (sys_proc_status(*proc_cap, &pst) == OLIVE_OK && !pst.alive) {
            still_alive = false;
            break;
        }
        still_alive = true;
        sys_sleep_ms(5);
    }
    if (still_alive) {
        sys_proc_kill(*proc_cap, -15);
    }
    sys_thread_join(*thr_cap);
    sys_cap_close(*thr_cap);
    sys_cap_close(*proc_cap);
    *thr_cap = 0;
    *proc_cap = 0;
    u_print("[INIT] Reaped ");
    u_print(name);
    u_print("\n");
}

static bool init_msg_eq(const OliveMsg *rx, const char *s) {
    usize slen = u_strlen(s);
    if (rx->data_len != slen) return false;
    for (usize i = 0; i < slen; i++) {
        if (rx->data[i] != (u8)s[i]) return false;
    }
    return true;
}

static bool init_ramfs_write_mode(u32 ch, const char *name, const char *content, u16 mode) {
    usize nlen = u_strlen(name);
    usize clen = u_strlen(content);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || 3 + nlen + clen > OLIVE_MSG_MAX_DATA) return false;
    OliveMsg tx, rx;
    for (usize i = 0; i < sizeof(tx); i++) ((u8 *)&tx)[i] = 0;
    tx.tag = RAMFS_OP_WRITE_MODE;
    tx.data[0] = (u8)(mode & 0xFFU);
    tx.data[1] = (u8)((mode >> 8) & 0xFFU);
    tx.data[2] = (u8)nlen;
    for (usize i = 0; i < nlen; i++) tx.data[3 + i] = (u8)name[i];
    for (usize i = 0; i < clen; i++) tx.data[3 + nlen + i] = (u8)content[i];
    tx.data_len = (u32)(3 + nlen + clen);
    if (sys_chan_send(ch, &tx) != OLIVE_OK) return false;
    return sys_chan_recv(ch, &rx) == OLIVE_OK && rx.tag == RAMFS_TAG_DONE;
}

static i64 init_ramfs_read(u32 ch, const char *name, char *out, usize cap) {
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || cap < 2) return -1;
    OliveMsg tx, rx;
    for (usize i = 0; i < sizeof(tx); i++) ((u8 *)&tx)[i] = 0;
    tx.tag = RAMFS_OP_READ;
    for (usize i = 0; i < nlen; i++) tx.data[i] = (u8)name[i];
    tx.data_len = (u32)nlen;
    if (sys_chan_send(ch, &tx) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        if (sys_chan_recv(ch, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return init_msg_eq(&rx, "permission denied") ? OLIVE_ERR_ACCESS : -1;
        if (rx.tag == RAMFS_TAG_RESP) {
            usize copy = rx.data_len;
            if (pos + copy >= cap) copy = cap - 1 - pos;
            for (usize i = 0; i < copy; i++) out[pos + i] = (char)rx.data[i];
            pos += copy;
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

static bool init_ramfs_remove(u32 ch, const char *name) {
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return false;
    OliveMsg tx, rx;
    for (usize i = 0; i < sizeof(tx); i++) ((u8 *)&tx)[i] = 0;
    tx.tag = RAMFS_OP_REMOVE;
    for (usize i = 0; i < nlen; i++) tx.data[i] = (u8)name[i];
    tx.data_len = (u32)nlen;
    if (sys_chan_send(ch, &tx) != OLIVE_OK) return false;
    return sys_chan_recv(ch, &rx) == OLIVE_OK && rx.tag == RAMFS_TAG_DONE;
}

static bool init_ramfs_set_broker(u32 ch, u32 broker_pid) {
    OliveMsg tx, rx;
    for (usize i = 0; i < sizeof(tx); i++) ((u8 *)&tx)[i] = 0;
    tx.tag = RAMFS_OP_SET_BROKER;
    tx.data[0] = (u8)(broker_pid & 0xFFU);
    tx.data[1] = (u8)((broker_pid >> 8) & 0xFFU);
    tx.data[2] = (u8)((broker_pid >> 16) & 0xFFU);
    tx.data[3] = (u8)((broker_pid >> 24) & 0xFFU);
    tx.data_len = 4;
    if (sys_chan_send(ch, &tx) != OLIVE_OK) return false;
    return sys_chan_recv(ch, &rx) == OLIVE_OK && rx.tag == RAMFS_TAG_DONE;
}

static void check(bool cond, const char *label) {
    if (!cond) {
        u_print("[INIT] FAIL: ");
        u_print(label);
        u_print("\n");
        sys_exit(1);
    }
}

static void notify_worker_entry(u64 arg) {
    u_print("  [worker tid=");
    u_print_u64((u64)sys_thread_id());
    u_print("] sleeping 30ms before signaling notification...\n");
    sys_sleep_ms(30);
    i64 rc = sys_notify_signal(g_notify_cap, arg);
    check(rc == OLIVE_OK, "notify_signal in worker");
    sys_exit(42);
}

static void ep_server_entry(u64 arg) {
    (void)arg;
    OliveIpcMsg req;
    i64 rc = sys_ep_recv(g_ep_cap, &req);
    check(rc == OLIVE_OK, "ep_recv in server");

    OliveIpcMsg resp;
    resp.tag = req.tag + 1;
    resp.words[0] = req.words[0] + req.words[1];
    resp.words[1] = req.words[0] ^ req.words[1];
    resp.words[2] = 0xCAFEBABEULL;
    resp.words[3] = (u64)sys_thread_id();
    rc = sys_ep_reply(g_ep_cap, &resp);
    check(rc == OLIVE_OK, "ep_reply in server");
    sys_exit(7);
}

int main(void) {
    u_print("\n[INIT] Ring 3 root server online (tid=");
    u_print_u64((u64)sys_thread_id());
    u_print(")\n");

    /* 1. Query sysinfo via capability */
    OliveSysInfo si;
    check(sys_sysinfo(INIT_CAP_SYSINFO, &si) == OLIVE_OK, "sys_sysinfo");
    u_print("[INIT] SysInfo: vendor=");
    u_print(si.cpu_vendor);
    u_print(" cores=");
    u_print_u64(si.cpu_count);
    u_print(" ram=");
    u_print_u64(si.total_mem_bytes / (1024 * 1024));
    u_print("MiB fb=");
    u_print_u64(si.fb_width);
    u_print("x");
    u_print_u64(si.fb_height);
    u_print("\n");

    /* 2. Test capability rights attenuation & denial */
    i64 ro_console = sys_cap_dup(INIT_CAP_CONSOLE, RIGHT_DUPLICATE);
    check(ro_console > 0, "cap_dup attenuate console");
    i64 denied_write = sys_debug_write((u32)ro_console, "should fail", 11);
    check(denied_write == OLIVE_ERR_ACCESS, "write denied on attenuated cap");
    i64 escalate = sys_cap_dup((u32)ro_console, RIGHT_WRITE | RIGHT_DUPLICATE);
    check(escalate == OLIVE_ERR_ACCESS, "rights escalation denied");
    check(sys_cap_close((u32)ro_console) == OLIVE_OK, "cap_close attenuated console");
    u_print("[INIT] PASS: Capability attenuation & escalation denial\n");

    /* 3. Test Channel IPC + capability handle transfer */
    u32 ch_a = 0, ch_b = 0;
    check(sys_chan_create(&ch_a, &ch_b) == OLIVE_OK, "chan_create");
    OliveMsg tx;
    for (usize i = 0; i < sizeof(tx); i++) ((u8 *)&tx)[i] = 0;
    tx.tag = 0x101;
    const char *hello = "olive-cap-msg";
    tx.data_len = (u32)u_strlen(hello);
    for (u32 i = 0; i < tx.data_len; i++) tx.data[i] = (u8)hello[i];
    tx.cap_count = 1;
    tx.caps[0] = INIT_CAP_SYSINFO;
    tx.sender_pid = 0xDEADBEEFU;
    check(sys_chan_send(ch_a, &tx) == OLIVE_OK, "chan_send");

    OliveMsg rx;
    check(sys_chan_recv(ch_b, &rx) == OLIVE_OK, "chan_recv");
    check(rx.tag == 0x101 && rx.data_len == tx.data_len && rx.cap_count == 1, "chan payload");
    check(rx.sender_pid == 1U, "kernel stamps unforgeable sender_pid");
    check(rx.caps[0] > 0, "transferred cap received");
    OliveCapStat st;
    check(sys_cap_stat(rx.caps[0], &st) == OLIVE_OK && st.type == CAP_SYSINFO, "transferred cap stat");
    check(sys_cap_close(rx.caps[0]) == OLIVE_OK, "close transferred cap");
    check(sys_cap_close(ch_a) == OLIVE_OK && sys_cap_close(ch_b) == OLIVE_OK, "close channels");
    u_print("[INIT] PASS: Channel IPC + capability transfer\n");

    /* 3b. Test CAP_SYSINFO least-privilege rights + physical RAM exclusion */
    {
        i64 ro_sys = sys_cap_dup(INIT_CAP_SYSINFO, RIGHT_READ);
        check(ro_sys > 0, "cap_dup attenuate sysinfo to RO");
        check(sys_mmio_create((u32)ro_sys, 0x200000ULL, 4096) == OLIVE_ERR_ACCESS,
              "RO sysinfo denied mmio_create");
        check(syscall4(SYS_POWEROFF, (u32)ro_sys, 0, 0, 0) == OLIVE_ERR_ACCESS,
              "RO sysinfo denied poweroff");
        check(syscall4(SYS_REBOOT, (u32)ro_sys, 0, 0, 0) == OLIVE_ERR_ACCESS,
              "RO sysinfo denied reboot");
        {
            OlivePmInfo pm_ro;
            OlivePmSuspendReq sreq_ro;
            OliveAcpiLidMap lmap_ro;
            for (usize zi = 0; zi < sizeof(pm_ro); zi++) ((u8 *)&pm_ro)[zi] = 0;
            for (usize zi = 0; zi < sizeof(sreq_ro); zi++) ((u8 *)&sreq_ro)[zi] = 0;
            for (usize zi = 0; zi < sizeof(lmap_ro); zi++) ((u8 *)&lmap_ro)[zi] = 0;
            check(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_PM_INFO, (u64)(uintptr_t)&pm_ro, 0) == OLIVE_OK,
                  "RO sysinfo allowed PM_INFO");
            check(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_PM_SUSPEND, (u64)(uintptr_t)&sreq_ro, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied PM_SUSPEND");
            check(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_LID_SET_MAP, (u64)(uintptr_t)&lmap_ro, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied LID_SET_MAP");
            check(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_LID_SET_CFG, 0, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied LID_SET_CFG");
            check(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_DISPLAY_BLANK, 1, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied DISPLAY_BLANK");
        }
        {
            OliveGpuSurfReg dummy_sr;
            OliveGpuBlitBatch dummy_bb;
            OliveGpuPlaneReq dummy_pl;
            OliveGpuColorCfg dummy_cc;
            OliveGpuRcsBench rcs_b;
            for (usize zi = 0; zi < sizeof(dummy_sr); zi++) ((u8 *)&dummy_sr)[zi] = 0;
            for (usize zi = 0; zi < sizeof(dummy_bb); zi++) ((u8 *)&dummy_bb)[zi] = 0;
            for (usize zi = 0; zi < sizeof(dummy_pl); zi++) ((u8 *)&dummy_pl)[zi] = 0;
            for (usize zi = 0; zi < sizeof(dummy_cc); zi++) ((u8 *)&dummy_cc)[zi] = 0;
            for (usize zi = 0; zi < sizeof(rcs_b); zi++) ((u8 *)&rcs_b)[zi] = 0;
            check(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_SURF_REG, (u64)(uintptr_t)&dummy_sr, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied gpu SURF_REG");
            check(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_BLIT_BATCH, (u64)(uintptr_t)&dummy_bb, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied gpu BLIT_BATCH");
            check(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_PLANE_SET, (u64)(uintptr_t)&dummy_pl, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied gpu PLANE_SET");
            check(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_SET_COLOR, (u64)(uintptr_t)&dummy_cc, 0) == OLIVE_ERR_ACCESS,
                  "RO sysinfo denied gpu SET_COLOR");
            check(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_RCS_BENCH, (u64)(uintptr_t)&rcs_b, 0) == OLIVE_OK &&
                  rcs_b.verified == 1U,
                  "RO sysinfo allowed gpu RCS_BENCH");
        }
        check(sys_cap_close((u32)ro_sys) == OLIVE_OK, "close ro_sys");
        i64 no_mmio = sys_cap_dup(INIT_CAP_SYSINFO,
                                  RIGHT_READ | RIGHT_WRITE | RIGHT_MAP | RIGHT_DUPLICATE | RIGHT_GRANT);
        check(no_mmio > 0, "cap_dup attenuate sysinfo without RIGHT_MMIO");
        check(sys_mmio_create((u32)no_mmio, 0xFE000000ULL, 4096) == OLIVE_ERR_ACCESS,
              "SYSINFO without RIGHT_MMIO denied mmio_create");
        check(sys_cap_close((u32)no_mmio) == OLIVE_OK, "close no_mmio");
        check(sys_mmio_create(INIT_CAP_SYSINFO, 0x200000ULL, 4096) == OLIVE_ERR_INVAL,
              "full sysinfo still denied mapping physical RAM");
        /* Verify EC config requires RIGHT_EC_CONFIG, rejects PCI BAR/MCFG,
         * and seals permanently after init registers once at boot. */
        static OliveAcpiInfo s_acpi_info;
        check(sys_acpi_info(INIT_CAP_SYSINFO, &s_acpi_info) == OLIVE_OK && s_acpi_info.valid,
              "acpi_info for init EC checks");
        u64 pci_bar = 0;
        check(init_find_pci_mmio_bar(INIT_CAP_SYSINFO, &pci_bar), "find real PCI MMIO BAR0");
        u64 mcfg_base = 0;
        bool has_mcfg = uacpi_find_mcfg_base(INIT_CAP_SYSINFO, &s_acpi_info, &mcfg_base);

        i64 no_ec = sys_cap_dup(INIT_CAP_SYSINFO,
                                RIGHT_READ | RIGHT_WRITE | RIGHT_MAP | RIGHT_MMIO |
                                RIGHT_DUPLICATE | RIGHT_GRANT);
        check(no_ec > 0, "cap_dup attenuate sysinfo without RIGHT_EC_CONFIG");
        OliveAcpiEcIndexRegReq valid_io_reg = { 1, 0, 1, 0, 0, 0x0250ULL };
        OliveAcpiEcMapReq valid_mmio_map = { 0xFE000000ULL, 0x0100U, 0U };
        check(sys_acpi_ctl((u32)no_ec, OLIVE_ACPI_OP_EC_INDEX_REG,
                           (u64)(uintptr_t)&valid_io_reg, 0) == OLIVE_ERR_ACCESS,
              "SYSINFO without RIGHT_EC_CONFIG denied EC_INDEX_REG");
        check(sys_acpi_ctl((u32)no_ec, OLIVE_ACPI_OP_EC_MEM_MAP,
                           (u64)(uintptr_t)&valid_mmio_map, 0) == OLIVE_ERR_ACCESS,
              "SYSINFO without RIGHT_EC_CONFIG denied EC_MEM_MAP");
        check(sys_acpi_ctl((u32)no_ec, OLIVE_ACPI_OP_EC_LOCK, 0, 0) == OLIVE_ERR_ACCESS,
              "SYSINFO without RIGHT_EC_CONFIG denied EC_LOCK");
        check(sys_cap_close((u32)no_ec) == OLIVE_OK, "close no_ec");

        /* Full init cap (pre-lock): invalid RAM, low, PCI BAR, PCIe MCFG, I/O ranges rejected */
        OliveAcpiEcMapReq bad_maps[] = {
            { 0x200000ULL, 4096U, 0U },   /* usable RAM */
            { 0x1000ULL, 256U, 0U },      /* < 1 MiB */
            { 0xFE000000ULL, 0U, 0U },    /* zero length */
            { 0xFE000000ULL, 8192U, 0U }, /* > 4096 */
            { pci_bar, 256U, 0U },        /* real PCI device BAR */
            { has_mcfg ? mcfg_base : 0xB0000000ULL, 256U, 0U }, /* PCIe MCFG (when present) */
        };
        usize n_bad_maps = has_mcfg ? 6U : 5U;
        for (usize i = 0; i < n_bad_maps; i++) {
            check(sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP,
                               (u64)(uintptr_t)&bad_maps[i], 0) == OLIVE_ERR_INVAL,
                  "EC_MEM_MAP rejects invalid/BAR/MCFG range");
        }
        OliveAcpiEcIndexRegReq bad_regs[] = {
            { 1, 0, 1, 0, 0, 0x0060ULL },   /* IO < 0x100 */
            { 1, 0, 1, 0, 0, 0x0CF8ULL },   /* PCI CFG/reset */
            { 1, 0, 1, 0, 0, 0x03F8ULL },   /* COM1 */
            { 0, 0, 1, 0, 0, 0x200000ULL }, /* usable RAM */
            { 0, 0, 1, 0, 0, pci_bar },     /* real PCI device BAR */
            { 0, 0, 1, 0, 0, has_mcfg ? mcfg_base : 0xB0000000ULL }, /* PCIe MCFG */
        };
        usize n_bad_regs = has_mcfg ? 6U : 5U;
        for (usize i = 0; i < n_bad_regs; i++) {
            check(sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG,
                               (u64)(uintptr_t)&bad_regs[i], 0) == OLIVE_ERR_INVAL,
                  "EC_INDEX_REG rejects invalid/BAR/MCFG range");
        }

        /* Register real firmware EC once at boot (if present) and permanently lock */
        UAcpiEcMmio ec_mmio;
        (void)uacpi_init_register_ec(INIT_CAP_SYSINFO, &ec_mmio);

        /* Even init itself (holding RIGHT_EC_CONFIG) cannot register again after lock */
        check(sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG,
                           (u64)(uintptr_t)&valid_io_reg, 0) == OLIVE_ERR_BUSY,
              "post-lock EC_INDEX_REG refused even for init");
        check(sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP,
                           (u64)(uintptr_t)&valid_mmio_map, 0) == OLIVE_ERR_BUSY,
              "post-lock EC_MEM_MAP refused even for init");
        OliveAcpiEcIndexReq bad_idx[] = {
            { 1, 0, 1, 0xE0, 4, 0x0260ULL },
            { 0, 0, 1, 0xE0, 4, pci_bar },
        };
        for (usize i = 0; i < sizeof(bad_idx) / sizeof(bad_idx[0]); i++) {
            u32 dummy = 0;
            i64 r = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ,
                                 (u64)(uintptr_t)&bad_idx[i], (u64)(uintptr_t)&dummy);
            check(r == OLIVE_ERR_NOTFOUND || r == OLIVE_ERR_ACCESS,
                  "EC_INDEX_READ refuses unregistered port/BAR");
        }
        u_print("[INIT] PASS: EC registration init-only, locked once at boot, PCI BAR & MCFG rejected\n");
        u_print("[INIT] PASS: SYSINFO rights enforcement & physical RAM exclusion\n");
    }

    /* 4. Test Notification + child Ring 3 thread + sleep + join */
    i64 nc = sys_notify_create();
    check(nc > 0, "notify_create");
    g_notify_cap = (u32)nc;
    u32 wcap = 0;
    u64 t0 = sys_get_time_ns();
    check(sys_thread_create(notify_worker_entry,
                            (u64)(g_worker_stack + sizeof(g_worker_stack)),
                            0xA5A5ULL, &wcap) == OLIVE_OK, "thread_create worker");
    u64 bits = 0;
    check(sys_notify_wait(g_notify_cap, &bits) == OLIVE_OK && bits == 0xA5A5ULL, "notify_wait");
    u64 elapsed_ms = (sys_get_time_ns() - t0) / 1000000ULL;
    i64 wexit = sys_thread_join(wcap);
    check(wexit == 42, "worker exit code == 42");
    check(sys_cap_close(wcap) == OLIVE_OK && sys_cap_close(g_notify_cap) == OLIVE_OK, "close worker/notify");
    u_print("[INIT] PASS: Notification + preemptive thread + sleep (");
    u_print_u64(elapsed_ms);
    u_print("ms)\n");

    /* 5. Test synchronous Endpoint rendezvous IPC (Call / Recv / Reply) */
    i64 ec = sys_ep_create();
    check(ec > 0, "ep_create");
    g_ep_cap = (u32)ec;
    u32 scap = 0;
    check(sys_thread_create(ep_server_entry,
                            (u64)(g_server_stack + sizeof(g_server_stack)),
                            0, &scap) == OLIVE_OK, "thread_create ep server");
    OliveIpcMsg req = { .tag = 10, .words = { 1000, 337, 0, 0 } };
    OliveIpcMsg resp = { 0 };
    check(sys_ep_call(g_ep_cap, &req, &resp) == OLIVE_OK, "ep_call");
    check(resp.tag == 11 && resp.words[0] == 1337 && resp.words[2] == 0xCAFEBABEULL, "ep_reply payload");
    check(sys_thread_join(scap) == 7, "ep server exit code == 7");
    check(sys_cap_close(scap) == OLIVE_OK && sys_cap_close(g_ep_cap) == OLIVE_OK, "close ep/server");
    u_print("[INIT] PASS: Synchronous Endpoint rendezvous IPC (1000+337=");
    u_print_u64(resp.words[0]);
    u_print(")\n");

    /* 6. Test VMO shared memory mapping + read-only attenuation */
    i64 vmo = sys_vmo_create(8192);
    check(vmo > 0, "vmo_create");
    u64 va_rw = 0, va_ro = 0;
    check(sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va_rw) == OLIVE_OK, "vmo_map rw");
    *(volatile u64 *)va_rw = 0x0117E05C0DE12345ULL;

    i64 vmo_ro = sys_cap_dup((u32)vmo, RIGHT_READ | RIGHT_MAP);
    check(vmo_ro > 0, "vmo dup ro");
    check(sys_vmo_map((u32)vmo_ro, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va_ro) == OLIVE_ERR_ACCESS,
          "vmo rw map denied on ro cap");
    check(sys_vmo_map((u32)vmo_ro, 0, VMO_PROT_READ, &va_ro) == OLIVE_OK, "vmo_map ro");
    check(*(volatile u64 *)va_ro == 0x0117E05C0DE12345ULL, "vmo shared memory alias match");
    check(sys_vmo_unmap(va_ro, 8192) == OLIVE_OK && sys_vmo_unmap(va_rw, 8192) == OLIVE_OK, "vmo_unmap");
    check(sys_cap_close((u32)vmo_ro) == OLIVE_OK && sys_cap_close((u32)vmo) == OLIVE_OK, "close vmo");
    u_print("[INIT] PASS: VMO zero-copy shared memory + RO protection\n");

    u_print("\n[INIT] ALL RING-3 CHECKS PASSED - OLIVE MICROKERNEL READY\n");

    /* 6b. Automated Ring 3 crash-isolation self-test (#PF and #DE) */
    {
        u64 apps_sz = 0;
        if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, &apps_sz) == OLIVE_OK && apps_sz > 0) {
            i64 a_vmo = sys_vmo_create((usize)apps_sz);
            check(a_vmo > 0, "vmo_create apps selftest");
            u64 a_va = 0;
            check(sys_vmo_map((u32)a_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &a_va) == OLIVE_OK,
                  "vmo_map apps selftest");
            check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)a_va, (usize)apps_sz)
                      == (i64)apps_sz, "boot_mod_read apps selftest");

            const u64 args[2] = { 0xDEAD0001ULL, 0xDEAD0002ULL };
            const u32 want_vec[2] = { 14U, 0U };
            const i64 want_exit[2] = { -142, -128 };
            const char *names[2] = { "selftest-pf", "selftest-de" };

            for (int k = 0; k < 2; k++) {
                u32 cp = 0, ct = 0;
                u64 centry = 0;
                check(sys_proc_create(names[k], &cp) > 1 && cp > 0, "proc_create crash test");
                check(sys_proc_load_elf(cp, (const void *)a_va, (usize)apps_sz, &centry) == OLIVE_OK,
                      "proc_load_elf crash test");
                check(sys_proc_start(cp, centry, args[k], &ct) == OLIVE_OK, "proc_start crash test");
                i64 code = sys_thread_join(ct);
                OliveProcStatus pst;
                check(sys_proc_status(cp, &pst) == OLIVE_OK, "proc_status crash test");
                check(pst.crashed == 1 && pst.fault_vec == want_vec[k] && code == want_exit[k],
                      "crash isolation status mismatch");
                sys_cap_close(ct);
                sys_cap_close(cp);
            }
            sys_vmo_unmap(a_va, (usize)apps_sz);
            sys_cap_close((u32)a_vmo);
            u_print("[INIT] PASS: Ring 3 crash isolation (#PF=-142, #DE=-128, kernel intact)\n");
        }
    }

    /* 7. Create isolated IPC Channel pair connecting ramfs (PID 2) <-> shell (PID 3) */
    u32 fs_srv_ch = 0, fs_cli_ch = 0;
    check(sys_chan_create(&fs_srv_ch, &fs_cli_ch) == OLIVE_OK, "chan_create ramfs");

    /* Spawn isolated PID 2 ramfs.elf (write-only console, NO sysinfo!) */
    u64 ramfs_sz = 0;
    u32 ramfs_proc = 0, ramfs_thr = 0;
    if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_RAMFS, &ramfs_sz) == OLIVE_OK && ramfs_sz > 0) {
        i64 rf_vmo = sys_vmo_create((usize)ramfs_sz);
        check(rf_vmo > 0, "vmo_create ramfs");
        u64 rf_va = 0;
        check(sys_vmo_map((u32)rf_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &rf_va) == OLIVE_OK,
              "vmo_map ramfs");
        check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_RAMFS, (void *)rf_va, (usize)ramfs_sz)
                  == (i64)ramfs_sz, "boot_mod_read ramfs");

        i64 rpid = sys_proc_create("ramfs", &ramfs_proc);
        check(rpid > 1 && ramfs_proc > 0, "proc_create ramfs");
        u64 rf_entry = 0;
        check(sys_proc_load_elf(ramfs_proc, (const void *)rf_va, (usize)ramfs_sz, &rf_entry) == OLIVE_OK,
              "proc_load_elf ramfs");
        /* Strict least privilege: write-only console + ramfs channel end, NO console read, NO sysinfo */
        check(sys_proc_grant_cap(ramfs_proc, INIT_CAP_CONSOLE, INIT_CAP_CONSOLE,
                                 RIGHT_WRITE) == OLIVE_OK,
              "grant write-only console to ramfs");
        check(sys_proc_grant_cap(ramfs_proc, fs_srv_ch, INIT_CAP_RAMFS,
                                 RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
              "grant channel end to ramfs");
        check(sys_proc_start(ramfs_proc, rf_entry, 0, &ramfs_thr) == OLIVE_OK, "proc_start ramfs");
        sys_vmo_unmap(rf_va, (usize)ramfs_sz);
        sys_cap_close((u32)rf_vmo);
        sys_cap_close(fs_srv_ch);
        u_print("[INIT] Spawned isolated Ring 3 ramfs (pid=");
        u_print_u64((u64)rpid);
        u_print(")\n");

        /* 7a. Automated multi-process RAMFS caller identity & mode 0600 isolation self-test */
        u64 apps_sz = 0;
        if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, &apps_sz) == OLIVE_OK && apps_sz > 0) {
            const char *wifi_secret = "3\t1\tOliveTestNet\tSUPER_SECRET_WIFI_PASS_9482\n";
            const char *gen_secret  = "PRIVATE_NON_WIFI_SECRET_7711\n";
            check(init_ramfs_write_mode(fs_cli_ch, "etc/wifi.conf", wifi_secret, 0600),
                  "ramfs write_mode etc/wifi.conf 0600");
            check(init_ramfs_write_mode(fs_cli_ch, "tmp/secret0600.txt", gen_secret, 0600),
                  "ramfs write_mode tmp/secret0600.txt 0600");

            char owner_buf[128];
            i64 on = init_ramfs_read(fs_cli_ch, "etc/wifi.conf", owner_buf, sizeof(owner_buf));
            check(on == (i64)u_strlen(wifi_secret) && u_strcmp(owner_buf, wifi_secret) == 0,
                  "owner can read etc/wifi.conf");
            for (usize zi = 0; zi < sizeof(owner_buf); zi++) ((volatile char *)owner_buf)[zi] = 0;

            i64 a_vmo = sys_vmo_create((usize)apps_sz);
            check(a_vmo > 0, "vmo_create apps ramfs test");
            u64 a_va = 0;
            check(sys_vmo_map((u32)a_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &a_va) == OLIVE_OK,
                  "vmo_map apps ramfs test");
            check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)a_va, (usize)apps_sz)
                      == (i64)apps_sz, "boot_mod_read apps ramfs test");

            u32 cp = 0, ct = 0;
            u64 centry = 0;
            check(sys_proc_create("selftest-ramfs", &cp) > 1 && cp > 0, "proc_create selftest-ramfs");
            check(sys_proc_load_elf(cp, (const void *)a_va, (usize)apps_sz, &centry) == OLIVE_OK,
                  "proc_load_elf selftest-ramfs");
            check(sys_proc_grant_cap(cp, INIT_CAP_CONSOLE, INIT_CAP_CONSOLE,
                                     RIGHT_WRITE) == OLIVE_OK,
                  "grant write-only console to selftest-ramfs");
            check(sys_proc_grant_cap(cp, fs_cli_ch, INIT_CAP_RAMFS,
                                     RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
                  "grant ramfs channel to selftest-ramfs");
            check(sys_proc_start(cp, centry, APP_ARG_SELFTEST_RAMFS, &ct) == OLIVE_OK,
                  "proc_start selftest-ramfs");
            i64 code = sys_thread_join(ct);
            sys_cap_close(ct);
            sys_cap_close(cp);
            sys_vmo_unmap(a_va, (usize)apps_sz);
            sys_cap_close((u32)a_vmo);
            if (code != 0) {
                u_print("[INIT] FAIL: selftest-ramfs exited with code ");
                u_print_u64((u64)(code < 0 ? -code : code));
                u_print("\n");
                sys_exit(1);
            }

            /* Owner confirms etc/wifi.conf is untouched, then cleans up both test files */
            on = init_ramfs_read(fs_cli_ch, "etc/wifi.conf", owner_buf, sizeof(owner_buf));
            check(on == (i64)u_strlen(wifi_secret) && u_strcmp(owner_buf, wifi_secret) == 0,
                  "etc/wifi.conf intact after unrelated process attempts");
            for (usize zi = 0; zi < sizeof(owner_buf); zi++) ((volatile char *)owner_buf)[zi] = 0;
            check(init_ramfs_remove(fs_cli_ch, "etc/wifi.conf"), "cleanup etc/wifi.conf");
            check(init_ramfs_remove(fs_cli_ch, "tmp/secret0600.txt"), "cleanup tmp/secret0600.txt");
            u_print("[INIT] PASS: RAMFS caller identity & mode 0600 isolation (unrelated process denied)\n");

            /* 7a-ec. Isolated child with exact shell.elf rights (no RIGHT_EC_CONFIG) */
            i64 e_vmo = sys_vmo_create((usize)apps_sz);
            check(e_vmo > 0, "vmo_create apps ec test");
            u64 e_va = 0;
            check(sys_vmo_map((u32)e_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &e_va) == OLIVE_OK,
                  "vmo_map apps ec test");
            check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)e_va, (usize)apps_sz)
                      == (i64)apps_sz, "boot_mod_read apps ec test");
            u32 ep = 0, et = 0;
            u64 eentry = 0;
            check(sys_proc_create("selftest-ec", &ep) > 1 && ep > 0, "proc_create selftest-ec");
            check(sys_proc_load_elf(ep, (const void *)e_va, (usize)apps_sz, &eentry) == OLIVE_OK,
                  "proc_load_elf selftest-ec");
            check(sys_proc_grant_cap(ep, INIT_CAP_CONSOLE, APP_CAP_CONSOLE,
                                     RIGHT_WRITE) == OLIVE_OK,
                  "grant write-only console to selftest-ec");
            check(sys_proc_grant_cap(ep, INIT_CAP_SYSINFO, APP_CAP_SYSINFO,
                                     RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE) == OLIVE_OK,
                  "grant shell-level sysinfo to selftest-ec");
            check(sys_proc_start(ep, eentry, APP_ARG_SELFTEST_EC, &et) == OLIVE_OK,
                  "proc_start selftest-ec");
            i64 ecode = sys_thread_join(et);
            sys_cap_close(et);
            sys_cap_close(ep);
            sys_vmo_unmap(e_va, (usize)apps_sz);
            sys_cap_close((u32)e_vmo);
            if (ecode != 0) {
                u_print("[INIT] FAIL: selftest-ec exited with code ");
                u_print_u64((u64)(ecode < 0 ? -ecode : ecode));
                u_print("\n");
                sys_exit(1);
            }
            u_print("[INIT] PASS: Shell-privilege child refused EC port/BAR/MCFG/re-registration\n");
        }
    }

    /* 7b. Create isolated IPC Channel pair connecting netd (PID 4) <-> desktop/shell */
    u32 net_srv_ch = 0, net_cli_ch = 0;
    u32 netd_proc = 0, netd_thr = 0;
    bool has_netd = false;
    check(sys_chan_create(&net_srv_ch, &net_cli_ch) == OLIVE_OK, "chan_create netd");
    u64 netd_sz = 0;
    if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_NETD, &netd_sz) == OLIVE_OK && netd_sz > 0) {
        i64 n_vmo = sys_vmo_create((usize)netd_sz);
        check(n_vmo > 0, "vmo_create netd");
        u64 n_va = 0;
        check(sys_vmo_map((u32)n_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &n_va) == OLIVE_OK,
              "vmo_map netd");
        check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_NETD, (void *)n_va, (usize)netd_sz)
                  == (i64)netd_sz, "boot_mod_read netd");
        i64 npid = sys_proc_create("netd", &netd_proc);
        check(npid > 1 && netd_proc > 0, "proc_create netd");
        u64 n_entry = 0;
        check(sys_proc_load_elf(netd_proc, (const void *)n_va, (usize)netd_sz, &n_entry) == OLIVE_OK,
              "proc_load_elf netd");
        check(sys_proc_grant_cap(netd_proc, INIT_CAP_CONSOLE, INIT_CAP_CONSOLE,
                                 RIGHT_WRITE) == OLIVE_OK, "grant console to netd");
        check(sys_proc_grant_cap(netd_proc, INIT_CAP_SYSINFO, INIT_CAP_SYSINFO,
                                 RIGHT_READ | RIGHT_SEND | RIGHT_RECV) == OLIVE_OK, "grant sysinfo to netd");
        check(sys_proc_grant_cap(netd_proc, net_srv_ch, INIT_CAP_NETD,
                                 RIGHT_SEND | RIGHT_RECV) == OLIVE_OK, "grant net channel to netd");
        check(sys_proc_start(netd_proc, n_entry, 0, &netd_thr) == OLIVE_OK, "proc_start netd");
        sys_vmo_unmap(n_va, (usize)netd_sz);
        sys_cap_close((u32)n_vmo);
        sys_cap_close(net_srv_ch);
        has_netd = true;
        u_print("[INIT] Spawned isolated Ring 3 netd (pid=");
        u_print_u64((u64)npid);
        u_print(")\n");
    }

    /* 8. Spawn isolated PID 3 desktop.elf (GUI) when framebuffer >= 640x480, else shell.elf */
    u64 gui_sz = 0;
    bool launched_gui = false;
    if (si.fb_width >= 640 && si.fb_height >= 480 &&
        sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_DESKTOP, &gui_sz) == OLIVE_OK && gui_sz > 0) {
        i64 g_vmo = sys_vmo_create((usize)gui_sz);
        check(g_vmo > 0, "vmo_create desktop");
        u64 g_va = 0;
        check(sys_vmo_map((u32)g_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_va) == OLIVE_OK,
              "vmo_map desktop");
        check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_DESKTOP, (void *)g_va, (usize)gui_sz)
                  == (i64)gui_sz, "boot_mod_read desktop");

        u32 g_proc = 0;
        i64 gpid = sys_proc_create("desktop", &g_proc);
        check(gpid > 1 && g_proc > 0, "proc_create desktop");
        u64 g_entry = 0;
        check(sys_proc_load_elf(g_proc, (const void *)g_va, (usize)gui_sz, &g_entry) == OLIVE_OK,
              "proc_load_elf desktop");
        check(sys_proc_grant_cap(g_proc, INIT_CAP_CONSOLE, INIT_CAP_CONSOLE,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE | RIGHT_GRANT) == OLIVE_OK,
              "grant console to desktop");
        check(sys_proc_grant_cap(g_proc, INIT_CAP_SYSINFO, INIT_CAP_SYSINFO,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_MAP | RIGHT_DUPLICATE | RIGHT_GRANT) == OLIVE_OK,
              "grant sysinfo to desktop");
        check(sys_proc_grant_cap(g_proc, fs_cli_ch, INIT_CAP_RAMFS,
                                 RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
              "grant ramfs channel to desktop");
        check(init_ramfs_set_broker(fs_cli_ch, (u32)gpid), "register desktop as ramfs broker");
        sys_cap_close(fs_cli_ch);
        if (has_netd) {
            check(sys_proc_grant_cap(g_proc, net_cli_ch, INIT_CAP_NETD,
                                     RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
                  "grant netd channel to desktop");
            sys_cap_close(net_cli_ch);
        }

        u32 g_thr = 0;
        check(sys_proc_start(g_proc, g_entry, 0, &g_thr) == OLIVE_OK, "proc_start desktop");
        sys_vmo_unmap(g_va, (usize)gui_sz);
        sys_cap_close((u32)g_vmo);

        u_print("[INIT] Spawned isolated Ring 3 desktop (pid=");
        u_print_u64((u64)gpid);
        u_print(")\n");
        launched_gui = true;
        sys_thread_join(g_thr);
        sys_cap_close(g_thr);
        sys_cap_close(g_proc);
    }

    /* Fallback: Spawn isolated PID 3 shell.elf (text console mode) */
    u64 shell_sz = 0;
    if (!launched_gui &&
        sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_SHELL, &shell_sz) == OLIVE_OK && shell_sz > 0) {
        i64 sh_vmo = sys_vmo_create((usize)shell_sz);
        check(sh_vmo > 0, "vmo_create shell");
        u64 sh_va = 0;
        check(sys_vmo_map((u32)sh_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &sh_va) == OLIVE_OK,
              "vmo_map shell");
        check(sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_SHELL, (void *)sh_va, (usize)shell_sz)
                  == (i64)shell_sz, "boot_mod_read shell");

        u32 sh_proc = 0;
        i64 pid = sys_proc_create("shell", &sh_proc);
        check(pid > 1 && sh_proc > 0, "proc_create shell");
        u64 sh_entry = 0;
        check(sys_proc_load_elf(sh_proc, (const void *)sh_va, (usize)shell_sz, &sh_entry) == OLIVE_OK,
              "proc_load_elf shell");
        check(sys_proc_grant_cap(sh_proc, INIT_CAP_CONSOLE, INIT_CAP_CONSOLE,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE) == OLIVE_OK,
              "grant console to shell");
        check(sys_proc_grant_cap(sh_proc, INIT_CAP_SYSINFO, INIT_CAP_SYSINFO,
                                 RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE) == OLIVE_OK,
              "grant sysinfo to shell");
        check(sys_proc_grant_cap(sh_proc, fs_cli_ch, INIT_CAP_RAMFS,
                                 RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
              "grant ramfs channel to shell");
        sys_cap_close(fs_cli_ch);
        if (has_netd) {
            check(sys_proc_grant_cap(sh_proc, net_cli_ch, INIT_CAP_NETD,
                                     RIGHT_SEND | RIGHT_RECV) == OLIVE_OK,
                  "grant netd channel to shell");
            sys_cap_close(net_cli_ch);
        }

        u32 sh_thr = 0;
        check(sys_proc_start(sh_proc, sh_entry, 0, &sh_thr) == OLIVE_OK, "proc_start shell");
        sys_vmo_unmap(sh_va, (usize)shell_sz);
        sys_cap_close((u32)sh_vmo);

        u_print("[INIT] Spawned isolated Ring 3 shell (pid=");
        u_print_u64((u64)pid);
        u_print(")\n");
        sys_thread_join(sh_thr);
        sys_cap_close(sh_thr);
        sys_cap_close(sh_proc);
    }

    reap_service(&netd_proc, &netd_thr, "netd");
    reap_service(&ramfs_proc, &ramfs_thr, "ramfs");

    for (;;) {
        sys_sleep_ms(1000);
    }
}
