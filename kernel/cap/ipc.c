#include "ipc.h"
#include "gpu/intel_xe_internal.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

/* Global lock for channel peer teardown ordering (avoids AB/BA deadlock). */
static Spinlock g_chan_lock = SPINLOCK_INIT;

static void waitq_push(Thread **head, Thread *t) {
    t->wait_next = NULL;
    if (!*head) {
        *head = t;
        return;
    }
    Thread *cur = *head;
    while (cur->wait_next) cur = cur->wait_next;
    cur->wait_next = t;
}

static Thread *waitq_pop(Thread **head) {
    Thread *t = *head;
    if (!t) return NULL;
    *head = t->wait_next;
    t->wait_next = NULL;
    return t;
}

static void waitq_remove(Thread **head, Thread *target) {
    Thread **pp = head;
    while (*pp) {
        if (*pp == target) {
            *pp = target->wait_next;
            target->wait_next = NULL;
            return;
        }
        pp = &(*pp)->wait_next;
    }
}

/* ---- Channel ---- */
static ChannelObj *g_chan_dead_head = NULL;
static bool g_chan_draining = false;

static void channel_destroy(CapObject *obj) {
    u64 flags = spin_lock_irqsave(&g_chan_lock);
    ChannelObj *c = (ChannelObj *)obj;
    if (c->peer) {
        c->peer->peer_closed = true;
        c->peer->peer = NULL;
        Thread *w;
        while ((w = waitq_pop(&c->peer->waiters)) != NULL) {
            sched_wake(w);
        }
        c->peer = NULL;
    }
    {
        Thread *w;
        while ((w = waitq_pop(&c->waiters)) != NULL) {
            sched_wake(w);
        }
    }
    c->destroy_next = g_chan_dead_head;
    g_chan_dead_head = c;
    if (g_chan_draining) {
        spin_unlock_irqrestore(&g_chan_lock, flags);
        return;
    }
    g_chan_draining = true;

    while (g_chan_dead_head != NULL) {
        ChannelObj *cur = g_chan_dead_head;
        if (cur->count > 0) {
            KernelMsg *m = &cur->queue[cur->head];
            CapObject *msg_caps[OLIVE_MSG_MAX_CAPS];
            u32 msg_cap_cnt = 0;
            for (u32 i = 0; i < m->cap_count && i < OLIVE_MSG_MAX_CAPS; i++) {
                if (m->caps[i]) {
                    msg_caps[msg_cap_cnt++] = m->caps[i];
                    m->caps[i] = NULL;
                }
            }
            cur->head = (cur->head + 1) % CHAN_QUEUE_CAP;
            cur->count--;
            spin_unlock_irqrestore(&g_chan_lock, flags);
            for (u32 i = 0; i < msg_cap_cnt; i++) {
                cap_obj_unref(msg_caps[i]);
            }
            flags = spin_lock_irqsave(&g_chan_lock);
        } else {
            g_chan_dead_head = cur->destroy_next;
            cur->destroy_next = NULL;
            spin_unlock_irqrestore(&g_chan_lock, flags);
            kfree(cur);
            flags = spin_lock_irqsave(&g_chan_lock);
        }
    }
    g_chan_draining = false;
    spin_unlock_irqrestore(&g_chan_lock, flags);
}

i64 channel_create_pair(ChannelObj **out_a, ChannelObj **out_b) {
    ChannelObj *a = (ChannelObj *)kzalloc(sizeof(ChannelObj));
    ChannelObj *b = (ChannelObj *)kzalloc(sizeof(ChannelObj));
    if (!a || !b) {
        kfree(a);
        kfree(b);
        return OLIVE_ERR_NOMEM;
    }
    cap_obj_init(&a->header, CAP_CHANNEL, channel_destroy);
    cap_obj_init(&b->header, CAP_CHANNEL, channel_destroy);
    spin_init(&a->lock);
    spin_init(&b->lock);
    a->peer = b;
    b->peer = a;
    *out_a = a;
    *out_b = b;
    return OLIVE_OK;
}

