# Makefile - C11 rewrite of the kt toolchain.
#
# Objects are built under build/ from src/*.c. The three executables are linked
# in build/ (build/kt, build/kt-mcp, build/kt-hooks) and then copied into
# tools/ so `make` installs the C implementations in place. Each binary is
# linked from its own main object (src/kt_main.c, src/kt_mcp_main.c,
# src/kt_hooks_main.c) plus every non-main translation unit, and is built as
# soon as its main source appears.

CC = gcc
CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -Wall -Wextra -O2 -Isrc
LDFLAGS = -lm -ldl

BUILD_DIR := build
SRC_DIR := src

SRCS := $(wildcard $(SRC_DIR)/*.c)
OBJS := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

# Translation units that supply main(). They are excluded from the shared core
# so each executable links exactly one entry point.
MAIN_OBJS := $(BUILD_DIR)/kt_main.o $(BUILD_DIR)/kt_mcp_main.o $(BUILD_DIR)/kt_hooks_main.o
CORE_OBJS := $(filter-out $(MAIN_OBJS),$(OBJS))

BINARIES :=
STAGED :=
ifneq ($(wildcard $(SRC_DIR)/kt_main.c),)
BINARIES += $(BUILD_DIR)/kt
STAGED += tools/kt
endif
ifneq ($(wildcard $(SRC_DIR)/kt_mcp_main.c),)
BINARIES += $(BUILD_DIR)/kt-mcp
STAGED += tools/kt-mcp
endif
ifneq ($(wildcard $(SRC_DIR)/kt_hooks_main.c),)
BINARIES += $(BUILD_DIR)/kt-hooks
STAGED += tools/kt-hooks
endif

.DEFAULT_GOAL := all
.PHONY: all clean check stage FORCE
.DELETE_ON_ERROR:

all: $(STAGED)

# Copy each built executable into tools/, preserving the executable bit. FORCE
# keeps the copy current even when a checkout restores a tracked tools/ file
# with a newer timestamp than the freshly linked binary.
tools/kt: $(BUILD_DIR)/kt FORCE
	cp -f $< $@ && chmod 755 $@

tools/kt-mcp: $(BUILD_DIR)/kt-mcp FORCE
	cp -f $< $@ && chmod 755 $@

tools/kt-hooks: $(BUILD_DIR)/kt-hooks FORCE
	cp -f $< $@ && chmod 755 $@

FORCE:

stage: $(STAGED)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/kt: $(BUILD_DIR)/kt_main.o $(CORE_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/kt-mcp: $(BUILD_DIR)/kt_mcp_main.o $(CORE_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/kt-hooks: $(BUILD_DIR)/kt_hooks_main.o $(CORE_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

# Parse-only compile of every translation unit, useful in CI before mains exist.
check:
	$(CC) $(CFLAGS) -fsyntax-only $(SRCS)

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
