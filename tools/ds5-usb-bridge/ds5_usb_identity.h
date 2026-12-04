// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <string.h>

// Preserve the complete USB serial descriptor, without lossy text conversion.
// A missing/invalid serial leaves identity unknown; callers use legacy scanning.
typedef struct {
    uint8_t vid[2], pid[2], serial[256];
} ds5_usb_identity;

static inline int ds5_usb_identity_valid(const ds5_usb_identity *id)
{
    return id->serial[0] > 2 && !(id->serial[0] & 1) && id->serial[1] == 3;
}

static inline int ds5_usb_identity_equal(const ds5_usb_identity *a, const ds5_usb_identity *b)
{
    return ds5_usb_identity_valid(a) && ds5_usb_identity_valid(b) &&
        !memcmp(a->vid, b->vid, 2) && !memcmp(a->pid, b->pid, 2) &&
        a->serial[0] == b->serial[0] && !memcmp(a->serial, b->serial, a->serial[0]);
}
