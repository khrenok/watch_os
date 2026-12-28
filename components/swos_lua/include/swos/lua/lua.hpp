// SPDX-License-Identifier: MIT
/*
 * swos/lua/lua.hpp
 *
 * Umbrella header for the SWOS LUA module: the stage-4 application
 * runtime. Untrusted application code runs as Lua 5.4 source inside a
 * budgeted VM whose only door to the system is the stage-3 syscall
 * boundary.
 *
 *   heap.hpp    — SandboxHeap: bounded arena allocator with telemetry
 *   runtime.hpp — LuaApp: sandboxed VM lifecycle + budgets
 *   bridge.hpp  — GuestEvent queue + the `sys.*` bindings (Caller hook)
 *
 * Layering (four-layer SWOS architecture):
 *
 *   FreeRTOS / swos_rtos  — kernel + RAII wrapper     (stages 1)
 *   AUTOSAR modules       — os/com/mem/io/wdg          (stage 2)
 *   swos_syscall          — trust boundary            (stage 3)
 *   swos_lua (THIS)       — application runtime        (stage 4)
 *
 * The Lua runtime never links a kernel module directly: it talks to
 * the system through a syscall::Caller hook, exactly like the stage-3
 * C++ guest. WASM can later sit beside it behind the same contract.
 */

#pragma once

#include "swos/lua/heap.hpp"
#include "swos/lua/runtime.hpp"
#include "swos/lua/bridge.hpp"
