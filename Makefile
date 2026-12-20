# Makefile for COSPAS-SARSAT 406 MHz Decoder
# Support FGB (1G) BPSK et SGB (2G) DSSS/OQPSK
# MIT - voir le fichier LICENSE a la racine du depot.

CC = gcc
.DEFAULT_GOAL := all
# Local builds are tuned for this CPU; published binaries use ARCH_FLAGS=
# (see the dist target) so that they run on any CPU of the architecture.
ARCH_FLAGS ?= -march=native
CFLAGS = -Wall -Wextra -O2 $(ARCH_FLAGS) -g -Iinclude
LDFLAGS = -lm
LDFLAGS_DSSS = -lm -fopenmp -lgomp -lfftw3f

# Receivers built into dec406_scan and dec406_ring: each one whose header is
# installed. Force one off with e.g. make HAVE_AIRSPY=0.
find_header = $(firstword $(wildcard /usr/include/$(1) /usr/local/include/$(1)))
HAVE_RTLSDR ?= $(if $(call find_header,rtl-sdr.h),1,0)
HAVE_AIRSPY ?= $(if $(call find_header,libairspy/airspy.h),1,0)
HAVE_PLUTO  ?= $(if $(call find_header,iio.h),1,0)
HAVE_HACKRF ?= $(if $(call find_header,libhackrf/hackrf.h),1,0)

BACKEND_SRCS =
BACKEND_DEFS =
BACKEND_LIBS =
BACKEND_NAMES =
ifeq ($(HAVE_RTLSDR),1)
BACKEND_SRCS += $(SRC_DIR)/backend_rtlsdr.c
BACKEND_DEFS += -DHAVE_RTLSDR
BACKEND_LIBS += -lrtlsdr
BACKEND_NAMES += RTL-SDR
endif
ifeq ($(HAVE_AIRSPY),1)
BACKEND_SRCS += $(SRC_DIR)/backend_airspy.c
BACKEND_DEFS += -DHAVE_AIRSPY
BACKEND_LIBS += -lairspy
BACKEND_NAMES += Airspy
endif
ifeq ($(HAVE_PLUTO),1)
BACKEND_SRCS += $(SRC_DIR)/backend_pluto.c
BACKEND_DEFS += -DHAVE_PLUTO
BACKEND_LIBS += -liio
BACKEND_NAMES += PlutoSDR
endif
ifeq ($(HAVE_HACKRF),1)
BACKEND_SRCS += $(SRC_DIR)/backend_hackrf.c
BACKEND_DEFS += -DHAVE_HACKRF
BACKEND_LIBS += -lhackrf
BACKEND_NAMES += HackRF
endif

# Directories
SRC_DIR = src
INC_DIR = include
BUILD_DIR = build
UTILS_DIR = utils

# Rebuild everything when the compiler, its flags or the receiver set change
# (e.g. make HAVE_AIRSPY=0, ARCH_FLAGS=): the stamp is rewritten only then.
BUILD_CONFIG = $(CC) | $(CFLAGS) | $(BACKEND_DEFS) | $(BACKEND_LIBS)
CONFIG_STAMP = $(BUILD_DIR)/.build-config
$(shell mkdir -p $(BUILD_DIR) && \
    { printf '%s\n' '$(BUILD_CONFIG)' | cmp -s - $(CONFIG_STAMP) || \
      printf '%s\n' '$(BUILD_CONFIG)' > $(CONFIG_STAMP); })

# Executables
TARGETS = \
	$(BUILD_DIR)/dec406_hex \
	$(BUILD_DIR)/dec406_audio \
	$(BUILD_DIR)/dec406_iq \
	$(BUILD_DIR)/dec406_fgb_iq \
	$(BUILD_DIR)/dec406_dsss_test \
	$(BUILD_DIR)/dec406_scan \
	$(BUILD_DIR)/reset_usb

