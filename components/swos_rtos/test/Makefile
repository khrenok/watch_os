# SPDX-License-Identifier: MIT
#
# Host unit tests for the SWOS RAII FreeRTOS wrapper.
# Mimics ESP-IDF compile flags so headers behave the same on both worlds.
#
#   make        — build and run the tests
#   make asan   — rebuild with -fsanitize=thread (race detector)
#   make clean
#
# No ESP-IDF needed: the tests link against the fake kernel in ../host/.

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Og -ggdb3 -Wall -Wextra -Werror \
            -fno-exceptions -fno-rtti -pthread
INCLUDES := -I../include -I../host
SAN      :=

# Source files: the fake kernel + panic handler + tests.
FAKE     := ../host/freertos_fake_core.cpp ../host/freertos_fake_sync.cpp \
            ../host/freertos_fake_event_timer.cpp
REAL     := ../src/panic.cpp
TESTS    := test_main.cpp

BIN      := swos_rtos_tests

.PHONY: all run asan clean

all: $(BIN)

$(BIN): $(FAKE) $(REAL) $(TESTS)
	$(CXX) $(CXXFLAGS) $(SAN) $(INCLUDES) -DSWOS_HOST_TEST \
	       -o $@ $(FAKE) $(REAL) $(TESTS)

run: $(BIN)
	./$(BIN)

asan: SAN = -fsanitize=thread -fPIE -pie
asan: clean $(BIN)
	./$(BIN)

clean:
	rm -f $(BIN)
