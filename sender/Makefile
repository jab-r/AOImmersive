# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# ravenna-tx for Linux. Needs g++ and libflac-dev, libasound2-dev for
# --input and libavahi-client-dev to announce the streams over Bonjour;
# without those two it builds too. The Mac version is built
# by ../mac/build.sh from the same src/.
CC       ?= cc
CXX      ?= c++
WARN     := -Wall -Wextra -Wpedantic
CFLAGS   ?= -O2
CXXFLAGS ?= -O2
PREFIX   ?= /usr/local

BUILD := build
RX    := ../receiver/src
ALAC  := ../third_party/alac
DEFS  := -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Isrc -Ilinux -I$(RX) -MMD -MP
C     := $(CC) $(CFLAGS) $(WARN) -std=c11 $(DEFS)
CPP   := $(CXX) $(CXXFLAGS) $(WARN) -std=c++17 -pthread $(DEFS)

# ALSA= builds without sound cards.
ALSA ?= $(wildcard /usr/include/alsa/asoundlib.h)
ifneq ($(strip $(ALSA)),)
INPUT := $(BUILD)/alsa_input-alsa.o
INPUT_LIBS := -lasound
PLAY := $(BUILD)/ravenna-play
else
INPUT := $(BUILD)/alsa_input-none.o
endif

# AVAHI= builds without announcing the streams over Bonjour.
AVAHI ?= $(wildcard /usr/include/avahi-client/client.h)
ifneq ($(strip $(AVAHI)),)
DNSSD := $(BUILD)/dnssd-avahi.o
DNSSD_LIBS := -lavahi-client -lavahi-common
else
DNSSD := $(BUILD)/dnssd-none.o
endif

# The processing of the sound, room correction and the rendering for
# headphones, comes from the Convolver project, if it is checked out beside
# this one. CONVOLVER= builds without, CONVOLVER=DIR finds it elsewhere.
CONVOLVER ?= $(wildcard ../../Convolver)
ifneq ($(strip $(CONVOLVER)),)
ifeq ($(wildcard $(CONVOLVER)/src/headphones.hpp),)
$(error $(CONVOLVER) is older than this sender needs, it has no src/headphones.hpp: update it, or build with CONVOLVER=)
endif
FIR_DIR := $(abspath $(BUILD))/convolver
FIR_LIB := $(FIR_DIR)/libconvolver.a
CORRECT := $(BUILD)/correct-fir.o $(BUILD)/binaural-fir.o $(FIR_LIB)
CORRECT_TEST := correct_test-fir
else
CORRECT := $(BUILD)/correct-none.o $(BUILD)/binaural-none.o
CORRECT_TEST := correct_test-none
endif

# Convolver renders for headphones with the Open Audio Renderer, which is its
# submodule third_party/oar. Convolver's Makefile has it built, by the
# renderer's own build, which needs cmake 3.28, a compiler for C++20 and, the
# first time, the network for what it depends on.
# OAR= builds without, OAR=DIR takes another checkout of the renderer.
ifeq ($(strip $(CONVOLVER)),)
override OAR :=
else ifeq ($(origin OAR),undefined)
OAR := $(if $(wildcard $(CONVOLVER)/third_party/oar/include/oar.h),$(CONVOLVER)/third_party/oar)
ifeq ($(OAR),)
$(info no renderer in $(CONVOLVER)/third_party/oar, so no headphones: git -C $(CONVOLVER) submodule update --init third_party/oar)
endif
endif
ifneq ($(strip $(OAR)),)
OAR_DIR := $(abspath $(BUILD))/oar
OAR_LIB := $(OAR_DIR)/liboar.a
# It is some sixty libraries, which need each other in no one order.
OAR_LIBS := -Wl,--start-group $$(find $(OAR_DIR) -name '*.a') -Wl,--end-group
endif
LIBS  := -lFLAC $(OAR_LIBS) -lm -pthread

CORE  := $(addprefix $(BUILD)/,audio_file.o arriving.o dsd_file.o m4a.o ptp_track.o rtp_out.o rtp.o unicast.o discover.o mix.o player.o speakers.o) \
         $(addprefix $(BUILD)/alac/,ALACDecoder.o ALACBitUtilities.o EndianPortable.o ag_dec.o dp_dec.o matrix_dec.o) \
         $(CORRECT) $(OAR_LIB)
