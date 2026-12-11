#include <cstring>
// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise shipped Settings input, row/picker builders, and dropdowns without a renderer or PS5 SDK.
#include "../app/src/screens/settings.cpp"
#include "../app/src/discord/audio_devices.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>

namespace
{
std::vector<std::string> g_drawn_hints;
std::vector<std::string> g_drawn_texts;
int g_focus_outlines = 0;
} // namespace

namespace hui::gfx
{
void DrawList::rounded_rect(const Rect &, float, Color) {}
void DrawList::shadow(const Rect &, float, float, Color) {}
void DrawList::push_opacity(float) {}
void DrawList::pop_opacity() {}
float DrawList::text(const Font &, std::uint32_t, std::string_view text, float, float, float, Color, Align, float)
{
    g_drawn_texts.emplace_back(text);
    return 0.0f;
}
std::vector<std::string> Font::wrap(std::string_view text, float, float) const
{
    return {std::string(text)};
}
std::string Font::fit(std::string_view text, float, float, float) const
{
    return std::string(text);
}
} // namespace hui::gfx

namespace hui::ui
{
float draw_hints(gfx::DrawList &, const Fonts &, const GlyphStyle &, const Hint *hints, int count, float, bool,
                 const HintLayout &)
{
    g_drawn_hints.clear();
    for (int i = 0; i < count; ++i)
        g_drawn_hints.emplace_back(hints[i].label);
    return 0.0f;
}
} // namespace hui::ui

namespace screens
{
void focus_outline(DrawList &, const Rect &, float, float) { ++g_focus_outlines; }
void spinner(DrawList &, float, float, float, float) {}
std::string fit(const hui::ui::FontRef &, const std::string &text, float, float) { return text; }
hui::ui::GlyphStyle hint_glyphs() { return {}; }

struct SettingsTestAccess
{
    static void draw_bt(const SettingsScreen &screen, const discord::Snapshot &s, DrawList &list, float t)
    {
        screen.draw_bt(s, list, t);
    }
    static void draw_usb(const SettingsScreen &screen, const discord::Snapshot &s, DrawList &list)
    {
        screen.draw_usb(s, list);
    }
    static void draw_pair(const SettingsScreen &screen, const discord::Snapshot &s, DrawList &list, float t)
    {
        screen.draw_pair(s, list, t);
    }
    static bool bt_open(const SettingsScreen &screen) { return screen.bt_open_; }
    static int bt_at(const SettingsScreen &screen) { return screen.bt_at_; }
    static bool usb_open(const SettingsScreen &screen) { return screen.usb_open_; }
    static int pair_user_at(const SettingsScreen &screen) { return screen.user_at_; }
    static const std::string &bt_connecting_addr(const SettingsScreen &screen) { return screen.bt_connecting_addr_; }
};
} // namespace screens

