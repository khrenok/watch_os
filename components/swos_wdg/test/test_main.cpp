// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS WDG module
 * (checkpoint supervision: happy path, misses, latching, recovery).
 *
 * Links against the swos_rtos fake kernel (real OS threads).
 */

#include "swos/wdg/wdg.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <string>

namespace {

// Shared miss recorder: name + count.
struct Misses {
    std::atomic<int>  count{0};
    std::string       names; // written only from the monitor task

    static void handler(const char *name, void *ctx)
    {
        auto *m = static_cast<Misses *>(ctx);
        m->count.fetch_add(1);
        m->names += name;
        m->names += ";";
    }
};

// -----------------------------------------------------------------------
void test_supervised_happy_path()
{
    std::printf("[wdg: supervised]\n");
    Misses misses;
    swos::wdg::Wdg w{Misses::handler, &misses};

    auto *ck1 = w.register_checkpoint("sensor", 40);
    auto *ck2 = w.register_checkpoint("ui", 60);
    CHECK(ck1 != nullptr && ck2 != nullptr);
    CHECK(w.checkpoint_count() == 2);
    CHECK(std::string(ck1->name()) == "sensor");
    CHECK(!ck1->missed());

    CHECK(w.start(20));           // scan every 20 ms
    CHECK(w.is_running());
    CHECK(!w.start());            // idempotent

    // A feeder task hits both checkpoints well inside their windows.
    std::atomic<bool> stop_flag{false};
    auto feeder = swos::rtos::Task::spawn(
        "feeder", 2048, swos::rtos::Task::Prio::Normal, [&] {
            while (!stop_flag.load(std::memory_order_relaxed)) {
                ck1->hit();
                ck2->hit();
                swos::rtos::sleep_ms(10);
            }
        });
    swos::rtos::sleep_ms(300);
    CHECK(misses.count.load() == 0);
    CHECK(w.last_miss_name() == nullptr);

    stop_flag.store(true);
    feeder.join();
    w.stop();
    CHECK(!w.is_running());

    // Restart: slots re-armed, still nothing to report.
    CHECK(w.start(20));
    // Nobody hits now: both checkpoints starve after their grace.
    // (wait_until, not a fixed sleep: the fake ticker may lag real time.)
    CHECK(harness::wait_until([&] { return misses.count.load() == 2; }));
    CHECK(misses.count.load() == 2); // latched: one report per checkpoint
    CHECK(ck1->missed() && ck2->missed());

    // Latched: more scanning does not re-report.
    const int after = misses.count.load();
    swos::rtos::sleep_ms(150);
    CHECK(misses.count.load() == after);

    // Recovery: a hit clears the latch and life continues.
    ck1->hit();
    ck2->hit();
    CHECK(!ck1->missed() && !ck2->missed());
    swos::rtos::sleep_ms(60);
    CHECK(misses.count.load() == after);

    // Stop first: the monitor is joined, so its handler-written state
    // (names, last_miss) is safe to inspect from this thread.
    w.stop();
    CHECK(!w.is_running());
    const std::string reported(misses.names);
    CHECK(reported.find("sensor") != std::string::npos);
    CHECK(reported.find("ui") != std::string::npos);
    CHECK(w.last_miss_name() != nullptr);
}

void test_grace_window()
{
    std::printf("[wdg: grace]\n");
    Misses misses;
    // Explicit grace: 50 ms period + 1000 ms grace -> very forgiving.
    swos::wdg::Wdg w{Misses::handler, &misses, /*grace_ms=*/1000};
    auto *ck = w.register_checkpoint("manual", 50);
    CHECK(ck != nullptr);

    // Manual scans (deterministic, monitor not running).
    w.scan();                              // t≈0: just armed
    CHECK(misses.count.load() == 0);
    swos::rtos::sleep_ms(120);             // > period, way below 50+1000
    w.scan();
    CHECK(misses.count.load() == 0);       // grace window absorbs it
    // Past period+grace now — retry until the (slow, sanitizer-runnable)
    // fake clock has actually crossed the deadline.
    bool reported = false;
    for (int i = 0; i < 400 && !reported; ++i) {
        swos::rtos::sleep_ms(10);
        w.scan();
        reported = misses.count.load() == 1;
    }
    CHECK(reported);
    CHECK(std::string(w.last_miss_name()) == "manual");
}

void test_policy()
{
    std::printf("[wdg: policy]\n");
    Misses misses;
    swos::wdg::Wdg w{Misses::handler, &misses};
    w.register_checkpoint("a", 100);
    w.start();

    // Registration while running is a config error.
    harness::expect_panic([&] { w.register_checkpoint("late", 100); });
    w.stop();

    // Overflow: kMaxCheckpoints registrations, then one too many.
    swos::wdg::Wdg full{Misses::handler, &misses};
    for (std::size_t i = 0; i < swos::wdg::Wdg::kMaxCheckpoints; ++i) {
        CHECK(full.register_checkpoint("c", 100) != nullptr);
    }
    harness::expect_panic([&] { full.register_checkpoint("one", 100); });
    CHECK(full.checkpoint_count() == swos::wdg::Wdg::kMaxCheckpoints);

    // No handler + a real miss -> panic (fatal config).
    swos::wdg::Wdg silent{}; // handler == nullptr
    auto *ck = silent.register_checkpoint("orphan", 1);
    CHECK(ck != nullptr);
    for (int i = 0; i < 500; ++i) { // wait for a REAL deadline crossing
        swos::rtos::sleep_ms(10);
        if (swos::rtos::now_ms() - ck->last_hit_ms() > 10) {
            break;
        }
    }
    harness::expect_panic([&] { silent.scan(); });
}

} // namespace

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS WDG module — host tests (fake kernel)\n\n");

    test_supervised_happy_path();
    test_grace_window();
    test_policy();

    // Policy panics: register-while-running, table overflow, miss without
    // a handler — exactly the three expected cases.
    CHECK(::swos::rtos::fake::panic_count.load() == 3);

    // Spawned tasks (feeder, monitors) all reaped.
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());

    return harness::summary("SWOS WDG");
}
