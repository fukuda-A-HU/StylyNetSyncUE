# Smoothing standalone tests. Run on a machine with g++ (C++17) and make.
#
#   make                 build (warnings are errors)
#   make test            unit tests (+ C# cross-check when `dotnet` and python are available: make crosscheck)
#   make asan-test       unit tests built with -fsanitize=address,undefined
#   make crosscheck      runs the C# reference harness (csref/) and the C++ one on the same scenarios and compares

CORE   := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
CXX    ?= g++
WARN   := -Wall -Wextra -Wshadow -Wconversion -Werror
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS_BASE := -std=$(STD) -O1 -g $(WARN) -I$(CORE)
SRCS_LIB := $(CORE)/NetSyncSmoothing.cpp $(CORE)/NetSyncMovingFloor.cpp $(CORE)/NetSyncWire.cpp
HDRS := $(wildcard $(CORE)/*.h)
PY ?= python3

BUILD ?= build
SAN   ?=

all: $(BUILD)/smoothing_unit_test $(BUILD)/smoothing_crosscheck_cpp

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/smoothing_unit_test: smoothing_unit_test.cpp $(SRCS_LIB) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ smoothing_unit_test.cpp $(SRCS_LIB)

$(BUILD)/smoothing_crosscheck_cpp: smoothing_crosscheck_cpp.cpp $(SRCS_LIB) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ smoothing_crosscheck_cpp.cpp $(SRCS_LIB)

test: all
	$(BUILD)/smoothing_unit_test

crosscheck: all
	$(PY) run_crosscheck.py $(BUILD)/smoothing_crosscheck_cpp csref

asan-test:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-sanitize-recover=all" test

clean:
	rm -rf build build-asan csref/bin csref/obj

.PHONY: all test crosscheck asan-test clean
