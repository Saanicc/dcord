// SPDX-License-Identifier: AGPL-3.0-or-later
// USB installer: finding, checking and unpacking the Dcord app zip (pkg.c). The install
// flow (main.c) uses only this interface.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define PKG_TITLE "PPSA99072"

// Finds the app zip in the root of a USB drive (/mnt/usb0../mnt/usb7): a regular file
// named *.zip whose entries are one PPSA99072/ folder. Exactly one match is required.
// 0 and the path in out; -1 with a short reason in why (none found, several found).
int pkg_find(char *out, size_t cap, char *why, size_t why_cap);

// Unpacks zip into staging (created; must not exist) and checks the result: PPSA99072/
// with eboot.bin, sce_sys/param.json whose titleId is PPSA99072, version.txt and
// assets/dcord.elf. progress (may be NULL) gets bytes unpacked of the total. On success
// 0 and the folder's version.txt line in version; on failure -1, staging removed, and a
// short reason in why.
int pkg_unpack(const char *zip, const char *staging, char *version, size_t version_cap,
               void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_cap);
