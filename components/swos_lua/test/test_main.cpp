// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS LUA module (stage 4).
 *
 * Suites:
 *   heap        — SandboxHeap: layout math, alignment, coalescing,
 *                 cap/leak accounting, realloc paths, stress churn
 *   sandbox     — LuaApp walls: source-only load, stdlib whitelist,
 *                 env privacy, instruction budget, memory cap, leak audit
 *   bridge mock — sys.* surface against a canned kernel: word ranges,
 *                 status mapping, the full 13-call ABI sequence,
 *                 trampoline slots, event drops, slot capacity
 *   bridge real — one Lua guest through the REAL stage-3 boundary
 *                 (Gate + KernelCtx + Signal dispatcher + fake GPIO),
 *                 budget wall and all — TSan bait like the syscall suite
 *
 * Links against the swos_rtos fake kernel (real OS threads); the
 * trampoline tables and queues are exercised cross-thread for real.
 */

#include "swos/lua/lua.hpp"
#include "swos/syscall/syscall.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace swos::syscall;
namespace luam = swos::lua;

// ---------------------------------------------------------------------------
// helpers

// LogSink: captures the app's print() output for assertions.
struct LogSink {
    std::string out;
    static void hook(const char *line, std::size_t len, void *user)
    {
        static_cast<LogSink *>(user)->out.append(line, len);
        static_cast<LogSink *>(user)->out.push_back('\n');
    }
};

// deterministic PRNG for the heap stress (reproducible failures)
inline std::uint32_t next_rand(std::uint32_t &seed)
{
    seed = seed * 1664525u + 1013904223u;
    return seed >> 8;
}

// a compact aligned arena, the way the runtime really hands one over
#define SWOS_TEST_ARENA(name, bytes)                                          \
    alignas(swos::lua::SandboxHeap::kAlign) static std::uint8_t name[bytes]

// ---------------------------------------------------------------------------
// 1. SandboxHeap

