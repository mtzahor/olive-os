#pragma once

#include <olive/types.h>
#include <olive/syscall.h>
#include <olive/storage.h>
#include <olive/wp_pak.h>

/* Shared existing-Olive-installation probe used by both APP_INSTALLER and
 * disposable QEMU verification in user/shell.c. Read-only: never mutates disk. */

enum OliveInstallState {
    OLIVE_INST_NONE    = 0U,
    OLIVE_INST_CORRUPT = 1U,
    OLIVE_INST_UPGRADE = 2U,
    OLIVE_INST_CURRENT = 3U,
};

enum OliveInstallAction {
    OLIVE_ACT_INSTALL = 0U,
    OLIVE_ACT_REPAIR  = 1U,
    OLIVE_ACT_UPGRADE = 2U,
};

enum OliveProbeModKind {
    OLIVE_PMOD_PE      = 0U,
    OLIVE_PMOD_ELF64   = 1U,
    OLIVE_PMOD_FW      = 2U,
    OLIVE_PMOD_WP_PAK  = 3U,
    OLIVE_PMOD_BUILDID = 4U,
};

typedef struct {
    u32 mod_idx;
    const char *dst_path;
    const char *label;
    u8 kind;
    u8 required;
} OliveProbeMod;

static const OliveProbeMod k_olive_probe_mods[] = {
    { OLIVE_MOD_BOOTX64,    "/EFI/OLIVE/BOOTX64.EFI",  "UEFI Bootloader",    OLIVE_PMOD_PE,      1U },
    { OLIVE_MOD_KERNEL,     "/EFI/OLIVE/KERNEL.ELF",   "Olive Microkernel",  OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_INIT,       "/EFI/OLIVE/INIT.ELF",     "Root Server (init)", OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_SHELL,      "/EFI/OLIVE/SHELL.ELF",    "POSIX Serial Shell", OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_RAMFS,      "/EFI/OLIVE/RAMFS.ELF",    "RAMFS Server",       OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_DESKTOP,    "/EFI/OLIVE/DESKTOP.ELF",  "Display Compositor", OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_APPS,       "/EFI/OLIVE/APPS.ELF",     "Built-in Apps Suite",OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_NETD,       "/EFI/OLIVE/NETD.ELF",     "Network & TLS Stack",OLIVE_PMOD_ELF64,   1U },
    { OLIVE_MOD_RTW_FW,     "/EFI/OLIVE/RTW8851B.BIN", "RTL8851BE Wi-Fi FW", OLIVE_PMOD_FW,      0U },
    { OLIVE_MOD_WALLPAPERS, "/EFI/OLIVE/WALLPAPR.PAK", "Wallpaper Pack",     OLIVE_PMOD_WP_PAK,  0U },
    { OLIVE_MOD_BUILDID,    "/EFI/OLIVE/BUILDID.TXT",  "Build Identifier",   OLIVE_PMOD_BUILDID, 0U },
};

#define OLIVE_PROBE_MOD_CNT ((u32)(sizeof(k_olive_probe_mods) / sizeof(k_olive_probe_mods[0])))

typedef struct {
    u32  state;
    u32  present_cnt;
    u32  core_present;
    u32  missing_core;
    u32  corrupt_cnt;
    u8   has_olive_dir;
    u8   has_systemd_entry;
    u8   systemd_corrupt;
    u8   data_tag_missing;
    u8   has_buildid;
    u8   buildid_matches;
    u8   pad0;
    u8   pad1;
    char running_commit[24];
    char installed_commit[24];
    char summary[80];
} OliveInstallProbe;

static inline void ipr_zero(void *p, usize n) {
    u8 *b = (u8 *)p;
    while (n--) *b++ = 0;
}

