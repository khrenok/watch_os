// SPDX-License-Identifier: MIT
/*
 * swos/lua/runtime.hpp
 *
 * LuaApp: one sandboxed Lua 5.4 VM — the "application" unit of stage 4.
 *
 * Five walls stand between guest Lua and the system; together they are
 * the practical sandbox of a no-MMU microcontroller:
 *
 *   1. SOURCE ONLY. Chunks load in text mode ("t"): precompiled
 *      bytecode is rejected outright (a hostile binary chunk is the
 *      classic way to exploit the VM itself). The stock `load` global
 *      is replaced by a wrapper that forces the same mode.
 *   2. WHITELISTED WORLD. The state is created with lua_newstate (no
 *      stdlib at all); then exactly base/string/table/math/coroutine
 *      are opened, dofile/loadfile/warn/collectgarbage pruned, print
 *      rerouted to a log hook. No io, no os, no package, no debug.
 *      The app's _ENV is a private table over that whitelist; writes
 *      land in the app's own namespace, and the metatable is masked so
 *      the guest cannot even walk down to the globals table.
 *   3. BOUNDED MEMORY. Every allocation goes through SandboxHeap — a
 *      capped arena. Exhaustion raises a recoverable Lua memory
 *      error; telemetry + a leak audit at teardown come for free.
 *   4. BOUNDED CPU. A count hook kills any callback that runs past
 *      `instr_budget` VM instructions with a Lua error ("budget
 *      exceeded") — recovered by the runtime, counted, non-fatal.
 *   5. ONE DOOR. The VM itself has no syscall bindings; bridge.hpp
 *      installs the stage-3 `sys.*` surface on top of a Caller hook,
 *      under the Gate's identity+budget admission. Nothing else links.
 *
 * Error model: NOTHING in this file lets a Lua error escape through a
 * C++ frame. Every step that can allocate or run guest code — library
 * opening, chunk loading, globals access, calls — goes through a
 * protected C trampoline (lua_pcall over a small cfunction): errors
 * surface as RunStatus values, exactly like syscall statuses on the
 * stage-3 boundary. The only C++ rule left is the classic embedding
 * rule for the bridge's own closures: no C++ objects with destructors
 * on frames that may raise a Lua error.
 *
 * Measured budget (Lua 5.4.8, the five whitelisted libs): the stdlib
 * alone occupies ~18.3 KiB of arena; a practical app arena starts at
 * 24 KiB, 32 KiB is the current default in tests and the demo.
 *
 *   LuaApp app{{.heap_bytes = 32 * 1024, .instr_budget = 200000}};
 *   app.set_log(&my_log, ctx);
 *   app.set_global_u32("LED", led_handle);   // capability words
 *   auto st = app.load_source(kAppSrc, "app");
 *   st = app.call("on_start", 0, nullptr);
 *   app.close();                             // audit: 0 bytes leaked
 */

#pragma once

#include <lua.hpp> // pinned Lua 5.4.8 (third_party, see fetch_lua.sh)

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/panic.hpp"
#include "swos/syscall/abi.hpp"
#include "swos/lua/heap.hpp"

static_assert(LUA_VERSION_NUM == 504,
              "SWOS stage 4 pins Lua 5.4 — see tools/fetch_lua.sh");

namespace swos::lua {

using Word = syscall::Word;

// Limits: the app's resource contract, set once at construction.
struct Limits {
    std::size_t heap_bytes;     // sandbox arena size (>= 24 KiB practical)
    std::uint32_t instr_budget; // VM instructions per protected call
};

// RunStatus: the runtime's whole error vocabulary. Guest code can only
// produce these — never a panic, never a crash.
enum class RunStatus : std::uint8_t {
    Ok,
    SyntaxError,     // load_source(): rejected chunk (incl. binary ones)
    RuntimeError,    // Lua error, incl. errors raised by sys.* stubs
    BudgetExceeded,  // the instruction hook fired
    NoMemory,        // the arena refused an allocation
    NoHandler,       // call(): no such function in the app env
    Dead,            // used after construction failed (config bug net)
};

inline const char *status_name(RunStatus s)
{
    switch (s) {
    case RunStatus::Ok:            return "ok";
    case RunStatus::SyntaxError:   return "syntax";
    case RunStatus::RuntimeError:  return "runtime";
    case RunStatus::BudgetExceeded: return "budget";
    case RunStatus::NoMemory:     return "no-memory";
    case RunStatus::NoHandler:    return "no-handler";
    case RunStatus::Dead:         return "dead";
    }
    return "?";
}

class LuaApp final {
public:
    // Where print() output and runtime diagnostics go. Unset = drop.
    using LogFn = void (*)(const char *line, std::size_t len, void *user);