void test_heap()
{
    std::printf("[lua: heap]\n");

    // reset() validation: alignment, size floor
    SWOS_TEST_ARENA(buf, 2048);
    swos::lua::SandboxHeap h;
    CHECK(h.reset(buf, sizeof(buf)));
    CHECK(!h.reset(nullptr, sizeof(buf)));
    CHECK(!h.reset(buf, 16));                       // below kMinArena
    CHECK(!h.reset(buf + 1, sizeof(buf) - 1));      // misaligned
    CHECK(!h.reset(buf, 2049));                     // not 16-multiple

    CHECK(h.capacity() == 2048);
    CHECK(h.used() == 0);
    CHECK(h.stats().allocs == 0 && h.stats().frees == 0 &&
          h.stats().oom == 0);

    // layout math: payload 100 -> align16(100)=112 +16 hdr +8 ftr = 136
    // -> padded to a 144-byte block
    void *a = h.alloc(100);
    CHECK(a != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(a) % 16 == 0);
    CHECK(h.used() == 144);
    CHECK(h.stats().allocs == 1);

    // alloc(0) degrades to the minimal block, never a sub-minimal one
    void *z = h.alloc(0);
    CHECK(z != nullptr && z != a);
    CHECK(h.used() == 144 + 48);

    h.free(a);
    CHECK(h.used() == 48);
    CHECK(h.stats().frees == 1);

    // free(nullptr) is a no-op (the lua_Alloc contract)
    h.free(nullptr);
    CHECK(h.stats().frees == 1);

    h.free(z);
    CHECK(h.used() == 0);

    // coalesce forward: [a][b][c], free b then a -> one 288 block
    void *p1 = h.alloc(100);
    void *p2 = h.alloc(100);
    void *p3 = h.alloc(100);
    CHECK(p1 && p2 && p3);
    CHECK(p1 != p2 && p2 != p3 && p1 != p3);
    h.free(p2);
    h.free(p1);
    // 100 payload needs a 144 block; a 253-payload block needs 288 —
    // it can only fit if p1+p2 coalesced
    void *big = h.alloc(253);
    CHECK(big != nullptr);
    CHECK(h.used() == 288 + 144); // big + p3 still live
    h.free(big);
    h.free(p3);
    CHECK(h.used() == 0);

    // coalesce backward: free the LEFT block first, then the right —
    // the merged span must serve a near-arena allocation
    void *q1 = h.alloc(100);
    void *q2 = h.alloc(100);
    CHECK(q1 && q2);
    h.free(q1);
    h.free(q2);
    void *huge = h.alloc(2016); // 2032-byte block: whole arena minus p3-era
    CHECK(huge != nullptr);
    h.free(huge);
    CHECK(h.used() == 0);

    // cap: refusals are NULL + an oom count, never a crash
    CHECK(h.alloc(5000) == nullptr);
    CHECK(h.stats().oom == 1);
    void *kept[16];
    int got = 0;
    for (int i = 0; i < 16; ++i) {
        kept[i] = h.alloc(100);
        if (kept[i] != nullptr) {
            CHECK(reinterpret_cast<std::uintptr_t>(kept[i]) % 16 == 0);
            ++got;
        }
    }
    CHECK(got < 16); // 2048/144: 14 fit; the rest refused
    CHECK(h.stats().oom > 1);
    for (int i = 0; i < got; ++i) {
        h.free(kept[i]);
    }
    CHECK(h.used() == 0);

    // realloc: in-place absorb of the successor
    void *r1 = h.alloc(100);
    CHECK(r1 != nullptr);
    std::memcpy(r1, "0123456789", 10);
    void *r2 = h.realloc(r1, 200); // grows into the free tail in place
    CHECK(r2 != nullptr);
    CHECK(std::memcmp(r2, "0123456789", 10) == 0);
    CHECK(h.used() == 240); // block for payload 200 -> align16(200)+24->240
    h.free(r2);

    // realloc: copy path when the successor is busy
    void *c1 = h.alloc(100);
    void *c2 = h.alloc(100); // pins the region right after c1
    CHECK(c1 && c2);
    std::memcpy(c1, "ABCDEFGH", 8);
    void *c3 = h.realloc(c1, 400); // must move (no room after c1)
    CHECK(c3 != nullptr && c3 != c1);
    CHECK(std::memcmp(c3, "ABCDEFGH", 8) == 0);
    h.free(c2);
    h.free(c3);
    CHECK(h.used() == 0);

    // realloc(NULL, n) == alloc; realloc(p, 0) == free
    void *g1 = h.realloc(nullptr, 100);
    CHECK(g1 != nullptr);
    CHECK(h.realloc(g1, 0) == nullptr);
    CHECK(h.used() == 0);
    h.reset(buf, sizeof(buf)); // fresh counters for the stress below
}