ifneq ($(wildcard $(UTILS_DIR)/generate_2g_hex.c),)
TARGETS += $(BUILD_DIR)/generate_2g_hex
endif

.PHONY: all clean check_deps help demo-real-sgb dist

$(addprefix $(BUILD_DIR)/,dec406_hex dec406_audio dec406_iq dec406_fgb_iq dec406_dsss_test \
    test_acq_lag sgb_epl_diag dec406_scan dec406_scan_rtlsdr dec406_scan_airspy \
    generate_2g_hex reset_usb dec406_ring): $(CONFIG_STAMP)

# Portable binaries and their archive: build-dist/dec406-<version>-linux-<arch>.tar.gz
DIST_DIR = build-dist
DIST_BINS = dec406_scan dec406_iq dec406_fgb_iq dec406_hex
DIST_VERSION = $(shell git describe --tags --always --dirty 2>/dev/null || echo unknown)
DIST_ARCH = $(shell uname -m)
DIST_NAME = dec406-$(DIST_VERSION)-linux-$(DIST_ARCH)

dist:
	rm -rf $(DIST_DIR)
	$(MAKE) --no-print-directory BUILD_DIR=$(DIST_DIR) ARCH_FLAGS= $(addprefix $(DIST_DIR)/,$(DIST_BINS))
	@if [ "$(DIST_ARCH)" = x86_64 ]; then for b in $(DIST_BINS); do \
	    if objdump -d --no-show-raw-insn $(DIST_DIR)/$$b | \
	       grep -qE '\s(vzero(upper|all)|v[a-z0-9]+\s.*%[xyz]mm|kmov[bwdq]\s)|%[yz]mm|%k[0-7]'; then \
	        echo "ERROR: AVX instructions in $$b, not a portable build"; exit 1; fi; \
	    done; fi
	mkdir -p $(DIST_DIR)/$(DIST_NAME)
	cp $(addprefix $(DIST_DIR)/,$(DIST_BINS)) $(DIST_DIR)/$(DIST_NAME)/
	strip $(addprefix $(DIST_DIR)/$(DIST_NAME)/,$(DIST_BINS))
	cp LICENSE docs/json_events.schema.json $(DIST_DIR)/$(DIST_NAME)/
	{ cat packaging/README-binaries.txt; echo; \
	  echo "version   : $(DIST_VERSION)"; \
	  echo "receivers : $(strip $(BACKEND_NAMES))"; \
	  echo "built on  : $$(. /etc/os-release && echo $$PRETTY_NAME), $$(ldd --version | head -1)"; \
	} > $(DIST_DIR)/$(DIST_NAME)/README.txt
	tar czf $(DIST_DIR)/$(DIST_NAME).tar.gz -C $(DIST_DIR) $(DIST_NAME)
	cd $(DIST_DIR) && sha256sum $(DIST_NAME).tar.gz > $(DIST_NAME).tar.gz.sha256
	@echo "Built: $(DIST_DIR)/$(DIST_NAME).tar.gz"


all: check_deps $(TARGETS)

demo-real-sgb:
	sh scripts/demo_real_sgb.sh

# Check dependencies
check_deps:
	@echo "Checking dependencies..."
	@which $(CC) > /dev/null || (echo "ERROR: gcc not found" && exit 1)
	@echo "All basic dependencies OK"
	@pkg-config --exists fftw3f 2>/dev/null || echo "WARNING: libfftw3f-dev not installed. DSSS programs will fail to link."

# ============================================================================
# FGB (1G) BPSK Programs
# ============================================================================

# dec406_hex - Decode from hex string
$(BUILD_DIR)/dec406_hex: $(SRC_DIR)/dec406_hex.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)
	@echo "Built: $@"

# dec406_audio - Decode from audio (WAV file or stdin)
$(BUILD_DIR)/dec406_audio: $(SRC_DIR)/main_audio.c $(SRC_DIR)/audio_capture.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)
	@echo "Built: $@"

