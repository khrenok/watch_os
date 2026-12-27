// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS RAII FreeRTOS wrapper.
 *
 * A tiny assertion layer (no external framework): each CHECK prints the
 * failing expression and location, and the process exit code reflects the
 * failure count. Tests use the fake kernel (real OS threads), so true
 * concurrency paths are exercised.
 */

#include "swos/rtos/rtos.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Tiny test framework
namespace {

int  g_failures = 0;
int  g_checks   = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);     \\
        }                                                                    \
    } while (0)

// CHECKpanics: SWOS_CHECK must call panic() exactly when the call fails.
// The hook records and swallows the panic so the process survives.
void expect_panic(const std::function<void()> &fn)
{
    const int before = ::swos::rtos::fake::panic_count.load();
    bool panicked = false;
    ::swos::rtos::fake::panic_hook =
        [&](const char *, const char *, int, const char *) { panicked = true; };
    fn();
    ::swos::rtos::fake::panic_hook = nullptr;
    ++g_checks;
    if (!panicked || ::swos::rtos::fake::panic_count.load() != before + 1) {
        ++g_failures;
        std::printf("  FAIL (expected a recorded panic)\n");
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Chrono
static void test_chrono()
{
    std::printf("[chrono]\n");
    CHECK(swos::rtos::to_ticks(100) == 100);              // 1 kHz tick
    CHECK(swos::rtos::to_ticks(swos::rtos::kForever) == portMAX_DELAY);
    CHECK(swos::rtos::to_ticks(swos::rtos::kNoTimeout) == 0);
    using namespace std::chrono;
    CHECK(swos::rtos::to_ticks(milliseconds{150}) == 150);
    CHECK(swos::rtos::to_ticks(microseconds{1}) == 1);      // rounds up
    // now_ms grows monotonically.
    const auto a = swos::rtos::now_ms();
    swos::rtos::sleep_ms(5);
    const auto b = swos::rtos::now_ms();
    CHECK(b > a);
}

// ---------------------------------------------------------------------------
// Task
static void test_task()
{
    std::printf("[task]\n");
    using swos::rtos::Task;

    // spawn + join: the body runs, join returns after it.
    {
        std::atomic<int> ran{0};
        Task t = Task::spawn("worker", 2048, Task::Prio::Normal,
                             [&] { ran = 42; });
        CHECK(t.name() == std::string("worker"));
        t.join();
        CHECK(ran == 42);
        CHECK(fake_kernel::tasks_deleted() == fake_kernel::tasks_created());
    }

    // Destructor joins automatically (jthread semantics).
    {
        std::atomic<bool> done{false};
        {
            Task t = Task::spawn("auto", 2048, Task::Prio::Low,
                                 [&] { swos::rtos::sleep_ms(30); done = true; });
            // no join: destruction must block until the body finished
        }
        CHECK(done);
        CHECK(fake_kernel::tasks_deleted() == fake_kernel::tasks_created());
    }

    // Move transfers ownership; the moved-from handle is empty.
    {
        std::atomic<int> x{0};
        Task a = Task::spawn("mover", 2048, Task::Prio::Normal, [&] { x = 7; });
        Task b = std::move(a);
        CHECK(!a);
        CHECK(!!b);
        b.join();
        CHECK(x == 7);
    }

    // request_stop() is safe to call; join still completes.
    {
        Task t = Task::spawn("stopme", 2048, Task::Prio::Normal,
                             [&] { swos::rtos::sleep_ms(20); });
        t.request_stop();
        t.join();
    }

    // current() inside a body gives a borrowed, non-owning handle.
    {
        std::atomic<bool> borrowed_ok{false};
        Task t = Task::spawn("self", 2048, Task::Prio::Normal, [&] {
            Task self = Task::current();
            borrowed_ok = self.name() == std::string("self");
        });
        t.join();
        CHECK(borrowed_ok);
    }

    CHECK(fake_kernel::tasks_deleted() == fake_kernel::tasks_created());
}

// ---------------------------------------------------------------------------
// Mutex
static void test_mutex()
{
    std::printf("[mutex]\n");
    using swos::rtos::Mutex;

    Mutex m;
    CHECK(m.lock());
    CHECK(!m.lock(swos::rtos::kNoTimeout));  // not recursive: instant fail
    m.unlock();

    {
        auto g = m.lock_guard();
        CHECK(!!g);
        // unlocking/locking from the same thread inside the scope is fine;
        // guard releases at scope exit
    }
    CHECK(m.lock(swos::rtos::kNoTimeout)); // free again
    m.unlock();

    // try_lock_for timeout actually expires.
    {
        m.lock(); // held forever by "us"
        auto g = m.try_lock_for(50);
        CHECK(!g); // timed out, guard disengaged
        m.unlock();
    }
    // Mutual exclusion under concurrency: two threads increment a counter.
    {
        Mutex guard;
        long counter = 0;
        auto body = [&] {
            for (int i = 0; i < 5000; ++i) {
                auto g = guard.lock_guard();
                ++counter;
            }
        };
        swos::rtos::Task a = swos::rtos::Task::spawn("incA", 2048, swos::rtos::Task::Prio::Normal, body);
        swos::rtos::Task b = swos::rtos::Task::spawn("incB", 2048, swos::rtos::Task::Prio::Normal, body);
        a.join();
        b.join();
        CHECK(counter == 10000);
    }

    // Recursive mutex: same-thread re-entry allowed.
    {
        swos::rtos::RecursiveMutex rm;
        CHECK(rm.lock());
        CHECK(rm.lock()); // recursion
        rm.unlock();
        rm.unlock();
    }
}

// ---------------------------------------------------------------------------
// Semaphore
static void test_semaphore()
{
    std::printf("[semaphore]\n");
    using swos::rtos::Semaphore;

    {
        Semaphore s = Semaphore::counting(3, 0);
        CHECK(s.count() == 0);
        CHECK(!s.take(swos::rtos::kNoTimeout));
        s.give(); s.give();
        CHECK(s.count() == 2);
        CHECK(s.take(swos::rtos::kNoTimeout));
        CHECK(s.count() == 1);
    }
    {
        Semaphore s = Semaphore::binary();
        CHECK(!s.take(swos::rtos::kNoTimeout));
        s.give();
        CHECK(s.take(swos::rtos::kNoTimeout));
        CHECK(!s.take(swos::rtos::kNoTimeout));
    }
    {
        Semaphore s = Semaphore::binary();
        BaseType_t woken = pdFALSE;
        s.give_from_isr(woken);
        CHECK(s.take(swos::rtos::kNoTimeout));
    }
    // Producer-consumer handshake between two tasks.
    {
        Semaphore done = Semaphore::binary();
        std::atomic<int> produced{0};
        swos::rtos::Task worker = swos::rtos::Task::spawn(
            "producer", 2048, swos::rtos::Task::Prio::Normal, [&] {
                produced = 99;
                done.give();
            });
        CHECK(done.take(1000));
        worker.join();
        CHECK(produced == 99);
    }
}

// ---------------------------------------------------------------------------
// Queue
static void test_queue()
{
    std::printf("[queue]\n");
    using swos::rtos::Queue;

    struct Sample { int v; bool valid; };

    {
        Queue<Sample> q(4);
        CHECK(q.capacity() == 4);
        CHECK(q.empty());
        CHECK(!q.pop(swos::rtos::kNoTimeout).has_value()); // empty: no block
        q.push(Sample{1, true});
        q.push(Sample{2, false});
        CHECK(q.size() == 2);
        auto s = q.pop();
        CHECK(s && s->v == 1 && s->valid);
        auto p = q.peek();
        CHECK(p && p->v == 2);
        CHECK(q.size() == 1); // peek does not consume
    }

    // Full queue: push with timeout fails; push_front jumps the line.
    {
        Queue<int> q(2);
        CHECK(q.push(1));
        CHECK(q.push(2));
        CHECK(!q.push(3, swos::rtos::kNoTimeout)); // full
        q.pop();
        CHECK(q.push_front(0)); // priority insertion
        CHECK(q.pop() == 0);
    }

    // ISR-style push.
    {
        Queue<int> q(2);
        BaseType_t woken = pdFALSE;
        CHECK(q.push_isr(5, woken));
        CHECK(q.pop() == 5);
    }

    // Blocking pop across tasks: consumer waits, producer delivers late.
    {
        Queue<int> q(1);
        std::atomic<int> got{-1};
        swos::rtos::Task consumer = swos::rtos::Task::spawn(
            "consumer", 2048, swos::rtos::Task::Prio::Normal, [&] {
                if (auto v = q.pop(2000)) {
                    got = *v;
                }
            });
        swos::rtos::sleep_ms(20);
        q.push(77);
        consumer.join();
        CHECK(got == 77);
    }

    // static_assert machinery: non-trivially-copyable types are rejected.
    // (Compile-time only; the CHECK below just documents the intent.)
    CHECK(true);
}

// ---------------------------------------------------------------------------
// EventGroup
static void test_event_group()
{
    std::printf("[event_group]\n");
    using swos::rtos::EventGroup;

    constexpr EventBits_t kA = 1u << 0;
    constexpr EventBits_t kB = 1u << 1;

    {
        EventGroup g;
        CHECK(g.bits() == 0);
        g.set(kA);
        CHECK(g.bits() & kA);
        CHECK((g.wait(kA, EventGroup::Wait::All, false, swos::rtos::kNoTimeout) & kA));
        g.clear(kA);
        CHECK(g.bits() == 0);
    }
    {
        // Wait::Any fires when either bit arrives.
        EventGroup g;
        swos::rtos::Task setter = swos::rtos::Task::spawn(
            "setter", 2048, swos::rtos::Task::Prio::Normal, [&] {
                swos::rtos::sleep_ms(20);
                g.set(kB);
            });
        const auto out = g.wait(kA | kB, EventGroup::Wait::Any, true, 2000);
        CHECK(out & kB);
        setter.join();
        CHECK(g.bits() == 0); // clear_on_exit removed the satisfied bit
    }
    {
        // Wait::All blocks until both bits are present.
        EventGroup g;
        swos::rtos::Task setter = swos::rtos::Task::spawn(
            "setter2", 2048, swos::rtos::Task::Prio::Normal, [&] {
                swos::rtos::sleep_ms(10);
                g.set(kA);
                swos::rtos::sleep_ms(10);
                g.set(kB);
            });
        const auto out = g.wait(kA | kB, EventGroup::Wait::All, false, 2000);
        CHECK((out & (kA | kB)) == (kA | kB));
        setter.join();
    }
}

// ---------------------------------------------------------------------------
// Timer
static void test_timer()
{
    std::printf("[timer]\n");
    using swos::rtos::Timer;

    {
        std::atomic<int> fired{0};
        {
            Timer t = Timer::create("tick", 20, Timer::Mode::Periodic,
                                    [&fired] { fired++; });
            CHECK(t.start());
            CHECK(t.is_active());
            swos::rtos::sleep_ms(110);
            CHECK(fired >= 3); // ~5 firings of 20 ms in 110 ms
            CHECK(t.stop());
            CHECK(!t.is_active());
        } // destructor stops and deletes the timer
        const int snapshot = fired.load();
        swos::rtos::sleep_ms(50);
        CHECK(fired.load() == snapshot); // no further firings after stop
    }

    {
        // One-shot fires exactly once and deactivates itself.
        std::atomic<int> once{0};
        {
            Timer t = Timer::create("once", 10, Timer::Mode::Once,
                                    [&once] { once++; });
            t.start();
            swos::rtos::sleep_ms(60);
            CHECK(!t.is_active());
            CHECK(once == 1);
        }
    }

    {
        // Period change while running.
        std::atomic<int> n{0};
        {
            Timer t = Timer::create("chg", 50, Timer::Mode::Periodic,
                                    [&n] { n++; });
            t.start();
            swos::rtos::sleep_ms(60);
            t.change_period(20);
            swos::rtos::sleep_ms(100);
            t.stop();
            CHECK(n >= 2);
        }
    }
}

// ---------------------------------------------------------------------------
// Critical sections
static void test_critical()
{
    std::printf("[critical]\n");
    {
        swos::rtos::CriticalGuard g; // RAII: lock held for the scope
        // Re-entry is allowed: the underlying portMUX is recursive.
        {
            swos::rtos::CriticalGuard g2;
        }
        CHECK(true); // reached exit without deadlock
    }

    // Concurrent critical sections serialize a counter (no torn updates).
    {
        long counter = 0;
        auto body = [&] {
            for (int i = 0; i < 2000; ++i) {
                swos::rtos::CriticalGuard g;
                ++counter;
            }
        };
        swos::rtos::Task a = swos::rtos::Task::spawn("critA", 2048, swos::rtos::Task::Prio::Normal, body);
        swos::rtos::Task b = swos::rtos::Task::spawn("critB", 2048, swos::rtos::Task::Prio::Normal, body);
        a.join();
        b.join();
        CHECK(counter == 4000);
    }
}

// ---------------------------------------------------------------------------
// Panic policy
static void test_panic_policy()
{
    std::printf("[panic]\n");
    // SWOS_CHECK turns a failed kernel call into a recorded panic.
    expect_panic([] { SWOS_CHECK(pdFAIL); });
    expect_panic([] { SWOS_CHECK(nullptr); });
    expect_panic([] { SWOS_ASSERT(1 == 2); });
    CHECK(swos::rtos::fake::panic_count.load() == 3);

    // A depth-0 counting semaphore cannot be given beyond max.
    swos::rtos::Semaphore s = swos::rtos::Semaphore::counting(1, 0);
    s.give();
    expect_panic([&] { s.give(); }); // overflow give -> SWOS_CHECK panic
    CHECK(swos::rtos::fake::panic_count.load() == 4);
}

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS RTOS wrapper — host tests (fake kernel)\n\n");

    test_chrono();
    test_task();
    test_mutex();
    test_semaphore();
    test_queue();
    test_event_group();
    test_timer();
    test_critical();
    test_panic_policy();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);

    // Kernel object leak audit: every created object must have been deleted
    // (only the join-then-delete protocol of the wrapper guarantees this).
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());
    CHECK(fake_kernel::queues_created() == fake_kernel::queues_deleted());
    CHECK(fake_kernel::semaphores_created() == fake_kernel::semaphores_deleted());
    CHECK(fake_kernel::event_groups_created() == fake_kernel::event_groups_deleted());
    CHECK(fake_kernel::timers_created() == fake_kernel::timers_deleted());

    std::printf("\n%s\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED");
    return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
