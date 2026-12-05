// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise DiscordApp overlay prompt draw/input ownership (R10-12), background
// voice join progress/timeout (R10-13), and quit toast submission.
#include "../app/src/screens/app.cpp"
#include "../app/src/screens/update.cpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
std::vector<std::string> g_confirm_titles;
std::vector<std::string> g_busy_titles;
std::vector<std::string> g_busy_notes;
std::vector<std::string> g_drawn_texts;
std::string g_voice_opened;
int g_voice_drawn = 0;
std::optional<screens::HomeOpen> g_home_next_open;
std::optional<discord::Request::Kind> g_settings_request;
int g_toast_pushes = 0;
} // namespace

namespace hui::gfx
{
void DrawList::clear() {}
void DrawList::rounded_rect(const Rect &, float, Color) {}
void DrawList::shadow(const Rect &, float, float, Color) {}
void DrawList::push_opacity(float) {}
void DrawList::pop_opacity() {}
float DrawList::text(const Font &, std::uint32_t, std::string_view text, float, float, float, Color, Align, float)
{
    g_drawn_texts.emplace_back(text);
    return 0.0f;
}
float Font::measure(std::string_view text, float size, float) const
{
    return static_cast<float>(text.size()) * size * 0.5f;
}
std::string Font::fit(std::string_view text, float, float, float) const
{
    return std::string(text);
}
std::vector<std::string> Font::wrap(std::string_view text, float, float) const
{
    return {std::string(text)};
}
} // namespace hui::gfx

namespace hui::ui
{
// Keep the real screen flow, replacing the toast renderer like the other UI below.
int ToastStack::push(StatusKind kind, std::string title, std::string body, float seconds)
{
    assert(kind == StatusKind::info && seconds == 0.0f);
    ++g_toast_pushes;
    Toast toast;
    toast.title = std::move(title);
    toast.body = std::move(body);
    queue_.push_back(std::move(toast));
    return g_toast_pushes;
}
void ToastStack::update(float, Feedback &) {}
void ToastStack::draw(Canvas &) const
{
    for (const Toast &toast : queue_)
    {
        g_drawn_texts.push_back(toast.title);
        g_drawn_texts.push_back(toast.body);
    }
}
const Theme &default_theme()
{
    static const Theme t{};
    return t;
}
float draw_hints(gfx::DrawList &, const Fonts &, const GlyphStyle &, const Hint *, int, float, bool,
                 const HintLayout &)
{
    return 0.0f;
}
} // namespace hui::ui

namespace discord
{
const Call *ringing_call(const Snapshot &s)
{
    for (const Call &c : s.calls)
        for (const std::string &id : c.ringing)
            if (id == s.me.id)
                return &c;
    return nullptr;
}
} // namespace discord

namespace screens
{
void avatar(DrawList &, const Ink &, const discord::User &, float, float, float, bool) {}
float count_badge(DrawList &, const Ink &, int, float, float, float) { return 0.0f; }
std::string fit(const hui::ui::FontRef &, const std::string &text, float, float) { return text; }
hui::ui::GlyphStyle hint_glyphs() { return {}; }
void confirm_card(DrawList &, const Ink &, const std::string &title, const std::string &, const char *, const char *)
{
    g_confirm_titles.push_back(title);
}
void busy_card(DrawList &, const Ink &, const std::string &title, const std::string &note, const char *, float)
{
    g_busy_titles.push_back(title);
    g_busy_notes.push_back(note);
}
void draw_sign_in(DrawList &, const Ink &, const discord::Snapshot &, float) {}
void draw_waiting(DrawList &, const Ink &, const discord::Snapshot &, float) {}
void draw_reconnecting(DrawList &, const Ink &, const discord::Snapshot &, float, int) {}
void draw_incoming(DrawList &, const Ink &, const discord::Snapshot &, const discord::Call &) {}
std::string room_title(const discord::Snapshot &, const std::string &channel) { return channel; }

void Home::enter() {}
void Home::update(const discord::Snapshot &, const hui::InputFrame &, float, hui::ui::Feedback &)
{
    if (g_home_next_open)
    {
        open_ = std::move(g_home_next_open);
        g_home_next_open.reset();
    }
}
void Home::draw(const discord::Snapshot &, DrawList &) const {}

void Server::open(const std::string &guild_id) { guild_id_ = guild_id; }
bool Server::update(const discord::Snapshot &, const hui::InputFrame &, float, hui::ui::Feedback &) { return true; }
void Server::draw(const discord::Snapshot &, DrawList &) const {}

EmojiPicker::EmojiPicker(const Ink &ink) : ink_(ink) {}

Chat::Chat(const Ink &ink) : ink_(ink), keys_(ink), picker_(ink) {}
bool Chat::reset_account() { return true; }
void Chat::open(const discord::Snapshot &, const std::string &g, const std::string &c, std::vector<discord::Request> &)
{
    guild_id_ = g;
    channel_id_ = c;
}
bool Chat::update(const discord::Snapshot &, const hui::InputFrame &, float, hui::ui::Feedback &,
                  std::vector<discord::Request> &)
{
    return true;
}
void Chat::draw(const discord::Snapshot &, DrawList &) const {}

void VoiceRoom::open(const std::string &channel_id)
{
    channel_ = channel_id;
    g_voice_opened = channel_id;
}
bool VoiceRoom::update(const discord::Snapshot &, const hui::InputFrame &, float, hui::ui::Feedback &,
                       std::vector<discord::Request> &)
{
    return true;
}
void VoiceRoom::draw(const discord::Snapshot &, DrawList &) const { ++g_voice_drawn; }

SettingsScreen::SettingsScreen(const Ink &ink) : ink_(ink) {}
void SettingsScreen::open() {}
bool SettingsScreen::update(const discord::Snapshot &, const hui::InputFrame &, float, hui::ui::Feedback &,
                            std::vector<discord::Request> &requests, hui::Settings &, bool &)
{
    if (g_settings_request)
    {
        discord::Request request;
        request.kind = *g_settings_request;
        requests.push_back(request);
        g_settings_request.reset();
    }
    return true;
}
void SettingsScreen::draw(const discord::Snapshot &, const hui::Settings &, DrawList &) const {}
} // namespace screens

