#pragma once
#include <olive/types.h>
#include <stddef.h>

void *kmalloc(usize size);
void *kzalloc(usize size);
void  kfree(void *ptr);