TESTS := $(addprefix $(BUILD)/,ptp-track-test audio-file-test dsd-file-test speakers-test mix-test correct-test binaural-test dop-test live-test play-queue-test find-card-test announce-test)
TOOLS := $(addprefix $(BUILD)/,audio-dump rtp-check clock-shim.so)

vpath %.c   src linux test $(RX)
vpath %.cpp src linux test

.PHONY: all check check-stream check-receiver check-input check-phase check-player check-network check-dac install clean FORCE
all: $(BUILD)/ravenna-tx $(PLAY)

# What the web player (player/) plays files with; it needs a sound card.
FILES := $(addprefix $(BUILD)/,audio_file.o arriving.o dsd_file.o m4a.o) \
         $(addprefix $(BUILD)/alac/,ALACDecoder.o ALACBitUtilities.o EndianPortable.o ag_dec.o dp_dec.o matrix_dec.o)
$(BUILD)/ravenna-play: $(BUILD)/ravenna_play.o $(FILES)
	$(CXX) $(LDFLAGS) $^ -o $@ -lFLAC -lasound -lm

$(BUILD)/ravenna-tx: $(CORE) $(BUILD)/tx.o $(BUILD)/unicast_server.o $(BUILD)/live.o $(BUILD)/play_queue.o $(BUILD)/host_time_linux.o \
                     $(BUILD)/ravenna_tx.o $(BUILD)/announce.o $(DNSSD) $(INPUT)
	$(CXX) $(LDFLAGS) $^ -o $@ $(LIBS) $(INPUT_LIBS) $(DNSSD_LIBS)

$(BUILD)/ptp-track-test: $(BUILD)/ptp_track_test.o $(CORE)
$(BUILD)/audio-file-test: $(BUILD)/audio_file_test.o $(CORE)
$(BUILD)/dsd-file-test: $(BUILD)/dsd_file_test.o $(CORE)
$(BUILD)/speakers-test: $(BUILD)/speakers_test.o $(CORE)
$(BUILD)/mix-test: $(BUILD)/mix_test.o $(CORE)
$(BUILD)/correct-test: $(BUILD)/$(CORRECT_TEST).o $(CORE)
$(BUILD)/binaural-test: $(BUILD)/binaural_test.o $(CORE)
$(BUILD)/find-card-test: $(BUILD)/find_card_test.o $(BUILD)/find_card.o $(BUILD)/unicast_server.o $(BUILD)/host_time_linux.o $(CORE)
$(BUILD)/dop-test: $(BUILD)/dop_test.o
$(BUILD)/live-test: $(BUILD)/live_test.o $(BUILD)/live.o $(BUILD)/host_time_linux.o $(CORE)
$(BUILD)/play-queue-test: $(BUILD)/play_queue_test.o $(BUILD)/play_queue.o $(BUILD)/live.o $(BUILD)/host_time_linux.o $(CORE)
$(BUILD)/announce-test: $(BUILD)/announce_test.o $(BUILD)/announce.o $(BUILD)/dnssd-none.o $(CORE)
$(BUILD)/audio-dump: $(BUILD)/audio_dump.o $(CORE)
$(BUILD)/rtp-check: $(BUILD)/rtp_check.o
$(TESTS) $(BUILD)/audio-dump:
	$(CXX) $(LDFLAGS) $^ -o $@ $(LIBS)
$(BUILD)/rtp-check:    # also used alone, on a receiving machine
	$(CC) $(LDFLAGS) $^ -o $@ -lm

$(BUILD)/card-play: test/card_play.c | $(BUILD)
	$(C) $< -o $@ -lasound

$(BUILD)/clock-shim.so: test/clock_shim.c test/test_clock.h | $(BUILD)
	$(C) -shared -fPIC $< -o $@ -ldl -lm

# Named apart, so that changing CONVOLVER, ALSA or AVAHI rebuilds them.
$(BUILD)/%-alsa.o: %.cpp | $(BUILD)
	$(CPP) -DHAVE_ALSA -c $< -o $@
$(BUILD)/%-avahi.o: %.cpp | $(BUILD)
	$(CPP) -DHAVE_AVAHI -c $< -o $@
$(BUILD)/%-fir.o: %.cpp | $(BUILD)
	$(CPP) -DHAVE_CONVOLVER -I$(CONVOLVER)/src -c $< -o $@
