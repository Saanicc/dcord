// ps5-discord - The voice room and the incoming call (framework frames 10a, 10).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   - the title (room or friend), who is in it and for how long, and the
//     connection pill (state, then the ping);
//   - the faces: speaking ring, muted and deafened badges, Ringing for a call
//     that has not been answered yet;
//   - Mute, Deafen, Audio, Go Live (the game, through Remote Play) and Leave.
// Square mutes, Triangle deafens, Circle goes back and leaves the call running.
// Audio opens the connected input/output device choices.

#include "screens/voice.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "screens/style.hpp"
#include "discord/audio_devices.hpp"
#include "ui/glyphs.hpp"

namespace screens
{

namespace
{

using namespace style;
namespace gfx = hui::gfx;
namespace ui = hui::ui;
using hui::Action;
using hui::Direction;

constexpr float kCellW = (1920.0f - 2.0f * kMargin) / 6.0f;
constexpr int kCols = 6;
constexpr float kRowY = 316.0f; // first row's centre
constexpr float kRowGap = 262.0f; // room for a face, its name and its state
constexpr float kFaceR = 76.0f;
constexpr std::size_t kMaxCells = 12; // up to 11 faces, then a "+N" chip
constexpr float kCtrlY = 860.0f;
constexpr float kCtrlR = 62.0f;
constexpr float kCtrlX[] = {480.0f, 720.0f, 960.0f, 1200.0f, 1440.0f};

enum Control : int
{
    kMute,
    kDeafen,
    kAudio,
    kShare, // Go Live
    kLeave,
    kControls,
};

struct Face
{
    discord::User user;
    bool ringing = false;
    bool muted = false;
    bool deaf = false;
};

// A person in the room; a stranger shows as "Someone" until their name is known.
discord::User person_for(const discord::Snapshot &s, const std::string &id)
{
    if (const discord::User *u = discord::find_user(s, id))
        return *u;
    discord::User u;
    u.id = id;
    u.name = "Someone";
    return u;
}

const discord::Call *call_in(const discord::Snapshot &s, const std::string &channel)
{
    for (const discord::Call &call : s.calls)
        if (call.channel_id == channel)
            return &call;
    return nullptr;
}

// Everyone in the room: those in voice, then those a call still rings.
std::vector<Face> faces_in(const discord::Snapshot &s, const std::string &channel)
{
    std::vector<Face> out;
    if (const auto seats = s.seats.find(channel); seats != s.seats.end())
        for (const discord::VoiceSeat &seat : seats->second)
        {
            discord::User who = person_for(s, seat.user_id);
            who.speaking = seat.speaking; // the seat knows (strangers have no User entry to flag)
            out.push_back({who, false, seat.muted, seat.deafened});
        }
    if (const discord::Call *call = call_in(s, channel))
        for (const std::string &id : call->ringing)
            if (std::none_of(out.begin(), out.end(), [&](const Face &f) { return f.user.id == id; }))
                out.push_back({person_for(s, id), true, false, false});
    return out;
}

// The other person, while a call we started is still ringing them; empty otherwise.
std::string calling_who(const discord::Snapshot &s, const std::string &channel)
{
    const discord::Call *call = call_in(s, channel);
    if (!call)
        return {};
    for (const std::string &id : call->ringing)
        if (id != s.me.id)
            return person_for(s, id).name;
    return {};
}

// 42:10, or 1:02:03 past an hour.
std::string elapsed_text(std::int64_t ms)
{
    const long total = static_cast<long>(std::max<std::int64_t>(0, ms) / 1000);
    char out[32]; // GCC's format-truncation check needs room for any long; hours are capped too
    if (total >= 3600)
        std::snprintf(out, sizeof out, "%ld:%02ld:%02ld", std::min(total / 3600, 99999L), (total % 3600) / 60,
                      total % 60);
    else
        std::snprintf(out, sizeof out, "%ld:%02ld", total / 60, total % 60);
    return out;
}

// The connection pill's words.
std::string connection_text(const discord::Voice &v)
{
    switch (v.state)
    {
    case discord::VoiceState::idle:
        return "Not connected";
    case discord::VoiceState::joining:
        return "Joining…";
    case discord::VoiceState::connecting:
        return "Connecting…";
    case discord::VoiceState::securing:
        return "Securing…";
    case discord::VoiceState::connected:
        return v.ping_ms > 0 ? "Connected · " + std::to_string(v.ping_ms) + " ms" : std::string("Connected");
    case discord::VoiceState::error:
        return "Connection lost";
    }
    return {};
}

Color connection_dot(const discord::Voice &v)
{
    switch (v.state)
    {
    case discord::VoiceState::connected:
        return kOnline;
    case discord::VoiceState::error:
        return kDnd;
    case discord::VoiceState::idle:
        return kFaint;
    default:
        return kIdle;
    }
}

// A small round badge on a face: the icon drawn by icon on a ground-coloured disc.
template <typename Icon>
void badge(DrawList &list, float cx, float cy, float r, Icon icon)
{
    list.circle(cx, cy, r + 5.0f, kGround);
    list.circle(cx, cy, r, kRaisedHigh);
    icon(list, cx, cy, r * 1.25f);
}

// A monitor with its stand: the screen share the milestone does not have yet.
void monitor(DrawList &list, float cx, float cy, float s, Color c)
{
    list.bordered_rect({cx - s * 0.5f, cy - s * 0.4f, s, s * 0.66f}, s * 0.08f, Color::rgb(0, 0.0f), s * 0.07f, c);
    list.line(cx, cy + s * 0.26f, cx, cy + s * 0.44f, s * 0.07f, c);
    list.line(cx - s * 0.25f, cy + s * 0.44f, cx + s * 0.25f, cy + s * 0.44f, s * 0.07f, c);
}

void draw_face(DrawList &list, const Ink &ink, const Face &f, float cx, float cy)
{
    if (f.ringing)
        list.push_opacity(0.5f);
    const bool speaking = f.user.speaking && !f.ringing;
    if (speaking) // the speaking ring: audio will drive it; the hook is the User's flag
        list.ring(cx, cy, kFaceR + 7.0f, 5.0f, kCoral);
    discord::User face = f.user;
    face.voice_room.clear(); // the room's own ring says who is talking, not the green "in voice"
    avatar(list, ink, face, cx, cy, kFaceR, false);
    if (f.muted)
        badge(list, cx + kFaceR * 0.72f, cy + kFaceR * 0.72f, 22.0f,
              [](DrawList &l, float x, float y, float s) { mic_off(l, x, y, s, kDim); });
    if (f.deaf)
        badge(list, cx - kFaceR * 0.72f, cy + kFaceR * 0.72f, 22.0f,
              [](DrawList &l, float x, float y, float s) { headphones(l, x, y, s, kDim, true); });
    ui::text(list, ink.fonts.semibold, fit(ink.fonts.semibold, f.user.name, 28.0f, kCellW - 30.0f), cx,
             cy + kFaceR + 46.0f, 28.0f, kText, gfx::Align::center);
    const char *status = f.ringing ? "Ringing…"
                         : speaking ? "Speaking"
                         : f.deaf   ? "Deafened"
                         : f.muted  ? "Muted"
                                    : "In voice";
    ui::text(list, ink.fonts.regular, status, cx, cy + kFaceR + 78.0f, 23.0f, kDim, gfx::Align::center);
    if (f.ringing)
        list.pop_opacity();
}

} // namespace

std::string room_title(const discord::Snapshot &s, const std::string &channel)
{
    if (s.voice.active() && s.voice.channel_id == channel && !s.voice.room_name.empty())
        return s.voice.room_name;
    for (const discord::Guild &g : s.guilds)
        for (const discord::Room &r : g.rooms)
            if (r.id == channel)
                return r.name;
    for (const auto &[user_id, dm] : s.dm_by_user)
        if (dm == channel)
            if (const discord::User *u = discord::find_user(s, user_id))
                return u->name;
    if (const discord::Call *call = call_in(s, channel); call && !call->peer_id.empty())
        return person_for(s, call->peer_id).name;
    return "Voice";
}

int VoiceRoom::find_audio_focus(const std::vector<discord::AudioDeviceChoice> &devices) const
{
    if (audio_focus_.choice < 0)
        return -1;
    for (std::size_t i = 0; i < devices.size(); ++i)
    {
        const auto &d = devices[i];
        if (d.choice != audio_focus_.choice)
            continue;
        if (d.choice == 4 && (d.vid != audio_focus_.vid || d.pid != audio_focus_.pid))
            continue;
        if (d.choice == 3 && d.name != audio_focus_.bt_name)
            continue;
        return static_cast<int>(i);
    }
    return -1;
}

void VoiceRoom::set_audio_focus(const discord::AudioDeviceChoice &device)
{
    audio_focus_.choice = device.choice;
    audio_focus_.vid = device.choice == 4 ? device.vid : 0;
    audio_focus_.pid = device.choice == 4 ? device.pid : 0;
    audio_focus_.bt_name = device.choice == 3 ? device.name : std::string();
}

void VoiceRoom::open(const std::string &channel_id)
{
    channel_ = channel_id;
    focus_ = kMute;
    audio_open_ = audio_list_ = relay_prompt_ = false;
    audio_focus_ = {};
}

bool VoiceRoom::update(const discord::Snapshot &s, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback,
                       std::vector<discord::Request> &requests)
{
    const discord::Voice &v = s.voice;
    const bool live = v.active();
    relay_notice_ = std::max(0.0f, relay_notice_ - dt);
    if (relay_wait_ && (relay_wait_left_ -= dt) <= 0.0f)
    {
        relay_wait_ = false;
        relay_notice_ = 5.0f;
    }
    if (s.overlay_pick.seq != relay_seen_)
    {
        relay_seen_ = s.overlay_pick.seq;
        // Only a pick this app sent: the core keeps the last result for its whole run.
        if (relay_wait_ && s.overlay_pick.result == "failed") relay_notice_ = 5.0f;
        relay_wait_ = false;
    }
    if (relay_wait_ && s.relay_pick_reply != relay_reply_ && !s.relay_pick_error.empty())
    {
        relay_wait_ = false;
        relay_notice_ = 5.0f;
    }
    if (s.overlay_pick.result == "failed" && relay_pending_)
    {
        // A pending pick can finish without changing its sequence.
        relay_notice_ = 5.0f;
    }
    relay_pending_ = s.overlay_pick.result == "pending";
    if (relay_prompt_)
    {
        if (input.is_pressed(Action::back))
        {
            relay_prompt_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        else if (input.is_pressed(Action::confirm))
        {
            discord::Request r;
            r.kind = discord::Request::Kind::relay_pick;
            r.content = relay_input_ ? "input" : "output";
            requests.push_back(r);
            relay_reply_ = s.relay_pick_reply;
            relay_wait_ = true;
            relay_wait_left_ = 30.0f;
            relay_prompt_ = false;
            relay_notice_ = 0.0f;
            feedback.play(hui::audio::Cue::toggle);
        }
        return true;
    }
    if (audio_open_)
    {
        const bool input_device = audio_row_ == 0;
        const auto devices = discord::audio_devices(s, input_device);
        const int n = static_cast<int>(devices.size());
        const int focused_idx = audio_list_ ? find_audio_focus(devices) : -1;
        if (focused_idx >= 0)
            audio_at_ = focused_idx;
        if (input.is_pressed(Action::back))
        {
            if (audio_list_)
            {
                audio_list_ = false;
                audio_focus_ = {};
            }
            else
                audio_open_ = false;
            feedback.play(hui::audio::Cue::back);
        }
        else if (input.nav == Direction::up || input.nav == Direction::down)
        {
            const int move = input.nav == Direction::down ? 1 : -1;
            if (audio_list_)
            {
                if (n > 0)
                {
                    if (focused_idx >= 0)
                        audio_at_ = (focused_idx + move + n) % n;
                    else if (move > 0)
                        audio_at_ = audio_at_ >= 0 && audio_at_ < n ? audio_at_ : 0;
                    else
                        audio_at_ = audio_at_ > 0 ? std::min(audio_at_ - 1, n - 1) : n - 1;
                    set_audio_focus(devices[audio_at_]);
                }
            }
            else
                audio_row_ ^= 1;
            feedback.play(hui::audio::Cue::focus);
        }
        else if (input.is_pressed(Action::confirm))
        {
            if (!audio_list_)
            {
                audio_list_ = true;
                audio_at_ = discord::audio_device_selected(s, input_device, devices);
                if (audio_at_ >= 0 && audio_at_ < n)
                    set_audio_focus(devices[audio_at_]);
                else
                    audio_focus_ = {};
            }
            else if (focused_idx >= 0)
            {
                const auto &d = devices[focused_idx];
                if (relay_wait_ || s.overlay_pick.result == "pending") return true;
                if (d.choice == 1 && !s.prefs.overlay)
                {
                    relay_prompt_ = true;
                    relay_input_ = input_device;
                    audio_list_ = false;
                    audio_focus_ = {};
                    audio_at_ = discord::audio_device_selected(s, input_device, devices);
                    feedback.play(hui::audio::Cue::focus);
                    return true;
                }
                auto pref = [&](const char *key, int value) {
                    discord::Request r;
                    r.kind = discord::Request::Kind::set_pref;
                    r.content = key;
                    r.value = value;
                    requests.push_back(r);
                };
                if (d.choice == 4)
                {
                    pref(input_device ? "usb_in_vid" : "usb_out_vid", d.vid);
                    pref(input_device ? "usb_in_pid" : "usb_out_pid", d.pid);
                }
                pref(input_device ? "microphone" : "speaker", d.choice);
                audio_list_ = false;
                audio_focus_ = {};
                feedback.play(hui::audio::Cue::toggle);
            }
        }
        return true;
    }
    if (v.backend != "remote_play")
        need_pair_ = need_replug_ = false;
    if (need_pair_) // the note over the room: Cross opens Settings, Circle closes it
    {
        if (input.is_pressed(Action::confirm))
        {
            need_pair_ = false;
            open_settings_ = true;
        }
        else if (input.is_pressed(Action::back))
        {
            need_pair_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        return true;
    }
    auto go_live = [&](bool on) {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_broadcast;
        r.on = on;
        requests.push_back(r);
    };
    if (need_replug_) // the question over the room: Cross goes live anyway, Circle waits
    {
        if (input.is_pressed(Action::confirm))
        {
            need_replug_ = false;
            go_live(true);
            feedback.play(hui::audio::Cue::toggle);
        }
        else if (input.is_pressed(Action::back))
        {
            need_replug_ = false;
            feedback.play(hui::audio::Cue::modal_close);
        }
        return true;
    }
    auto set = [&](bool mute, bool deaf) {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_set;
        r.mute = mute;
        r.deaf = deaf;
        requests.push_back(r);
        feedback.play(hui::audio::Cue::toggle);
    };
    if (input.is_pressed(Action::back))
    {
        feedback.play(hui::audio::Cue::back);
        return false; // the call goes on, on the screen behind
    }
    if (input.nav == Direction::left || input.nav == Direction::right)
    {
        int next = focus_ + (input.nav == Direction::right ? 1 : -1);
        if (next >= 0 && next < kControls)
        {
            focus_ = next;
            feedback.play(hui::audio::Cue::focus, 1.0f + 0.02f * static_cast<float>(focus_));
        }
        else
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
    }
    if (input.is_pressed(Action::west) && live)
        set(!(v.muted || v.system_mute), v.deafened);
    if (input.is_pressed(Action::north) && live)
        set(v.muted || v.system_mute, !v.deafened); // keep the system mute as is
    if (false && input.is_pressed(Action::page_prev) && live) // parked with controller audio
    {
        discord::Request r;
        r.kind = discord::Request::Kind::voice_output;
        r.tv = !v.output_tv;
        requests.push_back(r);
        feedback.play(hui::audio::Cue::toggle);
    }
    if (input.is_pressed(Action::confirm))
    {
        if (focus_ == kMute && live)
            set(!(v.muted || v.system_mute), v.deafened);
        else if (focus_ == kDeafen && live)
            set(v.muted || v.system_mute, !v.deafened); // keep the system mute as is
        else if (focus_ == kAudio)
        {
            audio_open_ = true;
            audio_list_ = false;
            audio_focus_ = {};
            audio_row_ = 0;
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (focus_ == kShare && live && v.backend == "remote_play" && !v.paired &&
                 v.broadcast != "live" && v.broadcast != "starting")
        {
            need_pair_ = true;
            feedback.play(hui::audio::Cue::modal_open);
        }
        // The dummy's Remote Play session leaves the controller with the user (tested 2026-12-10).
        else if (focus_ == kShare && live && v.backend == "remote_play" && !v.rp_dummy.paired &&
                 v.broadcast != "live" && v.broadcast != "starting" &&
                 (v.replug == "replug" || v.replug == "unknown"))
        {
            need_replug_ = true;
            feedback.play(hui::audio::Cue::modal_open);
        }
        else if (focus_ == kShare && live)
        {
            go_live(v.broadcast != "live" && v.broadcast != "starting");
            feedback.play(hui::audio::Cue::toggle);
        }
        else if (focus_ == kLeave)
        {
            discord::Request r;
            r.kind = discord::Request::Kind::voice_leave;
            requests.push_back(r);
            feedback.play(hui::audio::Cue::back);
            return false;
        }
    }
    return true;
}

void VoiceRoom::draw(const discord::Snapshot &s, DrawList &list) const
{
    const discord::Voice &v = s.voice;
    const bool muted = v.muted || v.system_mute;
    const std::string channel = v.active() ? v.channel_id : channel_;
    const bool dm = v.active() ? v.dm() : call_in(s, channel) != nullptr;
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, kGround);

    // Title and what the room is doing.
    ui::text(list, ink_.fonts.display, fit(ink_.fonts.display, room_title(s, channel), 60.0f, 1200.0f), kMargin,
             kTitleBaseline, 60.0f, kText);
    const std::string calling = calling_who(s, channel);
    const bool here = v.active() && v.channel_id == channel;
    if (!calling.empty())
        ui::text(list, ink_.fonts.regular, "Calling " + calling + "…", kMargin, 150.0f, 28.0f, kDim);
    else if (here)
    {
        list.circle(kMargin + 9.0f, 140.0f, 9.0f, kCoral);
        const std::string line = std::to_string(v.member_count) + (dm ? " in call" : " in voice") +
                                 (v.state == discord::VoiceState::connected ? " · " + elapsed_text(s.now_ms - v.since_ms)
                                                                              : std::string());
        ui::text(list, ink_.fonts.regular, line, kMargin + 28.0f, 150.0f, 28.0f, kDim);
        if (v.state == discord::VoiceState::connected)
        {
            // The meter sits after the line: "Mic" then the bar.
            const float x = kMargin + 28.0f + ink_.fonts.regular.measure(line, 28.0f) + 40.0f;
            ui::text(list, ink_.fonts.regular, "Mic", x, 150.0f, 24.0f, kDim);
            mic_meter(list, x + 66.0f, 143.0f, 200.0f, v.mic_level, muted);
        }
    }
    else
        ui::text(list, ink_.fonts.regular, "Not in voice", kMargin, 150.0f, 28.0f, kDim);
    if (here && v.state == discord::VoiceState::error)
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, v.error, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 kDnd);
    else if (here && !v.broadcast.empty() && v.broadcast != "off")
    {
        // Go Live: what it is doing, or why it stopped.
        const bool failed = v.broadcast == "error";
        const std::string line = v.broadcast == "live" && !v.broadcast_notice.empty()
                                     ? "Live · " + v.broadcast_notice
                                 : v.broadcast == "live" && v.effective_owner == "remote_play"
                                     ? "Live · controller mic, speaker and game input"
                                 : v.broadcast == "live" && v.effective_owner == "controller"
                                     ? "Live · call audio on the controller"
                                 : v.broadcast == "live"     ? "Live"
                                 : v.broadcast == "starting" ? "Going live…"
                                                             : v.broadcast_error;
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 failed ? kDnd : kDim);
    }
    else if (false && here) // parked with controller audio
    {
        // Where the call's audio is.
        const bool missing = v.controller == "missing";
        const std::string line = v.controller == "on" ? "Audio on the controller"
                                 : missing ? "Plug the controller in by USB to use its mic and speaker"
                                           : "Audio on the TV · in a game it moves to a USB controller";
        const bool failed = missing;
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 26.0f, 1300.0f), kMargin, 196.0f, 26.0f,
                 failed ? kDnd : kDim);
    }

    // The connection, always in the top right.
    const std::string link = here ? connection_text(v) : std::string("Not connected");
    const float right = 1920.0f - kMargin;
    const float pw = ink_.fonts.regular.measure(link, 24.0f) + 84.0f;
    const Rect pill{right - pw, 46.0f, pw, 64.0f};
    list.rounded_rect(pill, 32.0f, kRaised);
    list.circle(pill.x + 36.0f, pill.cy(), 9.0f, here ? connection_dot(v) : kFaint);
    ui::text(list, ink_.fonts.regular, link, pill.x + 60.0f, pill.cy() + 9.0f, 24.0f, kText);

    // Faces.
    const std::vector<Face> people = faces_in(s, channel);
    const bool chip = people.size() > kMaxCells;
    const std::size_t shown = chip ? kMaxCells - 1 : people.size();
    for (std::size_t i = 0; i < shown; ++i)
    {
        const float cx = kMargin + kFaceR + static_cast<float>(i % kCols) * kCellW;
        const float cy = kRowY + static_cast<float>(i / kCols) * kRowGap;
        draw_face(list, ink_, people[i], cx, cy);
    }
    if (chip)
    {
        const std::size_t i = shown;
        const float cx = kMargin + kFaceR + static_cast<float>(i % kCols) * kCellW;
        const float cy = kRowY + static_cast<float>(i / kCols) * kRowGap;
        list.circle(cx, cy, kFaceR, kRaised);
        ui::text(list, ink_.fonts.semibold, "+" + std::to_string(people.size() - shown), cx, cy + 14.0f, 40.0f, kText,
                 gfx::Align::center);
    }

    // Controls. Mute and Deafen need a connection; Share is drawn faint.
    const bool usable = v.active();
    for (int c = 0; c < kControls; ++c)
    {
        const float x = kCtrlX[c];
        const bool share = false;
        const bool lit = c == kMute ? muted : c == kDeafen ? v.deafened : c == kShare ? v.broadcast == "live" : false;
        const float alpha = share || (!usable && c != kLeave) ? 0.4f : 1.0f;
        list.push_opacity(alpha);
        Color fill = kRaised;
        if (c == kLeave)
            fill = kDnd;
        else if (lit)
            fill = kRaisedHigh;
        list.circle(x, kCtrlY, kCtrlR, fill);
        switch (c)
        {
        case kMute:
            if (muted)
                mic_off(list, x, kCtrlY, 56.0f, kDnd);
            else
                mic(list, x, kCtrlY, 56.0f, kOnline);
            break;
        case kDeafen:
            headphones(list, x, kCtrlY, 56.0f, kText, v.deafened);
            break;
        case kAudio:
            // Three mixer sliders: device and level choices, unlike Deafen's headphones.
            for (int i = 0; i < 3; ++i)
            {
                const float sx = x + (i - 1) * 16.0f, knob = kCtrlY + (i == 1 ? 10.0f : -10.0f);
                list.line(sx, kCtrlY - 24.0f, sx, kCtrlY + 24.0f, 4.0f, kText);
                list.circle(sx, knob, 7.0f, kText);
            }
            break;
        case kShare:
            monitor(list, x, kCtrlY, 52.0f, kText);
            break;
        case kLeave:
            hang_up(list, x, kCtrlY, 52.0f, kText);
            break;
        }
        const char *label = c == kMute ? (muted ? "Unmute" : "Mute")
                            : c == kDeafen ? (v.deafened ? "Undeafen" : "Deafen")
                            : c == kAudio ? "Audio"
                            : c == kShare ? (v.broadcast == "live" || v.broadcast == "starting" ? "Stop live" : "Go Live")
                                          : "Leave";
        ui::text(list, ink_.fonts.semibold, label, x, kCtrlY + kCtrlR + 50.0f, 26.0f, kText, gfx::Align::center);
        list.pop_opacity();
        if (focus_ == c)
            focus_outline(list, {x - kCtrlR - 6.0f, kCtrlY - kCtrlR - 6.0f, 2 * kCtrlR + 12.0f, 2 * kCtrlR + 12.0f},
                          kCtrlR + 6.0f, 1.0f);
    }

    const ui::Hint hints[] = {{ui::Button::cross, "Select"},
                              {ui::Button::circle, "Back"},
                              {ui::Button::square, "Mute"},
                              {ui::Button::triangle, "Deafen"}};
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = kHintsBaseline;
    layout.item_gap = 38.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints, 4, right, true, layout);

    if (audio_open_)
    {
        const bool input_device = audio_row_ == 0;
        const auto devices = discord::audio_devices(s, input_device);
        const int n = static_cast<int>(devices.size());
        const int selected = discord::audio_device_selected(s, input_device, devices);
        const int focused_idx = audio_list_ ? find_audio_focus(devices) : -1;
        const int anchor = focused_idx >= 0 ? focused_idx : (n > 0 ? std::clamp(audio_at_, 0, n - 1) : 0);
        const int first = anchor / 6 * 6;
        const int count = audio_list_ ? std::min(6, std::max(0, n - first)) : 2;
        const Rect panel{650.0f, kCtrlY - 136.0f - count * 68.0f, 620.0f, 76.0f + count * 68.0f};
        list.shadow(panel, 20.0f, 40.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(panel, 20.0f, kRaised);
        ui::text(list, ink_.fonts.semibold, audio_list_ ? (input_device ? "Input device" : "Output device") : "Audio",
                 panel.x + 28.0f, panel.y + 48.0f, 30.0f, kText);
        for (int i = 0; i < count; ++i)
        {
            const Rect r{panel.x + 16.0f, panel.y + 68.0f + i * 68.0f, panel.w - 32.0f, 60.0f};
            const bool focused = audio_list_ ? (focused_idx >= 0 && first + i == focused_idx) : i == audio_row_;
            if (focused) list.rounded_rect(r, 12.0f, kRaisedHigh);
            if (audio_list_)
            {
                list.circle(r.x + 26.0f, r.cy(), 10.0f, kDim);
                list.circle(r.x + 26.0f, r.cy(), 7.0f, kRaised);
                if (first + i == selected) list.circle(r.x + 26.0f, r.cy(), 5.0f, kCoral);
                ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, devices[first + i].name, 26.0f, r.w - 80.0f),
                         r.x + 52.0f, r.cy() + 9.0f, 26.0f, kText);
            }
            else
            {
                const auto options = discord::audio_devices(s, i == 0);
                const int saved = discord::audio_device_selected(s, i == 0, options);
                ui::text(list, ink_.fonts.regular, i == 0 ? "Input device" : "Output device", r.x + 16.0f,
                         r.cy() + 9.0f, 26.0f, kText);
                // "Automatic (DAC)" closed shows the device itself; the open list keeps the full label.
                std::string shown = options[saved].name;
                if (shown.size() > 12 && shown.rfind("Automatic (", 0) == 0 && shown.back() == ')')
                    shown = shown.substr(11, shown.size() - 12);
                ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, shown, 24.0f, 300.0f),
                         r.x + r.w - 38.0f, r.cy() + 9.0f, 24.0f, kDim, gfx::Align::right);
                chevron(list, r.x + r.w - 22.0f, r.cy(), kDim);
            }
            if (focused) focus_outline(list, r, 12.0f, 1.0f);
        }
    }

    if (relay_wait_ || s.overlay_pick.result == "pending")
        ui::text(list, ink_.fonts.regular, "Loading the overlay…", right, 150.0f, 24.0f, kDim, gfx::Align::right);
    else if (relay_notice_ > 0.0f)
        ui::text(list, ink_.fonts.regular,
                 s.relay_pick_error.empty() ? "The overlay didn’t load. Source unchanged." : s.relay_pick_error,
                 right, 150.0f, 24.0f, kDnd, gfx::Align::right);
    if (relay_prompt_)
        confirm_card(list, ink_, "Overlay needs to be loaded",
                     "To capture your mic and send call audio to the TV or controller while the app is paused or a game is running, "
                     "the app loads the in-game overlay. The home screen restarts.", "Load overlay", "Dismiss");

    if (need_pair_ && v.backend == "remote_play") // Remote Play needs pairing: Cross goes there
    {
        list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
        const Rect card{510.0f, 300.0f, 900.0f, 440.0f};
        list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(card, 28.0f, kRaised);
        ui::text(list, ink_.fonts.display, "Pair Go Live first", card.x + 56.0f, card.y + 92.0f, 48.0f, kText);
        ui::paragraph(list, ink_.fonts.regular,
                      "Remote Play needs pairing once with this console. Open "
                      "Settings, Go Live, Pairing, and enter the PIN from the PS5's Link Device "
                      "screen. Remote Play must be on for a console user signed in to PSN.",
                      card.x + 58.0f, card.y + 150.0f, 26.0f, card.w - 116.0f, 38.0f, kDim, 6, gfx::Align::left);
        const ui::Hint pair_hints[] = {{ui::Button::cross, "Open Settings"}, {ui::Button::circle, "Close"}};
        ui::HintLayout l = layout;
        l.cy = card.y + card.h - 44.0f;
        ui::draw_hints(list, ink_.fonts, hint_glyphs(), pair_hints, 2, card.x + card.w - 48.0f, true, l);
    }
    if (need_replug_ && v.backend == "remote_play") // Includes the controller-audio worker's handback.
        confirm_card(list, ink_, "Replug your controller",
                     v.replug == "unknown"
                         ? "The console can't tell how your controller is connected. If USB call audio used it since it "
                           "was plugged in, unplug and replug it first, or the PS button may end the stream."
                         : "USB call audio has used your controller since it was last plugged in. Unplug its USB cable "
                           "and plug it back in first, or the PS button may ask who is using it and end the "
                           "stream.",
                     "Go Live");
}

