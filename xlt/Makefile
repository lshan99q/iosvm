# SPDX-License-Identifier: MIT
#
# xlt — the in-tree cross-architecture dynamic translator (M1).
#
#   make        build build/xlt
#   make test   build the test binaries and run tests/run_tests.sh
#   make clean  remove build/
#
# LLVM 18 is the code generator and capstone is the AArch64 decoder. Both are
# development-host dependencies and are never vendored into this tree.

CXX         ?= c++
LLVM_CONFIG ?= llvm-config-18

LLVM_CXXFLAGS := $(shell $(LLVM_CONFIG) --cxxflags)
LLVM_LDFLAGS  := $(shell $(LLVM_CONFIG) --ldflags)
LLVM_LIBDIR   := $(shell $(LLVM_CONFIG) --libdir)

CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Isrc
CXXFLAGS += $(LLVM_CXXFLAGS)
# llvm-config hands out -fno-exceptions. The engine's own error paths use
# exceptions even though LLVM does not, so put them back after LLVM's flags.
CXXFLAGS += -fexceptions

LDLIBS := -lLLVM-18 -lcapstone -lpthread -ldl -lz -ltinfo

BUILD := build
BIN   := $(BUILD)/xlt
LIB   := $(BUILD)/libxlt.a
AR    ?= ar

CC          ?= gcc
LD          ?= ld
OBJCOPY     ?= objcopy

