// SPDX-License-Identifier: MIT
/*
 * swos/syscall/syscall.hpp
 *
 * Umbrella header for the SWOS syscall layer (stage 3): the trust
 * boundary between kernel code (stages 1-2) and untrusted code
 * (the stage-4 Lua/WASM runtime and anything app-shaped).
 *
 *   abi.hpp       flat Request/Response ABI, Status vocabulary
 *   registry.hpp  constexpr call table, dispatch()
 *   table.hpp     capability ObjectTable (generation handles)
 *   gate.hpp      guest admission + per-second call budgets
 *   builtins.hpp  the 13 built-in calls over stage-2 modules
 *   client.hpp    guest-side typed stubs (syscall("ping", 41))
 */

#pragma once

#include "swos/syscall/abi.hpp"
#include "swos/syscall/registry.hpp"
#include "swos/syscall/table.hpp"
#include "swos/syscall/gate.hpp"
#include "swos/syscall/builtins.hpp"
#include "swos/syscall/client.hpp"
