// SPDX-License-Identifier: AGPL-3.0-or-later
// Saved opt-in USB controller mic/speaker capture, scoped to active calls.
#pragma once
// Picker changes must not tear down a worker already launched in this call.
// Pause, stop and Remote Play reservation still override the call hold.
static inline int cv_worker_wanted(int call, int requested, int launched, int blocked)
{
    return call && !blocked && (requested || launched);
}
// parked: return 1 and restore the picker rows to re-enable USB controller audio.
static inline int cv_usb_audio_enabled(void) { return 0; }
void cv_init(void);
// Terminal stop; cancels upload, waits at most timeout_ms (capped at 30 s) for
// supervisor exit acknowledgement, then joins. -1 retains unresolved ownership.
int cv_shutdown(unsigned timeout_ms);
// Legacy output-picker API maps to the saved controller_audio preference.
void cv_set_tv(int tv);
int cv_tv(void);
const char *cv_state(void);    // off, starting, on, missing, stopping, error, remote_play (reserved)
int cv_available(void);       // Always false while USB controller audio is parked.
int cv_holds_controller(void); // Includes startup and physical handback.
void cv_pause(int on);         // Pause both worker launch and PCM admission; preference stays unchanged.
void cv_stop(void);            // Suppress automatic capture until current call ends.
