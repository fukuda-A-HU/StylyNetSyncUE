# Moving floor / system variable unit tests (no server needed: the NetSyncClientCore part runs offline).
# Run on a machine with g++ (C++17) and make.
#
#   make                 build (warnings are errors, no exceptions / RTTI)
#   make test            build + run
#   make asan-test       ASan + UBSan build + run
#
# The id parsing and the floor registry are also cross-checked against the original C# MovingFloorManager.cs,
# see ../smoothing (make crosscheck).

CORE   := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
CXX    ?= g++
WARN   := -Wall -Wextra -Wshadow -Wconversion -Werror
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS_BASE := -std=$(STD) -O1 -g $(WARN) -fno-exceptions -fno-rtti -I$(CORE)
SRCS_CORE := $(CORE)/NetSyncClientCore.cpp $(CORE)/NetSyncJson.cpp $(CORE)/NetSyncWire.cpp $(CORE)/Zmtp.cpp $(CORE)/NetSyncMovingFloor.cpp
HDRS := $(wildcard $(CORE)/*.h)

BUILD ?= build
SAN   ?=

all: $(BUILD)/floor_unit_test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/floor_unit_test: floor_unit_test.cpp $(SRCS_CORE) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ floor_unit_test.cpp $(SRCS_CORE) -pthread

test: all
	$(BUILD)/floor_unit_test

asan-test:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-sanitize-recover=all" test

clean:
	rm -rf build build-asan

.PHONY: all test asan-test clean
