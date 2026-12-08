# Discovery standalone tests. Run on a machine with g++ (C++17), make and Python (styly-netsync-server).
#
#   make                 build (warnings are errors)
#   make test            unit tests + end-to-end tests against the real STYLY server
#   make asan-test       same, built with -fsanitize=address,undefined
#
# Variables: VENV (python venv with styly-netsync-server).

CORE   := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
COMMON := ../common
VENV   ?= $(HOME)/styly-netsync-ue-test/venv
PY     := $(VENV)/bin/python
CXX    ?= g++
WARN   := -Wall -Wextra -Wshadow -Wconversion -Werror
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS_BASE := -std=$(STD) -O1 -g $(WARN) -I$(CORE) -I$(COMMON)
SRCS_LIB := $(CORE)/NetSyncDiscovery.cpp
SRCS_POSIX := $(COMMON)/PosixStreamSocket.cpp $(COMMON)/PosixDatagramSocket.cpp
HDRS := $(wildcard $(CORE)/*.h) $(wildcard $(COMMON)/*.h)

BUILD ?= build
SAN   ?=

all: $(BUILD)/discovery_unit_test $(BUILD)/discovery_client

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/discovery_unit_test: discovery_unit_test.cpp $(SRCS_LIB) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ discovery_unit_test.cpp $(SRCS_LIB)

$(BUILD)/discovery_client: discovery_client.cpp $(SRCS_LIB) $(SRCS_POSIX) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ discovery_client.cpp $(SRCS_LIB) $(SRCS_POSIX) -pthread

test: all
	$(BUILD)/discovery_unit_test
	$(PY) run_discovery_tests.py $(BUILD)/discovery_client $(VENV)/bin/styly-netsync-server fake_discovery_server.py

asan-test:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-sanitize-recover=all" test

clean:
	rm -rf build build-asan

.PHONY: all test asan-test clean
