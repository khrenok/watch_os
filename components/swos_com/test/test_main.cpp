// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS COM module
 * (Dispatcher: deferred callbacks; Signal: latest-wins pub/sub).
 *
 * Links against the swos_rtos fake kernel (real OS threads).
 */

#include "swos/com/com.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace {

// -----------------------------------------------------------------------
void test_dispatcher_basic()
{
    std::printf("[com: dispatcher]\n");
    swos::com::Dispatcher d{8};

    CHECK(!d.is_running());
    CHECK(!d.post([] {})); // not started: refused, nothing queued
    CHECK(!d.is_running());

    CHECK(d.start());
    CHECK(d.is_running());
    CHECK(d.start() == false); // idempotent second start

    // Runs in the dispatch task, not in the caller's thread.
    std::atomic<int> ran{0};
    std::thread::id worker{};
    const std::thread::id main_id = std::this_thread::get_id();
    CHECK(d.post([&] {
        worker = std::this_thread::get_id();
        ran.fetch_add(1);
    }));
    CHECK(harness::wait_until([&] { return ran.load() == 1; }));
    CHECK(worker != main_id);

    // FIFO order (single consumer task).
    std::vector<int> order;
    std::atomic<int> pushed{0};
    for (int i = 0; i < 5; ++i) {
        CHECK(d.post([&order, &pushed, i] {
            order.push_back(i);
            pushed.fetch_add(1);
        }));
    }
    CHECK(harness::wait_until([&] { return pushed.load() == 5; }));
    CHECK((order == std::vector<int>{0, 1, 2, 3, 4}));

    // Static post: no allocation, same FIFO semantics.
    struct Ctx {
        std::atomic<int> hits{0};
    } ctx;
    CHECK(d.post_static(
        [](void *p) { static_cast<Ctx *>(p)->hits.fetch_add(1); }, &ctx));
    CHECK(harness::wait_until([&] { return ctx.hits.load() >= 1; }));

    BaseType_t woken = pdFALSE;
    CHECK(d.post_static_isr(
        [](void *p) { static_cast<Ctx *>(p)->hits.fetch_add(1); }, &ctx, woken));
    CHECK(harness::wait_until([&] { return ctx.hits.load() == 2; }));

    d.stop();
    CHECK(!d.is_running());
    CHECK(!d.post([] {})); // stopped: refused

    // Restart is allowed (fresh dispatch task).
    CHECK(d.start());
    std::atomic<int> again{0};
    CHECK(d.post([&] { again.fetch_add(1); }));
    CHECK(harness::wait_until([&] { return again.load() == 1; }));
    d.stop();
    CHECK(!d.is_running());
}

void test_dispatcher_drain()
{
    std::printf("[com: drain on stop]\n");
    // Events queued right before stop() must be either invoked or
    // disposed — the observable guarantee here is "no leak, no UAF"
    // (the boxes of undelivered events are freed by the drain pass).
    swos::com::Dispatcher d{8};
    d.start();
    std::atomic<int> ran{0};
    for (int i = 0; i < 4; ++i) {
        d.post([&ran] { ran.fetch_add(1); });
    }
    d.stop(); // some may run, the rest are disposed
    CHECK(ran.load() <= 4);
    CHECK(d.pending() == 0);

    // A never-started dispatcher disposes what was posted to it...
    // (post() refuses when not running, so the queue is simply empty)
    swos::com::Dispatcher idle{4};
    CHECK(idle.pending() == 0);
    CHECK(true);
}

