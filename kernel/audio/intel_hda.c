#include "intel_hda.h"
#include <olive/syscall.h>
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "time/timer.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "console/kprintf.h"
#include "lib/string.h"

/* HDA Controller Registers */
#define HDA_REG_GCAP       0x00  /* u16 */
#define HDA_REG_GCTL       0x08  /* u32 */
#define HDA_REG_STATESTS   0x0E  /* u16 */
#define HDA_REG_LLCH       0x14  /* u32 */
#define HDA_REG_INTCTL     0x20  /* u32 */
#define HDA_REG_SSYNC      0x38  /* u32 */

#define HDA_REG_CORBLBASE  0x40
#define HDA_REG_CORBUBASE  0x44
#define HDA_REG_CORBWP     0x48  /* u16 */
#define HDA_REG_CORBRP     0x4A  /* u16 */
#define HDA_REG_CORBCTL    0x4C  /* u8 */
#define HDA_REG_CORBSIZE   0x4E  /* u8 */

#define HDA_REG_RIRBLBASE  0x50
#define HDA_REG_RIRBUBASE  0x54
#define HDA_REG_RIRBWP     0x58  /* u16 */
#define HDA_REG_RINTCNT    0x5A  /* u16 */
#define HDA_REG_RIRBCTL    0x5C  /* u8 */
#define HDA_REG_RIRBSTS    0x5D  /* u8 */
#define HDA_REG_RIRBSIZE   0x5E  /* u8 */

#define HDA_REG_DPLBASE    0x70
#define HDA_REG_DPUBASE    0x74

/* Stream Descriptor offsets */
#define HDA_SD_CTL         0x00  /* u32 */
#define HDA_SD_STS         0x03  /* u8 */
#define HDA_SD_LPIB        0x04  /* u32 */
#define HDA_SD_CBL         0x08  /* u32 */
#define HDA_SD_LVI         0x0C  /* u16 */
#define HDA_SD_FMT         0x12  /* u16 */
#define HDA_SD_BDPL        0x18  /* u32 */
#define HDA_SD_BDPU        0x1C  /* u32 */

/* Intel PCH PCI config registers */
#define HDA_PCI_TCSEL      0x44
#define HDA_PCI_CGCTL      0x48
#define HDA_CGCTL_MISCBDCGE (1U << 6)

/* Audio format: 48 kHz, 16-bit signed LE, 2 channels (stereo) */
#define HDA_SAMPLE_RATE    48000U
#define HDA_CHANNELS       2U
#define HDA_BITS           16U
#define HDA_FMT_48K_16_2   0x0011U

/* DMA Ring: 4 BDL entries x 4096 bytes = 16384 bytes = 4096 stereo frames */
#define HDA_BDL_ENTRIES    4U
#define HDA_BUF_BYTES      (HDA_BDL_ENTRIES * PAGE_SIZE)
#define HDA_BUF_FRAMES     (HDA_BUF_BYTES / 4U)
#define HDA_LEAD_FRAMES    1440U  /* ~30 ms ahead of LPIB */

/* Synthesizer & PCM FIFO */
#define HDA_MAX_VOICES     3
#define HDA_FIFO_BYTES     16384U
#define HDA_FIFO_FRAMES    (HDA_FIFO_BYTES / 4U)

/* HDA Verbs */
static inline u32 hda_make_verb(u8 cad, u8 nid, u32 verb_param) {
    return ((u32)(cad & 0x0FU) << 28) | ((u32)(nid & 0xFFU) << 20) | (verb_param & 0xFFFFFU);
}

static inline u32 hda_verb_amp_gain(bool is_out, bool is_in, u8 idx, bool mute, u8 gain) {
    u32 v = 0x30000U;
    if (is_out) v |= 0x8000U;
    if (is_in)  v |= 0x4000U;
    v |= 0x3000U; /* Left + Right */
    v |= ((u32)(idx & 0x0FU) << 8);
    if (mute) v |= 0x80U;
    v |= (u32)(gain & 0x7FU);
    return v;
}

typedef struct {
    u64 addr;
    u32 len;
    u32 ioc;
} PACKED HdaBdlEntry;

typedef struct {
    u8  nid;
    u8  type;
    u32 aw_cap;
    u32 pin_cap;
    u32 cfg_def;
    u32 out_amp_cap;
    u32 in_amp_cap;
    u8  conn[16];
    u8  conn_len;
} HdaWidget;

typedef struct {
    bool active;
    u32  phase;      /* 16.16 fixed-point index into 256-entry sine table */
    u32  phase_inc;  /* (freq * 256 * 65536) / 48000 */
    u32  frames_rem;
    u32  total_frames;
    u32  attack_frames;
    u32  release_frames;
    u32  delay_frames;
    u16  amp_q15;    /* 0..32767 */
} SynthVoice;

static struct {
    Spinlock lock;
    bool present;
    bool playing;
    bool muted;
    bool pm_saved_muted;
    bool pm_suspended;
    bool dsp_bypassed;
    bool eapd_set;
    u32  volume_pct;

    u16  vendor_id;
    u16  device_id;
    u8   bus, dev, func;
    char ctrl_name[48];
    char codec_name[48];

    volatile u8 *mmio;
    volatile u8 *sd;
    usize map_sz;
    u8   iss;
    u8   oss;

    u64  corb_phys;
    volatile u32 *corb;
    u32  corb_entries;
    u16  corb_wp;

    u64  rirb_phys;
    volatile u64 *rirb;
    u32  rirb_entries;
    u16  rirb_rp;

    u32  verb_ok;
    u32  verb_fail;

    u8   codec_addr;
    u16  codec_vid;
    u16  codec_pid;
    u8   primary_dac;
    u8   primary_pin;
    u8   out_pin_count;
    u8   dac_nids[4];
    u8   dac_steps[4];
    u8   dac_count;

    u64  bdl_phys;
    HdaBdlEntry *bdl;
    u64  buf_phys[HDA_BDL_ENTRIES];
    i16 *buf_virt[HDA_BDL_ENTRIES];

    u32  wr_frame;
    u32  last_lpib;
    u32  frames_played;

    SynthVoice voices[HDA_MAX_VOICES];
    i16  fifo[HDA_FIFO_FRAMES * 2U];
    u32  fifo_rd;
    u32  fifo_wr;
    u32  fifo_cnt;
} g_hda;

