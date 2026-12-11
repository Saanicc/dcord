// ps5-discord - Settings (framework frame 11).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Section focus shows a list and row preview. Row focus shows an icon rail,
// wider rows and contextual help; descriptions never appear inside rows.
// Controls are cards; facts (who is signed in, the version) stay plain text.
// Every row can receive focus for help. D-pad up/down moves, right (or Cross) enters the rows, left or Circle
// leaves them; on a slider or a choice left/right change it. Cross opens choices. Circle on the sections
// leaves the screen.

#include "screens/settings.hpp"
#include "../../../src/settings_help_lookup.h"
#include "../../../overlay/src/app/overlay_buttons.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "core/save_file.hpp"
#include "core/version.hpp"
#include "screens/style.hpp"

namespace screens
{

namespace
{

using namespace style;
namespace gfx = hui::gfx;
namespace ui = hui::ui;
using hui::Action;
using hui::Direction;

enum class Act
{
    none,
    pair,
    sign_out,
    quit,
    update, // Check for updates, or open the update dialog
    restore, // the previous version back (asks first)
    pref, // a console-side setting (Row::key, discord::Prefs)
    bt_power,
    bt_devices, // the headset dialog
    usb_devices, // the Manual USB headset device picker
    overlay_reload,
    ui_volume,
    sfx_volume,
    motion,
    swap,
};

enum class Kind
{
    info,   // text only
    value,  // a value at the right, with a chevron when it opens something
    choice, // one of a few values, left/right picks
    toggle,
    slider, // 0..10, shown as a percentage
    button,
};

struct Row
{
    Kind kind = Kind::info;
    std::string title, desc, value;
    int level = 0;
    bool on = false;
    bool soon = false; // not in this build: drawn faint, not focusable
    Act act = Act::none;
    int percent = 10;   // a slider's step in percent
    bool meter = false; // live mic level, shown in the help pane during a call
    const char *key = nullptr;             // Act::pref: the setting
    const char *const *options = nullptr;  // a choice's values, level indexes them
    int count = 0;
    const char *help_id = nullptr;
};

constexpr const char *kOverlayOpen[] = {"Hold Options", "Custom buttons"};
// Prefs::golive_quality. Remote Play streams 1080p at most.
constexpr const char *kQualities[] = {"720p · 30 fps", "720p · 60 fps", "1080p · 30 fps", "1080p · 60 fps"};
constexpr const char *kMethods[] = {"Hardware encoder", "Remote Play"};
// Prefs::golive_bitrate: 0 follows the quality (the core's broadcast.c recommended_mbps), level n
// is n + 1 Mbit/s. Custom stops at what the stream tells Discord it may send: 10 Mbit/s at 720p,
// 20 at 1080p (src/stream.c max_bitrate).
constexpr const char *kBitrates[] = {"Recommended", "2 Mbit/s",  "3 Mbit/s",  "4 Mbit/s",  "5 Mbit/s",
                                     "6 Mbit/s",    "7 Mbit/s",  "8 Mbit/s",  "9 Mbit/s",  "10 Mbit/s",
                                     "11 Mbit/s",   "12 Mbit/s", "13 Mbit/s", "14 Mbit/s", "15 Mbit/s",
                                     "16 Mbit/s",   "17 Mbit/s", "18 Mbit/s", "19 Mbit/s", "20 Mbit/s"};
constexpr int kRecommendedMbps[] = {4, 6, 6, 8}; // per golive_quality, as the core's broadcast.c

Row bitrate_row(int quality, int level)
{
    const int q = std::clamp(quality, 0, 3);
    const int count = q >= 2 ? 20 : 10; // up to 20 or 10 Mbit/s
    Row r{Kind::choice, "Bitrate", "", "", 0};
    r.level = std::clamp(level, 0, count - 1);
    r.value = kBitrates[r.level];
    const std::string rec = std::to_string(kRecommendedMbps[q]) + " Mbit/s";
    r.desc = r.level ? "Recommended for this quality: " + rec + ". Lower it if viewers stutter."
                     : rec + " for this quality. Lower it if viewers stutter.";
    r.act = Act::pref;
    r.key = "golive_bitrate";
    r.options = kBitrates;
    r.count = count;
    return r;
}
// Prefs::notify_server and quiet_hours (the core's notify.c has the same hours).
constexpr const char *kServerMessages[] = {"Off", "Follow Discord", "All messages"};
// Prefs::bt_handsfree: the headset in calls (overlay/src/app/discord_app.inc says the same).
constexpr const char *kCallModes[] = {"High quality", "Low latency"};
// Integer route and USB mode preferences.
constexpr const char *kUsbModes[] = {"Automatic", "Always", "Manual", "Off"};
constexpr const char *kUsbHelp[] = {"Uses devices the PS5 can't.", "Takes PS5-supported devices during calls. Experimental.",
                                    "Uses saved device; takes PS5-supported devices during calls. Experimental.", "USB audio is off; devices stay listed."};
// Prefs::call_game_audio: game sound on external headsets during calls.
constexpr const char *kCallGameAudio[] = {"Off", "Lowered while talking", "Full"};
// Prefs::overlay_glance.
constexpr const char *kGlance[] = {"Off", "While someone talks", "Always"};
constexpr const char *kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
constexpr const char *kHold[] = {"0.3 s", "0.4 s", "0.5 s", "0.6 s", "0.7 s", "0.8 s", "0.9 s",
                                 "1.0 s", "1.1 s", "1.2 s", "1.3 s", "1.4 s", "1.5 s"};
constexpr const char *kQuiet[] = {"Off", "22:00 – 07:00", "23:00 – 08:00", "00:00 – 08:00", "21:00 – 06:00"};

template <int N>
Row choice_row(const char *title, const char *desc, const char *key, const char *const (&options)[N], int level)
{
    Row r{Kind::choice, title, desc, options[std::clamp(level, 0, N - 1)], std::clamp(level, 0, N - 1)};
    r.act = Act::pref;
    r.key = key;
    r.options = options;
    r.count = N;
    return r;
}

std::string usb_device_label(const discord::UsbAudioDevice &d)
{
    if (!d.name.empty()) return d.name;
    char id[32];
    std::snprintf(id, sizeof id, "USB audio %04x:%04x", d.vid, d.pid);
    return id;
}

std::vector<discord::UsbAudioDevice> usb_choices(const discord::Snapshot &s)
{
    auto devices = s.voice.usb_devices;
    bool found = false;
    for (const auto &d : devices)
        found |= d.vid == s.prefs.usb_headset_vid && d.pid == s.prefs.usb_headset_pid;
    if (!found && (s.prefs.usb_headset_vid || s.prefs.usb_headset_pid))
        devices.push_back({s.prefs.usb_headset_vid, s.prefs.usb_headset_pid, "", false, false, false, false, "Not connected"});
    return devices;
}

Row toggle_row(const char *title, const char *desc, const char *key, bool on)
{
    Row r{Kind::toggle, title, desc, "", 0, on};
    r.act = Act::pref;
    r.key = key;
    return r;
}

struct Section
{
    const char *name;
    const char *about;
};

constexpr Section kSections[] = {
    {"Account", "Who is signed in on this console."},
    {"Voice", "Your microphone and the call's sound."},
    {"Headsets", "USB and Bluetooth headsets for games and calls."},
    {"Go Live", "Streaming your game to the call."},
    {"Overlay", "Your call over your games, without leaving them."},
    {"Notifications", "What shows a banner while you are elsewhere."},
    {"Sounds and controls", "How the app sounds and moves."},
    {"Privacy", "What is kept on the console and who can see it."},
    {"About", "This build and where it comes from."},
};
constexpr int kSectionCount = sizeof kSections / sizeof *kSections;

std::vector<Row> build_rows(int section, const discord::Snapshot &s, const hui::Settings &app, const std::string &version)
{
    const discord::Voice &v = s.voice;
    switch (section)
    {
    case 0:
        return {
            {Kind::value, "Account", "Your Discord account on this console.", s.me.name},
            {Kind::button, "Sign out",
             s.sign_out_error.empty() ? "Ends this session with Discord and forgets it here." : s.sign_out_error,
             "Sign out", 0, false, false, Act::sign_out},
            {Kind::button, "Quit Dcord",
             "Stops calls and alerts. To keep them on, start a game or press PS, then Close app on Dcord in the console menu.",
             "Quit",
             0, false, false, Act::quit},
        };
    case 1: {
        Row mic{Kind::slider, "Microphone volume", "How loud you are in calls. Join one to see your level here.", "",
                s.prefs.mic_gain, false, false, Act::pref};
        mic.key = "mic_gain";
        mic.percent = 20;
        mic.meter = v.active();
        Row sensitivity{Kind::slider, "Microphone sensitivity", "Higher picks up quieter speech and more background noise.", "",
                        s.prefs.mic_sensitivity, false, false, Act::pref};
        sensitivity.key = "mic_sensitivity";
        Row heard{Kind::slider, "Call volume",
                  "How loud the others sound to you.", "",
                  s.prefs.call_volume, false, false, Act::pref};
        heard.key = "call_volume";
        heard.percent = 20;
        Row headphones{Kind::slider, "Headset volume",
                       "Bluetooth and USB headphones. TV / Controller uses the PS5 volume.", "",
                       s.prefs.headset_volume, false, false, Act::pref};
        headphones.key = "headset_volume";
        return {mic, sensitivity, heard, headphones,
                choice_row("Game sound during calls", "", "call_game_audio", kCallGameAudio, s.prefs.call_game_audio),
                toggle_row("Mute TV when using a headset", "", "mute_tv", s.prefs.mute_tv)};
    }
    case 3: {
        std::vector<Row> rows = {
            choice_row("Stream quality", "From the next Go Live on. Above 720p · 30 fps may need Nitro.",
                       "golive_quality", kQualities, s.prefs.golive_quality),
            bitrate_row(s.prefs.golive_quality, s.prefs.golive_bitrate),
            choice_row("Capture method", "", "golive_method", kMethods, s.prefs.golive_method),
        };
        if (s.prefs.golive_method == 1)
        {
            rows.push_back(toggle_row("H.265 (experimental)", "", "golive_h265", s.prefs.golive_h265));
            const discord::RemotePlayDummy &d = v.rp_dummy;
            const std::string val = d.paired && d.in_use     ? "Paired (dummy)"
                                    : d.paired               ? "Dummy paired"
                                    : d.exists && !d.activated ? "Needs activation"
                                    : d.exists               ? "Not paired"
                                                             : "No dummy user";
            const std::string desc =
                d.paired && d.in_use
                    ? "Remote Play runs as dcord-live-dummy; your controller stays yours."
                    : d.paired
                          ? "Select dcord-live-dummy for Go Live; otherwise the hardware encoder runs."
                          : d.exists && !d.activated
                                ? "Offline-activate dcord-live-dummy and reboot the PS5 before pairing."
                                : d.exists
                                      ? "Pair dcord-live-dummy to enable Remote Play fallback."
                                      : "Create and offline-activate dcord-live-dummy; otherwise the hardware encoder runs.";
            rows.push_back({Kind::value, "Pairing", desc, val, 0, false, false, Act::pair});
        }
        return rows;
    }
    case 2: {
        std::vector<Row> rows = {
            choice_row("USB headset", kUsbHelp[std::clamp(s.prefs.usb_headset, 0, 3)], "usb_headset", kUsbModes, s.prefs.usb_headset),
        };
        if (s.prefs.usb_headset == 2)
        {
            Row device{Kind::value, "USB headset device", "Select a connected USB audio device.", "None", 0, false, false, Act::usb_devices};
            for (const auto &d : usb_choices(s))
                if (d.vid == s.prefs.usb_headset_vid && d.pid == s.prefs.usb_headset_pid)
                {
                    device.value = usb_device_label(d);
                    device.desc = d.reason.empty() ? (d.active ? "In use" : "Saved USB headset device") : d.reason;
                    break;
                }
            rows.push_back(device);
        }
        const discord::Bluetooth &b = s.bt;
        if (b.state.empty() || b.state == "unavailable")
        {
            rows.push_back({Kind::info, "Bluetooth", "Not in this build.", ""});
            return rows;
        }
        Row power{Kind::toggle, "Bluetooth",
                  !b.enabled                    ? "Off"
                  : b.on                        ? b.adapter
                  : !b.message.empty() && std::isupper(static_cast<unsigned char>(b.message[0])) ? b.message
                                                : "Starting the adapter…",
                  "", 0, b.enabled, false, Act::bt_power};
        if (!b.on)
        {
            rows.push_back(power);
            return rows;
        }
        Row headset{Kind::value, "Bluetooth headset", "", "None", 0, false, false, Act::bt_devices};
        if (!b.name.empty())
        {
            headset.value = b.name;
            headset.desc = b.mic == "failed"       ? "Its mic did not start, so calls use hands-free"
                           : b.route == "airpods"  ? "Sound and mic in high quality"
                           : b.route == "a2dp"     ? "Calls switch it to hands-free"
                                                   : "Hands-free for this call";
            if (b.delay_ms > 0 && b.route != "hands-free")
                headset.desc += " · " + std::to_string(b.delay_ms) + " ms delay";
        }
        else if (b.state == "connecting")
            headset.value = "Connecting…", headset.desc = "A paired headset is coming on.";
        else
            headset.desc = "Select to connect or pair one.";
        rows.insert(rows.end(), {power, headset});
        rows.push_back(choice_row("Bluetooth call mode", "", "bt_handsfree", kCallModes, s.prefs.bt_handsfree ? 1 : 0));
        return rows;
    }
    case 4: {
        const std::string &st = s.overlay_state;
        if (st.empty())
            return {{Kind::info, "Overlay", "Not in this build.", ""}};
        Row on = toggle_row("Overlay",
                            !s.prefs.overlay      ? "Off"
                            : st == "running"     ? "Loaded and ready"
                            : st == "outdated"    ? "An update is ready. Reload it below."
                            : st == "starting"    ? "Loading…"
                            : st == "reloading"   ? "Reloading the home screen…"
                                                  : "Not loaded. Reload it below.",
                            "overlay", s.prefs.overlay);
        Row reload{Kind::button, "Reload overlay",
                   st == "reloading" ? "Reloading the home screen…" : "",
                   "Reload", 0, false, false, Act::overlay_reload}; // the core refuses one while reloading
        Row open = choice_row("Overlay button", "", "overlay_open", kOverlayOpen, s.prefs.overlay_open);
        if (s.prefs.overlay_open) {
            char names[512];
            oui::combo_text(s.prefs.overlay_combo, names, sizeof names);
            open.value = names;
        }
        return {
            on, open,
            choice_row("Button hold time", "", "overlay_hold", kHold, s.prefs.overlay_hold),
            choice_row("Speaker card", "", "overlay_glance", kGlance, s.prefs.overlay_glance),
            choice_row("Speaker card position", "", "overlay_card_corner", kCorners, s.prefs.overlay_card_corner),
            choice_row("Live badge position", "", "overlay_pill_corner", kCorners, s.prefs.overlay_pill_corner),
            toggle_row("Load when Dcord starts", "", "overlay_autoload", s.prefs.overlay_autoload),
            reload,
        };
    }
    case 5:
        return {
            toggle_row("DMs and mentions", "DMs and @mentions. Chats muted in Discord stay quiet.", "notify_dm", s.prefs.notify_dm),
            choice_row("Server messages", "As in Discord follows each server's notification setting.",
                       "notify_server", kServerMessages, s.prefs.notify_server),
            toggle_row("Notifications while gaming", "When a game covers the app, the PS5 shows who wrote.",
                       "notify_system", s.prefs.notify_system),
            toggle_row("Notifications while streaming", "Off keeps your messages off your stream.", "notify_live",
                       s.prefs.notify_live),
            choice_row("Quiet hours", "No sounds and no PS5 alerts; banners in the app still show.", "quiet_hours",
                       kQuiet, s.prefs.quiet_hours),
        };
    case 6:
        return {
            {Kind::slider, "Navigation sounds", "Moving around, selecting and going back.", "", app.ui_volume, false, false,
             Act::ui_volume},
            {Kind::slider, "Notification sounds", "Calls, banners and other cues.", "", app.sfx_volume, false, false,
             Act::sfx_volume},
            {Kind::toggle, "Reduce motion", "Fewer and shorter animations.", "", 0, app.reduced_motion, false,
             Act::motion},
            {Kind::toggle, "Swap Cross and Circle", "Circle selects, Cross goes back.", "", 0, app.swap_confirm, false,
             Act::swap},
        };
    case 7:
        return {
            toggle_row("Share game activity", "Your PS5 game on Discord. Covers: prosperopatches.com",
                       "share_game", s.prefs.share_game),
            {Kind::info, "Data on this console",
             "Your sign-in is encrypted to this console, and nothing on your network can reach the app.", ""},
        };
    default: {
        const discord::Update &u = s.update;
        // An older core has no update object: no row.
        std::vector<Row> rows{{Kind::value, "Version", "", version.empty() ? "development" : version}};
        if (!u.state.empty())
        {
            const bool open = u.state == "available" || u.state == "ready" || u.state == "downloading" ||
                              u.state == "unpacking";
            std::string desc = u.state == "checking"      ? "Checking..."
                               : u.state == "available"   ? "Version " + u.version + " available"
                               : u.state == "downloading" ? "Downloading " + std::to_string(u.total > 0 ? u.done * 100 / u.total : 0) + "%"
                               : u.state == "unpacking"   ? "Unpacking..."
                               : u.state == "ready"       ? "Ready: restart to finish"
                               : u.state == "applying"    ? "Restarting..."
                               : u.state == "restoring"   ? "Rolling back..."
                               : u.state == "failed"      ? (u.error.empty() ? "The last update failed" : u.error)
                               : !u.error.empty()         ? u.error
                               : !u.check_error.empty()   ? u.check_error
                                                          : "Up to date";
            rows.push_back({Kind::button, "Updates", desc, open ? "Open" : "Check", 0, false, false, Act::update});
            if (!u.previous.empty() && u.state == "none")
                rows.push_back({Kind::button, "Previous version", "Roll back to " + u.previous, "Roll back", 0, false,
                                false, Act::restore});
        }
        rows.insert(rows.end(), {
            {Kind::value, "License", "", "AGPL-3.0"},
            {Kind::value, "Source", "", "github.com/abhi245y/dcord"},
            {Kind::value, "Emoji", "", "Twemoji, CC-BY 4.0"},
        });
        return rows;
    }
    }
}

const char *row_help_id(const Row &row)
{
    if (row.key) return row.key;
    switch (row.act) {
    case Act::pair: return "golive_pairing";
    case Act::sign_out: return "sign_out";
    case Act::quit: return "quit";
    case Act::bt_power: return "bluetooth";
    case Act::bt_devices: return "bt_device";
    case Act::usb_devices: return "usb_device";
    case Act::overlay_reload: return "reload_overlay";
    case Act::update: return "updates";
    case Act::restore: return "previous_version";
    case Act::ui_volume: return "ui_volume";
    case Act::sfx_volume: return "sfx_volume";
    case Act::motion: return "reduced_motion";
    case Act::swap: return "swap_confirm";
    default: break;
    }
    if (row.title == "Account") return "account";
    if (row.title == "Bluetooth") return "bluetooth";
    if (row.title == "Overlay") return "overlay";
    if (row.title == "Data on this console") return "privacy_data";
    if (row.title == "Version") return "version";
    if (row.title == "License") return "license";
    if (row.title == "Source") return "source";
    if (row.title == "Emoji") return "emoji";
    return nullptr;
}

std::vector<Row> rows_for(int section, const discord::Snapshot &s, const hui::Settings &app, const std::string &version)
{
    auto rows = build_rows(section, s, app, version);
    for (auto &row : rows) {
        row.help_id = row_help_id(row);
        const bool live = row.act == Act::bt_power || row.act == Act::bt_devices || row.act == Act::usb_devices ||
                          row.act == Act::pair || row.act == Act::update || row.act == Act::restore ||
                          row.act == Act::overlay_reload ||
                          (row.key && (!std::strcmp(row.key, "overlay") || !std::strcmp(row.key, "golive_bitrate"))) ||
                          (row.title == "Bluetooth") || row.title == "Overlay";
        if (!live) row.desc.clear();
        if (row.act == Act::sign_out) row.desc = s.sign_out_error;
    }
    return rows;
}

bool focusable(const Row &r)
{
    return !r.soon;
}

// ---- drawing pieces ------------------------------------------------------------

constexpr float kSecX = kMargin, kSecY = 140.0f, kSecW = 500.0f, kSecH = 84.0f, kSecGap = 12.0f; // nine fit above 994
constexpr float kPanelX = 620.0f, kPanelY = 124.0f, kPanelW = 1920.0f - kMargin - kPanelX, kPanelH = 870.0f;
constexpr float kRowX = kPanelX + 32.0f, kRowW = kPanelW - 64.0f, kRowY = 282.0f, kRowH = 96.0f, kRowGap = 12.0f;
constexpr float kScrollMargin = 12.0f;

// Content coordinates include room for the focus outline at both ends.
struct SettingsLayout {
    float section_width, panel_x, panel_width, row_width;
};
constexpr SettingsLayout settings_layout(bool in_rows)
{
    return in_rows ? SettingsLayout{96.0f, 192.0f, 1240.0f, 1176.0f}
                   : SettingsLayout{kSecW, kPanelX, kPanelW, kRowW};
}

Rect section_rect(int index, bool in_rows = false)
{
    return {kScrollMargin, kScrollMargin + index * (kSecH + kSecGap), settings_layout(in_rows).section_width, kSecH};
}

Rect row_rect(int index, bool in_rows = false)
{
    return {kScrollMargin, kScrollMargin + index * (kRowH + kRowGap), settings_layout(in_rows).row_width, kRowH};
}

constexpr float kOptionH = 52.0f, kDropPadding = 8.0f, kDropGap = 8.0f;
struct DropdownLayout
{
    Rect rect;
    int visible, first;
};

DropdownLayout dropdown_layout(const Rect &anchor, int count, int option)
{
    const float top = kRowY, bottom = kPanelY + kPanelH - 16.0f;
    const float below = std::max(0.0f, bottom - anchor.y - anchor.h - kDropGap);
    const float above = std::max(0.0f, anchor.y - kDropGap - top);
    const float wanted = std::min(count, 8) * kOptionH + 2 * kDropPadding;
    const bool upwards = wanted > below && above > below;
    const float room = upwards ? above : below;
    const int visible = std::min({count, 8, std::max(1, static_cast<int>((room - 2 * kDropPadding) / kOptionH))});
    const float height = visible * kOptionH + 2 * kDropPadding;
    const float y = upwards ? anchor.y - kDropGap - height : anchor.y + anchor.h + kDropGap;
    return {{anchor.x + anchor.w - 440.0f, std::clamp(y, top, bottom - height), 408.0f, height},
            visible, std::clamp(option - visible + 1, 0, count - visible)};
}

// Wrap at word boundaries. An unusually long single word is scaled to fit,
// never cut or ellipsized. Returns the next baseline.
float help_paragraph(DrawList &list, const hui::ui::FontRef &font, const std::string &text,
                     float x, float y, float size, float width, Color color)
{
    std::string line;
    auto draw = [&]() {
        const float measured = font.measure(line, size);
        const float actual = measured > width ? size * width / measured : size;
        ui::text(list, font, line, x, y, actual, color);
        y += size * 1.4f;
        line.clear();
    };
    for (std::size_t at = 0; at < text.size();) {
        if (text[at] == '\n') { draw(); ++at; continue; }
        if (text[at] == ' ') { ++at; continue; }
        const auto end = text.find_first_of(" \n", at);
        const auto word = text.substr(at, end == std::string::npos ? end : end - at);
        const auto candidate = line.empty() ? word : line + " " + word;
        if (!line.empty() && font.measure(candidate, size) > width) draw();
        if (!line.empty()) line += " ";
        line += word;
        at += word.size();
    }
    if (!line.empty()) draw();
    return y;
}

void section_icon(DrawList &list, int section, float cx, float cy, Color c)
{
    switch (section)
    {
    case 0: // a person
        list.circle(cx, cy - 9.0f, 9.0f, c);
        list.rounded_rect({cx - 15.0f, cy + 4.0f, 30.0f, 16.0f}, 8.0f, c);
        break;
    case 1:
        mic(list, cx, cy, 36.0f, c);
        break;
    case 3:
        broadcast(list, cx, cy, 40.0f, c);
        break;
    case 2:
        headphones(list, cx, cy, c);
        break;
    case 4: // two layers: the overlay over the game
        list.rounded_rect({cx - 16.0f, cy - 6.0f, 26.0f, 20.0f}, 5.0f, c);
        list.rounded_rect({cx - 8.0f, cy - 16.0f, 26.0f, 20.0f}, 5.0f, Color::rgb(0x2a2e36));
        list.rounded_rect({cx - 6.0f, cy - 14.0f, 22.0f, 16.0f}, 4.0f, c);
        break;
    case 5: // a bell
        list.rounded_rect({cx - 12.0f, cy - 14.0f, 24.0f, 24.0f}, 10.0f, c);
        list.rounded_rect({cx - 16.0f, cy + 6.0f, 32.0f, 6.0f}, 3.0f, c);
        list.circle(cx, cy + 16.0f, 4.0f, c);
        break;
    case 6:
        speaker(list, cx, cy, 40.0f, c);
        break;
    case 7:
        shield(list, cx, cy, 40.0f, c);
        break;
    default: // i
        list.circle(cx, cy - 11.0f, 3.5f, c);
        list.rounded_rect({cx - 3.0f, cy - 3.0f, 6.0f, 19.0f}, 3.0f, c);
        break;
    }
}

void toggle(DrawList &list, float right, float cy, bool on)
{
    const Rect r{right - 76.0f, cy - 20.0f, 76.0f, 40.0f};
    list.rounded_rect(r, 20.0f, on ? kCoral : kRaisedHigh);
    list.circle(on ? r.x + r.w - 20.0f : r.x + 20.0f, cy, 15.0f, Color::rgb(0xffffff));
}

void slider(DrawList &list, const Ink &ink, float right, float cy, int level, int percent)
{
    const float w = 320.0f, x = right - 110.0f - w, t = static_cast<float>(level) / 10.0f;
    list.rounded_rect({x, cy - 4.0f, w, 8.0f}, 4.0f, kRaisedHigh);
    list.rounded_rect({x, cy - 4.0f, std::max(8.0f, w * t), 8.0f}, 4.0f, kCoral);
    list.circle(x + w * t, cy, 13.0f, Color::rgb(0xffffff));
    list.circle(x + w * t, cy, 7.0f, kCoral);
    ui::text(list, ink.fonts.regular, std::to_string(level * percent) + "%", right, cy + 9.0f, 25.0f, kText,
             gfx::Align::right);
}

} // namespace

// The release the build wrote (tools/build.sh version.txt), else param.json's content version.
static std::string app_version()
{
    std::string text;
    if (hui::save::read_file("/app0/version.txt", &text, 64))
    {
        while (!text.empty() && (text.back() == '\n' || text.back() == ' '))
            text.pop_back();
        if (!text.empty())
            return text;
    }
    return hui::read_content_version("/app0/sce_sys/param.json");
}

SettingsScreen::SettingsScreen(const Ink &ink) : ink_(ink), version_(app_version())
{
    sections_scroll_.set_bounds({kSecX - kScrollMargin, kSecY - kScrollMargin,
                                 kSecW + 2.0f * kScrollMargin,
                                 kPanelY + kPanelH - kSecY + 2.0f * kScrollMargin});
    rows_scroll_.set_bounds({kRowX - kScrollMargin, kRowY - kScrollMargin,
                             kRowW + 2.0f * kScrollMargin,
                             kPanelY + kPanelH - 16.0f - kRowY + kScrollMargin});
    for (ui::ScrollArea *scroll : {&sections_scroll_, &rows_scroll_})
    {
        scroll->style.margin = kScrollMargin;
        scroll->style.clip_bleed = 0.0f; // keep the rows inside their viewport
        scroll->style.edge_fade = 0.0f;
        scroll->style.stick = false; // focus alone drives these lists
        scroll->style.on_panel = true;
        scroll->style.theme.text_muted = kDim;
        scroll->style.theme.focus = kCoral;
        scroll->style.theme.omega = 16.0f;
    }
}

void SettingsScreen::open()
{
    section_ = 0;
    row_ = 0;
    in_rows_ = false;
    dropdown_ = {};
    confirm_ = Confirm::none;
    pair_ = Pair::none;
    bt_open_ = false;
    bt_at_ = 0;
    bt_has_focus_ = false;
    bt_focus_addr_.clear();
    bt_connecting_addr_.clear();
    bt_connect_deadline_ = 0.0f;
    bt_connect_voice_seq_ = 0;
    bt_connect_awaiting_poll_ = false;
    usb_open_ = false;
    usb_at_ = 0;
    usb_has_focus_ = false;
    usb_focus_vid_ = usb_focus_pid_ = 0;
    sections_scroll_.scroll_to(0.0f, 0.0f, true);
    rows_scroll_.scroll_to(0.0f, 0.0f, true);
}

void SettingsScreen::start_pin()
{
    pair_ = Pair::pin;
    pin_sent_ = false;
    std::fill(std::begin(pin_), std::end(pin_), -1);
    pin_at_ = 0;
}

namespace
{

enum class Do
{
    use,
    pair,
    remove,
};

struct Option
{
    const char *label;
    Do act;
};

// What can be done for one console user.
std::vector<Option> options_for(const discord::Voice &v, const std::string &id)
{
    for (const discord::RemotePlayUser &u : v.rp_users)
        if (u.id == id)
        {
            if (!u.paired)
                return {{"Pair", Do::pair}};
            std::vector<Option> o;
            if (v.rp_use != u.id)
                o.push_back({"Use for Go Live", Do::use});
            if (u.on_screen) // the console pairs only the user signed in on screen
                o.push_back({"Pair again", Do::pair});
            o.push_back({"Remove pairing", Do::remove});
            return o;
        }
    return {};
}

} // namespace

// The pairing dialog. After a request the snapshot shows the old state until the next
// poll, so the first second and a half counts as "pairing".
void SettingsScreen::update_pair(const discord::Snapshot &s, const hui::InputFrame &input,
                                 hui::ui::Feedback &feedback, std::vector<discord::Request> &requests)
{
    const discord::Voice &v = s.voice;
    auto send = [&](discord::Request::Kind kind, const std::string &pin = {}) {
        discord::Request r;
        r.kind = kind;
        r.user_id = target_;
        r.content = pin;
        requests.push_back(r);
        sent_time_ = 0.0f;
    };
    const bool fresh = sent_time_ < 1.5f;
    const std::string &st = v.pair_state;
    const bool done = !fresh && st == "paired";
    if (pair_ == Pair::users)
    {
        const int n = static_cast<int>(v.rp_users.size());
        if (n > 0)
            user_at_ = std::clamp(user_at_, 0, n - 1);
        if (input.is_pressed(Action::back))
        {
            pair_ = Pair::none;
            feedback.play(hui::audio::Cue::modal_close);
        }
        else if ((input.nav == Direction::up || input.nav == Direction::down) && n > 0)
        {
            user_at_ = (user_at_ + (input.nav == Direction::down ? 1 : n - 1)) % n;
            feedback.play(hui::audio::Cue::focus);
        }
        else if (input.is_pressed(Action::confirm) && user_at_ < n)
        {
            const discord::RemotePlayUser &u = v.rp_users[user_at_];
            target_ = u.id;
            // The PS5 pairs only the user on screen: another user's account id is refused as
            // 0x80108b02 Invalid PSN ID (tested 2026-12-10 with the Go Live dummy).
            if (!u.account || (!u.paired && !u.on_screen))
                feedback.play(hui::audio::Cue::error); // needs a PSN account, and to be the user on screen
            else if (!u.paired)
            {
                pair_ = Pair::wait; // the core gets the PIN itself; the boxes only if it cannot
                send(discord::Request::Kind::remoteplay_pair);
                feedback.play(hui::audio::Cue::select);
            }
            else
            {
                pair_ = Pair::menu;
                menu_at_ = 0;
                feedback.play(hui::audio::Cue::select);
            }
        }
        return;
    }
    if (input.is_pressed(Action::back) || (done && input.is_pressed(Action::confirm)))
    {
        pair_ = Pair::users;
        feedback.play(hui::audio::Cue::back);
        return;
    }
    if (pair_ == Pair::menu)
    {
        const std::vector<Option> o = options_for(v, target_);
        const int n = static_cast<int>(o.size());
        if ((input.nav == Direction::up || input.nav == Direction::down) && n > 0)
        {
            menu_at_ = (menu_at_ + (input.nav == Direction::down ? 1 : n - 1)) % n;
            feedback.play(hui::audio::Cue::focus);
        }
        if (input.is_pressed(Action::confirm) && menu_at_ < n)
        {
            switch (o[menu_at_].act)
            {
            case Do::use:
                send(discord::Request::Kind::remoteplay_use);
                pair_ = Pair::users;
                feedback.play(hui::audio::Cue::toggle);
                break;
            case Do::pair:
                send(discord::Request::Kind::remoteplay_pair);
                pair_ = Pair::wait;
                feedback.play(hui::audio::Cue::select);
                break;
            case Do::remove:
                send(discord::Request::Kind::remoteplay_unpair);
                pair_ = Pair::users;
                feedback.play(hui::audio::Cue::favorite_off);
                break;
            }
        }
        return;
    }
    if (pair_ == Pair::wait)
    {
        if (!fresh && st == "need_pin")
            start_pin(); // the console wants its own PIN typed
        else if (!fresh && st == "error" && input.is_pressed(Action::confirm))
            send(discord::Request::Kind::remoteplay_pair);
        else if (!fresh && st == "error" && input.is_pressed(Action::west))
            start_pin();
        return;
    }
    // The PIN boxes.
    if (pin_sent_ && (fresh || st == "pairing"))
        return; // waiting for the console
    for (char c : input.typed) // a hardware keyboard types the digits straight in
    {
        if (c >= '0' && c <= '9')
        {
            pin_[pin_at_] = c - '0';
            pin_at_ = std::min(7, pin_at_ + 1);
        }
        else if (c == '\b')
        {
            if (pin_[pin_at_] < 0 && pin_at_ > 0)
                --pin_at_;
            pin_[pin_at_] = -1;
        }
    }
    if (input.nav == Direction::up || input.nav == Direction::down)
    {
        const int step = input.nav == Direction::up ? 1 : 9;
        pin_[pin_at_] = pin_[pin_at_] < 0 ? 0 : (pin_[pin_at_] + step) % 10;
        feedback.play(hui::audio::Cue::slider);
    }
    if (input.nav == Direction::left || input.nav == Direction::right)
    {
        const int next = pin_at_ + (input.nav == Direction::right ? 1 : -1);
        if (next >= 0 && next < 8)
        {
            pin_at_ = next;
            feedback.play(hui::audio::Cue::focus);
        }
        else
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
    }
    if (input.is_pressed(Action::confirm))
    {
        std::string pin;
        for (int d : pin_)
            if (d >= 0)
                pin += static_cast<char>('0' + d);
        if (pin.size() == 8)
        {
            send(discord::Request::Kind::remoteplay_pair, pin);
            pin_sent_ = true;
            feedback.play(hui::audio::Cue::select);
        }
        else
            feedback.play(hui::audio::Cue::error);
    }
}

namespace
{
bool bt_pending_valid(const discord::Bluetooth &b, const std::string &addr, float now, float deadline)
{
    return !addr.empty() && now < deadline &&
           (b.state == "connecting" || b.state == "scanning") &&
           (b.addr.empty() || b.addr == addr);
}

bool bt_row_connecting(const discord::Bluetooth &b, const discord::Bluetooth::Device &device,
                       const std::string &pending, bool awaiting_poll = false)
{
    const std::string &target = b.connecting_addr.empty() ? pending : b.connecting_addr;
    const bool active = b.state == "connecting" || (awaiting_poll && b.connecting_addr.empty() && b.state == "idle");
    return active && !target.empty() && device.addr == target &&
           (b.addr.empty() || b.addr == target);
}
} // namespace

int SettingsScreen::find_bt_focus(const discord::Bluetooth &b, int n) const
{
    if (!bt_has_focus_)
        return -1;
    for (int i = 0; i < n; ++i)
        if (b.devices[i].addr == bt_focus_addr_)
            return i;
    return -1;
}

int SettingsScreen::find_usb_focus(const std::vector<discord::UsbAudioDevice> &devices) const
{
    if (!usb_has_focus_)
        return -1;
    for (int i = 0; i < static_cast<int>(devices.size()); ++i)
        if (devices[i].vid == usb_focus_vid_ && devices[i].pid == usb_focus_pid_)
            return i;
    return -1;
}

bool SettingsScreen::bt_pending_awaiting(const discord::Bluetooth &b) const
{
    return bt_connect_awaiting_poll_ && !bt_connecting_addr_.empty() && time_ < bt_connect_deadline_ && b.on &&
           b.state == "idle" && (b.addr.empty() || b.addr == bt_connecting_addr_);
}

// The headset dialog. One headset at a time: while one is connected, the others wait.
void SettingsScreen::update_bt(const discord::Snapshot &s, const hui::InputFrame &input, hui::ui::Feedback &feedback,
                               std::vector<discord::Request> &requests)
{
    const discord::Bluetooth &b = s.bt;
    const int n = std::min(5, static_cast<int>(b.devices.size()));
    const bool busy = b.state == "scanning" || b.state == "connecting" || bt_pending_awaiting(b);
    auto send = [&](const char *what, const std::string &addr = {}) {
        discord::Request r;
        r.kind = discord::Request::Kind::bt;
        r.content = what;
        r.user_id = addr;
        requests.push_back(r);
    };
    const int focused_idx = find_bt_focus(b, n);
    if (focused_idx >= 0)
        bt_at_ = focused_idx;
    const discord::Bluetooth::Device *d = focused_idx >= 0 ? &b.devices[focused_idx] : nullptr;
    const bool this_one = b.state != "connecting" && !bt_pending_awaiting(b) && d && d->addr == b.addr;
    if (input.is_pressed(Action::back) || !b.on)
    {
        bt_open_ = false;
        bt_has_focus_ = false;
        bt_focus_addr_.clear();
        bt_connecting_addr_.clear();
        bt_connect_deadline_ = 0.0f;
        bt_connect_voice_seq_ = 0;
        bt_connect_awaiting_poll_ = false;
        feedback.play(hui::audio::Cue::modal_close);
    }
    else if ((input.nav == Direction::up || input.nav == Direction::down) && n > 0)
    {
        if (focused_idx >= 0)
            bt_at_ = (focused_idx + (input.nav == Direction::down ? 1 : n - 1)) % n;
        else if (input.nav == Direction::down)
            bt_at_ = (bt_has_focus_ && bt_at_ >= 0 && bt_at_ < n) ? bt_at_ : 0;
        else
            bt_at_ = (bt_has_focus_ && bt_at_ > 0) ? std::min(bt_at_ - 1, n - 1) : n - 1;
        bt_has_focus_ = true;
        bt_focus_addr_ = b.devices[bt_at_].addr;
        feedback.play(hui::audio::Cue::focus);
    }
    else if (input.is_pressed(Action::confirm) && d)
    {
        if (this_one)
            send("disconnect"), feedback.play(hui::audio::Cue::toggle);
        else if (busy || !b.addr.empty())
            feedback.play(hui::audio::Cue::error);
        else {
            send("connect", d->addr);
            feedback.play(hui::audio::Cue::select);
        }
    }
    else if (input.is_pressed(Action::west))
    {
        if (busy || !b.addr.empty())
            feedback.play(hui::audio::Cue::error);
        else
            send("scan"), feedback.play(hui::audio::Cue::select);
    }
    else if (input.is_pressed(Action::north) && d && d->paired)
    {
        if (busy || this_one)
            feedback.play(hui::audio::Cue::error);
        else
            send("forget", d->addr), feedback.play(hui::audio::Cue::favorite_off);
    }
}

bool SettingsScreen::update(const discord::Snapshot &s, const hui::InputFrame &input, float dt, hui::ui::Feedback &feedback,
                      std::vector<discord::Request> &requests, hui::Settings &app, bool &changed)
{
    time_ += dt;
    sent_time_ += dt;
    if (s.bt_connect.seq != bt_connect_seen_)
    {
        bt_connect_seen_ = s.bt_connect.seq;
        if (bt_open_ && s.bt_connect.accepted && !s.bt_connect.addr.empty())
        {
            bt_connecting_addr_ = s.bt_connect.addr;
            bt_connect_deadline_ = time_ + 20.0f;
            bt_connect_voice_seq_ = s.bt_connect.voice_seq;
            bt_connect_awaiting_poll_ = (s.voice_seq == s.bt_connect.voice_seq && s.bt.state == "idle");
        }
        else
        {
            bt_connecting_addr_.clear();
            bt_connect_deadline_ = 0.0f;
            bt_connect_voice_seq_ = 0;
            bt_connect_awaiting_poll_ = false;
        }
    }
    if (bt_connect_awaiting_poll_ && (s.bt.state != "idle" ||
        s.bt.message == "the paired headset did not answer" || s.bt.message.rfind("Could not connect", 0) == 0))
        bt_connect_awaiting_poll_ = false;
    if (!bt_open_ || !s.bt.on ||
        (!bt_pending_awaiting(s.bt) && !bt_pending_valid(s.bt, bt_connecting_addr_, time_, bt_connect_deadline_))) {
        bt_connecting_addr_.clear();
        bt_connect_deadline_ = 0.0f;
        bt_connect_voice_seq_ = 0;
        bt_connect_awaiting_poll_ = false;
    }
    const int previous_section = section_;
    const bool stay = handle_input(s, input, feedback, requests, app, changed);

    const std::vector<Row> rows = rows_for(section_, s, app, version_);
    const auto layout = settings_layout(in_rows_);
    sections_scroll_.set_bounds({kSecX - kScrollMargin, kSecY - kScrollMargin,
                                layout.section_width + 2 * kScrollMargin,
                                kPanelY + kPanelH - kSecY + 2 * kScrollMargin});
    rows_scroll_.set_bounds({layout.panel_x + 32 - kScrollMargin, kRowY - kScrollMargin,
                            layout.row_width + 2 * kScrollMargin,
                            kPanelY + kPanelH - 16 - kRowY + kScrollMargin});
    sections_scroll_.set_content_size(sections_scroll_.bounds().w,
                                      kSectionCount * (kSecH + kSecGap) - kSecGap + 2.0f * kScrollMargin);
    const float rows_height = rows.empty() ? 0.0f
        : static_cast<float>(rows.size()) * (kRowH + kRowGap) - kRowGap + 2.0f * kScrollMargin;
    rows_scroll_.set_content_size(rows_scroll_.bounds().w, rows_height);
    if (section_ != previous_section || rows_scroll_.max_y() == 0.0f)
        rows_scroll_.scroll_to(0.0f, 0.0f, true);
    sections_scroll_.style.reduced_motion = app.reduced_motion;
    rows_scroll_.style.reduced_motion = app.reduced_motion;
    sections_scroll_.reveal(section_rect(section_, in_rows_), app.reduced_motion);
    if (in_rows_ && row_ >= 0 && row_ < static_cast<int>(rows.size()))
        rows_scroll_.reveal(row_rect(row_, in_rows_), app.reduced_motion);
    // Advance even while a dialog is open so its background can finish scrolling.
    sections_scroll_.update(dt);
    rows_scroll_.update(dt);
    return stay;
}

bool SettingsScreen::handle_input(const discord::Snapshot &s, const hui::InputFrame &input,
                                  hui::ui::Feedback &feedback, std::vector<discord::Request> &requests,
                                  hui::Settings &app, bool &changed)
{
    if (pair_ != Pair::none)
    {
        update_pair(s, input, feedback, requests);
        return true;
    }
    if (bt_open_)
    {
        update_bt(s, input, feedback, requests);
        return true;
    }
    if (usb_open_)
    {
        update_usb(s, input, feedback, requests);
        return true;
    }
    auto set_pref = [&](const char *key, int value) {
        // Only from 720p · 30 fps up: who has chosen more once knows.
        if (std::string(key) == "golive_quality" && s.prefs.golive_quality == 0 && value > 0)
        {
            confirm_ = Confirm::quality;
            quality_ = value;
            feedback.play(hui::audio::Cue::modal_open);
            return;
        }
        discord::Request r;
        r.kind = discord::Request::Kind::set_pref;
        r.content = key;
        r.value = value;
        requests.push_back(r);
    };
    const std::vector<Row> rows = rows_for(section_, s, app, version_);
    // Validate the original index before repairing focus after a dynamic row change.
    // A removed/moved choice consumes this frame, including any simultaneous Cross.
    if (dropdown_.open)
    {
        const Row *row = in_rows_ && row_ >= 0 && row_ < static_cast<int>(rows.size()) &&
                         rows[row_].kind == Kind::choice && focusable(rows[row_]) ? &rows[row_] : nullptr;
        const auto event = dropdown_.handle(input, row ? row->key : nullptr, row ? row->count : 0);
        if (event == SettingsDropdown::Event::picked)
        {
            const int stored = dropdown_.key == "golive_bitrate" ? s.prefs.golive_bitrate : row->level;
            if (dropdown_.option != stored) set_pref(dropdown_.key.c_str(), dropdown_.option);
            feedback.play(hui::audio::Cue::select);
        }
        else if (event == SettingsDropdown::Event::closed)
            feedback.play(hui::audio::Cue::modal_close);
        else if (event == SettingsDropdown::Event::moved)
            feedback.play(hui::audio::Cue::focus);
        return true; // help stays on the opening row; pending choices ignore left/right
    }
    if (confirm_ != Confirm::none)
    {
        if (input.is_pressed(Action::confirm) && confirm_ == Confirm::quality)
        {
            discord::Request r;
            r.kind = discord::Request::Kind::set_pref;
            r.content = "golive_quality";
            r.value = quality_;
            requests.push_back(r);
            confirm_ = Confirm::none;
            feedback.play(hui::audio::Cue::select);
        }
        else if (input.is_pressed(Action::confirm) && confirm_ == Confirm::overlay_reload)
        {
            discord::Request r;
            r.kind = discord::Request::Kind::overlay_reload;
            requests.push_back(r);
            confirm_ = Confirm::none;
            feedback.play(hui::audio::Cue::select);
        }
        else if (input.is_pressed(Action::confirm))
        {
            discord::Request r;
            r.kind = confirm_ == Confirm::quit      ? discord::Request::Kind::quit
                     : confirm_ == Confirm::restore ? discord::Request::Kind::update_restore
                                                    : discord::Request::Kind::sign_out;
            requests.push_back(r);
            feedback.play(hui::audio::Cue::select);
            open();
        }
        else if (input.is_pressed(Action::back))
        {
            confirm_ = Confirm::none;
            feedback.play(hui::audio::Cue::modal_close);
        }
        return true;
    }
    auto first_row = [&]() {
        for (int i = 0; i < static_cast<int>(rows.size()); ++i)
            if (focusable(rows[i]))
                return i;
        return -1;
    };
    if (!in_rows_)
    {
        if (input.is_pressed(Action::back))
        {
            feedback.play(hui::audio::Cue::back);
            return false;
        }
        if (input.nav == Direction::up || input.nav == Direction::down)
        {
            const int next = section_ + (input.nav == Direction::down ? 1 : -1);
            if (next >= 0 && next < kSectionCount)
            {
                section_ = next;
                feedback.play(hui::audio::Cue::focus, 1.0f + 0.02f * static_cast<float>(section_));
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
            return true;
        }
        if (input.nav == Direction::right || input.is_pressed(Action::confirm))
        {
            const int r = first_row();
            if (r >= 0)
            {
                in_rows_ = true;
                row_ = r;
                feedback.play(hui::audio::Cue::focus);
            }
            else
                feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        }
        return true;
    }

    if (row_ < 0 || row_ >= static_cast<int>(rows.size()) || !focusable(rows[row_]))
        row_ = first_row();
    if (row_ < 0) return true;
    const Row &row = rows[row_];
    const bool is_slider = row.kind == Kind::slider || row.kind == Kind::choice;
    if (input.is_pressed(Action::back) || (input.nav == Direction::left && !is_slider))
    {
        in_rows_ = false;
        feedback.play(hui::audio::Cue::back);
        return true;
    }
    if (input.nav == Direction::up || input.nav == Direction::down)
    {
        const int dir = input.nav == Direction::down ? 1 : -1;
        int next = row_ + dir;
        while (next >= 0 && next < static_cast<int>(rows.size()) && !focusable(rows[next]))
            next += dir;
        if (next >= 0 && next < static_cast<int>(rows.size()))
        {
            row_ = next;
            feedback.play(hui::audio::Cue::focus);
        }
        else
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        return true;
    }
    if (input.nav == Direction::left || input.nav == Direction::right)
    {
        if (!is_slider) return true;
        const int top = row.kind == Kind::choice ? row.count - 1 : 10;
        const int next = std::clamp(row.level + (input.nav == Direction::right ? 1 : -1), 0, top);
        if (next == row.level)
            feedback.play(hui::audio::Cue::error, 1.0f, 0.0f, 0.5f);
        else
        {
            if (row.act == Act::ui_volume || row.act == Act::sfx_volume)
            {
                (row.act == Act::ui_volume ? app.ui_volume : app.sfx_volume) = next;
                changed = true;
            }
            else
                set_pref(row.key, next);
            feedback.play(hui::audio::Cue::slider);
        }
        return true;
    }
    if (input.is_pressed(Action::confirm))
    {
        switch (row.act)
        {
        case Act::motion:
            app.reduced_motion = !app.reduced_motion;
            changed = true;
            feedback.play(hui::audio::Cue::toggle);
            break;
        case Act::swap:
            app.swap_confirm = !app.swap_confirm;
            changed = true;
            feedback.play(hui::audio::Cue::toggle);
            break;
        case Act::pref:
            if (row.kind == Kind::toggle)
            {
                set_pref(row.key, row.on ? 0 : 1);
                feedback.play(hui::audio::Cue::toggle);
            }
            else if (row.kind == Kind::choice && row.count > 0)
            {
                dropdown_.begin(row.key, row.count, row.level);
                feedback.play(hui::audio::Cue::modal_open);
            }
            break;
        case Act::update:
            if (row.value == "Open")
                update_dialog_ = true;
            else
            {
                discord::Request r;
                r.kind = discord::Request::Kind::update_check;
                r.on = true; // from Settings: the core does not throttle
                requests.push_back(r);
            }
            feedback.play(hui::audio::Cue::select);
            break;
        case Act::bt_power: {
            discord::Request r;
            r.kind = discord::Request::Kind::bt;
            r.content = "power";
            r.on = !row.on;
            requests.push_back(r);
            feedback.play(hui::audio::Cue::toggle);
            break;
        }
        case Act::overlay_reload:
            confirm_ = Confirm::overlay_reload;
            feedback.play(hui::audio::Cue::modal_open);
            break;
        case Act::usb_devices: {
            usb_open_ = true;
            usb_at_ = 0;
            usb_has_focus_ = false;
            usb_focus_vid_ = usb_focus_pid_ = 0;
            const auto choices = usb_choices(s);
            if (!choices.empty())
            {
                for (int i = 0; const auto &d : choices)
                {
                    if (d.vid == s.prefs.usb_headset_vid && d.pid == s.prefs.usb_headset_pid) usb_at_ = i;
                    ++i;
                }
                usb_has_focus_ = true;
                usb_focus_vid_ = choices[usb_at_].vid;
                usb_focus_pid_ = choices[usb_at_].pid;
            }
            feedback.play(hui::audio::Cue::modal_open);
            break;
        }
        case Act::bt_devices:
            bt_open_ = true;
            bt_at_ = 0;
            bt_has_focus_ = !s.bt.devices.empty();
            bt_focus_addr_ = bt_has_focus_ ? s.bt.devices[0].addr : std::string();
            bt_connecting_addr_.clear();
            bt_connect_deadline_ = 0.0f;
            bt_connect_seen_ = s.bt_connect.seq;
            bt_connect_voice_seq_ = 0;
            bt_connect_awaiting_poll_ = false;
            feedback.play(hui::audio::Cue::modal_open);
            break;
        case Act::restore:
            confirm_ = Confirm::restore;
            feedback.play(hui::audio::Cue::modal_open);
            break;
        case Act::sign_out:
        case Act::quit:
            confirm_ = row.act == Act::quit ? Confirm::quit : Confirm::sign_out;
            feedback.play(hui::audio::Cue::modal_open);
            break;
        case Act::pair:
            feedback.play(hui::audio::Cue::modal_open);
            pair_ = Pair::users;
            user_at_ = 0; // start on the Go Live user, else the managed dummy, else the one on screen
            for (int i = 0; i < static_cast<int>(s.voice.rp_users.size()); ++i)
                if (s.voice.rp_users[i].id == s.voice.rp_use)
                {
                    user_at_ = i;
                    break;
                }
                else if (s.voice.rp_use.empty() && s.voice.rp_users[i].dummy)
                    user_at_ = i;
                else if (s.voice.rp_use.empty() && !s.voice.rp_dummy.exists && s.voice.rp_users[i].on_screen)
                    user_at_ = i;
            break;
        default:
            break;
        }
    }
    return true;
}

void SettingsScreen::draw(const discord::Snapshot &s, const hui::Settings &app, DrawList &list) const
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, kGround);
    ui::text(list, ink_.fonts.display, "Settings", kMargin, kTitleBaseline, kTitleSize, kText);

