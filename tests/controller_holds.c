// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/controller_voice.c"
#include <assert.h>
#include <string.h>
int prefs_get(const char *key) { (void)key; return 0; }
int prefs_set(const char *key, int value) { (void)key; (void)value; return 0; }
int vau_usb_connected(void) { return 0; }
int vau_remote_play_reserved(void) { return 0; }
void vau_usb_pause(int on) { (void)on; }
int main(void)
{
    assert(!cv_usb_audio_enabled());
    owned = 1; // A stale ownership flag cannot hold up end_calls while USB is parked.
    assert(!cv_holds_controller());
    owned = 0;
    assert(!cv_holds_controller());
    return 0;
}
