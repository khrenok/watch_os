// SPDX-License-Identifier: MIT
/*
 * swos/syscall/builtins.hpp
 *
 * The built-in syscall set: the stage-2 module APIs republished as
 * indexed calls with flat arguments. This is what untrusted code may
 * touch — and ALL it may touch: the Lua/WASM runtime of stage 4 binds
 * exactly these indices.
 *
 * Call index map (guest-visible ABI: append-only, never renumber):
 *
 *   0  ping                health/self-test; echoes payload
 *   1  time_now_ms         monotonic clock
 *   2  uptime_ms           ms since System bringup
 *   3  signal_publish      publish a flat value to a published Signal
 *   4  signal_subscribe    subscribe: {fn, ctx} recorded kernel-side
 *   5  signal_unsubscribe  detach a subscription
 *   6  queue_open          capacity of a published queue (handle check)
 *   7  queue_push          enqueue one flat message (non-blocking)
 *   8  queue_pop           dequeue with a server-clamped timeout
 *   9  queue_pending       messages waiting
 *   10 gpio_read           published pin level
 *   11 gpio_write          drive a published output pin
 *   12 mem_pool_info       pool telemetry: capacity/free/peak of a slot
 *
 * KernelCtx is the server object that owns the kernel-side tables
 * (signals, queues, pins, pool slots, subscriptions). It is the
 * `void *kernel_ctx` handlers receive; the guest never sees it.
 *
 * Design notes:
 *  - handlers are free functions in namespace `builtin` (their address
 *    is a constant expression the registry can carry); the per-call
 *    structs bind {index, name, handler} into the table;
 *  - subscription callbacks are bare {fn, ctx} pairs: the future Lua
 *    runtime registers a static trampoline + its own state pointer;
 *    nothing allocates, nothing boxes;
 *  - every handler validates its FIRST argument (the handle) through
 *    ObjectTable before touching the object; failures map to
 *    Status::Invalid, never to a panic — hostile input must not be
 *    able to reboot the watch;
 *  - queue_pop is the one blocking call: its timeout is clamped
 *    server-side (kPopMaxMs) so a guest cannot hold the boundary
 *    hostage; stage 4 routes it through a dedicated slow-path queue.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include "freertos/FreeRTOS.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/critical.hpp"
#include "swos/rtos/queue.hpp"
#include "swos/rtos/mutex.hpp"
#include "swos/com/com.hpp"
#include "swos/io/io.hpp"
#include "swos/mem/mem.hpp"
#include "swos/os/os.hpp"
#include "swos/syscall/abi.hpp"
#include "swos/syscall/registry.hpp"
#include "swos/syscall/table.hpp"

namespace swos::syscall {

// ---------------------------------------------------------------------------
// KernelCtx: kernel-side state behind the boundary. One per system.
struct KernelCtx {
    // Published Signal<Word>s. Stage 3 uses the canonical flat type —
    // one Word — for every published signal; richer payloads arrive
    // with the runtime stage (and will need a dedicated publish call).
    static constexpr std::size_t kMaxSignals = 4;
    static constexpr std::size_t kMaxSubs    = 8;
    static constexpr std::size_t kMaxQueues  = 4;
    static constexpr std::size_t kMaxPins    = 8;
    static constexpr std::size_t kMaxPools   = 2;

    // Sub: one guest subscription. {fn, ctx} is the guest trampoline
    // pair; signal_slot is the Signal::subscribe slot that forwards
    // values to it (detached in unsubscribe). Signal handles the
    // dispatcher-context delivery; the trampoline only runs while the
    // subscription is alive — unsubscribe joins any in-flight pass.
    struct Sub {
        void (*fn)(Word value, void *ctx);
        void  *ctx;
        bool   alive = false;
        Word   signal_handle = kNilHandle; // the Signal it is attached to
        int    signal_slot = -1;           // its slot in that Signal
        Word   trampoline = kNilHandle;    // the published callback slot
    };

    ObjectTable<com::Signal<Word>, kMaxSignals>  signals;
    ObjectTable<rtos::Queue<Word>, kMaxQueues>   queues;
    ObjectTable<io::Gpio, kMaxPins>              pins;
    ObjectTable<mem::Pool<Word, 8>, kMaxPools>   pools;

    // Subscriptions do not get generation handles: their lifetime is
    // guest-owned (the runtime unregisters them), and a sub id is an
    // index into a plain table guarded by the subscription mutex.
    Sub         subs[kMaxSubs]{};
    rtos::Mutex subs_mutex;
};

// ---------------------------------------------------------------------------
// Helper: pack a Status-only response.
inline void reply(Response &r, Status s)
{
    r = Response{s, 0, 0, 0, 0};
}

// ---------------------------------------------------------------------------
// Handlers: free functions, flat-in/flat-out, never panicking.

namespace builtin {

// --- 0: ping — health / round-trip probe ----------------------------------
// in : a0 = payload
// out: ret0 = payload + 1, ret1 = ABI version
inline void ping(const Request &in, Response &out, void *)
{
    out.status = Status::Ok;
    out.ret0 = in.a0 + 1;
    out.ret1 = 1; // SWOS syscall ABI version
}

// --- 1: time_now_ms --------------------------------------------------------
inline void time_now_ms(const Request &, Response &out, void *)
{
    out.status = Status::Ok;
    out.ret0 = rtos::now_ms();
}

// --- 2: uptime_ms -----------------------------------------------------------
inline void uptime_ms(const Request &, Response &out, void *)
{
    out.status = Status::Ok;
    out.ret0 = os::System::instance().uptime();
}

// --- 3: signal_publish --------------------------------------------------------
// in : a0 = signal handle, a1 = value
// A stopped dispatcher or a full queue is Busy (retry), not a crash:
// the guest loses one sample, the watch keeps running.
inline void signal_publish(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *sig = k->signals.get(in.a0);
    if (sig == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = sig->publish(in.a1) ? Status::Ok : Status::Busy;
}

// --- 4: signal_subscribe ---------------------------------------------------------
// in : a0 = signal handle, a1 = trampoline table index, a2 = guest ctx
// out: ret0 = subscription id
//
// a1 is an index into the runtime's trampoline table (client.hpp):
// code pointers never cross the boundary (they do not fit a Word, and
// an index is capability-shaped — the kernel can only ever invoke a
// callback the runtime explicitly published). Delivery runs in the
// dispatcher task context (Signal semantics); the trampoline only
// runs while the subscription is alive — unsubscribe joins any
// in-flight pass first.
//
// IMPORTANT: the Signal slot is taken under the subs mutex (Signal's
// own slot lock nests inside, not vice versa: Signal's dispatch pass
// never takes subs_mutex). Deadlock-freedom argument: subscribers of a
// Signal run under its slot mutex and may NOT call back into the
// syscall layer (guest trampolines are guest code; the runtime's own
// walls apply). unsubscribe takes subs_mutex, then Signal's.
inline void signal_subscribe(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *sig = k->signals.get(in.a0);
    if (sig == nullptr || in.a1 == 0) {
        reply(out, Status::Invalid);
        return;
    }
    auto guard = k->subs_mutex.lock_guard();
    for (std::size_t i = 0; i < KernelCtx::kMaxSubs; ++i) {
        if (!k->subs[i].alive) {
            auto *fn = sys::trampolines.get(in.a1); // published callback
            if (fn == nullptr) {
                reply(out, Status::Invalid); // unknown trampoline index
                return;
            }
            auto &s = k->subs[i];
            s.fn = *fn;
            s.ctx = reinterpret_cast<void *>(static_cast<std::uintptr_t>(in.a2));
            s.signal_handle = in.a0;
            s.trampoline = in.a1;
            s.signal_slot = sig->subscribe(
                [k, i](Word v) {
                    const KernelCtx::Sub &sub = k->subs[i]; // index captured by value
                    sub.fn(v, sub.ctx);
                });
            if (s.signal_slot < 0) {
                // Signal slot table full: report as exhaustion
                reply(out, Status::NoMemory);
                return;
            }
            s.alive = true;
            out.status = Status::Ok;
            out.ret0 = static_cast<Word>(i);
            return;
        }
    }
    reply(out, Status::NoMemory); // sub table full
}

// --- 5: signal_unsubscribe --------------------------------------------------------
// in : a0 = subscription id
// Detaches the Signal slot (joining any in-flight dispatch pass —
// after this the guest trampoline can never run again) and frees the
// sub table slot. The runtime MUST unsubscribe before its state
// pointer dies (see the demo's guest shutdown path).
inline void signal_unsubscribe(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    if (in.a0 >= KernelCtx::kMaxSubs) {
        reply(out, Status::Invalid);
        return;
    }
    auto guard = k->subs_mutex.lock_guard();
    KernelCtx::Sub &s = k->subs[in.a0];
    if (!s.alive) {
        reply(out, Status::Invalid); // stale or already detached
        return;
    }
    s.alive = false;
    if (auto *sig = k->signals.get(s.signal_handle); sig != nullptr) {
        sig->unsubscribe(s.signal_slot); // joins an in-flight pass
    }
    // Free the trampoline slot: the Sub was its only referent, so a
    // churn of subscribe/unsubscribe cannot exhaust the table. The
    // runtime re-publishes callbacks at its own init; anything still
    // published at runtime teardown is reclaimed there.
    sys::trampolines.remove(s.trampoline);
    s.trampoline = kNilHandle;
    reply(out, Status::Ok);
}

// --- 6: queue_open -------------------------------------------------------------------
// in : a0 = queue handle
// out: ret0 = capacity
inline void queue_open(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *q = k->queues.get(in.a0);
    if (q == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = Status::Ok;
    out.ret0 = static_cast<Word>(q->capacity());
}

// --- 7: queue_push ---------------------------------------------------------------------
// in : a0 = queue handle, a1 = value
// Non-blocking push (kNoTimeout): a full queue is Busy — the guest
// retries or drops, it never blocks inside the boundary.
inline void queue_push(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *q = k->queues.get(in.a0);
    if (q == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = q->push(in.a1, rtos::kNoTimeout) ? Status::Ok : Status::Busy;
}

// --- 8: queue_pop ------------------------------------------------------------------------
// in : a0 = queue handle, a1 = timeout_ms (clamped to kPopMaxMs so a
//      guest cannot hold the server hostage with a "pop forever")
// out: ret0 = value, ret1 = 1 if a message arrived
inline constexpr Word kPopMaxMs = 100;

inline void queue_pop(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *q = k->queues.get(in.a0);
    if (q == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    const Word want = in.a1 > kPopMaxMs ? kPopMaxMs : in.a1;
    if (auto v = q->pop(want)) {
        out.status = Status::Ok;
        out.ret0 = *v;
        out.ret1 = 1;
    } else {
        out.status = Status::Ok;
        out.ret1 = 0; // timeout: no message, not an error
    }
}

// --- 9: queue_pending ----------------------------------------------------------------------
inline void queue_pending(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *q = k->queues.get(in.a0);
    if (q == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = Status::Ok;
    out.ret0 = static_cast<Word>(q->size());
}

// --- 10: gpio_read ---------------------------------------------------------------------------
// in : a0 = pin handle
// out: ret0 = level (0/1)
inline void gpio_read(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *pin = k->pins.get(in.a0);
    if (pin == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = Status::Ok;
    out.ret0 = pin->read() ? 1u : 0u;
}

// --- 11: gpio_write ---------------------------------------------------------------------------
// in : a0 = pin handle, a1 = level
// Only output pins are ever published to the table; writing anything
// else is Invalid, never a stage-2 panic at the boundary.
inline void gpio_write(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *pin = k->pins.get(in.a0);
    if (pin == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    if (pin->dir() != io::Dir::Output) {
        reply(out, Status::Invalid);
        return;
    }
    pin->write(in.a1 != 0);
    out.status = Status::Ok;
}

// --- 12: mem_pool_info -------------------------------------------------------------------------
// in : a0 = pool handle
// out: ret0 = capacity, ret1 = free slots, ret2 = peak usage
inline void mem_pool_info(const Request &in, Response &out, void *ctx)
{
    auto *k = static_cast<KernelCtx *>(ctx);
    auto *pool = k->pools.get(in.a0);
    if (pool == nullptr) {
        reply(out, Status::Invalid);
        return;
    }
    out.status = Status::Ok;
    out.ret0 = static_cast<Word>(pool->capacity());
    out.ret1 = static_cast<Word>(pool->free_count());
    out.ret2 = static_cast<Word>(pool->peak_used());
}

} // namespace builtin

// ---------------------------------------------------------------------------
// The call entries: {index, name, handler} bound as compile-time constants.
// Indices are the guest-visible ABI — append-only, never renumber.

struct Ping {
    static constexpr CallIndex  index = 0;
    static constexpr const char *name = "ping";
    static constexpr HandlerFn  handler = &builtin::ping;
};

struct TimeNowMs {
    static constexpr CallIndex  index = 1;
    static constexpr const char *name = "time_now_ms";
    static constexpr HandlerFn  handler = &builtin::time_now_ms;
};

struct UptimeMs {
    static constexpr CallIndex  index = 2;
    static constexpr const char *name = "uptime_ms";
    static constexpr HandlerFn  handler = &builtin::uptime_ms;
};

struct SignalPublish {
    static constexpr CallIndex  index = 3;
    static constexpr const char *name = "signal_publish";
    static constexpr HandlerFn  handler = &builtin::signal_publish;
};

struct SignalSubscribe {
    static constexpr CallIndex  index = 4;
    static constexpr const char *name = "signal_subscribe";
    static constexpr HandlerFn  handler = &builtin::signal_subscribe;
};

struct SignalUnsubscribe {
    static constexpr CallIndex  index = 5;
    static constexpr const char *name = "signal_unsubscribe";
    static constexpr HandlerFn  handler = &builtin::signal_unsubscribe;
};

struct QueueOpen {
    static constexpr CallIndex  index = 6;
    static constexpr const char *name = "queue_open";
    static constexpr HandlerFn  handler = &builtin::queue_open;
};

struct QueuePush {
    static constexpr CallIndex  index = 7;
    static constexpr const char *name = "queue_push";
    static constexpr HandlerFn  handler = &builtin::queue_push;
};

struct QueuePop {
    static constexpr CallIndex  index = 8;
    static constexpr const char *name = "queue_pop";
    static constexpr HandlerFn  handler = &builtin::queue_pop;
};

struct QueuePending {
    static constexpr CallIndex  index = 9;
    static constexpr const char *name = "queue_pending";
    static constexpr HandlerFn  handler = &builtin::queue_pending;
};

struct GpioRead {
    static constexpr CallIndex  index = 10;
    static constexpr const char *name = "gpio_read";
    static constexpr HandlerFn  handler = &builtin::gpio_read;
};

struct GpioWrite {
    static constexpr CallIndex  index = 11;
    static constexpr const char *name = "gpio_write";
    static constexpr HandlerFn  handler = &builtin::gpio_write;
};

struct MemPoolInfo {
    static constexpr CallIndex  index = 12;
    static constexpr const char *name = "mem_pool_info";
    static constexpr HandlerFn  handler = &builtin::mem_pool_info;
};

// ---------------------------------------------------------------------------
// The stage-3 syscall table. Entries MUST stay sorted by index; the
// registry's compile-time net refuses duplicates, gaps and reordering.
using BuiltinRegistry =
    Registry<Ping, TimeNowMs, UptimeMs, SignalPublish, SignalSubscribe,
             SignalUnsubscribe, QueueOpen, QueuePush, QueuePop,
             QueuePending, GpioRead, GpioWrite, MemPoolInfo>;

// Fire the registry's compile-time invariants (no gaps, no duplicates,
// in-order rows, no null handlers) in every translation unit that sees
// the built-in table. constexpr and free.
namespace detail {
[[maybe_unused]] constexpr RegistryChecked<BuiltinRegistry>
    kBuiltinRegistryChecked{};
} // namespace detail

// kSyscallCount: guest-visible size of the table (docs / ABI version).
inline constexpr std::size_t kSyscallCount = BuiltinRegistry::size();

} // namespace swos::syscall
