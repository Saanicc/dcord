include ../tools/host-sanitizers.mk
HOST_BUILD = build/host$(HOST_SAN_SUFFIX)
ifeq ($(HOST_SAN),)
HOST_BUILD = build
endif
# Function-pointer shims need the Clang UBSan function-check exclusion only.
HOST_FUNCTION_SAN = $(if $(filter thread,$(HOST_SAN)),,-fno-sanitize=function)

# Build-only. Run on arlp-pc. No target sends anything to a console.
PS5_PAYLOAD_SDK ?= ../.deps/ps5-payload-sdk
SDK := $(abspath $(PS5_PAYLOAD_SDK))
CXX_PS5 := $(SDK)/bin/prospero-clang++
CC_PS5 := $(SDK)/bin/prospero-clang
export LLVM_CONFIG
HASH_SOURCES := src/core/hook_diagnostics.hpp src/core/worker.cpp src/core/relay_worker.inc src/core/relay_audio.hpp ../src/voice_relay.h src/core/protocol.hpp src/core/hook.hpp src/core/parent.cpp src/core/legacy_locks.hpp ../src/data_path_errors.h src/core/log_rotation.hpp \
             src/app/overlay_ui.hpp src/app/overlay_buttons.hpp ../src/settings_help.h ../src/settings_help_lookup.h src/app/overlay_app.cpp src/app/discord_app.inc src/app/live_pill.hpp $(sort $(wildcard vendor/shellui-loader/*.c vendor/shellui-loader/*.cpp vendor/shellui-loader/*.h vendor/shellui-loader/*.hpp vendor/shellui-loader/*.inc))
LAB_SOURCES := $(filter-out src/app/discord_app.inc,$(HASH_SOURCES)) src/app/pill_lab.inc src/app/pill_lab_model.hpp
LAB_BUILD_ID := $(shell cat $(LAB_SOURCES) | sha256sum | cut -c1-16)
BUILD_ID := $(shell cat $(HASH_SOURCES) | sha256sum | cut -c1-16)
HARDEN := -fstack-protector-strong -Wformat -Wformat-security
FLAGS := -O2 -march=znver2 -fPIC -std=c++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra -Werror $(HARDEN) -fno-omit-frame-pointer -DOVERLAY_BUILD=0x$(BUILD_ID)ULL -Isrc -Isrc/core -Isrc/app -Ivendor/shellui-loader
LAB_FLAGS := $(filter-out -DOVERLAY_BUILD=%,$(FLAGS)) -DOVERLAY_BUILD=0x$(LAB_BUILD_ID)ULL -DOVERLAY_APP_LAB
# The worker runs inside SceShellUI and must not gain imports: no stack protector there
# (it would import __stack_chk_fail/__stack_chk_guard, unverified in ShellUI).
WORKER_FLAGS := $(filter-out -fstack-protector-strong,$(FLAGS))
LAB_WORKER_FLAGS := $(filter-out -fstack-protector-strong,$(LAB_FLAGS))
VENDOR := vendor/shellui-loader
DEPFLAGS = -MMD -MP -MF $@.d -MT $@
OBJECTS := build/pt.o build/loader.o build/injector.o build/remote-call.o build/blob.o
.PHONY: all test inspect clean preview pill-lab lab-preview audioprobe
all: build/dcord-overlay-resolve.elf build/dcord-overlay-observe.elf build/dcord-overlay-widget.elf build/dcord-overlay-input.elf build/dcord-overlay-restart.elf build/dcord-overlay-service.elf build/dcord-overlay.build inspect
# The build id is baked into both halves (worker and loader): any change to it rebuilds both,
# or the loader's request carries an id the embedded worker refuses.
build/dcord-overlay-worker.elf: $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(WORKER_FLAGS) -nostdlib++ -shared -Wl,-e,elf_main -Wl,-Bsymbolic -Wl,--hash-style=sysv src/core/worker.cpp -lkernel_sys -lSceLibcInternal -o $@
build/blob.c: build/dcord-overlay-worker.elf tools/embed.py
	python3 tools/embed.py $< $@
build/blob.o: build/blob.c
	$(CC_PS5) $(DEPFLAGS) -O2 -fPIC -c $< -o $@
build/pt.o: $(VENDOR)/pt.c $(VENDOR)/pt.h
	@mkdir -p build
	$(CC_PS5) $(DEPFLAGS) -O2 -fPIC -Wall -Wextra -Werror $(HARDEN) -I$(VENDOR) -c $< -o $@
build/loader.o: $(VENDOR)/stable_elfldr_bridge.c $(VENDOR)/elfldr.c $(VENDOR)/payload_args.inc $(VENDOR)/payload_resources.h
	@mkdir -p build
	$(CC_PS5) $(DEPFLAGS) -O2 -fPIC $(HARDEN) -I$(VENDOR) -c $< -o $@
build/injector.o: $(VENDOR)/stable_shellui_injector.cpp $(VENDOR)/payload_resources.h
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -c $< -o $@
build/remote-call.o: $(VENDOR)/remote_call.cpp
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -c $< -o $@
build/parent-resolve.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=0 -c $< -o $@
build/parent-observe.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=1 -c $< -o $@
build/parent-widget.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=2 -c $< -o $@
build/parent-input.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=3 -c $< -o $@
build/dcord-overlay-resolve.elf: build/parent-resolve.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
build/dcord-overlay-observe.elf: build/parent-observe.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
build/dcord-overlay-widget.elf: build/parent-widget.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
build/dcord-overlay-input.elf: build/parent-input.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
build/parent-restart.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=4 -c $< -o $@
build/dcord-overlay-restart.elf: build/parent-restart.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
build/parent-service.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=5 -c $< -o $@
build/dcord-overlay-service.elf: build/parent-service.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
# The core compares build/dcord-overlay.build with the running overlay's baked build id.
build/dcord-overlay.build: build/dcord-overlay-service.elf $(HASH_SOURCES) Makefile
	@mkdir -p $(@D)
	printf '%s' $(BUILD_ID) > $@.tmp && mv $@.tmp $@
# Lab-only audio probe: opt-in; app/tools/build.sh copies only service/restart ELFs.
audioprobe: build/dcord-overlay-audioprobe.elf
build/parent-audioprobe.o: src/core/parent.cpp src/core/protocol.hpp $(HASH_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(FLAGS) -DOVERLAY_MODE=6 -c $< -o $@
build/dcord-overlay-audioprobe.elf: build/parent-audioprobe.o $(OBJECTS)
	$(CXX_PS5) $(FLAGS) $^ -o $@
# Standalone lab: explicit opt-in, never linked into the app package or normal blobs.
pill-lab: build/pill-lab.elf
	python3 tools/check_elf.py build/pill-lab-worker.elf
build/pill-lab-worker.elf: $(LAB_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(LAB_WORKER_FLAGS) -nostdlib++ -shared -Wl,-e,elf_main -Wl,-Bsymbolic -Wl,--hash-style=sysv src/core/worker.cpp -lkernel_sys -lSceLibcInternal -o $@
build/pill-lab-blob.c: build/pill-lab-worker.elf tools/embed.py
	python3 tools/embed.py $< $@
build/pill-lab-blob.o: build/pill-lab-blob.c
	$(CC_PS5) $(DEPFLAGS) -O2 -fPIC -c $< -o $@
build/parent-lab.o: $(LAB_SOURCES) Makefile
	@mkdir -p build
	$(CXX_PS5) $(DEPFLAGS) $(LAB_FLAGS) -DOVERLAY_MODE=5 -c src/core/parent.cpp -o $@
build/pill-lab.elf: build/parent-lab.o $(filter-out build/blob.o,$(OBJECTS)) build/pill-lab-blob.o
	$(CXX_PS5) $(LAB_FLAGS) $^ -o $@
inspect: build/dcord-overlay-worker.elf
	python3 tools/check_elf.py $<
$(HOST_BUILD)/safety-test: tests/safety.cpp src/core/protocol.hpp src/core/hook.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -Wno-misleading-indentation $(HOST_LEGACY_ASAN) $(HOST_FUNCTION_SAN) -fno-omit-frame-pointer tests/safety.cpp -o $@
$(HOST_BUILD)/worker-test: src/core/hook_diagnostics.hpp src/core/relay_worker.inc src/core/relay_audio.hpp ../src/voice_relay.h tests/worker.cpp src/core/worker.cpp src/core/protocol.hpp src/core/hook.hpp src/core/log_rotation.hpp src/app/demo_app.inc
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -Wno-misleading-indentation -pthread $(HOST_LEGACY_ASAN) $(HOST_FUNCTION_SAN) -fno-omit-frame-pointer -DOVERLAY_APP_DEMO tests/worker.cpp -o $@
$(HOST_BUILD)/discord-app-test: src/core/hook_diagnostics.hpp tests/discord_app.cpp ../src/settings_help.h ../src/settings_help_lookup.h src/app/discord_app.inc src/app/overlay_ui.hpp src/app/overlay_buttons.hpp src/app/live_pill.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -DOVERLAY_BUILD=0x$(BUILD_ID)ULL tests/discord_app.cpp -o $@
# The overlay's layout as pictures (tools/preview.py), for a look before a console run.
build/preview: src/core/hook_diagnostics.hpp tests/preview.cpp ../src/settings_help_lookup.h ../src/settings_help.h src/app/discord_app.inc src/app/overlay_ui.hpp src/app/overlay_buttons.hpp src/app/live_pill.hpp
	@mkdir -p build
	$(CXX) $(DEPFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -DOVERLAY_BUILD=0x$(BUILD_ID)ULL tests/preview.cpp -o $@
preview: build/preview
	@mkdir -p build/preview-out
	./build/preview build/preview-out
	python3 tools/preview.py build/preview-out
$(HOST_BUILD)/lab-raster-test: tests/lab_raster.cpp src/app/pill_lab_model.hpp src/app/live_pill.hpp src/app/overlay_ui.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer tests/lab_raster.cpp -lz -o $@
$(HOST_BUILD)/lab-app-test: tests/lab_app.cpp src/app/pill_lab.inc src/app/pill_lab_model.hpp src/app/overlay_ui.hpp tests/preview.cpp src/app/live_pill.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer tests/lab_app.cpp -o $@
build/lab-preview: tests/preview.cpp src/app/pill_lab.inc src/app/pill_lab_model.hpp src/app/overlay_ui.hpp src/app/live_pill.hpp
	@mkdir -p build
	$(CXX) $(DEPFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -DOVERLAY_APP_LAB -DOVERLAY_BUILD=0x$(LAB_BUILD_ID)ULL tests/preview.cpp -o $@
lab-preview: build/lab-preview
	@mkdir -p build/lab-preview-out
	./build/lab-preview build/lab-preview-out
	python3 tools/preview.py build/lab-preview-out
$(HOST_BUILD)/relay-test: src/core/hook_diagnostics.hpp tests/relay.cpp src/core/relay_worker.inc src/core/relay_audio.hpp src/core/protocol.hpp ../src/voice_relay.h
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -Wno-misleading-indentation $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer tests/relay.cpp -o $@
$(HOST_BUILD)/log-rotation-test: tests/log_rotation.cpp src/core/log_rotation.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer tests/log_rotation.cpp -o $@
$(HOST_BUILD)/remote-call-test: tests/remote_call.cpp $(VENDOR)/remote_call.cpp $(VENDOR)/remote_call.hpp $(VENDOR)/pt.c $(VENDOR)/pt.h tests/fake/machine/reg.h
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -I$(VENDOR) -Itests/fake tests/remote_call.cpp -o $@
$(HOST_BUILD)/legacy-locks-test: tests/legacy_locks.cpp src/core/legacy_locks.hpp ../src/data_path_errors.h
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) $< -o $@
$(HOST_BUILD)/stable-injector-test: tests/stable_injector.cpp $(VENDOR)/stable_shellui_injector.cpp $(VENDOR)/elf_bounds.h $(VENDOR)/payload_args.inc $(VENDOR)/payload_resources.h $(VENDOR)/pt.h $(VENDOR)/remote_call.hpp $(VENDOR)/stable_shellui_injector.hpp tests/fake/machine/reg.h tests/fake/ps5/kernel.h tests/fake/ps5/nid.h
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -I$(VENDOR) -Itests/fake tests/stable_injector.cpp -o $@

$(HOST_BUILD)/elf-bounds-test: tests/elf_bounds.c $(VENDOR)/elf_bounds.h
	@mkdir -p $(@D)
	$(CC) $(DEPFLAGS) $(HOST_CFLAGS) $(HOST_LDFLAGS) -std=c11 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) $< -o $@
$(HOST_BUILD)/loader-control-test: tests/loader_control.cpp $(VENDOR)/loader_control.h $(VENDOR)/prologue.hpp
	@mkdir -p $(@D)
	$(CXX) $(DEPFLAGS) $(HOST_CXXFLAGS) $(HOST_LDFLAGS) -std=c++20 -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -pthread $< -o $@

test: $(HOST_BUILD)/elf-bounds-test $(HOST_BUILD)/loader-control-test $(HOST_BUILD)/legacy-locks-test $(HOST_BUILD)/stable-injector-test $(HOST_BUILD)/log-rotation-test $(HOST_BUILD)/remote-call-test $(HOST_BUILD)/relay-test $(HOST_BUILD)/safety-test $(HOST_BUILD)/worker-test $(HOST_BUILD)/discord-app-test $(HOST_BUILD)/lab-raster-test $(HOST_BUILD)/lab-app-test
	./$(HOST_BUILD)/elf-bounds-test
	./$(HOST_BUILD)/loader-control-test
	./$(HOST_BUILD)/legacy-locks-test
	./$(HOST_BUILD)/log-rotation-test
	./$(HOST_BUILD)/remote-call-test
	./$(HOST_BUILD)/stable-injector-test
	./$(HOST_BUILD)/relay-test
	./$(HOST_BUILD)/safety-test
	./$(HOST_BUILD)/worker-test
	./$(HOST_BUILD)/discord-app-test
	./$(HOST_BUILD)/lab-raster-test
	./$(HOST_BUILD)/lab-app-test
clean:
	rm -rf build

# parent.cpp is the first-party loader; worker.cpp includes the relay and app.
.PHONY: analyze-console
analyze-console:
	PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CXX_PS5) --analyze \
		$(filter-out -Werror,$(FLAGS)) -Wconversion -Wshadow -fno-color-diagnostics \
		-Xanalyzer -analyzer-output=text src/core/worker.cpp
	PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CXX_PS5) -fsyntax-only \
		$(filter-out -Werror,$(FLAGS)) -Wconversion -Wshadow -fno-color-diagnostics src/core/worker.cpp
	@set -e; for mode in 0 1 2 3 4 5 6; do \
		PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CXX_PS5) --analyze \
			$(filter-out -Werror,$(FLAGS)) -DOVERLAY_MODE=$$mode -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text src/core/parent.cpp; \
		PS5_PAYLOAD_SDK=$(SDK) bash ../tools/ci/analyze-console.sh $(CXX_PS5) -fsyntax-only \
			$(filter-out -Werror,$(FLAGS)) -DOVERLAY_MODE=$$mode -Wconversion -Wshadow -fno-color-diagnostics src/core/parent.cpp; \
	done

# Shared hardening headers must invalidate every dependent loader object/test.
build/pt.o build/remote-call.o $(HOST_BUILD)/remote-call-test: $(VENDOR)/loader_control.h
build/parent-resolve.o build/parent-observe.o build/parent-widget.o build/parent-input.o build/parent-restart.o build/parent-service.o build/parent-audioprobe.o build/parent-lab.o: $(VENDOR)/loader_control.h
build/loader.o: $(VENDOR)/elf_bounds.h
build/loader.o build/injector.o build/remote-call.o: $(VENDOR)/pt.h

# Depfiles follow the rules so their targets cannot replace the default goal.
-include $(wildcard build/*.d build/host*/*.d)
