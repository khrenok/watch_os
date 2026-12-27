// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS IO module
 * (Gpio fake bank, Button debounce state machine).
 *
 * Links against the swos_rtos fake kernel (real OS threads).
 */

#include "swos/io/io.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <string>
#include <vector>

namespace {

// -----------------------------------------------------------------------
void test_gpio()
{
    std::printf("[io: gpio]\n");
    swos::io::fake::reset();

    swos::io::Gpio led{2, swos::io::Dir::Output};
    CHECK(led.pin() == 2);
    CHECK(led.dir() == swos::io::Dir::Output);
    CHECK(!led.read());

    led.write(true);
    CHECK(led.read());
    CHECK(swos::io::fake::level[2]); // the bank mirrors the pad
    led.toggle();
    CHECK(!led.read());
    led.toggle();
    CHECK(led.read());
    led.write(false);
    CHECK(!led.read());

    swos::io::Gpio btn{0, swos::io::Dir::Input, swos::io::Pull::Up};
    CHECK(btn.pull() == swos::io::Pull::Up);
    CHECK(swos::io::fake::pull_up[0]);
    CHECK(swos::io::fake::is_output[0] == false);

    swos::io::fake::level[0] = true; // "press"
    CHECK(btn.read());
    swos::io::fake::level[0] = false;
    CHECK(!btn.read());

    // Writing an input is a config error: panic policy.
    harness::expect_panic([&] { btn.write(true); });

    // After the recorded panic the bank is untouched.
    CHECK(swos::io::fake::level[0] == false);
}

void test_button_debounce_manual()
{
    std::printf("[io: button debounce (manual polls)]\n");
    swos::io::fake::reset();
    swos::io::Gpio pin{5, swos::io::Dir::Input};

    std::vector<std::string> events;
    swos::io::Button btn{"btn", pin, /*active_low=*/false, /*long_ms=*/60,
                         [&] { events.push_back("click"); },
                         [&] { events.push_back("long"); }};

    // Idle polls: nothing.
    btn.poll();
    btn.poll();
    btn.poll();
    CHECK(events.empty());
    CHECK(!btn.is_pressed());

    // Single-sample bounce: rejected.
    swos::io::fake::level[5] = true;
    btn.poll();
    swos::io::fake::level[5] = false;
    btn.poll();
    CHECK(!btn.is_pressed());
    CHECK(events.empty());

    // Stable press: 2 consecutive clean samples flip the state.
    swos::io::fake::level[5] = true;
    btn.poll();
    btn.poll();
    CHECK(btn.is_pressed());
    CHECK(events.empty()); // press alone emits nothing

    // Hold past the long-press threshold (60 ms).
    swos::rtos::sleep_ms(70);
    btn.poll();
    CHECK(events.size() == 1);
    CHECK(events[0] == "long");

    // Release after a long press: no click.
    swos::io::fake::level[5] = false;
    btn.poll();
    btn.poll();
    CHECK(!btn.is_pressed());
    CHECK(events.size() == 1);

    // Short press-release: click.
    swos::io::fake::level[5] = true;
    btn.poll();
    btn.poll();
    CHECK(btn.is_pressed());
    swos::rtos::sleep_ms(5); // far below the threshold
    swos::io::fake::level[5] = false;
    btn.poll();
    btn.poll();
    CHECK(!btn.is_pressed());
    CHECK(events.size() == 2);
    CHECK(events[1] == "click");

    // Long-press fires exactly once per hold.
    swos::io::fake::level[5] = true;
    btn.poll();
    btn.poll();
    swos::rtos::sleep_ms(150);
    btn.poll();
    btn.poll();
    CHECK(events.size() == 3);
    CHECK(events[2] == "long");
    swos::rtos::sleep_ms(50);
    btn.poll();
    CHECK(events.size() == 3); // still held: no repeat
    swos::io::fake::level[5] = false;
    btn.poll();
    btn.poll();
    CHECK(events.size() == 3); // and no click after the long
}

void test_button_active_low()
{
    std::printf("[io: button active-low wiring]\n");
    swos::io::fake::reset();
    swos::io::Gpio pin{4, swos::io::Dir::Input, swos::io::Pull::Up};

    std::atomic<int> clicks{0};
    swos::io::Button btn{"btn_al", pin, /*active_low=*/true, 300,
                         [&] { clicks.fetch_add(1); }, [] {}};

    // Real-world BOOT-button wiring: idle HIGH, pressed LOW.
    swos::io::fake::level[4] = true; // idle
    btn.poll();
    btn.poll();
    CHECK(!btn.is_pressed());

    swos::io::fake::level[4] = false; // pressed
    btn.poll();
    btn.poll();
    CHECK(btn.is_pressed());

    swos::io::fake::level[4] = true; // released
    btn.poll();
    btn.poll();
    CHECK(clicks.load() == 1);
}

void test_button_with_timer()
{
    std::printf("[io: button end-to-end with poll timer]\n");
    swos::io::fake::reset();
    swos::io::Gpio pin{7, swos::io::Dir::Input};

    std::atomic<int> clicks{0}, longs{0};
    {
        swos::io::Button btn{"btn_t", pin, /*active_low=*/false, /*long_ms=*/400,
                             [&] { clicks.fetch_add(1); },
                             [&] { longs.fetch_add(1); }};
        btn.start();

        // Press: stable after debounce (30 ms) + margin.
        swos::io::fake::level[7] = true;
        swos::rtos::sleep_ms(80);
        CHECK(btn.is_pressed());
        CHECK(clicks.load() == 0);
        CHECK(longs.load() == 0);

        // Release well before the long threshold: click.
        swos::io::fake::level[7] = false;
        swos::rtos::sleep_ms(80);
        CHECK(!btn.is_pressed());
        CHECK(clicks.load() == 1);
        CHECK(longs.load() == 0);

        // Press and hold past 400 ms: long press, no click after.
        swos::io::fake::level[7] = true;
        swos::rtos::sleep_ms(600);
        CHECK(longs.load() == 1);
        swos::io::fake::level[7] = false;
        swos::rtos::sleep_ms(80);
        CHECK(clicks.load() == 1);
        CHECK(longs.load() == 1);

        btn.stop();
        const int frozen = clicks.load();
        swos::io::fake::level[7] = true; // bounce after stop: ignored
        swos::io::fake::level[7] = false;
        swos::rtos::sleep_ms(50);
        CHECK(clicks.load() == frozen);
    }
}

} // namespace

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS IO module — host tests (fake kernel)\n\n");

    test_gpio();
    test_button_debounce_manual();
    test_button_active_low();
    test_button_with_timer();

    // Policy panics: exactly the one expected Gpio input-write case.
    CHECK(::swos::rtos::fake::panic_count.load() == 1);

    // Kernel objects: poll timers all stopped and deleted.
    CHECK(fake_kernel::timers_created() == fake_kernel::timers_deleted());
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());

    return harness::summary("SWOS IO");
}