    const auto geometry = settings_layout(in_rows_);
    ui::Canvas canvas{list, ink_.fonts};
    sections_scroll_.begin(canvas);
    for (int i = 0; i < kSectionCount; ++i)
    {
        const Rect r = section_rect(i, in_rows_);
        const bool chosen = i == section_;
        list.rounded_rect(r, kCardRadius, kRaised);
        const float icon_x = r.x + (in_rows_ ? r.w * 0.5f : 56.0f);
        list.circle(icon_x, r.cy(), 34.0f, chosen ? Color::rgb(0xff7a59, 0.22f) : kRaisedHigh);
        section_icon(list, i, icon_x, r.cy(), chosen ? kCoral : kText);
        if (!in_rows_) {
            ui::text(list, ink_.fonts.semibold, kSections[i].name, r.x + 112.0f, r.cy() + 11.0f, 30.0f, kText);
            chevron(list, r.x + r.w - 34.0f, r.cy(), chosen ? kCoral : kDim);
        }
        if (chosen)
            focus_outline(list, r, kCardRadius, in_rows_ ? 0.35f : 1.0f);
    }
    sections_scroll_.end(canvas);
    sections_scroll_.draw(canvas);

    const Rect panel{geometry.panel_x, kPanelY, geometry.panel_width, kPanelH};
    list.bordered_rect(panel, 28.0f, Color::rgb(0x1b1e24), 1.0f, kLine);
    ui::text(list, ink_.fonts.display, kSections[section_].name, panel.x + 40.0f, kPanelY + 76.0f, 50.0f, kText);
    ui::text(list, ink_.fonts.regular, kSections[section_].about, panel.x + 42.0f, kPanelY + 122.0f, 26.0f, kDim);

