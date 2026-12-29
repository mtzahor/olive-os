#pragma once

#include <olive/types.h>

void kprintf(const char *fmt, ...);
void kprintf_panic(const char *fmt, ...);
void kputs_raw(const char *s, usize len);
usize klog_copy(char *dst, usize max_len);
NORETURN void kpanic(const char *fmt, ...);

#define kassert(cond) do { \
    if (!(cond)) { \
        kpanic("Assertion failed at %s:%d: %s", __FILE__, __LINE__, #cond); \
    } \
} while (0)
