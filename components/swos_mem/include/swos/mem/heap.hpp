// SPDX-License-Identifier: MIT
/*
 * swos/mem/heap.hpp
 *
 * Heap telemetry: the fragmenting heap is a SECOND-class citizen in
 * SWOS (pools are first class), but the ESP-IDF heap still backs
 * stdlib allocations, task stacks and one-off runtime needs. This is
 * the read-only window used by health monitoring.
 *
 * On the target: heap_caps numbers for 8-bit-capable memory.
 * On the host: all zeros (no IDF heap to ask).
 */

#pragma once

#include <cstddef>

#include "swos/rtos/panic.hpp" // SWOS_ON_IDF

#if SWOS_ON_IDF
#include "esp_heap_caps.h"
#endif

namespace swos::mem {

struct HeapInfo {
    std::size_t free_bytes;          // total free, 8-bit-capable
    std::size_t largest_free_block;  // fragmentation gauge
    std::size_t min_free_ever;       // watermark since boot
};

inline HeapInfo heap_info()
{
#if SWOS_ON_IDF
    return HeapInfo{
        heap_caps_get_free_size(MALLOC_CAP_8BIT),
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
        heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
    };
#else
    return HeapInfo{0, 0, 0}; // host stub: no heap to interrogate
#endif
}

} // namespace swos::mem