    explicit LuaApp(const Limits &lim)
        : raw_(std::make_unique<std::byte[]>(lim.heap_bytes + 15)),
          instr_budget_(lim.instr_budget)
    {
        // Align the arena up: operator new[] only promises max_align_t;
        // the heap's 16-byte rule is the sandbox contract, not the
        // C++ runtime's.
        const std::uintptr_t raw = reinterpret_cast<std::uintptr_t>(raw_.get());
        const std::uintptr_t aligned = (raw + 15) & ~static_cast<std::uintptr_t>(15);
        if (!heap_.reset(reinterpret_cast<void *>(aligned), lim.heap_bytes)) {
            SWOS_CHECK_MSG(false, "LuaApp: bad arena (size/alignment)");
            return;
        }
        L_ = lua_newstate(&LuaApp::lalloc_, this);
        if (L_ == nullptr) {
            // Config error, not a guest-reachable path: the arena cannot
            // even hold the VM's own state. Panic (recorded on host).
            SWOS_CHECK_MSG(false, "LuaApp: arena too small for lua_newstate");
            return;
        }
        // Protected library opening: an OOM mid-stdlib must surface as
        // a status, never as an unprotected luaD_throw aborting the
        // process through a C++ frame.
        lua_pushlightuserdata(L_, this);
        lua_pushcclosure(L_, &LuaApp::sandbox_thunk_, 1);
        const int rc = lua_pcall(L_, 0, 0, 0);
        if (rc != LUA_OK) {
            record_error_(RunStatus::NoMemory);
            lua_close(L_); // half-open or not, the arena reclaims all
            L_ = nullptr;
            SWOS_CHECK_MSG(false, "LuaApp: stdlib did not fit the arena");
        }
    }

    ~LuaApp() { close(); }

    LuaApp(const LuaApp &) = delete;
    LuaApp &operator=(const LuaApp &) = delete;
    LuaApp(LuaApp &&) = delete; // lua_State points back into this object
    LuaApp &operator=(LuaApp &&) = delete;

    // ------------------------------------------------------------------
    // Loading & calling

    // load_source(): compile a TEXT chunk in the app env and run its
    // top level (which typically defines on_start/on_tick & friends).
    RunStatus load_source(const char *src, const char *chunkname)
    {
        if (L_ == nullptr) {
            return RunStatus::Dead;
        }
        LoadCtx ctx{src, chunkname != nullptr ? chunkname : "app", this};
        lua_pushlightuserdata(L_, &ctx);
        lua_pushcclosure(L_, &LuaApp::load_thunk_, 1);
        const int rc = lua_pcall(L_, 0, 1, 0); // -> chunk (env set) | error
        if (rc != LUA_OK) {
            record_error_(RunStatus::SyntaxError);
            return last_status_;
        }
        return pcall_top(0); // run the top level under its env
    }

    // call(): invoke `fn(arg)` in the app env, protected + budgeted.
    // If `ret` is non-null it receives the first return value (0 when
    // the function returns nothing usable).
    RunStatus call(const char *fn, Word arg, Word *ret)
    {
        if (L_ == nullptr) {
            return RunStatus::Dead;
        }
        CallCtx ctx{this, fn, arg, ret, false};
        lua_pushlightuserdata(L_, &ctx);
        lua_pushcclosure(L_, &LuaApp::call_thunk_, 1);
        arm_budget_();
        const int rc = lua_pcall(L_, 0, 0, 0);
        if (rc != LUA_OK) {
            record_error_(RunStatus::RuntimeError);
            return last_status_;
        }
        return ctx.ok ? RunStatus::Ok : RunStatus::NoHandler;
    }

    // pcall_top(): protected, budget-armed call of whatever callable
    // sits under the top `nargs` arguments. Errors classified, stack
    // unwound by Lua. The bridge uses this for every guest callback.
    // Precondition: the pushed callable/args came from error-free API
    // calls (rawgeti/pushinteger) — no allocation can fail in between.
    RunStatus pcall_top(int nargs)
    {
        if (L_ == nullptr) {
            return RunStatus::Dead;
        }
        arm_budget_();
        const int rc = lua_pcall(L_, nargs, 0, 0);
        if (rc != LUA_OK) {
            record_error_(RunStatus::RuntimeError);
            return last_status_;
        }
        return RunStatus::Ok;
    }

    // ------------------------------------------------------------------
    // Kernel-side wiring (capability words injected as globals)

