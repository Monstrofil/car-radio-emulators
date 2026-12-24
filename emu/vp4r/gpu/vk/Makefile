# Copyright (c) 2026 vp4r project
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The SGX renderer as a library, with an offline replay tool. Without QEMU.
#   make [VULKAN=directory with usr/include/vulkan] && make check
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-missing-field-initializers \
          -ffp-contract=off -MMD $(if $(VULKAN),-isystem $(VULKAN)/usr/include)
BUILD ?= build
USSE = decode program interp reflect spirv
LIB = gpu front texture client worker $(addprefix usse-,$(USSE))
OBJ = $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)))

# only for changes of our own shaders: what it makes is in git
GLSLANG ?= glslangValidator

all: $(BUILD)/sgx-replay $(BUILD)/sgx-vulkan
tests: $(addprefix $(BUILD)/,test-texture test-gpu test-abuse sgx-vulkan)

$(BUILD)/libsgxgpu.a: $(OBJ)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/sgx-replay: $(addprefix $(BUILD)/,replay.o capture.o png.o) \
                     $(BUILD)/libsgxgpu.a
	$(CC) $(LDFLAGS) -o $@ $^ -lz -lm -lpthread

# the process with Vulkan; it is looked for beside the program that needs it
$(BUILD)/sgx-vulkan: $(addprefix $(BUILD)/,server.o vk.o confine.o)
	$(CC) $(LDFLAGS) -o $@ $^ -lm -ldl

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/usse-%.o: ../usse/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

$(BUILD)/test-texture: $(addprefix $(BUILD)/,test-texture.o texture.o front.o)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/test-gpu: $(BUILD)/test-gpu.o $(BUILD)/libsgxgpu.a
	$(CC) $(LDFLAGS) -o $@ $^ -lm -lpthread

$(BUILD)/test-abuse: $(addprefix $(BUILD)/,test-abuse.o confine.o libsgxgpu.a)
	$(CC) $(LDFLAGS) -o $@ $^ -lm -lpthread

$(BUILD)/%.o: tests/%.c | $(BUILD)
	$(CC) $(CFLAGS) -Wno-override-init -c -o $@ $<

# on lavapipe; "make check DEVICE=gpu" for the GPU. The validation layer is
# used if the Vulkan loader finds it.
DEVICE ?= cpu
ROUNDS ?= 2000
check: tests
	$(BUILD)/test-texture
	$(BUILD)/test-gpu $(DEVICE) $(ROUNDS)
	$(BUILD)/test-abuse $(DEVICE)

GLSL = $(GLSLANG) -V --target-env vulkan1.3 -x
# $(call shader,to,from,options)
define shader
	$(GLSL) $(3) -o $(1) $(2)
	sed -i '1i // $(notdir $(2)), compiled by "make shaders"\n// Copyright (c) 2026 vp4r project\n// SPDX-License-Identifier: GPL-2.0-or-later' $(1)
endef
shaders:
	$(call shader,shaders/quad.vert.inc,shaders/quad.vert)
	$(call shader,tests/pass.vert.inc,tests/pass.vert)
	$(call shader,tests/solid.frag.inc,tests/colour.frag)
	$(call shader,tests/blend.frag.inc,tests/colour.frag,-DBLEND)
	$(call shader,tests/texture.frag.inc,tests/colour.frag,-DTEXTURE)
	$(call shader,tests/copy.frag.inc,tests/colour.frag,-DCOPY)
	$(call shader,tests/cube.frag.inc,tests/colour.frag,-DCUBE)

clean:
	rm -rf $(BUILD)

.PHONY: all tests check shaders clean
-include $(wildcard $(BUILD)/*.d)
