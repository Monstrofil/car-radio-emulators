# The SGX renderer as a library, with an offline replay tool. Without QEMU.
#   make [VULKAN=directory with usr/include/vulkan] && make check
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-missing-field-initializers \
          -ffp-contract=off -MMD $(if $(VULKAN),-isystem $(VULKAN)/usr/include)
BUILD ?= build
USSE = decode program interp reflect spirv
LIB = gpu front texture vk $(addprefix usse-,$(USSE))
OBJ = $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)))

# only for changes of our own shaders: what it makes is in git
GLSLANG ?= glslangValidator

all: $(BUILD)/sgx-replay
tests: $(BUILD)/test-texture $(BUILD)/test-gpu

$(BUILD)/libsgxgpu.a: $(OBJ)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/sgx-replay: $(addprefix $(BUILD)/,replay.o capture.o png.o) \
                     $(BUILD)/libsgxgpu.a
	$(CC) $(LDFLAGS) -o $@ $^ -lz -lm -ldl

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/usse-%.o: ../usse/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

$(BUILD)/test-texture: $(addprefix $(BUILD)/,test-texture.o texture.o front.o)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/test-gpu: $(BUILD)/test-gpu.o $(BUILD)/libsgxgpu.a
	$(CC) $(LDFLAGS) -o $@ $^ -lm -ldl

$(BUILD)/%.o: tests/%.c | $(BUILD)
	$(CC) $(CFLAGS) -Wno-override-init -c -o $@ $<

# on lavapipe; "make check DEVICE=gpu" for the GPU. The validation layer is
# used if the Vulkan loader finds it.
DEVICE ?= cpu
ROUNDS ?= 2000
check: tests
	$(BUILD)/test-texture
	$(BUILD)/test-gpu $(DEVICE) $(ROUNDS)

GLSL = $(GLSLANG) -V --target-env vulkan1.3 -x
shaders:
	$(GLSL) -o shaders/quad.vert.inc shaders/quad.vert
	$(GLSL) -o tests/pass.vert.inc tests/pass.vert
	$(GLSL) -o tests/solid.frag.inc tests/colour.frag
	$(GLSL) -DBLEND -o tests/blend.frag.inc tests/colour.frag
	$(GLSL) -DTEXTURE -o tests/texture.frag.inc tests/colour.frag
	$(GLSL) -DCOPY -o tests/copy.frag.inc tests/colour.frag
	$(GLSL) -DCUBE -o tests/cube.frag.inc tests/colour.frag

clean:
	rm -rf $(BUILD)

.PHONY: all tests check shaders clean
-include $(wildcard $(BUILD)/*.d)
