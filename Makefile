# Dcord
#
#   make deps                     fetch pinned SDK + sources into .deps/
#   make                          build/dcord.elf (payload)
#   make deploy PS5_HOST=<ip>     stop the running copy, send the new one to elfldr
#   make stop PS5_HOST=<ip>       stop the running copy
#   control API: 127.0.0.1:9041 for the app (CORE_LAN=1: the LAN too, for make stop)
#   make host                     build/host/ps5-discord (runs on Linux, token in ./token)
#   make test                     host self-checks
#   make test HOST_SAN=1          ASan/UBSan/LSan (HOST_SAN=thread for TSan)
#   make dave                     build libdave (DAVE E2EE) into .deps/dave with tools/dave/build.sh (run on arlp-pc)
#   make ffmpeg                   build FFmpeg's AAC decoder (AirPods mic) into .deps/ffmpeg with tools/ffmpeg/build.sh

PS5_HOST ?=
ELFLDR_PORT ?= 9021
# The console's FTP server: make stop reads the core key (src/core_key.h) through it.
PS5_FTP ?= anonymous:codex@$(PS5_HOST):2121
# The trust store built in: curl's extract of Mozilla's roots, pinned in tools/deps.sh.
CA_PEM := .deps/cacert-2026-10-20.pem
HOST_CC ?= cc
HOST_BUILD = build/host$(HOST_SAN_SUFFIX)

SDK := .deps/ps5-payload-sdk
MBED := .deps/src/mbedtls-3.6.4
ZLIB := .deps/src/zlib-1.3.2
CJSON := .deps/src/cJSON-1.7.18
QRGEN := .deps/src/QR-Code-generator-1.8.0/c
SQLITE := .deps/src/sqlite-amalgamation-3500400
OPUS := .deps/src/opus-1.6.1
# Opus, fixed-point C only (no asm, no float API). The source lists come from the tarball.
-include $(OPUS)/celt_sources.mk $(OPUS)/silk_sources.mk $(OPUS)/opus_sources.mk
OPUS_SRC := $(addprefix $(OPUS)/,$(CELT_SOURCES) $(SILK_SOURCES) $(SILK_SOURCES_FIXED) $(OPUS_SOURCES))
OPUS_FLAGS := -DOPUS_BUILD -DFIXED_POINT=1 -DDISABLE_FLOAT_API -DVAR_ARRAYS '-DPACKAGE_VERSION="1.6.1"'
OPUS_INCLUDES := -I$(OPUS)/include -I$(OPUS)/celt -I$(OPUS)/silk -I$(OPUS)/silk/fixed

DS5 := tools/ds5-usb-bridge
APP_SRC := src/main.c src/data_paths.c src/log.c src/status.c src/web.c src/chat.c src/gateway.c src/remote_auth.c src/browser_auth.c src/browser_storage.c src/http.c src/props.c src/ws.c src/tls.c src/zstream.c src/ratelimit.c \
	src/core_key.c src/app_path.c src/voice.c src/voice_proto.c src/voice_audio.c src/controller_voice.c src/broadcast.c src/capture_bc.c src/golive_opus.c src/rp_pair.c src/console_user.c src/prefs.c src/notify.c src/stream.c src/playing.c src/update.c src/update_verify.c src/update_zip.c src/resample.c src/overlay.c src/png_circle.c $(DS5)/pcm_stream.c
