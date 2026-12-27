// SPDX-License-Identifier: MIT
/*
 * swos/os/os.hpp
 *
 * Umbrella header for the OS module: the AUTOSAR-like lifecycle layer.
 * Applications include this file only.
 *
 *   module.hpp   — the Module contract (init/start/stop)
 *   system.hpp   — System: ordered registry, bringup/shutdown, stats
 *   reboot.hpp   — request_reboot() + RebootReason
 */

#pragma once

#include "swos/os/module.hpp"
#include "swos/os/system.hpp"
#include "swos/os/reboot.hpp"
