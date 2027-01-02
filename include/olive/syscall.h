#pragma once

#include <olive/types.h>
#include <olive/time_tz.h>

/* Error codes (negative i64 returned in rax) */
#define OLIVE_OK            0
#define OLIVE_ERR_INVAL    (-1)
#define OLIVE_ERR_BADCAP   (-2)
#define OLIVE_ERR_ACCESS   (-3)
#define OLIVE_ERR_NOMEM    (-4)
#define OLIVE_ERR_AGAIN    (-5)
#define OLIVE_ERR_FULL     (-6)
#define OLIVE_ERR_EMPTY    (-7)
#define OLIVE_ERR_CLOSED   (-8)
#define OLIVE_ERR_NOSYS    (-9)
#define OLIVE_ERR_FAULT    (-10)
#define OLIVE_ERR_NOTFOUND (-11)
#define OLIVE_ERR_BUSY     (-12)

/* Capability object types */
typedef enum {
    CAP_NONE         = 0,
    CAP_CONSOLE      = 1,
    CAP_SYSINFO      = 2,
    CAP_THREAD       = 3,
    CAP_PROCESS      = 4,
    CAP_ENDPOINT     = 5,
    CAP_CHANNEL      = 6,
    CAP_NOTIFICATION = 7,
    CAP_VMO          = 8,
    CAP_IRQ          = 9,
    CAP_MMIO         = 10,
} OliveCapType;

/* Capability rights bitmask */
#define RIGHT_READ      (1U << 0)
#define RIGHT_WRITE     (1U << 1)
#define RIGHT_EXEC      (1U << 2)
#define RIGHT_SEND      (1U << 3)
#define RIGHT_RECV      (1U << 4)
#define RIGHT_GRANT     (1U << 5)
#define RIGHT_DUPLICATE (1U << 6)
#define RIGHT_SIGNAL    (1U << 7)
#define RIGHT_WAIT      (1U << 8)
#define RIGHT_MAP       (1U << 9)
#define RIGHT_MMIO      (1U << 10)
#define RIGHT_EC_CONFIG (1U << 11)
#define RIGHT_ALL       0x0FFFU

/* Well-known initial capabilities installed in the root init process */
#define INIT_CAP_CONSOLE  1
#define INIT_CAP_SYSINFO  2
#define INIT_CAP_SELF     3

/* Syscall numbers */
#define SYS_DEBUG_WRITE    0   /* (cap_console, buf, len) -> bytes written */
#define SYS_YIELD          1   /* () -> 0 */
#define SYS_SLEEP_MS       2   /* (ms) -> 0 */
#define SYS_EXIT           3   /* (code) -> noreturn */
#define SYS_GET_TIME_NS    4   /* () -> monotonic ns */
#define SYS_SYSINFO        5   /* (cap_sysinfo, OliveSysInfo *out) -> 0 */

#define SYS_CAP_DUP        10  /* (src_cap, rights_mask) -> new_cap */
#define SYS_CAP_CLOSE      11  /* (cap) -> 0 */
#define SYS_CAP_STAT       12  /* (cap, OliveCapStat *out) -> 0 */

#define SYS_CHAN_CREATE    20  /* (u32 *cap_a_out, u32 *cap_b_out) -> 0 */
#define SYS_CHAN_SEND      21  /* (cap, const OliveMsg *msg) -> 0 */
#define SYS_CHAN_RECV      22  /* (cap, OliveMsg *out) -> 0 */
#define SYS_CHAN_TRY_RECV  23  /* (cap, OliveMsg *out) -> 0 | AGAIN | CLOSED */

#define SYS_NOTIFY_CREATE  30  /* () -> cap */
#define SYS_NOTIFY_SIGNAL  31  /* (cap, u64 bits) -> 0 */
#define SYS_NOTIFY_WAIT    32  /* (cap, u64 *bits_out) -> 0 */

#define SYS_EP_CREATE      40  /* () -> cap */
#define SYS_EP_CALL        41  /* (cap, const OliveIpcMsg *req, OliveIpcMsg *resp) -> 0 */
#define SYS_EP_RECV        42  /* (cap, OliveIpcMsg *out) -> 0 */
#define SYS_EP_REPLY       43  /* (cap, const OliveIpcMsg *resp) -> 0 */

#define SYS_VMO_CREATE     50  /* (size_bytes) -> cap */
#define SYS_VMO_MAP        51  /* (cap, u64 hint_va, u64 prot_flags, u64 *out_va) -> 0 */
#define SYS_VMO_UNMAP      52  /* (va, size_bytes) -> 0 */

