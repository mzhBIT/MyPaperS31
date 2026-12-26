#pragma once
#include <cstddef>
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
inline void *heap_caps_malloc(size_t size, unsigned) { return std::malloc(size); }
inline void heap_caps_free(void *ptr) { std::free(ptr); }
inline size_t heap_caps_get_free_size(unsigned) { return size_t(1) << 30; }
inline size_t heap_caps_get_largest_free_block(unsigned) { return size_t(1) << 30; }
