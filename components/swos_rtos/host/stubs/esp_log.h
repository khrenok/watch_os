// SPDX-License-Identifier: MIT
/*
 * components/swos_rtos/host/stubs/esp_log.h — HOST-ONLY stub of the
 * ESP-IDF logging macros, just enough for the smoke-compile of main.cpp
 * against the fake kernel (tools/run_host_tests.sh). Never used by
 * unit tests and never installed into a target build.
 */

#pragma once

#include <cstdio>

#define ESP_LOGI(tag, fmt, ...) \
    std::printf("I %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) \
    std::printf("W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGE(tag, fmt, ...) \
    std::printf("E %s: " fmt "\n", tag, ##__VA_ARGS__)
