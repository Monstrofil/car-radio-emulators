# The USSE library and its tools, without QEMU.   make && make check
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-missing-field-initializers -MMD
BUILD ?= build
LIB = decode program disasm
vpath %.c . tools tests

all: $(BUILD)/usse-programs

$(BUILD)/usse-programs: $(addprefix $(BUILD)/,$(addsuffix .o,$(LIB)) programs.o capture.o)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: all clean check
-include $(wildcard $(BUILD)/*.d)