    const std::vector<Row> rows = rows_for(section_, s, app, version_);
    rows_scroll_.begin(canvas);
    for (int i = 0; i < static_cast<int>(rows.size()); ++i)
    {
        const Row &row = rows[i];
        const Rect r = row_rect(i, in_rows_);
        const float right = r.x + r.w - 32.0f, cy = r.cy();
        list.push_opacity(row.soon ? 0.4f : 1.0f);
        // Controls are cards; facts are text on the panel, with a rule under them.
        if (row.act != Act::none || row.soon)
            list.rounded_rect(r, kCardRadius, kRaised);
        else
            list.rounded_rect({r.x + 28.0f, r.y + r.h + kRowGap * 0.5f - 1.0f, r.w - 56.0f, 1.0f}, 0.0f, kLine);
        ui::text(list, ink_.fonts.semibold, row.title, r.x + 28.0f, cy + 10.0f, 28.0f, kText);
        switch (row.kind)
        {
        case Kind::value: {
            const bool opens = row.act != Act::none;
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, row.value, 26.0f, r.w * 0.38f),
                     opens ? right - 32.0f : right, cy + 9.0f, 26.0f, kText, gfx::Align::right);
            if (opens)
                chevron(list, right - 6.0f, cy, kDim);
            break;
        }
        case Kind::choice: {
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, row.value, 26.0f, 352.0f),
                     right - 36.0f, cy + 9.0f, 26.0f, kText, gfx::Align::right);
            list.line(right - 20.0f, cy - 5.0f, right - 10.0f, cy + 5.0f, 3.0f, kDim);
            list.line(right - 10.0f, cy + 5.0f, right, cy - 5.0f, 3.0f, kDim);
            break;
        }
        case Kind::toggle:
            toggle(list, right, cy, row.on);
            break;
        case Kind::slider:
            slider(list, ink_, right, cy, row.level, row.percent);
            break;
        case Kind::button: {
            const float w = ink_.fonts.semibold.measure(row.value, 26.0f) + 72.0f;
            const Rect b{right - w, cy - 28.0f, w, 56.0f};
            list.rounded_rect(b, 28.0f, kCoral);
            ui::text(list, ink_.fonts.semibold, row.value, b.cx(), cy + 9.0f, 26.0f, kOnCoral, gfx::Align::center);
            break;
        }
        case Kind::info:
            break;
        }
        list.pop_opacity();
        if (in_rows_ && i == row_)
            focus_outline(list, r, kCardRadius, 1.0f);
    }
    rows_scroll_.end(canvas);
    rows_scroll_.draw(canvas);

    // Outside the row viewport's clip, inside the panel: never cover the help pane or icon rail.
    if (dropdown_.open && in_rows_ && row_ >= 0 && row_ < static_cast<int>(rows.size()) &&
        rows[row_].kind == Kind::choice && dropdown_.matches(rows[row_].key, rows[row_].count))
    {
        const Row &row = rows[row_];
        const int option = std::clamp(dropdown_.option, 0, row.count - 1);
        const auto drop = dropdown_layout(rows_scroll_.to_screen(row_rect(row_, true)), row.count, option);
        list.shadow({drop.rect.x, drop.rect.y + 6.0f, drop.rect.w, drop.rect.h}, 16.0f, 24.0f, Color::rgb(0, 0.5f));
        list.rounded_rect(drop.rect, 16.0f, kRaisedHigh);
        for (int i = drop.first; i < drop.first + drop.visible; ++i)
        {
            const Rect r{drop.rect.x + kDropPadding, drop.rect.y + kDropPadding + (i - drop.first) * kOptionH,
                         drop.rect.w - 2 * kDropPadding, kOptionH};
            if (i == option)
                list.rounded_rect(r, 10.0f, kCoral);
            const Color color = i == option ? kOnCoral : kText;
            if (i == row.level)
            {
                list.line(r.x + 13, r.cy(), r.x + 19, r.cy() + 6, 3.0f, color);
                list.line(r.x + 19, r.cy() + 6, r.x + 30, r.cy() - 7, 3.0f, color);
            }
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, row.options[i], 25.0f, r.w - 64.0f),
                     r.x + 44.0f, r.cy() + 9.0f, 25.0f, color);
        }
        if (drop.visible < row.count)
        {
            const float track = drop.rect.h - 2 * kDropPadding;
            const float thumb = track * drop.visible / row.count;
            const float y = drop.rect.y + kDropPadding + (track - thumb) * drop.first / (row.count - drop.visible);
            list.rounded_rect({drop.rect.x + drop.rect.w - 5.0f, y, 3.0f, thumb}, 1.5f, kDim);
        }
    }

    if (in_rows_ && !rows.empty()) {
        const Row &row = rows[std::clamp(row_, 0, static_cast<int>(rows.size()) - 1)];
        const SettingHelp *help = setting_help_entry(row.help_id);
        const float x = panel.x + panel.w + 48.0f;
        const float width = 1920.0f - kMargin - x;
        float y = kPanelY + 64.0f;
        if (help)
            y = help_paragraph(list, ink_.fonts.semibold, help->title, x, y, 32.0f, width, kText) + 18.0f;
        if (!row.desc.empty())
            y = help_paragraph(list, ink_.fonts.regular, row.desc, x, y, 25.0f, width, kCoral) + 18.0f;
        if (row.meter) {
            mic_meter(list, x, y, width,
                      std::min(1.0f, s.voice.mic_level * static_cast<float>(row.level) / 5.0f), s.voice.muted);
            y += 44.0f;
        }
        if (help && setting_help_text(row.help_id))
            help_paragraph(list, ink_.fonts.regular, help->text, x, y, 25.0f, width, kDim);
    }

    const bool on_slider = in_rows_ && row_ < static_cast<int>(rows.size()) &&
                           (rows[row_].kind == Kind::slider || rows[row_].kind == Kind::choice);
    const ui::Hint hints[] = {{ui::Button::dpad, !dropdown_.open && on_slider ? "Adjust" : "Move"},
                              {ui::Button::cross, "Select"},
                              {ui::Button::circle, dropdown_.open ? "Close" : "Back"}};
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = kHintsBaseline;
    layout.item_gap = 38.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints, 3, 1920.0f - kMargin, true, layout);

    if (pair_ != Pair::none)
        draw_pair(s, list, app.reduced_motion ? 0.0f : time_);
    if (bt_open_)
        draw_bt(s, list, app.reduced_motion ? 0.0f : time_);
    if (usb_open_)
        draw_usb(s, list);
    if (confirm_ == Confirm::sign_out)
        confirm_card(list, ink_, "Sign out?",
                     "Discord ends this console's session and the app forgets it. A call or Go Live stops. To "
                     "come back, scan the QR code again.",
                     "Sign out");
    else if (confirm_ == Confirm::quit)
        confirm_card(list, ink_, "Quit Dcord?", kQuitText, "Quit");
    else if (confirm_ == Confirm::overlay_reload)
        confirm_card(list, ink_, "Reload the home screen?",
                     "The PS5 home screen restarts to load the overlay. Open games and apps keep running; "
                     "reopen them from the home screen.",
                     "Reload");
    else if (confirm_ == Confirm::restore)
        confirm_card(list, ink_, "Roll back the update?",
                     "The app closes, a call or Go Live ends, and " + s.update.previous +
                         " comes back. Open Dcord again to use it. Check for updates offers this version again.",
                     "Roll back");
    else if (confirm_ == Confirm::quality)
        confirm_card(list, ink_, std::string("Use ") + kQualities[std::clamp(quality_, 0, 3)] + "?",
                     "Discord allows this only with Nitro or in a boosted server. Without them it may lag or fail "
                     "for viewers, and Discord could act on your account. 720p · 30 fps is recommended.",
                     "Use it");
}