/* 256-entry full-period Q15 sine lookup table (strictly integer, no FPU) */
static const i16 g_sin_q15[256] = {
       0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
    6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
   12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
   18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
   23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
   27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
   30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
   32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
   32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
   32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571,
   30273, 29956, 29621, 29268, 28898, 28510, 28105, 27683,
   27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
   23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868,
   18204, 17530, 16846, 16151, 15446, 14732, 14010, 13279,
   12539, 11793, 11039, 10278,  9512,  8739,  7962,  7179,
    6393,  5602,  4808,  4011,  3212,  2410,  1608,   804,
       0,  -804, -1608, -2410, -3212, -4011, -4808, -5602,
   -6393, -7179, -7962, -8739, -9512,-10278,-11039,-11793,
  -12539,-13279,-14010,-14732,-15446,-16151,-16846,-17530,
  -18204,-18868,-19519,-20159,-20787,-21403,-22005,-22594,
  -23170,-23731,-24279,-24811,-25329,-25832,-26319,-26790,
  -27245,-27683,-28105,-28510,-28898,-29268,-29621,-29956,
  -30273,-30571,-30852,-31113,-31356,-31580,-31785,-31971,
  -32137,-32285,-32412,-32521,-32609,-32678,-32728,-32757,
  -32767,-32757,-32728,-32678,-32609,-32521,-32412,-32285,
  -32137,-31971,-31785,-31580,-31356,-31113,-30852,-30571,
  -30273,-29956,-29621,-29268,-28898,-28510,-28105,-27683,
  -27245,-26790,-26319,-25832,-25329,-24811,-24279,-23731,
  -23170,-22594,-22005,-21403,-20787,-20159,-19519,-18868,
  -18204,-17530,-16846,-16151,-15446,-14732,-14010,-13279,
  -12539,-11793,-11039,-10278, -9512, -8739, -7962, -7179,
   -6393, -5602, -4808, -4011, -3212, -2410, -1608,  -804,
};

static inline u8   r8 (volatile u8 *b, usize off) { return *(volatile u8 *)(b + off); }
static inline u16  r16(volatile u8 *b, usize off) { return *(volatile u16 *)(b + off); }
static inline u32  r32(volatile u8 *b, usize off) { return *(volatile u32 *)(b + off); }
static inline void w8 (volatile u8 *b, usize off, u8 v)  { *(volatile u8 *)(b + off) = v; }
static inline void w16(volatile u8 *b, usize off, u16 v) { *(volatile u16 *)(b + off) = v; }
static inline void w32(volatile u8 *b, usize off, u32 v) { *(volatile u32 *)(b + off) = v; }

static void s_copy(char *dst, const char *src, usize cap) {
    usize i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static bool is_modern_intel_hda(u16 vid, u16 did) {
    if (vid != 0x8086U) return false;
    switch (did) {
    case 0x54C8U: case 0x51C8U: case 0xA0C8U: case 0x43C8U:
    case 0x9D70U: case 0x9D71U: case 0x9DC8U: case 0x02C8U:
    case 0x06C8U: case 0x51C9U: case 0x51CAU: case 0x7A50U:
    case 0x7AD0U:
        return true;
    default:
        return false;
    }
}

static const char *hda_ctrl_friendly(u16 vid, u16 did) {
    if (vid == 0x8086U) {
        if (did == 0x54C8U) return "Intel Alder Lake-N PCH HDA";
        if (did == 0x51C8U) return "Intel Alder Lake-P PCH HDA";
        if (did == 0x293EU) return "Intel ICH9 HD Audio (QEMU)";
        if (did == 0x2668U) return "Intel ICH6 HD Audio (QEMU)";
        return "Intel High Definition Audio";
    }
    return "High Definition Audio";
}

static const char *hda_codec_friendly(u16 vid, u16 pid) {
    if (vid == 0x10ECU) {
        if (pid == 0x0256U) return "Realtek ALC256";
        if (pid == 0x0294U) return "Realtek ALC294";
        if (pid == 0x0236U) return "Realtek ALC236";
        if (pid == 0x0269U) return "Realtek ALC269";
        if (pid == 0x0257U) return "Realtek ALC257";
        if (pid == 0x0245U) return "Realtek ALC245";
        return "Realtek ALC Codec";
    }
    if (vid == 0x1AF4U) {
        if (pid == 0x0021U || pid == 0x0022U) return "QEMU HDA Codec";
        return "VirtIO/QEMU Audio Codec";
    }
    if (vid == 0x8086U) {
        return "Intel Display Audio (HDMI/DP)";
    }
    return "Generic HDA Codec";
}

static Spinlock g_hda_verb_lock = SPINLOCK_INIT;

static bool hda_verb(u8 cad, u8 nid, u32 verb_param, u32 *resp_out) {
    u64 flags = spin_lock_irqsave(&g_hda_verb_lock);
    if (!g_hda.mmio || !g_hda.corb || !g_hda.rirb) {
        spin_unlock_irqrestore(&g_hda_verb_lock, flags);
        return false;
    }
    u16 next_wp = (u16)((g_hda.corb_wp + 1U) % g_hda.corb_entries);
    g_hda.corb[next_wp] = hda_make_verb(cad, nid, verb_param);
    g_hda.corb_wp = next_wp;
    __asm__ volatile("mfence" ::: "memory");
    w16(g_hda.mmio, HDA_REG_CORBWP, next_wp);

    u64 deadline = timer_now_ns() + 15000000ULL;
    while (timer_now_ns() < deadline) {
        u16 rirb_wp = (u16)(r16(g_hda.mmio, HDA_REG_RIRBWP) & 0x00FFU);
        while (g_hda.rirb_rp != rirb_wp) {
            g_hda.rirb_rp = (u16)((g_hda.rirb_rp + 1U) % g_hda.rirb_entries);
            __asm__ volatile("lfence" ::: "memory");
            u64 entry = g_hda.rirb[g_hda.rirb_rp];
            u32 resp = (u32)(entry & 0xFFFFFFFFULL);
            u32 ex = (u32)(entry >> 32);
            /* Skip unsolicited responses (bit 4 in RIRB response_ex) */
            if (ex & (1U << 4)) {
                w8(g_hda.mmio, HDA_REG_RIRBSTS, 0x05U);
                continue;
            }
            w8(g_hda.mmio, HDA_REG_RIRBSTS, 0x05U);
            if (resp_out) *resp_out = resp;
            g_hda.verb_ok++;
            spin_unlock_irqrestore(&g_hda_verb_lock, flags);
            return true;
        }
        timer_busy_wait_us(50);
    }
    g_hda.verb_fail++;
    spin_unlock_irqrestore(&g_hda_verb_lock, flags);
    return false;
}

static bool hda_get_param(u8 cad, u8 nid, u8 param_id, u32 *out) {
    return hda_verb(cad, nid, 0xF0000U | (u32)param_id, out);
}

static bool hda_corb_rirb_init(void) {
    /* Stop CORB and RIRB DMA */
    w8(g_hda.mmio, HDA_REG_CORBCTL, (u8)(r8(g_hda.mmio, HDA_REG_CORBCTL) & ~0x02U));
    w8(g_hda.mmio, HDA_REG_RIRBCTL, (u8)(r8(g_hda.mmio, HDA_REG_RIRBCTL) & ~0x02U));
    for (int i = 0; i < 100; i++) {
        if (!(r8(g_hda.mmio, HDA_REG_CORBCTL) & 0x02U) &&
            !(r8(g_hda.mmio, HDA_REG_RIRBCTL) & 0x02U)) break;
        timer_busy_wait_us(100);
    }

    u64 phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!phys) return false;
    g_hda.corb_phys = phys;
    g_hda.rirb_phys = phys + 0x800ULL;
    g_hda.corb = (u32 *)phys_to_virt(g_hda.corb_phys);
    g_hda.rirb = (u64 *)phys_to_virt(g_hda.rirb_phys);

    /* Choose CORB size */
    u8 csz = r8(g_hda.mmio, HDA_REG_CORBSIZE);
    u8 c_cap = (u8)((csz >> 4) & 0x0FU);
    if (c_cap & 0x04U) {
        g_hda.corb_entries = 256;
        w8(g_hda.mmio, HDA_REG_CORBSIZE, 0x02U);
    } else if (c_cap & 0x02U) {
        g_hda.corb_entries = 16;
        w8(g_hda.mmio, HDA_REG_CORBSIZE, 0x01U);
    } else {
        g_hda.corb_entries = 2;
        w8(g_hda.mmio, HDA_REG_CORBSIZE, 0x00U);
    }

    /* Choose RIRB size */
    u8 rsz = r8(g_hda.mmio, HDA_REG_RIRBSIZE);
    u8 r_cap = (u8)((rsz >> 4) & 0x0FU);
    if (r_cap & 0x04U) {
        g_hda.rirb_entries = 256;
        w8(g_hda.mmio, HDA_REG_RIRBSIZE, 0x02U);
    } else if (r_cap & 0x02U) {
        g_hda.rirb_entries = 16;
        w8(g_hda.mmio, HDA_REG_RIRBSIZE, 0x01U);
    } else {
        g_hda.rirb_entries = 2;
        w8(g_hda.mmio, HDA_REG_RIRBSIZE, 0x00U);
    }

    w32(g_hda.mmio, HDA_REG_CORBLBASE, (u32)(g_hda.corb_phys & 0xFFFFFFFFULL));
    w32(g_hda.mmio, HDA_REG_CORBUBASE, (u32)(g_hda.corb_phys >> 32));

    /* Reset CORB read pointer (bounded poll tolerates QEMU non-latching bit 15) */
    w16(g_hda.mmio, HDA_REG_CORBRP, 0x8000U);
    for (int i = 0; i < 10; i++) {
        if (r16(g_hda.mmio, HDA_REG_CORBRP) & 0x8000U) break;
        timer_busy_wait_us(100);
    }
    w16(g_hda.mmio, HDA_REG_CORBRP, 0x0000U);
    for (int i = 0; i < 20; i++) {
        if (!(r16(g_hda.mmio, HDA_REG_CORBRP) & 0x8000U)) break;
        timer_busy_wait_us(100);
    }
    w16(g_hda.mmio, HDA_REG_CORBWP, 0);
    g_hda.corb_wp = 0;

    w32(g_hda.mmio, HDA_REG_RIRBLBASE, (u32)(g_hda.rirb_phys & 0xFFFFFFFFULL));
    w32(g_hda.mmio, HDA_REG_RIRBUBASE, (u32)(g_hda.rirb_phys >> 32));
    w16(g_hda.mmio, HDA_REG_RIRBWP, 0x8000U);
    w16(g_hda.mmio, HDA_REG_RINTCNT, 0x00FFU);
    w8(g_hda.mmio, HDA_REG_RIRBSTS, 0x05U);
    g_hda.rirb_rp = 0;

    __asm__ volatile("mfence" ::: "memory");
    w8(g_hda.mmio, HDA_REG_CORBCTL, 0x02U);
    w8(g_hda.mmio, HDA_REG_RIRBCTL, 0x02U);
    timer_busy_wait_us(500);
    return true;
}

