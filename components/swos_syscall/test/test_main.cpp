// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS SYSCALL module
 * (stage 3: ABI, registry, capability tables, admission gate,
 * built-in calls, guest-side client).
 *
 * Links against the swos_rtos fake kernel (real OS threads), so
 * cross-thread admission and budget races are exercised for real
 * (TSan-clean by requirement, like every SWOS suite).
 */

#include "swos/syscall/syscall.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <string>
#include <cstdio>
#include <thread>

namespace {

using namespace swos::syscall;

// ---------------------------------------------------------------------------
// helpers

// A fresh server stack per scenario: gate + kernel context + client
// wired through a lambda. Tests build it inside their own scope.
struct Server {
    using Gate4 = Gate<4>;
    Gate4       gate;
    KernelCtx   kctx;
    Caller caller;

    explicit Server(bool register_here = true, Word budget = 0)
        : caller([this](const Request &r) {
              return gate.invoke(r, BuiltinRegistry{}, &kctx);
          })
    {
        if (register_here) {
            CHECK(gate.register_guest(budget));
        }
    }
};

// A published-signal fixture: COM dispatcher + Signal<Word> + handle.
struct SignalFixture {
    swos::com::Dispatcher dispatcher{8, "com_t"};
    swos::com::Signal<Word> signal{dispatcher};
    Word handle = kNilHandle;
    KernelCtx &k;

