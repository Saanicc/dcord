# Included from the root Makefile. No PS5 SDK, application runtime, or devices.
FUZZ_CC ?= clang
FUZZ_CXX ?= clang++
FUZZ_TARGETS := uac_desc l2cap_reassembler sdp_server avdtp h264_timing \
	voice_relay voice_proto update_manifest update_signature update_zip png_decode core_json
FUZZ_NAMES ?= $(FUZZ_TARGETS)
FUZZ_FLAGS := -O1 -g -fno-omit-frame-pointer -ffunction-sections -fdata-sections \
	-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all
FUZZ_CFLAGS := -std=gnu11 $(FUZZ_FLAGS) -Isrc -I$(MBED)/include -I$(ZLIB) -I$(CJSON)
FUZZ_CXXFLAGS := -std=c++20 $(FUZZ_FLAGS) -I$(BLUEV)/src -Iapp/src -isystem .deps/src
FUZZ_LINK := -Wl,--gc-sections -lm
FUZZ_MBED_SRC := $(wildcard $(MBED)/library/*.c)
FUZZ_MBED_OBJ := $(patsubst %.c,build/fuzz/deps/%.o,$(FUZZ_MBED_SRC))
FUZZ_ZLIB_OBJ := $(patsubst %.c,build/fuzz/deps/%.o,$(ZLIB_SRC))

.PHONY: fuzz
fuzz: $(addprefix build/fuzz/,$(FUZZ_NAMES))

build/fuzz/deps/%.o: %.c
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -MMD -MP -c $< -o $@

build/fuzz/libmbed.a: $(FUZZ_MBED_OBJ)
	@mkdir -p $(@D)
	$(AR) rcs $@ $^
build/fuzz/libz.a: $(FUZZ_ZLIB_OBJ)
	@mkdir -p $(@D)
	$(AR) rcs $@ $^

# Header-only USB/relay parsers and directly included C implementations.
build/fuzz/uac_desc: fuzz/uac_desc.c src/uac_desc.h
build/fuzz/voice_relay: fuzz/voice_relay.c src/voice_relay.h
build/fuzz/h264_timing: fuzz/h264_timing.c capture/src/h264_timing.c capture/src/h264_timing.h
build/fuzz/uac_desc build/fuzz/voice_relay build/fuzz/h264_timing:
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $< -o $@ $(FUZZ_LINK)

build/fuzz/l2cap_reassembler: fuzz/l2cap_reassembler.cpp $(BLUEV)/src/core/bluetooth/l2cap_reassembler.cpp $(BLUEV)/src/core/bluetooth/l2cap_reassembler.hpp $(BLUEV)/src/core/bytes.hpp
build/fuzz/sdp_server: fuzz/sdp_server.cpp $(BLUEV)/src/core/bluetooth/sdp_server.cpp fuzz/support/bluev_log.cpp $(BLUEV)/src/core/bluetooth/sdp_server.hpp $(BLUEV)/src/core/bytes.hpp $(BLUEV)/src/core/ports/log.hpp
build/fuzz/avdtp: fuzz/avdtp.cpp $(BLUEV)/src/core/audio/avdtp.cpp $(BLUEV)/src/core/audio/avdtp.hpp
build/fuzz/l2cap_reassembler build/fuzz/sdp_server build/fuzz/avdtp:
	@mkdir -p $(@D)
	$(FUZZ_CXX) $(FUZZ_CXXFLAGS) $(filter %.cpp,$^) -o $@ $(FUZZ_LINK)

build/fuzz/voice_proto: fuzz/voice_proto.c src/voice_proto.c src/voice_proto.h build/fuzz/libmbed.a build/fuzz/deps/$(CJSON)/cJSON.o
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $< build/fuzz/libmbed.a build/fuzz/deps/$(CJSON)/cJSON.o -o $@ $(FUZZ_LINK)

build/fuzz/update_manifest: fuzz/update_manifest.c
build/fuzz/update_signature: fuzz/update_signature.c src/update_keys.h
build/fuzz/update_manifest build/fuzz/update_signature: src/update_verify.c src/update.h src/update_zip.h build/fuzz/libmbed.a
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) fuzz/$(@F).c build/fuzz/libmbed.a -o $@ $(FUZZ_LINK)

build/fuzz/update_zip: fuzz/update_zip.c src/update_zip.c src/update_zip.h build/fuzz/libz.a
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $< build/fuzz/libz.a -o $@ $(FUZZ_LINK)

build/fuzz/png_decode: fuzz/png_decode.c src/png_circle.c src/png_circle.h build/fuzz/libz.a
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $< build/fuzz/libz.a -o $@ $(FUZZ_LINK)

build/fuzz/core_json: fuzz/core_json.cpp fuzz/support/client_images.cpp app/src/discord/client.cpp app/src/discord/emoji.cpp app/src/discord/sample.cpp $(wildcard app/src/discord/*.hpp) app/src/third_party/stb/stb_image.h .deps/src/nlohmann/json.hpp
	@mkdir -p $(@D)
	$(FUZZ_CXX) $(FUZZ_CXXFLAGS) $< fuzz/support/client_images.cpp app/src/discord/emoji.cpp app/src/discord/sample.cpp -o $@ $(FUZZ_LINK) -pthread

-include $(FUZZ_MBED_OBJ:.o=.d) $(FUZZ_ZLIB_OBJ:.o=.d) build/fuzz/deps/$(CJSON)/cJSON.d
