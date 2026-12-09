#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *host_malloc(size_t, unsigned);
void *host_calloc(size_t, size_t, unsigned);
void host_free(void *);
#define heap_caps_malloc host_malloc
#define heap_caps_calloc host_calloc
#define heap_caps_free host_free
