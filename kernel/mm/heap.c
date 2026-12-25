#include "heap.h"
#include "pmm.h"
#include "vmm.h"
#include "lib/string.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"

#define HEAP_MAGIC       0x4F4C495648454150ULL /* "OLIVHEAP" */
#define HEAP_TAIL_CANARY 0xA55A0117E05C0DEULL
#define HEAP_FREE_POISON 0xDD
#define HEAP_INIT_PAGES  64                    /* 256 KiB initial kernel heap */
#define HEAP_MAX_ALLOC   (128ULL * 1024ULL * 1024ULL)

typedef struct HeapBlock {
    u64 magic;
    usize size;
    bool free;
    struct HeapBlock *next;
    struct HeapBlock *prev;
    usize req_size;
} HeapBlock;

STATIC_ASSERT((sizeof(HeapBlock) % 16) == 0, "HeapBlock must be 16-byte aligned");

static Spinlock g_heap_lock = SPINLOCK_INIT;
static HeapBlock *g_head = NULL;
static u64 g_heap_end = HEAP_VIRT_BASE;
static u64 g_total_bytes = 0;
static u64 g_used_bytes = 0;

static bool heap_grow(usize min_bytes) {
    usize pages = ALIGN_UP(min_bytes + sizeof(HeapBlock), PAGE_SIZE) / PAGE_SIZE;
    if (pages < 16) pages = 16;

    u64 start = g_heap_end;
    for (usize i = 0; i < pages; i++) {
        u64 frame = pmm_alloc_zero();
        if (frame == 0) {
            for (usize j = 0; j < i; j++) {
                u64 va = start + j * PAGE_SIZE;
                u64 pa = vmm_virt_to_phys(vmm_kernel_pml4(), va);
                vmm_unmap_page(vmm_kernel_pml4(), va);
                if (pa) pmm_free_frame(pa & PTE_ADDR_MASK);
            }
            return false;
        }
        if (!vmm_map_page(vmm_kernel_pml4(), start + i * PAGE_SIZE, frame, PTE_RW | PTE_NX)) {
            pmm_free_frame(frame);
            for (usize j = 0; j < i; j++) {
                u64 va = start + j * PAGE_SIZE;
                u64 pa = vmm_virt_to_phys(vmm_kernel_pml4(), va);
                vmm_unmap_page(vmm_kernel_pml4(), va);
                if (pa) pmm_free_frame(pa & PTE_ADDR_MASK);
            }
            return false;
        }
    }

    usize added = pages * PAGE_SIZE;
    g_heap_end += added;
    g_total_bytes += added;

    HeapBlock *blk = (HeapBlock *)start;
    blk->magic = HEAP_MAGIC;
    blk->size = added - sizeof(HeapBlock);
    blk->free = true;
    blk->next = NULL;
    blk->prev = NULL;
    blk->req_size = 0;

    if (!g_head) {
        g_head = blk;
        return true;
    }

    HeapBlock *tail = g_head;
    while (tail->next) tail = tail->next;
    tail->next = blk;
    blk->prev = tail;

    if (tail->free && (u8 *)tail + sizeof(HeapBlock) + tail->size == (u8 *)blk) {
        tail->size += sizeof(HeapBlock) + blk->size;
        tail->next = NULL;
    }
    return true;
}

void heap_init(void) {
    g_head = NULL;
    g_heap_end = HEAP_VIRT_BASE;
    g_total_bytes = 0;
    g_used_bytes = 0;
    kassert(heap_grow(HEAP_INIT_PAGES * PAGE_SIZE));
}

void *kmalloc(usize size) {
    if (size == 0 || size > HEAP_MAX_ALLOC) return NULL;
    usize alloc_sz = ALIGN_UP(size + sizeof(u64), 16);

    u64 flags = spin_lock_irqsave(&g_heap_lock);
    void *res = NULL;
    for (int attempt = 0; attempt < 2; attempt++) {
        for (HeapBlock *b = g_head; b; b = b->next) {
            if (b->magic != HEAP_MAGIC) {
                spin_unlock_irqrestore(&g_heap_lock, flags);
                kpanic("Heap corruption detected at %p", b);
            }
            if (!b->free || b->size < alloc_sz) continue;

            if (b->size >= alloc_sz + sizeof(HeapBlock) + 32) {
                HeapBlock *split = (HeapBlock *)((u8 *)b + sizeof(HeapBlock) + alloc_sz);
                split->magic = HEAP_MAGIC;
                split->size = b->size - alloc_sz - sizeof(HeapBlock);
                split->free = true;
                split->prev = b;
                split->next = b->next;
                split->req_size = 0;
                if (b->next) b->next->prev = split;
                b->next = split;
                b->size = alloc_sz;
            }
            b->free = false;
            b->req_size = size;
            g_used_bytes += b->size;
            res = (u8 *)b + sizeof(HeapBlock);
            u64 canary = HEAP_TAIL_CANARY;
            memcpy((u8 *)res + size, &canary, sizeof(canary));
            goto out;
        }
        if (!heap_grow(alloc_sz)) break;
    }
out:
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return res;
}

void *kzalloc(usize size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (!ptr) return;
    u64 flags = spin_lock_irqsave(&g_heap_lock);
    u64 addr = (u64)ptr;
    if (addr < HEAP_VIRT_BASE + sizeof(HeapBlock) || addr >= g_heap_end || !IS_ALIGNED(addr, 16)) {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        kpanic("kfree: out-of-range or unaligned pointer %p", ptr);
    }
    HeapBlock *b = (HeapBlock *)((u8 *)ptr - sizeof(HeapBlock));
    if (b->magic != HEAP_MAGIC) {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        kpanic("kfree: invalid pointer or corrupted header at %p", ptr);
    }
    if (b->free) {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        kpanic("kfree: double free at %p", ptr);
    }
    if (b->req_size + sizeof(u64) > b->size) {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        kpanic("kfree: corrupted req_size at %p", ptr);
    }
    u64 canary = 0;
    memcpy(&canary, (const u8 *)ptr + b->req_size, sizeof(canary));
    if (canary != HEAP_TAIL_CANARY) {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        kpanic("kfree: heap buffer overflow canary corrupted at %p", ptr);
    }

    usize poison_len = b->req_size;
    if (poison_len > 256) poison_len = 256;
    memset(ptr, HEAP_FREE_POISON, poison_len);

    b->free = true;
    b->req_size = 0;
    g_used_bytes -= b->size;

    if (b->next && b->next->free &&
        (u8 *)b + sizeof(HeapBlock) + b->size == (u8 *)b->next) {
        b->size += sizeof(HeapBlock) + b->next->size;
        b->next = b->next->next;
        if (b->next) b->next->prev = b;
    }
    if (b->prev && b->prev->free &&
        (u8 *)b->prev + sizeof(HeapBlock) + b->prev->size == (u8 *)b) {
        b->prev->size += sizeof(HeapBlock) + b->size;
        b->prev->next = b->next;
        if (b->next) b->next->prev = b->prev;
    }
    spin_unlock_irqrestore(&g_heap_lock, flags);
}

u64 heap_used_bytes(void) {
    return g_used_bytes;
}

u64 heap_total_bytes(void) {
    return g_total_bytes;
}
