# SPDX-License-Identifier: MIT
#
# Host unit tests for the SWOS SYSCALL module (stage 3).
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
            -I../../swos_os/include -I../../swos_com/include \
            -I../../swos_mem/include -I../../swos_io/include \
            -I../../swos_wdg/include -I../../../tools
SAN      :=

# Fake kernel + panic handler from the RAII layer + tests.
RTOS_DIR := ../../swos_rtos
FAKE     := $(RTOS_DIR)/host/freertos_fake_core.cpp \
            $(RTOS_DIR)/host/freertos_fake_sync.cpp \
            $(RTOS_DIR)/host/freertos_fake_event_timer.cpp
REAL     := $(RTOS_DIR)/src/panic.cpp
HDRS     := $(wildcard ../include/swos/syscall/*.hpp) \
           $(wildcard $(RTOS_DIR)/include/swos/rtos/*.hpp) \
           ../../../tools/test_harness.hpp
TESTS    := test_main.cpp

BIN      := swos_syscall_tests

.PHONY: all run asan smoke clean

all: $(BIN)

$(BIN): $(FAKE) $(REAL) $(TESTS) $(HDRS)
	$(CXX) $(CXXFLAGS) $(SAN) $(INCLUDES) -DSWOS_HOST_TEST \
	       -o $@ $(FAKE) $(REAL) $(TESTS)

run: $(BIN)
	./$(BIN)

asan: SAN = -fsanitize=thread -fPIE -pie
asan: clean $(BIN)
	./$(BIN)

# header self-check (no fake kernel needed in principle, but linked the
# same way for one uniform build path)
smoke: SAN = 
smoke: smoke_syscall.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -DSWOS_HOST_TEST \
	       -o smoke_syscall smoke_syscall.cpp $(FAKE) $(REAL)
	./smoke_syscall

clean:
	rm -f $(BIN) smoke_syscall
