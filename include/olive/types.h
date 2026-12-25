#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;

typedef uintptr_t usize;
typedef intptr_t  isize;

#define ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1))
#define IS_ALIGNED(x, a) (((x) & ((a) - 1)) == 0)

#define PAGE_SIZE  4096ULL
#define PAGE_SHIFT 12

#define HHDM_BASE   0xFFFF800000000000ULL
#define FB_VIRT     0xFFFF900000000000ULL
#define KERNEL_BASE 0xFFFFFFFF80000000ULL

#define STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#define PACKED     __attribute__((packed))
#define NORETURN   __attribute__((noreturn))
#define UNUSED     __attribute__((unused))
#define SECTION(s) __attribute__((section(s)))
