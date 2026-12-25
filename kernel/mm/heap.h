#pragma once

#include <olive/types.h>

void  heap_init(void);
void *kmalloc(usize size);
void *kzalloc(usize size);
void  kfree(void *ptr);

u64   heap_used_bytes(void);
u64   heap_total_bytes(void);
