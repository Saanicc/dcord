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
static std::string fixture_key(64, 'a');
std::string fixture_core_key() { return fixture_key; }
}
// Exercise key transmission without reading the console's /app0/control.key.
#define core_key fixture_core_key
#include "../app/src/discord/client.cpp"
#undef core_key

#include <cassert>
#include <poll.h>
#include <thread>
#include "discord/sample.hpp"

namespace hui::sys
{
void log(const char *, ...) {}
}

// Unused image paths still occur in the client's thread entry points.
namespace discord
{
std::string mark_emoji(const std::string &raw, std::vector<Emoji> &) { return raw; } // sample.cpp send path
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
    {
        discord::Snapshot sample = discord::sample_snapshot();
        sample.bt.name = "AirPods Pro";
        sample.bt.addr = "aa:bb";
        sample.bt.route = "airpods";
        sample.bt.mic = "on";
        sample.bt.airpods = true;
        sample.bt.delay_ms = 150;
        const auto bonds = sample.bt.devices.size();
        discord::Request power;
        power.kind = discord::Request::Kind::bt;
        power.content = "power";
        power.on = false;
        discord::apply_sample(sample, power);
        assert(!sample.bt.on && !sample.bt.enabled && sample.bt.state == "off");
        assert(sample.bt.name.empty() && sample.bt.addr.empty() && sample.bt.route.empty());
        assert(sample.bt.mic.empty() && !sample.bt.airpods && sample.bt.delay_ms == -1);
        assert(sample.bt.devices.size() == bonds);
    }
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
    const auto serve_one = [&](const std::string &body, int status, std::string *seen_request = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        const auto wait_ready = [&](int fd, short events) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            assert(remaining > 0);
            pollfd pfd{fd, events, 0};
            const int rc = ::poll(&pfd, 1, static_cast<int>(remaining));
            assert(rc == 1 && (pfd.revents & events));
        };
        pollfd pending{listener, POLLIN, 0};
        wait_ready(pending.fd, POLLIN);
        int peer = accept(listener, nullptr, nullptr);
        assert(peer >= 0);
        const int flags = fcntl(peer, F_GETFL, 0);
        assert(flags >= 0 && fcntl(peer, F_SETFL, flags | O_NONBLOCK) == 0);
        constexpr std::size_t header_limit = 4096;
        std::string request;
        char buffer[1024];
        while (request.find("\r\n\r\n") == std::string::npos) {
            wait_ready(peer, POLLIN);
            const ssize_t n = recv(peer, buffer, sizeof buffer, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            assert(n > 0);
            assert(static_cast<std::size_t>(n) <= header_limit - request.size());
            request.append(buffer, static_cast<std::size_t>(n));
        }
        const std::string key_header = "\r\nX-Core-Key: " + hui::ps5::fixture_key + "\r\n";
        assert(request.find(key_header) < request.find("\r\n\r\n"));
        if (seen_request)
            *seen_request = request;
        if (status == 0) // transport failure after receiving the request
        {
            close(peer);
            return;
        }
        const std::string response = "HTTP/1.1 " + std::to_string(status) + " Fixture\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        std::size_t sent = 0;
        while (sent < response.size()) {
            wait_ready(peer, POLLOUT);
            const ssize_t n = send(peer, response.data() + sent, response.size() - sent, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            assert(n > 0);
            sent += static_cast<std::size_t>(n);
        }
        close(peer);
    };
    const auto exchange = [&](const std::string &body, int status, auto operation) {
        std::thread server([&] { serve_one(body, status); });
        operation();
        server.join();
    };
    const auto no_connection = [&] {
        pollfd pending{listener, POLLIN, 0};
        assert(::poll(&pending, 1, 20) == 0); // no queued second /api/quit connection
    };
    const auto poll = [&](const char *state, const char *session) {
        const std::string body = std::string("{\"api_version\":6,\"state\":\"") + state + "\"" + session + "}";
        exchange(body, 200, [&] { client.poll_state(); });
    };
    {
        discord::Client admission(ntohs(address.sin_port));
        exchange(R"({"api_version":5,"state":"login","update":{"state":"idle"}})", 200,
                 [&] { admission.poll_state(); });
        assert(!admission.update_checked_ && !admission.ready_);
        exchange(R"({"api_version":6,"state":"login","update":{"state":"idle"}})", 200,
                 [&] { admission.poll_state(); });
        assert(admission.update_checked_);
    }
    {
        discord::Client timed(ntohs(address.sin_port));
        timed.steady_clock_ = []() -> std::int64_t { return 123456; };
        exchange("", 304, [&] { timed.poll_chat(); });
        exchange("", 304, [&] { timed.poll_voice(); });
        exchange("", 304, [&] { timed.poll_mentions(); });
        assert(timed.last_chat_ms_ == 123456 && timed.last_voice_ms_ == 123456 && timed.last_mentions_ms_ == 123456);
        discord::Request restart;
        restart.kind = discord::Request::Kind::qr_restart;
        std::string posted;
        std::thread server([&] {
            serve_one(R"({"ok":true})", 202, &posted);
            serve_one(R"({"api_version":6,"state":"login"})", 200);
        });
        timed.handle(restart);
        server.join();
        assert(posted.find("POST /api/qr-restart ") == 0);
        assert(timed.snapshot_.connection == discord::Connection::signing_in);
    }
    {
        discord::Client login(ntohs(address.sin_port));
        exchange(R"({"api_version":6,"state":"login","key_error":"cannot write /usb/control.key: Read-only file system"})", 200,
                 [&] { login.poll_state(); });
        assert(login.snapshot_.login_key_problem);
        assert(login.snapshot_.login_note.find("Core key: cannot write") == 0);
        assert(login.snapshot_.login_note.find("No core key") == std::string::npos);
        exchange(R"({"api_version":6,"state":"scanned","key_error":"write failed"})", 200,
                 [&] { login.poll_state(); });
        assert(!login.snapshot_.login_key_problem);
        exchange(R"({"api_version":6,"state":"login","qr":"1","qr_size":1,"key_error":"write failed"})", 200,
                 [&] { login.poll_state(); });
        assert(!login.snapshot_.login_key_problem);
        hui::ps5::fixture_key.clear();
        exchange(R"({"api_version":6,"state":"login"})", 200, [&] { login.poll_state(); });
        assert(login.snapshot_.login_key_problem);
        assert(login.snapshot_.login_note == "No core key: /app0/control.key missing or short");
        hui::ps5::fixture_key.assign(64, 'a');
    }
    poll("starting", ",\"session\":1,\"console_user\":-1,\"console_generation\":0");
    assert(client.snapshot_.console_user == -1 && client.snapshot_.console_generation == 0);
    poll("ready", ",\"session\":1,\"console_user\":17,\"console_generation\":4");
    assert(client.snapshot_.console_user == 17 && client.snapshot_.console_generation == 4);
    poll("ready", ",\"session\":1,\"console_user\":17,\"console_generation\":4");
    assert(client.snapshot_.console_user == 17 && client.snapshot_.console_generation == 4);
    client.snapshot_.me.id = "old-account";
    exchange(R"({"me":{"id":"new-account"},"version":1})", 200,
             [&] { client.poll_chat(); });
    assert(client.snapshot_.console_user == 17 && client.snapshot_.console_generation == 4);
    poll("ready", ",\"session\":1,\"console_user\":4294967295,\"console_generation\":4294967296");
    assert(client.snapshot_.console_user == -1 && client.snapshot_.console_generation == 0);
    poll("ready", ",\"session\":1,\"console_user\":17.5,\"console_generation\":4.5");
    assert(client.snapshot_.console_user == -1 && client.snapshot_.console_generation == 0);
    poll("ready", ",\"session\":1"); // older cores cannot select a user-bound resource
    assert(client.snapshot_.console_user == -1 && client.snapshot_.console_generation == 0);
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
    discord::Request stale;
    stale.account = first;
    stale.kind = discord::Request::Kind::send;
    stale.channel_id = "old-chat";
    stale.content = "private draft";
    client.submit(stale);
    assert(client.queue_.empty() && !client.snapshot_.messages.count("old-chat"));
    stale.kind = discord::Request::Kind::sign_out;
    client.submit(stale);
    assert(client.queue_.empty());
    stale.kind = discord::Request::Kind::set_pref;
    client.submit(stale);
    assert(client.queue_.size() == 1);
    client.queue_.clear();
    stale.kind = discord::Request::Kind::open_channel;
    stale.account = client.account_;
    client.submit(stale);
    assert(client.queue_.size() == 1);
    client.queue_.clear();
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
    assert(client.snapshot_.sign_out_error == "Could not sign out. Try again.");
    exchange("{}", 502, [&] { client.handle(signout); });
    assert(client.snapshot_.account == first + 6 && client.ready_);
    assert(client.snapshot_.sign_out_error ==
           "Could not reach Discord to sign out. You are still signed in; try again.");
    exchange("", 0, [&] { client.handle(signout); });
    assert(client.snapshot_.account == first + 6 && client.ready_);
    assert(client.snapshot_.sign_out_error == "Dcord core is not responding. Try again.");
    exchange("{}", 200, [&] { client.handle(signout); });
    assert(client.take(snapshot));
    assert(snapshot.account == first + 7 && !client.ready_);
    assert(snapshot.sign_out_error.empty());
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

    // R10-9 (client side): Bluetooth Connect publishes acceptance + voice_seq only on HTTP 202.
    {
        const std::uint64_t seq_before = client.snapshot_.bt_connect.seq;
        const std::uint64_t voice_before = client.snapshot_.voice_seq;
        discord::Request bt_conn;
        bt_conn.kind = discord::Request::Kind::bt;
        bt_conn.content = "connect";
        bt_conn.user_id = "aa:bb:cc:dd:ee:02";
        exchange(R"({"error":"busy"})", 400, [&] { client.handle(bt_conn); });
        assert(client.snapshot_.bt_connect.seq == seq_before + 1);
        assert(!client.snapshot_.bt_connect.accepted);
        assert(client.snapshot_.bt_connect.addr == "aa:bb:cc:dd:ee:02");

        exchange(R"({"ok":true})", 202, [&] { client.handle(bt_conn); });
        assert(client.snapshot_.bt_connect.seq == seq_before + 2);
        assert(client.snapshot_.bt_connect.accepted);
        assert(client.snapshot_.bt_connect.addr == "aa:bb:cc:dd:ee:02");
        assert(client.snapshot_.bt_connect.voice_seq == voice_before);

        exchange(R"({"state":"idle"})", 200, [&] { client.poll_voice(); });
        assert(client.snapshot_.voice_seq == voice_before + 1);
    }

    // R10-8: banner freshness uses the monotonic clock (no wall clock / min-skew lockup).
    {
        static std::int64_t fake_mono = 1000;
        client.steady_clock_ = []() -> std::int64_t { return fake_mono; };
        client.events_next_ = -1;
        client.banner_freshness_.reset();
        client.snapshot_.notices.clear();
        client.set_front(true);

        auto sf = [](std::int64_t time_ms) {
            return std::to_string(static_cast<std::uint64_t>(time_ms - discord::kDiscordEpochMs) << 22);
        };
        auto msg_event = [&](std::int64_t time_ms, const char *text) {
            return std::string(R"({"t":"MESSAGE_CREATE","id":")") + sf(time_ms) +
                   R"(","channel_id":"c1","guild_id":"","notify":3,"content":")" + text +
                   R"(","author":{"id":"u2","username":"Friend"}})";
        };

