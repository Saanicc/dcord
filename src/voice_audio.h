// SPDX-License-Identifier: AGPL-3.0-or-later
// Voice audio (0.5.0): Opus, DAVE frame crypto and RTP for the voice connection, and the
// loopback socket the app streams PCM over (docs/voice-audio.md). voice.c drives the engine;
// the packet, VAD, jitter and mixer functions below are plain and the self-checks call them.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <dave/dave.h>
#include <opus.h>

#include "voice_audio_format.h"
#define VAU_FRAME 960 // samples per channel in one 20 ms frame
#define VAU_RTP_PT 0x78 // Opus payload type in RTP
#define VAU_PORT 9042
#define VAU_USB_PORT 9045 // Authenticated USB PCM role; replies "OK" after accepting its key.
#define VOICE_RELAY_PORT 9046 // Authenticated, framed SceShellUI audio transport.
#define VAU_ID 32 // user id buffer, snowflake plus NUL
#define VAU_FIFO 6 // decoded frames kept per speaker (~120 ms)
#define VAU_MAX_PKT 1500
#define VAU_PREROLL_FRAMES 10 // 200 ms of PCM before the VAD opens
#define VAU_PENDING_FRAMES 30 // at most 600 ms, including pre-roll, awaiting SPEAKING
#define VAU_SPEAK_WAIT_MS 300 // abandon an onset if its SPEAKING send stalls

// ---- pure pieces --------------------------------------------------------------

// Opus for the mic: 48 kHz mono, VOIP, 64 kbps. Playback: 48 kHz stereo. NULL on failure.
OpusEncoder *vau_encoder_new(void);
OpusDecoder *vau_decoder_new(void);

// Energy VAD with hang time. 1 while the frame, or the 800 ms after speech, is speech.
typedef struct {
    int hang;
    float threshold; // 0 uses RMS 150; the engine sets this from mic_sensitivity
} vau_vad;
int vau_vad_frame(vau_vad *v, const int16_t *mono, int n);

// RTP fixed header (version 2, no padding, no extension, no CSRC) for an Opus payload.
void vau_rtp_header(uint8_t out[12], uint16_t seq, uint32_t ts, uint32_t ssrc);

// A plain (transport-opened) RTP packet: where its Opus payload sits. Strips CSRCs, the
// header extension (its body is inside the encrypted part) and padding. -1 when not ours.
typedef struct {
    uint16_t seq;
    uint32_t ts, ssrc;
    size_t off, len;
} vau_rtp;
int vau_rtp_parse(const uint8_t *p, size_t n, vau_rtp *out);

// Sender: DAVE-encrypt the Opus frame (enc NULL, or the silence frame, go out as they are),
// wrap it in RTP and seal it with aead_aes256_gcm_rtpsize. Returns the UDP length, 0 on error.
size_t vau_build_packet(DAVEEncryptorHandle enc, const uint8_t key[32], uint32_t ssrc, uint16_t seq,
                        uint32_t ts, uint32_t counter, const uint8_t *opus, size_t n, uint8_t *out, size_t cap);
// Receiver: transport open, RTP parse, DAVE-decrypt (dec NULL = plain). Returns the Opus
// length in out (0 when dropped) and the packet's ssrc.
size_t vau_open_packet(DAVEDecryptorHandle dec, const uint8_t key[32], const uint8_t *pkt, size_t n,
                       uint8_t *out, size_t cap, uint32_t *ssrc);

// Per-speaker playback queue of decoded stereo frames: starts after two frames, drops the oldest.
typedef struct {
    int16_t pcm[VAU_FIFO][2 * VAU_FRAME];
    int head, count, primed;
} vau_fifo;
void vau_fifo_push(vau_fifo *f, const int16_t *stereo);
int vau_fifo_pop(vau_fifo *f, int16_t *stereo); // 1 when a frame came out

// Mix: sum speakers into acc (2 * VAU_FRAME samples), then limit with 1 dB headroom.
void vau_mix_add(int32_t *acc, const int16_t *stereo);
void vau_mix_out(const int32_t *acc, int16_t *stereo);

// 1 for an IPv4 loopback address (network byte order): the audio socket accepts only these.
int vau_loopback(uint32_t addr_be);

// ---- engine (voice_audio.c) -----------------------------------------------------

// Opens 127.0.0.1:9042 and starts the 20 ms engine thread. Once, at startup.
void vau_init(void);

// Guards the libdave session against the engine. voice.c holds it around every session call.
void vau_lock(void);
void vau_unlock(void);

// Call intent (zero on leave), published synchronously by voice.c before unlocking.
// Survives transport reconnects; changes reset relay fallback and notification state.
void vau_call_intent(unsigned call);

