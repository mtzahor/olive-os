#include "cap.h"
#include "lib/string.h"

void cap_obj_init(CapObject *obj, OliveCapType type, void (*destroy)(CapObject *)) {
    obj->type = type;
    obj->refcount = 1;
    obj->immortal = (destroy == NULL);
    obj->destroy = destroy;
}

void cap_obj_ref(CapObject *obj) {
    if (!obj || obj->immortal) return;
    __atomic_fetch_add(&obj->refcount, 1, __ATOMIC_RELAXED);
}

void cap_obj_unref(CapObject *obj) {
    if (!obj || obj->immortal) return;
    u32 prev = __atomic_fetch_sub(&obj->refcount, 1, __ATOMIC_ACQ_REL);
    if (prev == 1 && obj->destroy) {
        obj->destroy(obj);
    }
}

void cap_table_init(CapTable *tbl) {
    memset(tbl, 0, sizeof(*tbl));
    spin_init(&tbl->lock);
}

void cap_table_destroy(CapTable *tbl) {
    for (u32 i = 0; i < CAP_TABLE_MAX; i++) {
        u64 flags = spin_lock_irqsave(&tbl->lock);
        CapObject *obj = tbl->slots[i].obj;
        tbl->slots[i].obj = NULL;
        tbl->slots[i].rights = 0;
        spin_unlock_irqrestore(&tbl->lock, flags);
        if (obj) {
            cap_obj_unref(obj);
        }
    }
}