# ============================================================================
# SGB (2G) DSSS/OQPSK Programs
# ============================================================================

# Pure-C DSSS demodulator sources
DSSS_SRCS = \
	$(SRC_DIR)/dsss_demod.c \
	$(SRC_DIR)/rrc_filter.c \
	$(SRC_DIR)/symbol_sync.c \
	$(SRC_DIR)/costas4.c \
	$(SRC_DIR)/despread.c \
	$(SRC_DIR)/freq_acq.c \
	$(SRC_DIR)/sgb_recover.c \

# dec406_iq - Decode 2G from IQ file (pure-C DSSS chain)
$(BUILD_DIR)/dec406_iq: $(SRC_DIR)/main_iq.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c $(DSSS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)
	@echo "Built: $@"

# dec406_fgb_iq - Decode 1G from IQ file (offline counterpart of the scanner)
$(BUILD_DIR)/dec406_fgb_iq: $(SRC_DIR)/main_fgb_iq.c $(SRC_DIR)/fgb_iq_demod.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS) -lfftw3f
	@echo "Built: $@"

# dec406_dsss_test - Test DSSS demodulator
$(BUILD_DIR)/dec406_dsss_test: $(SRC_DIR)/test_dsss_main.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c $(DSSS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)
	@echo "Built: $@"

# test_acq_lag - Monte-Carlo validation of the acquisition lag-search cap
$(BUILD_DIR)/test_acq_lag: $(UTILS_DIR)/test_acq_lag.c $(SRC_DIR)/freq_acq.c $(SRC_DIR)/despread.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm -lfftw3f
	@echo "Built: $@"

# sgb_epl_diag - Offline SGB preamble EPL/Prompt diagnostics for cf32 windows
$(BUILD_DIR)/sgb_epl_diag: $(UTILS_DIR)/sgb_epl_diag.c $(SRC_DIR)/freq_acq.c $(SRC_DIR)/despread.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) -lm -lfftw3f
	@echo "Built: $@"

# ============================================================================
# Real-time scanner (unified FGB + SGB)
# ============================================================================

# Common scanner sources
SCANNER_SRCS = \
	$(SRC_DIR)/scanner.c \
	$(SRC_DIR)/dec406.c \
	$(SRC_DIR)/dec406_v1g.c \
	$(SRC_DIR)/dec406_v2g.c \
	$(SRC_DIR)/display_utils.c \
	$(SRC_DIR)/fgb_iq_demod.c \
	$(SRC_DIR)/scan_alert.c \
	$(SRC_DIR)/json_out.c \
	$(SRC_DIR)/compat.c \
	$(DSSS_SRCS)

# dec406_scan - Unified scanner with auto hardware detection (Airspy → RTL-SDR → PlutoSDR)
$(BUILD_DIR)/dec406_scan: $(SRC_DIR)/main_scan_unified.c $(BACKEND_SRCS) $(SCANNER_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(if $(strip $(BACKEND_SRCS)),,$(error no SDR library found: install librtlsdr-dev, libairspy-dev, libiio-dev or libhackrf-dev))
	$(CC) $(CFLAGS) $(BACKEND_DEFS) -o $@ $(SRC_DIR)/main_scan_unified.c $(BACKEND_SRCS) $(SCANNER_SRCS) $(LDFLAGS) -lpthread $(BACKEND_LIBS)
	@echo "Built: $@ ($(strip $(BACKEND_NAMES)))"

# dec406_scan_rtlsdr - RTL-SDR only (legacy standalone)
$(BUILD_DIR)/dec406_scan_rtlsdr: $(SRC_DIR)/main_scan.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c $(SRC_DIR)/audio_capture.c $(SRC_DIR)/fgb_iq_demod.c $(SRC_DIR)/scan_alert.c $(DSSS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS) -lpthread -lrtlsdr
	@echo "Built: $@"

# dec406_scan_airspy - Airspy only (legacy standalone)
$(BUILD_DIR)/dec406_scan_airspy: $(SRC_DIR)/main_scan_airspy.c $(SRC_DIR)/dec406.c $(SRC_DIR)/dec406_v1g.c $(SRC_DIR)/dec406_v2g.c $(SRC_DIR)/display_utils.c $(SRC_DIR)/audio_capture.c $(SRC_DIR)/fgb_iq_demod.c $(SRC_DIR)/scan_alert.c $(DSSS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS) -lpthread -lairspy
	@echo "Built: $@"

# ============================================================================
# Utility Programs
# ============================================================================

# generate_2g_hex - Generate 2G test frame in hex
$(BUILD_DIR)/generate_2g_hex: $(UTILS_DIR)/generate_2g_hex.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)
	@echo "Built: $@"

