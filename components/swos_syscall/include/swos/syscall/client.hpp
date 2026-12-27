// SPDX-License-Identifier: MIT
/*
 * swos/syscall/client.hpp
 *
 * Guest-side typed stubs: the only API untrusted code is meant to see.
 * Each stub packs its arguments into a flat Request, crosses the
 * boundary through a Caller hook and unpacks the Response.
 *
 * Why a hook and not the Gate directly: the guest address space (stage
 * 4: Lua/WASM sandbox) does not link the kernel — it gets a single
 * function pointer installed by the runtime, which forwards Requests
 * to the real Gate. In host tests and the stage-3 demo the hook IS the
 * gate's invoke(). Swapping the transport later (shared-memory mailbox,
 * real trap instruction, IPC queue) changes nothing above this file.
 *
 *   sys::Caller caller = [](const Request &r) {
//       return gate.invoke(r, sys::BuiltinRegistry{}, &kctx);
//   };
 *   sys::Client<...> cl{caller};
 *   auto pong = cl.ping(41);                  // -> 42
 *   auto hq = cl.queue_open(q_handle);        // -> capability id
 */

#pragma once

#include <cstdint>
#include <functional>
#include <type_traits>

#include "swos/syscall/abi.hpp"
#include "swos/syscall/builtins.hpp"
#include "swos/syscall/table.hpp"

namespace swos::syscall {

// Call indices used by the stubs. They mirror the registry entries
// one-to-one; static_asserts pin them to the real table so the two can
// never drift apart.
static_assert(BuiltinRegistry::size() == 13, "stage-3 table size");
static_assert(Ping::index == 0, "client index drift");
static_assert(SignalSubscribe::index == 4, "client index drift");
static_assert(MemPoolInfo::index == 12, "client index drift");

inline constexpr CallIndex kPingIndex          = Ping::index;
inline constexpr CallIndex kTimeNowIndex       = TimeNowMs::index;
inline constexpr CallIndex kUptimeIndex        = UptimeMs::index;
inline constexpr CallIndex kSigPubIndex        = SignalPublish::index;
inline constexpr CallIndex kSigSubIndex        = SignalSubscribe::index;
inline constexpr CallIndex kSigUnsubIndex      = SignalUnsubscribe::index;
inline constexpr CallIndex kQueueOpenIndex     = QueueOpen::index;
inline constexpr CallIndex kQueuePushIndex     = QueuePush::index;
inline constexpr CallIndex kQueuePopIndex      = QueuePop::index;
inline constexpr CallIndex kQueuePendingIndex = QueuePending::index;
inline constexpr CallIndex kGpioReadIndex      = GpioRead::index;
inline constexpr CallIndex kGpioWriteIndex    = GpioWrite::index;
inline constexpr CallIndex kMemPoolInfoIndex  = MemPoolInfo::index;

// Caller: the one bridge function the guest runtime installs. Must be
// non-blocking in the guest's world view (bounded server work), never
// panics on hostile input, returns a flat Response.
using Caller = std::function<Response(const Request &)>;

// Result<T>: status + one unwrapped payload word. The guest's only
// error-handling shape: check .ok, read .value.
template <typename T = Word>
struct Result {
    Status status = Status::Denied;
    T     value{};

    bool ok() const { return status == Status::Ok; }
    explicit operator bool() const { return ok(); }
};

namespace detail {

// call_raw(): one boundary crossing. Fill Request, invoke, unwrap.
inline Response call_raw(const Caller &caller, CallIndex idx,
                         Word a0 = 0, Word a1 = 0, Word a2 = 0,
                         Word a3 = 0, Word a4 = 0)
{
    Request req{idx, a0, a1, a2, a3, a4};
    return caller(req);
}

} // namespace detail

// TrampolineFn/Table: see table.hpp — the runtime's published-callback
// registry, shared between the guest stubs and the kernel handlers.
using TrampolineFn = void (*)(Word value, void *ctx);
using TrampolineTable = ObjectTable<TrampolineFn, 8>;

// Client: typed façade over the flat ABI. One instance per guest;
// stores the Caller hook by reference to the runtime's transport.
class Client final {
public:
    explicit Client(Caller caller) : caller_(std::move(caller)) {}

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    Client(Client &&) = default;
    Client &operator=(Client &&) = default;

