#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "elf_load.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define MAX_FAKE_FRAMES 64

typedef struct {
    u64 va;
    u8 *mem;
} FakePage;

static FakePage g_pages[MAX_FAKE_FRAMES];
static usize g_page_cnt = 0;

static void reset_pages(void) {
    for (usize i = 0; i < g_page_cnt; i++) {
        free(g_pages[i].mem);
        g_pages[i].mem = NULL;
        g_pages[i].va = 0;
    }
    g_page_cnt = 0;
}

u64 pmm_alloc_zero(void) {
    if (g_page_cnt >= MAX_FAKE_FRAMES) return 0;
    u8 *m = (u8 *)calloc(1, PAGE_SIZE);
    if (!m) return 0;
    usize idx = g_page_cnt++;
    g_pages[idx].va = 0;
    g_pages[idx].mem = m;
    return (u64)(idx + 1) * PAGE_SIZE;
}

void pmm_free_frame(u64 phys) {
    (void)phys;
}

void *phys_to_virt(u64 phys) {
    usize idx = (usize)((phys & PTE_ADDR_MASK) / PAGE_SIZE);
    if (idx == 0 || idx > g_page_cnt) return NULL;
    return g_pages[idx - 1].mem;
}

u64 vmm_virt_to_phys(u64 pml4_phys, u64 va) {
    (void)pml4_phys;
    u64 base = ALIGN_DOWN(va, PAGE_SIZE);
    for (usize i = 0; i < g_page_cnt; i++) {
        if (g_pages[i].va == base && g_pages[i].mem) {
            return (u64)(i + 1) * PAGE_SIZE;
        }
    }
    return 0;
}

bool vmm_map_page(u64 pml4_phys, u64 va, u64 phys, u64 flags) {
    (void)pml4_phys;
    (void)flags;
    usize idx = (usize)((phys & PTE_ADDR_MASK) / PAGE_SIZE);
    if (idx == 0 || idx > g_page_cnt) return false;
    g_pages[idx - 1].va = ALIGN_DOWN(va, PAGE_SIZE);
    return true;
}

bool process_vma_overlaps_locked(Process *proc, u64 va, usize size) {
    (void)proc; (void)va; (void)size;
    return false;
}

void *kmalloc(usize n) { return malloc(n); }
void *kzalloc(usize n) { return calloc(1, n); }
void kfree(void *p) { free(p); }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    Process proc;
    memset(&proc, 0, sizeof(proc));
    proc.pml4_phys = 0x1000;
    u64 entry = 0;
    (void)elf_load_user(&proc, data, size, &entry);
    elf_free_proc_syms(&proc);
    reset_pages();
    return 0;
}