void draw_incoming(DrawList &list, const Ink &ink, const discord::Snapshot &s, const discord::Call &call)
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.72f));
    const Rect card{560.0f, 268.0f, 800.0f, 520.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, kRaised);
    const discord::User caller = person_for(s, call.peer_id);
    const float cx = card.cx(), cy = card.y + 136.0f;
    list.ring(cx, cy, 104.0f, 5.0f, kCoral);
    discord::User face = caller;
    face.voice_room.clear();
    avatar(list, ink, face, cx, cy, 94.0f, false);
    ui::text(list, ink.fonts.semibold, "Incoming call", cx, card.y + 292.0f, 26.0f, kCoral, gfx::Align::center);
    ui::text(list, ink.fonts.display, fit(ink.fonts.display, caller.name, 52.0f, card.w - 80.0f), cx, card.y + 364.0f,
             52.0f, kText, gfx::Align::center);
    ui::text(list, ink.fonts.regular, "Direct voice call", cx, card.y + 410.0f, 25.0f, kDim, gfx::Align::center);
    const ui::Hint hints[] = {{ui::Button::cross, "Answer"}, {ui::Button::circle, "Decline"}};
    ui::HintLayout layout;
    layout.size = 32.0f;
    layout.text_size = 22.0f;
    layout.cy = card.y + card.h - 50.0f;
    layout.item_gap = 34.0f;
    ui::draw_hints(list, ink.fonts, hint_glyphs(), hints, 2, card.x + card.w - 40.0f, true, layout);
}

} // namespace screens
