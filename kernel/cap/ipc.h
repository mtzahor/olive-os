#pragma once

#include "cap.h"
#include "sync/spinlock.h"

struct Thread;
struct Process;

/* Asynchronous bidirectional capability-passing Channel */
#define CHAN_QUEUE_CAP 64

typedef struct {
    u64 tag;
    u32 data_len;
    u32 cap_count;
    u8  data[OLIVE_MSG_MAX_DATA];
    CapObject *caps[OLIVE_MSG_MAX_CAPS];
    u32 cap_rights[OLIVE_MSG_MAX_CAPS];
    u32 sender_pid;
} KernelMsg;

typedef struct ChannelObj {
    CapObject header;
    Spinlock lock;
    struct ChannelObj *peer;
    struct ChannelObj *destroy_next;
    bool peer_closed;
    KernelMsg queue[CHAN_QUEUE_CAP];
    u32 head;
    u32 tail;
    u32 count;
    struct Thread *waiters;
} ChannelObj;

i64 channel_create_pair(ChannelObj **out_a, ChannelObj **out_b);
i64 channel_send(ChannelObj *src, struct Process *sender, const OliveMsg *msg);
i64 channel_recv(ChannelObj *dst, struct Process *receiver, OliveMsg *out);
i64 channel_try_recv(ChannelObj *dst, struct Process *receiver, OliveMsg *out);

/* Lightweight 64-bit signal Notification */
typedef struct {
    CapObject header;
    Spinlock lock;
    bool closed;
    u64 pending;
    struct Thread *waiters;
} NotifyObj;

NotifyObj *notify_create(void);
void notify_signal(NotifyObj *n, u64 bits);
i64  notify_wait(NotifyObj *n, u64 *bits_out);

/* Synchronous rendezvous Endpoint (Call / Recv / Reply) */
typedef struct EndpointObj {
    CapObject header;
    Spinlock lock;
    bool closed;
    struct Thread *callers;
    struct Thread *servers;
    struct Thread *active_caller;
    struct Thread *active_server;
} EndpointObj;

EndpointObj *endpoint_create(void);
i64 endpoint_call(EndpointObj *ep, const OliveIpcMsg *req, OliveIpcMsg *resp);
i64 endpoint_recv(EndpointObj *ep, OliveIpcMsg *out);
i64 endpoint_reply(EndpointObj *ep, const OliveIpcMsg *resp);
void endpoint_on_thread_exit(struct Thread *t);

/* Virtual Memory Object (zero-copy shared memory backed by PMM frames) */
typedef struct {
    CapObject header;
    usize num_pages;
    u64 *frames; /* array of physical frame addresses */
} VmoObj;

VmoObj *vmo_create(usize size_bytes);
i64 vmo_map(VmoObj *vmo, struct Process *proc, u64 hint_va, u64 prot, u64 *out_va);