void SettingsScreen::update_usb(const discord::Snapshot &s, const hui::InputFrame &input, hui::ui::Feedback &feedback,
                                 std::vector<discord::Request> &requests)
{
    const auto devices = usb_choices(s);
    const int n = static_cast<int>(devices.size());
    const int focused_idx = find_usb_focus(devices);
    if (focused_idx >= 0)
        usb_at_ = focused_idx;
    if (input.is_pressed(Action::back))
    {
        usb_open_ = false;
        usb_has_focus_ = false;
        usb_focus_vid_ = usb_focus_pid_ = 0;
        feedback.play(hui::audio::Cue::modal_close);
    }
    else if ((input.nav == Direction::up || input.nav == Direction::down) && n > 0)
    {
        if (focused_idx >= 0)
            usb_at_ = (focused_idx + (input.nav == Direction::down ? 1 : n - 1)) % n;
        else if (input.nav == Direction::down)
            usb_at_ = (usb_has_focus_ && usb_at_ >= 0 && usb_at_ < n) ? usb_at_ : 0;
        else
            usb_at_ = (usb_has_focus_ && usb_at_ > 0) ? std::min(usb_at_ - 1, n - 1) : n - 1;
        usb_has_focus_ = true;
        usb_focus_vid_ = devices[usb_at_].vid;
        usb_focus_pid_ = devices[usb_at_].pid;
        feedback.play(hui::audio::Cue::focus);
    }
    else if (input.is_pressed(Action::confirm) && focused_idx >= 0)
    {
        const auto &d = devices[focused_idx];
        for (const auto &[key, value] : {std::pair{"usb_headset_vid", d.vid}, std::pair{"usb_headset_pid", d.pid}})
        {
            discord::Request r;
            r.kind = discord::Request::Kind::set_pref;
            r.content = key;
            r.value = value;
            requests.push_back(r);
        }
        usb_open_ = false;
        usb_has_focus_ = false;
        usb_focus_vid_ = usb_focus_pid_ = 0;
        feedback.play(hui::audio::Cue::select);
    }
}

