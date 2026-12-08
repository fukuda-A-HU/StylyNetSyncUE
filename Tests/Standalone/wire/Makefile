# Wire protocol v8 serializer tests (StylyNetSync::Wire vs the official Python serializer).
#
#   make            build (warnings are errors) plain + ASan/UBSan binaries
#   make test       run selftest + Python cross-check + fuzz
#
# Variables:
#   SERIALIZER  path to the official styly_netsync/binary_serializer.py
#   PYTHON      python interpreter (the official module only needs the standard library)

CXX ?= g++
PYTHON ?= python3
SERIALIZER ?= $(HOME)/styly-netsync-ue-test/STYLY-NetSync/STYLY-NetSync-Server/src/styly_netsync/binary_serializer.py
SCALE ?= 1.0

CORE := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
WARN := -Wall -Wextra -Wshadow -Wconversion -Werror
# Core-layer rules: no exceptions, no RTTI. -ffp-contract=off keeps float32 math free of FMA fusing.
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS := -std=$(STD) $(WARN) -O2 -g -fno-exceptions -fno-rtti -ffp-contract=off
SANFLAGS := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer

BUILD := build
CORE_SRC := $(CORE)/NetSyncWire.cpp
CORE_HDR := $(CORE)/NetSyncWire.h

all: $(BUILD)/wire_tool $(BUILD)/selftest $(BUILD)/wire_tool_asan $(BUILD)/selftest_asan

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/wire_tool: wire_tool.cpp $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) wire_tool.cpp $(CORE_SRC) -o $@

$(BUILD)/selftest: selftest.cpp $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) selftest.cpp $(CORE_SRC) -o $@

$(BUILD)/wire_tool_asan: wire_tool.cpp $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) wire_tool.cpp $(CORE_SRC) -o $@

$(BUILD)/selftest_asan: selftest.cpp $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) selftest.cpp $(CORE_SRC) -o $@

test: all
	./$(BUILD)/selftest
	./$(BUILD)/selftest_asan
	$(PYTHON) -I run_wire_tests.py --tool ./$(BUILD)/wire_tool --asan-tool ./$(BUILD)/wire_tool_asan \
		--serializer "$(SERIALIZER)" --scale $(SCALE)

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