static void hda_parse_conn_list(u8 cad, HdaWidget *w) {
    u32 clen_reg = 0;
    if (!hda_get_param(cad, w->nid, 0x0E, &clen_reg)) return;
    bool long_form = (clen_reg & 0x80U) != 0;
    u32 n = clen_reg & 0x7FU;
    if (n == 0) return;

    u32 step = long_form ? 2U : 4U;
    for (u32 i = 0; i < n && w->conn_len < 16; i += step) {
        u32 entries = 0;
        if (!hda_verb(cad, w->nid, 0xF0200U | (i & 0xFFU), &entries)) break;
        for (u32 k = 0; k < step && (i + k) < n && w->conn_len < 16; k++) {
            u32 raw = long_form ? ((entries >> (k * 16U)) & 0xFFFFU)
                                : ((entries >> (k * 8U)) & 0xFFU);
            bool is_range = long_form ? ((raw & 0x8000U) != 0) : ((raw & 0x80U) != 0);
            u8 nid = (u8)(raw & (long_form ? 0x7FFFU : 0x7FU));
            if (is_range && w->conn_len > 0) {
                u32 prev = w->conn[w->conn_len - 1];
                if (prev < (u32)nid) {
                    for (u32 r = prev + 1U; r <= (u32)nid && w->conn_len < 16; r++) {
                        w->conn[w->conn_len++] = (u8)r;
                    }
                }
            } else {
                w->conn[w->conn_len++] = nid;
            }
        }
    }
}

static HdaWidget *find_widget(HdaWidget *ws, u32 cnt, u8 nid) {
    for (u32 i = 0; i < cnt; i++) {
        if (ws[i].nid == nid) return &ws[i];
    }
    return NULL;
}

static bool hda_trace_to_dac(HdaWidget *ws, u32 cnt, u8 nid, int depth,
                             u8 *path_nids, u8 *path_sel_idx, int *path_len) {
    if (depth >= 6) return false;
    HdaWidget *w = find_widget(ws, cnt, nid);
    if (!w) return false;
    path_nids[depth] = nid;
    if (w->type == 0U /* Audio Output / DAC */) {
        *path_len = depth + 1;
        return true;
    }
    if (w->type != 2U /* Mixer */ && w->type != 3U /* Selector */ && w->type != 4U /* Pin */) {
        return false;
    }
    for (u8 i = 0; i < w->conn_len; i++) {
        u8 next = w->conn[i];
        bool seen = false;
        for (int p = 0; p <= depth; p++) {
            if (path_nids[p] == next) { seen = true; break; }
        }
        if (seen) continue;
        path_sel_idx[depth] = i;
        if (hda_trace_to_dac(ws, cnt, next, depth + 1, path_nids, path_sel_idx, path_len)) {
            return true;
        }
    }
    return false;
}

static void hda_apply_hw_volume(void) {
    if (!g_hda.present || g_hda.dac_count == 0) return;
    for (u8 i = 0; i < g_hda.dac_count; i++) {
        u8 nid = g_hda.dac_nids[i];
        u8 steps = g_hda.dac_steps[i];
        u8 gain = steps ? (u8)((steps * g_hda.volume_pct) / 100U) : 0;
        if (gain > 0x7FU) gain = 0x7FU;
        hda_verb(g_hda.codec_addr, nid,
                 hda_verb_amp_gain(true, true, 0, g_hda.muted, gain), NULL);
    }
}

