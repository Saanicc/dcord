#!/usr/bin/env bash
# Fetch only the host parser dependencies; pins match tools/deps.sh.
# This script never downloads an SDK or firmware and never builds anything.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
mkdir -p .deps/src/nlohmann
fetch() {
    local url=$1 sha=$2 archive=$3
    if [[ ! -f $archive ]]; then
        curl --fail --location --connect-timeout 20 --max-time 300 \
            --retry 5 --retry-all-errors --retry-delay 10 --retry-max-time 600 "$url" -o "$archive.part"
        printf '%s  %s\n' "$sha" "$archive.part" | sha256sum --check --quiet
        mv -- "$archive.part" "$archive"
    fi
    printf '%s  %s\n' "$sha" "$archive" | sha256sum --check --quiet
}
fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.4/mbedtls-3.6.4.tar.bz2 \
    ec35b18a6c593cf98c3e30db8b98ff93e8940a8c4e690e66b41dfc011d678110 .deps/mbedtls-3.6.4.tar.bz2
[[ -d .deps/src/mbedtls-3.6.4 ]] || tar -xjf .deps/mbedtls-3.6.4.tar.bz2 -C .deps/src
fetch https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz \
    bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16 .deps/zlib-1.3.2.tar.gz
[[ -d .deps/src/zlib-1.3.2 ]] || tar -xzf .deps/zlib-1.3.2.tar.gz -C .deps/src
fetch https://github.com/DaveGamble/cJSON/archive/refs/tags/v1.7.18.tar.gz \
    3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5 .deps/cJSON-1.7.18.tar.gz
[[ -d .deps/src/cJSON-1.7.18 ]] || tar -xzf .deps/cJSON-1.7.18.tar.gz -C .deps/src
fetch https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp \
    9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6 .deps/src/nlohmann/json.hpp
