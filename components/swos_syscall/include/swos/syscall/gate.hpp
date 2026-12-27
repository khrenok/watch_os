// SPDX-License-Identifier: MIT
/*
 * swos/syscall/gate.hpp
 *
 * Gate: admission control in front of the syscall table. Three walls
 * stand between the guest and the registry, in order:
 *
 *   1. identity: is the CALLER a registered guest task? A raw FreeRTOS
 *      task handle that never registered — kernel or driver code gone
 *      astray, or a task that forged a request — is rejected with
 *      Denied before anything else is even read.
 *   2. budget: every guest task gets a per-second quota of calls.
 *      Untrusted code cannot busy-loop the server into starving the
 *      watch: over-budget requests return Busy and the quota refills
 *      as time passes. (The denial-of-service wall for stage 4.)
 *   3. dispatch: only then does the request reach the registry.
 *
 * The guest NEVER calls gate.invoke() itself: the future Lua/WASM
 * runtime is the only legitimate entry point (it sits inside the guest
 * address space and shuttles Requests to the server). Guest-side stubs
 * (see client.hpp) build the Request and hand it over; the runtime adds
 * its own wall on top (instruction-count limits, out-of-memory traps).
 *
 * Budget refill model: a sliding one-second window, refreshed lazily
 * (no timer, no allocation): calls within the current window draw down
 * the budget; a window that has moved on resets it. Two windows cannot
 * overlap: window_start is only ever advanced with the clock.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/critical.hpp"
#include "swos/syscall/abi.hpp"
#include "swos/syscall/registry.hpp"

namespace swos::syscall {

// Guest identity: one registered guest task. The raw handle is only
// meaningfully compared by the kernel; a foreign thread never matches
// (and cannot forge a TaskHandle_t it does not own on this port).
struct Guest {
    TaskHandle_t task;
    Word         budget;     // calls per one-second window, 0 = unlimited
    // Runtime state, owned by the Gate (touched under its critical
    // section only — see invoke()).
    rtos::Millis window_start = 0;
    Word         calls_left  = 0;
};

// Gate<N>: admission control + dispatch for one syscall registry.
// Registered at init (before guests run), read-mostly afterwards.
template <std::size_t N>
class Gate final {
    static_assert(N >= 1, "a gate with no guests is not a gate");

public:
    static constexpr std::size_t kMaxGuests = N;

    Gate() = default;
    ~Gate() = default;
    Gate(const Gate &) = delete;
    Gate &operator=(const Gate &) = delete;
    Gate(Gate &&) = delete;
    Gate &operator=(Gate &&) = delete;

    // register_guest(): admit a task as a syscall caller. The task
    // registers ITSELF (from its own body) — the gate stores
    // xTaskGetCurrentTaskHandle(), so a registration from a different
    // task is rejected (you cannot vouch for someone else's stack).
    // Budget is per-second calls; 0 means unlimited. Returns false
    // when the table is full or the task is already registered.
    bool register_guest(Word budget)
    {
        const TaskHandle_t self = xTaskGetCurrentTaskHandle();
        rtos::CriticalGuard g;
        if (find_(self) != nullptr) {
            return false; // already a guest
        }
        for (std::size_t i = 0; i < N; ++i) {
            if (guests_[i].task == nullptr) {
                guests_[i].task = self;
                guests_[i].budget = budget;
                guests_[i].window_start = 0;
                guests_[i].calls_left = budget; // full bucket to start
                return true;
            }
        }
        return false;
    }

    // unregister_guest(): remove the CURRENT task's guest entry.
    bool unregister_guest()
    {
        const TaskHandle_t self = xTaskGetCurrentTaskHandle();
        rtos::CriticalGuard g;
        for (std::size_t i = 0; i < N; ++i) {
            if (guests_[i].task == self) {
                guests_[i] = Guest{};
                return true;
            }
        }
        return false;
    }

    std::size_t guest_count() const
    {
        rtos::CriticalGuard g;
        std::size_t n = 0;
        for (const auto &gu : guests_) {
            if (gu.task != nullptr) {
                ++n;
            }
        }
        return n;
    }

    // is_guest(): is the current task registered? Diagnostics only;
    // admission itself uses the internal path (single critical section
    // for identity + budget, so a guest cannot race its own quota).
    bool is_guest() const
    {
        rtos::CriticalGuard g;
        return find_(xTaskGetCurrentTaskHandle()) != nullptr;
    }

    // ------------------------------------------------------------------
    // The boundary crossing

    // invoke(): admit and run one request. Never calls panic; the
    // admission walls run in bounded time (identity walk + budget
    // check), then the handler runs OUTSIDE the gate's critical
    // section:
    //  - kernel-side objects carry their own synchronization
    //    (ObjectTable critical sections, the subs mutex, queue
    //    internals) — holding the gate guard over them would nest a
    //    mutex inside a spinlock on the target, which FreeRTOS
    //    forbids;
    //  - the one blocking call, queue_pop, must be allowed to block
    //    its caller without freezing the boundary for everyone else.
    //
    //   Response r = gate.invoke(req, BuiltinRegistry{}, &kctx);
    //
    // Reg is the compile-time table type (see registry.hpp);
    // kernel_ctx is handed to handlers untouched (the server object
    // that owns the kernel-side object tables). invoke() is const:
    // guest bookkeeping lives in mutable state guarded by the gate's
    // critical section.
    template <typename Reg>
    Response invoke(const Request &req, Reg, void *kernel_ctx) const
    {
        constexpr auto tbl = Reg::table();

        Response resp{Status::Denied, 0, 0, 0, 0};

        { // walls 1+2: identity + budget, under the guard
            const TaskHandle_t self = xTaskGetCurrentTaskHandle();
            rtos::CriticalGuard g;
            Guest *gu = const_cast<Gate *>(this)->find_(self);
            if (gu == nullptr) {
                return resp; // wall 1: identity
            }
            if (gu->budget != 0 && !draw_budget_(gu)) {
                resp.status = Status::Busy; // wall 2: budget
                return resp;
            }
        }

        if (req.call >= Reg::size()) {
            resp.status = Status::NoEntry;
            return resp;
        }

        // wall 3: dispatch, guard released. The registry is constexpr
        // (immutable); ordering is compile-time-checked (row position
        // == index), so the index is the row offset.
        tbl[req.call].handler(req, resp, kernel_ctx);
        return resp;
    }

    // Introspection for tests: budget left for the current guest.
    Word budget_left() const
    {
        rtos::CriticalGuard g;
        const Guest *gu = find_(xTaskGetCurrentTaskHandle());
        return (gu != nullptr && gu->budget != 0) ? gu->calls_left : 0;
    }

private:
    Guest *find_(TaskHandle_t t)
    {
        for (std::size_t i = 0; i < N; ++i) {
            if (guests_[i].task == t) {
                return &guests_[i];
            }
        }
        return nullptr;
    }
    const Guest *find_(TaskHandle_t t) const
    {
        for (std::size_t i = 0; i < N; ++i) {
            if (guests_[i].task == t) {
                return &guests_[i];
            }
        }
        return nullptr;
    }

    // draw_budget_(): sliding one-second window, guarded by the Gate's
    // critical section. Returns false when the current window is spent.
    // (mutable state under the guard; see the invoke() const note.)
    bool draw_budget_(Guest *gu) const
    {
        const rtos::Millis now = rtos::now_ms();
        if (now - gu->window_start >= 1000) {
            gu->window_start = now; // window rolled over: refill
            gu->calls_left = gu->budget;
        }
        if (gu->calls_left  == 0) {
            return false;
        }
        --gu->calls_left;
        return true;
    }

    mutable Guest guests_[N] = {};
};

} // namespace swos::syscall