void test_heap_stress()
{
    std::printf("[lua: heap stress]\n");

    SWOS_TEST_ARENA(arena, 8192);
    swos::lua::SandboxHeap h;
    CHECK(h.reset(arena, sizeof(arena)));

    struct Slot {
        void *p;
        std::size_t n;
    };
    Slot live[64] = {};
    int live_count = 0;
    std::uint32_t seed = 0xC0FFEEu;

    for (int i = 0; i < 1000; ++i) {
        const std::uint32_t op = next_rand(seed) % 10u;
        if (op < 4 && live_count < 64) { // alloc
            const std::size_t n = 16 + next_rand(seed) % 497;
            void *p = h.alloc(n);
            CHECK(h.used() <= h.capacity());
            if (p == nullptr) {
                continue; // arena honestly full at this moment
            }
            CHECK(reinterpret_cast<std::uintptr_t>(p) % 16 == 0);
            // no two live blocks may overlap
            const std::uint8_t *lo = static_cast<std::uint8_t *>(p);
            for (int j = 0; j < live_count; ++j) {
                const std::uint8_t *o = static_cast<std::uint8_t *>(live[j].p);
                CHECK(lo + n <= o || o + live[j].n <= lo);
            }
            live[live_count].p = p;
            live[live_count].n = n;
            ++live_count;
        } else if (op < 6 && live_count > 0) { // free random
            const int idx = static_cast<int>(next_rand(seed) %
                                            static_cast<std::uint32_t>(live_count));
            h.free(live[idx].p);
            live[idx] = live[live_count - 1];
            --live_count;
            CHECK(h.used() <= h.capacity());
        } else if (live_count > 0) { // realloc random
            const int idx = static_cast<int>(next_rand(seed) %
                                            static_cast<std::uint32_t>(live_count));
            const std::size_t n = 16 + next_rand(seed) % 497;
            void *old = live[idx].p;
            void *p = h.realloc(old, n);
            CHECK(h.used() <= h.capacity());
            if (p == nullptr) {
                continue; // contract: the old block stays valid
            }
            CHECK(reinterpret_cast<std::uintptr_t>(p) % 16 == 0);
            const std::uint8_t *lo = static_cast<std::uint8_t *>(p);
            for (int j = 0; j < live_count; ++j) {
                if (j == idx) {
                    continue;
                }
                const std::uint8_t *o = static_cast<std::uint8_t *>(live[j].p);
                CHECK(lo + n <= o || o + live[j].n <= lo);
            }
            live[idx].p = p;
            live[idx].n = n;
        }
    }

    for (int j = 0; j < live_count; ++j) {
        h.free(live[j].p);
    }
    CHECK(h.used() == 0);               // full coalescing: every byte home
    CHECK(h.stats().allocs == h.stats().frees); // allocator net zero
}

// ---------------------------------------------------------------------------
// 2. LuaApp sandbox walls

