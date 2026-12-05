# The wireless Go Live helper (dcord-capture.elf). Build-only: run on arlp-pc; nothing here
# sends anything to a console. SPDX GPL-3.0-only (see LICENSE and README.md).
#   make all                       build/dcord-capture.elf (PS5_PAYLOAD_SDK=<sdk>)
#   make test CC=clang             host lifecycle/recovery tests (fake transport, loopback socket)
PS5_PAYLOAD_SDK ?= ../.deps/ps5-payload-sdk
SDK := $(abspath $(PS5_PAYLOAD_SDK))
CC_PS5 := $(SDK)/bin/prospero-clang
export LLVM_CONFIG
include ../tools/host-sanitizers.mk
HOST_BUILD = build/host$(HOST_SAN_SUFFIX)
# Preserve the original host output paths when no mode is selected.
ifeq ($(HOST_SAN),)
HOST_BUILD = build
endif
HARDEN := -fstack-protector-strong -Wformat -Wformat-security
CFLAGS := -std=gnu11 -Wall -Wextra -Werror $(HARDEN) -I../src -Isrc

.PHONY: all test clean
all: build/dcord-capture.elf

build/dcord-capture.elf: src/helper.c src/inject.c src/inject_broker.c src/inject_broker.h src/h264_timing.c src/h264_timing.h src/inject.h src/inject_broker.h ../src/capture_proto.h
	@mkdir -p build
	$(CC_PS5) $(CFLAGS) -O2 -DSL_PS5 -MM -MP -MT $@ src/helper.c src/inject.c src/inject_broker.c src/h264_timing.c > $@.d.tmp && mv $@.d.tmp $@.d
	$(CC_PS5) $(CFLAGS) -O2 -DSL_PS5 -o $@ src/helper.c src/inject.c src/inject_broker.c src/h264_timing.c

$(HOST_BUILD)/helper-test: tests/helper_test.c src/helper.c src/inject_broker.c src/h264_timing.c src/h264_timing.h src/inject.h src/inject_broker.h ../src/capture_proto.h
	@mkdir -p $(@D)
	$(CC) $(HOST_CFLAGS) $(CFLAGS) -g -O1 $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -pthread -MM -MP -MT $@ tests/helper_test.c src/h264_timing.c src/inject_broker.c > $@.d.tmp && mv $@.d.tmp $@.d
	$(CC) $(HOST_CFLAGS) $(CFLAGS) $(HOST_LDFLAGS) -g -O1 $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -pthread -o $@ tests/helper_test.c src/h264_timing.c src/inject_broker.c

$(HOST_BUILD)/h264-test: tests/h264_test.c src/h264_timing.c src/h264_timing.h ../tests/data/capture-1080p60-headers.h264
	@mkdir -p $(@D)
	$(CC) $(HOST_CFLAGS) $(CFLAGS) -g -O1 $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -MM -MP -MT $@ tests/h264_test.c src/h264_timing.c > $@.d.tmp && mv $@.d.tmp $@.d
	$(CC) $(HOST_CFLAGS) $(CFLAGS) $(HOST_LDFLAGS) -g -O1 $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -o $@ tests/h264_test.c src/h264_timing.c

$(HOST_BUILD)/inject-test: tests/inject_test.c src/inject.c src/inject.h src/inject_broker.c src/inject_broker.h $(wildcard tests/fake/*/*.h)
	@mkdir -p $(@D)
	$(CC) -MMD -MP -MF $@.d -MT $@ $(HOST_CFLAGS) $(CFLAGS) $(HOST_LDFLAGS) -Itests/fake -g -O1 $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -o $@ tests/inject_test.c

test: $(HOST_BUILD)/helper-test $(HOST_BUILD)/h264-test $(HOST_BUILD)/inject-test
	./$(HOST_BUILD)/helper-test
	./$(HOST_BUILD)/h264-test
	./$(HOST_BUILD)/inject-test

clean:
	rm -rf build

.PHONY: analyze-console
analyze-console:
	@set -e; for source in src/helper.c src/inject.c src/inject_broker.c src/h264_timing.c; do \
		PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CC_PS5) --analyze \
			$(filter-out -Werror,$(CFLAGS)) -DSL_PS5 -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text "$$source"; \
		PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CC_PS5) -fsyntax-only \
			$(filter-out -Werror,$(CFLAGS)) -DSL_PS5 -Wconversion -Wshadow -fno-color-diagnostics "$$source"; \
	done

# Each multi-source depfile names the final output for every translation unit.
-include $(wildcard build/*.d build/host*/*.d)