i64 channel_send(ChannelObj *src, Process *sender, const OliveMsg *msg) {
    if (msg->data_len > OLIVE_MSG_MAX_DATA || msg->cap_count > OLIVE_MSG_MAX_CAPS) {
        return OLIVE_ERR_INVAL;
    }

    CapSlot resolved[OLIVE_MSG_MAX_CAPS];
    for (u32 i = 0; i < msg->cap_count; i++) {
        i64 rc = cap_table_lookup_any_ref(&sender->caps, msg->caps[i], &resolved[i]);
        if (rc != OLIVE_OK) {
            for (u32 j = 0; j < i; j++) cap_obj_unref(resolved[j].obj);
            return rc;
        }
        if (!(resolved[i].rights & RIGHT_GRANT)) {
            for (u32 j = 0; j <= i; j++) cap_obj_unref(resolved[j].obj);
            return OLIVE_ERR_ACCESS;
        }
    }

    u64 flags = spin_lock_irqsave(&g_chan_lock);
    ChannelObj *peer = src->peer;
    if (!peer) {
        spin_unlock_irqrestore(&g_chan_lock, flags);
        for (u32 i = 0; i < msg->cap_count; i++) cap_obj_unref(resolved[i].obj);
        return OLIVE_ERR_CLOSED;
    }
    for (u32 i = 0; i < msg->cap_count; i++) {
        if (resolved[i].obj == &peer->header) {
            spin_unlock_irqrestore(&g_chan_lock, flags);
            for (u32 j = 0; j < msg->cap_count; j++) cap_obj_unref(resolved[j].obj);
            return OLIVE_ERR_INVAL;
        }
    }
    if (peer->count >= CHAN_QUEUE_CAP) {
        spin_unlock_irqrestore(&g_chan_lock, flags);
        for (u32 i = 0; i < msg->cap_count; i++) cap_obj_unref(resolved[i].obj);
        return OLIVE_ERR_FULL;
    }

    KernelMsg *slot = &peer->queue[peer->tail];
    slot->tag = msg->tag;
    slot->data_len = msg->data_len;
    slot->cap_count = msg->cap_count;
    slot->sender_pid = sender ? sender->pid : 0U;
    if (msg->data_len > 0) memcpy(slot->data, msg->data, msg->data_len);
    for (u32 i = 0; i < msg->cap_count; i++) {
        /* Transfer the ref acquired by cap_table_lookup_any_ref directly into slot */
        slot->caps[i] = resolved[i].obj;
        slot->cap_rights[i] = resolved[i].rights;
    }

    peer->tail = (peer->tail + 1) % CHAN_QUEUE_CAP;
    peer->count++;

    Thread *w = waitq_pop(&peer->waiters);
    if (w) sched_wake(w);
    spin_unlock_irqrestore(&g_chan_lock, flags);
    return OLIVE_OK;
}

static i64 channel_pop_locked(ChannelObj *dst, Process *receiver, OliveMsg *out, u64 flags) {
    KernelMsg *m = &dst->queue[dst->head];
    KernelMsg local = *m;
    for (u32 i = 0; i < m->cap_count; i++) m->caps[i] = NULL;
    dst->head = (dst->head + 1) % CHAN_QUEUE_CAP;
    dst->count--;
    spin_unlock_irqrestore(&g_chan_lock, flags);

    memset(out, 0, sizeof(*out));
    out->tag = local.tag;
    out->data_len = local.data_len;
    out->cap_count = local.cap_count;
    out->sender_pid = local.sender_pid;
    if (local.data_len > 0) memcpy(out->data, local.data, local.data_len);
    for (u32 i = 0; i < local.cap_count; i++) {
        u32 h = cap_table_insert(&receiver->caps, local.caps[i], local.cap_rights[i]);
        if (h == 0) {
            cap_obj_unref(local.caps[i]);
            out->caps[i] = 0;
        } else {
            out->caps[i] = h;
        }
    }
    return OLIVE_OK;
}

i64 channel_try_recv(ChannelObj *dst, Process *receiver, OliveMsg *out) {
    u64 flags = spin_lock_irqsave(&g_chan_lock);
    if (dst->count > 0) {
        return channel_pop_locked(dst, receiver, out, flags);
    }
    bool closed = dst->peer_closed;
    spin_unlock_irqrestore(&g_chan_lock, flags);
    return closed ? OLIVE_ERR_CLOSED : OLIVE_ERR_AGAIN;
}

