// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// The release zip (stored or deflated entries, one PPSA99072/ folder) into dir: 0 on success.
// progress (may be NULL): bytes unpacked of all, after each entry. why: short.
int update_unzip(const char *zip_path, const char *dir, uint64_t max_total,
                 void (*progress)(uint64_t done, uint64_t total), char *why, size_t cap);

// Same as update_unzip, reading from an already-open archive stream (caller closes f).
int update_unzip_file(FILE *f, const char *dir, uint64_t max_total,
                      void (*progress)(uint64_t done, uint64_t total), char *why, size_t cap);
