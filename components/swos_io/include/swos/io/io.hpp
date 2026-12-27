// SPDX-License-Identifier: MIT
/*
 * swos/io/io.hpp
 *
 * Umbrella header for the IO module: pin-level driver building blocks.
 *
 *   gpio.hpp  — Gpio: digital in/out with pulls (fake bank on host)
 *   button.hpp— Button: debounced click / long-press, timer-polled
 */

#pragma once

#include "swos/io/gpio.hpp"
#include "swos/io/button.hpp"