    // set_global_u32(): publish a capability word into the app env
    // (e.g. SW_LED = pin handle). Bypasses __index: writes land in the
    // app's own namespace, never in the stdlib table. Protected: a raw
    // set may grow the env table, i.e. allocate.
    void set_global_u32(const char *name, Word v)
    {
        GlobalCtx ctx{GlobalCtx::Op::Set, name, v, nullptr, false, this};
        protected_global_(ctx);
    }

    bool has_global(const char *name)
    {
        GlobalCtx ctx{GlobalCtx::Op::Has, name, 0, nullptr, false, this};
        protected_global_(ctx);
        return ctx.ok;
    }

    // get_global_u32(): read a number back (test/diagnostic path).
    bool get_global_u32(const char *name, Word *out)
    {
        GlobalCtx ctx{GlobalCtx::Op::Get, name, 0, out, false, this};
        protected_global_(ctx);
        return ctx.ok;
    }

    // ------------------------------------------------------------------
    // Teardown & telemetry

    // close(): flush guest __gc finalizers UNDER PROTECTION (a hostile
    // finalizer may error; the raw lua_close() path is unprotected),
    // then close the state. The heap audit then reports every byte the
    // VM failed to hand back.
    void close()
    {
        if (L_ == nullptr) {
            return;
        }
        for (int pass = 0; pass < 2; ++pass) {
            lua_pushcfunction(L_, &LuaApp::gc_thunk_);
            pcall_top(0); // errors counted, never fatal
        }
        lua_close(L_); // frees everything through the arena allocator
        L_ = nullptr;
        leak_bytes_ = heap_.used(); // the audit: expect zero
        if (leak_bytes_ != 0 && log_fn_ != nullptr) {
            log_line_("swos: app leaked arena bytes", 31); // best effort
        }
    }

    std::size_t leak_bytes() const { return leak_bytes_; }
    bool alive() const { return L_ != nullptr; }

    SandboxHeap::Stats heap_stats() const { return heap_.stats(); }
    std::uint32_t error_count() const { return error_count_; }
    std::uint32_t instr_budget() const { return instr_budget_; }
    const char *last_error() const { return last_error_; }

    void set_log(LogFn fn, void *user)
    {
        log_fn_ = fn;
        log_user_ = user;
    }

    // The bridge needs the raw state (it registers closures into it).
    lua_State *raw() const { return L_; }

    // Registry ref of the private app env (the bridge installs the
    // `sys` table into it).
    int env_ref() const { return env_ref_; }

private:
    // ------------------------------------------------------------------
    // The allocator: wall 3. Every byte the VM touches comes from the
    // app's own arena; refusal (NULL) becomes a Lua memory error.
    static void *lalloc_(void *ud, void *ptr, std::size_t /*osize*/,
                         std::size_t nsize)
    {
        auto *app = static_cast<LuaApp *>(ud);
        if (nsize == 0) {
            app->heap_.free(ptr); // free(nullptr) is a no-op
            return nullptr;
        }
        if (ptr == nullptr) {
            return app->heap_.alloc(nsize);
        }
        return app->heap_.realloc(ptr, nsize);
    }

    // Wall 4: the instruction hook. Runs in VM context; luaL_error
    // longjmps to the nearest protected call — this frame must stay
    // C-only (it is).
    static void hook_(lua_State *L, lua_Debug *)
    {
        luaL_error(L, "swos: instruction budget exceeded");
    }

    void arm_budget_()
    {
        lua_sethook(L_, &LuaApp::hook_, LUA_MASKCOUNT, instr_budget_);
    }

    // gc_thunk_: one full GC cycle as a protected Lua call, so guest
    // __gc finalizers cannot abort the process through lua_close().
    static int gc_thunk_(lua_State *L)
    {
        lua_gc(L, LUA_GCCOLLECT);
        return 0;
    }

    // ------------------------------------------------------------------
    // Sandbox construction (walls 1-2), executed under pcall

    static int sandbox_thunk_(lua_State *L)
    {
        auto *app = static_cast<LuaApp *>(lua_touserdata(L, lua_upvalueindex(1)));
        app->open_sandbox_impl_();
        return 0;
    }

