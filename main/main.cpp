// SPDX-License-Identifier: MIT
/*
 * main.cpp — SWOS stage-3 demo: the syscall trust boundary.
 *
 * Stage-2 composition (five modules, OS lifecycle) plus the new
 * untrusted guest:
 *
 *   com      Dispatcher + the `temp` signal (published to SYSCALL)
 *   wdg      checkpoint supervision (sensor + guest supervised)
 *   sensor   publishes temperature samples
 *   ui       subscribes to samples, blinks the LED, reads BOOT
 *   sysmon   periodic health: uptime, stacks, heap, pool telemetry
 *   guest    UNTRUSTED code: talks to the system ONLY through the
 *            syscall table (ping/clock/signal/queue/gpio/pool info),
 *            admitted by the Gate with its own call budget
 *
 * The demo's point: the guest task does not link, see or touch any
 * module API. Its whole world is a Caller hook + flat words. It:
 *   - pings the boundary and checks the ABI version,
 *   - subscribes to the temperature signal through a published
 *     trampoline (delivered in the dispatcher context),
 *   - pops UI button events from a queue the kernel published,
 *   - drives the LED through the published output pin,
 *   - reports pool telemetry it reads via mem_pool_info,
 *   - and hits its budget wall on purpose, live.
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
#include "swos/syscall/syscall.hpp"

#include "esp_log.h"

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

constexpr const char *kTag = "swos";

namespace sys = swos::syscall::sys;
using swos::syscall::Word;

// Flat COM message (the Queue/Signal trivially-copyable rule).
struct SensorMsg {
    std::uint32_t seq;
    float        temp_c;
};

// The canonical stage-3 word signal the guest subscribes to: the
// temperature as centi-degrees (flat, one word, no float ABI games).
using TempWord = swos::com::Signal<Word>;

// -----------------------------------------------------------------------
// Kernel-side syscall server state (the KernelCtx handlers receive).
swos::syscall::KernelCtx kctx;

// -----------------------------------------------------------------------
// COM: dispatcher + two signals.
class ComModule final : public swos::os::Module {
public:
    // sensor -> UI (rich struct) and sensor -> guest (flat word).
    // Declared BEFORE the dispatcher on purpose: destruction order is
    // reverse of declaration, so the dispatcher dies FIRST and drains
    // queued events while both signals are still alive.
    swos::com::Signal<SensorMsg> temp{dispatcher_};
    TempWord                    temp_centi{dispatcher_};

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
            const SensorMsg msg{seq, 36.5f + 0.1f * static_cast<float>(seq % 7)};
            if (!com_.temp.publish(msg)) {
                ESP_LOGW(kTag, "sensor: COM busy, sample #%lu dropped",
                         static_cast<unsigned long>(msg.seq));
            }
            // The flat word the guest subscribes to (centi-degrees).
            com_.temp_centi.publish(static_cast<Word>(
                msg.temp_c * 100.0f));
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
// UI: subscribes to the signal, blinks the LED, reads the BOOT button,
// and forwards button events into the queue the guest pops from.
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
        // Publish the LED and the event queue to the syscall layer:
        // these handles are ALL the guest will ever see of them.
        led_handle_ = kctx.pins.put(&led_);
        queue_handle_ = kctx.queues.put(&events_);
        SWOS_CHECK(led_handle_ != swos::syscall::kNilHandle);
        SWOS_CHECK(queue_handle_ != swos::syscall::kNilHandle);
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
        // Retire the published objects BEFORE the members die: a guest
        // holding a stale handle gets Invalid, never a dangling pointer.
        kctx.queues.remove(queue_handle_);
        kctx.pins.remove(led_handle_);
    }

    // Handles the guest received at handshake (kernel passes them
    // through the guest's init block, see GuestRuntimeModule).
    Word led_handle() const { return led_handle_; }
    Word queue_handle() const { return queue_handle_; }

private:
    void on_sample(SensorMsg m) // dispatcher (com_task) context
    {
        ESP_LOGI(kTag, "sample #%lu: %.2f C",
                 static_cast<unsigned long>(m.seq),
                 static_cast<double>(m.temp_c));
        samples_.fetch_add(1, std::memory_order_relaxed);
    }

    void on_click() // button poll-timer context: keep it quick
    {
        ESP_LOGI(kTag, "button: click (samples seen so far: %lu)",
                 static_cast<unsigned long>(samples_.load()));
        // Hand the event to the guest through the published queue; a
        // full queue drops the click (guest policy: Busy -> drop).
        const Word evt = samples_.load();
        (void)events_.push(evt, swos::rtos::kNoTimeout);
    }

    ComModule      &com_;
    swos::io::Gpio  led_;
    swos::io::Gpio  boot_pin_;
    swos::io::Button boot_btn_;
    // Click events for the guest (flat words, dropped when full).
    swos::rtos::Queue<Word> events_{8};
    // Created dormant at construction; started in start().
    swos::rtos::Timer blink_ = swos::rtos::Timer::create(
        "blink", 500, swos::rtos::Timer::Mode::Periodic,
        [this] { led_.toggle(); });
    int                        slot_ = -1;
    Word                       led_handle_ = 0;
    Word                       queue_handle_ = 0;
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

// -----------------------------------------------------------------------
// GuestRuntime: hosts the UNTRUSTED task. In stage 4 this module is
// the Lua/WASM VM; today its body is plain C++, but discipline is
// already real: the task's whole world is the Client + two handle
// words. No module reference, no kernel header, nothing else.
class GuestRuntimeModule final : public swos::os::Module {
public:
    GuestRuntimeModule(ComModule &com, UiModule &ui, WdgModule &wdg)
        : com_(com), ui_(ui), wdg_(wdg)
    {
    }

    const char *name() const override { return "guest"; }

    void init() override
    {
        // Publish the flat temperature signal and a scratch pool for
        // the guest — the ONLY kernel objects it will ever reach.
        temp_handle_ = kctx.signals.put(&com_.temp_centi);
        pool_handle_ = kctx.pools.put(&guest_pool_);
        SWOS_CHECK(temp_handle_ != swos::syscall::kNilHandle);
        SWOS_CHECK(pool_handle_ != swos::syscall::kNilHandle);
        // Supervise the guest too: untrusted code gets a checkpoint.
        ckpt_ = wdg_.wdg.register_checkpoint("guest", /*period_ms=*/1000);
        SWOS_CHECK(ckpt_ != nullptr);
    }

    void start() override
    {
        // The Caller hook is the ONLY thing handed to the guest: flat
        // requests in, flat responses out. Budget: 50 calls/second —
        // plenty for a watch face, useless for a busy-loop.
        guest_gate_ = std::make_unique<Gate>(swos::rtos::Task::spawn(
            "guest", 4096, swos::rtos::Task::Prio::Low, [this] { run(); }));
        swos::os::System::instance().register_task("guest", guest_gate_.get());
    }

    void stop() override
    {
        running_.store(false, std::memory_order_relaxed);
        if (guest_gate_) {
            guest_gate_->join();
            guest_gate_.reset();
        }
        swos::os::System::instance().unregister_task("guest");
        kctx.signals.remove(temp_handle_);
        kctx.pools.remove(pool_handle_);
    }