void test_app_sandbox()
{
    std::printf("[lua: app sandbox]\n");

    LogSink sink;
    luam::LuaApp app{{32768, 100000}};
    CHECK(app.alive());
    CHECK(app.env_ref() != LUA_NOREF);
    app.set_log(&LogSink::hook, &sink);

    // capability injection + env-scoped top level
    app.set_global_u32("SW_X", 41);
    CHECK(app.load_source("answer = SW_X + 1", "cap") == luam::RunStatus::Ok);
    luam::Word ret = 0;
    CHECK(app.get_global_u32("answer", &ret));
    CHECK(ret == 42);

    // call(): returns, missing handlers
    CHECK(app.load_source("function add(v) return v + 1 end", "fn") ==
          luam::RunStatus::Ok);
    CHECK(app.call("add", 41, &ret) == luam::RunStatus::Ok);
    CHECK(ret == 42);
    CHECK(app.call("no_such_fn", 0, nullptr) == luam::RunStatus::NoHandler);

    // print() goes to the hook, tab-separated
    sink.out.clear();
    CHECK(app.load_source("print('hello', 42)", "print") ==
          luam::RunStatus::Ok);
    CHECK(sink.out.find("hello\t42") != std::string::npos);

    // wall 1: source only — a binary chunk header is refused outright
    CHECK(app.load_source("\x1b" "Lua" "Q", "bin") == luam::RunStatus::SyntaxError);
    CHECK(std::strstr(app.last_error(), "binary") != nullptr);
    CHECK(app.error_count() == 1); // every recorded failure is one status

    // errors are statuses, never aborts
    CHECK(app.load_source("error('boom')", "err") == luam::RunStatus::RuntimeError);
    CHECK(std::strstr(app.last_error(), "boom") != nullptr);
    CHECK(app.error_count() == 2);
    CHECK(app.call("add", 1, &ret) == luam::RunStatus::Ok); // VM still sane
    CHECK(ret == 2);

    // a non-string error object must not crash the reporter
    CHECK(app.load_source("error({code=7})", "obj") ==
          luam::RunStatus::RuntimeError);

    // syntax error
    CHECK(app.load_source("x = = 1", "syn") == luam::RunStatus::SyntaxError);

    // wall 2: whitelist — nothing dangerous resolves, the good set does
    CHECK(app.load_source(
        "miss = 0\n"
        "for _, k in ipairs({'io','os','package','debug','dofile',"
        "'loadfile','require','collectgarbage','warn','_G'}) do\n"
        "  if _ENV[k] ~= nil then miss = miss + 1 end\n"
        "end\n"
        "have = 0\n"
        "for _, k in ipairs({'print','string','table','math','pairs',"
        "'tostring','coroutine','select','pcall'}) do\n"
        "  if _ENV[k] ~= nil then have = have + 1 end\n"
        "end",
        "wl") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("miss", &ret) && ret == 0);
    CHECK(app.get_global_u32("have", &ret) && ret == 9);

    // load() is the text-only wrapper: binary via load() refused,
    // text via load() works
    CHECK(app.load_source(
        "binload = (load('\\27LuaQ') == nil) and 1 or 0\n"
        "two = load('return 1 + 1')()\n",
        "ld") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("binload", &ret) && ret == 1);
    CHECK(app.get_global_u32("two", &ret) && ret == 2);

    // env privacy: the metatable is masked, the guest cannot rewire it
    CHECK(app.load_source(
        "masked = (getmetatable(_ENV) == 'swos: protected') and 1 or 0\n"
        "mt_locked = (select(1, pcall(setmetatable, _ENV, {})) == false) and 1 or 0\n",
        "mt") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("masked", &ret) && ret == 1);
    CHECK(app.get_global_u32("mt_locked", &ret) && ret == 1); // refused

    // env privacy between apps: app globals never bleed
    luam::LuaApp other{{32768, 100000}};
    other.load_source("leak = 123", "leak");
    CHECK(app.load_source("foreign = (leak == nil) and 1 or 0", "iso") ==
          luam::RunStatus::Ok);
    CHECK(app.get_global_u32("foreign", &ret) && ret == 1);

    // wall 4: instruction budget kills a runaway, VM survives it
    luam::LuaApp spin{{32768, 20000}};
    CHECK(spin.load_source("function spin() while true do end end",
                          "spin") == luam::RunStatus::Ok);
    CHECK(spin.call("spin", 0, nullptr) == luam::RunStatus::BudgetExceeded);
    CHECK(std::strstr(spin.last_error(), "budget") != nullptr);
    CHECK(spin.error_count() == 1);
    CHECK(spin.load_source("ok = 7", "after") == luam::RunStatus::Ok);
    CHECK(spin.get_global_u32("ok", &ret) && ret == 7);

    // wall 3: the memory cap turns allocation storms into a status
    luam::LuaApp tiny{{21 * 1024, 100000}};
    CHECK(tiny.load_source("s = string.rep('x', 100000)", "mem") ==
          luam::RunStatus::NoMemory);
    CHECK(std::strstr(tiny.last_error(), "memory") != nullptr);
    CHECK(tiny.heap_stats().oom > 0);
    CHECK(tiny.load_source("fine = 5", "mem2") == luam::RunStatus::Ok);
    CHECK(tiny.get_global_u32("fine", &ret) && ret == 5);

    // coroutines work under the hook (resumes are budgeted too)
    CHECK(app.load_source(
        "local co = coroutine.wrap(function()\n"
        "  local a = coroutine.yield(10)\n"
        "  return a + 5\n"
        "end)\n"
        "first = co()\n"
        "second = co(100)\n",
        "co") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("first", &ret) && ret == 10);
    CHECK(app.get_global_u32("second", &ret) && ret == 105);

    // heap telemetry reflects reality
    CHECK(app.heap_stats().used > 0);
    CHECK(app.heap_stats().peak > 0);
    CHECK(app.heap_stats().peak <= app.heap_stats().capacity);

    // GC churn, then the teardown audit: every arena byte comes home
    CHECK(app.load_source(
        "local t = {}\n"
        "for i = 1, 100 do t[i] = tostring(i) .. 's' end\n"
        "gc_churn = #t\n",
        "churn") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("gc_churn", &ret) && ret == 100);

    app.close();
    CHECK(!app.alive());
    CHECK(app.leak_bytes() == 0);
    other.close();
    CHECK(other.leak_bytes() == 0);
    spin.close();
    CHECK(spin.leak_bytes() == 0);
    tiny.close();
    CHECK(tiny.leak_bytes() == 0);
}

