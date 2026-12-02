#!/usr/bin/env bash
# Fetches pinned third-party sources into .deps/ (ignored by git).
# Pins match spot5 where shared (SDK, mbedTLS, zlib).
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
deps="$root/.deps"
mkdir -p "$deps/src"

fetch() { # url sha256 out
    if [[ -f $3 ]] && echo "$2  $3" | sha256sum --check --quiet >/dev/null 2>&1; then
        return
    fi
    rm -f "$3.part"
    curl -fsSL -o "$3.part" "$1"
    if ! echo "$2  $3.part" | sha256sum --check --quiet; then
        rm -f "$3.part"
        return 1
    fi
    mv "$3.part" "$3"
}

unpack_tar() { # flag archive sha256 dir
    local flag=$1 archive=$2 sha=$3 dir=$4
    local stamp="$dir/.sha256"
    if [[ -d $dir && -f $stamp && $(<"$stamp") == "$sha" ]]; then
        return
    fi
    rm -rf "$dir"
    tar "-x${flag}f" "$archive" -C "$(dirname "$dir")"
    printf '%s\n' "$sha" > "$stamp"
}

unpack_zip() { # archive sha256 dir
    local archive=$1 sha=$2 dir=$3
    local stamp="$dir/.sha256"
    if [[ -d $dir && -f $stamp && $(<"$stamp") == "$sha" ]]; then
        return
    fi
    rm -rf "$dir"
    unzip -q -o "$archive" -d "$(dirname "$dir")"
    printf '%s\n' "$sha" > "$stamp"
}

sdk_sha=8cfbc7cd5811e719eb4f0c47eea668d3dc7b40bc8ab11c4a5031d40c23ec02da
sdk_dir="$deps/ps5-payload-sdk"
if [[ ! -x $sdk_dir/bin/prospero-clang || ! -f $sdk_dir/.sha256 || $(<"$sdk_dir/.sha256") != "$sdk_sha" ]]; then
    fetch https://github.com/ps5-payload-dev/sdk/releases/download/v0.42/ps5-payload-sdk.zip \
        "$sdk_sha" "$deps/ps5-payload-sdk.zip"
    rm -rf "$sdk_dir"
    unzip -q -o "$deps/ps5-payload-sdk.zip" -d "$deps"
    printf '%s\n' "$sdk_sha" > "$sdk_dir/.sha256"
fi

mbedtls_sha=ec35b18a6c593cf98c3e30db8b98ff93e8940a8c4e690e66b41dfc011d678110
fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.4/mbedtls-3.6.4.tar.bz2 \
    "$mbedtls_sha" "$deps/mbedtls-3.6.4.tar.bz2"
unpack_tar j "$deps/mbedtls-3.6.4.tar.bz2" "$mbedtls_sha" "$deps/src/mbedtls-3.6.4"

zlib_sha=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
fetch https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz \
    "$zlib_sha" "$deps/zlib-1.3.2.tar.gz"
unpack_tar z "$deps/zlib-1.3.2.tar.gz" "$zlib_sha" "$deps/src/zlib-1.3.2"

opus_sha=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
fetch https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz \
    "$opus_sha" "$deps/opus-1.6.1.tar.gz"
unpack_tar z "$deps/opus-1.6.1.tar.gz" "$opus_sha" "$deps/src/opus-1.6.1"

cjson_sha=3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5
fetch https://github.com/DaveGamble/cJSON/archive/refs/tags/v1.7.18.tar.gz \
    "$cjson_sha" "$deps/cJSON-1.7.18.tar.gz"
unpack_tar z "$deps/cJSON-1.7.18.tar.gz" "$cjson_sha" "$deps/src/cJSON-1.7.18"

qrcodegen_sha=2ec0a4d33d6f521c942eeaf473d42d5fe139abcfa57d2beffe10c5cf7d34ae60
fetch https://github.com/nayuki/QR-Code-generator/archive/refs/tags/v1.8.0.tar.gz \
    "$qrcodegen_sha" "$deps/qrcodegen-1.8.0.tar.gz"
unpack_tar z "$deps/qrcodegen-1.8.0.tar.gz" "$qrcodegen_sha" "$deps/src/QR-Code-generator-1.8.0"

sqlite_sha=1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032
fetch https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip \
    "$sqlite_sha" "$deps/sqlite-amalgamation-3500400.zip"
unpack_zip "$deps/sqlite-amalgamation-3500400.zip" "$sqlite_sha" "$deps/src/sqlite-amalgamation-3500400"

# nlohmann/json, the app's pin (app/tools/build-deps.sh): for the host test of its JSON reading.
mkdir -p "$deps/src/nlohmann"
fetch https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp \
    9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6 "$deps/src/nlohmann/json.hpp"

# The core's trust store (Makefile CA_PEM): curl's extract of Mozilla's roots, one dated copy,
# so every build ships the same roots. The hash is curl's published cacert.pem.sha256.
fetch https://curl.se/ca/cacert-2026-10-20.pem \
    796f1389bfea13c0ed78f663b765baaff54a508e5483786bd6ece73c5e3e3cbe "$deps/cacert-2026-10-20.pem"

# The firmware a Realtek RTL8761BU Bluetooth adapter (TP-Link UB500 and others) needs at
# start, for the headset (src/bt): linux-firmware 20260810, redistributable under its
# licence, which ships next to it in the app.
FW_URL=https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain
mkdir -p "$deps/firmware"
fetch "$FW_URL/rtl_bt/rtl8761bu_fw.bin?h=20260810" \
    1d7a9597349ad89344fa16c1913d3e39e9a12e966e417ca16871bc79bbe59edb "$deps/firmware/rtl8761bu_fw.bin"
fetch "$FW_URL/LICENSES/LICENCE.rtlwifi_firmware.txt?h=20260810" \
    a61351665b4f264f6c631364f85b907d8f8f41f8b369533ef4021765f9f3b62e "$deps/firmware/LICENCE.rtlwifi_firmware.txt"

echo "deps ready in $deps"
