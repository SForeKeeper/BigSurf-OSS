# Build the signed foreground probe and exercise its capture path on each ABI.
OUT ?= ../../../build/hfp-input
FLAGS = -Wall -Wextra -Werror -Werror=unguarded-availability-new -fobjc-arc -fmodules \
        -fmodules-cache-path="$(OUT)/modules"
LIBS = -framework AVFoundation -framework Foundation -framework CoreAudio -framework CoreMedia
SANITIZE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
DOUBLES = -DAudioObjectGetPropertyData=HFPTestGetPropertyData -DAudioObjectSetPropertyData=HFPTestSetPropertyData
SOURCES = HFPInput.m HFPMixer.m
HOST_ARCH := $(shell uname -m)
TEST_ARCHS := $(sort $(HOST_ARCH) x86_64)
# A standalone invocation may inherit a stale shell temp directory.
BUILD_TMP = $(if $(and $(TMPDIR),$(wildcard $(TMPDIR)/.)),$(TMPDIR),$(abspath $(OUT)/tmp))
.DELETE_ON_ERROR:
.PHONY: all test
all: $(OUT)/bigsurf-hfp-input

$(OUT)/tmp:
	mkdir -p "$@"

$(OUT)/bigsurf-hfp-input: main.m $(SOURCES) HFPInput.h Info.plist Makefile | $(OUT)/tmp
	TMPDIR="$(BUILD_TMP)" xcrun clang -target x86_64-apple-macos26 $(FLAGS) -O2 main.m $(SOURCES) $(LIBS) \
	    -Wl,-sectcreate,__TEXT,__info_plist,Info.plist -o "$@"
	codesign --force --sign - --identifier org.bigsurf.hfp-input "$@"
	codesign --verify --strict "$@"

$(OUT)/HFPInputTests-%: HFPInputTests.m $(SOURCES) HFPInput.h Makefile | $(OUT)/tmp
	TMPDIR="$(BUILD_TMP)" xcrun clang -target $*-apple-macos26 $(FLAGS) $(SANITIZE) $(DOUBLES) \
	    HFPInputTests.m $(SOURCES) $(LIBS) -o "$@"

test: $(addprefix $(OUT)/HFPInputTests-,$(TEST_ARCHS))
	@set -e; for abi in $(TEST_ARCHS); do \
	    UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
	    arch -$$abi "$(OUT)/HFPInputTests-$$abi"; \
	done