void SettingsScreen::draw_usb(const discord::Snapshot &s, DrawList &list) const
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
    const Rect card{410.0f, 150.0f, 1100.0f, 780.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, kRaised);
    const float left = card.x + 56.0f;
    ui::text(list, ink_.fonts.display, "USB headset device", left, card.y + 92.0f, 50.0f, kText);
    ui::text(list, ink_.fonts.regular, "Select the USB headset Dcord takes over.",
             left, card.y + 146.0f, 25.0f, kDim);
    const auto devices = usb_choices(s);
    const int n = static_cast<int>(devices.size());
    const int focused_idx = find_usb_focus(devices);
    const int anchor = focused_idx >= 0 ? focused_idx : (n > 0 ? std::clamp(usb_at_, 0, n - 1) : 0);
    const int first = anchor / 5 * 5;
    if (n == 0)
        ui::text(list, ink_.fonts.regular, "Connect a USB headset, microphone or DAC.", left, card.y + 230.0f, 26.0f, kDim);
    for (int i = first; i < n && i < first + 5; ++i)
    {
        const auto &d = devices[i];
        const Rect r{left, card.y + 180.0f + (i - first) * 100.0f, card.w - 112.0f, 88.0f};
        list.rounded_rect(r, kCardRadius, kRaisedHigh);
        const bool saved = d.vid == s.prefs.usb_headset_vid && d.pid == s.prefs.usb_headset_pid;
        ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, usb_device_label(d), 28.0f, r.w - 180.0f),
                 r.x + 28.0f, r.y + 38.0f, 28.0f, kText);
        const std::string status = !d.reason.empty() ? d.reason : d.active ? "In use"
                                   : d.play && d.record ? "Speaker and microphone" : d.record ? "Microphone" : "Speaker";
        ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, status, 22.0f, r.w - 56.0f),
                 r.x + 28.0f, r.y + 68.0f, 22.0f, kDim);
        if (saved)
            ui::text(list, ink_.fonts.regular, "Saved", r.x + r.w - 28.0f, r.cy() + 9.0f, 24.0f, kOnline, gfx::Align::right);
        if (focused_idx >= 0 && i == focused_idx) focus_outline(list, r, kCardRadius, 1.0f);
    }
    if (n > 5)
        ui::text(list, ink_.fonts.regular, std::to_string(anchor + 1) + " / " + std::to_string(n),
                 left, card.y + 700.0f, 22.0f, kDim);
    std::vector<ui::Hint> hints;
    if (n > 0)
        hints.push_back({ui::Button::dpad, "Move"});
    if (focused_idx >= 0)
        hints.push_back({ui::Button::cross, "Use"});
    hints.push_back({ui::Button::circle, "Close"});
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = card.y + card.h - 44.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints.data(), static_cast<int>(hints.size()),
                   card.x + card.w - 48.0f, true, layout);
}

