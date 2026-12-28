// SPDX-License-Identifier: MIT
/*
 * swos/lua/bridge.hpp
 *
 * The stage-4 syscall bridge: installs the `sys.*` surface into a
 * LuaApp's environment and turns kernel trampolines into guest events.
 *
 * Same discipline as the stage-3 C++ guest — Lua code sees NOTHING
 * but a Caller hook and capability words:
 *
 *   - every sys.* closure packs flat words, crosses the boundary
 *     through syscall::Client, and answers with Lua values or
 *     (nil, status-name) on failure. No exception, no panic, no raw
 *     ABI indices in guest hands;
 *   - word-range validation happens BEFORE the crossing: fractional,
 *     negative or >32-bit arguments never reach the kernel;
 *   - subscriptions do not pass function pointers over the boundary
 *     (they are pointer-wide). The kernel's contract wants a
 *     trampoline INDEX: the bridge publishes &slot_fn_[k] — a member
 *     with STABLE storage holding a distinct static dispatcher per
 *     slot — into sys::trampolines. Client::signal_subscribe cannot
 *     offer that (it publishes the address of a stack parameter that
 *     dies with the call); the bridge goes through the raw subscribe
 *     call deliberately, so no kernel-side dereference can ever hit
 *     a dead frame.
 *
 * Event flow (delivery keeps the stage-3 COM contract: trampolines
 * are short, run in the dispatcher context and never call syscalls):
 *
 *   kernel Signal pass -> tramp_k<k>(value) -> GuestEvent{tag,value}
 *     -> rtos::Queue (drop on full, counted) -> the guest task's loop
 *     -> Bridge::deliver() -> protected, budget-armed Lua callback
 *
 *   sys.subscribe(sig, function(value) ... end)
 *     -> sub-id | nil, status
 *   sys.unsubscribe(sub_id)
 *     -> true | nil, status
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <new>
#include <optional>

#include <lua.hpp>

#include "swos/rtos/critical.hpp"
#include "swos/rtos/queue.hpp"
#include "swos/syscall/builtins.hpp"
#include "swos/syscall/client.hpp"
#include "swos/lua/runtime.hpp"

namespace swos::lua {

// GuestEvent: one flat delivery from a kernel trampoline to the app's
// task. Trivially copyable — it crosses a rtos::Queue (the same
// flat-message rule as the rest of SWOS).
struct GuestEvent {
    std::uint32_t tag;   // trampoline slot key (bridge-local)
    std::uint32_t value; // the signal word
};
static_assert(std::is_trivially_copyable_v<GuestEvent>,
              "guest events ride a FreeRTOS queue: flat by rule");

class Bridge;

namespace detail {

// One static dispatcher per slot; the ADDRESS identifies the slot to
// the kernel (copied into KernelCtx::Sub::fn), the owner table maps
// the slot back to its bridge when the dispatcher fires it. The
// template is declared here and defined below class Bridge (it calls
// back into the bridge); taking its address for kTrampFns needs only
// the declaration.
inline constexpr unsigned kTrampSlots = 8; // == sys::trampolines capacity

inline Bridge *tramp_owner[kTrampSlots] = {}; // guarded by CriticalGuard

template <unsigned K>
void tramp_k(Word value, void *);

inline const syscall::TrampolineFn kTrampFns[kTrampSlots] = {
    &tramp_k<0>, &tramp_k<1>, &tramp_k<2>, &tramp_k<3>,
    &tramp_k<4>, &tramp_k<5>, &tramp_k<6>, &tramp_k<7>,
};

// call_raw: the one place the bridge shapes a Request by hand (the
// subscribe path needs its own trampoline handle, see above).
using syscall::detail::call_raw;

// arg_word(): argument i as a flat word, range-checked BEFORE the
// boundary. Raises a Lua error on bad input (the guest's pcall
// handles it; the kernel never sees garbage).
inline Word arg_word(lua_State *L, int idx)
{
    const lua_Integer v = luaL_checkinteger(L, idx);
    if (v < 0 || v > static_cast<lua_Integer>(0xFFFFFFFF)) {
        luaL_error(L, "swos: argument out of word range");
    }
    return static_cast<Word>(v);
}

// fail(): the uniform error shape of every sys.* function.
inline int fail(lua_State *L, syscall::Status s)
{
    lua_pushnil(L);
    lua_pushstring(L, syscall::status_name(s));
    return 2;
}

} // namespace detail

class Bridge final {
public:
    Bridge(LuaApp &app, rtos::Queue<GuestEvent> &events)
        : app_(app), events_(events)
    {
        for (auto &r : lua_refs_) {
            r = LUA_NOREF;
        }
        for (auto &s : sub_ids_) {
            s = syscall::kNilHandle;
        }
    }

    ~Bridge() { detach_all(); }

    Bridge(const Bridge &) = delete;
    Bridge &operator=(const Bridge &) = delete;
    Bridge(Bridge &&) = delete; // tramp_owner + lua refs point at THIS
    Bridge &operator=(Bridge &&) = delete;

    // bind(): install the sys.* table into the app env and store the
    // boundary transport. Idempotent by accident-proofing: a second
    // call replaces the caller and re-registers the table.
    void bind(syscall::Caller caller)
    {
        caller_ = std::move(caller);
        client_.emplace(caller_);
        lua_State *L = app_.raw();
        SWOS_ASSERT(L != nullptr);
        lua_newtable(L);                       // the `sys` table
        add_("ping", &Bridge::f_ping);
        add_("time_now_ms", &Bridge::f_time_now_ms);
        add_("uptime_ms", &Bridge::f_uptime_ms);
        add_("signal_publish", &Bridge::f_signal_publish);
        add_("subscribe", &Bridge::f_subscribe);
        add_("unsubscribe", &Bridge::f_unsubscribe);
        add_("queue_open", &Bridge::f_queue_open);
        add_("queue_push", &Bridge::f_queue_push);
        add_("queue_pop", &Bridge::f_queue_pop);
        add_("queue_pending", &Bridge::f_queue_pending);
        add_("gpio_read", &Bridge::f_gpio_read);
        add_("gpio_write", &Bridge::f_gpio_write);
        add_("mem_pool_info", &Bridge::f_pool_info);
        // sys goes into the APP env, not the stdlib globals: each app
        // carries its own bridge bindings.
        lua_rawgeti(L, LUA_REGISTRYINDEX, env_ref_of_()); // [sys, env]
        lua_pushliteral(L, "sys");
        lua_pushvalue(L, -3);                              // env["sys"] = sys
        lua_settable(L, -3);
        lua_pop(L, 2);
    }

    // push_event(): the trampoline's only job — short, non-blocking,
    // no syscalls (the stage-3 dispatcher-context contract). A full
    // queue drops the event and counts it: the app loses one sample,
    // the watch keeps running.
    bool push_event(const GuestEvent &ev)
    {
        if (!events_.push(ev, rtos::kNoTimeout)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    // deliver(): run one guest event in its Lua callback, protected
    // and budget-armed. Stale tags (an unsubscribe raced a queued
    // delivery) are skipped quietly.
    RunStatus deliver(const GuestEvent &ev)
    {
        lua_State *L = app_.raw();
        SWOS_ASSERT(L != nullptr);
        const int ref = (ev.tag < detail::kTrampSlots) ? lua_refs_[ev.tag]
                                                       : LUA_NOREF;
        if (ref == LUA_NOREF) {
            return RunStatus::Ok;
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        lua_pushinteger(L, static_cast<lua_Integer>(ev.value));
        return app_.pcall_top(1);
    }

    // detach_all(): unsubscribe everything the kernel still knows
    // about and drop the Lua refs. The kernel's unsubscribe joins any
    // in-flight dispatch first, so after each call the trampoline can
    // never fire again — clearing the owner afterwards is race-free.
    // Liveness is tracked by the LUA REF, not the sub id: the real
    // kernel mints sub id 0 for the very first subscription, which
    // collides with kNilHandle and would silently skip the cleanup.
    //
    // BUDGET NOTE: the unsubscribe is itself a syscall, and a guest
    // that just burned its per-second wall (a busy on_tick, the
    // budget-wall demo...) is answered Busy. The sliding window
    // refills within a second, so the teardown retries — bounded,
    // never blocking the boundary for others.
    void detach_all()
    {
        if (!client_.has_value()) {
            return;
        }
        for (unsigned k = 0; k < detail::kTrampSlots; ++k) {
            if (lua_refs_[k] != LUA_NOREF) {
                for (int pass = 0; pass < kDetachPasses; ++pass) {
                    const auto st = client_->signal_unsubscribe(sub_ids_[k]);
                    if (st != syscall::Status::Busy &&
                        st != syscall::Status::NotReady) {
                        break; // Ok or a final verdict (Invalid = stale)
                    }
                    swos::rtos::sleep_ms(kDetachRetryMs);
                }
            }
            release_slot_(k);
        }
    }

    std::uint32_t dropped() const
    {
        return dropped_.load(std::memory_order_relaxed);
    }

    std::uint32_t live_slots() const
    {
        std::uint32_t n = 0;
        for (const auto &r : lua_refs_) {
            if (r != LUA_NOREF) {
                ++n;
            }
        }
        return n;
    }

private:
    // Teardown retry policy: a full budget window is one second; a
    // little slack covers the sliding edge. Worst case ~3.2 s.
    static constexpr int kDetachPasses   = 4;
    static constexpr swos::rtos::Millis kDetachRetryMs = 800;

    // --- registration helper ---------------------------------------------
    void add_(const char *name, lua_CFunction fn)
    {
        lua_pushlightuserdata(app_.raw(), this);
        lua_pushcclosure(app_.raw(), fn, 1);
        lua_setfield(app_.raw(), -2, name);
    }

    static Bridge *self(lua_State *L)
    {
        auto *b = static_cast<Bridge *>(lua_touserdata(L, lua_upvalueindex(1)));
        if (b == nullptr || !b->client_.has_value()) {
            luaL_error(L, "swos: bridge not bound");
        }
        return b;
    }

    // --- the 13 sys.* closures -------------------------------------------
    // All of them: POD locals only. Any raise longjmps to the guest's
    // protected call — destructors must not be skipped here.

    static int f_ping(lua_State *L)
    {
        Bridge *b = self(L);
        const Word payload = detail::arg_word(L, 1);
        // raw shape on purpose: the stub returns BOTH words the kernel
        // provides — echo + ABI version (the typed Client keeps only one)
        const syscall::Response r = detail::call_raw(b->caller_,
                                                     syscall::kPingIndex,
                                                     payload);
        if (r.status != syscall::Status::Ok) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.ret0));
        lua_pushinteger(L, static_cast<lua_Integer>(r.ret1));
        return 2;
    }

    static int f_time_now_ms(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->time_now_ms();
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_uptime_ms(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->uptime_ms();
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_signal_publish(lua_State *L)
    {
        Bridge *b = self(L);
        const Word sig = detail::arg_word(L, 1);
        const Word value = detail::arg_word(L, 2);
        const auto st = b->client_->signal_publish(sig, value);
        if (st != syscall::Status::Ok) {
            return detail::fail(L, st);
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    // f_subscribe(): the only hand-shaped Request in the bridge — it
    // must publish the bridge's STABLE trampoline storage, not the
    // stack address Client::signal_subscribe() would publish.
    static int f_subscribe(lua_State *L)
    {
        Bridge *b = self(L);
        const Word sig = detail::arg_word(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);

        const int k = b->take_slot_(); // claims detail::tramp_owner[k]
        if (k < 0) {
            return detail::fail(L, syscall::Status::NoMemory);
        }

        // stable storage the kernel may dereference at any time
        b->slot_fn_[k] = detail::kTrampFns[k];
        const Word tramp_h = syscall::sys::trampolines.put(&b->slot_fn_[k]);
        if (tramp_h == syscall::kNilHandle) {
            b->release_slot_(k);
            return detail::fail(L, syscall::Status::NoMemory);
        }

        // keep the Lua callback alive under its slot
        lua_pushvalue(L, 2);
        b->lua_refs_[k] = luaL_ref(L, LUA_REGISTRYINDEX);

        const syscall::Response r = detail::call_raw(
            b->caller_, syscall::kSigSubIndex, sig, tramp_h,
            static_cast<Word>(k));
        if (r.status != syscall::Status::Ok) {
            luaL_unref(L, LUA_REGISTRYINDEX, b->lua_refs_[k]);
            b->lua_refs_[k] = LUA_NOREF;
            syscall::sys::trampolines.remove(tramp_h);
            b->release_slot_(k);
            return detail::fail(L, r.status);
        }
        b->sub_ids_[k] = r.ret0;
        lua_pushinteger(L, static_cast<lua_Integer>(r.ret0));
        return 1;
    }

    static int f_unsubscribe(lua_State *L)
    {
        Bridge *b = self(L);
        const Word sub = detail::arg_word(L, 1);
        const auto st = b->client_->signal_unsubscribe(sub);
        if (st != syscall::Status::Ok) {
            return detail::fail(L, st);
        }
        for (unsigned k = 0; k < detail::kTrampSlots; ++k) {
            if (b->sub_ids_[k] == sub) {
                b->release_slot_(k);
                break;
            }
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    static int f_queue_open(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->queue_open(detail::arg_word(L, 1));
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_queue_push(lua_State *L)
    {
        Bridge *b = self(L);
        const auto st = b->client_->queue_push(detail::arg_word(L, 1),
                                               detail::arg_word(L, 2));
        if (st != syscall::Status::Ok) {
            return detail::fail(L, st);
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    static int f_queue_pop(lua_State *L)
    {
        Bridge *b = self(L);
        // timeout is clamped server-side to kPopMaxMs anyway; the
        // range check here only keeps the Request honest.
        auto r = b->client_->queue_pop(detail::arg_word(L, 1),
                                       detail::arg_word(L, 2));
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_queue_pending(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->queue_pending(detail::arg_word(L, 1));
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_gpio_read(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->gpio_read(detail::arg_word(L, 1));
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value));
        return 1;
    }

    static int f_gpio_write(lua_State *L)
    {
        Bridge *b = self(L);
        const auto st = b->client_->gpio_write(detail::arg_word(L, 1),
                                               detail::arg_word(L, 2));
        if (st != syscall::Status::Ok) {
            return detail::fail(L, st);
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    static int f_pool_info(lua_State *L)
    {
        Bridge *b = self(L);
        auto r = b->client_->mem_pool_info(detail::arg_word(L, 1));
        if (!r.ok()) {
            return detail::fail(L, r.status);
        }
        lua_pushinteger(L, static_cast<lua_Integer>(r.value.capacity));
        lua_pushinteger(L, static_cast<lua_Integer>(r.value.free_slots));
        lua_pushinteger(L, static_cast<lua_Integer>(r.value.peak_used));
        return 3;
    }

    // --- slot bookkeeping --------------------------------------------------
    // take_slot_(): claim a trampoline slot. The owner table is
    // process-wide and touched from several app tasks at once — the
    // scan+claim pair is one critical section.
    int take_slot_()
    {
        rtos::CriticalGuard g;
        for (unsigned k = 0; k < detail::kTrampSlots; ++k) {
            if (detail::tramp_owner[k] == nullptr) {
                detail::tramp_owner[k] = this;
                return static_cast<int>(k);
            }
        }
        return -1;
    }

    void release_slot_(unsigned k)
    {
        rtos::CriticalGuard g;
        if (detail::tramp_owner[k] == this) {
            detail::tramp_owner[k] = nullptr;
        }
        sub_ids_[k] = syscall::kNilHandle;
        if (lua_refs_[k] != LUA_NOREF && app_.raw() != nullptr) {
            luaL_unref(app_.raw(), LUA_REGISTRYINDEX, lua_refs_[k]);
            lua_refs_[k] = LUA_NOREF;
        }
    }

    int env_ref_of_() const
    {
        // The app keeps its env ref private; the bridge reaches it via
        // the same registry the C API uses — a tiny accessor keeps
        // runtime.hpp's encapsulation intact.
        return app_.env_ref();
    }

    LuaApp                    &app_;
    swos::rtos::Queue<GuestEvent>   &events_;
    syscall::Caller            caller_;
    std::optional<syscall::Client> client_;

    int                        lua_refs_[detail::kTrampSlots];
    syscall::Word              sub_ids_[detail::kTrampSlots];
    syscall::TrampolineFn      slot_fn_[detail::kTrampSlots] = {};
    std::atomic<std::uint32_t> dropped_{0};
};

// trampoline bodies: defined after class Bridge, they forward a fired
// value into the owning bridge's event queue — short, non-blocking,
// no syscalls (the stage-3 dispatcher-context contract).
template <unsigned K>
void detail::tramp_k(Word value, void *)
{
    Bridge *b = detail::tramp_owner[K];
    if (b != nullptr) {
        (void)b->push_event(GuestEvent{K, value}); // drop on full, counted
    }
}

} // namespace swos::lua
