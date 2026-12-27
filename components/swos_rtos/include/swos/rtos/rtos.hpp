// SPDX-License-Identifier: MIT
/*
 * swos/rtos/rtos.hpp
 *
 * Umbrella header: the entire RAII kernel layer in one include.
 * AUTOSAR-like modules and the syscall layer depend on this file only.
 */

#pragma once

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/panic.hpp"
#include "swos/rtos/task.hpp"
#include "swos/rtos/mutex.hpp"
#include "swos/rtos/semaphore.hpp"
#include "swos/rtos/queue.hpp"
#include "swos/rtos/event_group.hpp"
#include "swos/rtos/timer.hpp"
#include "swos/rtos/critical.hpp"