// -----------------------------------------------------------------------
void test_signal_basic()
{
    std::printf("[com: signal]\n");
    swos::com::Dispatcher d{8};
    swos::com::Signal<int> s{d};

    CHECK(s.get() == 0); // default-initialized value
    CHECK(s.subscriber_count() == 0);

    std::vector<int> seen;
    std::atomic<int> calls{0};
    const int slot = s.subscribe([&](int v) {
        seen.push_back(v);
        calls.fetch_add(1);
    });
    CHECK(slot >= 0);
    CHECK(s.subscriber_count() == 1);

    CHECK(d.start());
    CHECK(s.publish(42));
    CHECK(harness::wait_until([&] { return calls.load() == 1; }));
    CHECK((seen == std::vector<int>{42}));
    CHECK(s.get() == 42);

    // Coalescing: rapid publishes arm one dispatch pass; subscribers
    // observe the LATEST value (never an older one).
    CHECK(s.publish(1));
    CHECK(s.publish(2));
    CHECK(s.publish(3));
    CHECK(harness::wait_until([&] { return calls.load() >= 2; }));
    CHECK(s.get() == 3);
    CHECK(seen.back() == 3);
    CHECK(seen.size() <= 4);      // 1 + at most 3 more passes
    CHECK(calls.load() <= 4);

    // Unsubscribe stops the callbacks; get() still works.
    s.unsubscribe(slot);
    CHECK(s.subscriber_count() == 0);
    CHECK(s.publish(7));
    CHECK(s.get() == 7);
    swos::rtos::sleep_ms(50);
    CHECK(calls.load() <= 4); // unchanged

    // Slot reuse after unsubscribe + full table.
    std::atomic<int> hits_a{0}, hits_b{0};
    s.subscribe([&](int) { hits_a.fetch_add(1); });
    s.subscribe([&](int) { hits_b.fetch_add(1); });
    s.subscribe([](int) {});
    s.subscribe([](int) {});
    CHECK(s.subscriber_count() == 4);
    CHECK(s.subscribe([](int) {}) == -1); // full: kMaxSlots = 4

    CHECK(s.publish(9));
    CHECK(harness::wait_until([&] { return hits_a.load() >= 1 && hits_b.load() >= 1; }));
    CHECK(s.get() == 9);

    d.stop(); // BEFORE the signal dies — the lifetime contract
}

void test_signal_isr_and_structs()
{
    std::printf("[com: isr/struct signals]\n");
    swos::com::Dispatcher d{4};

    // Struct messages (the COM "flat message" rule).
    struct Msg {
        std::uint32_t seq;
        float temp_c;
    };
    swos::com::Signal<Msg> m{d, Msg{7, 0.0f}};
    CHECK(m.get().seq == 7);

    // ISR-flavored publish path.
    swos::com::Signal<std::uint32_t> s{d, 55};
    CHECK(s.get() == 55);
    std::atomic<int> got{0};
    s.subscribe([&](std::uint32_t v) {
        if (v == 777) {
            got.fetch_add(1);
        }
    });
    d.start();
    BaseType_t woken = pdFALSE;
    CHECK(s.publish_isr(777, woken));
    CHECK(harness::wait_until([&] { return got.load() == 1; }));
    CHECK(s.get() == 777);

    CHECK(m.publish(Msg{3, 36.5f}));
    CHECK(harness::wait_until([&] { return m.get().seq == 3; }));

    // Publish while stopped: reported and silently dropped.
    d.stop();
    CHECK(!s.publish(1));
    CHECK(!s.publish_isr(1, woken));

    // Compile-time policy (documented by the RAII Queue tests too):
    // Signal<std::string> would fail the trivially-copyable static_assert.
    CHECK(true);
}

void test_stop_from_main_context()
{
    std::printf("[com: stop from main context]\n");
    // stop() from the dispatch task is guarded (panic + no self-join);
    // from any other task it is the normal, quiet path — checked here.
    swos::com::Dispatcher d{8};
    d.start();
    std::atomic<int> ran{0};
    d.post([&] { ran.fetch_add(1); });
    CHECK(harness::wait_until([&] { return ran.load() == 1; }));
    const int before = ::swos::rtos::fake::panic_count.load();
    d.stop(); // must NOT panic
    CHECK(!d.is_running());
    CHECK(::swos::rtos::fake::panic_count.load() == before);
}

} // namespace

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS COM module — host tests (fake kernel)\n\n");

    test_dispatcher_basic();
    test_dispatcher_drain();
    test_signal_basic();
    test_signal_isr_and_structs();
    test_stop_from_main_context();

    // No policy panic anywhere in this suite.
    CHECK(::swos::rtos::fake::panic_count.load() == 0);

    // Kernel object audit: every dispatcher task and queue reaped.
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());
    CHECK(fake_kernel::queues_created() == fake_kernel::queues_deleted());
    CHECK(fake_kernel::semaphores_created() == fake_kernel::semaphores_deleted());

    return harness::summary("SWOS COM");
}