$(BUILD)/%-none.o: %.cpp | $(BUILD)
	$(CPP) -c $< -o $@
$(FIR_LIB): FORCE
	$(MAKE) -C $(CONVOLVER) BUILD=$(FIR_DIR) OAR=$(abspath $(OAR)) $@
ifneq ($(strip $(OAR)),)
# How the renderer is built is Convolver's to know; where it goes is ours.
$(OAR_LIB): FORCE
	$(MAKE) -C $(CONVOLVER) OAR=$(abspath $(OAR)) OAR_DIR=$(OAR_DIR) renderer
endif
FORCE:

# Apple's decoder, as it came: without our warnings.
$(BUILD)/alac/%.o: $(ALAC)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -w -DTARGET_RT_LITTLE_ENDIAN=1 -c $< -o $@
$(BUILD)/alac/%.o: $(ALAC)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -w -DTARGET_RT_LITTLE_ENDIAN=1 -c $< -o $@

$(BUILD)/m4a.o: m4a.cpp | $(BUILD)
	$(CPP) -isystem $(ALAC) -c $< -o $@
$(BUILD)/%.o: %.c | $(BUILD)
	$(C) -c $< -o $@
$(BUILD)/%.o: %.cpp | $(BUILD)
	$(CPP) -c $< -o $@

# No network needed.
check: $(TESTS) all
	$(BUILD)/ptp-track-test
	$(BUILD)/audio-file-test
	$(BUILD)/dsd-file-test
	$(BUILD)/speakers-test
	$(BUILD)/mix-test rooms/example.conf
	$(BUILD)/correct-test
	$(BUILD)/binaural-test
	$(BUILD)/dop-test
	$(BUILD)/live-test
	$(BUILD)/play-queue-test
	$(BUILD)/find-card-test
	$(BUILD)/announce-test
	@# Every option a card's service starts it with is taken, up to looking for the card.
	@if [ -x $(BUILD)/ravenna-tx ] && $(BUILD)/ravenna-tx --help 2>&1 | grep -q -e '--input'; then \
	    $(BUILD)/ravenna-tx --iface lo --input no-such-card --layout stereo --unicast 2>&1 \
	        | grep -q 'no sound card no-such-card' \
	        && echo "options-test: ALL PASS" || { echo "options-test: FAIL: ravenna-tx does not take a card's options"; exit 1; }; fi

# Real streams on this machine, every sample compared; no PTP needed.
check-stream: $(BUILD)/ravenna-tx $(TOOLS)
	test/ttl0_test.sh
	test/linux_stream_test.sh
ifneq ($(strip $(OAR)),)
	HEADPHONES=ambient test/linux_stream_test.sh
	test/headphones_file_test.sh
endif

# The sender into ../receiver's ravenna-rx, recording instead of playing.
# Also needs libasound2-dev.
check-receiver: $(BUILD)/ravenna-tx $(TOOLS)
	$(MAKE) -C ../receiver
	test/receiver_test.sh
	test/rate_test.sh
	$(MAKE) -C ../receiver build/fake-dac.so build/dop-tool
	test/one_dac_test.sh
	test/auto_dsd_test.sh
	test/format_test.sh

# What aplay plays into the loopback card. Needs the card of
# install-tx.sh and sox; stop ravenna-tx and whatever else uses the card first.
check-input: $(BUILD)/ravenna-tx $(BUILD)/card-play $(TOOLS)
	$(MAKE) -C ../receiver all build/fake-dac.so build/dop-tool
	test/input_test.sh
	test/dsd_input_test.sh

# The web player, with the sound going into a file. Needs python3.
check-player: $(PLAY)
	../player/test/player_test.py
	../player/test/upnp_test.py

# The network checking tool, against logs and packets whose figures are known.
check-network:
	../tools/test/network_check_test.py

# The tool that measures recordings of DACs, against recordings made here.
check-dac:
	../tools/test/dac_check_test.py

# Several receivers against each other, one behind a pretend Wi-Fi link. As root.
check-phase: $(BUILD)/ravenna-tx
	$(MAKE) -C ../receiver all build/fake-dac.so build/phase-tool
	test/phase_test.sh

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(BUILD)/ravenna-tx $(PLAY) $(DESTDIR)$(PREFIX)/bin/

$(BUILD):
	@mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

-include $(wildcard $(BUILD)/*.d)