// ---------------------------------------------------------------------------
// 3. sys.* bridge against a canned kernel

// MockKernel: records every request, answers from a scriptable impl.
// Kernel-side bookkeeping (sub id -> trampoline) mirrors what the REAL
// builtin does, but only for requests the impl ACCEPTS — a refused
// subscribe never burns an id (the stage-3 kernel would refuse it
// before minting one either).
struct MockKernel {
    std::vector<Request> seen;
    std::map<Word, Word> sub_to_tramp; // kernel-side sub -> trampoline
    std::function<Response(const Request &)> impl;
    Word next_sub = 100;

    Caller caller()
    {
        return [this](const Request &r) {
            seen.push_back(r);
            Response resp = impl(r);
            if (r.call == kSigSubIndex &&
                resp.status == Status::Ok) {
                sub_to_tramp[resp.ret0] = r.a1;
            }
            if (r.call == kSigUnsubIndex) {
                auto it = sub_to_tramp.find(r.a0);
                if (it != sub_to_tramp.end()) {
                    sys::trampolines.remove(it->second); // what the
                    sub_to_tramp.erase(it);              // builtin does
                }
            }
            return resp;
        };
    }

    static Response ok(Word r0 = 1, Word r1 = 2, Word r2 = 3, Word r3 = 4)
    {
        return Response{Status::Ok, r0, r1, r2, r3};
    }
};

