# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Wpedantic -std=c11 -D_GNU_SOURCE
PREFIX  ?= /usr/local

BUILD    := build
INCLUDES := -Isrc
CORE     := src/asrc.c src/sync_servo.c src/rtp.c src/dsd_sync.c src/clock_si5345.c src/clock_imxpll.c src/join.c \
            src/rx_clock.c src/unicast.c src/dac_pos.c src/rate_find.c src/copies.c src/discover.c src/conceal.c src/dop_dacs.c
HDRS     := src/asrc.h src/sync_servo.h src/rtp.h src/dsd_sync.h src/clock_si5345.h src/clock_imxpll.h src/join.h \
            src/rx_clock.h src/unicast.h src/dac_pos.h src/rate_find.h src/copies.h src/discover.h src/conceal.h src/dop_dacs.h

# The sound card: ALSA on Linux (libasound2-dev), CoreAudio on macOS.
ifeq ($(shell uname -s),Darwin)
DAC      := src/dac_coreaudio.c
DAC_LIBS := -framework CoreAudio -framework CoreFoundation
else
DAC      := src/dac_alsa.c
DAC_LIBS := -lasound
endif

.PHONY: all check check-stream install clean
all: $(BUILD)/ravenna-rx $(BUILD)/ravenna-endpoints

# Lists the receivers on this network.
$(BUILD)/ravenna-endpoints: src/ravenna_endpoints.c src/discover.c src/discover.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) src/ravenna_endpoints.c src/discover.c -o $@ -pthread

$(BUILD)/ravenna-rx: src/ravenna_rx.c src/rx_socket.c src/rx_socket.h src/find_card.c src/find_card.h $(DAC) src/dac.h $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) src/ravenna_rx.c src/rx_socket.c src/find_card.c $(DAC) $(CORE) -o $@ $(DAC_LIBS) -lm -pthread

# The tests are portable C and need no audio hardware; they also build and
# run on macOS. sync-bench and dsd-bench reproduce the figures in docs/receiver.md.
$(BUILD)/sync-bench: test/sync_bench.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/sync_bench.c src/asrc.c src/sync_servo.c -o $@ -lm

$(BUILD)/rtp-ts-test: test/rtp_ts_test.c src/rtp.c src/rtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/rtp_ts_test.c src/rtp.c -o $@

$(BUILD)/dsd-bench: test/dsd_bench.c test/dsd_measure.h $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/dsd_bench.c src/dsd_sync.c src/asrc.c -o $@ -lm

$(BUILD)/si5345-test: test/si5345_test.c src/clock_si5345.c src/clock_si5345.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/si5345_test.c src/clock_si5345.c -o $@ -lm

$(BUILD)/imxpll-test: test/imxpll_test.c src/clock_imxpll.c src/clock_imxpll.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/imxpll_test.c src/clock_imxpll.c -o $@ -lm

$(BUILD)/copies-test: test/copies_test.c src/copies.c src/copies.h src/rtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/copies_test.c src/copies.c -o $@

$(BUILD)/join-test: test/join_test.c src/join.c src/join.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/join_test.c src/join.c -o $@

$(BUILD)/conceal-test: test/conceal_test.c src/conceal.c src/conceal.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/conceal_test.c src/conceal.c -o $@ -lm

$(BUILD)/watch-test: test/watch_test.c src/discover.c src/discover.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/watch_test.c src/discover.c -o $@ -pthread

$(BUILD)/find-card-test: test/find_card_test.c src/find_card.c src/find_card.h src/discover.c src/discover.h src/unicast.c src/unicast.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/find_card_test.c src/find_card.c src/discover.c src/unicast.c -o $@ -pthread

$(BUILD)/clock-test: test/clock_test.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/clock_test.c src/rx_clock.c src/unicast.c src/rtp.c -o $@ -lm

$(BUILD)/dac-pos-test: test/dac_pos_test.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/dac_pos_test.c src/dac_pos.c src/sync_servo.c -o $@ -lm

$(BUILD)/rate-find-test: test/rate_find_test.c src/rate_find.c src/rate_find.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/rate_find_test.c src/rate_find.c -o $@ -lm

$(BUILD)/dop-test: test/dop_test.c $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/dop_test.c src/dsd_sync.c src/asrc.c src/dop_dacs.c -o $@ -lm

# What the CoreAudio back end gives a DAC when its queue is empty. Its I/O
# function is called with no device: macOS only, no sound.
ifeq ($(shell uname -s),Darwin)
DAC_TEST := $(BUILD)/dac-idle-test
$(BUILD)/dac-idle-test: test/dac_idle_test.c src/dac_coreaudio.c src/dac.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/dac_idle_test.c -o $@ $(DAC_LIBS) -lm
endif

$(BUILD)/dop-tool: test/dop_tool.c src/dsd_wire.h | $(BUILD)
	$(CC) $(CFLAGS) test/dop_tool.c -o $@

$(BUILD)/phase-tool: test/phase_tool.c | $(BUILD)
	$(CC) $(CFLAGS) test/phase_tool.c -o $@ -lm

$(BUILD)/fake-dac.so: test/fake_dac.c | $(BUILD)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -shared -fPIC test/fake_dac.c -o $@ -lm

$(BUILD)/stream-tool: test/stream_tool.c src/rtp.c src/rtp.h | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/stream_tool.c src/rtp.c -o $@

# The whole receiver against real streams, recording instead of playing.
# Linux only; needs no audio hardware and no PTP.
check-stream: $(BUILD)/ravenna-rx $(BUILD)/stream-tool
	test/stream_test.sh

# An experiment kept for the record; see docs/receiver.md, "What was tried".
$(BUILD)/dsd-passthru-bench: test/dsd_passthru_bench.c test/dsd_measure.h $(CORE) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) test/dsd_passthru_bench.c src/dsd_sync.c src/asrc.c -o $@ -lm

check: $(BUILD)/sync-bench $(BUILD)/rtp-ts-test $(BUILD)/dsd-bench $(BUILD)/si5345-test $(BUILD)/join-test $(BUILD)/copies-test $(BUILD)/clock-test $(BUILD)/conceal-test $(BUILD)/watch-test $(BUILD)/find-card-test \
       $(BUILD)/dac-pos-test $(BUILD)/rate-find-test $(BUILD)/imxpll-test $(BUILD)/dop-test $(DAC_TEST)
	$(BUILD)/rtp-ts-test
	$(BUILD)/join-test
	$(BUILD)/copies-test
	$(BUILD)/clock-test
	$(BUILD)/conceal-test
	$(BUILD)/watch-test
	$(BUILD)/find-card-test
	$(BUILD)/dac-pos-test
	$(BUILD)/rate-find-test
	$(BUILD)/dop-test
	$(DAC_TEST)
	$(BUILD)/si5345-test
	$(BUILD)/imxpll-test
	$(BUILD)/sync-bench
	$(BUILD)/dsd-bench

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(BUILD)/ravenna-rx $(BUILD)/ravenna-endpoints $(DESTDIR)$(PREFIX)/bin/

$(BUILD):
	@mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)