static bool hda_probe_codec_score(u8 cad, u8 *afg_out, u16 *vid_out, u16 *pid_out, int *score_out) {
    u32 id_reg = 0;
    if (!hda_get_param(cad, 0, 0x00, &id_reg) || id_reg == 0 || id_reg == 0xFFFFFFFFU) {
        return false;
    }
    u16 vid = (u16)(id_reg >> 16);
    u16 pid = (u16)(id_reg & 0xFFFFU);
    u32 sub = 0;
    if (!hda_get_param(cad, 0, 0x04, &sub)) return false;
    u8 fg_start = (u8)((sub >> 16) & 0xFFU);
    u8 fg_cnt = (u8)(sub & 0xFFU);

    u8 afg = 0;
    for (u8 i = 0; i < fg_cnt; i++) {
        u32 fgt = 0;
        if (hda_get_param(cad, (u8)(fg_start + i), 0x05, &fgt) && (fgt & 0xFFU) == 0x01U) {
            afg = (u8)(fg_start + i);
            break;
        }
    }
    if (afg == 0) return false;

    int score = 10;
    if (vid != 0x8086U) score += 100; /* Strongly prefer analog codecs over HDMI */

    u32 wsub = 0;
    if (hda_get_param(cad, afg, 0x04, &wsub)) {
        u8 ws = (u8)((wsub >> 16) & 0xFFU);
        u8 wc = (u8)(wsub & 0xFFU);
        if (wc > 64) wc = 64;
        for (u8 i = 0; i < wc; i++) {
            u8 nid = (u8)(ws + i);
            u32 aw = 0;
            if (!hda_get_param(cad, nid, 0x09, &aw)) continue;
            if (((aw >> 20) & 0x0FU) != 4U) continue; /* Pin Complex */
            u32 pc = 0;
            if (!hda_get_param(cad, nid, 0x0C, &pc) || !(pc & (1U << 4))) continue; /* Output capable */
            u32 cfg = 0;
            hda_verb(cad, nid, 0xF1C00U, &cfg);
            u8 conn = (u8)((cfg >> 30) & 0x03U);
            u8 def_dev = (u8)((cfg >> 20) & 0x0FU);
            if (conn == 1U) continue; /* Not connected */
            if (def_dev == 1U || def_dev == 2U || def_dev == 0U) score += 20;
        }
    }

    *afg_out = afg;
    *vid_out = vid;
    *pid_out = pid;
    *score_out = score;
    return true;
}

static bool hda_configure_codec(u8 cad, u8 afg, u16 vid, u16 pid) {
    g_hda.codec_addr = cad;
    g_hda.codec_vid = vid;
    g_hda.codec_pid = pid;
    s_copy(g_hda.codec_name, hda_codec_friendly(vid, pid), sizeof(g_hda.codec_name));

    /* Power AFG to D0 */
    hda_verb(cad, afg, 0x70500U, NULL);
    timer_busy_wait_us(10000);

    u32 afg_out_amp = 0, afg_in_amp = 0;
    hda_get_param(cad, afg, 0x12, &afg_out_amp);
    hda_get_param(cad, afg, 0x0D, &afg_in_amp);

    u32 wsub = 0;
    if (!hda_get_param(cad, afg, 0x04, &wsub)) return false;
    u8 w_start = (u8)((wsub >> 16) & 0xFFU);
    u8 w_cnt = (u8)(wsub & 0xFFU);
    if (w_cnt == 0) return false;
    if (w_cnt > 64) w_cnt = 64;

    HdaWidget widgets[64];
    memset(widgets, 0, sizeof(widgets));
    for (u8 i = 0; i < w_cnt; i++) {
        HdaWidget *w = &widgets[i];
        w->nid = (u8)(w_start + i);
        u32 aw = 0;
        if (!hda_get_param(cad, w->nid, 0x09, &aw)) continue;
        w->aw_cap = aw;
        w->type = (u8)((aw >> 20) & 0x0FU);
        if (w->type == 4U) {
            hda_get_param(cad, w->nid, 0x0C, &w->pin_cap);
            hda_verb(cad, w->nid, 0xF1C00U, &w->cfg_def);
        }
        if (aw & (1U << 2)) {
            if (!hda_get_param(cad, w->nid, 0x12, &w->out_amp_cap) || w->out_amp_cap == 0) {
                w->out_amp_cap = afg_out_amp;
            }
        }
        if (aw & (1U << 1)) {
            if (!hda_get_param(cad, w->nid, 0x0D, &w->in_amp_cap) || w->in_amp_cap == 0) {
                w->in_amp_cap = afg_in_amp;
            }
        }
        if (aw & (1U << 8)) {
            hda_parse_conn_list(cad, w);
        }
    }

    /* Gather up to 4 analog output pins, prioritizing Speaker(1), HP(2), LineOut(0) */
    u8 pins[4];
    int prio[4];
    int pin_cnt = 0;
    for (u8 i = 0; i < w_cnt; i++) {
        HdaWidget *w = &widgets[i];
        if (w->type != 4U || !(w->pin_cap & (1U << 4))) continue;
        u8 conn = (u8)((w->cfg_def >> 30) & 0x03U);
        u8 def_dev = (u8)((w->cfg_def >> 20) & 0x0FU);
        if (conn == 1U) continue;
        int p = -1;
        if (def_dev == 1U) p = 3;      /* Speaker */
        else if (def_dev == 2U) p = 2; /* Headphone Out */
        else if (def_dev == 0U) p = 1; /* Line Out */
        else continue;
        if (pin_cnt < 4) {
            pins[pin_cnt] = w->nid;
            prio[pin_cnt] = p;
            pin_cnt++;
        } else {
            int min_i = 0;
            for (int j = 1; j < 4; j++) if (prio[j] < prio[min_i]) min_i = j;
            if (p > prio[min_i]) { pins[min_i] = w->nid; prio[min_i] = p; }
        }
    }

    /* Sort pins highest priority first */
    for (int i = 0; i < pin_cnt; i++) {
        for (int j = i + 1; j < pin_cnt; j++) {
            if (prio[j] > prio[i]) {
                int tp = prio[i]; prio[i] = prio[j]; prio[j] = tp;
                u8 tn = pins[i]; pins[i] = pins[j]; pins[j] = tn;
            }
        }
    }

    /* Fallback: if no Speaker/HP/LineOut, accept any output-capable connected pin */
    if (pin_cnt == 0) {
        for (u8 i = 0; i < w_cnt && pin_cnt < 4; i++) {
            HdaWidget *w = &widgets[i];
            if (w->type != 4U || !(w->pin_cap & (1U << 4))) continue;
            if (((w->cfg_def >> 30) & 0x03U) == 1U) continue;
            pins[pin_cnt++] = w->nid;
        }
    }

    g_hda.out_pin_count = (u8)pin_cnt;
    g_hda.dac_count = 0;
    for (int pi = 0; pi < pin_cnt; pi++) {
        u8 path_nids[8];
        u8 path_sel[8];
        int path_len = 0;
        memset(path_nids, 0, sizeof(path_nids));
        memset(path_sel, 0, sizeof(path_sel));
        if (!hda_trace_to_dac(widgets, w_cnt, pins[pi], 0, path_nids, path_sel, &path_len)) {
            continue;
        }
        if (g_hda.primary_pin == 0) g_hda.primary_pin = pins[pi];

        for (int k = path_len - 1; k >= 0; k--) {
            u8 nid = path_nids[k];
            HdaWidget *w = find_widget(widgets, w_cnt, nid);
            if (!w) continue;
            if (w->aw_cap & (1U << 10)) {
                hda_verb(cad, nid, 0x70500U, NULL); /* D0 */
            }
            if (k == path_len - 1) {
                /* DAC */
                if (g_hda.primary_dac == 0) g_hda.primary_dac = nid;
                hda_verb(cad, nid, 0x70610U, NULL); /* Stream 1, Channel 0 */
                hda_verb(cad, nid, 0x20000U | HDA_FMT_48K_16_2, NULL);
                u8 steps = (u8)((w->out_amp_cap >> 8) & 0x7FU);
                if (steps == 0 && (w->aw_cap & (1U << 2))) steps = 0x57U;
                bool exists = false;
                for (u8 d = 0; d < g_hda.dac_count; d++) {
                    if (g_hda.dac_nids[d] == nid) { exists = true; break; }
                }
                if (!exists && g_hda.dac_count < 4) {
                    g_hda.dac_nids[g_hda.dac_count] = nid;
                    g_hda.dac_steps[g_hda.dac_count] = steps;
                    g_hda.dac_count++;
                }
                u8 gain = steps ? (u8)((steps * g_hda.volume_pct) / 100U) : 0;
                hda_verb(cad, nid, hda_verb_amp_gain(true, (w->aw_cap & (1U << 1)) != 0, 0, false, gain), NULL);
            } else if (w->type == 2U /* Mixer */ || w->type == 3U /* Selector */) {
                if (w->conn_len > 1) {
                    hda_verb(cad, nid, 0x70100U | (u32)path_sel[k], NULL);
                }
                if (w->aw_cap & (1U << 1)) {
                    u8 isteps = (u8)((w->in_amp_cap >> 8) & 0x7FU);
                    u8 ioff = (u8)(w->in_amp_cap & 0x7FU);
                    u8 ig = ioff ? ioff : isteps;
                    hda_verb(cad, nid, hda_verb_amp_gain(false, true, path_sel[k], false, ig), NULL);
                }
                if (w->aw_cap & (1U << 2)) {
                    u8 osteps = (u8)((w->out_amp_cap >> 8) & 0x7FU);
                    hda_verb(cad, nid, hda_verb_amp_gain(true, false, 0, false, osteps), NULL);
                }
            } else if (w->type == 4U /* Pin */) {
                u32 pctl = 0x40U; /* OUT_EN */
                if (w->pin_cap & (1U << 3)) pctl |= 0x80U; /* HP_EN */
                hda_verb(cad, nid, 0x70700U | pctl, NULL);
                if (w->pin_cap & (1U << 16)) {
                    hda_verb(cad, nid, 0x70C02U, NULL); /* EAPD enable */
                    g_hda.eapd_set = true;
                }
                if (w->aw_cap & (1U << 2)) {
                    u8 osteps = (u8)((w->out_amp_cap >> 8) & 0x7FU);
                    hda_verb(cad, nid, hda_verb_amp_gain(true, false, 0, false, osteps), NULL);
                }
                if (w->conn_len > 1) {
                    hda_verb(cad, nid, 0x70100U | (u32)path_sel[k], NULL);
                }
            }
        }
    }

    return g_hda.primary_dac != 0 && g_hda.primary_pin != 0;
}

