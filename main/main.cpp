// SPDX-License-Identifier: MIT
/*
 * main.cpp — SWOS stage-2 demo: the AUTOSAR-like module layer.
 *
 * Five modules are composed and driven by the OS lifecycle:
 *
 *   com      Dispatcher + the `temp` signal (COM: sensor -> UI)
 *   wdg      checkpoint supervision (miss -> recorded reboot)
 *   sensor   publishes temperature samples, proves liveness to WDG
 *   ui       subscribes to samples, blinks the LED, reads the BOOT button
 *   sysmon   periodic health: uptime, stack watermark, heap telemetry
 *
 * Wiring (registration order = init/start order, stop is reversed):
 *   bringup  -> com, wdg, sensor, ui, sysmon
 *   shutdown -> sysmon, ui, sensor, wdg, com      (dependents first;
 *             notably COM stops LAST: its drain pass happens while the
 *             signal is still alive)
 *
 * Flash & watch:
 *   idf.py set-target esp32 && idf.py build
 *   idf.py -p /dev/ttyUSB0 flash monitor
 */

#include "swos/rtos/rtos.hpp"
#include "swos/os/os.hpp"
#include "swos/com/com.hpp"
#include "swos/mem/mem.hpp"
#include "swos/io/io.hpp"
#include "swos/wdg/wdg.hpp"

#include "esp_log.h"

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

constexpr const char *kTag = "swos";

// Flat COM message (the Queue/Signal trivially-copyable rule).
struct SensorMsg {
    std::uint32_t seq;
    float        temp_c;
};

// -----------------------------------------------------------------------
// COM: dispatcher + temperature signal.
class ComModule final : public swos::os::Module {
public:
    // Published by the sensor module, subscribed by the UI module.
    // Declared BEFORE the dispatcher on purpose: destruction order is
    // reverse of declaration, so the dispatcher dies FIRST and drains
    // queued events while `temp` is still alive.
    swos::com::Signal<SensorMsg> temp{dispatcher_};

    const char *name() const override { return "com"; }

    void start() override { SWOS_CHECK(dispatcher_.start()); }
    void stop()  override { dispatcher_.stop(); }

private:
    swos::com::Dispatcher dispatcher_{16, "com_task"};
};

// -----------------------------------------------------------------------
// WDG: supervision. A miss ends in a recorded reboot request.
class WdgModule final : public swos::os::Module {
public:
    swos::wdg::Wdg wdg{miss_hook, this};

    const char *name() const override { return "wdg"; }

    void start() override { wdg.start(); } // scans every 50 ms
    void stop()  override { wdg.stop(); }

private:
    static void miss_hook(const char *checkpoint, void *ctx)
    {
        (void)ctx; // diagnostic stashing lands with the BSP stage
        ESP_LOGE(kTag, "watchdog: checkpoint '%s' starved — rebooting",
                 checkpoint);
        swos::os::request_reboot(swos::os::RebootReason::Watchdog);
    }
};

// -----------------------------------------------------------------------
// Sensor: publishes samples and proves liveness.
class SensorModule final : public swos::os::Module {
public:
    SensorModule(ComModule &com, WdgModule &wdg) : com_(com), wdg_(wdg) {}

    const char *name() const override { return "sensor"; }

    void init() override
    {
        // A checkpoint per supervised task; hits must arrive every second.
        ckpt_ = wdg_.wdg.register_checkpoint("sensor", /*period_ms=*/1000);
        SWOS_CHECK(ckpt_ != nullptr);
    }

    void start() override
    {
        running_.store(true, std::memory_order_relaxed);
        task_ = std::make_unique<swos::rtos::Task>(swos::rtos::Task::spawn(
            "sensor", swos::rtos::Task::kDefaultStack,
            swos::rtos::Task::Prio::Normal, [this] { run(); }));
        swos::os::System::instance().register_task("sensor", task_.get());
    }

    void stop() override
    {
        running_.store(false, std::memory_order_relaxed);
        if (task_) {
            task_->join();
            task_.reset();
        }
        swos::os::System::instance().unregister_task("sensor");
    }

private:
    void run()
    {
        ESP_LOGI(kTag, "sensor task up");
        std::uint32_t seq = 0;
        while (running_.load(std::memory_order_relaxed)) {
            const SensorMsg msg{seq++, 36.5f + 0.1f * static_cast<float>(seq % 7)};
            if (!com_.temp.publish(msg)) {
                ESP_LOGW(kTag, "sensor: COM busy, sample #%lu dropped",
                         static_cast<unsigned long>(msg.seq));
            }
            ckpt_->hit(); // liveness heartbeat for the watchdog
            swos::rtos::sleep_ms(250);
        }
        ESP_LOGI(kTag, "sensor task down");
    }

    ComModule                   &com_;
    WdgModule                   &wdg_;
    swos::wdg::Checkpoint       *ckpt_ = nullptr;
    std::unique_ptr<swos::rtos::Task> task_;
    std::atomic<bool>            running_{false};
};