void SettingsScreen::draw_bt(const discord::Snapshot &s, DrawList &list, float animation_time) const
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
    const Rect card{410.0f, 150.0f, 1100.0f, 780.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, kRaised);
    const discord::Bluetooth &b = s.bt;
    const float left = card.x + 58.0f, width = card.w - 116.0f;
    ui::text(list, ink_.fonts.display, "Headsets", card.x + 56.0f, card.y + 92.0f, 50.0f, kText);
    const bool pending_awaiting = bt_pending_awaiting(b);
    const bool failed = !pending_awaiting && b.state == "idle" && !b.message.empty() &&
                        std::isupper(static_cast<unsigned char>(b.message[0]));
    const bool linking = b.state == "connecting" || pending_awaiting;
    const bool busy = b.state == "scanning" || linking;
    const std::string status = b.state == "scanning" ? "Searching for 30 seconds…"
                               : linking             ? "Connecting…"
                               : failed              ? b.message
                               : !b.name.empty()     ? "Disconnect this one to use another."
                                                     : "Select one to connect it.";
    if (busy)
        spinner(list, left + 14.0f, card.y + 137.0f, 12.0f, animation_time);
    const float status_indent = busy ? 42.0f : 0.0f;
    ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, status, 25.0f, width - status_indent),
             left + status_indent, card.y + 146.0f, 25.0f,
             failed ? kDnd : kDim);
    const int n = std::min(5, static_cast<int>(b.devices.size()));
    const int focused_idx = find_bt_focus(b, n);
    if (n == 0)
        ui::text(list, ink_.fonts.regular, "None yet.", left, card.y + 230.0f, 26.0f, kDim);
    for (int i = 0; i < n; ++i)
    {
        const discord::Bluetooth::Device &d = b.devices[i];
        const bool connecting = bt_row_connecting(b, d, bt_connecting_addr_, pending_awaiting);
        const bool connected = !linking && d.addr == b.addr;
        const Rect r{card.x + 56.0f, card.y + 180.0f + i * 84.0f, card.w - 112.0f, 72.0f};
        list.rounded_rect(r, kCardRadius, kRaisedHigh);
        ui::text(list, ink_.fonts.semibold, fit(ink_.fonts.semibold, d.name.empty() ? d.addr : d.name, 28.0f, r.w - 300.0f),
                 r.x + 28.0f, r.cy() + 10.0f, 28.0f, kText);
        if (connecting)
            spinner(list, r.x + r.w - 40.0f, r.cy(), 12.0f, animation_time);
        ui::text(list, ink_.fonts.regular, connecting ? (d.paired ? "Connecting…" : "Pairing…")
                                          : connected ? "Connected" : d.paired ? "Paired" : "New",
                 r.x + r.w - (connecting ? 68.0f : 28.0f),
                 r.cy() + 9.0f, 24.0f, connected ? kOnline : kDim, gfx::Align::right);
        if (focused_idx >= 0 && i == focused_idx)
            focus_outline(list, r, kCardRadius, 1.0f);
    }
    const bool on_connected = !linking && focused_idx >= 0 && b.devices[focused_idx].addr == b.addr;
    std::vector<ui::Hint> hints;
    if (focused_idx >= 0 && (on_connected || (!busy && b.addr.empty())))
        hints.push_back({ui::Button::cross, on_connected ? "Disconnect" : "Connect"});
    if (!busy && b.addr.empty())
        hints.push_back({ui::Button::square, "Search"});
    if (focused_idx >= 0 && !busy && !on_connected && b.devices[focused_idx].paired)
        hints.push_back({ui::Button::triangle, "Forget"});
    hints.push_back({ui::Button::circle, "Close"});
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = card.y + card.h - 44.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints.data(), static_cast<int>(hints.size()),
                   card.x + card.w - 48.0f, true, layout);
}