SRCS := $(wildcard src/*.cpp) $(wildcard src/hwmmu/*.cpp)
OBJS := $(patsubst src/%.cpp,$(BUILD)/obj/%.o,$(SRCS))

# Freestanding KVM Ring-0 Monitor raw binary embedded into libxlt.a (M9.1).
MON_DIR  := $(BUILD)/hwmmu
MON_CFLAGS := -O2 -ffreestanding -fno-stack-protector -fPIE -fno-plt -fvisibility=hidden -mno-sse -mno-sse2 -mno-mmx -mno-avx -mno-red-zone -Wall -Wextra -Isrc/hwmmu
MON_VEC_CFLAGS := $(MON_CFLAGS) -std=c++17 -mstackrealign -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables -fno-unwind-tables
MON_OBJS := $(MON_DIR)/monitor_entry.o $(MON_DIR)/monitor_ring0.o $(MON_DIR)/monitor_vec_dispatch.o $(MON_DIR)/monitor_vec_stubs.o $(MON_DIR)/monitor_fp_math.o $(MON_DIR)/vec_monitor.o $(MON_DIR)/fp_monitor.o
MON_ELF  := $(MON_DIR)/monitor_ring0.elf
MON_BIN  := $(MON_DIR)/monitor_ring0.bin
MON_BLOB_C := $(MON_DIR)/monitor_blob.c
MON_BLOB_O := $(MON_DIR)/monitor_blob.o

# Test binaries link the engine but not the CLI's main.cpp.
LIB_SRCS := $(filter-out src/main.cpp,$(SRCS))
LIB_OBJS := $(patsubst src/%.cpp,$(BUILD)/obj/%.o,$(LIB_SRCS)) $(MON_BLOB_O)
ALL_OBJS := $(OBJS) $(MON_BLOB_O)

TEST_SRCS := $(wildcard tests/*_test.cpp)
TEST_BINS := $(patsubst tests/%.cpp,$(BUILD)/tests/%,$(TEST_SRCS))

.DEFAULT_GOAL := all
.PHONY: all test clean lib

lib: $(LIB)

all: $(BIN) $(LIB)

$(MON_DIR)/monitor_entry.o: src/hwmmu/monitor_entry.S | $(MON_DIR)
	$(CC) $(MON_CFLAGS) -c -o $@ $<

$(MON_DIR)/monitor_ring0.o: src/hwmmu/monitor_ring0.c src/hwmmu/hwmmu_abi.h | $(MON_DIR)
	$(CC) $(MON_CFLAGS) -c -o $@ $<

$(MON_DIR)/monitor_vec_dispatch.o: src/hwmmu/mon/monitor_vec_dispatch.cpp src/hwmmu/hwmmu_abi.h src/vec.h | $(MON_DIR)
	$(CXX) $(MON_VEC_CFLAGS) -Isrc -c -o $@ $<

$(MON_DIR)/monitor_vec_stubs.o: src/hwmmu/mon/monitor_vec_stubs.c | $(MON_DIR)
	$(CC) $(MON_CFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns -c -o $@ $<

$(MON_DIR)/vec_monitor.o: src/vec.cpp src/vec.h src/hwmmu/mon/vec_monitor_shim.h | $(MON_DIR)
	$(CXX) -O2 -ffreestanding -fno-stack-protector -fno-exceptions -fno-rtti -fPIE -fno-plt -fvisibility=hidden -msse4.2 -mno-avx -mno-avx2 -mno-red-zone -mstackrealign -fno-asynchronous-unwind-tables -fno-unwind-tables -std=c++17 -Wall -Wextra -Isrc -Isrc/hwmmu -include src/hwmmu/mon/vec_monitor_shim.h -c -o $@ $<

$(MON_DIR)/monitor_fp_math.o: src/hwmmu/mon/monitor_fp_math.c src/hwmmu/hwmmu_abi.h | $(MON_DIR)
	$(CC) -O2 -ffreestanding -fno-stack-protector -fPIE -fno-plt -fvisibility=hidden -msse4.2 -mno-avx -mno-avx2 -mno-red-zone -mstackrealign -Wall -Wextra -Isrc/hwmmu -c -o $@ $<

$(MON_DIR)/fp_monitor.o: src/fp.cpp src/fp.h src/hwmmu/hwmmu_abi.h | $(MON_DIR)
	$(CXX) -O2 -ffreestanding -fno-stack-protector -fno-exceptions -fno-rtti -fPIE -fno-plt -fvisibility=hidden -msse4.2 -mno-avx -mno-avx2 -mno-red-zone -mstackrealign -fno-asynchronous-unwind-tables -fno-unwind-tables -std=c++17 -Wall -Wextra -DXLT_FP_MONITOR -Isrc -Isrc/hwmmu -c -o $@ $<

$(MON_ELF): $(MON_OBJS) src/hwmmu/monitor.ld | $(MON_DIR)
	$(LD) -T src/hwmmu/monitor.ld -nostdlib -static --no-relax -z max-page-size=0x1000 -o $@ $(MON_OBJS)

$(MON_BIN): $(MON_ELF) | $(MON_DIR)
	$(OBJCOPY) -O binary $< $@

$(MON_BLOB_C): $(MON_BIN) | $(MON_DIR)
	python3 -c 'import sys; d=open(sys.argv[1],"rb").read(); f=open(sys.argv[2],"w"); f.write("const unsigned char xlt_hwmmu_monitor_bin[] = {\n"); [f.write("  "+",".join(str(b) for b in d[i:i+16])+",\n") for i in range(0,len(d),16)]; f.write("};\nconst unsigned int xlt_hwmmu_monitor_bin_len = %d;\n" % len(d)); f.close()' $< $@

$(MON_BLOB_O): $(MON_BLOB_C) | $(MON_DIR)
	$(CC) -O2 -fPIC -c -o $@ $<

# Static engine library consumed by the QEMU accelerator (qemu/patches/qemu-10.2).  Kept
# separate from $(BIN) so a host that only embeds the engine does not need src/main.cpp.
$(LIB): $(LIB_OBJS) | $(BUILD)
	$(AR) rcs $@ $(LIB_OBJS)

$(BIN): $(ALL_OBJS) | $(BUILD)
	$(CXX) $(LLVM_LDFLAGS) -Wl,-rpath,$(LLVM_LIBDIR) -o $@ $(ALL_OBJS) $(LDLIBS)

$(BUILD)/obj/%.o: src/%.cpp | $(BUILD)/obj $(BUILD)/obj/hwmmu
	$(CXX) $(CXXFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/tests/%_test: tests/%_test.cpp $(LIB_OBJS) | $(BUILD)/tests
	$(CXX) $(CXXFLAGS) $(LLVM_LDFLAGS) -Wl,-rpath,$(LLVM_LIBDIR) -o $@ $< $(LIB_OBJS) $(LDLIBS)

test: $(BIN) $(TEST_BINS)
	@bash tests/run_tests.sh

$(BUILD) $(BUILD)/obj $(BUILD)/obj/hwmmu $(BUILD)/tests $(MON_DIR):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)
