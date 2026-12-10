# Standalone USB installer; never deploys.
PS5_PAYLOAD_SDK ?= ../../.deps/ps5-payload-sdk
SDK := $(abspath $(PS5_PAYLOAD_SDK))
export LLVM_CONFIG ?= $(or $(shell command -v llvm-config),$(abspath ../llvm-config))
PS5_CC := $(SDK)/bin/prospero-clang
HOST_CC ?= cc

ZLIB := ../../.deps/src/zlib-1.3.2
CJSON := ../../.deps/src/cJSON-1.7.18
MBED := ../../.deps/src/mbedtls-3.6.4
ZLIB_SRC := $(addprefix $(ZLIB)/,adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c)
# Prefer the extracted unzip unit. Until available, discard unused signature
# verification sections from update_verify.c (no mbedTLS library linkage needed).
ZIP_SRC := $(or $(wildcard ../../src/update_zip.c),../../src/update_verify.c)
PKG_SRC := pkg.c $(ZIP_SRC) $(ZLIB_SRC) $(CJSON)/cJSON.c
INCLUDES := -I../../src -I$(ZLIB) -I$(CJSON) -I$(MBED)/include
WARN := -std=c11 -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror
SECTIONS := -ffunction-sections -fdata-sections -Wl,--gc-sections
HARDEN := -fstack-protector-strong -Wformat -Wformat-security

.PHONY: all test clean
all: usb-installer.elf

usb-installer.elf: main.c pkg.h $(PKG_SRC) ../../src/update_guard.h Makefile
	PS5_PAYLOAD_SDK=$(SDK) $(PS5_CC) $(WARN) $(HARDEN) -O2 $(SECTIONS) $(INCLUDES) -o $@ main.c $(PKG_SRC) -lkernel_sys

test_pkg: test_pkg.c pkg.h $(PKG_SRC) Makefile
	$(HOST_CC) $(WARN) -g $(SECTIONS) $(INCLUDES) -o $@ test_pkg.c $(PKG_SRC)

test: test_pkg
	./test_pkg

clean:
	rm -f usb-installer.elf test_pkg