void test_bridge_mock()
{
    std::printf("[lua: bridge (mock kernel)]\n");
    CHECK(sys::trampolines.used() == 0); // suite hygiene

    LogSink sink;
    luam::LuaApp app{{32768, 200000}};
    app.set_log(&LogSink::hook, &sink);
    swos::rtos::Queue<luam::GuestEvent> events{8};
    luam::Bridge bridge{app, events};

    MockKernel mk;
    auto canned = [&mk](const Request &r) -> Response {
        if (r.call == kPingIndex) {
            return MockKernel::ok(r.a0 + 1, 1, 0, 0);
        }
        if (r.call == kSigSubIndex) {
            mk.next_sub += 1;
            return MockKernel::ok(mk.next_sub, 2, 3, 0); // fresh sub id
        }
        return MockKernel::ok(1000, 2000, 3000, 0);
    };
    mk.impl = canned;
    bridge.bind(mk.caller());

    // ping carries through the typed stub, with the ABI version word
    CHECK(app.load_source("pong, abi = sys.ping(41)", "p1") ==
          luam::RunStatus::Ok);
    luam::Word v = 0;
    CHECK(app.get_global_u32("pong", &v) && v == 42);
    CHECK(app.get_global_u32("abi", &v) && v == 1);

    // word-range validation happens BEFORE the crossing
    CHECK(app.load_source(
        "neg_ok = (select(1, pcall(sys.ping, -5)) == false) and 1 or 0\n"
        "frac_ok = (select(1, pcall(sys.ping, 1.5)) == false) and 1 or 0\n"
        "big_ok = (select(1, pcall(sys.ping, 4294967296)) == false) and 1 or 0\n"
        "max_ok = (sys.ping(4294967294) == 4294967295) and 1 or 0\n"
        "huh = sys.ping('text')",
        "rng") == luam::RunStatus::RuntimeError);
    CHECK(app.get_global_u32("neg_ok", &v) && v == 1);
    CHECK(app.get_global_u32("frac_ok", &v) && v == 1);
    CHECK(app.get_global_u32("big_ok", &v) && v == 1);
    CHECK(app.get_global_u32("max_ok", &v) && v == 1);

    // status mapping: every kernel failure answers nil + status name
    mk.impl = [](const Request &) {
        return Response{Status::Busy, 0, 0, 0, 0};
    };
    CHECK(app.load_source("nilv, why = sys.ping(0)", "busy") ==
          luam::RunStatus::Ok);
    CHECK(app.get_global_u32("nilv", &v) == false); // nil is not a number
    CHECK(app.load_source("w0 = (why == 'busy') and 1 or 0", "w0") ==
          luam::RunStatus::Ok);
    CHECK(app.get_global_u32("w0", &v) && v == 1);

    mk.impl = [](const Request &) {
        return Response{Status::NoEntry, 0, 0, 0, 0};
    };
    CHECK(app.load_source("nilv2, why2 = sys.time_now_ms()", "noent") ==
          luam::RunStatus::Ok);
    CHECK(app.load_source("w2 = (why2 == 'no-entry') and 1 or 0", "w2") ==
          luam::RunStatus::Ok);
    CHECK(app.get_global_u32("w2", &v) && v == 1);

    // the full ABI surface, in order: every call crosses exactly once
    // with the right index and flat arguments
    mk.impl = canned;
    mk.seen.clear();
    CHECK(app.load_source(
        "sink = {}\n"
        "sink[1] = sys.ping(11)\n"
        "sink[2] = sys.time_now_ms()\n"
        "sink[3] = sys.uptime_ms()\n"
        "sink[4] = sys.signal_publish(12, 13)\n"
        "sink[5] = sys.queue_open(14)\n"
        "sink[6] = sys.queue_push(15, 16)\n"
        "v_qpop = sys.queue_pop(17, 5)\n"
        "sink[7] = 7\n"
        "sink[8] = sys.queue_pending(18)\n"
        "sink[9] = sys.gpio_read(19)\n"
        "sink[10] = sys.gpio_write(20, 1)\n"
        "cap, fre, peak = sys.mem_pool_info(21)\n"
        "count = #sink\n",
        "abi") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("count", &v) && v == 10);
    CHECK(app.get_global_u32("cap", &v) && v == 1000);
    CHECK(app.get_global_u32("fre", &v) && v == 2000);
    CHECK(app.get_global_u32("peak", &v) && v == 3000);
    static const CallIndex expected[] = {
        kPingIndex, kTimeNowIndex, kUptimeIndex, kSigPubIndex,
        kQueueOpenIndex, kQueuePushIndex, kQueuePopIndex,
        kQueuePendingIndex, kGpioReadIndex, kGpioWriteIndex,
        kMemPoolInfoIndex};
    CHECK(mk.seen.size() == 11);
    for (std::size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        CHECK(mk.seen[i].call == expected[i]);
    }
    // queue_pop folds "no message" into busy — the canned ret1=1 says
    // "arrived", so the value came through
    CHECK(app.get_global_u32("v_qpop", &v) && v == 1000);

    // --- subscribe/unsubscribe with the REAL trampoline machinery ----
    CHECK(app.load_source(
        "sub, err = sys.subscribe(5, function(val)\n"
        "  if val == 99 then error('cb boom') end\n"
        "  got = val\n"
        "end)\n",
        "sub") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("sub", &v) && v == 101);
    CHECK(sys::trampolines.used() == 1);
    CHECK(bridge.live_slots() == 1);
    CHECK(mk.seen.back().call == kSigSubIndex);
    CHECK(mk.seen.back().a0 == 5);

    // fire the published trampoline the way the kernel would (here:
    // from the test thread — the queue makes it a guest event)
    const Word tramp_h = mk.seen.back().a1;
    auto *fn = sys::trampolines.get(tramp_h);
    CHECK(fn != nullptr && *fn != nullptr);
    (*fn)(3650, nullptr);
    CHECK(events.size() == 1);
    auto ev = events.pop();
    CHECK(ev.has_value());
    CHECK(bridge.deliver(*ev) == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("got", &v) && v == 3650);

    // an erroring callback is a status, not a crash — and the next
    // delivery still works
    (*fn)(99, nullptr);
    ev = events.pop();
    CHECK(bridge.deliver(*ev) == luam::RunStatus::RuntimeError);
    CHECK(app.error_count() >= 1);
    (*fn)(4242, nullptr);
    ev = events.pop();
    CHECK(bridge.deliver(*ev) == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("got", &v) && v == 4242);

    // a full queue drops events instead of blocking the dispatcher
    for (int i = 0; i < 10; ++i) {
        (*fn)(7, nullptr);
    }
    CHECK(bridge.dropped() == 2); // 10 pushes into depth 8
    int drained = 0;
    while ((ev = events.pop(0))) { // non-blocking drain: empty = done
        CHECK(bridge.deliver(*ev) == luam::RunStatus::Ok);
        ++drained;
    }
    CHECK(drained == 8);
    CHECK(app.get_global_u32("got", &v) && v == 7);

    // unsubscribe: kernel drops the trampoline slot, bridge drops the
    // Lua ref; a stale queued event is skipped quietly
    CHECK(app.load_source("bye = (sys.unsubscribe(101) == true) and 1 or 0",
                          "unsub") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("bye", &v) && v == 1);
    CHECK(sys::trampolines.used() == 0);
    CHECK(bridge.live_slots() == 0);
    CHECK(bridge.push_event(luam::GuestEvent{0, 1}));
    ev = events.pop();
    CHECK(bridge.deliver(*ev) == luam::RunStatus::Ok); // stale tag: skip

    // a failed subscribe cleans up its own slot before answering
    mk.impl = [&canned](const Request &r) -> Response {
        if (r.call == kSigSubIndex) {
            return Response{Status::Invalid, 0, 0, 0, 0};
        }
        return canned(r);
    };
    CHECK(app.load_source("bad, berr = sys.subscribe(6, function() end)",
                          "fail") == luam::RunStatus::Ok);
    CHECK(app.load_source("bw = (bad == nil and berr == 'invalid') and 1 or 0",
                          "bw") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("bw", &v) && v == 1);
    CHECK(sys::trampolines.used() == 0);
    CHECK(bridge.live_slots() == 0);

    // slot capacity is the shared trampoline table (8); churn reuses
    mk.impl = canned;
    CHECK(app.load_source(
        "okn = 0\n"
        "first = 0\n"
        "for i = 1, 8 do\n"
        "  local s = sys.subscribe(7, function() end)\n"
        "  if s then okn = okn + 1 first = s end\n"
        "end\n"
        "ninth, nerr = sys.subscribe(7, function() end)\n",
        "cap8") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("okn", &v) && v == 8);
    CHECK(app.load_source("ne = (ninth == nil and nerr == 'no-memory') and 1 or 0",
                          "ne") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("ne", &v) && v == 1);
    CHECK(sys::trampolines.used() == 8);
    // free one, take it back
    CHECK(app.load_source(
        "sys.unsubscribe(first)\n"
        "again = sys.subscribe(7, function() end)\n",
        "reuse") == luam::RunStatus::Ok);
    CHECK(app.get_global_u32("again", &v) && v != 0);
    CHECK(sys::trampolines.used() == 8);

    // teardown: detach_all unwinds every live subscription
    bridge.detach_all();
    CHECK(sys::trampolines.used() == 0);
    CHECK(bridge.live_slots() == 0);

    app.close();
    CHECK(app.leak_bytes() == 0);
}