// -----------------------------------------------------------------------
// UI: subscribes to the signal, blinks the LED, reads the BOOT button.
class UiModule final : public swos::os::Module {
public:
    explicit UiModule(ComModule &com)
        : com_(com),
          led_(2, swos::io::Dir::Output), // on-board LED of most devkits
          boot_pin_(0, swos::io::Dir::Input, swos::io::Pull::Up),
          boot_btn_("btn_boot", boot_pin_, /*active_low=*/true,
                    /*long_press_ms=*/800,
                    [this] { on_click(); },
                    [this] { ESP_LOGI(kTag, "button: long press"); })
    {
    }

    const char *name() const override { return "ui"; }

    void init() override
    {
        // Subscribe during init (nothing runs yet): the dispatch pass
        // will call on_sample() once COM is started.
        slot_ = com_.temp.subscribe([this](SensorMsg m) { on_sample(m); });
        SWOS_CHECK(slot_ >= 0);
    }

    void start() override
    {
        SWOS_CHECK(blink_.start());
        boot_btn_.start(); // 10 ms poll timer
    }

    void stop() override
    {
        blink_.stop();
        boot_btn_.stop();
        com_.temp.unsubscribe(slot_); // no dispatch will touch us again
    }

private:
    void on_sample(SensorMsg m) // dispatcher (com_task) context
    {
        ESP_LOGI(kTag, "sample #%lu: %.2f C",
                 static_cast<unsigned long>(m.seq),
                 static_cast<double>(m.temp_c));
        samples_.fetch_add(1, std::memory_order_relaxed);
    }

    void on_click() // button poll-timer context
    {
        ESP_LOGI(kTag, "button: click (samples seen so far: %lu)",
                 static_cast<unsigned long>(samples_.load()));
    }

    ComModule      &com_;
    swos::io::Gpio  led_;
    swos::io::Gpio  boot_pin_;
    swos::io::Button boot_btn_;
    // Created dormant at construction; started in start().
    swos::rtos::Timer blink_ = swos::rtos::Timer::create(
        "blink", 500, swos::rtos::Timer::Mode::Periodic,
        [this] { led_.toggle(); });
    int                        slot_ = -1;
    std::atomic<std::uint32_t> samples_{0};
};

// -----------------------------------------------------------------------
// SysMon: periodic health telemetry, composed in a MEM pool slot.
class SysMonModule final : public swos::os::Module {
public:
    const char *name() const override { return "sysmon"; }

    void start() override { SWOS_CHECK(timer_.start()); }
    void stop()  override { SWOS_CHECK(timer_.stop()); }

private:
    struct HealthReport {
        std::uint32_t uptime_ms;
        std::uint32_t min_stack_bytes;
        std::uint32_t heap_free_bytes;
        HealthReport(std::uint32_t up, std::uint32_t st, std::uint32_t hp)
            : uptime_ms(up), min_stack_bytes(st), heap_free_bytes(hp)
        {
        }
    };

    void report() // timer-service context: keep it quick
    {
        auto &sys = swos::os::System::instance();
        // The report is composed in a pool slot and returned at scope
        // exit — deterministic memory, zero heap churn.
        auto rep = pool_.make(sys.uptime(), sys.min_stack_bytes(),
                              swos::mem::heap_info().free_bytes);
        if (!rep) {
            ESP_LOGW(kTag, "sysmon: report pool exhausted");
            return;
        }
        ESP_LOGI(kTag, "sysmon: up=%lu ms, min stack=%lu B, heap free=%lu B",
                 static_cast<unsigned long>(rep->uptime_ms),
                 static_cast<unsigned long>(rep->min_stack_bytes),
                 static_cast<unsigned long>(rep->heap_free_bytes));
    }

    swos::mem::Pool<HealthReport, 2> pool_;
    swos::rtos::Timer timer_ = swos::rtos::Timer::create(
        "sysmon", 2000, swos::rtos::Timer::Mode::Periodic,
        [this] { report(); });
};

} // namespace

// ---------------------------------------------------------------------------
extern "C" void app_main()
{
    ESP_LOGI(kTag, "SWOS stage 2: AUTOSAR-like module layer demo");

    // Module composition — done once, statically, at bring-up.
    ComModule    com;
    WdgModule    wdg;
    SensorModule sensor{com, wdg};
    UiModule     ui{com};
    SysMonModule sysmon;

    auto &sys = swos::os::System::instance();
    sys.register_module(com);
    sys.register_module(wdg);
    sys.register_module(sensor);
    sys.register_module(ui);
    sys.register_module(sysmon);

    sys.bringup(); // init all, then start all, in registration order
    ESP_LOGI(kTag, "system running: %lu modules",
             static_cast<unsigned long>(sys.module_count()));

    // Let the system breathe: samples flow sensor -> signal -> UI, the
    // LED blinks, sysmon prints health, the watchdog sees heartbeats.
    swos::rtos::sleep_ms(6000);

    ESP_LOGI(kTag, "shutting down");
    sys.shutdown(); // stop all, reverse order: sysmon, ui, sensor, wdg, com

    ESP_LOGI(kTag, "clean shutdown complete: uptime=%lu ms, last reboot=%s",
             static_cast<unsigned long>(sys.uptime()),
             swos::os::reason_name(swos::os::last_reboot_reason()));

    // Every module joined its own tasks; nothing references this stack
    // frame anymore. app_main may simply return (IDF reaps the main
    // task). Daemon-style apps that release() long-lived tasks would
    // Task::park() instead — see the stage-1 demo in git history.
}
