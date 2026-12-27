#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *test_heap_malloc(size_t size, unsigned caps);
void *test_heap_calloc(size_t count, size_t size, unsigned caps);
void *test_heap_aligned_alloc(size_t alignment, size_t size, unsigned caps);
void *test_heap_realloc(void *ptr, size_t size, unsigned caps);
size_t test_heap_get_free_size(unsigned caps);
size_t test_heap_get_largest_free_block(unsigned caps);
void test_heap_free(void *ptr);
#define heap_caps_malloc test_heap_malloc
#define heap_caps_calloc test_heap_calloc
#define heap_caps_aligned_alloc test_heap_aligned_alloc
#define heap_caps_realloc test_heap_realloc
#define heap_caps_get_free_size test_heap_get_free_size
#define heap_caps_get_largest_free_block test_heap_get_largest_free_block
#define heap_caps_free test_heap_free
#define free test_heap_free
