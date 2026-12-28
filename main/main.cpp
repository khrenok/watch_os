// SPDX-License-Identifier: MIT
/*
 * main.cpp — SWOS stage-4 demo: the Lua application runtime.
 *
 * Stage-2 composition (five modules, OS lifecycle) plus the
 * untrusted guest — now a real application runtime:
 *
 *   com      Dispatcher + the `temp` signal (published to SYSCALL)
 *   wdg      checkpoint supervision (sensor + guest supervised)
 *   sensor   publishes temperature samples
 *   ui       subscribes to samples, blinks the LED, reads BOOT
 *   sysmon   periodic health: uptime, stacks, heap, pool telemetry
 *   lua_guest  UNTRUSTED LUA: a sandboxed VM (source-only load,
 *            whitelisted stdlib, 32 KiB arena, instruction budget)
 *            whose only door is the syscall table, admitted by the
 *            Gate with its own call budget
 *
 * The demo's point: the guest app does not link, see or touch any
 * module API. Its whole world is `sys.*` + flat words. It:
 *   - pings the boundary and checks the ABI version (Lua gets BOTH
 *     result words of ping: echo + ABI version),
 *   - subscribes to the temperature signal through a published
 *     trampoline (delivered in the dispatcher context),
 *   - pops UI button events from a queue the kernel published,
 *   - drives the LED through the published output pin,
 *   - reports pool telemetry it reads via mem_pool_info,
 *   - and hits its budget wall on purpose, live.
 *
 * Flash & watch (after `bash tools/fetch_lua.sh` once):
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
#include "swos/lua/lua.hpp"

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
    // through the guest's init block, see LuaGuestModule).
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
// LuaGuest: the stage-4 application runtime. The stage-3 C++ guest
// became what it always pretended to be: untrusted code that does not
// even share a language with the kernel. Its whole world is the
// boundary — sys.* over a Caller hook, capability words injected as
// globals — plus the sandbox walls of the VM itself:
//
//   source-only load, whitelisted stdlib, private _ENV, a bounded
//   arena (the app physically cannot allocate past 32 KiB), an
//   instruction budget per callback, and the Gate's call budget on
//   top. A hostile script can spam, spin or leak — it gets Busy,
//   "budget exceeded" and "not enough memory" back, and the watch
//   keeps running.
class LuaGuestModule final : public swos::os::Module {
public:
    LuaGuestModule(ComModule &com, UiModule &ui, WdgModule &wdg)
        : com_(com), ui_(ui), wdg_(wdg), app_{{/*heap_bytes=*/32 * 1024,
                                              /*instr_budget=*/200000}}
    {
        app_.set_log(&LuaGuestModule::on_print, this);
    }

    const char *name() const override { return "lua_guest"; }

    void init() override
    {
        // Publish the flat temperature signal and a scratch pool —
        // the ONLY kernel objects the app will ever reach.
        temp_handle_ = kctx.signals.put(&com_.temp_centi);
        pool_handle_ = kctx.pools.put(&guest_pool_);
        SWOS_CHECK(temp_handle_ != swos::syscall::kNilHandle);
        SWOS_CHECK(pool_handle_ != swos::syscall::kNilHandle);
        // Supervise the guest task like any other.
        ckpt_ = wdg_.wdg.register_checkpoint("lua_guest", /*period_ms=*/1000);
        SWOS_CHECK(ckpt_ != nullptr);

        // The "init block": capability words, injected as globals into
        // the app's private env — handles are ALL the wiring the guest
        // ever sees of the kernel objects.
        app_.set_global_u32("SW_LED", ui_.led_handle());
        app_.set_global_u32("SW_QUEUE", ui_.queue_handle());
        app_.set_global_u32("SW_POOL", pool_handle_);
        app_.set_global_u32("SW_TEMP", temp_handle_);

        const auto st = app_.load_source(kScript, "guest_app");
        if (st != swos::lua::RunStatus::Ok) {
            ESP_LOGE(kTag, "lua_guest: script load failed (%s): %s",
                     swos::lua::status_name(st), app_.last_error());
            SWOS_CHECK_MSG(false, "lua_guest: app script did not load");
            return;
        }
        ESP_LOGI(kTag, "lua_guest: script loaded, stdlib %lu B in a %lu B arena",
                 static_cast<unsigned long>(app_.heap_stats().used),
                 static_cast<unsigned long>(app_.heap_stats().capacity));
    }

    void start() override
    {
        running_.store(true, std::memory_order_relaxed);
        task_ = std::make_unique<swos::rtos::Task>(swos::rtos::Task::spawn(
            "lua_guest", swos::rtos::Task::kDefaultStack,
            // Normal, not the reserved Realtime band: a guest must
            // never preempt kernel modules; the reservation stays for
            // a future hard-RT shell path.
            swos::rtos::Task::Prio::Normal, [this] { run(); }));
        swos::os::System::instance().register_task("lua_guest", task_.get());
    }

    void stop() override
    {
        running_.store(false, std::memory_order_relaxed);
        if (task_) {
            task_->join();
            task_.reset();
        }
        swos::os::System::instance().unregister_task("lua_guest");
        // Retire kernel-side objects BEFORE the members die: a stale
        // guest handle resolves to Invalid, never to a dangling one.
        kctx.signals.remove(temp_handle_);
        kctx.pools.remove(pool_handle_);
        // Free the app's own resources: subscriptions through the
        // boundary, then the VM itself, with the arena leak audit.
        bridge_.detach_all();
        const auto hs = app_.heap_stats();
        ESP_LOGI(kTag, "lua_guest: closing VM (peak %lu/%lu B, errors %lu)",
                 static_cast<unsigned long>(hs.peak),
                 static_cast<unsigned long>(hs.capacity),
                 static_cast<unsigned long>(app_.error_count()));
        app_.close();
        SWOS_CHECK(app_.leak_bytes() == 0); // the sandbox audit
    }