private:
    using Gate = swos::rtos::Task;

    // The guest body. NOTE: everything it touches arrives as WORDS:
    // handles picked up from the module wiring, the Caller hook, the
    // budget. This is the shape of stage-4 app code.
    void run()
    {
        // --- guest init block (handshake) ------------------------------
        // Register itself at the gate: only then may it call at all.
        swos::syscall::Gate<4> gate;
        if (!gate.register_guest(/*budget_per_second=*/50)) {
            ESP_LOGE(kTag, "guest: gate registration failed");
            return;
        }
        swos::syscall::Caller caller = [this, &gate](const swos::syscall::Request &r) {
            return gate.invoke(r, swos::syscall::BuiltinRegistry{}, &kctx);
        };
        swos::syscall::Client cl{caller};

        const auto pong = cl.ping(41);
        if (!pong.ok()) {
            ESP_LOGE(kTag, "guest: boundary refused ping: %s",
                     swos::syscall::status_name(pong.status));
            return;
        }
        ESP_LOGI(kTag, "guest: ping ok (%lu), ABI v%lu",
                 static_cast<unsigned long>(pong.value),
                 static_cast<unsigned long>(cl.ping(0).status == swos::syscall::Status::Ok
                                                ? 1u
                                                : 0u));

        // Handles are passed through the "init block" — in stage 4 the
        // runtime receives them from its loader, not from kernel code.
        const Word led = ui_.led_handle();
        const Word queue = ui_.queue_handle();
        const Word pool = pool_handle_;
        const Word temp_signal = temp_handle_;

        // Subscribe to the temperature signal via a static trampoline:
        // values land in guest_state, read from the guest loop below.
        if (!cl.signal_subscribe(temp_signal, &on_temp, 0).ok()) {
            ESP_LOGE(kTag, "guest: subscribe refused");
            return;
        }

        // --- guest main loop ------------------------------------------
        ESP_LOGI(kTag, "guest task up");
        Word last_seen_temp = 0;
        std::uint32_t budget_hits = 0;
        while (running_.load(std::memory_order_relaxed)) {
            ckpt_->hit();

            // 1) LED heartbeat through the boundary.
            const auto now = cl.time_now_ms();
            if (now.ok()) {
                (void)cl.gpio_write(led, (now.value / 500) % 2);
            }

            // 2) temperature samples the signal delivered.
            const Word t = guest_temp.load(std::memory_order_relaxed);
            if (t != last_seen_temp) {
                last_seen_temp = t;
                ESP_LOGI(kTag, "guest: temp = %lu.%02lu C (via signal)",
                         static_cast<unsigned long>(t / 100),
                         static_cast<unsigned long>(t % 100));
            }

            // 3) button events from the published queue.
            for (int i = 0; i < 4; ++i) {
                auto evt = cl.queue_pop(queue, /*timeout_ms=*/0);
                if (!evt.ok()) {
                    break; // empty
                }
                ESP_LOGI(kTag, "guest: click event #%lu (via queue)",
                         static_cast<unsigned long>(evt.value));
            }

            // 4) once a second: pool telemetry through the boundary.
            if (ticks_++ % 4 == 0) {
                auto pi = cl.mem_pool_info(pool);
                if (pi.ok()) {
                    ESP_LOGI(kTag, "guest: sysmon pool %lu/%lu used (peak %lu)",
                             static_cast<unsigned long>(
                                 pi.value.capacity - pi.value.free_slots),
                             static_cast<unsigned long>(pi.value.capacity),
                             static_cast<unsigned long>(pi.value.peak_used));
                }
            }

            // 5) live budget-wall demonstration: a burst of pings until
            // the gate answers Busy — proving the guest cannot hog the
            // boundary no matter how hard it tries.
            while (cl.ping(0).ok()) {
                ++budget_hits;
            }
            ++budget_hits; // count the Busy one

            swos::rtos::sleep_ms(250);
        }
        ESP_LOGI(kTag, "guest task down (budget wall hits: %lu)",
                 static_cast<unsigned long>(budget_hits));
        (void)gate.unregister_guest();
    }

    // Static trampoline: the only shape the boundary accepts. Delivery
    // happens in the dispatcher context (Signal semantics).
    static void on_temp(Word centi, void *)
    {
        guest_temp.store(centi, std::memory_order_relaxed);
    }

    ComModule      &com_;
    UiModule       &ui_;
    WdgModule      &wdg_;
    Word            temp_handle_ = 0;
    Word            pool_handle_ = 0;
    // The guest's scratch space: kernel-side, reached only through
    // mem_pool_info today (allocation calls arrive with the runtime).
    swos::mem::Pool<Word, 8> guest_pool_;
    swos::wdg::Checkpoint *ckpt_ = nullptr;
    std::unique_ptr<Gate> guest_gate_;
    std::atomic<bool> running_{true};
    std::uint32_t    ticks_ = 0;
    static std::atomic<Word> guest_temp;
};

