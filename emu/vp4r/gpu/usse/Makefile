# The USSE library and its tools, without QEMU.   make && make check
#
# Copyright (c) 2026 vp4r project
# SPDX-License-Identifier: GPL-2.0-or-later

CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-missing-field-initializers \
          -ffp-contract=off -MMD
BUILD ?= build
LIB = decode program disasm interp reflect spirv
vpath %.c . tools tests

# where vulkan/vulkan.h and libvulkan.so are, if the system has none
VULKAN ?=
VULKAN_CFLAGS = $(if $(VULKAN),-I$(VULKAN)/usr/include)
VULKAN_LIBS = $(if $(VULKAN),-L$(VULKAN)/usr/lib/x86_64-linux-gnu) -lvulkan

all: $(BUILD)/usse-programs
tests: $(addprefix $(BUILD)/usse-,fuzz formats random draw replay)

$(BUILD)/usse-fuzz: tests/fuzz.c $(addsuffix .c,$(LIB)) isa.h usse.h table.h numeric.h | $(BUILD)
	$(CC) $(filter-out -MMD,$(CFLAGS)) -O1 -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -o $@ $(filter %.c,$^) -lm

$(BUILD)/usse-formats: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) formats.o)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(BUILD)/usse-random: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) random.o vk.o)
	$(CC) $(LDFLAGS) -o $@ $^ $(VULKAN_LIBS) -lm

$(BUILD)/usse-replay: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) replay.o vk.o capture.o front.o)
	$(CC) $(LDFLAGS) -o $@ $^ $(VULKAN_LIBS) -lm

$(BUILD)/usse-draw: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) draw.o vk.o)
	$(CC) $(LDFLAGS) -o $@ $^ $(VULKAN_LIBS) -lm

$(addprefix $(BUILD)/,vk.o random.o draw.o replay.o): CFLAGS += $(VULKAN_CFLAGS)

$(BUILD)/usse-programs: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) programs.o capture.o)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(BUILD)/front.o: ../vk/front.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

# choose a device: make check VK_ICD_FILENAMES=...; CASES per format
CASES ?= 10
SEED ?= 1
check: tests
	mkdir -p $(BUILD)/modules
	$(BUILD)/usse-formats
	$(BUILD)/usse-fuzz 100000 $(SEED) $(BUILD)/modules
	$(BUILD)/usse-random -s $(SEED) -n $(CASES) -o $(BUILD)/modules
	$(BUILD)/usse-draw -o $(BUILD)/modules
	for m in $(BUILD)/modules/*.spv; do \
	    spirv-val --target-env vulkan1.1 $$m || exit 1; done

clean:
	rm -rf $(BUILD)

.PHONY: all tests clean check
-include $(wildcard $(BUILD)/*.d)
