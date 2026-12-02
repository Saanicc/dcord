#!/usr/bin/env bash
# Generates the release licence bundle (LICENSE and THIRD_PARTY_NOTICES.txt) inside an
# output directory (such as app/dist/PPSA99072) from the repository's tracked licence
# texts and any build-cache upstream licence files that are present.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# usage: tools/bundle-licenses.sh <repo-root> <output-dir>
set -euo pipefail

repo=${1:?usage: tools/bundle-licenses.sh <repo-root> <output-dir>}
out=${2:?usage: tools/bundle-licenses.sh <repo-root> <output-dir>}

require_file() {
    [[ -s $1 ]] || {
        echo "bundle-licenses: missing or empty required file: $1" >&2
        exit 1
    }
}

mkdir -p "$out"
require_file "$repo/LICENSE"
cp "$repo/LICENSE" "$out/LICENSE.tmp"
mv "$out/LICENSE.tmp" "$out/LICENSE"

required_texts=(
    "third_party/README.md|Repository vendored-code inventory (third_party/README.md)"
    "app/THIRD_PARTY_NOTICES.md|App third-party notices (app/THIRD_PARTY_NOTICES.md)"
    "overlay/vendor/shellui-loader/SOURCES.md|Overlay loader provenance (overlay/vendor/shellui-loader/SOURCES.md)"
    "app/LICENSE.GPL-3.0|GNU GPL-3.0-or-later (ps5-homebrew-ui, BlueV, shellui-loader, ps5-opengl)"
    "third_party/chiaki-ng/LICENSE|chiaki-ng (AGPL-3.0-only with OpenSSL exception)"
    "third_party/nanopb/LICENSE.txt|nanopb (zlib)"
    "third_party/jerasure/COPYING|jerasure (BSD-3-Clause, COPYING)"
    "third_party/jerasure/License.txt|jerasure (BSD-3-Clause, License.txt)"
    "third_party/gf-complete/COPYING|gf-complete (BSD-3-Clause, COPYING)"
    "third_party/gf-complete/License.txt|gf-complete (BSD-3-Clause, License.txt)"
    "third_party/bluev/LICENSE|BlueV (GPL-3.0-or-later)"
    "third_party/bluev/third_party/sbc/COPYING.LIB|libsbc (LGPL-2.1-or-later)"
    "overlay/vendor/shellui-loader/COPYING|shellui-loader (GPL-3.0-or-later)"
    "app/src/third_party/stb/LICENSE|stb (Public Domain / MIT)"
    "app/src/third_party/thorvg/LICENSE|ThorVG (MIT)"
    "app/src/third_party/thorvg/rapidjson/LICENSE|RapidJSON (MIT)"
)

for item in "${required_texts[@]}"; do
    rel=${item%%|*}
    require_file "$repo/$rel"
done

tmp="$out/THIRD_PARTY_NOTICES.txt.tmp"
trap 'rm -f "$tmp"' EXIT

