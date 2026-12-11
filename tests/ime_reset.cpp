// SPDX-License-Identifier: AGPL-3.0-or-later
// Account reset against the real Chat and IME lifecycle, with fake system exports.
#include "screens/draw.hpp"
#include "screens/keyboard.hpp"
#include "screens/emoji_picker.hpp"
#define private public
#include "screens/chat.hpp"
#undef private
#include "../app/src/platform/ps5/ime.cpp"

#include <cassert>

namespace
{
int dialog_status = 0;
int aborts = 0, terms = 0;
bool missing_abort = true, delay_abort = false, fail_term = false;
char16_t *input_buffer = nullptr;

int common_init() { return 0; }
int init(const ImeDialogParam *param, void *)
{
    assert(dialog_status == 0);
    dialog_status = 1;
    input_buffer = param->input_text_buffer;
    return 0;
}
int status() { return dialog_status; }
int result(ImeDialogResult *)
{
    assert(false && "Account reset must discard native input without reading a result");
    return 0;
}
void abort_dialog()
{
    assert(dialog_status == 1);
    ++aborts;
    if (!delay_abort)
        dialog_status = 2;
}
int term()
{
    assert(dialog_status == 2); // never terminate a running dialog
    ++terms;
    if (fail_term)
        return -1;
    dialog_status = 0;
    return 0;
}
}

extern "C"
{
int sceSysmoduleLoadModule(std::uint16_t) { return 0; }
int sceKernelLoadStartModule(const char *, std::size_t, const void *, std::uint32_t, void *, int *)
{
    return 1;
}
const char *sceKernelGetFsSandboxRandomWord() { return "fixture"; }
int sceKernelDlsym(int, const char *symbol, void **address)
{
    *address = nullptr;
    if (!std::strcmp(symbol, "sceCommonDialogInitialize"))
        *address = reinterpret_cast<void *>(common_init);
    else if (!std::strcmp(symbol, "sceImeDialogInit"))
        *address = reinterpret_cast<void *>(init);
    else if (!std::strcmp(symbol, "sceImeDialogGetStatus"))
        *address = reinterpret_cast<void *>(status);
    else if (!std::strcmp(symbol, "sceImeDialogGetResult"))
        *address = reinterpret_cast<void *>(result);
    else if (!std::strcmp(symbol, "sceImeDialogAbort") && !missing_abort)
        *address = reinterpret_cast<void *>(abort_dialog);
    else if (!std::strcmp(symbol, "sceImeDialogTerm"))
        *address = reinterpret_cast<void *>(term);
    return *address ? 0 : -1;
}
}
namespace hui::ps5
{
std::uintptr_t core_dlsym(const char *, const char *) { return 0; }
}
namespace hui::sys
{
void log(const char *, ...) {}
}

int main()
{
    using hui::ps5::Ime;
    Ime ime;
    assert(ime.close()); // idle close is harmless
    ime.cancel();
    assert(ime.poll() == Ime::State::idle); // No stale cancel for the next keyboard.
    assert(!ime.open(1, "Old account", "secret")); // no abort export: do not open
    missing_abort = false;
    assert(ime.open(1, "Old account", "secret"));

    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::Chat chat(ink);
    chat.mode_ = screens::Chat::Mode::typing;
    chat.channel_id_ = "old-channel";
    chat.keys_.set_text("old draft");
    art.keyboard_close = [&] {
        // Closing must precede all interaction/draft reset, even on a retry.
        assert(chat.mode_ == screens::Chat::Mode::typing);
        assert(chat.channel() == "old-channel");
        assert(chat.keys_.text() == "old draft");
        return ime.close();
    };

    delay_abort = true;
    assert(!chat.reset_account());
    assert(aborts == 1 && terms == 0);
    assert(chat.mode_ == screens::Chat::Mode::typing);
    assert(ime.poll() == Ime::State::open);
    assert(!ime.open(2, "New account", ""));

    dialog_status = 2; // asynchronous abort completes between frames
    fail_term = true;
    assert(!chat.reset_account());
    assert(aborts == 1 && terms == 1);
    assert(chat.mode_ == screens::Chat::Mode::typing);
    assert(!ime.open(2, "New account", ""));

    fail_term = false;
    assert(chat.reset_account());
    assert(aborts == 1 && terms == 2 && dialog_status == 0);
    assert(chat.mode_ == screens::Chat::Mode::browse);
    assert(chat.channel().empty() && chat.keys_.text().empty());
    assert(ime.poll() == Ime::State::idle && ime.text().empty());
    assert(input_buffer[0] == 0);
    assert(ime.close() && terms == 2); // repeated close does not re-terminate

    assert(ime.open(2, "New account", "")); // native keyboard remains usable
    delay_abort = false;
    assert(ime.close());
    assert(aborts == 2 && terms == 3);
    assert(ime.open(2, "New account", "stale finished input"));
    dialog_status = 2; // finished but not yet polled at the account switch
    assert(ime.close());
    assert(aborts == 2 && terms == 4 && ime.text().empty());

    // A pad identity change must report cancellation once, including async abort.
    assert(ime.open(2, "Pad change", "discard"));
    delay_abort = true;
    ime.cancel();
    assert(ime.poll() == Ime::State::open);
    dialog_status = 2;
    fail_term = true;
    assert(ime.poll() == Ime::State::open);
    fail_term = false;
    assert(ime.poll() == Ime::State::cancelled);
    assert(ime.poll() == Ime::State::idle && ime.text().empty());
    assert(ime.open(2, "Immediate pad change", "discard"));
    delay_abort = false;
    ime.cancel();
    assert(ime.poll() == Ime::State::cancelled);
    assert(ime.poll() == Ime::State::idle);

    art.keyboard_close = [] { assert(false && "App keyboard needs no native close"); return false; };
    chat.mode_ = screens::Chat::Mode::keys;
    chat.keys_.set_text("app draft");
    assert(chat.reset_account());
    assert(chat.keys_.text().empty() && chat.mode_ == screens::Chat::Mode::browse);
    art.keyboard_close = {};
    assert(chat.reset_account()); // host has no native keyboard hooks
    chat.mode_ = screens::Chat::Mode::typing;
    assert(!chat.reset_account()); // cannot drop ownership without a close hook
}