private:
    // The guest app: the stage-3 C++ guest retold in Lua. Everything
    // crosses the boundary — ping/ABI, the temp signal via a
    // trampoline-turned-event-queue, button clicks, the LED, pool
    // telemetry, and the deliberate budget-wall burst.
    static constexpr const char *kScript = R"LUA(
        local led, queue, pool, temp = SW_LED, SW_QUEUE, SW_POOL, SW_TEMP
        local last_temp = -1
        local printed = -1
        local budget_hits = 0
        local samples = 0
        local tick_n = 0

        function on_start()
            local pong, abi = sys.ping(41)
            if not pong then
                print("guest: boundary refused ping: " .. tostring(abi))
                return
            end
            print(string.format("guest: ping ok (%d), ABI v%d", pong, abi))
            local id, err = sys.subscribe(temp, function(c)
                last_temp = c
                samples = samples + 1
            end)
            if not id then
                print("guest: subscribe refused: " .. tostring(err))
            end
        end

        function on_tick()
            local now = sys.time_now_ms()
            if now then sys.gpio_write(led, (now // 500) % 2) end

            if last_temp >= 0 and last_temp ~= printed then
                printed = last_temp
                print(string.format("guest: temp = %d.%02d C (via signal)",
                                    last_temp // 100, last_temp % 100))
            end

            for i = 1, 4 do
                local evt = sys.queue_pop(queue, 0)
                if not evt then break end
                print("guest: click event (via queue)")
            end

            tick_n = tick_n + 1
            if tick_n % 4 == 0 then
                local cap, free, peak = sys.mem_pool_info(pool)
                if cap then
                    print(string.format("guest: sysmon pool %d/%d used (peak %d)",
                                        cap - free, cap, peak))
                end
            end

            -- the live budget-wall demo: burst pings until the gate
            -- says Busy — and keep living to tell about it.
            while sys.ping(0) do budget_hits = budget_hits + 1 end
            budget_hits = budget_hits + 1
        end

        function on_stop()
            print(string.format("guest down: %d samples, %d budget-wall hits",
                                samples, budget_hits))
        end
    )LUA";

    // The guest task: register at the gate, bind the sys.* surface,
    // then pump events (signal deliveries) and idle ticks through the
    // VM. All Lua execution is protected + budgeted by the runtime.
    void run()
    {
        swos::syscall::Gate<4> gate;
        if (!gate.register_guest(/*budget_per_second=*/50)) {
            ESP_LOGE(kTag, "lua_guest: gate registration failed");
            return;
        }
        swos::syscall::Caller caller =
            [&gate](const swos::syscall::Request &r) {
                return gate.invoke(r, swos::syscall::BuiltinRegistry{}, &kctx);
            };
        bridge_.bind(caller);

        auto st = app_.call("on_start", 0, nullptr);
        if (st != swos::lua::RunStatus::Ok) {
            ESP_LOGE(kTag, "lua_guest: on_start failed (%s): %s",
                     swos::lua::status_name(st), app_.last_error());
            return;
        }
        ESP_LOGI(kTag, "guest task up");

        while (running_.load(std::memory_order_relaxed)) {
            ckpt_->hit(); // liveness, like every supervised task
            auto ev = events_.pop(/*timeout_ms=*/100);
            if (ev.has_value()) {
                (void)bridge_.deliver(*ev); // errors are counted statuses
                continue;
            }
            if (app_.has_global("on_tick")) {
                st = app_.call("on_tick", 0, nullptr);
                if (st != swos::lua::RunStatus::Ok) {
                    ESP_LOGW(kTag, "lua_guest: on_tick -> %s (%s)",
                             swos::lua::status_name(st), app_.last_error());
                }
            }
        }
        // The script gets its own last word (event list is drained by
        // then; on_stop cannot cross the boundary per Signal contract,
        // it only prints).
        (void)app_.call("on_stop", 0, nullptr);
        ESP_LOGI(kTag, "guest task down");
        (void)gate.unregister_guest();
    }

    // print() hook: the VM's only stdio is the log.
    static void on_print(const char *line, std::size_t len, void *ctx)
    {
        (void)len;
        (void)ctx;
        ESP_LOGI(kTag, "%s", line);
    }

    ComModule                  &com_;
    UiModule                   &ui_;
    WdgModule                  &wdg_;
    Word                        temp_handle_ = 0;
    Word                        pool_handle_ = 0;
    swos::mem::Pool<Word, 8>    guest_pool_;
    swos::wdg::Checkpoint      *ckpt_ = nullptr;
    std::unique_ptr<swos::rtos::Task> task_;
    std::atomic<bool>           running_{false};
    // Declaration order IS wiring order: app -> events -> bridge.
    swos::lua::LuaApp                    app_;
    swos::rtos::Queue<swos::lua::GuestEvent> events_{8};
    swos::lua::Bridge                    bridge_{app_, events_};
};


} // namespace

// ---------------------------------------------------------------------------
extern "C" void app_main()
{
    ESP_LOGI(kTag, "SWOS stage 4: Lua application runtime demo");

    // Module composition — done once, statically, at bring-up.
    ComModule    com;
    WdgModule    wdg;
    SensorModule sensor{com, wdg};
    UiModule     ui{com};
    SysMonModule sysmon;
    LuaGuestModule lua_guest{com, ui, wdg};

    auto &sys = swos::os::System::instance();
    sys.register_module(com);
    sys.register_module(wdg);
    sys.register_module(sensor);
    sys.register_module(ui);
    sys.register_module(sysmon);
    sys.register_module(lua_guest);

    sys.bringup(); // init all, then start all, in registration order
    ESP_LOGI(kTag, "system running: %lu modules (%lu syscalls published)",
             static_cast<unsigned long>(sys.module_count()),
             static_cast<unsigned long>(swos::syscall::kSyscallCount));

    // Let the system breathe: samples flow sensor -> signal -> UI and
    // guest; the LED blinks; the guest hits its budget wall and lives.
    swos::rtos::sleep_ms(6000);

    ESP_LOGI(kTag, "shutting down");
    sys.shutdown(); // reverse order: lua_guest, sysmon, ui, sensor, wdg, com

    ESP_LOGI(kTag, "clean shutdown complete: uptime=%lu ms, last reboot=%s",
             static_cast<unsigned long>(sys.uptime()),
             swos::os::reason_name(swos::os::last_reboot_reason()));

    // Every module joined its own tasks; nothing references this stack
    // frame anymore. app_main may simply return (IDF reaps the main
    // task).
}
