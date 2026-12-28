# SPDX-License-Identifier: MIT
#
# Host unit tests for the SWOS LUA module (stage 4).
# Links against the swos_rtos fake kernel, the swos_syscall boundary
# headers and the pinned Lua 5.4.8 sources (see tools/fetch_lua.sh —
# run it once before the first `make`).
#
#   make        — build and run the tests
#   make asan   — rebuild with -fsanitize=thread (race detector)
#   make clean
#
# No ESP-IDF needed.

CXX      ?= g++
CC       ?= gcc
CXXFLAGS ?= -std=c++17 -Og -ggdb3 -Wall -Wextra -Werror \
            -fno-exceptions -fno-rtti -pthread
INCLUDES := -I../include -isystem ../../../third_party/lua-5.4.8/src \
            -I../../swos_rtos/include -I../../swos_rtos/host \
            -I../../swos_os/include -I../../swos_com/include \
            -I../../swos_mem/include -I../../swos_io/include \
            -I../../swos_wdg/include -I../../swos_syscall/include \
            -I../../../tools
SAN      :=

# Fake kernel + panic handler from the RAII layer.
RTOS_DIR := ../../swos_rtos
FAKE     := $(RTOS_DIR)/host/freertos_fake_core.cpp \
            $(RTOS_DIR)/host/freertos_fake_sync.cpp \
            $(RTOS_DIR)/host/freertos_fake_event_timer.cpp
REAL     := $(RTOS_DIR)/src/panic.cpp

# The pinned Lua core: the exact files the ESP-IDF component builds
# (everything except the standalone lua/luac interpreter tools).
LUA_DIR  := ../../../third_party/lua-5.4.8/src
LUA_SRC  := $(filter-out $(LUA_DIR)/lua.c $(LUA_DIR)/luac.c, \
            $(wildcard $(LUA_DIR)/l*.c))
LUA_OBJS := $(patsubst %.c,%.o,$(LUA_SRC))

HDRS     := $(wildcard ../include/swos/lua/*.hpp) \
           $(wildcard ../../swos_syscall/include/swos/syscall/*.hpp) \
           $(wildcard $(RTOS_DIR)/include/swos/rtos/*.hpp) \
           ../../../tools/test_harness.hpp
TESTS    := test_main.cpp

BIN      := swos_lua_tests

.PHONY: all run asan smoke clean

all: $(BIN)

# upstream C: no SWOS warning policy, but instrumented under TSan alike
$(LUA_DIR)/%.o: $(LUA_DIR)/%.c
	$(CC) -O2 -fno-strict-aliasing $(SAN) -I$(LUA_DIR) -c $< -o $@

$(BIN): $(FAKE) $(REAL) $(TESTS) $(HDRS) $(LUA_OBJS)
	$(CXX) $(CXXFLAGS) $(SAN) $(INCLUDES) -DSWOS_HOST_TEST \
               -o $@ $(FAKE) $(REAL) $(TESTS) $(LUA_OBJS)

run: $(BIN)
	./$(BIN)

asan: SAN = -fsanitize=thread -fPIE -pie
asan: clean $(BIN)
	./$(BIN)

# header self-check: every public header compiles alone, the pinned
# Lua is the pinned Lua, a VM comes up and closes without leaking.
# `clean` first: the Lua objects may be sanitizer-instrumented from a
# previous `make asan` (serial prerequisite order, no -j here).
smoke: SAN =
smoke: clean $(LUA_OBJS) smoke_lua.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -DSWOS_HOST_TEST \
               -o smoke_lua smoke_lua.cpp $(FAKE) $(REAL) $(LUA_OBJS)
	./smoke_lua

clean:
	rm -f $(BIN) smoke_lua $(LUA_OBJS)
