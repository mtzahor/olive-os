#pragma once

#include <olive/types.h>
#include <olive/syscall.h>
#include "sync/spinlock.h"

#define CAP_TABLE_MAX 256

typedef struct CapObject CapObject;
struct CapObject {
    OliveCapType type;
    volatile u32 refcount;
    bool immortal;
    void (*destroy)(CapObject *obj);
};

typedef struct {
    CapObject *obj;
    u32 rights;
} CapSlot;

typedef struct {
    Spinlock lock;
    CapSlot slots[CAP_TABLE_MAX];
} CapTable;

void cap_obj_init(CapObject *obj, OliveCapType type, void (*destroy)(CapObject *));
void cap_obj_ref(CapObject *obj);
void cap_obj_unref(CapObject *obj);

void cap_table_init(CapTable *tbl);
void cap_table_destroy(CapTable *tbl);

/* Inserts obj with caller-owned reference into table (returns 1-based handle, or 0 if full). */
u32 cap_table_insert(CapTable *tbl, CapObject *obj, u32 rights);
/* Inserts at an explicit handle slot (for bootstrap init caps). */
bool cap_table_insert_at(CapTable *tbl, u32 handle, CapObject *obj, u32 rights);

i64 cap_table_lookup(CapTable *tbl, u32 handle, OliveCapType type, u32 req_rights, CapSlot *out);
i64 cap_table_lookup_any(CapTable *tbl, u32 handle, CapSlot *out);
i64 cap_table_lookup_ref(CapTable *tbl, u32 handle, OliveCapType type, u32 req_rights, CapSlot *out);
i64 cap_table_lookup_any_ref(CapTable *tbl, u32 handle, CapSlot *out);
i64 cap_table_dup(CapTable *tbl, u32 src_handle, u32 rights_mask, u32 *out_handle);
i64 cap_table_close(CapTable *tbl, u32 handle);
u32 cap_table_snapshot_text(CapTable *tbl, char *buf, usize max_len);
