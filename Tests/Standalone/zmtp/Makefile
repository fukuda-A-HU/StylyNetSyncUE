# ZMTP standalone tests. Run on a machine with g++ (C++17), make and Python with pyzmq.
#
#   make                 build (warnings are errors)
#   make test            unit tests + pyzmq interop tests + real STYLY server probe
#   make asan-test       same, built with -fsanitize=address,undefined
#
# Variables: VENV (python venv with pyzmq + styly-netsync-server).

CORE   := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
COMMON := ../common
VENV   ?= $(HOME)/styly-netsync-ue-test/venv
PY     := $(VENV)/bin/python
CXX    ?= g++
WARN   := -Wall -Wextra -Wshadow -Wconversion -Werror
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS_BASE := -std=$(STD) -O1 -g $(WARN) -I$(CORE) -I$(COMMON)
SRCS_LIB := $(CORE)/Zmtp.cpp
SRCS_POSIX := $(COMMON)/PosixStreamSocket.cpp
HDRS := $(wildcard $(CORE)/*.h) $(wildcard $(COMMON)/*.h)

BUILD ?= build
SAN   ?=

all: $(BUILD)/zmtp_unit_test $(BUILD)/zmtp_interop_client

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/zmtp_unit_test: zmtp_unit_test.cpp $(SRCS_LIB) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ zmtp_unit_test.cpp $(SRCS_LIB) -pthread

$(BUILD)/zmtp_interop_client: zmtp_interop_client.cpp $(SRCS_LIB) $(SRCS_POSIX) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ zmtp_interop_client.cpp $(SRCS_LIB) $(SRCS_POSIX) -pthread

test: all
	$(BUILD)/zmtp_unit_test
	$(PY) run_interop_tests.py $(BUILD)/zmtp_interop_client
	$(PY) run_server_probe.py $(BUILD)/zmtp_interop_client $(VENV)/bin/styly-netsync-server

asan-test:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-sanitize-recover=all" test

clean:
	rm -rf build build-asan

.PHONY: all test asan-test clean