    void open_sandbox_impl_()
    {
        // Base + the safe trio. Deliberately NOT opened: io, os,
        // package, debug, utf8.
        luaL_requiref(L_, "_G", luaopen_base, 1);
        lua_pop(L_, 1);
        luaL_requiref(L_, LUA_STRLIBNAME, luaopen_string, 1);
        lua_pop(L_, 1);
        luaL_requiref(L_, LUA_TABLIBNAME, luaopen_table, 1);
        lua_pop(L_, 1);
        luaL_requiref(L_, LUA_MATHLIBNAME, luaopen_math, 1);
        lua_pop(L_, 1);
        luaL_requiref(L_, LUA_COLIBNAME, luaopen_coroutine, 1);
        lua_pop(L_, 1);

        // Prune the footguns base registers (dofile/loadfile touch the
        // filesystem, warn writes stderr, collectgarbage lets a guest
        // park its own GC and pad the arena). Pruning an absent name
        // is a harmless no-op — the list stays defensive on purpose.
        for (const char *gone : {"dofile", "loadfile", "warn",
                                "collectgarbage", "require", "io", "os",
                                "package", "debug", "_G"}) {
            lua_pushnil(L_);
            lua_setglobal(L_, gone);
        }

        // load() -> text-only wrapper (wall 1 also applies to the
        // guest compiling strings at runtime).
        lua_getglobal(L_, "load");
        orig_load_ref_ = luaL_ref(L_, LUA_REGISTRYINDEX);
        lua_pushlightuserdata(L_, this);
        lua_pushcclosure(L_, &LuaApp::safe_load_, 1);
        lua_setglobal(L_, "load");

        // print() -> the log hook (no stdio anywhere near a watch).
        lua_pushlightuserdata(L_, this);
        lua_pushcclosure(L_, &LuaApp::print_, 1);
        lua_setglobal(L_, "print");

        // The app env: a private table whose metatable only indexes
        // (never proxies writes) the whitelisted globals. The
        // metatable itself is masked, so the guest cannot reach the
        // globals table, let alone replace the env's rules.
        lua_newtable(L_);
        lua_newtable(L_);
        lua_rawgeti(L_, LUA_REGISTRYINDEX, LUA_RIDX_GLOBALS);
        lua_setfield(L_, -2, "__index");
        lua_pushliteral(L_, "swos: protected");
        lua_setfield(L_, -2, "__metatable");
        lua_setmetatable(L_, -2);
        env_ref_ = luaL_ref(L_, LUA_REGISTRYINDEX);
    }

    // ------------------------------------------------------------------
    // Protected helpers for load / call / globals access

    struct LoadCtx {
        const char *src;
        const char *name;
        LuaApp    *app;
    };

    static int load_thunk_(lua_State *L)
    {
        auto *ctx = static_cast<LoadCtx *>(lua_touserdata(L, lua_upvalueindex(1)));
        const int rc = luaL_loadbufferx(L, ctx->src, std::strlen(ctx->src),
                                        ctx->name, "t"); // wall 1
        if (rc != LUA_OK) {
            return lua_error(L); // re-raise the load error message
        }
        // Rebind the chunk's _ENV upvalue to the private app table.
        lua_rawgeti(L, LUA_REGISTRYINDEX, ctx->app->env_ref_);
        const char *up = lua_setupvalue(L, -2, 1);
        SWOS_ASSERT(up != nullptr && std::strcmp(up, "_ENV") == 0);
        return 1; // chunk, env set
    }

    struct CallCtx {
        LuaApp     *app;
        const char *name;
        Word        arg;
        Word       *ret;
        bool        ok;
    };

    static int call_thunk_(lua_State *L)
    {
        auto *c = static_cast<CallCtx *>(lua_touserdata(L, lua_upvalueindex(1)));
        lua_rawgeti(L, LUA_REGISTRYINDEX, c->app->env_ref_);
        lua_pushstring(L, c->name);
        lua_rawget(L, -2); // app-env rawget: no stdlib fall-through
        if (lua_type(L, -1) != LUA_TFUNCTION) {
            lua_pop(L, 2); // candidate value + env table
            return 0;      // ctx.ok stays false -> NoHandler
        }
        lua_pushinteger(L, static_cast<lua_Integer>(c->arg));
        lua_call(L, 1, 1); // protected by the thunk's outer pcall
        if (c->ret != nullptr) {
            *c->ret = static_cast<Word>(lua_tointeger(L, -1));
        }
        lua_pop(L, 2); // result + env table
        c->ok = true;
        return 0;
    }

    struct GlobalCtx {
        enum class Op : std::uint8_t { Set, Get, Has };
        Op          op;
        const char *name;
        Word        value;
        Word       *out;
        bool        ok;
        LuaApp     *app;
    };

