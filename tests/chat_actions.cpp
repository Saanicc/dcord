// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the message action menu when the focused reaction goes while it is open.
// Checked indexing: a stale menu entry aborts instead of reading past the reactions.
#ifndef _GLIBCXX_ASSERTIONS
#define _GLIBCXX_ASSERTIONS 1
#endif
#include "../app/src/screens/chat.cpp"
#include <cassert>
#include <cstdio>

// Layout measures reactions and wraps text; the host test has no font atlas.
namespace hui::gfx
{
float Font::measure(std::string_view text, float size, float) const
{
    return static_cast<float>(text.size()) * size * 0.5f;
}
std::vector<std::string> Font::wrap(std::string_view text, float, float) const
{
    return {std::string(text)};
}
} // namespace hui::gfx

namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    return snapshot.me.id == id ? &snapshot.me : nullptr;
}
const Guild *find_guild(const Snapshot &, const std::string &)
{
    return nullptr;
}
} // namespace discord

namespace
{
const char *const kHeart = "\xE2\x9D\xA4\xEF\xB8\x8F";
const char *const kThumbs = "\xF0\x9F\x91\x8D";
} // namespace

int main()
{
    hui::gfx::Font font;
    hui::ui::Fonts fonts;
    fonts.regular.font = fonts.semibold.font = fonts.display.font = &font;
    hui::app::ArtSet art; // no system keyboard, nothing to forget
    screens::Ink ink{fonts, art};
    discord::Snapshot s;
    s.me.id = "me";
    auto messages = std::make_shared<std::vector<discord::Message>>(1);
    discord::Message &m = (*messages)[0];
    m.id = "m1";
    m.channel_id = "dm1";
    m.author_id = "them"; // someone else's: Reply, React; then the quick row; then its reactions
    s.messages["dm1"] = messages;
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;
    screens::Chat chat(ink);
    auto frame = [&](hui::Direction nav, hui::Action press, bool pressed) {
        hui::InputFrame input;
        input.nav = nav;
        if (pressed)
            input.pressed = hui::action_bit(press);
        assert(chat.update(s, input, 0.016f, feedback, requests));
    };
    auto move = [&](hui::Direction nav) { frame(nav, hui::Action::confirm, false); };
    auto confirm = [&] { frame(hui::Direction::none, hui::Action::confirm, true); };
    auto idle = [&] { frame(hui::Direction::none, hui::Action::confirm, false); };
    auto reacts = [&] {
        std::vector<discord::Request> out;
        for (const discord::Request &r : requests)
            if (r.kind == discord::Request::Kind::react)
                out.push_back(r);
        return out;
    };
    // Opens the message's menu and walks down to its first reaction.
    auto to_first_reaction = [&] {
        chat.open(s, "", "dm1", requests);
        move(hui::Direction::up); // composer to the message
        confirm();                // its menu
        move(hui::Direction::down); // React
        move(hui::Direction::down); // the quick row
        move(hui::Direction::down); // the message's reactions
    };

    // The focused (last) of two reactions goes: the focus falls back onto the remaining one.
    m.reactions = {{kHeart, "", 1, false}, {kThumbs, "", 2, true}};
    to_first_reaction();
    move(hui::Direction::right); // the thumbs
    m.reactions.pop_back();
    idle(); // the gateway's removal lands a frame before the press
    requests.clear();
    confirm();
    {
        const std::vector<discord::Request> r = reacts();
        assert(r.size() == 1 && r[0].message_id == "m1" && r[0].emoji == kHeart && !r[0].remove);
    }

    // The sole reaction goes: no reaction is sent for an entry that no longer exists.
    m.reactions = {{kThumbs, "", 1, true}};
    to_first_reaction();
    m.reactions.clear();
    idle();
    requests.clear();
    confirm(); // lands on More (the picker), still in the menu's range
    assert(reacts().empty());
    // Even with no frame between the removal and the press.
    m.reactions = {{kThumbs, "", 1, true}};
    to_first_reaction();
    m.reactions.clear();
    requests.clear();
    confirm();
    assert(reacts().empty());

    puts("Chat actions: removed focused reaction clamps the menu focus, no out-of-range react passed");
    return 0;
}
