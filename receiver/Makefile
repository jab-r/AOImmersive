CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Wpedantic -std=c11 -D_GNU_SOURCE
PREFIX  ?= /usr/local

BUILD    := build
INCLUDES := -Isrc
CORE     := src/asrc.c src/sync_servo.c src/rtp.c
HDRS     := src/asrc.h src/sync_servo.h src/rtp.h

.PHONY: all check install clean
all: $(BUILD)/ravenna-rx

# The receiver itself needs Linux and libasound2-dev.
$(BUILD)/ravenna-rx: src/ravenna_rx.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) src/ravenna_rx.c $(CORE) -o $@ -lasound -lm

# The tests are portable C and need no audio hardware; they also build and
# run on macOS. sync-bench reproduces the figures in docs/receiver.md.
$(BUILD)/sync-bench: test/sync_bench.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/sync_bench.c src/asrc.c src/sync_servo.c -o $@ -lm

$(BUILD)/rtp-ts-test: test/rtp_ts_test.c src/rtp.c src/rtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/rtp_ts_test.c src/rtp.c -o $@

check: $(BUILD)/sync-bench $(BUILD)/rtp-ts-test
	$(BUILD)/rtp-ts-test
	$(BUILD)/sync-bench

install: $(BUILD)/ravenna-rx
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(BUILD)/ravenna-rx $(DESTDIR)$(PREFIX)/bin/ravenna-rx

$(BUILD):
	@mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)