    // --- 0: ping — echo + ABI version -----------------------------------
    Result<Word> ping(Word payload = 0) const
    {
        const Response r =
            detail::call_raw(caller_, kPingIndex, payload);
        return Result<Word>{r.status, r.ret0};
    }

    // --- 1/2: clocks -----------------------------------------------------
    Result<Word> time_now_ms() const
    {
        const Response r = detail::call_raw(caller_, kTimeNowIndex);
        return Result<Word>{r.status, r.ret0};
    }

    Result<Word> uptime_ms() const
    {
        const Response r = detail::call_raw(caller_, kUptimeIndex);
        return Result<Word>{r.status, r.ret0};
    }

    // --- 3/4/5: signals ----------------------------------------------------
    Status signal_publish(Word signal_handle, Word value) const
    {
        return detail::call_raw(caller_, kSigPubIndex, signal_handle, value)
            .status;
    }

    // signal_subscribe(): register `fn` in the runtime's trampoline
    // table and subscribe with that INDEX — a 32-bit word that safely
    // crosses the boundary (function POINTERS do not: they are
    // pointer-width, the ABI word is not). Returns the sub id.
    // signal_subscribe(): registers `fn` in the runtime's trampoline
    // table and subscribes with that INDEX. The slot is released on
    // unsubscribe (kernel-side), so a churn of subscribe/unsubscribe
    // cannot exhaust the table; the runtime tears the rest down at
    // its own shutdown.
    Result<Word> signal_subscribe(Word signal_handle,
                                  void (*fn)(Word, void *), Word ctx) const
    {
        const Word fn_index = sys::trampolines.put(&fn);
        if (fn_index == kNilHandle) {
            return Result<Word>{Status::NoMemory, 0};
        }
        const Response r = detail::call_raw(caller_, kSigSubIndex,
                                            signal_handle, fn_index, ctx);
        return Result<Word>{r.status, r.ret0};
    }

    Status signal_unsubscribe(Word sub_id) const
    {
        return detail::call_raw(caller_, kSigUnsubIndex, sub_id).status;
    }

    // --- 6..9: queues -------------------------------------------------------
    Result<Word> queue_open(Word queue_handle) const
    {
        const Response r = detail::call_raw(caller_, kQueueOpenIndex,
                                            queue_handle);
        return Result<Word>{r.status, r.ret0};
    }

    Status queue_push(Word queue_handle, Word value) const
    {
        return detail::call_raw(caller_, kQueuePushIndex, queue_handle, value)
            .status;
    }

    // queue_pop(): ret1 carries "message arrived"; the Client folds it
    // into a Result whose .ok() means "got one" and status Busy means
    // "empty after timeout".
    Result<Word> queue_pop(Word queue_handle, Word timeout_ms) const
    {
        const Response r = detail::call_raw(caller_, kQueuePopIndex,
                                            queue_handle, timeout_ms);
        Result<Word> res{r.status, r.ret0};
        if (res.ok() && r.ret1 == 0) {
            res.status = Status::Busy; // timed out, no message
        }
        return res;
    }

    Result<Word> queue_pending(Word queue_handle) const
    {
        const Response r = detail::call_raw(caller_, kQueuePendingIndex,
                                            queue_handle);
        return Result<Word>{r.status, r.ret0};
    }

    // --- 10/11: gpio ---------------------------------------------------------
    Result<Word> gpio_read(Word pin_handle) const
    {
        const Response r =
            detail::call_raw(caller_, kGpioReadIndex, pin_handle);
        return Result<Word>{r.status, r.ret0};
    }

    Status gpio_write(Word pin_handle, Word level) const
    {
        return detail::call_raw(caller_, kGpioWriteIndex, pin_handle, level)
            .status;
    }

    // --- 12: pools ------------------------------------------------------------
    struct PoolInfo {
        Word capacity;
        Word free_slots;
        Word peak_used;
    };
    Result<PoolInfo> mem_pool_info(Word pool_handle) const
    {
        const Response r = detail::call_raw(caller_, kMemPoolInfoIndex,
                                            pool_handle);
        return Result<PoolInfo>{r.status, PoolInfo{r.ret0, r.ret1, r.ret2}};
    }

private:
    Caller caller_;
};

} // namespace swos::syscall
