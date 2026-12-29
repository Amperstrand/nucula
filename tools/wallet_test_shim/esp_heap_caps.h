#pragma once
// fork: wallet_nvs.cpp asks the heap for its largest free block before a
// proof load. The shim has one flat heap, so every block is large enough.
#include <cstddef>
#include <cstdint>
#define MALLOC_CAP_8BIT (1u << 2)
#define MALLOC_CAP_DEFAULT (1u)
inline size_t heap_caps_get_free_size(uint32_t) { return SIZE_MAX / 2; }
inline size_t heap_caps_get_largest_free_block(uint32_t) { return SIZE_MAX / 2; }
