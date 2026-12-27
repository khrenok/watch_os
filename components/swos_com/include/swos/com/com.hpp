// SPDX-License-Identifier: MIT
/*
 * swos/com/com.hpp
 *
 * Umbrella header for the COM module: deferred callbacks + typed
 * signals ("last is best") on top of the RAII kernel layer.
 *
 *   dispatcher.hpp — Dispatcher: run posted callbacks in one task
 *   signal.hpp    — Signal<T>: publish/subscribe with coalescing
 */

#pragma once

#include "swos/com/dispatcher.hpp"
#include "swos/com/signal.hpp"