# Go Live (console only): a loopback Remote Play session (vendored chiaki-ng,
# third_party/README.md) and the DualSense USB runtime from tools/ds5-usb-bridge.
CHIAKI := third_party/chiaki-ng
CHIAKI_SRC := $(wildcard $(CHIAKI)/src/*.c) $(CHIAKI)/src/remote/rudp.c $(CHIAKI)/src/remote/rudpsendbuffer.c \
	$(CHIAKI)/gen/takion.pb.c $(addprefix third_party/nanopb/,pb_common.c pb_encode.c pb_decode.c) \
	$(wildcard third_party/gf-complete/src/*.c) $(wildcard third_party/jerasure/src/*.c)
PS5_ONLY_SRC = $(CHIAKI_SRC) $(DS5)/ds5_usb.c $(DS5)/ds5_usb_owner.c $(SBC_SRC)
# The Bluetooth headset (console only): BlueV's stack (third_party/bluev, C++) and ours (src/bt).
BLUEV := third_party/bluev
BLUEV_CXX := $(shell find $(BLUEV)/src/core $(BLUEV)/src/platform -name '*.cpp' | sort) $(wildcard src/bt/*.cpp)
SBC_SRC := $(addprefix $(BLUEV)/third_party/sbc/sbc/,sbc.c sbc_primitives.c sbc_primitives_mmx.c sbc_primitives_sse.c)
HEADSET_INC := -I$(BLUEV)/src -I$(BLUEV)/third_party/sbc/sbc -Isrc
ZLIB_SRC := $(addprefix $(ZLIB)/,adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c)
DEP_SRC = $(wildcard $(MBED)/library/*.c) $(ZLIB_SRC) $(CJSON)/cJSON.c $(QRGEN)/qrcodegen.c $(SQLITE)/sqlite3.c $(OPUS_SRC)
INCLUDES := -Isrc -I$(MBED)/include -I$(ZLIB) -I$(CJSON) -I$(QRGEN) -I$(SQLITE) $(OPUS_INCLUDES) -I$(DS5) \
	-I$(CHIAKI)/include -I$(CHIAKI)/src -I$(CHIAKI)/gen -Ithird_party/nanopb -Ithird_party/gf-complete/include \
	-Ithird_party/jerasure/include
# chiaki-ng: mbedTLS backend, nanopb's C99 asserts, and mbedTLS 3 struct fields by name.
CHIAKI_FLAGS := -DCHIAKI_LIB_ENABLE_MBEDTLS -DPB_C99_STATIC_ASSERT -DMBEDTLS_ALLOW_PRIVATE_ACCESS
SQLITE_FLAGS := -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_TEMP_STORE=3 -DSQLITE_MAX_MMAP_SIZE=0

PS5_CC := $(SDK)/bin/prospero-clang
PS5_CXX := $(SDK)/bin/prospero-clang++

# libdave (DAVE E2EE) from `make dave`: real when its libraries are there, else dave_stub.c.
DAVE_OUT := .deps/dave
DAVE_PS5 := $(DAVE_OUT)/install/ps5
DAVE_HOST := $(DAVE_OUT)/install/host
DAVE_LIBS := libdave.a libmlspp.a libmls_ds.a libhpke.a libtls_syntax.a libbytes.a libcrypto.a
ifneq ($(wildcard $(DAVE_PS5)/lib/libdave.a),)
PS5_DAVE_INC := -I$(DAVE_PS5)/include
PS5_DAVE_LINK := -Wl,--start-group $(addprefix $(DAVE_PS5)/lib/,$(DAVE_LIBS)) -Wl,--end-group -lc++ -lc++abi -lunwind
PS5_DAVE_SRC :=
else
$(warning libdave for the PS5 is missing in $(DAVE_PS5): building the no-DAVE stub (run `make dave`))
PS5_DAVE_INC := -Isrc/dave_fallback
PS5_DAVE_LINK :=
PS5_DAVE_SRC := src/dave_stub.c
endif
ifneq ($(wildcard $(DAVE_HOST)/lib/libdave.a),)
HOST_DAVE_INC := -I$(DAVE_HOST)/include
HOST_DAVE_LINK := -Wl,--start-group $(addprefix $(DAVE_HOST)/lib/,$(DAVE_LIBS)) -Wl,--end-group -lstdc++ -lm
HOST_DAVE_SRC :=
HOST_DAVE_TEST = $(HOST_BUILD)/dave-test
else
$(warning libdave for the host is missing in $(DAVE_HOST): building the no-DAVE stub (run `make dave`))
HOST_DAVE_INC := -Isrc/dave_fallback
HOST_DAVE_LINK :=
HOST_DAVE_SRC := src/dave_stub.c
HOST_DAVE_TEST :=
endif
# FFmpeg's AAC decoder (the AirPods mic) from `make ffmpeg`; without it the AirPods play but
# their mic does not decode.
FFMPEG_PS5 := .deps/ffmpeg/install/ps5
ifneq ($(and $(wildcard $(FFMPEG_PS5)/lib/libavcodec.a),$(wildcard $(FFMPEG_PS5)/lib/libavutil.a)),)
FFMPEG_FLAGS := -DHAVE_FFMPEG -I$(FFMPEG_PS5)/include
FFMPEG_LINK := $(FFMPEG_PS5)/lib/libavcodec.a $(FFMPEG_PS5)/lib/libavutil.a
FFMPEG_ENABLED := 1
else
FFMPEG_ENABLED := 0
$(warning FFmpeg for the PS5 is missing in $(FFMPEG_PS5): the AirPods mic will not decode (run `make ffmpeg`))
endif
# Hardening: the SDK's libkernel has __stack_chk_fail; its libc has no _chk functions, so
# no _FORTIFY_SOURCE. Defined before PS5_CXXFLAGS so immediate expansion picks it up.
HARDEN := -fstack-protector-strong -Wformat=2 -Wformat-security
PS5_CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -fno-strict-aliasing $(HARDEN) $(HEADSET_INC) $(INCLUDES) \
	$(PS5_DAVE_INC) $(FFMPEG_FLAGS)
# The SDK wrappers find LLVM through llvm-config; use the system one if present.
export LLVM_CONFIG ?= $(or $(shell command -v llvm-config),$(abspath tools/llvm-config))
PS5_CFLAGS := -std=gnu11 -O2 -Wall -Wextra $(HARDEN) $(INCLUDES) $(OPUS_FLAGS) $(PS5_DAVE_INC) -D__unix__ $(CHIAKI_FLAGS) \
	'-DMBEDTLS_USER_CONFIG_FILE="platform/mbedtls_config_ps5.h"' $(SQLITE_FLAGS)
HOST_CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra $(HARDEN) $(INCLUDES) $(OPUS_FLAGS) $(HOST_DAVE_INC) $(SQLITE_FLAGS) \
	'-DMBEDTLS_USER_CONFIG_FILE="platform/mbedtls_config_core.h"'
include tools/host-sanitizers.mk

# build/build_config.h, rewritten only when it changes (so the files using it rebuild then):
# - CORE_VERSION: VERSION, or VERSION-dev+g<commit> unless RELEASE=1 (GIT_COMMIT where the
#   tree is no checkout, as on the build PC);
# - CORE_LAN: the core answers only the app on the console; CORE_LAN=1 (development: make
#   stop, the deploy's restart) also lets the LAN read /api/state and POST /api/quit (with the key).
VERSION := $(shell cat VERSION)
GIT_COMMIT ?= $(or $(shell git rev-parse --short HEAD 2>/dev/null),unknown)
CORE_VERSION := $(if $(RELEASE),$(VERSION),$(VERSION)-dev+g$(GIT_COMMIT))
CORE_LAN ?= 0
PS5_CFLAGS += -Ibuild
HOST_CFLAGS += -Ibuild

PS5_OBJ = $(patsubst %.c,build/ps5/%.o,$(APP_SRC) $(PS5_ONLY_SRC) $(PS5_DAVE_SRC) src/platform/entropy_ps5.c build/ca_bundle.c $(DEP_SRC)) \
	$(patsubst %.cpp,build/ps5/%.o,$(BLUEV_CXX) src/usb_headset.cpp)
HOST_OBJ = $(patsubst %.c,$(HOST_BUILD)/%.o,$(APP_SRC) src/headset_stub.c src/usb_headset_stub.c $(HOST_DAVE_SRC) build/ca_bundle.c $(DEP_SRC))

.PHONY: all deps dave ffmpeg host test deploy stop clean release capture capture-test controller-audio-test FORCE
.DEFAULT_GOAL := all

build/build_config.h: FORCE
	@mkdir -p $(@D)
	@printf '#define CORE_VERSION "%s"\n#define CORE_LAN %s\n' '$(CORE_VERSION)' '$(CORE_LAN)' > $@.new
	@cmp -s $@.new $@ && rm $@.new || mv $@.new $@
build/ps5/src/main.o build/ps5/src/status.o build/ps5/src/web.o $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/status.o \
	$(HOST_BUILD)/src/web.o: build/build_config.h
build/ffmpeg_config.h: FORCE
	@mkdir -p $(@D)
	@printf '#define BUILD_HAVE_FFMPEG %s\n/* %s */\n' '$(FFMPEG_ENABLED)' '$(FFMPEG_FLAGS)' > $@.new
	@cmp -s $@.new $@ && rm $@.new || mv $@.new $@
$(patsubst %.cpp,build/ps5/%.o,$(wildcard src/bt/*.cpp)): build/ffmpeg_config.h

# The files of a GitHub release (ROADMAP.md), from a clean tree: the core built for release
# (no LAN, no -dev), the self-checks, the app with that core inside, and their checksums.
release:
	@test -f $(DAVE_PS5)/lib/libdave.a || { echo "release: libdave is missing (voice would fail with 4017): run make dave first"; exit 1; }
	@test "$(FFMPEG_ENABLED)" = 1 && test -f $(FFMPEG_PS5)/lib/libavcodec.a && test -f $(FFMPEG_PS5)/lib/libavutil.a || { echo "release: FFmpeg is missing (no AirPods mic): run make ffmpeg first"; exit 1; }
	@test -f .deps/firmware/rtl8761bu_fw.bin || { echo "release: the adapter firmware is missing: run make deps first"; exit 1; }
	$(MAKE) clean
	$(MAKE) RELEASE=1 CORE_LAN=0 all
	$(MAKE) test
	$(MAKE) -C overlay clean
	$(MAKE) -C overlay PS5_PAYLOAD_SDK=$(abspath $(SDK)) all
	$(MAKE) -C overlay test
	cd app && RELEASE=1 $(MAKE)
	rm -rf dist && mkdir -p dist
	cp build/dcord.elf dist/dcord-core-v$(VERSION).elf
	cp app/dist/PPSA99072.zip dist/dcord-app-v$(VERSION).zip
	cd dist && sha256sum dcord-* > SHA256SUMS && cat SHA256SUMS
all: build/dcord.elf capture

capture:
	$(MAKE) -C capture PS5_PAYLOAD_SDK=$(abspath $(SDK))

capture-test:
	$(MAKE) -C capture test CC=$(HOST_CC)

deps:
	@bash tools/deps.sh

# FFmpeg's AAC decoder for the PS5 (once per machine).
ffmpeg:
	@bash tools/ffmpeg/build.sh $(abspath $(SDK)) $(abspath .deps/ffmpeg)

# Builds OpenSSL, mlspp and libdave for both targets (slow; once per machine).
dave:
	@bash tools/dave/build.sh $(abspath $(SDK)) $(abspath $(DAVE_OUT)) all

$(CA_PEM):
	@echo "$@ is missing: run make deps"; exit 1

build/ca_bundle.c: $(CA_PEM) tools/embed.py
	@mkdir -p $(@D)
	@python3 tools/embed.py $< $@ ca_bundle_pem

build/dcord.elf: $(PS5_OBJ) $(FFMPEG_LINK) build/ffmpeg_config.h
	@echo "  LD    $@"
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CXX) -nostdlib++ -o $@ $(PS5_OBJ) $(PS5_DAVE_LINK) $(FFMPEG_LINK) -lc++ -lc++abi -lunwind \
		-lkernel_sys -lpthread -lSceSystemService -lSceUserService -lSceAudioOut

build/ps5/%.o: %.c
	@mkdir -p $(@D)
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CC) $(if $(filter .deps/% third_party/%,$<),-w) $(PS5_CFLAGS) -MMD -MP -c $< -o $@

build/ps5/%.o: %.cpp
	@mkdir -p $(@D)
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CXX) $(if $(filter third_party/%,$<),-w) $(PS5_CXXFLAGS) -MMD -MP -c $< -o $@

# libsbc is built unmodified with BlueV's settings (SIMD paths, no run-time CPU probe).
$(patsubst %.c,build/ps5/%.o,$(SBC_SRC)): PS5_CFLAGS += -include $(BLUEV)/src/compat/config.h

host: $(HOST_BUILD)/ps5-discord
$(HOST_BUILD)/ps5-discord: $(HOST_OBJ)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/%.o: %.c
	@mkdir -p $(@D)
	@$(HOST_CC) $(if $(filter .deps/%,$<),-w) $(HOST_CFLAGS) $(if $(filter src/% tests/%,$<),-Werror) -MMD -MP -c $< -o $@

test: $(HOST_BUILD)/console-user-test $(HOST_BUILD)/core-key-path-test $(HOST_BUILD)/app-path-test $(HOST_BUILD)/login-error-test $(HOST_BUILD)/tls-resolver-test $(HOST_BUILD)/bt-radio-test $(HOST_BUILD)/bt-storage-test $(HOST_BUILD)/aacp-decoder-test $(HOST_BUILD)/bt-session-test $(HOST_BUILD)/overlay-launch-test $(HOST_BUILD)/app-mic-owner-test $(HOST_BUILD)/sce-module-test $(HOST_BUILD)/mic-owner-test $(HOST_BUILD)/relay-mic-test $(HOST_BUILD)/png-decode-test $(HOST_BUILD)/sdp-server-test $(HOST_BUILD)/data-logs-test $(HOST_BUILD)/aacp-control-test $(HOST_BUILD)/selftest $(HOST_BUILD)/overlay-account-test $(HOST_BUILD)/controller-holds-test \
		$(HOST_BUILD)/browser-storage-test $(HOST_BUILD)/remote-auth-test $(HOST_BUILD)/client-read-state-test $(HOST_BUILD)/client-core-connection-test $(HOST_BUILD)/client-num-test $(HOST_BUILD)/gif-frames-test \
		$(HOST_BUILD)/audio-settings-test $(HOST_BUILD)/call-audio-test $(HOST_BUILD)/bt-bounds-test $(HOST_BUILD)/crash-hook-test $(HOST_BUILD)/release-test $(HOST_BUILD)/usb-headset-rescue-test $(HOST_BUILD)/client-core-launch-test $(HOST_BUILD)/app-overlay-prompt-test \
		$(HOST_BUILD)/uac-review-test $(HOST_BUILD)/pcm-clients-test $(HOST_BUILD)/pcm-engine-test $(HOST_BUILD)/controller-prefs-test $(HOST_BUILD)/usb-owner-test $(HOST_BUILD)/headset-volume-test \
		$(HOST_BUILD)/mic-agc-test $(HOST_BUILD)/bt-profile-test $(HOST_BUILD)/resample-test $(HOST_BUILD)/usb-headset-test $(HOST_BUILD)/usb-headset-driver-test $(HOST_BUILD)/call-mix-test $(HOST_BUILD)/uac-desc-test $(HOST_BUILD)/ds5-usb-test \
		$(HOST_BUILD)/web-test $(HOST_BUILD)/ws-http-test $(HOST_BUILD)/gateway-test $(HOST_BUILD)/update-test $(HOST_DAVE_TEST) $(HOST_BUILD)/golive-opus-test $(HOST_BUILD)/game-audio-test $(HOST_BUILD)/game-audio-tsan-test \
		$(HOST_BUILD)/capture-test $(HOST_BUILD)/capture-io-test $(HOST_BUILD)/stream-test $(HOST_BUILD)/client-session-test $(HOST_BUILD)/ime-reset-test $(HOST_BUILD)/chat-actions-test capture-test controller-audio-test
	./$(HOST_BUILD)/console-user-test
	./$(HOST_BUILD)/pad-user-test
	./$(HOST_BUILD)/tls-resolver-test
	./$(HOST_BUILD)/controller-holds-test
	./$(HOST_BUILD)/app-mic-owner-test
	./$(HOST_BUILD)/sce-module-test
	./$(HOST_BUILD)/mic-owner-test
	./$(HOST_BUILD)/relay-mic-test
	./$(HOST_BUILD)/crash-hook-test
	./$(HOST_BUILD)/release-test
	./$(HOST_BUILD)/usb-headset-rescue-test
	./$(HOST_BUILD)/uac-review-test
	./$(HOST_BUILD)/bt-radio-test
	./$(HOST_BUILD)/bt-storage-test
	./$(HOST_BUILD)/aacp-decoder-test
	./$(HOST_BUILD)/bt-session-test
	./$(HOST_BUILD)/bt-bounds-test
	./$(HOST_BUILD)/png-decode-test
	./$(HOST_BUILD)/sdp-server-test
	./$(HOST_BUILD)/data-logs-test
	./$(HOST_BUILD)/core-key-path-test
	./$(HOST_BUILD)/app-path-test
	./$(HOST_BUILD)/login-error-test
	./$(HOST_BUILD)/selftest
	./$(HOST_BUILD)/overlay-account-test
	./$(HOST_BUILD)/overlay-launch-test
	./$(HOST_BUILD)/pcm-clients-test
	./$(HOST_BUILD)/headset-volume-test
	./$(HOST_BUILD)/mic-agc-test
	./$(HOST_BUILD)/aacp-control-test
	./$(HOST_BUILD)/bt-profile-test
	./$(HOST_BUILD)/resample-test
	./$(HOST_BUILD)/usb-headset-test
	./$(HOST_BUILD)/usb-headset-driver-test
	./$(HOST_BUILD)/call-mix-test
	./$(HOST_BUILD)/uac-desc-test
	./$(HOST_BUILD)/pcm-engine-test
	./$(HOST_BUILD)/usb-owner-test
	./$(HOST_BUILD)/controller-prefs-test
	./$(HOST_BUILD)/golive-opus-test
	./$(HOST_BUILD)/game-audio-test
	./$(HOST_BUILD)/game-audio-tsan-test
	./$(HOST_BUILD)/capture-test
	./$(HOST_BUILD)/capture-io-test
	./$(HOST_BUILD)/stream-test
	./$(HOST_BUILD)/ds5-usb-test
	./$(HOST_BUILD)/web-test
	./$(HOST_BUILD)/ws-http-test
	./$(HOST_BUILD)/gateway-test
	./$(HOST_BUILD)/update-test
	python3 tests/native_bootstrap.py
	./$(HOST_BUILD)/remote-auth-test
	./$(HOST_BUILD)/browser-storage-test
	./$(HOST_BUILD)/client-read-state-test
	./$(HOST_BUILD)/client-core-connection-test
	./$(HOST_BUILD)/client-core-launch-test
	./$(HOST_BUILD)/client-num-test
	./$(HOST_BUILD)/client-session-test
	./$(HOST_BUILD)/ime-reset-test
	./$(HOST_BUILD)/gif-frames-test
	./$(HOST_BUILD)/audio-settings-test
	./$(HOST_BUILD)/call-audio-test
	./$(HOST_BUILD)/app-overlay-prompt-test
	./$(HOST_BUILD)/chat-actions-test
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/dave-test)

# Controller audio: ownership, preference persistence, and physical-input forwarding.
controller-audio-test:
	$(MAKE) -C tools/vpad-probe test HOST_CC="$(HOST_CC)"

test: $(HOST_BUILD)/pad-user-test

$(HOST_BUILD)/pad-user-test: tests/pad_user.cpp app/src/platform/ps5/pad.cpp app/src/platform/ps5/pad.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_SAN_FLAGS) -std=c++20 -Wall -Wextra -Werror -g -Iapp/src -o $@ $< $(HOST_LDFLAGS)

# Exclusive native microphone ownership, without console hardware.
$(HOST_BUILD)/app-mic-owner-test: tests/app_mic_owner.cpp app/src/platform/ps5/voice_audio.cpp app/src/platform/ps5/voice_audio.hpp app/src/platform/ps5/sce_module.hpp app/src/platform/ps5/system.hpp app/src/audio/stream_ring.hpp src/voice_relay.h src/mic_owner.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_SAN_FLAGS) -std=c++17 -Wall -Wextra -Werror -g -Iapp/src -pthread -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/sce-module-test: tests/sce_module.cpp app/src/platform/ps5/sce_module.cpp app/src/platform/ps5/sce_module.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Werror -g -Iapp/src -pthread -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/ws-http-test: tests/ws_http.c src/tls.c src/tls.h src/ws.c src/ws.h src/http.c src/http.h src/props.h src/log.h src/platform/mbedtls_config_core.h $(HOST_BUILD)/build/ca_bundle.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(wildcard $(MBED)/library/*.c))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ tests/ws_http.c $(HOST_BUILD)/build/ca_bundle.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(wildcard $(MBED)/library/*.c)) -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/mic-owner-test: tests/mic_owner.c src/mic_owner.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/relay-mic-test: overlay/tests/relay.cpp overlay/src/core/relay_worker.inc overlay/src/core/relay_audio.hpp overlay/src/core/hook_diagnostics.hpp overlay/src/core/protocol.hpp src/voice_relay.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_SAN_FLAGS) -std=c++20 -Wall -Wextra -Werror -Wno-misleading-indentation -g -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/tls-resolver-test: tests/tls_resolver.c src/tls_resolver.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -pthread -o $@ $< $(HOST_LDFLAGS)

# PNG and SDP parser regressions, isolated from console and networking code.
$(HOST_BUILD)/png-decode-test: tests/png_decode.c src/png_circle.c src/png_circle.h tests/data/png-r0-4.bin app/assets/overlay/avatar_none.png $(patsubst %.c,$(HOST_BUILD)/%.o,$(ZLIB_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(ZLIB) -o $@ $< $(patsubst %.c,$(HOST_BUILD)/%.o,$(ZLIB_SRC)) -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/sdp-server-test: tests/sdp_server.cpp $(BLUEV)/src/core/bluetooth/sdp_server.cpp $(BLUEV)/src/core/bluetooth/sdp_server.hpp $(BLUEV)/src/core/bytes.hpp $(BLUEV)/src/core/ports/log.hpp tests/data/sdp-r0-6.bin
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(BLUEV)/src -o $@ $< $(HOST_LDFLAGS)

# Startup migration and log handling, isolated from console and networking code.
$(HOST_BUILD)/data-logs-test: tests/data_logs.c tests/data_paths_fs.c src/data_paths.c src/data_paths.h src/data_path_errors.h src/log.c src/log.h src/status.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_LDFLAGS) $(HOST_SAN_FLAGS) -std=gnu11 -g -O1 -Wall -Wextra -Werror -pthread -I$(CJSON) tests/data_logs.c tests/data_paths_fs.c src/data_paths.c -o $@ \
		$(foreach call,link linkat lstat fstatat mkdir mkdirat fchmodat symlinkat readlinkat open openat unlink unlinkat rmdir rename renameat fsync,-Wl,--wrap=$(call))

$(HOST_BUILD)/usb-owner-test: tests/usb_owner.c $(DS5)/ds5_usb_owner.c $(DS5)/ds5_usb_owner.h $(DS5)/ds5_usb.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -DUSB_OWNER_TEST_MAIN -I$(DS5) -o $@ tests/usb_owner.c $(DS5)/ds5_usb_owner.c $(HOST_LDFLAGS)

$(HOST_BUILD)/pcm-clients-test: tests/pcm_clients.c tests/socket_deadline.h src/pcm_clients.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/headset-volume-test: tests/headset_volume.c src/headset_volume.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/mic-agc-test: tests/mic_agc.c src/mic_agc.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/bt-profile-test: tests/bt_profile.c src/bt/profile.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

# Bluetooth parser regressions use real SBC sizing and inert stack ports.
BT_BOUNDS_SUPPORT := $(addprefix $(BLUEV)/src/core/bluetooth/,address.cpp names.cpp device_filter.cpp l2cap_reassembler.cpp sdp_server.cpp)
BT_BOUNDS_SBC := $(addprefix $(HOST_BUILD)/tests/bt_sbc/,sbc.o sbc_primitives.o)
BT_BOUNDS_INPUTS := $(BLUEV)/src/core/bluetooth/bt_stack_controller.cpp src/bt/hfp_ag.cpp src/bt/hfp_ag.hpp $(BLUEV)/src/core/bluetooth/bt_stack_events.cpp \
	$(BLUEV)/src/core/bluetooth/bt_stack_sco.cpp $(BLUEV)/src/core/bluetooth/bt_stack.hpp \
	$(BLUEV)/src/core/audio/a2dp_streamer.cpp $(BLUEV)/src/core/audio/a2dp_params.cpp
$(HOST_BUILD)/bt-bounds-test: tests/bt_bounds.cpp $(HOST_BUILD)/src/resample.o src/bt/hfp_sdp.hpp $(BT_BOUNDS_INPUTS) $(BT_BOUNDS_SUPPORT) $(BT_BOUNDS_SBC)
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) \
		-ffunction-sections -fdata-sections $(HEADSET_INC) -I$(CJSON) -Wl,--gc-sections \
		-o $@ $< $(BT_BOUNDS_SUPPORT) $(BT_BOUNDS_SBC) $(HOST_BUILD)/src/resample.o -lm $(HOST_LDFLAGS)


BT_SESSION_INPUTS := $(BLUEV)/src/core/audio/a2dp_session.hpp $(BLUEV)/src/core/bluetooth/l2cap_reassembler.hpp $(BLUEV)/src/core/audio/avdtp.cpp $(BLUEV)/src/core/audio/avdtp.hpp $(BLUEV)/src/core/bluetooth/bt_stack_inquiry.cpp $(BLUEV)/src/core/audio/a2dp_session.cpp src/bt/hfp_sdp.hpp $(addprefix $(BLUEV)/src/core/bluetooth/,bt_stack.cpp bt_stack_events.cpp bt_stack_l2cap.cpp bt_stack_link.cpp usb_hci_transport.cpp hci_packet_queue.cpp)
$(HOST_BUILD)/bt-session-test: tests/bt_session.cpp $(HOST_BUILD)/src/resample.o $(BT_SESSION_INPUTS) $(BT_BOUNDS_SUPPORT) $(BT_BOUNDS_INPUTS) src/bt/aacp_mic.cpp src/bt/aacp_mic.hpp src/bt/aacp_control.hpp $(BLUEV)/src/platform/ps5/ugen_device.cpp $(BLUEV)/src/platform/ps5/ugen_device.hpp $(BLUEV)/src/core/hfp/iso.hpp $(wildcard tests/usb_stubs/dev/usb/*.h) $(wildcard $(BLUEV)/src/core/ports/*.hpp) $(BLUEV)/src/core/bluetooth/usb_hci_transport.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) \
		-ffunction-sections -fdata-sections $(HEADSET_INC) -I$(CJSON) -Itests/usb_stubs -Wl,--gc-sections -Wl,--wrap=open,--wrap=close,--wrap=fopen \
		-o $@ $< $(BT_BOUNDS_SUPPORT) $(BLUEV)/src/core/bluetooth/hci_packet_queue.cpp $(HOST_BUILD)/src/resample.o -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/bt-storage-test: tests/bt_storage.cpp $(BLUEV)/src/core/bluetooth/realtek_firmware.cpp $(BLUEV)/src/platform/posix/file_bond_store.cpp src/bt/hfp_sdp.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) \
		-ffunction-sections -fdata-sections $(HEADSET_INC) -Wl,--gc-sections -o $@ $< $(HOST_LDFLAGS)

# The radio harness supplies concrete-port virtual stubs for UBSan RTTI.
BT_RADIO_PORT_HEADERS := $(wildcard $(BLUEV)/src/core/ports/*.hpp) \
	$(BLUEV)/src/core/bluetooth/usb_hci_transport.hpp $(BLUEV)/src/platform/ps5/ugen_device.hpp \
	$(BLUEV)/src/platform/ps5/ps5_usb_directory.hpp $(BLUEV)/src/platform/posix/file_bond_store.hpp \
	$(BLUEV)/src/platform/posix/file_firmware_store.hpp
$(HOST_BUILD)/bt-radio-test: tests/bt_radio.cpp $(BT_RADIO_PORT_HEADERS) $(BLUEV)/src/core/bluetooth/address.cpp $(wildcard tests/usb_stubs/dev/usb/*.h) src/bt/headset.cpp src/bt/audio_clock.hpp src/bt/hfp_retry.hpp $(wildcard src/bt/*.hpp) $(wildcard $(BLUEV)/src/core/audio/*.hpp) $(wildcard $(BLUEV)/src/core/bluetooth/*.hpp)
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) \
		-ffunction-sections -fdata-sections $(HEADSET_INC) -I$(CJSON) $(HOST_DAVE_INC) $(OPUS_INCLUDES) -Itests/usb_stubs -Wl,--gc-sections -pthread \
		-o $@ $< $(BLUEV)/src/core/bluetooth/address.cpp -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/aacp-decoder-test: tests/aacp_decoder.cpp tests/bt_session.cpp $(BT_SESSION_INPUTS) $(BT_BOUNDS_INPUTS) $(BT_BOUNDS_SUPPORT) $(HOST_BUILD)/src/resample.o $(wildcard tests/bt_stubs/libav*/*.h) src/bt/aacp_mic.cpp src/bt/aacp_mic.hpp $(wildcard tests/usb_stubs/dev/usb/*.h)
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) \
		-ffunction-sections -fdata-sections $(HEADSET_INC) -I$(CJSON) -Itests/usb_stubs -Itests/bt_stubs -Wl,--gc-sections -Wl,--wrap=open,--wrap=close,--wrap=fopen \
		-o $@ $< $(BT_BOUNDS_SUPPORT) $(BLUEV)/src/core/bluetooth/hci_packet_queue.cpp $(HOST_BUILD)/src/resample.o -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/tests/bt_sbc/%.o: $(BLUEV)/third_party/sbc/sbc/%.c $(BLUEV)/src/compat/config.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -g $(HOST_LEGACY_ASAN) -DBLUEV_HOST_BUILD \
		-include $(BLUEV)/src/compat/config.h -c $< -o $@

$(HOST_BUILD)/aacp-control-test: tests/aacp_control.cpp src/bt/aacp_control.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/resample-test: tests/resample.c src/resample.c src/resample.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ tests/resample.c src/resample.c -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/usb-headset-test: tests/usb_headset.c src/usb_headset_audio.h src/uac_desc.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/usb-headset-driver-test: tests/usb_headset_driver.cpp src/usb_headset.cpp src/usb_headset.h src/usb_headset_audio.h src/uac_desc.h src/usb_headset_rescue.h src/call_mix.h src/audio_limiter.h src/headset_volume.h $(wildcard tests/usb_driver_stubs/dev/usb/*.h)
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -Itests/usb_driver_stubs -Isrc -I$(CJSON) $(OPUS_INCLUDES) $(HOST_DAVE_INC) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/call-mix-test: tests/call_mix.cpp src/call_mix.h src/audio_limiter.h src/voice_audio_format.h src/prefs.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Isrc -I$(CJSON) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/crash-hook-test: $(HOST_BUILD)/tests/crash_hook.o $(filter-out $(HOST_BUILD)/src/main.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/crash_hook.o: src/main.c | build/build_config.h

$(HOST_BUILD)/usb-headset-rescue-test: tests/usb_headset_rescue.cpp src/usb_headset_rescue.h src/usb_headset.cpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/uac-review-test: tests/uac_review.c src/uac_desc.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/release-test: tests/release.c Makefile capture/Makefile overlay/Makefile tools/vpad-probe/Makefile app/tools/build.sh tools/sign-release.sh tools/bundle-licenses.sh tools/deps.sh tools/ffmpeg/build.sh tools/dave/build.sh app/tools/build-deps.sh
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/uac-desc-test: tools/usb-audio-probe/uac_desc_test.c tools/usb-audio-probe/uac_desc.h src/uac_desc.h src/usb_headset_audio.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/controller-holds-test: tests/controller_holds.c src/controller_voice.c src/controller_voice.h src/voice_audio.h src/prefs.h $(DS5)/ds5_usb.h $(DS5)/ds5_usb_owner.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ $< -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/controller-prefs-test: tests/controller_prefs.c src/controller_voice.h src/prefs.c src/prefs.h $(CJSON)/cJSON.c
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(CJSON) -o $@ tests/controller_prefs.c src/prefs.c $(CJSON)/cJSON.c -lpthread $(HOST_LDFLAGS) -Wl,--wrap=fsync

$(HOST_BUILD)/overlay-launch-test: tests/overlay_launch.c src/overlay_launch.inc
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) tests/overlay_launch.c -lpthread $(HOST_LDFLAGS) -o $@

OVERLAY_ACCOUNT_TEST_FLAGS = $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Isrc -I$(CJSON) $(OPUS_INCLUDES) $(HOST_DAVE_INC)
$(HOST_BUILD)/overlay-account-test: tests/overlay_account.c src/overlay.c src/overlay.h src/app_path.c src/app_path.h $(CJSON)/cJSON.c
	@mkdir -p $(@D)
	$(HOST_CC) $(OVERLAY_ACCOUNT_TEST_FLAGS) -MM -MP -MT $@ tests/overlay_account.c src/app_path.c $(CJSON)/cJSON.c > $@.d.tmp && mv $@.d.tmp $@.d
	$(HOST_CC) $(OVERLAY_ACCOUNT_TEST_FLAGS) -o $@ tests/overlay_account.c src/app_path.c $(CJSON)/cJSON.c -lpthread $(HOST_LDFLAGS)

# Wireless Go Live: Opus framing, shared game audio, and helper lifecycle.
$(HOST_BUILD)/golive-opus-test: tests/golive_opus.c src/golive_opus.c src/golive_opus.h $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ tests/golive_opus.c src/golive_opus.c $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC)) -lm $(HOST_LDFLAGS)
GA_TEST_SRC := tests/game_audio.cpp third_party/bluev/src/core/audio/avcap_capture.cpp
GA_TEST_FLAGS := -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -DGA_TEST -Ithird_party/bluev/src -Isrc
$(HOST_BUILD)/game-audio-test: $(GA_TEST_SRC) src/bt/game_audio.cpp src/game_audio.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) $(GA_TEST_FLAGS) $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -o $@ $(GA_TEST_SRC) $(HOST_LDFLAGS)
$(HOST_BUILD)/game-audio-tsan-test: $(GA_TEST_SRC) src/bt/game_audio.cpp src/game_audio.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) $(GA_TEST_FLAGS) $(HOST_LEGACY_TSAN) -o $@ $(GA_TEST_SRC) $(HOST_LDFLAGS)
# broadcast.c and capture_bc.c as built for the host, with the rest of the core stubbed in the test.
$(HOST_BUILD)/capture-test: $(HOST_BUILD)/tests/capture_backend.o $(HOST_BUILD)/src/broadcast.o $(HOST_BUILD)/tests/capture_bc_fault.o \
		$(HOST_BUILD)/src/golive_opus.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ -lpthread -lm $(HOST_LDFLAGS)

# Deterministic short writes/backpressure in the real session writer, leaving helper sends intact.
$(HOST_BUILD)/tests/capture_bc_fault.o: src/capture_bc.c src/capture_bc.h src/capture_io.h src/capture_proto.h src/game_audio.h src/golive_opus.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -Dsend=capture_test_send -c $< -o $@

$(HOST_BUILD)/capture-io-test: tests/capture_io.c src/capture_io.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -O1 $(HOST_LEGACY_ASAN) -pthread -o $@ $< $(HOST_LDFLAGS)

STREAM_TEST_FLAGS = $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HARDEN) \
	-Isrc -Isrc/dave_fallback -I$(CJSON) -I$(MBED)/include \
	'-DMBEDTLS_USER_CONFIG_FILE="platform/mbedtls_config_core.h"' $(HOST_LEGACY_ASAN)
$(HOST_BUILD)/stream-test: tests/stream.c src/stream.c src/stream.h src/broadcast.h src/voice.h src/voice_proto.h src/ws.h src/tls.h src/json_num.h src/capture_proto.h src/platform/mbedtls_config_core.h src/dave_fallback/dave/dave.h \
		$(HOST_BUILD)/src/voice_proto.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(CJSON)/cJSON.c $(wildcard $(MBED)/library/*.c))
	@mkdir -p $(@D)
	$(HOST_CC) $(STREAM_TEST_FLAGS) -o $@ tests/stream.c $(HOST_BUILD)/src/voice_proto.o \
		$(patsubst %.c,$(HOST_BUILD)/%.o,$(CJSON)/cJSON.c $(wildcard $(MBED)/library/*.c)) -lpthread -lm $(HOST_LDFLAGS)

# The external sender is libdave's test helper (C++, tests/dave): it signs the group's proposals.
# The media leg links the engine's packet code, Opus and mbedTLS (GCM) as objects.
DAVE_TEST_LIB = $(HOST_BUILD)/src/console_user.o $(HOST_BUILD)/src/voice_audio.o $(HOST_BUILD)/src/core_key.o $(HOST_BUILD)/src/app_path.o $(HOST_BUILD)/src/prefs.o $(HOST_BUILD)/$(DS5)/pcm_stream.o $(HOST_BUILD)/src/voice_proto.o $(HOST_BUILD)/$(CJSON)/cJSON.o \
	$(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC) $(wildcard $(MBED)/library/*.c))
$(HOST_BUILD)/dave-test: tests/dave_session.c tests/dave/external_sender.cpp tests/dave/external_sender_wrapper.cpp \
		$(DAVE_TEST_LIB)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Itests -c tests/dave_session.c -o $(HOST_BUILD)/dave_session.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender.cpp -o $(HOST_BUILD)/external_sender.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender_wrapper.cpp -o $(HOST_BUILD)/external_sender_wrapper.o
	$(CXX) $(HOST_CXXFLAGS) -o $@ $(HOST_BUILD)/dave_session.o $(HOST_BUILD)/external_sender.o $(HOST_BUILD)/external_sender_wrapper.o $(DAVE_TEST_LIB) $(HOST_DAVE_LINK) $(HOST_LDFLAGS)

$(HOST_BUILD)/remote-auth-test: tests/remote_auth.c src/remote_auth.c src/remote_auth.h src/json_num.h src/browser_auth.h src/gateway.h src/status.h src/http.h src/ws.h src/tls.h src/log.h $(HOST_BUILD)/$(CJSON)/cJSON.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(wildcard $(MBED)/library/*.c))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ $< $(HOST_BUILD)/$(CJSON)/cJSON.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(wildcard $(MBED)/library/*.c)) -lpthread -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/client-read-state-test: tests/client_read_state.cpp app/src/discord/read_state.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Iapp/src -isystem .deps/src -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/client-core-connection-test: tests/client_core_connection.cpp app/src/discord/core_connection.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Werror -Iapp/src -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/client-core-launch-test: tests/client_core_launch.cpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp app/src/discord/core_connection.hpp app/src/discord/request.hpp app/src/platform/ps5/sce_module.hpp app/src/discord/login_error.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections \
		-Wno-unknown-pragmas -Wno-missing-field-initializers \
		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $<

$(HOST_BUILD)/client-num-test: tests/client_num.cpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp app/src/discord/read_state.hpp app/src/discord/login_error.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections \
		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $<

$(HOST_BUILD)/client-session-test: tests/client_session.cpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp app/src/discord/sample.cpp app/src/discord/sample.hpp app/src/discord/login_error.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections \
		-Wno-unknown-pragmas -Wno-missing-field-initializers \
		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $< app/src/discord/sample.cpp

$(HOST_BUILD)/ime-reset-test: tests/ime_reset.cpp app/src/platform/ps5/ime.cpp app/src/platform/ps5/ime.hpp app/src/screens/chat.cpp app/src/screens/chat.hpp app/src/app/concept.hpp app/src/screens/emoji_picker.cpp app/src/core/save_file.cpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< app/src/screens/chat.cpp app/src/screens/emoji_picker.cpp app/src/core/save_file.cpp

$(HOST_BUILD)/gif-frames-test: tests/gif_frames.cpp app/src/discord/gif.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Iapp/src -o $@ $< $(HOST_LDFLAGS)

AUDIO_SETTINGS_TEST_SUPPORT = app/src/core/save_file.cpp app/src/core/version.cpp \
	app/src/ui/theme.cpp app/src/ui/components/component.cpp app/src/ui/components/scroll_area.cpp

$(HOST_BUILD)/audio-settings-test: tests/audio_settings.cpp src/settings_help.h src/settings_help_lookup.h overlay/src/app/overlay_buttons.hpp app/src/screens/settings.cpp app/src/screens/settings.hpp app/src/discord/model.hpp app/src/discord/audio_devices.hpp $(AUDIO_SETTINGS_TEST_SUPPORT)
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< $(AUDIO_SETTINGS_TEST_SUPPORT)

$(HOST_BUILD)/call-audio-test: tests/call_audio.cpp app/src/screens/voice.cpp app/src/screens/voice.hpp app/src/discord/audio_devices.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

$(HOST_BUILD)/app-overlay-prompt-test: tests/app_overlay_prompt.cpp app/src/screens/app.cpp app/src/screens/update.cpp app/src/screens/update.hpp app/src/discord/model.hpp app/src/discord/request.hpp app/src/ui/components/toast.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

# Chat's action menu, linked with the keyboard and emoji picker it opens (fonts and lookups faked).
CHAT_ACTIONS_TEST_SUPPORT = app/src/core/save_file.cpp app/src/discord/emoji.cpp \
	app/src/screens/keyboard.cpp app/src/screens/emoji_picker.cpp

$(HOST_BUILD)/chat-actions-test: tests/chat_actions.cpp app/src/screens/chat.cpp app/src/screens/chat.hpp app/src/discord/model.hpp $(CHAT_ACTIONS_TEST_SUPPORT)
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< $(CHAT_ACTIONS_TEST_SUPPORT)

$(HOST_BUILD)/browser-storage-test: tests/browser_storage.c src/browser_storage.c \
		$(patsubst %.c,$(HOST_BUILD)/%.o,$(CJSON)/cJSON.c $(SQLITE)/sqlite3.c $(wildcard $(MBED)/library/*.c))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $^ -lm $(HOST_LDFLAGS)
# web.c's helpers (tests/web.c includes it): every other module of the host core, not main.
WEB_TEST_CONSOLE_DEFS := $(if $(and $(filter src/console_user.c,$(APP_SRC)),$(wildcard src/console_user_test.h)),,-DWEB_TEST_LOCAL_CONSOLE_USER)
$(HOST_BUILD)/web-test: $(HOST_BUILD)/tests/web.o $(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/web.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/web.o: HOST_CFLAGS += $(WEB_TEST_CONSOLE_DEFS)
$(HOST_BUILD)/tests/web.o: src/web.c | build/build_config.h
# gateway.c's session choices over a fake WebSocket (tests/gateway.c stands in for ws.c).
$(HOST_BUILD)/gateway-test: $(HOST_BUILD)/tests/gateway.o \
		$(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/gateway.o $(HOST_BUILD)/src/ws.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/gateway.o: src/gateway.c | build/build_config.h
# The updater's checks, swap, watch and restore on temporary folders (tests/update.c); its
# zips are deflated with zlib's deflate, which the core itself does not need.
$(HOST_BUILD)/update-test: $(HOST_BUILD)/tests/update.o $(HOST_BUILD)/$(ZLIB)/deflate.o $(HOST_BUILD)/$(ZLIB)/trees.o \
		$(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/update.o $(HOST_BUILD)/src/update_verify.o $(HOST_BUILD)/src/update_zip.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/update.o: src/update.c src/update_guard.h src/update_verify.c src/update_zip.c src/update_zip.h src/data_paths.h app/src/main.cpp | build/build_config.h
# The bridge's checks (tools/ds5-usb-bridge: make test there adds sanitizers).
$(HOST_BUILD)/ds5-usb-test: $(DS5)/test_usb.c $(DS5)/pcm_stream.c $(DS5)/ds5_usb.c tests/ds5_usb_runtime.c tests/ds5_usb_stubs/dev/usb/usb.h tests/ds5_usb_stubs/dev/usb/usb_ioctl.h $(wildcard $(DS5)/*.h)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -Itests/ds5_usb_stubs -I$(DS5) -o $@ $(DS5)/test_usb.c $(DS5)/pcm_stream.c tests/ds5_usb_runtime.c $(HOST_LDFLAGS) -lm
# From the same objects as the host build: our sources with -Werror, the libraries quiet.
SELFTEST_SRC := tests/selftest.c src/resample.c src/overlay.c src/png_circle.c src/ws.c src/tls.c src/zstream.c src/log.c src/status.c src/chat.c src/ratelimit.c src/http.c src/props.c \
	src/core_key.c src/app_path.c src/console_user.c src/voice.c src/voice_proto.c src/voice_audio.c src/prefs.c src/notify.c $(DS5)/pcm_stream.c $(OPUS_SRC) \
	$(HOST_DAVE_SRC) $(CJSON)/cJSON.c $(QRGEN)/qrcodegen.c $(ZLIB_SRC) $(ZLIB)/deflate.c $(ZLIB)/trees.c \
	$(wildcard $(MBED)/library/*.c) build/ca_bundle.c
$(HOST_BUILD)/selftest: $(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC)) | build/build_config.h
	# Fixtures retain their historical path even when sanitizer binaries live elsewhere.
	@mkdir -p $(@D) build/host
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

# pcm_engine.c includes the engine for deterministic routing/partial-write checks.
$(HOST_BUILD)/tests/pcm_engine.o: tests/socket_deadline.h src/voice_audio.c src/mic_owner.h src/voice_relay.h
$(HOST_BUILD)/pcm-engine-test: $(HOST_BUILD)/tests/pcm_engine.o $(filter-out $(HOST_BUILD)/tests/selftest.o $(HOST_BUILD)/src/voice_audio.o,$(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC))) | build/build_config.h
	@mkdir -p $(@D)
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

# A development core (CORE_LAN=1: make stop can reach it). The console must then run this
# build: a core that kept the port (a release build answers only the console) makes the new
# one exit at once ("already running").
deploy: CORE_LAN = 1
deploy: build/dcord.elf stop
	bash -c 'cat $< > /dev/tcp/$(PS5_HOST)/$(ELFLDR_PORT)'
	@for i in 1 2 3 4 5 6 7 8 9 10; do sleep 2; \
		curl -s -m 3 http://$(PS5_HOST):9041/api/state | grep -q '"version":"$(CORE_VERSION)"' && exit 0; done; \
		echo "deploy: $(PS5_HOST) does not run $(CORE_VERSION) after 20 s: another core holds port 9041 (quit it from the app)"; exit 1

stop:
	@test -n "$(PS5_HOST)" || { echo "usage: make $@ PS5_HOST=<ip>"; exit 2; }
	@key=$$(curl -s -m 3 ftp://$(PS5_FTP)/data/dcord/overlay/control.key); \
	if curl -sf -m 3 -X POST -H 'X-Discord-Native: 1' -H "X-Core-Key: $$key" http://$(PS5_HOST):9041/api/quit >/dev/null; \
	then sleep 1; else echo "stop: no core quit on $(PS5_HOST):9041 (none running, a release build that answers only the console, or no key from ftp://$(PS5_FTP))"; fi

clean:
	rm -rf build
	$(MAKE) -C capture clean

# Header dependencies written by -MMD.
HOST_TEST_OBJ = $(HOST_BUILD)/tests/selftest.o $(HOST_BUILD)/tests/web.o $(HOST_BUILD)/tests/gateway.o \
	$(HOST_BUILD)/tests/update.o $(HOST_BUILD)/tests/capture_backend.o $(HOST_BUILD)/tests/pcm_engine.o $(HOST_BUILD)/tests/crash_hook.o \
	$(HOST_BUILD)/$(ZLIB)/deflate.o $(HOST_BUILD)/$(ZLIB)/trees.o
-include $(PS5_OBJ:.o=.d) $(HOST_OBJ:.o=.d) $(HOST_TEST_OBJ:.o=.d) $(HOST_BUILD)/overlay-account-test.d

# Analyze first-party translation units with console flags so __PROSPERO__ paths
# are visible. Third-party headers are inputs; third-party sources are excluded.
# The SDK suppresses compiler warnings under --analyze; check them separately.
.PHONY: analyze-console
analyze-console: build/build_config.h build/ca_bundle.c
	@set -e; for source in $(APP_SRC) $(DS5)/ds5_usb.c $(DS5)/ds5_usb_owner.c $(DS5)/bridge_main.c src/platform/entropy_ps5.c; do \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CC) --analyze \
			$(filter-out -Werror,$(PS5_CFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text "$$source"; \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CC) -fsyntax-only \
			$(filter-out -Werror,$(PS5_CFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics "$$source"; \
	done
	@set -e; for source in src/usb_headset.cpp $(wildcard src/bt/*.cpp); do \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CXX) --analyze \
			$(filter-out -Werror,$(PS5_CXXFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text "$$source"; \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CXX) -fsyntax-only \
			$(filter-out -Werror,$(PS5_CXXFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics "$$source"; \
	done
	$(MAKE) -C capture analyze-console PS5_PAYLOAD_SDK=$(abspath $(SDK))
	$(MAKE) -C overlay analyze-console PS5_PAYLOAD_SDK=$(abspath $(SDK))

# Coverage-guided parser checks, isolated from the application/SDK build.
include fuzz/targets.mk

$(HOST_BUILD)/app-path-test: tests/app_path.c src/app_path.c src/app_path.h src/core_key.c src/core_key.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -Isrc -o $@ tests/app_path.c src/app_path.c src/core_key.c -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/login-error-test: tests/login_error.cpp app/src/discord/login_error.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Werror -Iapp/src -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/core-key-path-test: tests/core_key_path.c src/core_key.c src/core_key.h src/app_path.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -Isrc -o $@ $< -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/console-user-test: tests/console_user.c src/console_user.c src/console_user.h src/console_user_test.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/console_user.c src/console_user.c -lpthread $(HOST_LDFLAGS)