# reset_usb - USB device reset utility (for scan406.pl)
$(BUILD_DIR)/reset_usb: $(UTILS_DIR)/reset_usb.c
	@mkdir -p $(BUILD_DIR)
	$(CC) -o $@ $(filter %.c,$^)
	@echo "Built: $@"

# ============================================================================
# Maintenance
# ============================================================================

clean:
	rm -rf $(BUILD_DIR)/* $(DIST_DIR)
	@echo "Cleaned build artifacts"

# Install dependencies (Debian/Ubuntu)
install-deps:
	@echo "Installing dependencies..."
	sudo apt-get update
	sudo apt-get install -y build-essential libfftw3-dev pkg-config
	@echo "Dependencies installed"

# Help
help:
	@echo "COSPAS-SARSAT 406 MHz Decoder Makefile"
	@echo "======================================="
	@echo ""
	@echo "Targets:"
	@echo "  all              - Build all executables (default)"
	@echo "  clean            - Remove build artifacts"
	@echo "  check_deps       - Check if dependencies are installed"
	@echo "  install-deps     - Install required dependencies (requires sudo)"
	@echo "  dist             - Portable binaries and archive in build-dist/"
	@echo "  help             - Show this help message"
	@echo "  demo-real-sgb    - Download and decode a published real SGB IQ recording"
	@echo ""
	@echo "Executables:"
	@echo "  dec406_hex       - FGB decoder from hex string"
	@echo "  dec406_audio     - FGB decoder from audio (WAV/stdin)"
	@echo "  dec406_iq        - SGB decoder from IQ file (pure-C DSSS chain)"
	@echo "  dec406_dsss_test - Test DSSS demodulator"
	@echo "  dec406_scan      - Real-time FGB+SGB band scanner (rtl_sdr)"
	@echo "  generate_2g_hex  - Generate 2G test frame"
	@echo ""
	@echo "Usage examples:"
	@echo "  make                                    # Build all"
	@echo "  make clean                              # Clean build"
	@echo "  ./build/dec406_hex 1AD050B7D8A06F     # Decode hex FGB"
	@echo "  ./build/dec406_audio capture.wav        # Decode WAV FGB"
	@echo "  ./build/dec406_iq file.iq               # Decode SGB from IQ"
	@echo "  ./build/generate_2g_hex                 # Generate 2G frame"
	@echo ""

# dec406_ring - Triggered downlink recorder (SDR-agnostic, no decoding)
$(BUILD_DIR)/dec406_ring: $(SRC_DIR)/main_ring.c $(BACKEND_SRCS) $(SCANNER_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(if $(strip $(BACKEND_SRCS)),,$(error no SDR library found: install librtlsdr-dev, libairspy-dev, libiio-dev or libhackrf-dev))
	$(CC) $(CFLAGS) $(BACKEND_DEFS) -o $@ $(SRC_DIR)/main_ring.c $(BACKEND_SRCS) $(SCANNER_SRCS) $(LDFLAGS) -lpthread $(BACKEND_LIBS)
	@echo "Built: $@ (SDR-agnostic recorder)"
