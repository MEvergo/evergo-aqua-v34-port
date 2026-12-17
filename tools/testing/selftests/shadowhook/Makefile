# SPDX-License-Identifier: GPL-2.0
CC := $(CROSS_COMPILE)gcc
OUTPUT ?= ./
CFLAGS += -O2 -g -std=gnu11 -Wall -Wextra -Werror -fno-pie -fno-omit-frame-pointer
CPPFLAGS += -idirafter ../../../../include/uapi
LDFLAGS += -static -no-pie -pthread
TEST := $(OUTPUT)shadowhook-test

.PHONY: all run_tests clean
all: $(TEST)
$(TEST): shadowhook-test.c shadowhook-test.S shadowhook-test.h ../../../../include/uapi/linux/shadowhook.h
	@mkdir -p $(OUTPUT)
	$(CC) $(CPPFLAGS) $(CFLAGS) shadowhook-test.c shadowhook-test.S $(LDFLAGS) -o $@
run_tests: $(TEST)
	$(TEST)
clean:
	rm -f $(TEST)
