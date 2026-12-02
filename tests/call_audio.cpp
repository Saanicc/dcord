// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise call popup navigation and the preference requests it emits.
#include "../app/src/screens/voice.cpp"
#include <cassert>
#include <cstdio>

int main()
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::VoiceRoom room(ink);
    discord::Snapshot s;
    s.voice.state = discord::VoiceState::connected;
    s.voice.controller_available = true;
    s.voice.usb_devices = {{1, 2, "USB mic", false, true, false, false, ""},
                           {3, 4, "USB DAC", true, false, false, false, ""}};
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;
    auto press = [&](hui::Action action) {
        hui::InputFrame input;
        input.pressed = hui::action_bit(action);
        return room.update(s, input, 0.0f, feedback, requests);
    };
    auto move = [&](hui::Direction direction) {
        hui::InputFrame input;
        input.nav = direction;
        assert(room.update(s, input, 0.0f, feedback, requests));
    };
    room.open("call");
    move(hui::Direction::right); move(hui::Direction::right);
    assert(press(hui::Action::confirm)); // Audio panel, then Input device.
    assert(press(hui::Action::confirm));
    move(hui::Direction::down); move(hui::Direction::down);
    assert(press(hui::Action::confirm));
    assert(requests.size() == 3);
    assert(requests[0].kind == discord::Request::Kind::set_pref && requests[0].content == "usb_in_vid" && requests[0].value == 1);
    assert(requests[1].content == "usb_in_pid" && requests[1].value == 2);
    assert(requests[2].content == "microphone" && requests[2].value == 4);
    for (const auto& request : requests) s.prefs.set(request.content, request.value);
    requests.clear();
    move(hui::Direction::down); // Output device: Automatic, TV, DAC (USB controller parked).
    assert(press(hui::Action::confirm));
    move(hui::Direction::down); move(hui::Direction::down);
    assert(press(hui::Action::confirm));
    assert(requests.size() == 3 && requests[0].content == "usb_out_vid" && requests[0].value == 3);
    assert(requests[1].content == "usb_out_pid" && requests[1].value == 4);
    assert(requests[2].content == "speaker" && requests[2].value == 4);
    for (const auto& request : requests) s.prefs.set(request.content, request.value);
    assert(s.prefs.usb_in_vid == 1 && s.prefs.usb_in_pid == 2);
    requests.clear();
    assert(press(hui::Action::confirm)); // Reopen Output; device disappears while focused.
    s.voice.controller_available = false;
    s.voice.usb_devices.clear();
    s.prefs.overlay = true;
    assert(press(hui::Action::confirm)); // Removed DAC cannot save a stale USB identity.
    assert(requests.empty());
    move(hui::Direction::up); // Repair focus to TV after removal.
    assert(press(hui::Action::confirm));
    assert(requests.size() == 1 && requests[0].content == "speaker" && requests[0].value == 1);
    assert(press(hui::Action::back)); // Close panel, keep call screen.
    assert(!press(hui::Action::back)); // Leave screen; call continues.
    room.open("call"); // Reopening resets popup and control focus.
    requests.clear();
    assert(press(hui::Action::confirm));
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set);
    for (bool user_mute : {false, true}) {
        for (bool system_mute : {false, true}) {
            s.voice.muted = user_mute;
            s.voice.system_mute = system_mute;
            for (auto action : {hui::Action::confirm, hui::Action::west}) {
                requests.clear();
                assert(press(action));
                assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set);
                assert(requests[0].mute == !(user_mute || system_mute));
            }
        }
    }
    s.voice.muted = s.voice.system_mute = false;
    for (bool input_device : {false, true}) {
        auto open_list = [&] {
            room.open("call");
            move(hui::Direction::right); move(hui::Direction::right);
            press(hui::Action::confirm);
            if (!input_device) move(hui::Direction::down);
            press(hui::Action::confirm);
        };
        s.prefs.overlay = false;
        s.prefs.speaker = s.prefs.microphone = 0;
        requests.clear();
        open_list();
        press(hui::Action::confirm); // Automatic saves without a dialog.
        assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::set_pref);
        assert(requests[0].value == 0);
        requests.clear();
        open_list(); move(hui::Direction::down);
        press(hui::Action::confirm); // TV opens the dialog; no preference request.
        assert(requests.empty());
        press(hui::Action::back); // Ignore.
        assert(requests.empty() && s.prefs.speaker == 0 && s.prefs.microphone == 0);
        assert(press(hui::Action::back)); // Audio panel remains open.
        assert(!press(hui::Action::back));
        open_list(); move(hui::Direction::down);
        press(hui::Action::confirm); press(hui::Action::confirm);
        assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::relay_pick);
        assert(requests[0].content == (input_device ? "input" : "output"));
        assert(s.prefs.speaker == 0 && s.prefs.microphone == 0);
        requests.clear();
        // Missing reply must release the local wait so the user can retry.
        hui::InputFrame timeout_input;
        room.update(s, timeout_input, 30.0f, feedback, requests);
        open_list(); move(hui::Direction::down);
        press(hui::Action::confirm); press(hui::Action::confirm);
        assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::relay_pick);
        requests.clear();
        s.overlay_pick = {s.overlay_pick.seq + 1, input_device ? "input" : "output", "pending"};
        s.prefs.overlay = true;
        open_list(); move(hui::Direction::down); press(hui::Action::confirm);
        assert(requests.empty()); // No source edits while core holds the pick.
        s.overlay_pick.result = "failed";
        hui::InputFrame idle;
        room.update(s, idle, 0.1f, feedback, requests);
        assert(s.prefs.speaker == 0 && s.prefs.microphone == 0);
        open_list(); move(hui::Direction::down); press(hui::Action::confirm);
        assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::set_pref);
        assert(requests[0].content == (input_device ? "microphone" : "speaker") && requests[0].value == 1);
    }

    // R10-7: audio picker tracks focus by stable device identity across hotplug;
    // when the focused device disappears, Confirm does nothing until navigation.
    {
        s.prefs.overlay = true;
        s.prefs.speaker = s.prefs.microphone = 0;
        s.overlay_pick = {};
        s.bt.name.clear();
        s.voice.usb_devices = {{1, 2, "USB DAC A", true, false, false, false, ""},
                               {3, 4, "USB DAC B", true, false, false, false, ""}};
        room.open("call");
        move(hui::Direction::right); move(hui::Direction::right);
        assert(press(hui::Action::confirm)); // Audio panel
        move(hui::Direction::down);          // Output device row
        assert(press(hui::Action::confirm)); // Output list: [Automatic, TV, DAC A, DAC B]
        move(hui::Direction::down);          // TV
        move(hui::Direction::down);          // DAC A
        move(hui::Direction::down);          // DAC B (index 3)

        // Hotplug removes DAC A above focused DAC B: focus follows DAC B to index 2.
        s.voice.usb_devices.erase(s.voice.usb_devices.begin());
        requests.clear();
        assert(press(hui::Action::confirm));
        assert(requests.size() == 3);
        assert(requests[0].content == "usb_out_vid" && requests[0].value == 3);
        assert(requests[1].content == "usb_out_pid" && requests[1].value == 4);
        assert(requests[2].content == "speaker" && requests[2].value == 4);

        // Hotplug inserts Bluetooth headset above focused USB device: focus stays on USB device.
        s.prefs.speaker = 0;
        s.voice.usb_devices = {{3, 4, "USB DAC B", true, false, false, false, ""}};
        assert(press(hui::Action::confirm)); // Reopen Output list: [Automatic, TV, DAC B]
        move(hui::Direction::down);          // TV
        move(hui::Direction::down);          // DAC B (index 2)
        s.bt.name = "AirPods";               // List becomes [Automatic, TV, AirPods, DAC B]
        requests.clear();
        assert(press(hui::Action::confirm));
        assert(requests.size() == 3);
        assert(requests[0].content == "usb_out_vid" && requests[0].value == 3);
        assert(requests[1].content == "usb_out_pid" && requests[1].value == 4);
        assert(requests[2].content == "speaker" && requests[2].value == 4);

        // Focused USB device disappears: Confirm must do nothing on every frame until user navigates.
        s.prefs.speaker = 0;
        s.bt.name.clear();
        s.voice.usb_devices = {{3, 4, "USB DAC B", true, false, false, false, ""}};
        assert(press(hui::Action::confirm)); // Reopen Output list: [Automatic, TV, DAC B]
        move(hui::Direction::down);          // TV
        move(hui::Direction::down);          // DAC B
        s.voice.usb_devices.clear();         // DAC B disappears; list is now [Automatic, TV]
        requests.clear();
        assert(press(hui::Action::confirm)); // First Confirm: ignored, list stays open
        assert(requests.empty());
        assert(press(hui::Action::confirm)); // Second Confirm without navigation: still ignored
        assert(requests.empty());
        move(hui::Direction::up);            // Navigate onto TV (previous live item)
        assert(press(hui::Action::confirm)); // Now Confirm selects TV
        assert(requests.size() == 1 && requests[0].content == "speaker" && requests[0].value == 1);

        // Focused Bluetooth device disappears: Confirm ignored until navigation.
        s.prefs.speaker = 0;
        s.bt.name = "AirPods";
        assert(press(hui::Action::confirm)); // Reopen Output list: [Automatic, TV, AirPods]
        move(hui::Direction::down);          // TV
        move(hui::Direction::down);          // AirPods
        s.bt.name.clear();                   // AirPods disconnects
        requests.clear();
        assert(press(hui::Action::confirm));
        assert(requests.empty());
        assert(press(hui::Action::confirm));
        assert(requests.empty());
        move(hui::Direction::down);          // Navigate wraps to Automatic
        assert(press(hui::Action::confirm));
        assert(requests.size() == 1 && requests[0].content == "speaker" && requests[0].value == 0);
    }
    puts("Call audio: panel/list back, input/output requests, USB ordering, hot unplug, identity focus, reopen, relay dialog/ignore/directions/pending guard passed");
}