static bool hda_start_stream(void) {
    g_hda.sd = g_hda.mmio + 0x80 + (usize)g_hda.iss * 0x20;
    volatile u8 *sd = g_hda.sd;

    /* Reset OSD0 */
    w32(sd, HDA_SD_CTL, 0U);
    timer_busy_wait_us(1000);
    w32(sd, HDA_SD_CTL, 1U); /* SRST */
    for (int i = 0; i < 50; i++) {
        if (r32(sd, HDA_SD_CTL) & 1U) break;
        timer_busy_wait_us(100);
    }
    w32(sd, HDA_SD_CTL, 0U);
    for (int i = 0; i < 50; i++) {
        if (!(r32(sd, HDA_SD_CTL) & 1U)) break;
        timer_busy_wait_us(100);
    }
    w8(sd, HDA_SD_STS, 0x1CU);

    g_hda.bdl_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_hda.bdl_phys) return false;
    g_hda.bdl = (HdaBdlEntry *)phys_to_virt(g_hda.bdl_phys);

    for (u32 i = 0; i < HDA_BDL_ENTRIES; i++) {
        u64 bp = pmm_alloc_zero_below(0x100000000ULL);
        if (!bp) return false;
        g_hda.buf_phys[i] = bp;
        g_hda.buf_virt[i] = (i16 *)phys_to_virt(bp);
        g_hda.bdl[i].addr = bp;
        g_hda.bdl[i].len = PAGE_SIZE;
        g_hda.bdl[i].ioc = 0;
    }

    w32(sd, HDA_SD_BDPL, (u32)(g_hda.bdl_phys & 0xFFFFFFFFULL));
    w32(sd, HDA_SD_BDPU, (u32)(g_hda.bdl_phys >> 32));
    w32(sd, HDA_SD_CBL, HDA_BUF_BYTES);
    w16(sd, HDA_SD_LVI, (u16)(HDA_BDL_ENTRIES - 1U));
    w16(sd, HDA_SD_FMT, HDA_FMT_48K_16_2);
    w32(sd, HDA_SD_CTL, (1U << 20)); /* Stream Tag 1 */
    __asm__ volatile("mfence" ::: "memory");
    w32(sd, HDA_SD_CTL, (1U << 20) | (1U << 1)); /* Stream Tag 1 | RUN */

    g_hda.wr_frame = HDA_LEAD_FRAMES;
    return true;
}

static void hda_schedule_voice_locked(u32 freq_hz, u32 dur_ms, u32 delay_ms, u16 amp_q15) {
    if (freq_hz < 40U || freq_hz > 16000U || dur_ms == 0) return;
    if (dur_ms > 5000U) dur_ms = 5000U;
    int slot = -1;
    for (int i = 0; i < HDA_MAX_VOICES; i++) {
        if (!g_hda.voices[i].active) { slot = i; break; }
    }
    if (slot < 0) slot = 0;
    SynthVoice *v = &g_hda.voices[slot];
    u32 total = (dur_ms * HDA_SAMPLE_RATE) / 1000U;
    u32 att = HDA_SAMPLE_RATE / 100U; /* 10 ms */
    u32 rel = HDA_SAMPLE_RATE / 25U;  /* 40 ms */
    if (att * 2U > total) att = total / 4U;
    if (rel > total - att) rel = total - att;
    v->active = true;
    v->phase = 0;
    /* phase_inc = (freq * 256 * 65536) / 48000 = (freq * 16777216) / 48000 */
    v->phase_inc = (u32)(((u64)freq_hz * 16777216ULL) / HDA_SAMPLE_RATE);
    v->frames_rem = total;
    v->total_frames = total;
    v->attack_frames = att ? att : 1U;
    v->release_frames = rel ? rel : 1U;
    v->delay_frames = (delay_ms * HDA_SAMPLE_RATE) / 1000U;
    v->amp_q15 = amp_q15;
}

static i32 hda_voice_sample_locked(SynthVoice *v) {
    if (!v->active) return 0;
    if (v->delay_frames > 0) {
        v->delay_frames--;
        return 0;
    }
    u32 idx = (v->phase >> 16) & 0xFFU;
    v->phase += v->phase_inc;
    i32 s = g_sin_q15[idx];
    u32 played = v->total_frames - v->frames_rem;
    i32 env = 32767;
    if (played < v->attack_frames) {
        env = (i32)(((u64)played * 32767ULL) / v->attack_frames);
    } else if (v->frames_rem < v->release_frames) {
        env = (i32)(((u64)v->frames_rem * 32767ULL) / v->release_frames);
    }
    v->frames_rem--;
    if (v->frames_rem == 0) v->active = false;
    s = (s * env) >> 15;
    s = (s * (i32)v->amp_q15) >> 15;
    return s;
}