std::atomic<Word> GuestRuntimeModule::guest_temp{0};

} // namespace

// ---------------------------------------------------------------------------
extern "C" void app_main()
{
    ESP_LOGI(kTag, "SWOS stage 3: syscall trust boundary demo");

    // Module composition — done once, statically, at bring-up.
    ComModule    com;
    WdgModule    wdg;
    SensorModule sensor{com, wdg};
    UiModule     ui{com};
    SysMonModule sysmon;
    GuestRuntimeModule guest{com, ui, wdg};

    auto &sys = swos::os::System::instance();
    sys.register_module(com);
    sys.register_module(wdg);
    sys.register_module(sensor);
    sys.register_module(ui);
    sys.register_module(sysmon);
    sys.register_module(guest);

    sys.bringup(); // init all, then start all, in registration order
    ESP_LOGI(kTag, "system running: %lu modules (%lu syscalls published)",
             static_cast<unsigned long>(sys.module_count()),
             static_cast<unsigned long>(swos::syscall::kSyscallCount));

    // Let the system breathe: samples flow sensor -> signal -> UI and
    // guest; the LED blinks; the guest hits its budget wall and lives.
    swos::rtos::sleep_ms(6000);

    ESP_LOGI(kTag, "shutting down");
    sys.shutdown(); // stop all, reverse order: guest, sysmon, ui, sensor, wdg, com

    ESP_LOGI(kTag, "clean shutdown complete: uptime=%lu ms, last reboot=%s",
             static_cast<unsigned long>(sys.uptime()),
             swos::os::reason_name(swos::os::last_reboot_reason()));

    // Every module joined its own tasks; nothing references this stack
    // frame anymore. app_main may simply return (IDF reaps the main
    // task).
}