void SettingsScreen::draw_pair(const discord::Snapshot &s, DrawList &list, float animation_time) const
{
    list.rounded_rect({0, 0, 1920, 1080}, 0.0f, Color::rgb(0x0d0e12, 0.78f));
    const Rect card{410.0f, 150.0f, 1100.0f, 780.0f};
    list.shadow(card, 28.0f, 50.0f, Color::rgb(0, 0.5f));
    list.rounded_rect(card, 28.0f, kRaised);
    const discord::Voice &v = s.voice;
    const bool fresh = sent_time_ < 1.5f;
    const bool done = !fresh && v.pair_state == "paired";
    std::string who;
    for (const discord::RemotePlayUser &u : v.rp_users)
        if (u.id == target_)
            who = u.name;
    ui::text(list, ink_.fonts.display, pair_ == Pair::users || who.empty() ? "Go Live pairing" : "Go Live as " + who,
             card.x + 56.0f, card.y + 92.0f, 50.0f, kText);
    const float left = card.x + 58.0f, width = card.w - 116.0f;

    std::vector<ui::Hint> hints;
    if (pair_ == Pair::users)
    {
        ui::text(list, ink_.fonts.regular, "Each console user pairs once. Go Live runs as the one marked.", left,
                 card.y + 146.0f, 25.0f, kDim);
        const int n = static_cast<int>(v.rp_users.size());
        constexpr int kVisible = 4;
        const int focused = n > 0 ? std::clamp(user_at_, 0, n - 1) : 0;
        const int first = n <= kVisible ? 0 : std::clamp(focused - kVisible + 1, 0, n - kVisible);
        if (n == 0)
            ui::text(list, ink_.fonts.regular, "Reading the console's users…", left, card.y + 230.0f, 26.0f, kDim);
        for (int i = first; i < n && i < first + kVisible; ++i)
        {
            const discord::RemotePlayUser &u = v.rp_users[i];
            const Rect r{card.x + 56.0f, card.y + 180.0f + (i - first) * 104.0f, card.w - 112.0f, 90.0f};
            list.push_opacity(u.account && (u.paired || u.on_screen) ? 1.0f : 0.45f);
            list.rounded_rect(r, kCardRadius, kRaisedHigh);
            ui::text(list, ink_.fonts.semibold,
                     u.name + (u.dummy ? "  · Go Live dummy" : "") + (u.on_screen ? "  · on screen" : ""),
                     r.x + 28.0f, r.y + 40.0f, 28.0f, kText);
            const std::string line =
                !u.account ? (u.dummy ? "Not activated: offline-activate this user and reboot the PS5."
                                      : "No PSN account: Remote Play cannot pair this user.")
                : !u.paired && u.on_screen ? "Not paired. Select to pair."
                : !u.paired && u.dummy     ? "Not paired. Switch to this user once and pair; Dcord keeps your account."
                : !u.paired                ? "Not paired. To pair, switch to this user on the PS5."
                : u.dummy                  ? "Paired · Remote Play fallback, your controller stays yours"
                : u.on_screen              ? "Paired · controller on USB, with voice"
                                           : "Paired · your controller stays yours, no voice in games";
            ui::text(list, ink_.fonts.regular, fit(ink_.fonts.regular, line, 22.0f, r.w - 300.0f), r.x + 28.0f,
                     r.y + 72.0f, 22.0f, kDim);
            if (u.id == v.rp_use)
            {
                const Rect tag{r.x + r.w - 220.0f, r.cy() - 22.0f, 196.0f, 44.0f};
                list.rounded_rect(tag, 22.0f, kCoral);
                ui::text(list, ink_.fonts.semibold, "Go Live", tag.cx(), tag.cy() + 8.0f, 22.0f, kOnCoral,
                         gfx::Align::center);
            }
            list.pop_opacity();
            if (i == focused)
                focus_outline(list, r, kCardRadius, 1.0f);
        }
        if (n > kVisible)
            ui::text(list, ink_.fonts.regular, std::to_string(focused + 1) + " / " + std::to_string(n),
                     left, card.y + card.h - 36.0f, 22.0f, kDim);
        ui::paragraph(list, ink_.fonts.regular,
                      "Only the user on screen can pair: for another, switch to them on the PS5 and open the app "
                      "there. Turn Remote Play on first (PS5 Settings › System › Remote Play). Removing a pairing "
                      "here leaves the PS5's own list of linked devices as it is.",
                      left, card.y + 600.0f, 22.0f, width, 30.0f, kFaint, 3, gfx::Align::left);
        hints = {{ui::Button::cross, "Select"}, {ui::Button::circle, "Close"}};
    }
    else if (pair_ == Pair::menu)
    {
        const std::vector<Option> o = options_for(v, target_);
        for (int i = 0; i < static_cast<int>(o.size()); ++i)
        {
            const Rect b{card.x + 56.0f, card.y + 170.0f + i * 96.0f, card.w - 112.0f, 80.0f};
            list.rounded_rect(b, kCardRadius, kRaisedHigh);
            ui::text(list, ink_.fonts.semibold, o[i].label, b.x + 28.0f, b.cy() + 10.0f, 28.0f,
                     o[i].act == Do::remove ? kDnd : kText);
            if (i == menu_at_)
                focus_outline(list, b, kCardRadius, 1.0f);
        }
        hints = {{ui::Button::cross, "Select"}, {ui::Button::circle, "Back"}};
    }
    else if (pair_ == Pair::wait)
    {
        std::string status = "Pairing with the console…";
        Color tone = kDim;
        if (done)
            status = "Paired.", tone = kOnline;
        else if (!fresh && v.pair_state == "error")
            status = v.pair_error.empty() ? "Pairing failed." : v.pair_error, tone = kDnd;
        const bool pairing = !done && (fresh || v.pair_state != "error");
        if (pairing)
            spinner(list, left + 14.0f, card.y + 170.0f, 12.0f, animation_time);
        const float indent = pairing ? 42.0f : 0.0f;
        ui::paragraph(list, ink_.fonts.regular, status, left + indent, card.y + 180.0f, 28.0f, width - indent, 38.0f, tone, 4,
                      gfx::Align::left);
        ui::paragraph(list, ink_.fonts.regular,
                      "The app asks the PS5 for a pairing code itself; nothing to type.", left, card.y + 340.0f, 24.0f,
                      width, 32.0f, kFaint, 2, gfx::Align::left);
        if (done)
            hints = {{ui::Button::cross, "Done"}};
        else if (!fresh && v.pair_state == "error")
            hints = {{ui::Button::cross, "Try again"}, {ui::Button::square, "Enter a PIN"}, {ui::Button::circle, "Back"}};
        else
            hints = {{ui::Button::circle, "Back"}};
    }
    else
    {
        ui::text(list, ink_.fonts.regular, "On the PS5: Settings  ›  System  ›  Remote Play  ›  Link Device.", left,
                 card.y + 150.0f, 26.0f, kDim);
        ui::text(list, ink_.fonts.regular, "Enter the 8-digit number it shows. Up and down change a digit.", left,
                 card.y + 190.0f, 26.0f, kDim);
        constexpr float kBox = 84.0f, kGap = 20.0f;
        const float x0 = card.cx() - (8 * kBox + 7 * kGap + 24.0f) * 0.5f;
        for (int i = 0; i < 8; ++i)
        {
            const float x = x0 + i * (kBox + kGap) + (i >= 4 ? 24.0f : 0.0f);
            const Rect b{x, card.y + 250.0f, kBox, 108.0f};
            list.rounded_rect(b, 16.0f, kRaisedHigh);
            if (pin_[i] >= 0)
                ui::text(list, ink_.fonts.display, std::string(1, static_cast<char>('0' + pin_[i])), b.cx(),
                         b.y + 76.0f, 56.0f, kText, gfx::Align::center);
            if (i == pin_at_ && !pin_sent_)
                focus_outline(list, b, 16.0f, 1.0f);
        }
        std::string status;
        Color tone = kDim;
        if (pin_sent_)
        {
            if (done)
                status = "Paired.", tone = kOnline;
            else if (!fresh && v.pair_state == "error")
                status = v.pair_error.empty() ? "Pairing failed." : v.pair_error, tone = kDnd;
            else
                status = "Pairing with the console…";
        }
        const bool pairing = pin_sent_ && !done && (fresh || v.pair_state != "error");
        if (pairing)
            spinner(list, left + 14.0f, card.y + 410.0f, 12.0f, animation_time);
        const float indent = pairing ? 42.0f : 0.0f;
        if (!status.empty())
            ui::paragraph(list, ink_.fonts.regular, status, left + indent, card.y + 420.0f, 26.0f, width - indent, 34.0f, tone, 2,
                          gfx::Align::left);
        hints = {{ui::Button::cross, done ? "Done" : "Pair"}, {ui::Button::circle, "Back"}};
    }
    ui::HintLayout layout;
    layout.size = 34.0f;
    layout.text_size = 23.0f;
    layout.cy = card.y + card.h - 44.0f;
    ui::draw_hints(list, ink_.fonts, hint_glyphs(), hints.data(), static_cast<int>(hints.size()),
                   card.x + card.w - 48.0f, true, layout);
}

} // namespace screens