#define SYS_THREAD_CREATE  60  /* (entry_va, stack_top_va, arg, u32 *cap_out) -> 0 */
#define SYS_THREAD_JOIN    61  /* (cap) -> exit_code */
#define SYS_THREAD_ID      62  /* () -> tid */

#define SYS_PROC_KILL      63  /* (proc_cap, i64 exit_code) -> 0 */
#define SYS_PROC_STATUS    64  /* (proc_cap, OliveProcStatus *out) -> 0 */
#define SYS_PROC_CREATE    65  /* (name, u32 *proc_cap_out) -> pid */
#define SYS_PROC_LOAD_ELF  66  /* (proc_cap, elf_buf, elf_len, u64 *entry_out) -> 0 */
#define SYS_PROC_START     67  /* (proc_cap, entry_va, arg, u32 *thr_cap_out) -> 0 */
#define SYS_PROC_GRANT_CAP 68  /* (proc_cap, src_cap, dst_slot, rights_mask) -> 0 */
#define SYS_BOOT_MOD_INFO  69  /* (cap_sysinfo, idx, u64 *size_out) -> 0; SYS_BOOT_MOD_READ copies */

#define SYS_CONSOLE_READ   70  /* (cap_console, buf, max_len) -> bytes read */
#define SYS_CONSOLE_CLEAR  71  /* (cap_console) -> 0 */
#define SYS_DIAG_TEXT      72  /* (cap_sysinfo, kind, buf, max_len) -> bytes written */
#define SYS_REBOOT         73  /* (cap_sysinfo) -> noreturn */
#define SYS_BOOT_MOD_READ  74  /* (cap_sysinfo, idx, buf, max_len) -> bytes copied */
#define SYS_IRQ_BIND       75  /* (cap_sysinfo, gsi, vector, notify_cap, bit) -> irq_cap */
#define SYS_IRQ_ACK        76  /* (irq_cap) -> 0 */
#define SYS_POWEROFF       77  /* (cap_sysinfo) -> noreturn */
#define SYS_MMIO_CREATE    78  /* (cap_sysinfo, phys_addr, size_bytes) -> mmio_cap */
#define SYS_MMIO_MAP       79  /* (mmio_cap, hint_va, u64 *out_va) -> 0 */
#define SYS_FB_MAP         80  /* (cap_sysinfo, OliveFbMapInfo *out) -> 0 */
#define SYS_FB_SET_GUI     81  /* (cap_sysinfo, u64 enable) -> 0 */
#define SYS_INPUT_POLL     82  /* (cap_console, OliveInputEvent *out, max_cnt, timeout_ms) -> count */
#define SYS_NET_INFO       83  /* (cap_sysinfo, OliveNetInfo *out) -> 0 */
#define SYS_NET_TX         84  /* (cap_sysinfo, const u8 *frame, len) -> bytes sent */
#define SYS_NET_RX         85  /* (cap_sysinfo, u8 *frame, max_len, timeout_ms) -> bytes read */
#define SYS_ENTROPY        86  /* (u8 *buf, len) -> bytes written */
#define SYS_WIFI_CTL       87  /* (cap_sysinfo, OliveWifiCtl *ctl) -> 0 or err */
#define SYS_GPU_INFO       88  /* (cap_sysinfo, OliveGpuInfo *out) -> 0 */
#define SYS_GPU_CTL        89  /* (cap_sysinfo, op, arg1, arg2) -> 0 or err */
#define SYS_AUDIO_INFO     90  /* (cap_sysinfo, OliveAudioInfo *out) -> 0 */
#define SYS_AUDIO_CTL      91  /* (cap_sysinfo, op, arg1, arg2) -> 0 or err */
#define SYS_STORAGE_INFO   92  /* (cap_sysinfo, OliveStorageInfo *out) -> 0 */
#define SYS_STORAGE_CTL    93  /* (cap_sysinfo, op, req_ptr) -> count/bytes or err */
#define SYS_ACPI_INFO      94  /* (cap_sysinfo, OliveAcpiInfo *out) -> 0 */
#define SYS_ACPI_CTL       95  /* (cap_sysinfo, op, arg1, arg2) -> bytes/0 or err */
#define SYS_GET_WALL_TIME  96  /* () -> Unix epoch seconds (UTC), or 0 if unavailable */
#define SYS_WATCHDOG_PET   97  /* (cap_sysinfo, timeout_ms) -> 0 */
#define SYS_TIME_CTL       98  /* (cap_sysinfo, op, arg_ptr_or_val) -> 0 or err */

#define SYS_MAX            99

