// SPDX-License-Identifier: MIT
/*
 * smoke_lua.cpp — header self-check for the lua component: the pinned
 * Lua is 5.4, every public header compiles, a sandboxed VM loads a
 * chunk, calls back into it and closes without leaking one arena
 * byte. Compiled by test/Makefile alongside the suite.
 */

#include "swos/lua/lua.hpp"

#include <cstdio>

int main()
{
    static_assert(LUA_VERSION_NUM == 504, "pinned Lua 5.4");
    static_assert(swos::lua::detail::kTrampSlots == 8,
                  "bridge slots mirror the syscall trampoline table");
    static_assert(std::is_trivially_copyable_v<swos::lua::GuestEvent>,
                  "guest events must stay flat");

    swos::lua::LuaApp app{{/*heap_bytes=*/32 * 1024,
                           /*instr_budget=*/100000}};
    if (!app.alive()) {
        std::printf("smoke: VM construction failed\n");
        return 1;
    }
    app.set_global_u32("SW_N", 41); // capability-word injection path
    if (app.load_source("answer = SW_N + 1", "smoke") !=
        swos::lua::RunStatus::Ok) {
        std::printf("smoke: load failed: %s\n", app.last_error());
        return 1;
    }
    swos::lua::Word ret = 0;
    if (!app.get_global_u32("answer", &ret) || ret != 42) {
        std::printf("smoke: top-level did not run under its env (got %lu)\n",
                    static_cast<unsigned long>(ret));
        return 1;
    }
    app.close();
    if (app.leak_bytes() != 0) {
        std::printf("smoke: %zu arena bytes leaked\n", app.leak_bytes());
        return 1;
    }
    std::printf("smoke_lua: ok\n");
    return 0;
}