u32 cap_table_insert(CapTable *tbl, CapObject *obj, u32 rights) {
    if (!obj) return 0;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    u32 h = 0;
    for (u32 i = 0; i < CAP_TABLE_MAX; i++) {
        if (!tbl->slots[i].obj) {
            tbl->slots[i].obj = obj;
            tbl->slots[i].rights = rights;
            h = i + 1;
            break;
        }
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    return h;
}

bool cap_table_insert_at(CapTable *tbl, u32 handle, CapObject *obj, u32 rights) {
    if (handle == 0 || handle > CAP_TABLE_MAX || !obj) return false;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    u32 idx = handle - 1;
    bool ok = false;
    if (!tbl->slots[idx].obj) {
        tbl->slots[idx].obj = obj;
        tbl->slots[idx].rights = rights;
        ok = true;
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    return ok;
}

i64 cap_table_lookup_any(CapTable *tbl, u32 handle, CapSlot *out) {
    if (handle == 0 || handle > CAP_TABLE_MAX) return OLIVE_ERR_BADCAP;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    CapSlot *s = &tbl->slots[handle - 1];
    i64 rc = OLIVE_ERR_BADCAP;
    if (s->obj) {
        if (out) *out = *s;
        rc = OLIVE_OK;
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    return rc;
}

i64 cap_table_lookup(CapTable *tbl, u32 handle, OliveCapType type, u32 req_rights, CapSlot *out) {
    if (handle == 0 || handle > CAP_TABLE_MAX) return OLIVE_ERR_BADCAP;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    CapSlot *s = &tbl->slots[handle - 1];
    i64 rc = OLIVE_ERR_BADCAP;
    if (s->obj) {
        if (s->obj->type != type) {
            rc = OLIVE_ERR_BADCAP;
        } else if ((s->rights & req_rights) != req_rights) {
            rc = OLIVE_ERR_ACCESS;
        } else {
            if (out) *out = *s;
            rc = OLIVE_OK;
        }
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    return rc;
}

i64 cap_table_lookup_any_ref(CapTable *tbl, u32 handle, CapSlot *out) {
    if (handle == 0 || handle > CAP_TABLE_MAX) return OLIVE_ERR_BADCAP;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    CapSlot *s = &tbl->slots[handle - 1];
    i64 rc = OLIVE_ERR_BADCAP;
    if (s->obj) {
        cap_obj_ref(s->obj);
        if (out) *out = *s;
        rc = OLIVE_OK;
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    return rc;
}

i64 cap_table_lookup_ref(CapTable *tbl, u32 handle, OliveCapType type, u32 req_rights, CapSlot *out) {
    CapSlot s;
    i64 rc = cap_table_lookup_any_ref(tbl, handle, &s);
    if (rc != OLIVE_OK) return rc;
    if (s.obj->type != type) {
        cap_obj_unref(s.obj);
        return OLIVE_ERR_BADCAP;
    }
    if ((s.rights & req_rights) != req_rights) {
        cap_obj_unref(s.obj);
        return OLIVE_ERR_ACCESS;
    }
    if (out) *out = s;
    return OLIVE_OK;
}

i64 cap_table_dup(CapTable *tbl, u32 src_handle, u32 rights_mask, u32 *out_handle) {
    if (src_handle == 0 || src_handle > CAP_TABLE_MAX) return OLIVE_ERR_BADCAP;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    CapSlot *s = &tbl->slots[src_handle - 1];
    if (!s->obj) {
        spin_unlock_irqrestore(&tbl->lock, flags);
        return OLIVE_ERR_BADCAP;
    }
    if (!(s->rights & RIGHT_DUPLICATE) || (rights_mask & ~s->rights) != 0) {
        spin_unlock_irqrestore(&tbl->lock, flags);
        return OLIVE_ERR_ACCESS;
    }
    u32 h = 0;
    for (u32 i = 0; i < CAP_TABLE_MAX; i++) {
        if (!tbl->slots[i].obj) {
            cap_obj_ref(s->obj);
            tbl->slots[i].obj = s->obj;
            tbl->slots[i].rights = rights_mask;
            h = i + 1;
            break;
        }
    }
    spin_unlock_irqrestore(&tbl->lock, flags);
    if (!h) return OLIVE_ERR_FULL;
    *out_handle = h;
    return OLIVE_OK;
}

i64 cap_table_close(CapTable *tbl, u32 handle) {
    if (handle == 0 || handle > CAP_TABLE_MAX) return OLIVE_ERR_BADCAP;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    CapSlot *s = &tbl->slots[handle - 1];
    if (!s->obj) {
        spin_unlock_irqrestore(&tbl->lock, flags);
        return OLIVE_ERR_BADCAP;
    }
    CapObject *obj = s->obj;
    s->obj = NULL;
    s->rights = 0;
    spin_unlock_irqrestore(&tbl->lock, flags);
    cap_obj_unref(obj);
    return OLIVE_OK;
}

static const char *cap_type_name(OliveCapType t) {
    switch (t) {
    case CAP_CONSOLE:      return "CONSOLE";
    case CAP_SYSINFO:      return "SYSINFO";
    case CAP_THREAD:       return "THREAD ";
    case CAP_PROCESS:      return "PROCESS";
    case CAP_ENDPOINT:     return "ENDPT  ";
    case CAP_CHANNEL:      return "CHANNEL";
    case CAP_NOTIFICATION: return "NOTIFY ";
    case CAP_VMO:          return "VMO    ";
    case CAP_IRQ:          return "IRQ    ";
    case CAP_MMIO:         return "MMIO   ";
    default:               return "NONE   ";
    }
}

static usize c_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize c_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

static usize c_hex(char *dst, usize pos, usize cap, u32 v) {
    static const char h[] = "0123456789abcdef";
    for (int i = 3; i >= 0 && pos + 1 < cap; i--) dst[pos++] = h[(v >> (i * 4)) & 0xF];
    return pos;
}

u32 cap_table_snapshot_text(CapTable *tbl, char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    u64 flags = spin_lock_irqsave(&tbl->lock);
    usize pos = 0;
    for (u32 i = 0; i < CAP_TABLE_MAX && pos + 64 < max_len; i++) {
        CapSlot *s = &tbl->slots[i];
        if (!s->obj) continue;
        pos = c_str(buf, pos, max_len, "  slot=");
        pos = c_u64(buf, pos, max_len, i + 1);
        pos = c_str(buf, pos, max_len, "  ");
        pos = c_str(buf, pos, max_len, cap_type_name(s->obj->type));
        pos = c_str(buf, pos, max_len, "  rights=0x");
        pos = c_hex(buf, pos, max_len, s->rights);
        pos = c_str(buf, pos, max_len, "  refs=");
        pos = c_u64(buf, pos, max_len, s->obj->refcount);
        pos = c_str(buf, pos, max_len, s->obj->immortal ? " (static)\n" : "\n");
    }
    buf[pos] = 0;
    spin_unlock_irqrestore(&tbl->lock, flags);
    return (u32)pos;
}
