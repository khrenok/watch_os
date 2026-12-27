# SPDX-License-Identifier: MIT
#
# Host unit tests for the SWOS COM module.
# Links against the swos_rtos fake kernel and panic handler.
#
#   make        — build and run the tests
#   make asan   — rebuild with -fsanitize=thread (race detector)
#   make clean
#
# No ESP-IDF needed.

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Og -ggdb3 -Wall -Wextra -Werror \
            -fno-exceptions -fno-rtti -pthread
INCLUDES := -I../include -I../../swos_rtos/include -I../../swos_rtos/host \
            -I../../../tools
SAN      :=

# Fake kernel + panic handler from the RAII layer + tests.
RTOS_DIR := ../../swos_rtos
FAKE     := $(RTOS_DIR)/host/freertos_fake_core.cpp \
            $(RTOS_DIR)/host/freertos_fake_sync.cpp \
            $(RTOS_DIR)/host/freertos_fake_event_timer.cpp
REAL     := $(RTOS_DIR)/src/panic.cpp
HDRS     := $(wildcard ../include/swos/com/*.hpp) \
           $(wildcard $(RTOS_DIR)/include/swos/rtos/*.hpp) \
           ../../../tools/test_harness.hpp
TESTS    := test_main.cpp

BIN      := swos_com_tests

.PHONY: all run asan clean

all: $(BIN)

$(BIN): $(FAKE) $(REAL) $(TESTS) $(HDRS)
	$(CXX) $(CXXFLAGS) $(SAN) $(INCLUDES) -DSWOS_HOST_TEST \
	       -o $@ $(FAKE) $(REAL) $(TESTS)

run: $(BIN)
	./$(BIN)

asan: SAN = -fsanitize=thread -fPIE -pie
asan: clean $(BIN)
	./$(BIN)

clean:
	rm -f $(BIN)