// ---------------------------------------------------------------------------
// 4. One Lua guest through the REAL stage-3 boundary

void test_bridge_real_gate()
{
    std::printf("[lua: bridge (real gate, real dispatcher)]\n");
    swos::io::fake::reset();
    CHECK(sys::trampolines.used() == 0); // suite hygiene

    swos::com::Dispatcher dispatcher{8, "com_lua"};
    swos::com::Signal<Word> temp{dispatcher};
    swos::io::Gpio led{2, swos::io::Dir::Output};
    swos::io::Gpio rdy{3, swos::io::Dir::Output};
    KernelCtx kctx;
    const Word lh = kctx.pins.put(&led);
    const Word rh = kctx.pins.put(&rdy);
    const Word sh = kctx.signals.put(&temp);
    CHECK(lh != kNilHandle && rh != kNilHandle && sh != kNilHandle);

    static constexpr const char *kScript = R"LUA(
        state = 0
        seen = 0
        wall = 0
        function on_start()
            local pong = sys.ping(41)
            if pong ~= 42 then return end
            local id = sys.subscribe(SW_TEMP, function(c)
                seen = c
                sys.gpio_write(SW_LED, c > 3000 and 1 or 0)
            end)
            if not id then return end
            state = 1
            sys.gpio_write(SW_RDY, 1)
        end
        function on_idle()
            if sys.ping(0) == nil then wall = wall + 1 end
        end
    )LUA";

    LogSink sink;
    luam::LuaApp app{{32 * 1024, 200000}};
    app.set_log(&LogSink::hook, &sink);
    app.set_global_u32("SW_LED", lh);
    app.set_global_u32("SW_RDY", rh);
    app.set_global_u32("SW_TEMP", sh);
    CHECK(app.load_source(kScript, "guest") == luam::RunStatus::Ok);

    swos::rtos::Queue<luam::GuestEvent> events{8};
    luam::Bridge bridge{app, events};
    std::atomic<bool> stop{false};
    CHECK(dispatcher.start());

    std::thread guest([&] {
        Gate<2> gate;
        CHECK(gate.register_guest(/*budget=*/8)); // 8 calls/second
        Caller caller = [&](const Request &r) {
            return gate.invoke(r, BuiltinRegistry{}, &kctx);
        };
        bridge.bind(caller);
        CHECK(app.call("on_start", 0, nullptr) == luam::RunStatus::Ok);
        for (;;) {
            auto ev = events.pop(20);
            if (ev.has_value()) {
                (void)bridge.deliver(*ev);
                continue;
            }
            if (stop.load(std::memory_order_relaxed)) {
                break;
            }
            (void)app.call("on_idle", 0, nullptr);
        }
        bridge.detach_all();
        CHECK(sys::trampolines.used() == 0);
    });

    // readiness observable: race-free (the fake GPIO bank is atomic,
    // unlike the VM which the guest thread owns)
    CHECK(harness::wait_until(
        [] { return swos::io::fake::level[3].load(); }));
    CHECK(swos::io::fake::level[2].load() == false); // not yet

    // a real signal publish -> dispatcher task -> trampoline -> queue
    // -> guest task -> Lua callback -> gpio_write through the gate
    CHECK(temp.publish(3650));
    CHECK(harness::wait_until([] { return swos::io::fake::level[2].load(); }));
    CHECK(temp.publish(100)); // below threshold: LED off again
    CHECK(harness::wait_until(
        [] { return !swos::io::fake::level[2].load(); }));

    // let the guest idle for a while: its once-per-idle pings must run
    // into the 8-per-second budget wall (wall > 0 below)
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    stop.store(true, std::memory_order_relaxed);
    guest.join();

    // VM quiesced: inspect what the guest saw
    luam::Word v = 0;
    CHECK(app.get_global_u32("state", &v) && v == 1);
    CHECK(app.get_global_u32("seen", &v) && v == 100);
    CHECK(app.get_global_u32("wall", &v) && v > 0); // the budget wall held
    CHECK(app.error_count() == 0);                  // and it was clean

    dispatcher.stop();
    kctx.signals.remove(sh);
    kctx.pins.remove(lh);
    kctx.pins.remove(rh);

    app.close();
    CHECK(app.leak_bytes() == 0);
}

// ---------------------------------------------------------------------------

} // namespace

int main()
{
    test_heap();
    test_heap_stress();
    test_app_sandbox();
    test_bridge_mock();
    test_bridge_real_gate();
    return harness::summary("SWOS LUA");
}
