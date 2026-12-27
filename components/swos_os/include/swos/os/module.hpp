// SPDX-License-Identifier: MIT
/*
 * swos/os/module.hpp
 *
 * AUTOSAR-style module contract for the SWOS module layer.
 *
 * A "module" is a named functional block (COM, WDG, a sensor driver, the
 * UI app...) with a three-phase lifecycle driven by System:
 *
 *   init()   — construct kernel objects, wire cross-module references.
 *              Runs single-tasked in registration order. Nothing runs yet.
 *   start()  — spawn tasks, start timers. Same order, still from the
 *              bring-up context.
 *   stop()   — symmetric shutdown: join tasks, stop timers. Runs in
 *              REVERSE registration order, so dependents stop before
 *              their providers (UI stops before COM, sensor before WDG).
 *
 * Errors follow the SWOS panic policy (swos/rtos/checks.hpp): lifecycle
 * methods return void, a failed bring-up ends in a recorded reboot.
 */

#pragma once

namespace swos::os {

class Module {
public:
    virtual ~Module() = default;

    // Stable, unique, human-readable identifier ("com", "wdg", "ui").
    virtual const char *name() const = 0;

    virtual void init() {}
    virtual void start() {}
    virtual void stop() {}
};

} // namespace swos::os