static inline void ipr_copy_lim(char *dst, const char *src, usize cap) {
    if (!cap) return;
    usize i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static inline void ipr_append(char *dst, usize *pos, usize cap, const char *s) {
    if (!dst || !pos || !s || *pos + 1 >= cap) return;
    while (*s && *pos + 1 < cap) {
        dst[(*pos)++] = *s++;
    }
    dst[*pos] = 0;
}

static inline void ipr_append_u64(char *dst, usize *pos, usize cap, u64 v) {
    char tmp[24];
    usize n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    while (n > 0 && *pos + 1 < cap) {
        dst[(*pos)++] = tmp[--n];
    }
    if (*pos < cap) dst[*pos] = 0;
}

static inline bool ipr_memeq(const void *a, const void *b, usize n) {
    const u8 *x = (const u8 *)a;
    const u8 *y = (const u8 *)b;
    for (usize i = 0; i < n; i++) {
        if (x[i] != y[i]) return false;
    }
    return true;
}

static inline bool ipr_contains(const char *hay, usize hay_len, const char *needle) {
    usize nlen = 0;
    while (needle[nlen]) nlen++;
    if (nlen == 0 || nlen > hay_len) return false;
    for (usize i = 0; i + nlen <= hay_len; i++) {
        if (ipr_memeq(hay + i, needle, nlen)) return true;
    }
    return false;
}

static inline bool ipr_parse_buildid_commit(const char *buf, usize len, char *out, usize cap) {
    if (!buf || !out || cap < 2) return false;
    out[0] = 0;
    const char *pfx = "commit=";
    if (len < 8 || !ipr_memeq(buf, pfx, 7)) return false;
    usize p = 0;
    for (usize i = 7; i < len && p + 1 < cap; i++) {
        char c = buf[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t' || c == 0) break;
        out[p++] = c;
    }
    out[p] = 0;
    return p > 0;
}

static inline bool ipr_stat(u32 sysinfo_cap, u32 vol_id, const char *path, OliveDirEntry *out) {
    OliveStorStatReq req;
    ipr_zero(&req, sizeof(req));
    req.vol_id = vol_id;
    req.entry_ptr = (u64)out;
    ipr_copy_lim(req.path, path, sizeof(req.path));
    return sys_storage_ctl(sysinfo_cap, OLIVE_STOR_OP_STAT, (u64)&req) == OLIVE_OK;
}

static inline i64 ipr_read(u32 sysinfo_cap, u32 vol_id, const char *path, void *buf, u32 max_len) {
    OliveStorReadReq req;
    ipr_zero(&req, sizeof(req));
    req.vol_id = vol_id;
    req.offset = 0;
    req.max_len = max_len;
    req.buf_ptr = (u64)buf;
    ipr_copy_lim(req.path, path, sizeof(req.path));
    return sys_storage_ctl(sysinfo_cap, OLIVE_STOR_OP_READ, (u64)&req);
}

static inline void olive_probe_existing_install(u32 sysinfo_cap, u32 esp_vol,
                                                u32 data_vol, OliveInstallProbe *out) {
    if (!out) return;
    ipr_zero(out, sizeof(*out));

    char run_bid[1024];
    char inst_bid[1024];
    ipr_zero(run_bid, sizeof(run_bid));
    ipr_zero(inst_bid, sizeof(inst_bid));
    usize run_len = 0;
    usize inst_len = 0;

    u64 bid_sz = 0;
    if (sys_boot_mod_info(sysinfo_cap, OLIVE_MOD_BUILDID, &bid_sz) == OLIVE_OK && bid_sz > 0) {
        usize want = (usize)bid_sz;
        if (want >= sizeof(run_bid)) want = sizeof(run_bid) - 1;
        i64 r = sys_boot_mod_read(sysinfo_cap, OLIVE_MOD_BUILDID, run_bid, want);
        if (r > 0) {
            run_len = (usize)r;
            run_bid[run_len] = 0;
            (void)ipr_parse_buildid_commit(run_bid, run_len, out->running_commit, sizeof(out->running_commit));
        }
    }

    if (esp_vol == 0xFFFFFFFFU) {
        if (data_vol != 0xFFFFFFFFU) {
            OliveDirEntry st;
            ipr_zero(&st, sizeof(st));
            if (!ipr_stat(sysinfo_cap, data_vol, "/OLIVEOS.TAG", &st) || st.is_dir || st.size == 0) {
                out->data_tag_missing = 1U;
            }
            out->state = OLIVE_INST_CORRUPT;
            ipr_copy_lim(out->summary, "Olive Data exists without ESP", sizeof(out->summary));
        }
        return;
    }

    OliveDirEntry dir_st;
    ipr_zero(&dir_st, sizeof(dir_st));
    if (ipr_stat(sysinfo_cap, esp_vol, "/EFI/OLIVE", &dir_st) && dir_st.is_dir) {
        out->has_olive_dir = 1U;
    }

    bool any_size_diff = false;
    bool missing_opt_for_same_build = false;

    for (u32 i = 0; i < OLIVE_PROBE_MOD_CNT; i++) {
        const OliveProbeMod *m = &k_olive_probe_mods[i];
        u64 ram_sz = 0;
        bool ram_has = (sys_boot_mod_info(sysinfo_cap, m->mod_idx, &ram_sz) == OLIVE_OK && ram_sz > 0);

        OliveDirEntry st;
        ipr_zero(&st, sizeof(st));
        if (!ipr_stat(sysinfo_cap, esp_vol, m->dst_path, &st) || st.is_dir) {
            if (m->required) {
                out->missing_core++;
            } else if (ram_has && m->kind != OLIVE_PMOD_BUILDID) {
                missing_opt_for_same_build = true;
            }
            continue;
        }

        out->present_cnt++;
        if (m->required) out->core_present++;

        bool bad = false;
        if (st.size == 0) {
            bad = true;
        } else if (m->kind == OLIVE_PMOD_BUILDID) {
            u32 max_r = (u32)(sizeof(inst_bid) - 1);
            i64 got = ipr_read(sysinfo_cap, esp_vol, m->dst_path, inst_bid, max_r);
            if (got < 8) {
                bad = true;
            } else {
                inst_len = (usize)got;
                inst_bid[inst_len] = 0;
                if (ipr_parse_buildid_commit(inst_bid, inst_len, out->installed_commit, sizeof(out->installed_commit))) {
                    out->has_buildid = 1U;
                } else {
                    bad = true;
                }
            }
        } else {
            u8 hdr[16];
            ipr_zero(hdr, sizeof(hdr));
            i64 got = ipr_read(sysinfo_cap, esp_vol, m->dst_path, hdr, sizeof(hdr));
            if (m->kind == OLIVE_PMOD_PE) {
                if (st.size < 4096U || got < 2 || hdr[0] != 'M' || hdr[1] != 'Z') bad = true;
            } else if (m->kind == OLIVE_PMOD_ELF64) {
                if (st.size < 4096U || got < 5 || hdr[0] != 0x7FU ||
                    hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F' || hdr[4] != 2U) {
                    bad = true;
                }
            } else if (m->kind == OLIVE_PMOD_FW) {
                if (st.size < 4096U || got < 16) bad = true;
            } else if (m->kind == OLIVE_PMOD_WP_PAK) {
                u32 magic = (u32)hdr[0] | ((u32)hdr[1] << 8) | ((u32)hdr[2] << 16) | ((u32)hdr[3] << 24);
                if (st.size < 64U || got < 4 || magic != OLIVE_WP_MAGIC) bad = true;
            }
        }

        if (bad) out->corrupt_cnt++;
        if (ram_has && (u64)st.size != ram_sz) {
            any_size_diff = true;
        }
    }

    /* Check systemd-boot entry if present */
    OliveDirEntry sd_st;
    ipr_zero(&sd_st, sizeof(sd_st));
    if (ipr_stat(sysinfo_cap, esp_vol, "/loader/entries/olive-os.conf", &sd_st)) {
        out->has_systemd_entry = 1U;
        if (sd_st.is_dir || sd_st.size == 0) {
            out->systemd_corrupt = 1U;
        } else {
            char sd_buf[256];
            ipr_zero(sd_buf, sizeof(sd_buf));
            i64 got = ipr_read(sysinfo_cap, esp_vol, "/loader/entries/olive-os.conf", sd_buf, sizeof(sd_buf) - 1);
            if (got <= 0 || !ipr_contains(sd_buf, (usize)got, "BOOTX64.EFI")) {
                out->systemd_corrupt = 1U;
            }
        }
    }

    /* Check Olive Data partition tag if present */
    if (data_vol != 0xFFFFFFFFU) {
        OliveDirEntry tag_st;
        ipr_zero(&tag_st, sizeof(tag_st));
        if (!ipr_stat(sysinfo_cap, data_vol, "/OLIVEOS.TAG", &tag_st) || tag_st.is_dir || tag_st.size == 0) {
            out->data_tag_missing = 1U;
        }
    }

    bool same_buildid = (out->has_buildid && run_len > 0 && inst_len == run_len &&
                         ipr_memeq(inst_bid, run_bid, run_len));
    out->buildid_matches = same_buildid ? 1U : 0U;

    bool any_olive = (out->has_olive_dir || out->present_cnt > 0 ||
                      out->has_systemd_entry || data_vol != 0xFFFFFFFFU);
    if (!any_olive) {
        out->state = OLIVE_INST_NONE;
        return;
    }

    bool is_corrupt = (out->missing_core > 0 || out->corrupt_cnt > 0 ||
                       out->systemd_corrupt || out->data_tag_missing ||
                       (!out->has_buildid && out->present_cnt > 0) ||
                       (same_buildid && (any_size_diff || missing_opt_for_same_build)));

    usize sp = 0;
    if (is_corrupt) {
        out->state = OLIVE_INST_CORRUPT;
        if (out->missing_core > 0 || out->corrupt_cnt > 0) {
            ipr_append(out->summary, &sp, sizeof(out->summary), "Partial/corrupt: ");
            ipr_append_u64(out->summary, &sp, sizeof(out->summary), out->missing_core);
            ipr_append(out->summary, &sp, sizeof(out->summary), " missing, ");
            ipr_append_u64(out->summary, &sp, sizeof(out->summary), out->corrupt_cnt);
            ipr_append(out->summary, &sp, sizeof(out->summary), " damaged");
        } else if (same_buildid && (any_size_diff || missing_opt_for_same_build)) {
            ipr_copy_lim(out->summary, "Truncated or incomplete install of current build", sizeof(out->summary));
        } else if (!out->has_buildid && out->present_cnt > 0) {
            ipr_copy_lim(out->summary, "Missing /EFI/OLIVE/BUILDID.TXT", sizeof(out->summary));
        } else if (out->systemd_corrupt) {
            ipr_copy_lim(out->summary, "Broken /loader/entries/olive-os.conf", sizeof(out->summary));
        } else if (out->data_tag_missing) {
            ipr_copy_lim(out->summary, "Missing /OLIVEOS.TAG on Olive Data", sizeof(out->summary));
        } else {
            ipr_copy_lim(out->summary, "Incomplete Olive OS installation", sizeof(out->summary));
        }
    } else if (!same_buildid) {
        out->state = OLIVE_INST_UPGRADE;
        ipr_append(out->summary, &sp, sizeof(out->summary), "Older image (");
        ipr_append(out->summary, &sp, sizeof(out->summary), out->installed_commit[0] ? out->installed_commit : "unknown");
        ipr_append(out->summary, &sp, sizeof(out->summary), ") -> ");
        ipr_append(out->summary, &sp, sizeof(out->summary), out->running_commit[0] ? out->running_commit : "current");
    } else {
        out->state = OLIVE_INST_CURRENT;
        ipr_append(out->summary, &sp, sizeof(out->summary), "Olive OS up to date (");
        ipr_append(out->summary, &sp, sizeof(out->summary), out->running_commit[0] ? out->running_commit : "current");
        ipr_append(out->summary, &sp, sizeof(out->summary), ")");
    }
}
