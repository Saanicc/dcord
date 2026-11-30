// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise the real state poll against a host HTTP fixture, with no client threads.
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include "discord/model.hpp"
#include "discord/request.hpp"
#include "discord/core_connection.hpp"
#define private public
#include "discord/client.hpp"
#undef private
#include "platform/ps5/sce_module.hpp"

namespace hui::ps5
{
static const std::string fixture_key(64, 'a');
std::string fixture_core_key() { return fixture_key; }
}
// Exercise key transmission without reading the console's /app0/control.key.
#define core_key fixture_core_key
#include "../app/src/discord/client.cpp"
#undef core_key

#include <cassert>
#include <poll.h>
#include <thread>

namespace hui::sys
{
void log(const char *, ...) {}
}

// Unused image paths still occur in the client's thread entry points.
namespace discord
{
std::size_t emoji_length(std::string_view, std::size_t) { return 0; }
bool render_lottie(const std::string &, int, FrameSheet &, int) { return false; }
bool decode_gif(const std::string &, FrameSheet &) { return false; }
}
extern "C"
{
stbi_uc *stbi_load_from_memory(stbi_uc const *, int, int *, int *, int *, int) { return nullptr; }
void stbi_image_free(void *) {}
}

int main()
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
    socklen_t length = sizeof address;
    assert(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    assert(listen(listener, 1) == 0);
    discord::Client client(ntohs(address.sin_port));
    const auto exchange = [&](const std::string &body, int status, auto operation) {
        std::thread server([&] {
            pollfd pending{listener, POLLIN, 0};
            assert(::poll(&pending, 1, 3000) == 1 && (pending.revents & POLLIN));
            int peer = accept(listener, nullptr, nullptr);
            assert(peer >= 0);
            const timeval timeout{3, 0};
            assert(setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
            assert(setsockopt(peer, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            constexpr std::size_t header_limit = 4096;
            std::string request;
            char buffer[1024];
            while (request.find("\r\n\r\n") == std::string::npos) {
                assert(std::chrono::steady_clock::now() < deadline);
                const ssize_t n = recv(peer, buffer, sizeof buffer, 0);
                assert(n > 0);
                assert(static_cast<std::size_t>(n) <= header_limit - request.size());
                request.append(buffer, static_cast<std::size_t>(n));
            }
            const std::string key_header = "\r\nX-Core-Key: " + hui::ps5::fixture_key + "\r\n";
            assert(request.find(key_header) < request.find("\r\n\r\n"));
            if (status == 0) // transport failure after receiving the request
            {
                close(peer);
                return;
            }
            const std::string response = "HTTP/1.1 " + std::to_string(status) + " Fixture\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            std::size_t sent = 0;
            while (sent < response.size()) {
                assert(std::chrono::steady_clock::now() < deadline);
                const ssize_t n = send(peer, response.data() + sent, response.size() - sent, 0);
                assert(n > 0);
                sent += static_cast<std::size_t>(n);
            }
            close(peer);
        });
        operation();
        server.join();
    };
    const auto poll = [&](const char *state, const char *session) {
        const std::string body = std::string("{\"api_version\":5,\"state\":\"") + state + "\"" + session + "}";
        exchange(body, 200, [&] { client.poll_state(); });
    };
    poll("ready", ",\"session\":1");
    client.snapshot_.me.id = "same-user";
    client.snapshot_.voice.state = discord::VoiceState::connected;
    client.snapshot_.voice.channel_id = "old-call";
    client.snapshot_.dm_by_user["friend"] = "old-dm";
    client.chat_version_ = 55;
    client.events_next_ = 42;
    client.prefetched_ = true;
    client.last_voice_ms_ = 123;
    client.last_chat_ms_ = 456;
    client.last_mentions_ms_ = 789;
    client.open_.channel_id = "old-chat";
    const unsigned first = client.snapshot_.account;

    poll("connecting", ",\"session\":1"); // ordinary reconnect retains call/account
    assert(client.last_chat_ms_ == 456 && client.last_mentions_ms_ == 789);
    poll("ready", ",\"session\":1");
    assert(client.snapshot_.account == first);
    assert(client.snapshot_.me.id == "same-user" && client.snapshot_.voice.active());
    assert(client.last_chat_ms_ == 456 && client.last_mentions_ms_ == 789);

    // Requests queued by the old account; only console-side ones may survive the switch.
    {
        discord::Request send, pref, out;
        send.kind = discord::Request::Kind::send;
        send.channel_id = "old-chat";
        pref.kind = discord::Request::Kind::set_pref;
        out.kind = discord::Request::Kind::sign_out;
        std::lock_guard<std::mutex> lock(client.mutex_);
        client.queue_ = {send, pref, out};
    }
    // UI and state polling missed both switches, ending READY as the same user.
    poll("ready", ",\"session\":3");
    {
        std::lock_guard<std::mutex> lock(client.mutex_);
        assert(client.queue_.size() == 1 && client.queue_.front().kind == discord::Request::Kind::set_pref);
        client.queue_.clear();
    }
    discord::Snapshot snapshot;
    assert(client.take(snapshot));
    assert(snapshot.connection == discord::Connection::ready);
    assert(snapshot.account == first + 1);
    assert(snapshot.me.id.empty() && snapshot.dm_by_user.empty());
    assert(!snapshot.voice.active() && snapshot.voice.channel_id.empty());
    assert(client.events_next_ == -1 && client.chat_version_ == -1);
    assert(!client.prefetched_ && client.been_ready_);
    assert(client.last_voice_ms_ == 0 && client.open_.channel_id.empty());
    assert(client.last_chat_ms_ == 0 && client.last_mentions_ms_ == 0);
    client.last_chat_ms_ = 456;
    client.last_mentions_ms_ = 789;
    poll("ready", ",\"session\":3");
    assert(client.snapshot_.account == first + 1); // unchanged generation: no second reset
    assert(client.last_chat_ms_ == 456 && client.last_mentions_ms_ == 789);
    poll("login", ",\"session\":4");
    assert(client.snapshot_.account == first + 2); // counter + login: one reset
    assert(client.last_chat_ms_ == 0 && client.last_mentions_ms_ == 0);
    poll("scanned", ",\"session\":4");
    assert(client.snapshot_.account == first + 2);
    client.last_chat_ms_ = 456;
    client.last_mentions_ms_ = 789;
    poll("ready", ",\"session\":4");
    assert(client.last_chat_ms_ == 0 && client.last_mentions_ms_ == 0);
    poll("ready", ",\"session\":1"); // restarted core has a smaller counter
    assert(client.snapshot_.account == first + 3);
    poll("ready", ""); // old core: retain legacy state-based detection
    assert(client.snapshot_.account == first + 3);
    poll("login", "");
    assert(client.snapshot_.account == first + 4);
    poll("ready", ",\"session\":1");
    client.signing_out_ = true;
    client.snapshot_.me.id = "old-account";
    poll("ready", ",\"session\":2"); // reset even while sign-out UI is waiting
    assert(client.snapshot_.account == first + 5 && client.snapshot_.me.id.empty());
    poll("login", ",\"session\":2");
    assert(client.snapshot_.account == first + 5);
    client.snapshot_.voice.state = discord::VoiceState::connected;
    poll("stopped", ",\"session\":3"); // terminal state cannot hide a generation change
    assert(client.snapshot_.account == first + 6 && !client.snapshot_.voice.active());

    // Sign-out must change the published generation even when the restarted core
    // reuses its session counter. Failure must leave the account intact.
    client.signing_out_ = false;
    poll("ready", ",\"session\":3");
    discord::Request signout;
    signout.kind = discord::Request::Kind::sign_out;
    exchange("{}", 503, [&] { client.handle(signout); });
    assert(client.snapshot_.account == first + 6 && client.ready_);
    exchange("{}", 200, [&] { client.handle(signout); });
    assert(client.take(snapshot));
    assert(snapshot.account == first + 7 && !client.ready_);
    poll("login", ",\"session\":3");
    poll("ready", ",\"session\":3");
    assert(client.snapshot_.account == first + 7);

    // Failed or malformed observations must not close a running call. Confirmed
    // idle observations still end it.
    exchange(R"({"state":"connected","channel":"call"})", 200, [&] { client.poll_voice(); });
    assert(client.snapshot_.voice.active() && client.voice_known_);
    const auto voice_version = client.version_;
    for (const auto &body : {"{}", "{", "[]", "{\"state\":null}"})
        exchange(body, 200, [&] { client.poll_voice(); });
    exchange("{}", 503, [&] { client.poll_voice(); });
    exchange("", 0, [&] { client.poll_voice(); });
    assert(client.snapshot_.voice.active() && client.snapshot_.voice.channel_id == "call");
    assert(client.version_ == voice_version);
    exchange(R"({"state":"idle"})", 200, [&] { client.poll_voice(); });
    assert(!client.snapshot_.voice.active() && client.snapshot_.voice.channel_id.empty());
    close(listener);
}
