#pragma once
#include <stddef.h>
enum { MALLOC_CAP_INTERNAL=1, MALLOC_CAP_DMA=2 };
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);
void heap_caps_free(void *p);
