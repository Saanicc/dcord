// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-only UserService fake. Never used by console code.
#pragma once

#include <stdint.h>

#ifndef __PROSPERO__
void console_user_test_reset(void);
void console_user_test_path(const char *path);
void console_user_test_calls(unsigned *raw, unsigned *names);
void console_user_test_foreground(int32_t uid);
void console_user_test_name(int32_t uid, const char *name, int lookup_ok);
void console_user_test_advance(unsigned seconds);
#endif