int main()
{
    hui::gfx::Font dummy_font;
    hui::ui::Fonts fonts;
    fonts.regular.font = fonts.semibold.font = fonts.display.font = &dummy_font;
    hui::app::ArtSet art;
    hui::app::Telemetry telemetry;
    hui::Settings settings;
    discord::Snapshot snapshot;
    snapshot.connection = discord::Connection::ready;
    snapshot.prefs.overlay = true;
    snapshot.overlay_state = "stopped";
    snapshot.me.id = "me";

    std::vector<discord::Request> submitted;
    std::function<void(const discord::Request &)> submit = [&](const discord::Request &r) { submitted.push_back(r); };
    hui::app::Context context{fonts, snapshot, art, submit, telemetry, settings};
    hui::app::Feedback feedback;
    hui::app::Frame frame;

    auto make_app = [&] {
        auto registry = hui::app::concept_registry();
        assert(!registry.empty());
        auto app = registry[0](context);
        app->enter();
        return app;
    };
    auto draw_app = [&](const hui::app::Concept &app) {
        g_confirm_titles.clear();
        g_busy_titles.clear();
        g_busy_notes.clear();
        g_drawn_texts.clear();
        g_voice_drawn = 0;
        frame.reset();
        app.draw(frame);
    };
    auto has_text = [&](const char *needle) {
        return std::any_of(g_drawn_texts.begin(), g_drawn_texts.end(),
                           [&](const std::string &s) { return s == needle; });
    };

    // Back on both QR and phone-approval screens requests a fresh Discord QR.
    for (bool scanned : {false, true})
    {
        snapshot.connection = discord::Connection::signing_in;
        snapshot.login_scanned = scanned;
        snapshot.login_browser = false;
        auto app = make_app();
        submitted.clear();
        hui::InputFrame back;
        back.pressed = hui::action_bit(hui::Action::back);
        app->update(back, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::qr_restart);
    }
    snapshot.connection = discord::Connection::ready;
    snapshot.login_scanned = false;

    // All quit entry points enqueue one informational toast; other Settings actions do not.
    for (int path = 0; path < 3; ++path)
    {
        auto app = make_app();
        submitted.clear();
        g_toast_pushes = 0;
        hui::InputFrame confirm, back, menu;
        confirm.pressed = hui::action_bit(hui::Action::confirm);
        back.pressed = hui::action_bit(hui::Action::back);
        menu.pressed = hui::action_bit(hui::Action::menu);
        if (path == 0)
            snapshot.reinstall_needed = true;
        else if (path == 1)
            app->update(back, 0.016f, feedback);
        else
        {
            app->update(menu, 0.016f, feedback);
            for (auto kind : {discord::Request::Kind::update_restore, discord::Request::Kind::sign_out})
            {
                g_settings_request = kind;
                app->update(confirm, 0.016f, feedback);
                assert(g_toast_pushes == 0);
            }
            submitted.clear();
            g_settings_request = discord::Request::Kind::quit;
        }
        app->update(confirm, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::quit);
        assert(g_toast_pushes == 1);
        draw_app(*app);
        assert(has_text("Quitting Dcord"));
        assert(std::count(g_drawn_texts.begin(), g_drawn_texts.end(), "Quitting Dcord") == 1);
        assert(g_drawn_texts.back() == "This takes a few seconds.");
        app->update(hui::InputFrame{}, 0.016f, feedback);
        if (path == 1)
            app->update(back, 0.016f, feedback);
        else if (path == 2)
            g_settings_request = discord::Request::Kind::quit;
        app->update(confirm, 0.016f, feedback);
        assert(g_toast_pushes == 1);
        snapshot.reinstall_needed = false;
    }

    // R10-12: Update card must stay hidden while overlay prompt owns input; input and drawing agree.
    {
        auto app = make_app();
        submitted.clear();
        g_voice_opened.clear();
        snapshot.update = {};
        snapshot.voice = {};

        // Trigger a voice join from Home so overlay_prompt_ opens.
        g_home_next_open = screens::HomeOpen{"guild1", "raid", "", true};
        app->update(hui::InputFrame{}, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::voice_join);

        // An update offer arrives while the overlay prompt is open.
        snapshot.update.state = "available";
        snapshot.update.version = "0.9.0";
        draw_app(*app);
        assert(g_confirm_titles.size() == 1 && g_confirm_titles[0] == "Load the in-game overlay?");
        assert(!has_text("A new version is available"));

        // Confirm acts on the visible overlay prompt (overlay_reload), not a hidden/competing update card.
        submitted.clear();
        hui::InputFrame confirm;
        confirm.pressed = hui::action_bit(hui::Action::confirm);
        app->update(confirm, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::overlay_reload);

        // Now that the overlay prompt is dismissed, the update card takes over on the next frame.
        app->update(hui::InputFrame{}, 0.016f, feedback);
        draw_app(*app);
        assert(g_confirm_titles.empty());
        assert(has_text("A new version is available"));
    }

    // R10-13 (part 1): Voice join completes while overlay prompt is open without leaking prompt input.
    {
        auto app = make_app();
        submitted.clear();
        g_voice_opened.clear();
        snapshot.update = {};
        snapshot.voice = {};

        g_home_next_open = screens::HomeOpen{"guild1", "raid", "", true};
        app->update(hui::InputFrame{}, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::voice_join);

        // Core reports connected to "raid" while overlay prompt is still up.
        snapshot.voice.state = discord::VoiceState::connected;
        snapshot.voice.channel_id = "raid";
        app->update(hui::InputFrame{}, 0.016f, feedback);
        assert(g_voice_opened == "raid");

        // Prompt stays visible; voice room is already active behind it and join spinner is gone.
        draw_app(*app);
        assert(g_confirm_titles.size() == 1 && g_confirm_titles[0] == "Load the in-game overlay?");
        assert(g_busy_titles.empty());
        assert(g_voice_drawn == 1);

        // Dismiss prompt with Back: must NOT cancel or leave the call.
        submitted.clear();
        hui::InputFrame back;
        back.pressed = hui::action_bit(hui::Action::back);
        app->update(back, 0.016f, feedback);
        assert(submitted.empty());
    }

    // R10-13 (part 2): Voice join timeout advances while overlay prompt is open and submits voice_leave;
    // dismissing the prompt with Back does not simultaneously dismiss the timeout error card.
    {
        auto app = make_app();
        submitted.clear();
        g_voice_opened.clear();
        snapshot.update = {};
        snapshot.voice = {};

        g_home_next_open = screens::HomeOpen{"guild1", "raid", "", true};
        app->update(hui::InputFrame{}, 0.016f, feedback);
        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::voice_join);
        submitted.clear();

        // Core reports join in progress while overlay prompt stays open; advance past the 30 s timeout.
        snapshot.voice.state = discord::VoiceState::joining;
        snapshot.voice.channel_id = "raid";
        for (int i = 0; i < 31; ++i)
            app->update(hui::InputFrame{}, 1.0f, feedback);

        assert(submitted.size() == 1 && submitted[0].kind == discord::Request::Kind::voice_leave);
        draw_app(*app);
        assert(g_confirm_titles.size() == 1 && g_confirm_titles[0] == "Load the in-game overlay?");
        assert(g_busy_titles.size() == 1 && g_busy_titles[0] == "Couldn't join raid");

        // Back closes the overlay prompt; empty input to update_voice_wait keeps the error card visible.
        hui::InputFrame back;
        back.pressed = hui::action_bit(hui::Action::back);
        app->update(back, 0.016f, feedback);
        draw_app(*app);
        assert(g_confirm_titles.empty());
        assert(g_busy_titles.size() == 1 && g_busy_titles[0] == "Couldn't join raid");
    }

    std::puts("App: overlay prompt, join completion/timeout, and quit toast passed");
    return 0;
}
