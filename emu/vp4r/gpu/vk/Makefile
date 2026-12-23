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

shaders:
	for s in shaders/*.vert; do \
	    $(GLSLANG) -V --target-env vulkan1.3 -x -o $$s.inc $$s || exit 1; done

clean:
	rm -rf $(BUILD)

.PHONY: all shaders clean
-include $(wildcard $(BUILD)/*.d)