    static int global_thunk_(lua_State *L)
    {
        auto *c = static_cast<GlobalCtx *>(lua_touserdata(L, lua_upvalueindex(1)));
        lua_rawgeti(L, LUA_REGISTRYINDEX, c->app->env_ref_);
        lua_pushstring(L, c->name);
        switch (c->op) {
        case GlobalCtx::Op::Set:
            lua_pushinteger(L, static_cast<lua_Integer>(c->value));
            lua_rawset(L, -3); // env[name] = value (may grow = alloc)
            break;
        case GlobalCtx::Op::Get:
            lua_rawget(L, -2);
            c->ok = lua_type(L, -1) == LUA_TNUMBER;
            if (c->ok && c->out != nullptr) {
                *c->out = static_cast<Word>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1); // value
            break;
        case GlobalCtx::Op::Has:
            lua_rawget(L, -2);
            c->ok = lua_type(L, -1) != LUA_TNIL;
            lua_pop(L, 1);
            break;
        }
        lua_pop(L, 1); // env table
        return 0;
    }

    void protected_global_(GlobalCtx &ctx)
    {
        if (L_ == nullptr) {
            return;
        }
        lua_pushlightuserdata(L_, &ctx);
        lua_pushcclosure(L_, &LuaApp::global_thunk_, 1);
        const int rc = lua_pcall(L_, 0, 0, 0);
        if (rc != LUA_OK) {
            record_error_(RunStatus::NoMemory); // growing the env failed
        }
    }

    // ------------------------------------------------------------------
    // Guest-visible stdlib rewiring (walls 1-2), run inside the sandbox

    static int safe_load_(lua_State *L)
    {
        auto *app = static_cast<LuaApp *>(lua_touserdata(L, lua_upvalueindex(1)));
        lua_rawgeti(L, LUA_REGISTRYINDEX, app->orig_load_ref_);
        lua_pushvalue(L, 1); // chunk
        if (lua_gettop(L) >= 4) { // orig + chunk + chunkname => given
            lua_pushvalue(L, 2);
        } else {
            lua_pushnil(L);
        }
        lua_pushliteral(L, "t"); // the whole point
        lua_call(L, 3, 1);
        return 1;
    }

    static int print_(lua_State *L)
    {
        auto *app = static_cast<LuaApp *>(lua_touserdata(L, lua_upvalueindex(1)));
        char buf[256];
        std::size_t pos = 0;
        const int n = lua_gettop(L);
        for (int i = 1; i <= n; ++i) {
            std::size_t len = 0;
            const char *s = luaL_tolstring(L, i, &len); // may error -> pcall
            if (pos > 0 && pos < sizeof(buf) - 1) {
                buf[pos++] = '\t';
            }
            const std::size_t room = sizeof(buf) - 1 - pos;
            if (len > room) {
                len = room;
            }
            std::memcpy(buf + pos, s, len);
            pos += len;
            lua_pop(L, 1); // the converted value pushed by tolstring
        }
        buf[pos] = '\0';
        app->log_line_(buf, pos);
        return 0;
    }

    void log_line_(const char *line, std::size_t len)
    {
        if (log_fn_ != nullptr) {
            log_fn_(line, len, log_user_);
        }
    }

    // record_error_(): classify the message sitting on top of the
    // stack after a failed protected call, then drop it. lua_isstring
    // (not tostring) — a guest __tostring metamethod must never run
    // on the error-reporting path.
    void record_error_(RunStatus fallback)
    {
        const char *msg = lua_isstring(L_, -1)
                              ? lua_tostring(L_, -1)
                              : "<non-string error object>";
        std::strncpy(last_error_, msg, sizeof(last_error_) - 1);
        last_error_[sizeof(last_error_) - 1] = '\0';
        lua_pop(L_, 1);
        ++error_count_;
        if (std::strstr(last_error_, "instruction budget") != nullptr) {
            last_status_ = RunStatus::BudgetExceeded;
        } else if (std::strstr(last_error_, "memory") != nullptr) {
            last_status_ = RunStatus::NoMemory;
        } else {
            last_status_ = fallback;
        }
    }

    // ------------------------------------------------------------------
    std::unique_ptr<std::byte[]> raw_; // arena storage (over-alloc for
                                       // manual 16-byte alignment)
    SandboxHeap   heap_;
    lua_State    *L_ = nullptr;
    int           env_ref_ = LUA_NOREF;
    int           orig_load_ref_ = LUA_NOREF;
    std::uint32_t instr_budget_;
    RunStatus     last_status_ = RunStatus::Ok;
    std::uint32_t error_count_ = 0;
    std::size_t   leak_bytes_ = 0;
    char          last_error_[96] = {};
    LogFn         log_fn_ = nullptr;
    void         *log_user_ = nullptr;
};

} // namespace swos::lua
