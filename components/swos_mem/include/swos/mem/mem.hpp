// SPDX-License-Identifier: MIT
/*
 * swos/mem/mem.hpp
 *
 * Umbrella header for the MEM module: deterministic memory services.
 *
 *   pool.hpp — Pool<T, N>: fixed-capacity object pools (RAII handles)
 *   heap.hpp — heap_info(): ESP-IDF heap telemetry for health screens
 */

#pragma once

#include "swos/mem/pool.hpp"
#include "swos/mem/heap.hpp"