static void hda_mix_step(void) {
    if (!g_hda.present || !g_hda.sd) return;
    u32 lpib = r32(g_hda.sd, HDA_SD_LPIB) % HDA_BUF_BYTES;
    u32 hw_frame = lpib / 4U;

    u64 flags = spin_lock_irqsave(&g_hda.lock);
    g_hda.last_lpib = lpib;
    u32 target = (hw_frame + HDA_LEAD_FRAMES) % HDA_BUF_FRAMES;
    u32 dist = (target >= g_hda.wr_frame) ? (target - g_hda.wr_frame)
                                          : (HDA_BUF_FRAMES - g_hda.wr_frame + target);
    if (dist > HDA_BUF_FRAMES / 2U) {
        /* If stalled or wrapped behind hardware pointer, resync cleanly */
        g_hda.wr_frame = hw_frame;
        dist = HDA_LEAD_FRAMES;
    }
    if (dist == 0) {
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return;
    }

    bool any_active = (g_hda.fifo_cnt > 0);
    for (int i = 0; i < HDA_MAX_VOICES; i++) {
        if (g_hda.voices[i].active) any_active = true;
    }
    g_hda.playing = any_active;
    i32 master_q15 = g_hda.muted ? 0 : (i32)((g_hda.volume_pct * 32767U) / 100U);

    for (u32 n = 0; n < dist; n++) {
        i32 l = 0, r = 0;
        if (any_active) {
            for (int v = 0; v < HDA_MAX_VOICES; v++) {
                i32 vs = hda_voice_sample_locked(&g_hda.voices[v]);
                l += vs;
                r += vs;
            }
            if (g_hda.fifo_cnt > 0) {
                u32 ri = g_hda.fifo_rd * 2U;
                l += g_hda.fifo[ri];
                r += g_hda.fifo[ri + 1U];
                g_hda.fifo_rd = (g_hda.fifo_rd + 1U) % HDA_FIFO_FRAMES;
                g_hda.fifo_cnt--;
            }
            l = (i32)(((i64)l * (i64)master_q15) >> 15);
            r = (i32)(((i64)r * (i64)master_q15) >> 15);
            if (l > 32767) l = 32767;
            if (l < -32768) l = -32768;
            if (r > 32767) r = 32767;
            if (r < -32768) r = -32768;
            g_hda.frames_played++;
        }
        u32 page_idx = g_hda.wr_frame / (PAGE_SIZE / 4U);
        u32 off_idx = (g_hda.wr_frame % (PAGE_SIZE / 4U)) * 2U;
        g_hda.buf_virt[page_idx][off_idx] = (i16)l;
        g_hda.buf_virt[page_idx][off_idx + 1U] = (i16)r;
        g_hda.wr_frame = (g_hda.wr_frame + 1U) % HDA_BUF_FRAMES;
    }
    spin_unlock_irqrestore(&g_hda.lock, flags);
    __asm__ volatile("mfence" ::: "memory");
}

static void hda_mix_thread(void *arg) {
    (void)arg;
    for (;;) {
        hda_mix_step();
        sched_sleep_ms(10);
    }
}

