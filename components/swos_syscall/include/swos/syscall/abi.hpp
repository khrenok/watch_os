// SPDX-License-Identifier: MIT
/*
 * swos/syscall/abi.hpp
 *
 * The syscall ABI: everything that crosses the trust boundary travels
 * as flat, trivially copyable words — the same rule the kernel layer
 * imposes on queues and the COM layer on signals.
 *
 *   Request  — one call, in registers where possible: index + 5 args.
 *   Response — status + 4 result words.
 *   Status   — every outcome is a plain enum value; no exceptions cross
 *              the boundary (the guest never even links our libc).
 *
 * The shape is deliberately register-friendly for the ESP32 (Xtensa
 * a15..a10 window): call(), a0..a4, ret0..ret3, status. A future
 * hardware-enforced boundary (separate address space, MPU region or
 * WASM sandbox) can shuttle the same structs through a real gate
 * without touching guest-side stubs.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace swos::syscall {

// Syscall argument / result word. 32 bits — one register, no struct
// padding surprises, memcpy-safe through every transport.
using Word = std::uint32_t;

// Index of a call in the registry (constexpr-assigned, see registry.hpp).
// A full word: the Request then packs as six uniform words with no
// struct padding — memcpy-safe and register-friendly.
using CallIndex = Word;

static constexpr CallIndex kInvalidCall = 0xFFFFFFFFU;

// Status: the ONLY failure vocabulary the guest sees. Kernel panics and
// C++ exceptions stay on the kernel side of the boundary; guest code
// always gets a status word back and keeps running.
enum class Status : Word {
    Ok = 0,          // call accepted; ret words carry the payload
    NoEntry,         // index out of range (unregistered call)
    Denied,          // the caller is not allowed to use this call/object
    NoMemory,        // backing store exhausted (pool full)
    Invalid,         // malformed arguments (bad handle/flag/value)
    Busy,            // queue full, dispatcher overloaded — retry later
    NotReady,        // subsystem not started / already stopped
};

inline const char *status_name(Status s)
{
    switch (s) {
    case Status::Ok:       return "ok";
    case Status::NoEntry:  return "no-entry";
    case Status::Denied:   return "denied";
    case Status::NoMemory: return "no-memory";
    case Status::Invalid:  return "invalid";
    case Status::Busy:     return "busy";
    case Status::NotReady: return "not-ready";
    }
    return "?";
}

// Request: one guest->kernel call. Trivially copyable — safe to queue
// through rtos::Queue (the future guest task posts Requests to the
// server through exactly such a queue), memcpy through any transport,
// and reconstruct in a different address space.
struct Request {
    CallIndex call;  // which call (a registry index)
    Word a0, a1, a2, a3, a4; // in-words: handles, values, flags
};
static_assert(std::is_trivially_copyable_v<Request>,
              "Requests must stay flat: they cross the trust boundary");

// Response: the kernel's answer. `status` first so a transport can
// check acceptance before reading payload words.
struct Response {
    Status status;
    Word ret0, ret1, ret2, ret3; // out-words
};
static_assert(std::is_trivially_copyable_v<Response>,
              "Responses must stay flat: they cross the trust boundary");

// Null capability handle (see table.hpp): index or generation zero.
inline constexpr Word kNilHandle = 0;

// Pack / unpack a typed scalar <-> Word. The registry validates that a
// call's argument fits (narrowing is a compile-time property there; the
// runtime side re-checks ranges). pointee_type must be trivially
// copyable and at most one word wide — enforced by static_asserts in
// the registry.
template <typename T>
inline Word pack_word(T v)
{
    static_assert(std::is_trivially_copyable_v<T>, "flat values only");
    static_assert(sizeof(T) <= sizeof(Word), "one word or less");
    Word w = 0;
    *reinterpret_cast<T *>(&w) = v; // little-endian host & target
    return w;
}

template <typename T>
inline T unpack_word(Word w)
{
    static_assert(std::is_trivially_copyable_v<T>, "flat values only");
    static_assert(sizeof(T) <= sizeof(Word), "one word or less");
    T v{};
    *reinterpret_cast<Word *>(&v) = w; // bit copy, no numeric conversion
    return v;
}

} // namespace swos::syscall
