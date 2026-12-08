# E2E tests of NetSyncClientCore against the real STYLY server and the official Python client.
# Run on a machine with g++ (C++17), make and the venv containing styly-netsync-server + pyzmq.
#
#   make                 build build/e2e_client (warnings are errors, no exceptions / RTTI)
#   make test            build + run all E2E scenarios (1..16; 11 = 50 client load)
#   make quick           build + run all scenarios except the 50 client load test (11)
#   make asan-test       ASan+UBSan build, scenarios 1,2,4,5,6,7,14,15,16
#   make tsan-test       TSan build, scenarios 1,2,4,5 (agent started via setarch -R: TSan needs ASLR off)
#   make unit-test       JSON codec unit test
#
# Variables: VENV (python venv), ONLY (e.g. ONLY=1,4,5 to select scenarios).

CORE   := ../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core
COMMON := ../common
VENV   ?= $(HOME)/styly-netsync-ue-test/venv
PY     := $(VENV)/bin/python
CXX    ?= g++
WARN   := -Wall -Wextra -Wshadow -Wconversion -Werror
# C++ standard of the core build (override: make STD=c++20).
STD ?= c++17
CXXFLAGS_BASE := -std=$(STD) -O1 -g $(WARN) -fno-exceptions -fno-rtti -I$(CORE) -I$(COMMON)
SRCS_CORE := $(CORE)/NetSyncClientCore.cpp $(CORE)/NetSyncJson.cpp $(CORE)/NetSyncWire.cpp $(CORE)/Zmtp.cpp $(CORE)/NetSyncMovingFloor.cpp $(CORE)/NetSyncSmoothing.cpp
SRCS_POSIX := $(COMMON)/PosixStreamSocket.cpp
HDRS := $(wildcard $(CORE)/*.h) $(wildcard $(COMMON)/*.h)

BUILD ?= build
SAN   ?=
ONLY  ?=
ONLYARG := $(if $(ONLY),--only $(ONLY),)

all: $(BUILD)/e2e_client $(BUILD)/json_unit_test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/e2e_client: e2e_client.cpp $(SRCS_CORE) $(SRCS_POSIX) $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ e2e_client.cpp $(SRCS_CORE) $(SRCS_POSIX) -pthread

$(BUILD)/json_unit_test: json_unit_test.cpp $(CORE)/NetSyncJson.cpp $(HDRS) | $(BUILD)
	$(CXX) $(CXXFLAGS_BASE) $(SAN) -o $@ json_unit_test.cpp $(CORE)/NetSyncJson.cpp -pthread

unit-test: $(BUILD)/json_unit_test
	$(BUILD)/json_unit_test

test: all unit-test
	$(PY) run_e2e.py --binary $(BUILD)/e2e_client --venv $(VENV) $(ONLYARG)

quick: all unit-test
	$(PY) run_e2e.py --binary $(BUILD)/e2e_client --venv $(VENV) --only 1,2,3,4,5,6,7,8,9,10,12,13,14,15,16

asan-test:
	$(MAKE) BUILD=build-asan SAN="-fsanitize=address,undefined -fno-sanitize-recover=all" all
	$(PY) run_e2e.py --binary build-asan/e2e_client --venv $(VENV) --only 1,2,4,5,6,7,14,15,16

tsan-test:
	$(MAKE) BUILD=build-tsan SAN="-fsanitize=thread" all
	E2E_LAUNCHER="setarch `uname -m` -R" $(PY) run_e2e.py --binary build-tsan/e2e_client --venv $(VENV) --only 1,2,4,5

clean:
	rm -rf build build-asan build-tsan

.PHONY: all test quick unit-test asan-test tsan-test clean