    explicit SignalFixture(KernelCtx &ctx) : k(ctx)
    {
        CHECK(dispatcher.start());
        handle = k.signals.put(&signal);
        CHECK(handle != kNilHandle);
    }
    ~SignalFixture()
    {
        dispatcher.stop();
        k.signals.remove(handle); // release the published object
    }
};

// ---------------------------------------------------------------------------
// 1. ABI: flatness, packing, status vocabulary

void test_abi()
{
    std::printf("[syscall: abi]\n");
    static_assert(std::is_trivially_copyable_v<Request>, "flat request");
    static_assert(std::is_trivially_copyable_v<Response>, "flat response");
    static_assert(sizeof(Word) == 4, "one word = one register");
    static_assert(sizeof(Request) == 6 * sizeof(Word), "call + 5 args");
    static_assert(sizeof(Response) == 5 * sizeof(Word), "status + 4 rets");
    CHECK(sizeof(Request) == 24);
    CHECK(sizeof(Response) == 20);

    // pack/unpack round trip for sub-word types
    CHECK(pack_word<std::uint8_t>(0xAB) == 0xAB);
    CHECK(unpack_word<std::uint8_t>(0xAB) == 0xAB);
    const float f = 1.5f;
    CHECK(unpack_word<float>(pack_word(f)) == f);
    CHECK(status_name(Status::Ok) == std::string("ok"));
    CHECK(status_name(Status::NoEntry) == std::string("no-entry"));
    CHECK(status_name(Status::Denied) == std::string("denied"));
    CHECK(status_name(Status::NoMemory) == std::string("no-memory"));
    CHECK(status_name(Status::Invalid) == std::string("invalid"));
    CHECK(status_name(Status::Busy) == std::string("busy"));
    CHECK(status_name(Status::NotReady) == std::string("not-ready"));

    // nil handle is never a live one
    CHECK(kNilHandle == 0);
}

// ---------------------------------------------------------------------------
// 2. ObjectTable: generations, stale handles, capacity

void test_object_table()
{
    std::printf("[syscall: object table]\n");
    ObjectTable<int, 3> t;

    int a = 1, b = 2, c = 3;
    CHECK(t.used() == 0);

    Word ha = t.put(&a);
    Word hb = t.put(&b);
    Word hc = t.put(&c);
    CHECK(ha != kNilHandle && hb != kNilHandle && hc != kNilHandle);
    CHECK(t.used() == 3);
    CHECK(t.get(ha) == &a);
    CHECK(t.get(hb) == &b);
    CHECK(t.get(hc) == &c);

    // full table: put refused
    int d = 4;
    CHECK(t.put(&d) == kNilHandle);
    CHECK(t.used() == 3);

    // nil and foreign handles read as nullptr
    CHECK(t.get(kNilHandle) == nullptr);
    CHECK(t.get(0xDEADBEEF) == nullptr);

    // remove + re-put: generation bump kills the old handle
    t.remove(hb);
    CHECK(t.get(hb) == nullptr); // stale
    CHECK(t.used() == 2);
    Word hb2 = t.put(&d);
    CHECK(hb2 != kNilHandle);
    CHECK(handle_index(hb2) == handle_index(hb)); // same slot...
    CHECK(handle_generation(hb2) != handle_generation(hb)); // ...new era
    CHECK(t.get(hb2) == &d);
    CHECK(t.get(hb) == nullptr); // the old handle is dead for good

    // remove with a WRONG generation does not free the slot
    t.remove(hb); // stale remove: no-op
    CHECK(t.get(hb2) == &d);
    CHECK(t.used() == 3); // a, c, d — the re-put refilled the slot

    // generation wrap: 15 uses of one slot cycle generations 1..15->1
    ObjectTable<char, 1> w;
    char x = 'x';
    Word last{};
    for (int i = 0; i < 16; ++i) {
        const Word h = w.put(&x);
        CHECK(h != kNilHandle);
        last = h;
        w.remove(h);
    }
    CHECK(handle_generation(last) != 0); // never lands on the reserved 0
    CHECK(w.get(last) == nullptr);

    // put(nullptr) is refused
    CHECK(t.put(nullptr) == kNilHandle);
}

// ---------------------------------------------------------------------------
// 3. Registry: dispatch, NoEntry, invariants (compile-time + runtime)

void test_registry()
{
    std::printf("[syscall: registry]\n");

    // the built-in table is materialized, sized, ordered
    constexpr auto tbl = BuiltinRegistry::table();
    CHECK(BuiltinRegistry::size() == 13);
    CHECK(kSyscallCount == 13);
    CHECK(tbl[0].index == 0);
    CHECK(std::string(tbl[0].name) == "ping");
    CHECK(tbl[12].index == 12);
    CHECK(std::string(tbl[12].name) == "mem_pool_info");
    for (std::size_t i = 0; i < BuiltinRegistry::size(); ++i) {
        CHECK(tbl[i].index == i); // in-order contract
        CHECK(tbl[i].handler != nullptr);
    }

    // raw dispatch: ping through the registry, no gate
    KernelCtx k;
    Request req{kPingIndex, 40, 0, 0, 0, 0};
    Response resp{Status::Denied, 0, 0, 0, 0};
    dispatch<BuiltinRegistry>(req, resp, &k);
    CHECK(resp.status == Status::Ok);
    CHECK(resp.ret0 == 41);
    CHECK(resp.ret1 == 1); // ABI version

    // unknown index -> NoEntry, no crash, nothing ran
    Request bad{9999, 0, 0, 0, 0, 0};
    dispatch<BuiltinRegistry>(bad, resp, &k);
    CHECK(resp.status == Status::NoEntry);

    // 0xFFFF (kInvalidCall) -> NoEntry too
    Request inv{kInvalidCall, 0, 0, 0, 0, 0};
    dispatch<BuiltinRegistry>(inv, resp, &k);
    CHECK(resp.status == Status::NoEntry);
}

// ---------------------------------------------------------------------------
// 4. Gate: identity wall (kernel code is not a guest)

void test_gate_identity()
{
    std::printf("[syscall: gate identity]\n");
    Server srv{false}; // nothing registered yet

    CHECK(srv.gate.guest_count() == 0);
    CHECK(!srv.gate.is_guest());

    // an unregistered caller is rejected on EVERY call, including ping
    Client kernel_side{srv.caller}; // not a guest
    CHECK(kernel_side.ping(1).status == Status::Denied);
    CHECK(kernel_side.time_now_ms().status == Status::Denied);
    Request req{kPingIndex, 0, 0, 0, 0, 0};
    Response resp = srv.gate.invoke(req, BuiltinRegistry{}, &srv.kctx);
    CHECK(resp.status == Status::Denied);

    // registration from a DIFFERENT thread does not vouch for this one:
    // the gate records the registering task's handle only.
    std::thread other([&] { srv.gate.register_guest(0); });
    other.join();
    CHECK(srv.gate.guest_count() == 1);
    CHECK(!srv.gate.is_guest()); // still not US
    CHECK(kernel_side.ping(2).status == Status::Denied);

    // a thread that registers ITSELF is a guest and can call
    bool guest_there = false;
    std::thread guest([&] {
        CHECK(srv.gate.register_guest(0));
        guest_there = srv.gate.is_guest();
        Client cl{srv.caller};
        CHECK(cl.ping(7).status == Status::Ok);
        CHECK(cl.ping(7).value == 8);
    });
    guest.join();
    CHECK(guest_there);
    CHECK(srv.gate.guest_count() == 2); // other + guest

    // unregister revokes access immediately (the guest does it itself)
    std::thread revoke([&] {
        CHECK(srv.gate.register_guest(0));
        Client cl{srv.caller};
        CHECK(cl.ping(7).ok());
        CHECK(srv.gate.unregister_guest());
        CHECK(!srv.gate.is_guest());
        CHECK(cl.ping(7).status == Status::Denied);
    });
    revoke.join();
    CHECK(srv.gate.guest_count() == 2); // other + guest, revoke cleaned up

    // duplicate registration is refused (idempotent)
    CHECK(srv.gate.register_guest(0));
    CHECK(!srv.gate.register_guest(0));
    CHECK(srv.gate.unregister_guest());
}

// ---------------------------------------------------------------------------
// 5. Gate: budget wall

void test_gate_budget()
{
    std::printf("[syscall: gate budget]\n");
    Server srv{true, /*budget=*/4}; // 4 calls per second

    Client cl{srv.caller};
    CHECK(srv.gate.budget_left() == 4);

    // first 4 calls pass
    int ok_count = 0;
    for (int i = 0; i < 4; ++i) {
        if (cl.ping(i).ok()) {
            ++ok_count;
        }
    }
    CHECK(ok_count == 4);
    CHECK(srv.gate.budget_left() == 0);

    // the 5th within the same second is Busy, the 6th too
    CHECK(cl.ping(100).status == Status::Busy);
    CHECK(cl.ping(101).status == Status::Busy);

    // after a window rollover the budget refills (lazy refill on use)
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(cl.ping(200).ok()); // window rolled: full budget again
    CHECK(srv.gate.budget_left() == 3);

    // budget=0 means unlimited
    Server unlim{true, 0};
    Client cu{unlim.caller};
    for (int i = 0; i < 200; ++i) {
        if (!cu.ping(i).ok()) {
            CHECK(false);
            break;
        }
    }
    CHECK(cu.ping(0).ok());

    // the guest table is bounded: 4 slots (Gate<4>), fill the rest
    std::thread guests[3];
    std::atomic<int> admitted{0};
    for (auto &g : guests) {
        g = std::thread([&] {
            if (srv.gate.register_guest(0)) {
                admitted.fetch_add(1);
            }
        });
    }
    for (auto &g : guests) {
        g.join();
    }
    CHECK(admitted.load() == 3); // 4 slots total, 1 used by main
    CHECK(srv.gate.guest_count() == 4);

    std::thread overflow([&] {
        CHECK(!srv.gate.register_guest(0)); // table full
    });
    overflow.join();
}

// ---------------------------------------------------------------------------
// 6. Built-in calls end-to-end (guest through the full boundary)

void test_builtins()
{
    std::printf("[syscall: builtins]\n");
    Server srv;

    Client cl{srv.caller};

    // 0: ping
    auto pong = cl.ping(41);
    CHECK(pong.ok());
    CHECK(pong.value == 42);

    // 1: time_now_ms grows monotonically (the fake ticker counts
    // real 1 ms steps in its own thread; generous lower bound here)
    const Word t0 = cl.time_now_ms().value;
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const Word t1 = cl.time_now_ms().value;
    CHECK(t1 - t0 >= 10);

    // 2: uptime_ms (System singleton never brought up here -> 0)
    CHECK(cl.uptime_ms().ok());
    CHECK(cl.uptime_ms().value == 0);

    // 3: signal publish/subscribe through the boundary
    {
        SignalFixture fx{srv.kctx};

        // invalid handle -> Invalid, never a panic
        CHECK(cl.signal_publish(kNilHandle, 5) == Status::Invalid);
        CHECK(cl.signal_subscribe(kNilHandle, nullptr, 0).status ==
              Status::Invalid);

        // a real subscription via static trampoline
        static std::atomic<Word> seen{0};
        struct Tramp {
            static void call(Word v, void *) { seen.store(v); }
        };
        auto sub = cl.signal_subscribe(fx.handle, &Tramp::call, 0);
        CHECK(sub.ok());
        CHECK(cl.signal_publish(fx.handle, 4242) == Status::Ok);
        CHECK(harness::wait_until([&] { return seen.load() == 4242; }));
        CHECK(fx.signal.get() == 4242);

        // publish to a stopped dispatcher is Busy, not an error state
        // (skip: fixture keeps it running; covered by COM suite)

        // unsubscribe kills the delivery
        CHECK(cl.signal_unsubscribe(sub.value) == Status::Ok);
        CHECK(cl.signal_publish(fx.handle, 99) == Status::Ok);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(seen.load() == 4242); // unchanged after unsubscribe

        // double unsubscribe is Invalid
        CHECK(cl.signal_unsubscribe(sub.value) == Status::Invalid);

        // bounded twice over: the sub table (kMaxSubs=8) AND the
        // Signal's own slot table (kMaxSlots=4 per Signal). The first
        // live sub still holds one Signal slot, so three more fit;
        // then the SIGNAL reports exhaustion first.
        Word ids[KernelCtx::kMaxSubs];
        int got = 0;
        for (int i = 0; i < static_cast<int>(KernelCtx::kMaxSubs); ++i) {
            auto s = cl.signal_subscribe(fx.handle, &Tramp::call, 0);
            if (s.ok()) {
                ids[got++] = s.value;
            } else {
                CHECK(s.status == Status::NoMemory);
                break;
            }
        }
        CHECK(got == 4); // Signal<Word> kMaxSlots: all 4 now (sub1 freed)
        for (int i = 0; i < got; ++i) {
            CHECK(cl.signal_unsubscribe(ids[i]) == Status::Ok);
        }
    }

    // 6..9: queues
    {
        swos::rtos::Queue<Word> q{2};
        Word qh = srv.kctx.queues.put(&q);
        CHECK(qh != kNilHandle);

        CHECK(cl.queue_open(qh).ok());
        CHECK(cl.queue_open(qh).value == 2); // capacity
        CHECK(cl.queue_pending(qh).value == 0);

        CHECK(cl.queue_push(qh, 10) == Status::Ok);
        CHECK(cl.queue_push(qh, 20) == Status::Ok);
        CHECK(cl.queue_pending(qh).value == 2);
        CHECK(cl.queue_push(qh, 30) == Status::Busy); // full

        auto v = cl.queue_pop(qh, /*timeout_ms=*/50);
        CHECK(v.ok() && v.value == 10); // FIFO
        v = cl.queue_pop(qh, 50);
        CHECK(v.ok() && v.value == 20);
        v = cl.queue_pop(qh, /*timeout_ms=*/30); // empty: times out
        CHECK(!v.ok() && v.status == Status::Busy);

        // pop clamps the timeout server-side: 10 seconds asked, the
        // call still returns in ~100 ms (kPopMaxMs)
        const auto started = std::chrono::steady_clock::now();
        v = cl.queue_pop(qh, 10000);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        CHECK(!v.ok());
        CHECK(took.count() < 500); // clamped, not 10 s

        // invalid handles
        CHECK(cl.queue_open(kNilHandle).status == Status::Invalid);
        CHECK(cl.queue_push(kNilHandle, 1) == Status::Invalid);
        CHECK(cl.queue_pop(kNilHandle, 1).status == Status::Invalid);
        CHECK(cl.queue_pending(0x123).status == Status::Invalid);
    }

    // 10/11: gpio (host fake bank)
    {
        swos::io::fake::reset();
        swos::io::Gpio led{2, swos::io::Dir::Output};
        swos::io::Gpio btn{0, swos::io::Dir::Input, swos::io::Pull::Up};
        Word lh = srv.kctx.pins.put(&led);
        Word bh = srv.kctx.pins.put(&btn);
        CHECK(lh != kNilHandle && bh != kNilHandle);

        CHECK(cl.gpio_write(lh, 1) == Status::Ok);
        CHECK(swos::io::fake::level[2].load());
        CHECK(cl.gpio_read(lh).value == 1);

        swos::io::fake::level[0].store(true); // "press"
        CHECK(cl.gpio_read(bh).value == 1);
        swos::io::fake::level[0].store(false);
        CHECK(cl.gpio_read(bh).value == 0);

        // writing an INPUT pin through the boundary: Invalid, no panic
        const int panics_before =
            swos::rtos::fake::panic_count.load();
        CHECK(cl.gpio_write(bh, 1) == Status::Invalid);
        CHECK(swos::rtos::fake::panic_count.load() == panics_before);
        CHECK(cl.gpio_write(kNilHandle, 1) == Status::Invalid);
        CHECK(cl.gpio_read(0x555).status == Status::Invalid);
    }

    // 12: mem pool info
    {
        swos::mem::Pool<Word, 8> pool;
        Word ph = srv.kctx.pools.put(&pool);
        CHECK(ph != kNilHandle);

        auto info = cl.mem_pool_info(ph);
        CHECK(info.ok());
        CHECK(info.value.capacity == 8);
        CHECK(info.value.free_slots == 8);
        CHECK(info.value.peak_used == 0);

        auto p1 = pool.make(7u);
        auto p2 = pool.make(8u);
        info = cl.mem_pool_info(ph);
        CHECK(info.value.free_slots == 6);
        CHECK(info.value.peak_used == 2);
        (void)p1;
        (void)p2;

        CHECK(cl.mem_pool_info(kNilHandle).status == Status::Invalid);
    }
}

// ---------------------------------------------------------------------------
// 7. Client stubs vs raw ABI (drift guard)

void test_client_matches_abi()
{
    std::printf("[syscall: client stubs]\n");
    Server srv;
    Client cl{srv.caller};

    // every stub must produce the SAME response as a hand-packed call
    // (protects the index mirror in client.hpp)
    struct Probe {
        const Caller &caller;
        Response raw(CallIndex idx, Word a0 = 0, Word a1 = 0, Word a2 = 0)
        {
            Request r{idx, a0, a1, a2, 0, 0};
            return caller(r);
        }
    } probe{srv.caller};

    CHECK(cl.ping(9).value == probe.raw(kPingIndex, 9).ret0);
    CHECK(cl.time_now_ms().ok());
    CHECK(probe.raw(kTimeNowIndex).status == Status::Ok);
    CHECK(cl.uptime_ms().value == probe.raw(kUptimeIndex).ret0);

    // subscribe stub packs {handle, fn, ctx} in that order
    static std::atomic<Word> got{0};
    struct T2 {
        static void call(Word v, void *) { got.store(v); }
    };
    swos::com::Dispatcher d{4, "d2"};
    swos::com::Signal<Word> s{d};
    Word sh = srv.kctx.signals.put(&s);
    CHECK(d.start());
    static void (*t2_ptr)(Word, void *) = &T2::call;
    auto via_stub = cl.signal_subscribe(sh, &T2::call, 0);
    CHECK(via_stub.ok());
    // raw path: publish the SAME callback into the trampoline table and
    // subscribe by INDEX — the handler resolves a1 as a table index
    const Word fn_index = sys::trampolines.put(&t2_ptr);
    CHECK(fn_index != kNilHandle);
    auto via_raw = probe.raw(kSigSubIndex, sh, fn_index, 0);
    CHECK(via_raw.status == Status::Ok);
    // two independent sub ids, both attached to the same signal
    CHECK(cl.signal_unsubscribe(via_stub.value) == Status::Ok);
    CHECK(cl.signal_unsubscribe(via_raw.ret0) == Status::Ok);
    sys::trampolines.remove(fn_index); // tidy the shared table
    d.stop();
    srv.kctx.signals.remove(sh);
}

// ---------------------------------------------------------------------------
// 8. Cross-thread syscall stress (TSan bait)

void test_concurrent_guests()
{
    std::printf("[syscall: concurrent guests]\n");
    Server srv; // main thread is a guest (unlimited budget)
    Client cl{srv.caller};

    swos::rtos::Queue<Word> q{64};
    Word qh = srv.kctx.queues.put(&q);

    // three more guest threads hammering the same boundary; pushes to a
    // full queue are dropped as Busy (guest policy), so the guests
    // count their own accepted pushes and main drains exactly that.
    std::thread guests[3];
    std::atomic<int> pushed_ok{0};
    std::atomic<int> delivered{0};
    for (auto &g : guests) {
        g = std::thread([&] {
            CHECK(srv.gate.register_guest(/*budget=*/1000));
            Client c{srv.caller};
            for (int i = 0; i < 200; ++i) {
                if (c.queue_push(qh, static_cast<Word>(i)) == Status::Ok) {
                    pushed_ok.fetch_add(1);
                }
                CHECK(c.ping(i).ok());
                CHECK(c.gpio_read(0x1).status == Status::Invalid);
            }
        });
    }
    // main drains while they push (cross-thread queue traffic)
    for (int i = 0; i < 300; ++i) {
        if (cl.queue_pop(qh, 5).ok()) {
            delivered.fetch_add(1);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    for (auto &g : guests) {
        g.join();
    }
    // drain the rest
    while (cl.queue_pop(qh, 5).ok()) {
        delivered.fetch_add(1);
    }
    CHECK(delivered.load() == pushed_ok.load()); // every accepted push
    CHECK(cl.queue_pending(qh).value == 0);      // nothing left behind
    CHECK(pushed_ok.load() > 0);                 // traffic really flowed
}

// ---------------------------------------------------------------------------
// 9. Panic policy: NO syscall path may panic

void test_no_panic_policy()
{
    std::printf("[syscall: no-panic policy]\n");
    const int before = swos::rtos::fake::panic_count.load();

    Server srv;
    Client cl{srv.caller};

    // spray every call with garbage arguments: nil handles, wild
    // handles, out-of-range ids, hostile words — nothing may panic,
    // everything answers with a Status.
    for (Word h : {kNilHandle, 0x1u, 0xFF0000FFu, 0xFFFFFFFFu, 0x00ABCDEFu}) {
        cl.ping(0);
        cl.time_now_ms();
        cl.uptime_ms();
        cl.signal_publish(h, 1);
        cl.signal_subscribe(h, nullptr, 0);
        cl.signal_unsubscribe(h);
        cl.queue_open(h);
        cl.queue_push(h, 1);
        cl.queue_pop(h, 0);
        cl.queue_pending(h);
        cl.gpio_read(h);
        cl.gpio_write(h, 1);
        cl.mem_pool_info(h);
    }
    // out-of-range sub id
    CHECK(cl.signal_unsubscribe(999) == Status::Invalid);

    // unknown syscall index through the raw gate
    Request wild{static_cast<CallIndex>(13), 1, 2, 3, 4, 5};
    Response r = srv.gate.invoke(wild, BuiltinRegistry{}, &srv.kctx);
    CHECK(r.status == Status::NoEntry);

    CHECK(swos::rtos::fake::panic_count.load() == before);
}

// ---------------------------------------------------------------------------

} // namespace

int main()
{
    test_abi();
    test_object_table();
    test_registry();
    test_gate_identity();
    test_gate_budget();
    test_builtins();
    test_client_matches_abi();
    test_concurrent_guests();
    test_no_panic_policy();
    return harness::summary("SWOS SYSCALL");
}