// A voice connection is up: UDP socket, transport key, our ssrc, our user id.
// dave_version: the call's; above 0 nothing is sent until vau_dave_state says the group is ready.
void vau_attach(int udp, const uint8_t key[32], uint32_t ssrc, const char *self_id, int dave_version);
// The connection ended: stops the engine from using its socket, keys and session.
void vau_detach(void);
// The attached socket failed for good: the connection must start again (a new socket).
int vau_udp_dead(void);
// The DAVE session and its state (protocol version 0 = plain Opus; ready = group keys exist).
// Call after every change, with session NULL before destruction; epoch advances on MLS success.
void vau_dave_state(DAVESessionHandle session, int version, int ready, unsigned epoch);
// Voice thread: consume a sustained missing-ratchet request (copies user and observed SSRC).
int vau_take_key_recovery(unsigned epoch, char user[VAU_ID], uint32_t *ssrc);
// Self mute and deafen. Muted: nothing is sent. Deafened: nothing is received or played.
void vau_set_flags(int mute, int deaf);
// Serialized console-mute controller primitives. begin optionally waits;
// set requires its lock, and neither the audio nor voice mutex. user snapshots
// foreground identity without the transaction lock. set confirms readback.
// publish=0 releases a retired user without touching the current call's audio.
int vau_system_mute_begin(int wait);
void vau_system_mute_end(void);
void vau_system_mute_poll(void); // controller thread only
void vau_apply_system_mute(int muted); // voice lock held; no IPC
int vau_system_mute_user(int32_t *user);
// attempted reports a switch (including one that returned an error and may have applied).
// UNCONFIRMED means the switch returned success, but readback did not confirm it.
#define VAU_MUTE_UNCONFIRMED (-2)
int vau_system_mute_set(int32_t user, int muted, int publish, int *attempted);
// Gateway SPEAKING (op 5) from another user: ssrc -> user id. Our own ssrc is ignored.
void vau_map_ssrc(uint32_t ssrc, const char *user_id);
// Client disconnect (op 13): forget the speaker and free its decoder.
// A user in the call (op 11) whose ssrc is not known yet; their audio identifies them.
void vau_expect_user(const char *user_id);
void vau_forget_user(const char *user_id);
// Voice thread, between frames: a SPEAKING op to send (1 start / 0 stop). Returns 0 when none.
int vau_take_speaking(int *speaking, uint32_t *ssrc, uint64_t *ticket);
// Confirm only after ws_send succeeds; stale connection/utterance tickets are ignored.
void vau_speaking_sent(uint64_t ticket);
int vau_speaking_pending(void);
// Process-lifetime nonblocking pipe; -1 on failure (20 ms polling remains available).
int vau_speaking_fd(void);
void vau_speaking_drain(void);
// Users heard in the last 300 ms, and us while we send. Returns how many were written.
int vau_speaking(char ids[][VAU_ID], int max);

// External routes retain availability until their owner releases it. Automatic
// priority: controller PCM, Remote Play, USB headset, BT, console/app.
typedef enum { VAU_EXT_NONE = 0, VAU_EXT_BT = 1, VAU_EXT_REMOTE_PLAY = 2, VAU_EXT_USB = 4 } vau_ext_owner;
int vau_ext_acquire(vau_ext_owner owner); // 1 if selected for either direction
// Mark an external input unavailable/available. Automatic retains the legacy app-mic fallback.
void vau_ext_app_mic(vau_ext_owner owner, int on);
// Mark an external output unavailable/available (e.g. a capture-only USB device).
void vau_ext_app_speaker(vau_ext_owner owner, int on);
void vau_ext_release(vau_ext_owner owner);
int vau_ext_selected(vau_ext_owner owner); // output OR input; lock-free, I/O rechecks under ext_mu
int vau_ext_selected_out(vau_ext_owner owner);
int vau_ext_selected_in(vau_ext_owner owner);
int vau_ext_get(void); // 1 while an external device has the call's audio
void vau_ext_mic(vau_ext_owner owner, const int16_t *mono, size_t frames);
size_t vau_ext_playback(vau_ext_owner owner, int16_t *stereo, size_t frames);
// 1 while the app's audio socket is connected: the app is on screen in a call.
int vau_app_connected(void);
// 1 while the authenticated controller PCM socket is connected.
int vau_usb_connected(void);
int vau_controller_wanted(void); // explicit controller, or opted-in Automatic (including fallback)
void vau_usb_release(void); // Release lease; worker deletes virtual pad and hands USB back.
// Admission and reservation changes serialize with PCM acknowledgement under the engine mutex.
void vau_usb_pause(int on);
int vau_usb_blocked(void);
int vau_remote_play_reserve(void); // 0 if another Remote Play USB lifetime still exists.
void vau_remote_play_release(int usb_joined); // A timeout (0) must retain the reservation.
int vau_remote_play_reserved(void);
const char *vau_effective_owner(void); // app, bluetooth, usb_headset, controller, remote_play (actual audio route).
typedef struct {
    int choice;
    const char *effective;
    int fallback;
} vau_route_status;
// Coherent snapshot; resolves saved prefs under the engine mutex.
void vau_routes(vau_route_status *speaker, vau_route_status *microphone);

// Core-owned overlay activation/pick. Reject another pick while one is pending.
int vau_relay_pick(int input);
typedef struct {
    int connected;
    unsigned seq;
    int input;
    const char *result; // NULL before the first pick
} vau_relay_status;
void vau_relay_snapshot(vau_relay_status *status);