void intel_hda_init(void) {
    memset(&g_hda, 0, sizeof(g_hda));
    g_hda.volume_pct = 75U;

    const PciDevice *dev = NULL;
    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *d = pci_device(i);
        if (!d || d->bar[0] == 0) continue;
        if (d->class_code == 0x04 &&
            (d->subclass == 0x03 || (d->vendor_id == 0x8086U && d->subclass == 0x01))) {
            dev = d;
            break;
        }
    }
    if (!dev) {
        kprintf("[HDA]  No Intel HDA audio controller found\n");
        return;
    }

    g_hda.vendor_id = dev->vendor_id;
    g_hda.device_id = dev->device_id;
    g_hda.bus = dev->bus;
    g_hda.dev = dev->dev;
    g_hda.func = dev->func;
    s_copy(g_hda.ctrl_name, hda_ctrl_friendly(dev->vendor_id, dev->device_id), sizeof(g_hda.ctrl_name));

    pci_set_power_d0(dev);
    pci_enable_mmio_busmaster(dev);
    pci_disable_intx(dev);

    usize map_sz = dev->bar_size[0] >= 0x4000 ? (usize)dev->bar_size[0] : 0x4000;
    if (map_sz > 0x100000) map_sz = 0x100000;
    g_hda.map_sz = map_sz;
    g_hda.mmio = (volatile u8 *)vmm_map_mmio(dev->bar[0], map_sz);
    if (!g_hda.mmio) return;

    bool restore_miscbdcge = false;
    if (dev->vendor_id == 0x8086U) {
        /* Clear TCSEL bits [2:0] for snoop/DMA compatibility */
        u32 tcsel = pci_cfg_read32(dev->bus, dev->dev, dev->func, HDA_PCI_TCSEL);
        pci_cfg_write32(dev->bus, dev->dev, dev->func, HDA_PCI_TCSEL, tcsel & ~0x07U);

        /* Disable MISCBDCGE during reset on modern Intel PCH / Alder Lake-N */
        if (is_modern_intel_hda(dev->vendor_id, dev->device_id)) {
            u32 cgctl = pci_cfg_read32(dev->bus, dev->dev, dev->func, HDA_PCI_CGCTL);
            if (cgctl & HDA_CGCTL_MISCBDCGE) {
                pci_cfg_write32(dev->bus, dev->dev, dev->func, HDA_PCI_CGCTL,
                                cgctl & ~HDA_CGCTL_MISCBDCGE);
                restore_miscbdcge = true;
            }
        }

        /* Walk extended capabilities from LLCH and bypass cAVS/ADSP via PPCTL.GPROCEN=0 */
        u32 off = r32(g_hda.mmio, HDA_REG_LLCH) & 0xFFFFU;
        for (int iter = 0; iter < 16 && off >= 0x20U && off + 8U <= map_sz && (off & 3U) == 0; iter++) {
            u32 hdr = r32(g_hda.mmio, off);
            u32 cap_id = (hdr >> 16) & 0xFFFU;
            if (cap_id == 0x03U /* Processing Pipe capability */) {
                u32 ppctl = r32(g_hda.mmio, off + 0x04U);
                if (ppctl & 0x7FFFFFFFU) {
                    w32(g_hda.mmio, off + 0x04U, ppctl & ~0x7FFFFFFFU);
                    for (int t = 0; t < 50; t++) {
                        if (!(r32(g_hda.mmio, off + 0x04U) & (1U << 30))) break;
                        timer_busy_wait_us(100);
                    }
                    g_hda.dsp_bypassed = true;
                }
                break;
            }
            u32 nxt = hdr & 0xFFFFU;
            if (nxt == 0 || nxt == off) break;
            off = nxt;
        }
    }

    /* Reset controller via GCTL.CRST */
    w32(g_hda.mmio, HDA_REG_GCTL, r32(g_hda.mmio, HDA_REG_GCTL) & ~1U);
    for (int i = 0; i < 500; i++) {
        if (!(r32(g_hda.mmio, HDA_REG_GCTL) & 1U)) break;
        timer_busy_wait_us(100);
    }
    timer_busy_wait_us(1000);
    w32(g_hda.mmio, HDA_REG_GCTL, r32(g_hda.mmio, HDA_REG_GCTL) | 1U);
    for (int i = 0; i < 500; i++) {
        if (r32(g_hda.mmio, HDA_REG_GCTL) & 1U) break;
        timer_busy_wait_us(100);
    }
    if (!(r32(g_hda.mmio, HDA_REG_GCTL) & 1U)) {
        kprintf("[HDA]  Controller failed to exit reset\n");
        return;
    }
    timer_busy_wait_us(2000);

    if (restore_miscbdcge) {
        u32 cgctl = pci_cfg_read32(dev->bus, dev->dev, dev->func, HDA_PCI_CGCTL);
        pci_cfg_write32(dev->bus, dev->dev, dev->func, HDA_PCI_CGCTL,
                        cgctl | HDA_CGCTL_MISCBDCGE);
    }

    /* Disable interrupts & unsolicited responses, clear sync/dma-pos */
    w32(g_hda.mmio, HDA_REG_INTCTL, 0U);
    w32(g_hda.mmio, HDA_REG_GCTL, r32(g_hda.mmio, HDA_REG_GCTL) & ~(1U << 8));
    w32(g_hda.mmio, HDA_REG_SSYNC, 0U);
    w32(g_hda.mmio, HDA_REG_DPLBASE, 0U);
    w32(g_hda.mmio, HDA_REG_DPUBASE, 0U);

    u16 gcap = r16(g_hda.mmio, HDA_REG_GCAP);
    g_hda.iss = (u8)((gcap >> 8) & 0x0FU);
    g_hda.oss = (u8)((gcap >> 12) & 0x0FU);
    u16 statests = r16(g_hda.mmio, HDA_REG_STATESTS);
    if (g_hda.oss == 0) {
        kprintf("[HDA]  Controller %04x:%04x has 0 output streams\n", dev->vendor_id, dev->device_id);
        return;
    }

    if (!hda_corb_rirb_init()) {
        kprintf("[HDA]  Failed to initialize CORB/RIRB\n");
        return;
    }

    /* Probe all codecs reported in STATESTS and pick best analog output codec */
    u8 best_cad = 0xFF, best_afg = 0;
    u16 best_vid = 0, best_pid = 0;
    int best_score = -1;
    for (u8 cad = 0; cad < 15; cad++) {
        if (!(statests & (1U << cad))) continue;
        u8 afg = 0;
        u16 cv = 0, cp = 0;
        int sc = -1;
        if (hda_probe_codec_score(cad, &afg, &cv, &cp, &sc) && sc > best_score) {
            best_score = sc;
            best_cad = cad;
            best_afg = afg;
            best_vid = cv;
            best_pid = cp;
        }
    }
    if (best_cad == 0xFF) {
        kprintf("[HDA]  %04x:%04x statests=0x%x — no audio codec found\n",
                dev->vendor_id, dev->device_id, (u32)statests);
        return;
    }

    if (!hda_configure_codec(best_cad, best_afg, best_vid, best_pid)) {
        kprintf("[HDA]  Codec %04x:%04x (cad=%u) — no output DAC/Pin path found\n",
                best_vid, best_pid, (u32)best_cad);
        return;
    }

    if (!hda_start_stream()) {
        kprintf("[HDA]  Failed to start OSD0 DMA stream\n");
        return;
    }

    g_hda.present = true;
    /* Queue a gentle startup triad chime (plays once hda-mix starts) */
    hda_schedule_voice_locked(523U, 180U, 0U,   9000U); /* C5 */
    hda_schedule_voice_locked(659U, 210U, 85U,  8500U); /* E5 */
    hda_schedule_voice_locked(784U, 280U, 170U, 8000U); /* G5 */

    kprintf("[HDA]  %02x:%02x.%u %04x:%04x (%s) codec=%04x:%04x (%s) dac=%u pin=%u%s%s\n",
            dev->bus, dev->dev, dev->func, dev->vendor_id, dev->device_id,
            g_hda.ctrl_name, best_vid, best_pid, g_hda.codec_name,
            (u32)g_hda.primary_dac, (u32)g_hda.primary_pin,
            g_hda.dsp_bypassed ? " [DSP-bypass]" : "",
            g_hda.eapd_set ? " [EAPD]" : "");
}

void intel_hda_start_thread(void) {
    if (!g_hda.present) return;
    thread_create_kernel("hda-mix", hda_mix_thread, NULL);
}

bool intel_hda_present(void) {
    return g_hda.present;
}

void intel_hda_get_info(OliveAudioInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_hda.present) {
        s_copy(out->controller, "No HDA Controller", sizeof(out->controller));
        return;
    }
    u32 flags = OLIVE_AUDIO_FLAG_PRESENT;
    if (g_hda.playing) flags |= OLIVE_AUDIO_FLAG_PLAYING;
    if (g_hda.muted) flags |= OLIVE_AUDIO_FLAG_MUTED;
    if (g_hda.dsp_bypassed) flags |= OLIVE_AUDIO_FLAG_DSP_BYPASS;
    if (g_hda.eapd_set) flags |= OLIVE_AUDIO_FLAG_EAPD;
    out->flags = flags;
    out->volume_pct = g_hda.volume_pct;
    out->sample_rate = HDA_SAMPLE_RATE;
    out->channels = HDA_CHANNELS;
    out->bits = HDA_BITS;
    out->vendor_id = g_hda.vendor_id;
    out->device_id = g_hda.device_id;
    out->codec_vid = g_hda.codec_vid;
    out->codec_pid = g_hda.codec_pid;
    out->codec_addr = g_hda.codec_addr;
    out->dac_nid = g_hda.primary_dac;
    out->pin_nid = g_hda.primary_pin;
    out->out_pins = g_hda.out_pin_count;
    out->lpib = g_hda.last_lpib;
    out->frames_played = g_hda.frames_played;
    out->verb_ok = g_hda.verb_ok;
    out->verb_fail = g_hda.verb_fail;
    s_copy(out->controller, g_hda.ctrl_name, sizeof(out->controller));
    s_copy(out->codec, g_hda.codec_name, sizeof(out->codec));
}