        // First contact initializes monotonic poll baseline without emitting backlog.
        exchange(R"({"next":10,"events":[]})", 200, [&] { assert(client.poll_events()); });
        assert(client.events_next_ == 10 && client.snapshot_.notices.empty());

        // Live message at a timestamp far from real wall clock still emits a banner.
        const std::int64_t t0 = discord::kDiscordEpochMs + 100000000;
        fake_mono = 2000;
        exchange(R"({"next":11,"events":[)" + msg_event(t0, "first") + "]}", 200,
                 [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == 1 && client.snapshot_.notices.back().text == "first");

        // Resume with only queued messages, while the monotonic clock advanced
        // less than Discord's clock. No queued message may establish a new skew anchor.
        fake_mono = 22000;
        const std::size_t before_gap = client.snapshot_.notices.size();
        exchange(R"({"next":12,"events":[)" + msg_event(t0 + 3600000, "resume-backlog") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_gap);

        // Subsequent live receives work immediately, regardless of Discord clock offset.
        fake_mono += 1000;
        exchange(R"({"next":13,"events":[)" + msg_event(t0 + 3601000, "live-after-resume") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_gap + 1);
        assert(client.snapshot_.notices.back().text == "live-after-resume");

        // A late batch older than the last live receive cannot replay a channel banner.
        fake_mono += 1000;
        exchange(R"({"next":14,"events":[)" + msg_event(t0 + 3600000, "older-backlog") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_gap + 1);

        // Quiet interval: empty polls keep running, but Discord/app clocks drift by
        // 20 s. No message-derived offset bucket may suppress the next live message.
        for (int i = 0; i < 100; ++i)
        {
            fake_mono += 6000;
            exchange(R"({"next":14,"events":[]})", 200, [&] { assert(client.poll_events()); });
        }
        fake_mono += 1000;
        exchange(R"({"next":15,"events":[)" + msg_event(t0 + 4182000, "live-after-quiet") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_gap + 2);
        assert(client.snapshot_.notices.back().text == "live-after-quiet");

        // Newest per channel wins even when batch order is reversed. Separate
        // channels retain their own ordering; duplicate messages are not new receives.
        fake_mono += 1000;
        const std::size_t before_batch = client.snapshot_.notices.size();
        exchange(R"({"next":17,"events":[)" + msg_event(t0 + 4184000, "newest") + "," +
                     msg_event(t0 + 4183000, "older-in-batch") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_batch + 1);
        assert(client.snapshot_.notices.back().text == "newest");
        fake_mono += 1000;
        exchange(R"({"next":18,"events":[)" + msg_event(t0 + 4184000, "duplicate") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_batch + 1);

        // A newer non-notifying message cannot hide a notifying receive.
        fake_mono += 1000;
        std::string silent = msg_event(t0 + 4186000, "silent");
        silent.replace(silent.find("\"notify\":3"), 10, "\"notify\":0");
        exchange(R"({"next":20,"events":[)" + msg_event(t0 + 4185000, "notify-before-silent") +
                     "," + silent + "]}", 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_batch + 2);
        assert(client.snapshot_.notices.back().text == "notify-before-silent");

        // Buffered empty reply spans suspension; next poll's backlog stays quiet.
        static int clock_calls = 0;
        clock_calls = 0;
        client.steady_clock_ = []() -> std::int64_t {
            if (++clock_calls == 2)
                fake_mono += discord::BannerFreshness::kFreshMs;
            return fake_mono;
        };
        exchange(R"({"next":20,"events":[]})", 200, [&] { assert(client.poll_events()); });
        assert(!client.banner_freshness_.have_poll);
        client.steady_clock_ = []() -> std::int64_t { return fake_mono; };
        fake_mono += 100;
        exchange(R"({"next":21,"events":[)" + msg_event(t0 + 4187000, "buffered-backlog") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.size() == before_batch + 2);
        fake_mono += 100;
        exchange(R"({"next":22,"events":[)" + msg_event(t0 + 4188000, "live-again") + "]}",
                 200, [&] { assert(client.poll_events()); });
        assert(client.snapshot_.notices.back().text == "live-again");

        // Reset exactly after parsing, before taking mutex_: first/gap/normal
        // replies must leave the new account's cursor and freshness untouched.
        static discord::Client *reset_client = nullptr;
        reset_client = &client;
        for (long cursor : {-1L, 100L, 5L})
        {
            client.events_next_ = cursor;
            clock_calls = 0;
            client.steady_clock_ = []() -> std::int64_t {
                if (++clock_calls == 2)
                {
                    std::lock_guard<std::mutex> lock(reset_client->mutex_);
                    ++reset_client->account_;
                    reset_client->events_next_ = -1;
                    reset_client->banner_freshness_.reset();
                }
                return fake_mono;
            };
            exchange(R"({"next":23,"events":[]})", 200, [&] { assert(client.poll_events()); });
            assert(client.events_next_ == -1);
            assert(!client.banner_freshness_.have_poll && client.banner_freshness_.newest.empty());
        }

        discord::BannerFreshness bf;
        bf.receive("c1", "100", 1000);
        bf.receive("c2", "99", 1000);
        assert(bf.is_fresh("c1", "100", 15999));
        assert(!bf.is_fresh("c1", "100", 16000)); // exact receive-age cutoff
        assert(!bf.is_fresh("c1", "100", 999));   // no negative ages
        assert(bf.is_fresh("c2", "99", 1000));
        bf.receive("c1", "99", 2000);
        assert(!bf.is_fresh("c1", "99", 2000));
        bf.receive("c1", "100", 2000); // duplicate cannot renew its receive age
        assert(!bf.is_fresh("c1", "100", 16000));
        bf.reset();
        assert(!bf.is_fresh("c1", "100", 1000));

        client.steady_clock_ = nullptr;
    }

