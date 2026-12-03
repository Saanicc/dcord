// QR login (remote auth v2, docs/remote-auth.md). The QR code is shown in the app.
#pragma once
#include <stddef.h>

// One login attempt. 0 with the user token in out, -1 on failure, timeout or cancel.
int remote_auth_login(char *out, size_t cap);

// Invalidate the active Discord QR attempt; the login loop creates a fresh QR.
void remote_auth_restart(void);
