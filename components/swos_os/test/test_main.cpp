// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS OS module
 * (module registry, lifecycle ordering, task stats, reboot policy).
 *
 * Links against the swos_rtos fake kernel (real OS threads).
 */

#include "swos/os/os.hpp"
#include "test_harness.hpp"

#include <string>
#include <vector>

namespace {

using swos::os::Module;
using swos::os::System;

// Module that records lifecycle calls into a trace vector.
struct TraceModule final : Module {
    TraceModule() = default;
    TraceModule(const char *n, std::vector<std::string> *l = nullptr)
        : namestr(n), log(l)
    {
    }

    const char *namestr = "";
    std::vector<std::string> *log = nullptr;

    const char *name() const override { return namestr; }
    void init() override { note("init"); }
    void start() override { note("start"); }
    void stop() override { note("stop"); }

    void note(const char *phase) const
    {
        if (log) {
            log->push_back(std::string(phase) + ":" + namestr);
        }
    }
};

// -----------------------------------------------------------------------
void test_lifecycle_order()
{
    std::printf("[os: lifecycle]\n");
    std::vector<std::string> log;
    TraceModule a{"a", &log}, b{"b", &log}, c{"c", &log};

    System sys;
    sys.register_module(a);
    sys.register_module(b);
    sys.register_module(c);
    CHECK(sys.module_count() == 3);
    CHECK(sys.state() == System::State::Constructed);
    CHECK(std::string(sys.state_name()) == "constructed");

    sys.bringup();
    CHECK(sys.state() == System::State::Running);
    CHECK(std::string(sys.state_name()) == "running");

    // init in registration order, then start in registration order
    const std::vector<std::string> expect_up{
        "init:a", "init:b", "init:c", "start:a", "start:b", "start:c"};
    CHECK(log == expect_up);

    sys.shutdown();
    CHECK(sys.state() == System::State::Stopped);
    CHECK(std::string(sys.state_name()) == "stopped");

    // stop in REVERSE order
    const std::vector<std::string> expect_stop{"stop:c", "stop:b", "stop:a"};
    CHECK(log.size() == 9);
    const std::vector<std::string> tail(log.end() - 3, log.end());
    CHECK(tail == expect_stop);
}

void test_find_and_uptime()
{
    std::printf("[os: find/uptime]\n");
    TraceModule alpha{"alpha", nullptr}, beta{"beta", nullptr};

    System sys;
    sys.register_module(alpha);
    sys.register_module(beta);
    CHECK(sys.find("alpha") == &alpha);
    CHECK(sys.find("beta") == &beta);
    CHECK(sys.find("nope") == nullptr);
    CHECK(sys.uptime() == 0); // not brought up yet

    sys.bringup();
    CHECK(sys.uptime() < 100); // just started
    swos::rtos::sleep_ms(80);  // generous: the fake ticker may lag real time
    CHECK(sys.uptime() >= 40);
    CHECK(sys.module_count() == 2);

    sys.shutdown();
}

void test_task_registry()
{
    std::printf("[os: task registry]\n");
    System sys;

    auto t1 = swos::rtos::Task::spawn("worker_a", 2048, swos::rtos::Task::Prio::Low,
                                      [] { swos::rtos::sleep_ms(150); });
    auto t2 = swos::rtos::Task::spawn("worker_b", 2048, swos::rtos::Task::Prio::Low,
                                      [] { swos::rtos::sleep_ms(150); });
    sys.register_task("worker_a", &t1);
    sys.register_task("worker_b", &t2);

    struct Ctx {
        int         visits = 0;
        std::string names;
    } ctx;
    sys.for_each_task(
        [](const char *name, std::uint32_t hwm, void *p) {
            auto *c = static_cast<Ctx *>(p);
            ++c->visits;
            c->names += name;
            c->names += ";";
            CHECK(hwm > 0); // fake kernel reports 512
        },
        &ctx);
    CHECK(ctx.visits == 2);
    CHECK(ctx.names == "worker_a;worker_b;");
    CHECK(sys.min_stack_bytes() > 0);
    CHECK(sys.min_stack_bytes() <= 4096);

    // A joined task leaves an empty handle: skipped by iteration.
    t1.join();
    sys.for_each_task(
        [](const char *, std::uint32_t, void *p) { ++static_cast<Ctx *>(p)->visits; },
        &ctx);
    CHECK(ctx.visits == 3); // only worker_b counted

    sys.unregister_task("worker_b");
    t2.join();
    sys.for_each_task(
        [](const char *, std::uint32_t, void *p) { ++static_cast<Ctx *>(p)->visits; },
        &ctx);
    CHECK(ctx.visits == 3);  // nothing left
    CHECK(sys.min_stack_bytes() == System::kNoTasks);
}

void test_policy_panics()
{
    std::printf("[os: policy panics]\n");
    TraceModule a{"a", nullptr};

    // register after bringup -> configuration error
    System sys;
    sys.register_module(a);
    sys.bringup();
    harness::expect_panic([&] { sys.register_module(a); });

    // duplicate module name
    TraceModule x{"same", nullptr}, y{"same", nullptr};
    System names;
    names.register_module(x);
    harness::expect_panic([&] { names.register_module(y); });

    // bringup twice
    TraceModule z{"z", nullptr};
    System twice;
    twice.register_module(z);
    twice.bringup();
    harness::expect_panic([&] { twice.bringup(); });

    // shutdown without bringup
    System fresh;
    harness::expect_panic([&] { fresh.shutdown(); });

    // registry overflow: kMaxModules registrations are fine, +1 panics
    static const char *kOverflowNames[System::kMaxModules + 1] = {
        "m0", "m1", "m2", "m3", "m4", "m5", "m6", "m7",
        "m8", "m9", "m10", "m11", "one_too_many"};
    TraceModule storage[System::kMaxModules];
    System big;
    for (std::size_t i = 0; i < System::kMaxModules; ++i) {
        storage[i] = TraceModule{kOverflowNames[i], nullptr};
        big.register_module(storage[i]);
    }
    TraceModule one_too_many{kOverflowNames[System::kMaxModules], nullptr};
    harness::expect_panic([&] { big.register_module(one_too_many); });
}

void test_reboot()
{
    std::printf("[os: reboot]\n");
    CHECK(swos::os::fake::reboot_count.load() == 0);
    CHECK(swos::os::last_reboot_reason() == swos::os::RebootReason::Unknown);
    CHECK(std::string(swos::os::reason_name(swos::os::RebootReason::Unknown)) ==
          "unknown");

    swos::os::request_reboot(swos::os::RebootReason::User);
    CHECK(swos::os::fake::reboot_count.load() == 1);
    CHECK(swos::os::last_reboot_reason() == swos::os::RebootReason::User);

    swos::os::request_reboot(swos::os::RebootReason::Watchdog);
    CHECK(swos::os::fake::reboot_count.load() == 2);
    CHECK(swos::os::last_reboot_reason() == swos::os::RebootReason::Watchdog);
    CHECK(std::string(swos::os::reason_name(swos::os::RebootReason::Watchdog)) ==
          "watchdog");
    CHECK(std::string(swos::os::reason_name(swos::os::RebootReason::PowerOn)) ==
          "power-on");
}

} // namespace

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS OS module — host tests (fake kernel)\n\n");

    test_lifecycle_order();
    test_find_and_uptime();
    test_task_registry();
    test_policy_panics();
    test_reboot();

    // Kernel object audit: every spawned task must have been reaped.
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());

    return harness::summary("SWOS OS");
}