i64 intel_hda_ctl(u32 op, u64 arg1, u64 arg2, const u8 *pcm_buf, usize pcm_len) {
    if (!g_hda.present) return OLIVE_ERR_NOTFOUND;
    switch (op) {
    case OLIVE_AUDIO_OP_SET_VOLUME: {
        u32 pct = (u32)arg1;
        if (pct > 100U) pct = 100U;
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        g_hda.volume_pct = pct;
        if (pct > 0) g_hda.muted = false;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        hda_apply_hw_volume();
        return OLIVE_OK;
    }
    case OLIVE_AUDIO_OP_SET_MUTE: {
        bool m = (arg1 != 0);
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        g_hda.muted = m;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        hda_apply_hw_volume();
        return OLIVE_OK;
    }
    case OLIVE_AUDIO_OP_PLAY_TONE: {
        u32 freq = (u32)(arg1 ? arg1 : 440U);
        u32 ms = (u32)(arg2 ? arg2 : 220U);
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        hda_schedule_voice_locked(freq, ms, 0U, 12000U);
        g_hda.playing = true;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return OLIVE_OK;
    }
    case OLIVE_AUDIO_OP_PLAY_CHIME: {
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        hda_schedule_voice_locked(523U, 180U, 0U,   10000U);
        hda_schedule_voice_locked(659U, 220U, 90U,   9500U);
        hda_schedule_voice_locked(784U, 320U, 180U,  9000U);
        g_hda.playing = true;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return OLIVE_OK;
    }
    case OLIVE_AUDIO_OP_STOP: {
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        memset(g_hda.voices, 0, sizeof(g_hda.voices));
        g_hda.fifo_rd = g_hda.fifo_wr = g_hda.fifo_cnt = 0;
        g_hda.playing = false;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return OLIVE_OK;
    }
    case OLIVE_AUDIO_OP_WRITE_PCM: {
        if (!pcm_buf || pcm_len < 4) return 0;
        usize frames = pcm_len / 4U;
        const i16 *src = (const i16 *)pcm_buf;
        u64 flags = spin_lock_irqsave(&g_hda.lock);
        usize pushed = 0;
        while (pushed < frames && g_hda.fifo_cnt < HDA_FIFO_FRAMES) {
            u32 wi = g_hda.fifo_wr * 2U;
            g_hda.fifo[wi] = src[pushed * 2U];
            g_hda.fifo[wi + 1U] = src[pushed * 2U + 1U];
            g_hda.fifo_wr = (g_hda.fifo_wr + 1U) % HDA_FIFO_FRAMES;
            g_hda.fifo_cnt++;
            pushed++;
        }
        if (pushed > 0) g_hda.playing = true;
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return (i64)(pushed * 4U);
    }
    default:
        return OLIVE_ERR_INVAL;
    }
}

static usize h_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize h_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

static usize h_hex(char *dst, usize pos, usize cap, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && pos + 1 < cap; i--) dst[pos++] = h[(v >> (i * 4)) & 0xF];
    return pos;
}

u32 intel_hda_status_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    usize p = 0;
    if (!g_hda.present) {
        p = h_str(buf, p, max_len, "  Intel HDA: not detected\n");
        buf[p] = 0;
        return (u32)p;
    }
    p = h_str(buf, p, max_len, "  Controller: ");
    p = h_str(buf, p, max_len, g_hda.ctrl_name);
    p = h_str(buf, p, max_len, " (");
    p = h_hex(buf, p, max_len, g_hda.vendor_id, 4);
    p = h_str(buf, p, max_len, ":");
    p = h_hex(buf, p, max_len, g_hda.device_id, 4);
    p = h_str(buf, p, max_len, ")\n  Codec:      ");
    p = h_str(buf, p, max_len, g_hda.codec_name);
    p = h_str(buf, p, max_len, " (");
    p = h_hex(buf, p, max_len, g_hda.codec_vid, 4);
    p = h_str(buf, p, max_len, ":");
    p = h_hex(buf, p, max_len, g_hda.codec_pid, 4);
    p = h_str(buf, p, max_len, " cad=");
    p = h_u64(buf, p, max_len, g_hda.codec_addr);
    p = h_str(buf, p, max_len, ")\n  Path:       DAC=");
    p = h_u64(buf, p, max_len, g_hda.primary_dac);
    p = h_str(buf, p, max_len, " -> Pin=");
    p = h_u64(buf, p, max_len, g_hda.primary_pin);
    p = h_str(buf, p, max_len, "  pins=");
    p = h_u64(buf, p, max_len, g_hda.out_pin_count);
    if (g_hda.dsp_bypassed) p = h_str(buf, p, max_len, "  [DSP-bypass]");
    if (g_hda.eapd_set) p = h_str(buf, p, max_len, "  [EAPD]");
    p = h_str(buf, p, max_len, "\n  Format:     48000 Hz 16-bit stereo  Vol=");
    p = h_u64(buf, p, max_len, g_hda.volume_pct);
    p = h_str(buf, p, max_len, g_hda.muted ? "% [MUTED]\n  Counters:   lpib=" : "%\n  Counters:   lpib=");
    p = h_u64(buf, p, max_len, g_hda.last_lpib);
    p = h_str(buf, p, max_len, " frames=");
    p = h_u64(buf, p, max_len, g_hda.frames_played);
    p = h_str(buf, p, max_len, " verbs=");
    p = h_u64(buf, p, max_len, g_hda.verb_ok);
    p = h_str(buf, p, max_len, "/");
    p = h_u64(buf, p, max_len, g_hda.verb_fail);
    p = h_str(buf, p, max_len, "\n");
    buf[p] = 0;
    return (u32)p;
}

bool intel_hda_selftest(void) {
    /* Verify HDA verb encoding */
    if (hda_make_verb(0, 2, 0x70610U) != 0x00270610U) return false;
    if (hda_make_verb(0, 2, 0x20000U | HDA_FMT_48K_16_2) != 0x00220011U) return false;
    if (hda_verb_amp_gain(true, false, 0, false, 0x7FU) != 0x3B07FU) return false;
    if (HDA_FMT_48K_16_2 != 0x0011U) return false;

    /* Verify Q15 sine lookup peaks and zero-crossings */
    if (g_sin_q15[0] != 0 || g_sin_q15[128] != 0) return false;
    if (g_sin_q15[64] != 32767 || g_sin_q15[192] != -32767) return false;

    /* Verify voice envelope produces bounded non-zero samples and stops cleanly */
    SynthVoice v;
    memset(&v, 0, sizeof(v));
    v.active = true;
    v.phase_inc = (u32)(((u64)440U * 16777216ULL) / HDA_SAMPLE_RATE);
    v.frames_rem = 256U;
    v.total_frames = 256U;
    v.attack_frames = 32U;
    v.release_frames = 32U;
    v.amp_q15 = 16000U;
    i32 peak = 0;
    for (int i = 0; i < 256; i++) {
        i32 s = hda_voice_sample_locked(&v);
        if (s > 32767 || s < -32768) return false;
        if (s > peak) peak = s;
        if (-s > peak) peak = -s;
    }
    if (v.active || peak < 8000) return false;
    return true;
}

void intel_hda_suspend(void) {
    u64 flags = spin_lock_irqsave(&g_hda.lock);
    if (!g_hda.present || g_hda.pm_suspended) {
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return;
    }
    g_hda.pm_saved_muted = g_hda.muted;
    g_hda.pm_suspended = true;
    g_hda.muted = true;
    hda_apply_hw_volume();
    spin_unlock_irqrestore(&g_hda.lock, flags);
}

void intel_hda_resume(void) {
    u64 flags = spin_lock_irqsave(&g_hda.lock);
    if (!g_hda.present || !g_hda.pm_suspended) {
        spin_unlock_irqrestore(&g_hda.lock, flags);
        return;
    }
    g_hda.muted = g_hda.pm_saved_muted;
    g_hda.pm_suspended = false;
    hda_apply_hw_volume();
    spin_unlock_irqrestore(&g_hda.lock, flags);
}