    // R10-6: core replacement retries after a failed /api/quit, keeps the Updating screen during
    // retries, and latches replaced_core_ only once /api/quit is accepted.
    {
        static std::int64_t rep_mono = 10000;
        client.steady_clock_ = []() -> std::int64_t { return rep_mono; };
        client.bundled_version_override_ = "0.7.0";
        client.replaced_core_ = false;
        client.replacing_core_ = false;
        client.replaced_version_.clear();
        client.replaced_ms_ = 0;
        client.voice_known_ = true;
        client.snapshot_.voice = discord::Voice{};
        client.signing_out_ = false;

        const std::string old_state = R"({"api_version":6,"version":"0.6.0","state":"ready","session":3})";
        std::string req1, req2;

        // First replacement attempt: /api/quit fails with 503 -> must NOT latch replaced_core_.
        {
            std::thread server([&] {
                serve_one(old_state, 200, &req1);
                serve_one("", 503, &req2);
            });
            client.poll_state();
            server.join();
        }
        assert(req1.find("GET /api/state") == 0);
        assert(req2.find("POST /api/quit") == 0);
        assert(!client.replaced_core_ && client.replacing_core_);
        assert(client.snapshot_.connection == discord::Connection::starting);
        assert(client.snapshot_.waiting_title == "Updating…");

        // Healthy polls inside backoff neither retry quit nor renew startup clock.
        const auto started = client.replaced_ms_;
        rep_mono += 200;
        exchange(old_state, 200, [&] { client.poll_state(); });
        no_connection();
        assert(client.replaced_ms_ == started);
        assert(!client.core_connection_.fast(rep_mono));

        // Transient failed poll between retries keeps the Updating screen (not Reconnecting).
        rep_mono += 1000;
        exchange("", 0, [&] { client.poll_state(); });
        assert(!client.replaced_core_ && client.replacing_core_);
        assert(client.snapshot_.connection == discord::Connection::starting);
        assert(client.snapshot_.waiting_title == "Updating…");

        // Second replacement attempt: retries /api/quit and receives 200 OK -> latches replaced_core_.
        req1.clear();
        req2.clear();
        rep_mono += 1000;
        {
            std::thread server([&] {
                serve_one(old_state, 200, &req1);
                serve_one(R"({"ok":true})", 200, &req2);
            });
            client.poll_state();
            server.join();
        }
        assert(req1.find("GET /api/state") == 0);
        assert(req2.find("POST /api/quit") == 0);
        assert(client.replaced_core_ && !client.replacing_core_);
        assert(client.replaced_version_ == "0.6.0");
        assert(client.snapshot_.connection == discord::Connection::starting);
        assert(client.snapshot_.waiting_title == "Updating…");

        // Third poll while old core winds down: stays Updating, does NOT send another /api/quit.
        rep_mono += 1000;
        req1.clear();
        exchange(old_state, 200, [&] { client.poll_state(); });
        no_connection();
        assert(client.replaced_core_);
        assert(client.snapshot_.connection == discord::Connection::starting);
        assert(client.snapshot_.waiting_title == "Updating…");

        // Permanent refusals stop immediately; transient failures stop at 60 s.
        for (int status : {401, 403, 404, 503})
            for (bool compatible : {false, true})
            {
                client.replaced_core_ = client.replacing_core_ = client.replacement_abandoned_ = false;
                client.replacement_retry_ms_ = 0;
                const std::string state = compatible ? old_state :
                    R"({"api_version":4,"version":"0.6.0","state":"ready","session":3})";
                std::thread server([&] {
                    serve_one(state, 200);
                    serve_one("", status);
                });
                client.poll_state();
                server.join();
                assert(client.replacement_abandoned_ == (status != 503));
                assert(client.replacing_core_ == (status == 503));
                const auto began = client.replaced_ms_;
                if (status == 503)
                {
                    rep_mono += 2000;
                    std::thread retry([&] {
                        serve_one(state, 200);
                        serve_one("", 503);
                    });
                    client.poll_state();
                    retry.join();
                    assert(client.replaced_ms_ == began);
                    assert(!client.core_connection_.fast(rep_mono));
                    if (compatible)
                    {
                        client.snapshot_.voice.state = discord::VoiceState::connected;
                        rep_mono = began + 59000;
                        exchange(state, 200, [&] { client.poll_state(); });
                        no_connection();
                        assert(client.replacing_core_ && client.replaced_ms_ == began);
                        client.snapshot_.voice = {};
                    }
                    rep_mono = began + 60000;
                }
                exchange(state, 200, [&] { client.poll_state(); });
                no_connection();
                assert(client.replacement_abandoned_ && !client.replacing_core_);
                assert(client.snapshot_.waiting_title.empty());
                assert(compatible ? client.snapshot_.connection == discord::Connection::ready :
                       client.snapshot_.status_message.find("This app needs core API") == 0);
                rep_mono += 10000;
                exchange(state, 200, [&] { client.poll_state(); });
                no_connection(); // abandonment survives later polls
            }

        client.steady_clock_ = nullptr;
        client.bundled_version_override_.clear();
    }

    close(listener);
    const auto account = client.snapshot_.account;
    client.handle(signout); // core unreachable: connection refused, not a Discord failure
    assert(client.snapshot_.account == account);
    assert(client.snapshot_.sign_out_error == "Dcord core is not responding. Try again.");
}
