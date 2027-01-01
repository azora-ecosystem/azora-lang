# The only build description of the compiler.
# clang++ and /usr/bin/make from the Xcode command-line tools; nothing else.
#
#   make BUILD=release   build/release/azora   (-O2)
#   make BUILD=debug     build/debug/azora     (-O0 -g)
#   make BUILD=asan      build/asan/azora      (debug + address/undefined sanitizers)
#   make unit            builds and runs the unit tests (tests/unit) in any of the three

BUILD ?= release
CXX := /usr/bin/clang++

SOURCES := $(shell find src -name '*.cpp' | sort)
OUT := build/$(BUILD)
OBJECTS := $(patsubst src/%.cpp,$(OUT)/obj/%.o,$(SOURCES))
BINARY := $(OUT)/azora

CXXFLAGS := -std=c++20 -Wall -Wextra -Wno-missing-field-initializers -Werror -fno-rtti -fwrapv -Isrc -MMD -MP

ifeq ($(BUILD),release)
CXXFLAGS += -O2
else ifeq ($(BUILD),windows)
CXXFLAGS += -O1
else ifeq ($(BUILD),debug)
CXXFLAGS += -O0 -g
else ifeq ($(BUILD),asan)
CXXFLAGS += -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
else
$(error BUILD must be release, debug or asan)
endif

# The standard library bundled into the compiler: every std/**/*.az and the
# package.azon beside std/ (tools/embed-std.sh).
# Directory mtimes also invalidate the bundle when a module disappears.
STD_FILES := $(shell find std -type d -o -name '*.az' -type f) package.azon
BUNDLE_CPP := $(OUT)/gen/std_bundle.cpp
BUNDLE_OBJ := $(OUT)/obj/gen/std_bundle.o

# The GPU standard library bundled into the compiler: every gpustdlib/**/*.az
# under the module its path names (tools/embed-gpu-std.sh).
GPU_STD_FILES := $(shell find gpustdlib -name '*.az' -type f)
GPU_BUNDLE_CPP := $(OUT)/gen/gpu_std_bundle.cpp
GPU_BUNDLE_OBJ := $(OUT)/obj/gen/gpu_std_bundle.o

$(BINARY): $(OBJECTS) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(OBJECTS) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ) -o $@

$(BUNDLE_CPP): $(STD_FILES) tools/embed-std.sh
	@mkdir -p $(dir $@)
	/bin/sh tools/embed-std.sh . $@

$(BUNDLE_OBJ): $(BUNDLE_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(GPU_BUNDLE_CPP): $(GPU_STD_FILES) tools/embed-gpu-std.sh
	@mkdir -p $(dir $@)
	/bin/sh tools/embed-gpu-std.sh . $@

$(GPU_BUNDLE_OBJ): $(GPU_BUNDLE_CPP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/obj/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# The unit tests: everything but the command line's main, and tests/unit.
UNIT_OBJECTS := $(patsubst tests/unit/%.cpp,$(OUT)/obj/unit/%.o,$(shell find tests/unit -name '*.cpp' | sort))
UNIT_BINARY := $(OUT)/unit-tests

$(UNIT_BINARY): $(UNIT_OBJECTS) $(OBJECTS) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(UNIT_OBJECTS) $(filter-out $(OUT)/obj/driver/main.o,$(OBJECTS)) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ) -o $@

$(OUT)/obj/unit/%.o: tests/unit/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Itests/unit -c $< -o $@

.PHONY: unit clean
unit: $(UNIT_BINARY)
	$(UNIT_BINARY)

clean:
	rm -rf build/release build/debug build/asan

-include $(OBJECTS:.o=.d) $(UNIT_OBJECTS:.o=.d)

# Build the native-watch test images once, link and execute on Windows runners.
$(OUT)/watch-coff: tools/watch-coff.cpp $(OBJECTS) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -MF $(OUT)/watch-coff.d $< $(filter-out $(OUT)/obj/driver/main.o,$(OBJECTS)) $(BUNDLE_OBJ) $(GPU_BUNDLE_OBJ) -o $@
-include $(OUT)/watch-coff.d