int main()
{
    for (int quality = 0; quality < 4; quality++) {
        const auto row = screens::bitrate_row(quality, 0);
        assert(row.value == "Auto" && row.level == 0);
        assert(row.count == (quality < 2 ? 10 : 20));
        assert(row.desc.find("Recommended") == std::string::npos);
        const auto manual = screens::bitrate_row(quality, 19);
        assert(manual.value == (quality < 2 ? "10 Mbit/s" : "20 Mbit/s"));
    }
    // A request target is short-lived, never inferred from focus or a connected address.
    {
        discord::Bluetooth b;
        const discord::Bluetooth::Device old_device{"old", "Old headset", true};
        const discord::Bluetooth::Device new_device{"new", "New headset", false};
        b.state = "connecting";
        assert(screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_pending_valid(b, "old", 20.0f, 20.0f));
        assert(!screens::bt_pending_valid(b, "", 1.0f, 20.0f));
        assert(screens::bt_row_connecting(b, old_device, "old"));
        assert(!screens::bt_row_connecting(b, new_device, "old"));
        b.addr = "new";
        assert(!screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
        b.addr.clear();
        for (const char *state : {"off", "idle", "connected"}) {
            b.state = state;
            assert(!screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
            assert(!screens::bt_row_connecting(b, old_device, "old"));
        }
        b.state = "scanning";
        assert(screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
        b.state = "connecting";
        assert(!screens::bt_row_connecting(b, old_device, "")); // later auto-connect has no old target
        b.connecting_addr = "new"; // realistic tour target, with addr/name empty
        assert(screens::bt_row_connecting(b, new_device, ""));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
    }
    // Exercise the same pending-choice state used by SettingsScreen. Browsing
    // never applies a value: only picked asks the caller to save option.
    {
        using Event = screens::SettingsDropdown::Event;
        screens::SettingsDropdown drop;
        hui::InputFrame input;
        auto nav = [&](hui::Direction direction, int count = 3) {
            input = {};
            input.nav = direction;
            return drop.handle(input, "test_choice", count);
        };
        auto press = [&](hui::Action action, int count = 3) {
            input = {};
            input.pressed = hui::action_bit(action);
            return drop.handle(input, "test_choice", count);
        };
        assert(!drop.open && press(hui::Action::confirm) == Event::none);
        drop.begin("test_choice", 3, 1);
        assert(drop.open && drop.option == 1);
        assert(nav(hui::Direction::down) == Event::moved && drop.option == 2);
        assert(nav(hui::Direction::down) == Event::moved && drop.option == 0);
        assert(nav(hui::Direction::up) == Event::moved && drop.option == 2);
        assert(nav(hui::Direction::left) == Event::none && drop.option == 2 && drop.open);
        assert(nav(hui::Direction::right) == Event::none && drop.option == 2 && drop.open);
        assert(press(hui::Action::back) == Event::closed && !drop.open);
        drop.begin("test_choice", 3, 1); // reopening starts at saved value, discards cancelled highlight
        assert(drop.option == 1);
        assert(nav(hui::Direction::down) == Event::moved);
        assert(press(hui::Action::confirm) == Event::picked && !drop.open && drop.option == 2);
        drop.begin("test_choice", 3, 2);
        assert(press(hui::Action::confirm) == Event::picked && drop.option == 2); // unchanged pick
        drop.begin("test_choice", 20, 19);
        assert(nav(hui::Direction::down, 20) == Event::moved && drop.option == 0);
        for (int i = 1; i < 20; ++i) {
            assert(nav(hui::Direction::down, 20) == Event::moved && drop.option == i);
        }
        assert(press(hui::Action::confirm, 10) == Event::closed && !drop.open); // option count changed
        drop.begin("test_choice", 1, 0);
        assert(nav(hui::Direction::up, 1) == Event::moved && drop.option == 0);
        assert(press(hui::Action::confirm, 0) == Event::closed && !drop.open);
        drop.begin("test_choice", 3, 1);
        drop = {}; // SettingsScreen::open resets pending state
        assert(!drop.open && drop.option == 0);
    }
    {
        using Event = screens::SettingsDropdown::Event;
        screens::SettingsDropdown drop;
        hui::InputFrame cross;
        cross.pressed = hui::action_bit(hui::Action::confirm);
        char key[] = "bt_handsfree";
        drop.begin(key, 2, 1);
        key[0] = 'x'; // owns the identity, does not retain the caller's buffer
        assert(drop.key == "bt_handsfree" && drop.count == 2);
        assert(drop.handle(cross, "usb_headset", 4) == Event::closed && !drop.open);
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, "overlay_open", 2) == Event::closed && !drop.open); // same count, different key
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, nullptr, 0) == Event::closed && !drop.open);
        drop.begin("golive_bitrate", 20, 19);
        assert(drop.handle(cross, "golive_bitrate", 10) == Event::closed && !drop.open);
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, "bt_handsfree", 2) == Event::picked);
        assert(drop.key == "bt_handsfree" && drop.option == 1);
    }
    // Drive the actual screen state machine with simultaneous pad input and
    // live snapshot changes. No draw path, fonts, or renderer is needed.
    {
        using hui::Action;
        using hui::Direction;
        hui::ui::Fonts fonts;
        hui::app::ArtSet art;
        screens::Ink ink{fonts, art};
        screens::SettingsScreen screen(ink);
        discord::Snapshot snapshot;
        hui::Settings settings;
        hui::ui::Feedback feedback;
        std::vector<discord::Request> requests;
        bool changed = false;
        auto step = [&](Direction nav = Direction::none, std::uint32_t pressed = 0) {
            hui::InputFrame input;
            input.nav = nav;
            input.pressed = pressed;
            feedback.clear();
            requests.clear();
            assert(screen.update(snapshot, input, 0.0f, feedback, requests, settings, changed));
            assert(!changed);
        };
        auto cross = [&] { step(Direction::none, hui::action_bit(Action::confirm)); };
        auto back = [&] { step(Direction::none, hui::action_bit(Action::back)); };
        auto has_cue = [&](hui::audio::Cue cue) {
            return std::any_of(feedback.cues.begin(), feedback.cues.end(),
                               [&](const auto &event) { return event.cue == cue; });
        };
        auto headsets = [&](bool manual) {
            screen.open();
            snapshot.prefs.usb_headset = manual ? 2 : 0;
            snapshot.bt.state = "ready";
            snapshot.bt.on = snapshot.bt.enabled = true;
            step(Direction::down); // Voice
            step(Direction::down); // Headsets
            step(Direction::right); // USB headset
            for (int i = 0; i < (manual ? 4 : 3); ++i) step(Direction::down);
            cross(); // Bluetooth call mode
            assert(has_cue(hui::audio::Cue::modal_open) && requests.empty());
        };
        for (bool manual : {false, true}) {
            headsets(manual);
            snapshot.bt.on = false; // opening row disappears beyond the new list's end
            cross();
            assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
            cross(); // repaired focus opens USB headset, does not pick a stale option
            assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
            back();
        }
        headsets(true);
        snapshot.prefs.usb_headset = 0; // Manual device row disappears; call mode moves 4 -> 3
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
        headsets(false);
        snapshot.prefs.usb_headset = 2; // old index 3 becomes Bluetooth headset (not a choice)
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
        headsets(false);
        step(Direction::down, hui::action_bit(Action::confirm)); // dropdown navigation wins over Cross
        assert(requests.empty());
        cross();
        assert(requests.size() == 1 && requests[0].content == "bt_handsfree" && requests[0].value == 1);

        screen.open();
        snapshot.prefs.golive_quality = 0;
        snapshot.prefs.golive_bitrate = 3;
        // Section Down+Cross must only move, then a fresh Cross enters Voice.
        step(Direction::down, hui::action_bit(Action::confirm));
        cross();
        step(Direction::right); // microphone gain slider, proving row focus was not entered early
        assert(requests.size() == 1 && requests[0].content == "mic_gain");
        back();
        step(Direction::down); // Headsets
        step(Direction::down); // Go Live
        step(Direction::right);
        step(Direction::down, hui::action_bit(Action::confirm)); // only move quality -> bitrate
        assert(requests.empty() && !has_cue(hui::audio::Cue::modal_open));
        cross(); // starts at bitrate 3, not old quality 0
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        cross(); // same option -> no request
        assert(requests.empty());
        step(Direction::up); // quality
        step(Direction::right, hui::action_bit(Action::confirm)); // quality warning only
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        cross(); // must reach warning, not a simultaneously opened dropdown
        assert(requests.size() == 1 && requests[0].content == "golive_quality" && requests[0].value == 1);
        cross(); // a new Cross opens choices only after warning is gone
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        back();
        step(Direction::down); // bitrate
        step(Direction::right, hui::action_bit(Action::confirm));
        assert(requests.size() == 1 && requests[0].content == "golive_bitrate" && requests[0].value == 4);
        assert(!has_cue(hui::audio::Cue::modal_open));
        // A count change with the same key cancels before Cross can save.
        snapshot.prefs.golive_quality = 2;
        snapshot.prefs.golive_bitrate = 19;
        cross();
        assert(has_cue(hui::audio::Cue::modal_open));
        snapshot.prefs.golive_quality = 0;
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));

        // Confirming the displayed clamp repairs the stored bitrate.
        cross();
        cross();
        assert(requests.size() == 1 && requests[0].content == "golive_bitrate" && requests[0].value == 9);

        // R10-1 + R10-14: draw_bt and update_bt track Bluetooth focus by address;
        // shrinking/reordering must never OOB or silently retarget Confirm/Forget.
        {
            hui::gfx::Font dummy_font;
            fonts.regular.font = fonts.semibold.font = fonts.display.font = &dummy_font;
            screen.open();
            snapshot = {};
            snapshot.bt.state = "idle";
            snapshot.bt.on = snapshot.bt.enabled = true;
            snapshot.bt.devices = {{"aa:bb:cc:dd:ee:01", "First", true}, {"aa:bb:cc:dd:ee:02", "Second", true}};
            step(Direction::down);  // Voice
            step(Direction::down);  // Headsets
            step(Direction::right); // USB headset
            step(Direction::down);  // Bluetooth
            step(Direction::down);  // Bluetooth headset
            cross();                // open headset dialog
            assert(screens::SettingsTestAccess::bt_open(screen) && screens::SettingsTestAccess::bt_at(screen) == 0);
            step(Direction::down);  // focus second headset (bt_at_ == 1)
            assert(screens::SettingsTestAccess::bt_at(screen) == 1);

            // Reorder list [Second, First]: focus follows Second to index 0; Forget/Connect target Second.
            std::swap(snapshot.bt.devices[0], snapshot.bt.devices[1]);
            step(Direction::none, hui::action_bit(Action::north));
            assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::bt &&
                   requests[0].content == "forget" && requests[0].user_id == "aa:bb:cc:dd:ee:02");
            assert(screens::SettingsTestAccess::bt_at(screen) == 0);
            std::swap(snapshot.bt.devices[0], snapshot.bt.devices[1]);
            step(); // focus follows Second back to index 1
            assert(screens::SettingsTestAccess::bt_at(screen) == 1);

            // Shrink device list to 1 before update() runs (Second disappears):
            // must not OOB-read devices[1], must not highlight First, and must not offer Connect/Forget.
            snapshot.bt.devices.pop_back();
            hui::gfx::DrawList list;
            g_focus_outlines = 0;
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 0);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Connect") == g_drawn_hints.end());
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Forget") == g_drawn_hints.end());

            // Confirm and Forget do nothing across multiple frames until user navigates.
            cross();
            assert(requests.empty());
            cross();
            assert(requests.empty());
            step(Direction::none, hui::action_bit(Action::north));
            assert(requests.empty());

            // Navigating adopts First; Forget hint returns for paired First and hides when unpaired.
            step(Direction::down);
            assert(screens::SettingsTestAccess::bt_at(screen) == 0);
            g_focus_outlines = 0;
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Forget") != g_drawn_hints.end());

            snapshot.bt.devices[0].paired = false;
            g_focus_outlines = 0;
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Forget") == g_drawn_hints.end());

            // Empty device list before update(): no OOB, no focus outline, no Forget hint.
            snapshot.bt.devices.clear();
            g_focus_outlines = 0;
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 0);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Forget") == g_drawn_hints.end());

            // R10-9: keep Disconnect-before-Connect; show pending/connecting only after core accepts
            // Connect (no invented grace timer).
            snapshot.bt.devices = {{"aa:bb:cc:dd:ee:01", "First", true}, {"aa:bb:cc:dd:ee:02", "Second", true}};
            snapshot.bt.state = "connected";
            snapshot.bt.addr = "aa:bb:cc:dd:ee:01";
            snapshot.bt.name = "First";
            snapshot.voice_seq = 5;
            step(Direction::down); // First (0) -> Second (1)
            assert(screens::SettingsTestAccess::bt_at(screen) == 1);
            cross();               // switching while First is connected must be refused
            assert(requests.empty() && has_cue(hui::audio::Cue::error));
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());

            // Disconnect First, now idle: pressing Connect emits request ONLY, no pending yet.
            snapshot.bt.state = "idle";
            snapshot.bt.addr.clear();
            snapshot.bt.name.clear();
            cross();
            assert(requests.size() == 1 && requests[0].content == "connect" &&
                   requests[0].user_id == "aa:bb:cc:dd:ee:02");
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(), "Connecting…") == g_drawn_texts.end());

            // Rejected Connect reply: still no pending indicator even if core enters connecting for another peer.
            snapshot.bt_connect = {1, "aa:bb:cc:dd:ee:02", false, snapshot.voice_seq};
            snapshot.bt.state = "connecting";
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());
            snapshot.bt.state = "idle";

            // Accepted Connect reply before next /api/voice poll (stale idle snapshot): shows pending for Second.
            snapshot.bt_connect = {2, "aa:bb:cc:dd:ee:02", true, snapshot.voice_seq};
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen) == "aa:bb:cc:dd:ee:02");
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_bt(screen, snapshot, list, 0.0f);
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(), "Connecting…") != g_drawn_texts.end());
            cross(); // busy while accepted connect is pending
            assert(requests.empty() && has_cue(hui::audio::Cue::error));

            // Idle polls may beat the queued connect command; keep accepted indication.
            snapshot.voice_seq = 6;
            snapshot.bt.message = "ready";
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen) == "aa:bb:cc:dd:ee:02");

            // Fresh post-accept /api/voice poll reports connecting: indicator stays.
            snapshot.voice_seq = 6;
            snapshot.bt.state = "connecting";
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen) == "aa:bb:cc:dd:ee:02");

            // Next /api/voice poll reports idle: indicator clears IMMEDIATELY (no grace timer, dt == 0).
            snapshot.voice_seq = 7;
            snapshot.bt.state = "idle";
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());

            // Explicit failure clears accepted connect even before connecting is observed.
            snapshot.bt_connect = {3, "aa:bb:cc:dd:ee:02", true, snapshot.voice_seq};
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen) == "aa:bb:cc:dd:ee:02");
            snapshot.voice_seq = 8;
            snapshot.bt.state = "idle";
            snapshot.bt.message = "Could not connect. Is the headset on and close by?";
            step();
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());

            snapshot.bt.message = "ready";
            snapshot.bt_connect = {4, "aa:bb:cc:dd:ee:02", true, snapshot.voice_seq};
            step();
            assert(!screens::SettingsTestAccess::bt_connecting_addr(screen).empty());
            assert(screen.update(snapshot, hui::InputFrame{}, 20.0f, feedback, requests, settings, changed));
            assert(screens::SettingsTestAccess::bt_connecting_addr(screen).empty());

            // R10-7: Settings USB picker tracks focus by (vid, pid); removing focused device
            // blocks Confirm until navigation.
            back(); // close BT dialog
            snapshot.prefs.usb_headset = 2; // Manual
            snapshot.prefs.usb_headset_vid = 0;
            snapshot.prefs.usb_headset_pid = 0;
            snapshot.voice.usb_devices = {{0x1111, 0x2222, "USB A", true, true, false, false, ""},
                                          {0x3333, 0x4444, "USB B", true, true, false, false, ""}};
            screen.open();
            step(Direction::down);  // Voice
            step(Direction::down);  // Headsets
            step(Direction::right); // USB headset
            step(Direction::down);  // USB headset device
            cross();                // open USB picker (focuses USB A)
            assert(screens::SettingsTestAccess::usb_open(screen));
            step(Direction::down);  // focus USB B (0x3333:0x4444)

            // Remove USB A above USB B: focus follows USB B to index 0.
            snapshot.voice.usb_devices.erase(snapshot.voice.usb_devices.begin());
            cross();
            assert(requests.size() == 2 && requests[0].content == "usb_headset_vid" && requests[0].value == 0x3333);
            assert(requests[1].content == "usb_headset_pid" && requests[1].value == 0x4444);
            assert(!screens::SettingsTestAccess::usb_open(screen));

            // Reopen with [USB A, USB B], focus USB B, then unplug USB B: Confirm ignored until navigation.
            snapshot.voice.usb_devices = {{0x1111, 0x2222, "USB A", true, true, false, false, ""},
                                          {0x3333, 0x4444, "USB B", true, true, false, false, ""}};
            cross();
            assert(screens::SettingsTestAccess::usb_open(screen));
            step(Direction::down); // focus USB B
            snapshot.voice.usb_devices.pop_back(); // USB B disappears
            g_focus_outlines = 0;
            screens::SettingsTestAccess::draw_usb(screen, snapshot, list);
            assert(g_focus_outlines == 0);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Use") == g_drawn_hints.end());
            cross();
            assert(requests.empty() && screens::SettingsTestAccess::usb_open(screen));
            cross();
            assert(requests.empty() && screens::SettingsTestAccess::usb_open(screen));
            step(Direction::down); // navigate to USB A
            g_focus_outlines = 0;
            screens::SettingsTestAccess::draw_usb(screen, snapshot, list);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_hints.begin(), g_drawn_hints.end(), "Use") != g_drawn_hints.end());
            cross();
            assert(requests.size() == 2 && requests[0].value == 0x1111 && requests[1].value == 0x2222);
            assert(!screens::SettingsTestAccess::usb_open(screen));

            // Pairing dialog scrolls when >4 users exist so a dummy at index >= 4 is visible.
            snapshot = {};
            snapshot.prefs.golive_method = 1;
            snapshot.voice.rp_dummy = {true, false, false, false, false, "00000200"};
            snapshot.voice.rp_users = {
                {"00000001", "User 1", true, false, true, "", 0, false},
                {"00000002", "User 2", true, false, false, "", 0, false},
                {"00000003", "User 3", true, false, false, "", 0, false},
                {"00000004", "User 4", true, false, false, "", 0, false},
                {"00000200", "dcord-live-dummy", false, false, false, "", 0, true},
            };
            screen.open();
            step(Direction::down);  // Voice
            step(Direction::down);  // Headsets
            step(Direction::down);  // Go Live
            step(Direction::right); // Stream quality
            step(Direction::down);  // Bitrate
            step(Direction::down);  // Capture method
            step(Direction::down);  // H.265 (experimental)
            step(Direction::down);  // Pairing
            cross();                // open pairing dialog (focus lands on dummy at index 4)
            assert(screens::SettingsTestAccess::pair_user_at(screen) == 4);
            g_focus_outlines = 0;
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_pair(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(),
                             "dcord-live-dummy  · Go Live dummy") != g_drawn_texts.end());
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(), "5 / 5") != g_drawn_texts.end());
            step(Direction::down); // wrap to index 0
            assert(screens::SettingsTestAccess::pair_user_at(screen) == 0);
            g_focus_outlines = 0;
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_pair(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(),
                             "User 1  · on screen") != g_drawn_texts.end());
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(), "1 / 5") != g_drawn_texts.end());
            step(Direction::up); // wrap back to index 4
            assert(screens::SettingsTestAccess::pair_user_at(screen) == 4);
            snapshot.voice.rp_users.resize(2);
            g_focus_outlines = 0;
            g_drawn_texts.clear();
            screens::SettingsTestAccess::draw_pair(screen, snapshot, list, 0.0f);
            assert(g_focus_outlines == 1);
            assert(std::find(g_drawn_texts.begin(), g_drawn_texts.end(), "User 2") != g_drawn_texts.end());
            back();

            fonts.regular.font = fonts.semibold.font = fonts.display.font = nullptr;
        }
    }
    // Screen-space placement accounts for the row viewport's scroll transform.
    // Long bitrate menus expose every option through a bounded visible window.
    for (int count : {2, 3, 4, 13, 20}) {
        for (float y : {282.0f, 498.0f, 714.0f, 870.0f}) {
            const hui::gfx::Rect anchor{224.0f, y, 1176.0f, 96.0f};
            for (int option = 0; option < count; ++option) {
                const auto drop = screens::dropdown_layout(anchor, count, option);
                assert(drop.rect.y >= screens::kRowY);
                assert(drop.rect.y + drop.rect.h <= screens::kPanelY + screens::kPanelH - 16);
                assert(drop.rect.x >= anchor.x && drop.rect.x + drop.rect.w <= anchor.x + anchor.w);
                assert(drop.visible > 0 && drop.visible <= count && drop.visible <= 8);
                assert(drop.first >= 0 && drop.first + drop.visible <= count);
                assert(option >= drop.first && option < drop.first + drop.visible);
                if (y == 282.0f) assert(drop.rect.y > anchor.y + anchor.h);
                if (y == 870.0f) assert(drop.rect.y + drop.rect.h < anchor.y);
            }
        }
    }
    discord::Snapshot s;
    hui::Settings app;
    assert(s.prefs.overlay && s.prefs.overlay_open == 0 && s.prefs.overlay_combo == 0);
    s.prefs.set("overlay_combo", 1088);assert(s.prefs.overlay_combo == 1088);
    s.overlay_state = "running"; // the Overlay page lists its rows only for a build with an overlay
    for (int mode : {0, 1}) {
        s.prefs.set("overlay_open", mode);
        bool found_open = false, found_hold = false;
        for (const auto &row : screens::rows_for(4, s, app, "test")) {
            if (row.key && !std::strcmp(row.key, "overlay_open")) {
                found_open = true;
                assert(row.title == "Overlay button" && row.level == mode);
                assert(row.value == (mode ? "Circle + L1" : "Hold Options"));
                assert(row.desc.empty());
            }
            if (row.key && !std::strcmp(row.key, "overlay_hold")) {
                found_hold = true;assert(row.title == "Button hold time");
            }
        }
        assert(found_open && found_hold);
    }
    assert(setting_help_text(nullptr) == nullptr);
    assert(setting_help_text("missing") == nullptr);
    assert(setting_help_text("mic_gain") == setting_help_entry("mic_gain")->text); // every row id resolves (below)
    assert(!std::strcmp(setting_help_entry("mic_gain")->title, "Microphone volume"));
    const char *sections[] = {"Account", "Voice", "Headsets", "Go Live", "Overlay", "Notifications",
                              "Sounds and controls", "Privacy", "About"};
    for (int i=0;i<screens::kSectionCount;++i) assert(!std::strcmp(screens::kSections[i].name,sections[i]));
    const auto preview = screens::settings_layout(false), focused = screens::settings_layout(true);
    assert(focused.section_width == 96 && focused.row_width > preview.row_width);
    auto voice_rows = screens::rows_for(1, s, app, "test");
    const char *voice[] = {"Microphone volume", "Microphone sensitivity", "Call volume", "Headset volume",
                          "Game sound during calls", "Mute TV when using a headset"};
    assert(voice_rows.size()==6);
    for (unsigned i=0;i<voice_rows.size();++i) {
        assert(voice_rows[i].title==voice[i] && voice_rows[i].desc.empty());
        assert(voice_rows[i].help_id==voice_rows[i].key);
    }
    assert(screens::focusable(screens::rows_for(7,s,app,"test")[1])); // info rows have help too.
    s.prefs.overlay_open=1;s.prefs.overlay_combo=0;
    assert(screens::rows_for(4,s,app,"test")[1].value=="Not set");
    s.prefs.overlay_combo=0xc00;
    assert(screens::rows_for(4,s,app,"test")[1].value=="L1 + R1");
    assert(screens::rows_for(4,s,app,"test")[0].desc=="Loaded and ready");
    const char *overlay_keys[] = {"overlay", "overlay_open", "overlay_hold", "overlay_glance",
                                  "overlay_card_corner", "overlay_pill_corner", "overlay_autoload"};
    auto overlay_rows=screens::rows_for(4,s,app,"test");
    assert(overlay_rows.size()==8 && !std::strcmp(overlay_rows.back().help_id,"reload_overlay"));
    for(unsigned i=0;i<7;++i) assert(!std::strcmp(overlay_rows[i].key,overlay_keys[i]));
    s.prefs.overlay=false;
    assert(screens::rows_for(4,s,app,"test").size()==8);
    s.prefs.overlay=true;
    s.bt.state="ready";s.bt.enabled=true;s.bt.on=false;
    auto headsets=screens::rows_for(2,s,app,"test");
    assert(headsets.size()==2 && headsets.back().title=="Bluetooth");
    s.bt.on=true;s.bt.adapter="USB adapter";s.bt.name="AirPods";s.bt.route="airpods";
    headsets=screens::rows_for(2,s,app,"test");
    assert(headsets.size()==4 && headsets[1].desc=="USB adapter");
    assert(headsets[2].title=="Bluetooth headset" && headsets[2].desc=="Sound and mic in high quality");
    assert(headsets[3].title=="Bluetooth call mode");
    s.bt={};
    s.prefs.golive_method = 0;
    {
        auto gl = screens::rows_for(3, s, app, "test");
        assert(gl.size() == 4 && !std::strcmp(gl[2].key, "golive_method") && gl[2].value == "Hardware encoder");
        assert(!std::strcmp(gl[3].key, "golive_h265") && gl[3].kind == screens::Kind::toggle);
        assert(gl[3].title == "H.265 (experimental)" && !gl[3].on); // encoder H.265 defaults off
        assert(setting_help_entry("golive_method") && setting_help_entry("golive_pairing"));
    }
    s.prefs.golive_method = 1;
    s.voice.rp_dummy = {true, false, false, false, false, "00000200"};
    {
        auto gl = screens::rows_for(3, s, app, "test");
        assert(gl.size() == 5 && !std::strcmp(gl[2].key, "golive_method") && gl[2].value == "Remote Play");
        // Remote Play shows its own H.265 switch, on by default.
        assert(gl[3].title == "H.265" && !std::strcmp(gl[3].key, "golive_rp_hevc") && gl[3].on);
        assert(setting_help_entry("golive_rp_hevc") &&
               std::strstr(setting_help_entry("golive_rp_hevc")->text, "Turn it off"));
        assert(gl[3].desc.empty());
        const auto *hevc_help = setting_help_entry("golive_h265");
        assert(hevc_help && std::strstr(hevc_help->text, "Discord desktop app") &&
               std::strstr(hevc_help->text, "firmware 13.00") &&
               std::strstr(hevc_help->text, "never loads") && std::strstr(hevc_help->text, "next stream") &&
               std::strstr(hevc_help->text, "8-bit SDR") && std::strstr(hevc_help->text, "13.00") &&
               std::strstr(hevc_help->text, "other firmware uses H.264"));
        assert(gl[3].kind == screens::Kind::toggle && gl[3].act == screens::Act::pref);
        s.prefs.set("golive_rp_hevc", 0);
        assert(!screens::rows_for(3, s, app, "test")[3].on);
        s.prefs.set("golive_rp_hevc", 1);
        assert(gl[4].title == "Pairing" && gl[4].value == "Needs activation" &&
               !std::strcmp(gl[4].help_id, "golive_pairing"));
    }
    s.voice.rp_dummy = {true, true, true, true, false, "00000200"};
    assert(screens::rows_for(3, s, app, "test")[4].value == "Paired (dummy)");
    s.voice.rp_dummy = {};
    s.prefs.golive_method = 0;
    s.prefs.speaker = s.prefs.microphone = 2;
    for (bool input : {false, true}) {
        const auto devices = discord::audio_devices(s, input);
        assert(discord::audio_device_selected(s, input, devices) == 1);
        for (const auto &device : devices) assert(device.choice != 2);
    }
    s.prefs.speaker = 3;
    s.prefs.microphone = 1;
    s.voice.speaker = {3, "bluetooth", false};
    s.voice.microphone = {1, "app", false};
    auto rows = screens::rows_for(2, s, app, "test");
    assert(rows[0].title == "USB headset");
    for (const auto &row : rows) assert(row.title != "Speaker" && row.title != "Microphone");
    for (int mode = 0; mode < 4; mode++) {
        s.prefs.set("usb_headset", mode);
        rows = screens::rows_for(2, s, app, "test");
        assert(rows[0].level == mode && rows[0].value == screens::kUsbModes[mode]);
        assert(rows.size() == (mode == 2 ? 3u : 2u));
        assert(rows.back().title == "Bluetooth");
        for (const auto &row : rows) assert(!row.key || std::strcmp(row.key, "controller_audio"));
        if (mode == 2) assert(rows[1].title == "USB headset device" && rows[1].value == "None");
    }
    s.prefs.set("usb_headset", 2);
    s.prefs.set("usb_headset_vid", 0x1234);
    s.prefs.set("usb_headset_pid", 0x5678);
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].value == "USB audio 1234:5678" && rows[1].desc == "Not connected");
    auto choices = screens::usb_choices(s);
    assert(choices.size() == 1 && choices[0].vid == 0x1234 && choices[0].pid == 0x5678);
    s.voice.usb_devices.push_back({0x1234, 0x5678, "Desk headset", true, true, true, false,
                                 "PS5 is using it; taken during calls"});
    choices = screens::usb_choices(s);
    assert(choices.size() == 1); // Connected saved device appears once, even when PS5-owned.
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].value == "Desk headset" && rows[1].desc == "PS5 is using it; taken during calls");
    s.voice.usb_devices[0].reason = "Replug to use again";
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].desc == "Replug to use again");
    s.voice.usb_devices[0].ps5 = false;
    s.voice.usb_devices[0].active = true;
    s.voice.usb_devices[0].reason.clear();
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].desc == "In use");
    s.prefs.set("usb_out_vid", 0x1234);
    s.prefs.set("usb_out_pid", 0x5678);
    s.prefs.set("speaker", 4);
    s.prefs.set("microphone", 3);
    assert(s.prefs.speaker == 4 && s.prefs.microphone == 3);
    auto input = discord::audio_devices(s, true), output = discord::audio_devices(s, false);
    assert(input.size() == 3 && output.size() == 3);
    assert(input[0].name == "Automatic" /* microphone 3 picked */ && output[1].name == "TV / Controller");
    assert(input[1].name == "TV / Controller" && input[1].choice == 1);
    assert(input[2].name == "Desk headset" && input[2].choice == 4);
    s.bt.name = "AirPods Pro";
    s.bt.mic = "off"; // Available mic can start when selected.
    s.voice.controller_available = true;
    s.voice.usb_devices.push_back({1, 2, "USB mic", false, true, false, false, ""});
    s.voice.usb_devices.push_back({3, 4, "USB DAC", true, false, false, false, ""});
    input = discord::audio_devices(s, true); output = discord::audio_devices(s, false);
    assert(input.size() == 5 && output.size() == 5);
    assert(input[2].name == "AirPods Pro" && input[3].name == "Desk headset");
    assert(input.back().name == "USB mic" && output.back().name == "USB DAC");
    assert(discord::audio_device_selected(s, true, input) == 2);
    assert(discord::audio_device_selected(s, false, output) == 3);
    s.bt.mic = "failed";
    input = discord::audio_devices(s, true);
    assert(input[2].name == "Desk headset" && discord::audio_device_selected(s, true, input) == 0);
    s.prefs.microphone = 4;
    s.prefs.set("usb_out_vid", 3); s.prefs.set("usb_out_pid", 4);
    s.prefs.set("usb_in_vid", 1); s.prefs.set("usb_in_pid", 2);
    assert(discord::audio_device_selected(s, true, input) == 3);
    assert(discord::audio_device_selected(s, false, output) == 4);
    assert(s.prefs.usb_headset_vid == 0x1234 && s.prefs.usb_headset_pid == 0x5678);
    s.prefs.microphone = 1;
    assert(discord::audio_device_selected(s, true, input) == 1 && input[1].name == "TV / Controller");
    for (int mode = 0; mode < 4; ++mode) {
        s.prefs.usb_headset = mode;
        s.voice.usb_devices[0].ps5 = true;
        for (bool recording : {false, true}) {
            const auto devices = discord::audio_devices(s, recording);
            bool found = false;
            for (const auto &device : devices) found |= device.name == "Desk headset";
            assert(found == (mode == 1 || mode == 2));
            if (mode == 3)
                for (const auto &device : devices) assert(device.choice != 4);
        }
    }
    s.voice.controller_available = false;
    s.bt.name.clear(); s.voice.usb_devices.clear();
    input = discord::audio_devices(s, true); output = discord::audio_devices(s, false);
    assert(input.size() == 2 && output.size() == 2);
    assert(discord::audio_device_selected(s, false, output) == 0);
    // Automatic remains choice 0, but names the effective route independently per direction.
    s.prefs.speaker = s.prefs.microphone = 0;
    s.voice.speaker.effective = "usb_headset";
    s.voice.microphone.effective = "bluetooth";
    s.bt.name = "AirPods Pro";
    s.voice.usb_devices = {{1, 2, "Desk mic", false, true, false, true, "", false, true},
                           {3, 4, "ddHiFi DAC", true, false, false, true, "", true, false}};
    output = discord::audio_devices(s, false); input = discord::audio_devices(s, true);
    assert(output[0].choice == 0 && output[0].name == "Automatic (ddHiFi DAC)");
    assert(input[0].name == "Automatic (AirPods Pro)");
    assert(discord::audio_device_selected(s, false, output) == 0);
    s.voice.microphone.effective = "usb_headset";
    assert(discord::audio_devices(s, true)[0].name == "Automatic (Desk mic)");
    s.voice.speaker.effective = "remote_play";
    assert(discord::audio_devices(s, false)[0].name == "Automatic (TV / Controller)");
    s.prefs.speaker = 1; // a device picked: Automatic names nothing (it would route elsewhere)
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.prefs.speaker = 0;
    s.voice.speaker.effective.clear();
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.voice.speaker.effective = "usb_headset";
    s.voice.usb_devices[1].active_out = false;
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.voice.speaker.effective = "bluetooth";
    s.bt.name = std::string(26, 'x') + "é long"; // UTF-8 crosses the device-name limit.
    const auto label = discord::audio_devices(s, false)[0].name;
    assert(label == "Automatic (" + std::string(26, 'x') + ")" && label.size() < 40);
    puts("Audio settings: dropdown identity/count invalidation, simultaneous input priority, pending/pick/cancel/wrap and placement, route choices/fallbacks, dynamic call devices, USB direction fallback, four USB modes, Manual saved/disconnected/PS5-owned devices passed");
}