{
    cat <<'HEADER'
Dcord Third-Party Notices and Licenses
======================================

Top-level project license: AGPL-3.0-or-later (see LICENSE in this directory).
- Core payload (assets/dcord.elf, assets/ps5-discord.elf): links chiaki-ng
  (AGPL-3.0-only with OpenSSL exception), so the built core is distributed
  under AGPL-3.0-only.
- Native app (eboot.bin): Dcord's code is AGPL-3.0-or-later; ps5-homebrew-ui
  files keep GPL-3.0-or-later (combined under GPLv3 section 13).
- In-game overlay (assets/dcord-overlay.elf, assets/dcord-overlay-restart.elf):
  Dcord's code is AGPL-3.0-or-later; vendored shellui-loader keeps
  GPL-3.0-or-later (combined under GPLv3 section 13).
- Capture helper (assets/dcord-capture.elf): separate GPL-3.0-only process;
  license shipped at assets/dcord-capture-LICENSE.txt.
- Realtek Bluetooth firmware (firmware/rtl8761bu_fw.bin): license shipped at
  firmware/LICENCE.rtlwifi_firmware.txt.
- Bundled fonts (assets/fonts/): licenses shipped alongside the fonts in
  assets/fonts/*-LICENSE.txt.

Summary of statically linked and bundled third-party components
---------------------------------------------------------------
Core payload:
- chiaki-ng (third_party/chiaki-ng): AGPL-3.0-only with OpenSSL exception
- nanopb (third_party/nanopb): zlib
- jerasure (third_party/jerasure): BSD-3-Clause
- gf-complete (third_party/gf-complete): BSD-3-Clause
- BlueV (third_party/bluev): GPL-3.0-or-later
- libsbc (third_party/bluev/third_party/sbc): LGPL-2.1-or-later
- mbedTLS 3.6.4 (https://github.com/Mbed-TLS/mbedtls): Apache-2.0 OR GPL-2.0-or-later
- zlib 1.3.2 (https://github.com/madler/zlib): zlib
- Opus 1.6.1 (https://opus-codec.org/): BSD-3-Clause
- cJSON 1.7.18 (https://github.com/DaveGamble/cJSON): MIT
- QR-Code-generator 1.8.0 (https://github.com/nayuki/QR-Code-generator): MIT
- SQLite 3.50.4 (https://www.sqlite.org/): Public Domain
- libdave v1.2.1 (https://github.com/discord/libdave): MIT
- mlspp (https://github.com/cisco/mlspp): BSD-2-Clause
- OpenSSL 3.6.5 (https://www.openssl.org/): Apache-2.0
- nlohmann/json 3.11.3 (https://github.com/nlohmann/json): MIT
- FFmpeg 7.1.1 AAC decoder (https://ffmpeg.org/): LGPL-2.1-or-later
- Mozilla CA certificates extract (https://curl.se/docs/caextract.html): MPL-2.0

Native app and overlay:
- ps5-homebrew-ui / ps5-native-app-boilerplate: GPL-3.0-or-later
- ps5-opengl (Mesa MIT, OpenGNM PSBC): GPL-3.0-or-later
- stb (stb_image, stb_truetype, stb_vorbis): Public Domain / MIT
- ThorVG 1.1.3: MIT
- RapidJSON 1.1.0 (bundled with ThorVG): MIT
- libwebp 1.4.0 decoder: BSD-3-Clause
- HarfBuzz 11.2.1: Old MIT
- Twemoji 15.1.0 graphics (assets/art/emoji.png): CC-BY 4.0
- shellui-loader (overlay/vendor/shellui-loader): GPL-3.0-or-later
HEADER

    for item in "${required_texts[@]}"; do
        rel=${item%%|*}
        title=${item#*|}
        printf '\n========================================================================\n'
        printf '%s\n' "$title"
        printf '========================================================================\n\n'
        cat "$repo/$rel"
        printf '\n'
    done

    optional_texts=(
        ".deps/src/mbedtls-3.6.4/LICENSE|mbedTLS 3.6.4 (LICENSE)"
        ".deps/src/zlib-1.3.2/LICENSE|zlib 1.3.2 (LICENSE)"
        ".deps/src/opus-1.6.1/COPYING|Opus 1.6.1 (COPYING)"
        ".deps/src/cJSON-1.7.18/LICENSE|cJSON 1.7.18 (LICENSE)"
        ".deps/dave/src/libdave/LICENSE|libdave (LICENSE)"
        ".deps/dave/src/mlspp/LICENSE|mlspp (LICENSE)"
        ".deps/dave/src/openssl-3.6.5/LICENSE.txt|OpenSSL 3.6.5 (LICENSE.txt)"
        ".deps/dave/src/json/LICENSE.MIT|nlohmann/json 3.11.3 (LICENSE.MIT)"
        ".deps/ffmpeg/src/ffmpeg-7.1.1/COPYING.LGPLv2.1|FFmpeg 7.1.1 (COPYING.LGPLv2.1)"
        "app/.deps/src/libwebp-1.4.0/COPYING|libwebp 1.4.0 (COPYING)"
        "app/.deps/src/harfbuzz-11.2.1/COPYING|HarfBuzz 11.2.1 (COPYING)"
        "app/.deps/ps5-opengl/ps5-opengl-sdk-1.0.0/LICENSE|ps5-opengl SDK (LICENSE)"
        "app/.deps/ps5-opengl/ps5-opengl-sdk-1.0.0/THIRD_PARTY_NOTICES.md|ps5-opengl SDK (THIRD_PARTY_NOTICES.md)"
    )

    for item in "${optional_texts[@]}"; do
        rel=${item%%|*}
        title=${item#*|}
        if [[ -s $repo/$rel ]]; then
            printf '\n========================================================================\n'
            printf '%s\n' "$title"
            printf '========================================================================\n\n'
            cat "$repo/$rel"
            printf '\n'
        fi
    done

    if [[ -s $repo/.deps/src/QR-Code-generator-1.8.0/c/qrcodegen.h ]]; then
        printf '\n========================================================================\n'
        printf 'QR-Code-generator 1.8.0 (MIT header notice)\n'
        printf '========================================================================\n\n'
        sed -n '1,23p' "$repo/.deps/src/QR-Code-generator-1.8.0/c/qrcodegen.h"
        printf '\n'
    fi
} > "$tmp"

mv "$tmp" "$out/THIRD_PARTY_NOTICES.txt"
trap - EXIT