/* Time control ops for SYS_TIME_CTL */
#define OLIVE_TIME_OP_GET_INFO 0U /* arg = OliveTimeInfo *out (read-only, open to all procs) */
#define OLIVE_TIME_OP_SET_TZ   1U /* arg = const char *tz_spec (requires CAP_SYSINFO RIGHT_WRITE) */
#define OLIVE_TIME_OP_SET_WALL 2U /* arg = u64 unix_sec UTC (requires CAP_SYSINFO RIGHT_WRITE) */

/* Diagnostic snapshot kinds for SYS_DIAG_TEXT */
#define OLIVE_DIAG_KLOG    0
#define OLIVE_DIAG_PCI     1
#define OLIVE_DIAG_USB     2
#define OLIVE_DIAG_PROCS   3
#define OLIVE_DIAG_CPUS    4
#define OLIVE_DIAG_CAPS    5
#define OLIVE_DIAG_INPUT   6
#define OLIVE_DIAG_NET       7
#define OLIVE_DIAG_WIFI_SCAN 8
#define OLIVE_DIAG_GPU       9
#define OLIVE_DIAG_AUDIO     10
#define OLIVE_DIAG_STORAGE   11
#define OLIVE_DIAG_ACPI      12
#define OLIVE_DIAG_BOOTLOG   13

/* SYS_REBOOT modes (a1) */
#define OLIVE_REBOOT_NORMAL       0U
#define OLIVE_REBOOT_SAVELOG      1U
#define OLIVE_REBOOT_TEST_PANIC   2U
#define OLIVE_REBOOT_TEST_CORRUPT 3U
#define OLIVE_REBOOT_TEST_PARTIAL        4U
#define OLIVE_REBOOT_TEST_DESKTOP_FREEZE 5U

/* Boot module indices */
#define OLIVE_MOD_SHELL      0
#define OLIVE_MOD_RAMFS      1
#define OLIVE_MOD_DESKTOP    2
#define OLIVE_MOD_NETD       3
#define OLIVE_MOD_WALLPAPERS 4
#define OLIVE_MOD_APPS       5
#define OLIVE_MOD_KERNEL     6
#define OLIVE_MOD_INIT       7
#define OLIVE_MOD_RTW_FW     8
#define OLIVE_MOD_BOOTX64    9
#define OLIVE_MOD_BUILDID    10
#define OLIVE_MOD_COUNT      11

/* VMO map protection flags */
#define VMO_PROT_READ   (1ULL << 0)
#define VMO_PROT_WRITE  (1ULL << 1)
#define VMO_PROT_EXEC   (1ULL << 2)

#define OLIVE_MSG_MAX_DATA 64
#define OLIVE_MSG_MAX_CAPS 4

typedef struct {
    u64 tag;
    u32 data_len;
    u32 cap_count;
    u8  data[OLIVE_MSG_MAX_DATA];
    u32 caps[OLIVE_MSG_MAX_CAPS];
    u32 sender_pid;
    u32 _reserved;
} OliveMsg;

_Static_assert(sizeof(OliveMsg) == 104, "OliveMsg must be 104 bytes");

typedef struct {
    u64 tag;
    u64 words[4];
} OliveIpcMsg;

typedef struct {
    u32 type;   /* OliveCapType */
    u32 rights;
    u32 refcount;
    u32 size_bytes;
} OliveCapStat;

typedef struct {
    char cpu_vendor[16];
    char cpu_brand[52];
    u32  cpu_count;
    u32  bsp_apic_id;
    u64  total_mem_bytes;
    u64  free_mem_bytes;
    u64  timer_freq_hz;
    u64  tsc_freq_hz;
    u32  fb_width;
    u32  fb_height;
    u32  fb_format;
    u32  features;
} OliveSysInfo;

typedef struct {
    u32 pid;
    u32 alive;
    u32 crashed;
    u32 fault_vec;
    i64 exit_code;
    u64 fault_rip;
    u64 fault_cr2;
} OliveProcStatus;

#define OLIVE_FEAT_X2APIC       (1U << 0)
#define OLIVE_FEAT_TSC_DEADLINE (1U << 1)
#define OLIVE_FEAT_INV_TSC      (1U << 2)
#define OLIVE_FEAT_SMEP         (1U << 3)
#define OLIVE_FEAT_SMAP         (1U << 4)
#define OLIVE_FEAT_AVX2         (1U << 5)
#define OLIVE_FEAT_FSGSBASE     (1U << 6)
#define OLIVE_FEAT_HPET         (1U << 7)
#define OLIVE_FEAT_HYPERVISOR   (1U << 8)
