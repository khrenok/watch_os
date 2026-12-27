// SPDX-License-Identifier: MIT
/*
 * swos/io/gpio.hpp
 *
 * Gpio: a tiny pin abstraction. Digital in/out with pull selection —
 * enough for LEDs, buttons and enable lines of stage-2 drivers (I2C/SPI
 * displays arrive with the UI framework and bring bus-specific wrappers).
 *
 * Two build worlds:
 *  - ESP-IDF: the classic driver/gpio.h API (gpio_config & co);
 *  - host:   a fake bank of 48 pins — tests inject levels by writing
 *            swos::io::fake::level[pin] directly.
 *
 * Policy: writing to a pin configured as input is a programming error
 * and panics; reading is always legal (inputs read the injected bank
 * on the host, the pad on the target).
 */

#pragma once

#include <atomic>
#include <cstdint>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/panic.hpp" // SWOS_ON_IDF

#if SWOS_ON_IDF
#include "driver/gpio.h"
#else

namespace swos::io::fake {
inline constexpr unsigned kPins = 48;
// Levels are atomic: tests inject them while poll timers read them —
// mirroring the hardware, where the pad register is a single
// atomic-looking load. Config flags are written only at init.
inline std::atomic<bool> level[kPins] = {};
inline bool is_output[kPins] = {};
inline bool pull_up[kPins]   = {};
inline bool pull_down[kPins] = {};

// reset(): restore the fake bank (host tests call it between cases).
inline void reset()
{
    for (unsigned i = 0; i < kPins; ++i) {
        level[i].store(false, std::memory_order_relaxed);
        is_output[i] = false;
        pull_up[i]   = false;
        pull_down[i] = false;
    }
}
} // namespace swos::io::fake

#endif

namespace swos::io {

enum class Dir : std::uint8_t { Input, Output };
enum class Pull : std::uint8_t { None, Up, Down };

class Gpio final {
public:
    Gpio(std::uint8_t pin, Dir dir, Pull pull = Pull::None)
        : pin_(pin), dir_(dir), pull_(pull)
    {
        configure();
    }

    // read(): current level. Outputs read back what was last written
    // (real pads do the same unless the load fights it).
    bool read() const
    {
#if SWOS_ON_IDF
        return gpio_get_level(static_cast<gpio_num_t>(pin_)) != 0;
#else
        return fake::level[pin_].load(std::memory_order_relaxed);
#endif
    }

    // write(): drive an output. Inputs are driven externally —
    // writing one is a wiring/config bug, panic by policy (on the host
    // the panic is recorded and the write is skipped).
    void write(bool level)
    {
        if (dir_ != Dir::Output) {
            SWOS_CHECK_MSG(false,
                           "Gpio::write() on a pin configured as input");
            return;
        }
#if SWOS_ON_IDF
        SWOS_CHECK(gpio_set_level(static_cast<gpio_num_t>(pin_),
                                  level ? 1 : 0) == ESP_OK);
#else
        fake::level[pin_].store(level, std::memory_order_relaxed);
#endif
    }

    void toggle() { write(!read()); }

    std::uint8_t pin() const { return pin_; }
    Dir dir() const { return dir_; }
    Pull pull() const { return pull_; }

private:
    void configure()
    {
#if SWOS_ON_IDF
        gpio_config_t cfg{};
        cfg.pin_bit_mask = 1ULL << pin_;
        cfg.mode = dir_ == Dir::Output ? GPIO_MODE_OUTPUT : GPIO_MODE_INPUT;
        if (pull_ == Pull::Up) {
            cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        } else if (pull_ == Pull::Down) {
            cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
        }
        SWOS_CHECK(gpio_config(&cfg) == ESP_OK);
#else
        SWOS_ASSERT(pin_ < fake::kPins);
        fake::is_output[pin_] = (dir_ == Dir::Output);
        fake::pull_up[pin_]   = (pull_ == Pull::Up);
        fake::pull_down[pin_] = (pull_ == Pull::Down);
#endif
    }

    std::uint8_t pin_;
    Dir dir_;
    Pull pull_;
};

} // namespace swos::io
