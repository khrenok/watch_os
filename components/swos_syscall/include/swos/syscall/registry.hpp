// SPDX-License-Identifier: MIT
/*
 * swos/syscall/registry.hpp
 *
 * Constexpr call registry: the syscall table proper. Every call is a
 * compile-time struct with three static members —
 *
 *   struct Ping {
 *       static constexpr CallIndex index   = 0;
 *       static constexpr const char *name = "ping";
 *       static constexpr HandlerFn handler = &do_ping;
 *   };
 *
 * — and the whole table materializes as a constexpr array of
 * {index, name, handler} rows. The "indexed syscalls" pattern
 * (syscalls.h style), but with C++17: no macros, no link-order
 * surprises, and a static_assert net that catches gaps, collisions and
 * null handlers at compile time.
 *
 * Handler shape:
 *   void handler(const Request &, Response &, void *kernel_ctx);
 *
 * Handlers are flat-in/flat-out by construction: the Request/Response
 * ABI is enforced by the signature, handlers resolve capability handles
 * through ObjectTable and answer with a Status — they never hand a
 * pointer back to the guest.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "swos/syscall/abi.hpp"

namespace swos::syscall {

// HandlerFn: what every registered call boils down to. `kernel_ctx` is
// the server's context pointer (the object that owns the tables of
// kernel objects) — untrusted code never sees it, let alone sets it.
using HandlerFn = void (*)(const Request &, Response &, void *kernel_ctx);

// RegistryEntry: one row of the syscall table (what Reg::table()
// produces). Kept a plain struct so it can be walked by tools/tests.
struct RegistryEntry {
    CallIndex   index;
    const char *name;
    HandlerFn   handler;
};

// CallSpec: the concept every entry type satisfies (checked by the
// static_asserts in Registry below).
//   struct MyCall {
//       static constexpr CallIndex index = N;      // guest-visible ABI
//       static constexpr const char *name = "..."; // diagnostics only
//       static constexpr HandlerFn handler = &fn;  // kernel side
//   };

// Registry<E0, E1, ...>: the compile-time table. Entry types carry
// their own indices; the registry orders rows by template position,
// which MUST match index order (asserted below).
template <typename... Es>
class Registry {
public:
    static constexpr std::size_t kSize = sizeof...(Es);
    static_assert(kSize > 0, "an empty registry is not a registry");

    // Every entry must be a CallSpec with the right member shapes.
    static_assert((std::is_same_v<decltype(Es::index), const CallIndex> && ...),
                  "every entry needs: static constexpr CallIndex index");
    static_assert(
        (std::is_convertible_v<decltype(Es::handler), HandlerFn> && ...),
        "every entry needs: static constexpr HandlerFn handler");

    using Row = RegistryEntry;

    // table(): constexpr rows, materialized once per process.
    static constexpr std::array<Row, kSize> table()
    {
        return std::array<Row, kSize>{{Row{Es::index, Es::name, Es::handler}...}};
    }

    // size(): number of registered calls. By the no-gaps contract
    // below this equals the highest index + 1, so dispatch() can use
    // the index directly as the row offset.
    static constexpr std::size_t size() { return kSize; }
};

namespace detail {

// registry_invariants<Reg>(): all structural safety nets in one
// constexpr function so static_assert reads once:
//   - no duplicate indices
//   - no gaps and in-order rows (row position == row index)
//   - no null handlers
// Evolving the table: always APPEND a new entry with the next index;
// indices are guest-visible and must never be renumbered.
template <typename Reg>
constexpr bool registry_invariants()
{
    constexpr auto tbl = Reg::table();
    bool seen[Reg::kSize] = {};
    for (const auto &row : tbl) {
        if (row.index >= Reg::kSize) {
            return false; // out of range
        }
        if (seen[row.index]) {
            return false; // duplicate
        }
        seen[row.index] = true;
        if (tbl[row.index].index != row.index) {
            return false; // rows must be position-sorted by index
        }
        if (row.handler == nullptr) {
            return false;
        }
    }
    for (bool s : seen) {
        if (!s) {
            return false; // gap
        }
    }
    return true;
}

} // namespace detail

// Instantiate a registry's safety net at first use; builtins.hpp does
// this for the built-in table.
template <typename Reg>
struct RegistryChecked {
    static_assert(detail::registry_invariants<Reg>(),
                  "syscall registry invariant broken: duplicate/missing/"
                  "out-of-order index or null handler. Append new calls "
                  "with the next free index, never renumber existing ones");
};

// dispatch(): run one request against the registry. Pure kernel-side
// machinery: resolves the index, rejects unknown calls with
// Status::NoEntry. Per-caller admission (identity, budget) happens
// BEFORE, in the Gate, so a denied call never reaches a handler.
template <typename Reg>
inline void dispatch(const Request &req, Response &resp, void *kernel_ctx)
{
    constexpr auto tbl = Reg::table();

    if (req.call >= Reg::size()) {
        resp = Response{Status::NoEntry, 0, 0, 0, 0};
        return;
    }
    // In-order contract: row position == index (static_asserted).
    const RegistryEntry &row = tbl[req.call];
    row.handler(req, resp, kernel_ctx);
}

} // namespace swos::syscall
