// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <errno.h>

// PS5 /data reports EPERM for some absent names as well as ENOENT.
static inline int data_path_absent_error(int error)
{
    return error == ENOENT || error == EPERM;
}

// Only for existence probes of names verified to report EINVAL or no errno when missing.
static inline int data_path_lookup_absent_error(int error)
{
    return data_path_absent_error(error) || error == EINVAL || error == 0;
}