i64 channel_recv(ChannelObj *dst, Process *receiver, OliveMsg *out) {
    for (;;) {
        u64 flags = spin_lock_irqsave(&g_chan_lock);
        if (dst->count > 0) {
            return channel_pop_locked(dst, receiver, out, flags);
        }
        Thread *cur = sched_current();
        if (cur && (cur->kill_pending || (cur->proc && cur->proc->killed))) {
            spin_unlock_irqrestore(&g_chan_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        if (dst->peer_closed) {
            spin_unlock_irqrestore(&g_chan_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        waitq_push(&dst->waiters, cur);
        sched_block_release(&g_chan_lock);
        if (cur && (cur->kill_pending || (cur->proc && cur->proc->killed))) {
            spin_lock(&g_chan_lock);
            waitq_remove(&dst->waiters, cur);
            spin_unlock_irqrestore(&g_chan_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        irq_restore(flags);
    }
}

/* ---- Notification ---- */
static void notify_destroy(CapObject *obj) {
    NotifyObj *n = (NotifyObj *)obj;
    u64 flags = spin_lock_irqsave(&n->lock);
    n->closed = true;
    Thread *w;
    while ((w = waitq_pop(&n->waiters)) != NULL) {
        sched_wake(w);
    }
    spin_unlock_irqrestore(&n->lock, flags);
    kfree(n);
}

NotifyObj *notify_create(void) {
    NotifyObj *n = (NotifyObj *)kzalloc(sizeof(NotifyObj));
    if (!n) return NULL;
    spin_init(&n->lock);
    cap_obj_init(&n->header, CAP_NOTIFICATION, notify_destroy);
    return n;
}

void notify_signal(NotifyObj *n, u64 bits) {
    u64 flags = spin_lock_irqsave(&n->lock);
    n->pending |= bits;
    Thread *w = waitq_pop(&n->waiters);
    if (w) sched_wake(w);
    spin_unlock_irqrestore(&n->lock, flags);
}

i64 notify_wait(NotifyObj *n, u64 *bits_out) {
    for (;;) {
        u64 flags = spin_lock_irqsave(&n->lock);
        if (n->pending != 0) {
            *bits_out = n->pending;
            n->pending = 0;
            spin_unlock_irqrestore(&n->lock, flags);
            return OLIVE_OK;
        }
        Thread *cur = sched_current();
        if (n->closed || (cur && (cur->kill_pending || (cur->proc && cur->proc->killed)))) {
            spin_unlock_irqrestore(&n->lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        waitq_push(&n->waiters, cur);
        sched_block_release(&n->lock);
        if (n->closed || (cur && (cur->kill_pending || (cur->proc && cur->proc->killed)))) {
            spin_lock(&n->lock);
            waitq_remove(&n->waiters, cur);
            spin_unlock_irqrestore(&n->lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        irq_restore(flags);
    }
}

/* ---- Synchronous Endpoint ---- */
static void endpoint_destroy(CapObject *obj) {
    EndpointObj *ep = (EndpointObj *)obj;
    u64 flags = spin_lock_irqsave(&ep->lock);
    ep->closed = true;
    Thread *w;
    while ((w = waitq_pop(&ep->callers)) != NULL) {
        sched_wake(w);
    }
    while ((w = waitq_pop(&ep->servers)) != NULL) {
        sched_wake(w);
    }
    ep->active_caller = NULL;
    ep->active_server = NULL;
    spin_unlock_irqrestore(&ep->lock, flags);
    kfree(ep);
}

EndpointObj *endpoint_create(void) {
    EndpointObj *ep = (EndpointObj *)kzalloc(sizeof(EndpointObj));
    if (!ep) return NULL;
    spin_init(&ep->lock);
    cap_obj_init(&ep->header, CAP_ENDPOINT, endpoint_destroy);
    return ep;
}

i64 endpoint_call(EndpointObj *ep, const OliveIpcMsg *req, OliveIpcMsg *resp) {
    u64 flags = spin_lock_irqsave(&ep->lock);
    Thread *cur = sched_current();
    if (!cur || ep->closed || cur->kill_pending || (cur->proc && cur->proc->killed)) {
        spin_unlock_irqrestore(&ep->lock, flags);
        return OLIVE_ERR_CLOSED;
    }
    cur->ipc_req = *req;
    cur->ipc_failed = false;
    memset(&cur->ipc_resp, 0, sizeof(cur->ipc_resp));
    waitq_push(&ep->callers, cur);

    if (!ep->active_caller) {
        Thread *srv = waitq_pop(&ep->servers);
        if (srv) sched_wake(srv);
    }

    sched_block_release(&ep->lock);
    if (ep->closed || cur->ipc_failed || cur->kill_pending || (cur->proc && cur->proc->killed)) {
        spin_lock(&ep->lock);
        waitq_remove(&ep->callers, cur);
        if (ep->active_caller == cur) {
            Thread *srv = ep->active_server;
            bool drop_srv_ref = false;
            ep->active_caller = NULL;
            ep->active_server = NULL;
            if (srv && srv->active_ep == ep) {
                srv->active_ep = NULL;
                drop_srv_ref = true;
            }
            Thread *w = waitq_pop(&ep->servers);
            if (w) sched_wake(w);
            spin_unlock_irqrestore(&ep->lock, flags);
            if (drop_srv_ref) cap_obj_unref(&ep->header);
            return OLIVE_ERR_CLOSED;
        }
        spin_unlock_irqrestore(&ep->lock, flags);
        return OLIVE_ERR_CLOSED;
    }
    *resp = cur->ipc_resp;
    irq_restore(flags);
    return OLIVE_OK;
}

i64 endpoint_recv(EndpointObj *ep, OliveIpcMsg *out) {
    for (;;) {
        u64 flags = spin_lock_irqsave(&ep->lock);
        Thread *cur = sched_current();
        if (!cur || ep->closed || cur->kill_pending || (cur->proc && cur->proc->killed)) {
            spin_unlock_irqrestore(&ep->lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        if (cur->active_ep != NULL) {
            spin_unlock_irqrestore(&ep->lock, flags);
            return OLIVE_ERR_BUSY;
        }
        if (!ep->active_caller) {
            Thread *caller = waitq_pop(&ep->callers);
            if (caller) {
                ep->active_caller = caller;
                ep->active_server = cur;
                cap_obj_ref(&ep->header);
                cur->active_ep = ep;
                *out = caller->ipc_req;
                spin_unlock_irqrestore(&ep->lock, flags);
                return OLIVE_OK;
            }
        }
        waitq_push(&ep->servers, cur);
        sched_block_release(&ep->lock);
        if (ep->closed || cur->kill_pending || (cur->proc && cur->proc->killed)) {
            spin_lock(&ep->lock);
            waitq_remove(&ep->servers, cur);
            spin_unlock_irqrestore(&ep->lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        irq_restore(flags);
    }
}

i64 endpoint_reply(EndpointObj *ep, const OliveIpcMsg *resp) {
    u64 flags = spin_lock_irqsave(&ep->lock);
    Thread *cur = sched_current();
    Thread *caller = ep->active_caller;
    if (!caller) {
        bool release_ep = (cur && cur->active_ep == ep);
        if (release_ep) cur->active_ep = NULL;
        spin_unlock_irqrestore(&ep->lock, flags);
        if (release_ep) cap_obj_unref(&ep->header);
        return OLIVE_ERR_EMPTY;
    }
    if (ep->active_server && cur != ep->active_server) {
        bool release_ep = (cur && cur->active_ep == ep);
        if (release_ep) cur->active_ep = NULL;
        spin_unlock_irqrestore(&ep->lock, flags);
        if (release_ep) cap_obj_unref(&ep->header);
        return OLIVE_ERR_ACCESS;
    }
    bool release_ep = (cur && cur->active_ep == ep);
    if (release_ep) cur->active_ep = NULL;
    ep->active_caller = NULL;
    ep->active_server = NULL;
    caller->ipc_resp = *resp;
    sched_wake(caller);
    if (ep->callers) {
        Thread *srv = waitq_pop(&ep->servers);
        if (srv) sched_wake(srv);
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    if (release_ep) cap_obj_unref(&ep->header);
    return OLIVE_OK;
}

void endpoint_on_thread_exit(Thread *t) {
    if (!t) return;
    EndpointObj *ep = __atomic_exchange_n(&t->active_ep, NULL, __ATOMIC_SEQ_CST);
    if (!ep) return;
    u64 flags = spin_lock_irqsave(&ep->lock);
    if (ep->active_server == t) {
        Thread *caller = ep->active_caller;
        ep->active_caller = NULL;
        ep->active_server = NULL;
        if (caller) {
            caller->ipc_failed = true;
            sched_wake(caller);
        }
        if (ep->callers) {
            Thread *srv = waitq_pop(&ep->servers);
            if (srv) sched_wake(srv);
        }
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    cap_obj_unref(&ep->header);
}

/* ---- Virtual Memory Object ---- */
static void vmo_destroy(CapObject *obj) {
    VmoObj *vmo = (VmoObj *)obj;
    if (vmo->frames) {
        for (usize i = 0; i < vmo->num_pages; i++) {
            if (vmo->frames[i]) pmm_free_frame(vmo->frames[i]);
        }
        kfree(vmo->frames);
    }
    kfree(vmo);
}

VmoObj *vmo_create(usize size_bytes) {
    if (size_bytes == 0) return NULL;
    usize pages = ALIGN_UP(size_bytes, PAGE_SIZE) / PAGE_SIZE;
    if (pages > 16384) return NULL;

    VmoObj *vmo = (VmoObj *)kzalloc(sizeof(VmoObj));
    if (!vmo) return NULL;
    vmo->frames = (u64 *)kzalloc(pages * sizeof(u64));
    if (!vmo->frames) {
        kfree(vmo);
        return NULL;
    }
    vmo->num_pages = pages;
    bool use_bcs_zero = (pages >= 64U && xe_bcs_ready());
    for (usize i = 0; i < pages; i++) {
        u64 f = use_bcs_zero ? pmm_alloc_frame() : pmm_alloc_zero();
        if (!f) {
            for (usize j = 0; j < i; j++) pmm_free_frame(vmo->frames[j]);
            kfree(vmo->frames);
            kfree(vmo);
            return NULL;
        }
        vmo->frames[i] = f;
    }
    if (use_bcs_zero && !xe_bcs_zero_pages(vmo->frames, pages)) {
        /* Fail-safe: guarantee zeroed memory on CPU if BCS0 zeroing fails */
        for (usize i = 0; i < pages; i++) {
            memset(phys_to_virt(vmo->frames[i]), 0, PAGE_SIZE);
        }
    }
    cap_obj_init(&vmo->header, CAP_VMO, vmo_destroy);
    return vmo;
}

i64 vmo_map(VmoObj *vmo, Process *proc, u64 hint_va, u64 prot, u64 *out_va) {
    /* Enforce W^X on VMO mappings */
    if ((prot & (VMO_PROT_WRITE | VMO_PROT_EXEC)) == (VMO_PROT_WRITE | VMO_PROT_EXEC)) {
        return OLIVE_ERR_INVAL;
    }
    u64 size = (u64)vmo->num_pages * PAGE_SIZE;
    u64 flags = spin_lock_irqsave(&proc->lock);
    u64 va = hint_va ? ALIGN_DOWN(hint_va, PAGE_SIZE) : proc->next_mmap_va;
    if (va < 0x1000 || va >= 0x00007FFF00000000ULL || size > 0x00007FFF00000000ULL - va) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return OLIVE_ERR_INVAL;
    }
    if (process_vma_overlaps_locked(proc, va, size)) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return OLIVE_ERR_BUSY;
    }
    i64 vma_rc = process_vma_add_locked(proc, va, size, &vmo->header, (u32)prot);
    if (vma_rc != OLIVE_OK) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return vma_rc;
    }

    u64 pte_flags = PTE_USER;
    if (prot & VMO_PROT_WRITE) pte_flags |= PTE_RW;
    if (!(prot & VMO_PROT_EXEC)) pte_flags |= PTE_NX;

    for (usize i = 0; i < vmo->num_pages; i++) {
        if (!vmm_map_page(proc->pml4_phys, va + (u64)i * PAGE_SIZE, vmo->frames[i], pte_flags)) {
            for (usize j = 0; j < i; j++) vmm_unmap_page(proc->pml4_phys, va + (u64)j * PAGE_SIZE);
            /* Roll back newly added VMA entry */
            for (u32 k = 0; k < PROC_MAX_VMAS; k++) {
                if (proc->vmas[k].used && proc->vmas[k].va == va && proc->vmas[k].size == size) {
                    proc->vmas[k].used = false;
                    proc->vmas[k].va = 0;
                    proc->vmas[k].size = 0;
                    proc->vmas[k].obj = NULL;
                    proc->vmas[k].prot = 0;
                    break;
                }
            }
            spin_unlock_irqrestore(&proc->lock, flags);
            cap_obj_unref(&vmo->header);
            return OLIVE_ERR_NOMEM;
        }
    }
    if (!hint_va) proc->next_mmap_va += size + PAGE_SIZE;
    spin_unlock_irqrestore(&proc->lock, flags);
    *out_va = va;
    return OLIVE_OK;
}
