# Standalone virtual-pad probe. Builds only; never deploys.
#   PS5_PAYLOAD_SDK=/absolute/path/to/ps5-payload-sdk make -C tools/vpad-probe
PS5_PAYLOAD_SDK ?= ../../.deps/ps5-payload-sdk
SDK := $(abspath $(PS5_PAYLOAD_SDK))
export LLVM_CONFIG ?= $(or $(shell command -v llvm-config),$(abspath ../llvm-config))
PS5_CC := $(SDK)/bin/prospero-clang
HARDEN := -fstack-protector-strong -Wformat -Wformat-security
HOST_CC ?= cc
include ../host-sanitizers.mk
HOST_TEST = $(if $(HOST_SAN),build/host$(HOST_SAN_SUFFIX)/usb-forward-test,usb-forward-test)

.PHONY: all game orphan delete-handle usb audio call restore call-restore service test clean
all: vpad-probe.elf
game: vpad-game-probe.elf
# Both research targets read vpad-probe-mode; absent file keeps the existing sequence.
orphan: vpad-orphan-probe.elf
delete-handle: vpad-delete-handle-probe.elf
usb: vpad-usb-probe.elf
audio: vpad-usb-audio-probe.elf
call: vpad-usb-call-probe.elf
restore: vpad-usb-restore-probe.elf
call-restore: vpad-usb-call-restore-probe.elf
service: controller-audio.elf

vpad-probe.elf vpad-orphan-probe.elf vpad-delete-handle-probe.elf: vpad_probe.c usb_mirror_log.h Makefile
	@echo "  CC    $@"
	@PS5_PAYLOAD_SDK=$(SDK) $(PS5_CC) -std=gnu11 -Wall -Wextra -Werror $(HARDEN) -O2 -o $@ $< -lkernel_sys -lSceUserService

vpad-game-probe.elf: vpad_probe.c usb_mirror_log.h Makefile
	@echo "  CC    $@"
	@PS5_PAYLOAD_SDK=$(SDK) $(PS5_CC) -std=gnu11 -Wall -Wextra -Werror $(HARDEN) -O2 -DPROBE_RESUME_GAME=1 -o $@ $< -lkernel_sys -lSceUserService

# USB variants share the same runtime, IPC, and virtual-input implementation.
USB_SOURCES := vpad_probe.c ../ds5-usb-bridge/ds5_usb.c ../ds5-usb-bridge/ds5_usb_owner.c
USB_HEADERS := usb_mirror_log.h usb_forward.inc usb_forward_report.h usb_call.inc usb_test_tone.h \
	../ds5-usb-bridge/ds5_usb.h ../ds5-usb-bridge/ds5_usb_owner.h ../ds5-usb-bridge/ds5_usb_identity.h ../ds5-usb-bridge/ds5_usb_pcm.h \
	../ds5-usb-bridge/ds5_usb_format.h ../ds5-usb-bridge/pcm_stream.h
USB_TARGETS := vpad-usb-probe.elf vpad-usb-audio-probe.elf vpad-usb-call-probe.elf \
	vpad-usb-restore-probe.elf vpad-usb-call-restore-probe.elf controller-audio.elf
USB_FLAGS := -DPROBE_USB_FORWARD=1

vpad-usb-probe.elf: PROBE_FLAGS := $(USB_FLAGS)
vpad-usb-audio-probe.elf: PROBE_FLAGS := $(USB_FLAGS) -DPROBE_USB_TONE=1
vpad-usb-call-probe.elf: PROBE_FLAGS := $(USB_FLAGS) -DPROBE_USB_CALL=1
vpad-usb-restore-probe.elf: PROBE_FLAGS := $(USB_FLAGS) -DDS5_USB_RESTORE_CONFIG=2
vpad-usb-call-restore-probe.elf: PROBE_FLAGS := $(USB_FLAGS) -DPROBE_USB_CALL=1 -DDS5_USB_RESTORE_CONFIG=2
controller-audio.elf: PROBE_FLAGS := $(USB_FLAGS) -DPROBE_USB_CALL=1 -DPROBE_USB_SERVICE=1 -DDS5_USB_RESTORE_CONFIG=2
vpad-usb-call-probe.elf vpad-usb-call-restore-probe.elf controller-audio.elf: CALL_SOURCE := ../ds5-usb-bridge/pcm_stream.c

$(USB_TARGETS): $(USB_SOURCES) $(USB_HEADERS) ../ds5-usb-bridge/pcm_stream.c Makefile
	@echo "  CC    $@"
	@PS5_PAYLOAD_SDK=$(SDK) $(PS5_CC) -std=gnu11 -Wall -Wextra -Werror $(HARDEN) -O2 $(PROBE_FLAGS) \
		-I../ds5-usb-bridge -o $@ $(USB_SOURCES) $(CALL_SOURCE) -lkernel_sys -lSceUserService -lpthread

test: usb_mirror_log.h test_usb_forward.c ../../tests/usb_owner.c ../ds5-usb-bridge/ds5_usb_owner.c ../ds5-usb-bridge/ds5_usb_owner.h usb_forward_report.h usb_test_tone.h ../ds5-usb-bridge/ds5_usb.h ../ds5-usb-bridge/ds5_usb_pcm.h ../ds5-usb-bridge/ds5_usb_format.h
	@mkdir -p $(dir $(HOST_TEST))
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_LDFLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I../ds5-usb-bridge -o $(HOST_TEST) test_usb_forward.c ../../tests/usb_owner.c ../ds5-usb-bridge/ds5_usb_owner.c -lpthread -lm
	./$(HOST_TEST)

clean:
	rm -f vpad-probe.elf vpad-game-probe.elf vpad-orphan-probe.elf vpad-delete-handle-probe.elf vpad-usb-probe.elf vpad-usb-audio-probe.elf vpad-usb-call-probe.elf vpad-usb-restore-probe.elf vpad-usb-call-restore-probe.elf controller-audio.elf usb-forward-test
