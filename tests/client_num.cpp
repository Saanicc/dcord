// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise double-to-integer clamping and apply_tree against out-of-range JSON numbers.
// Fake only loopback/file boundaries; production poll_state and start_core run unchanged.
#include <algorithm>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <cassert>
#include <cerrno>
namespace {
constexpr int kFakeSocket = 100000;
std::string fixture_version, fixture_core, state_body, wire_reply;
std::vector<std::string> http_requests;
bool elf_socket, fail_upload, refuse_http;
int fail_fcntl = 0, connect_calls = 0;
int fallback_files, legacy_fallback_files, bundled_files, http_status = 200, quit_status = 200;
const char *test_file_path(const char *path)
{
    if (!strcmp(path, "/app0/version.txt")) return fixture_version.c_str();
    if (!strcmp(path, "/app0/assets/dcord.prev.elf")) { ++fallback_files; return fixture_core.c_str(); }
    if (!strcmp(path, "/app0/assets/dcord.elf")) { ++bundled_files; return fixture_core.c_str(); }
    if (!strcmp(path, "/app0/assets/ps5-discord.prev.elf")) { ++legacy_fallback_files; return fixture_core.c_str(); }
    return path;
}
int fake_socket(int, int, int) { return kFakeSocket; }
int fake_connect(int fd, const sockaddr *to, socklen_t)
{
    assert(fd == kFakeSocket);
    ++connect_calls;
    elf_socket = ntohs(reinterpret_cast<const sockaddr_in *>(to)->sin_port) == 9021;
    if (!elf_socket && refuse_http) { errno = ECONNREFUSED; return -1; }
    wire_reply = "HTTP/1.0 " + std::to_string(http_status) + " OK\r\n\r\n" + state_body;
    return 0;
}
int fake_setsockopt(int, int, int, const void *, socklen_t) { return 0; }
int fake_fcntl(int fd, int cmd, ...)
{
    if (fd == kFakeSocket && cmd == fail_fcntl) { errno = EIO; return -1; }
    return fd == kFakeSocket ? 0 : ::fcntl(fd, cmd, 0);
}
int fake_poll(pollfd *fds, nfds_t nfds, int timeout)
{
    if (nfds == 1 && fds[0].fd == kFakeSocket)
    {
        fds[0].revents = POLLOUT;
        return 1;
    }
    return ::poll(fds, nfds, timeout);
}
int fake_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (fd == kFakeSocket && optname == SO_ERROR && optval && optlen &&
        *optlen >= static_cast<socklen_t>(sizeof(int)))
    {
        *static_cast<int *>(optval) = 0;
        return 0;
    }
    return ::getsockopt(fd, level, optname, optval, optlen);
}
ssize_t fake_send(int fd, const void *data, size_t size, int)
{
    assert(fd == kFakeSocket);
    if (elf_socket && fail_upload) { errno = EIO; return -1; }
    if (!elf_socket)
    {
        http_requests.emplace_back(static_cast<const char *>(data), size);
        if (http_requests.back().find("POST /api/quit ") == 0)
            wire_reply = "HTTP/1.0 " + std::to_string(quit_status) + " Fixture\r\n\r\n{}";
    }
    return static_cast<ssize_t>(size);
}
ssize_t fake_recv(int fd, void *data, size_t size, int)
{
    assert(fd == kFakeSocket);
    const size_t n = std::min(size, wire_reply.size());
    memcpy(data, wire_reply.data(), n);
    wire_reply.erase(0, n);
    return static_cast<ssize_t>(n);
}
int fake_close(int fd) { return fd == kFakeSocket ? 0 : ::close(fd); }
} // namespace
#define socket fake_socket
#define connect fake_connect
#define setsockopt fake_setsockopt
#define fcntl fake_fcntl
#define poll fake_poll
#define getsockopt fake_getsockopt
#define send fake_send
#define recv fake_recv
#define close fake_close
#define fopen(path, mode) fopen(test_file_path(path), mode)
#include "../app/src/discord/client.cpp"
#undef socket
#undef connect
#undef setsockopt
#undef fcntl
#undef poll
#undef getsockopt
#undef send
#undef recv
#undef close
#undef fopen


#include <atomic>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
std::atomic<int> g_log_calls{0};
} // namespace

namespace hui::sys
{
void log(const char *, ...)
{
    g_log_calls.fetch_add(1, std::memory_order_relaxed);
}
} // namespace hui::sys

namespace discord
{
struct ClientTestAccess
{
    static void poll(Client &client) { client.poll_state(); }
    static void idle_voice(Client &client) { client.voice_known_ = true; }
    static void clock(Client &client, std::int64_t (*clock)()) { client.steady_clock_ = clock; }
    static bool replaced(const Client &client) { return client.replaced_core_; }
    static Connection connection(const Client &client) { return client.snapshot_.connection; }
};
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    if (snapshot.me.id == id)
        return &snapshot.me;
    for (const User &user : snapshot.friends)
        if (user.id == id)
            return &user;
    return nullptr;
}

std::size_t emoji_length(std::string_view, std::size_t) { return 0; }
bool render_lottie(const std::string &, int, FrameSheet &, int) { return false; }
bool decode_gif(const std::string &, FrameSheet &) { return false; }
} // namespace discord

extern "C"
{
stbi_uc *stbi_load_from_memory(stbi_uc const *, int, int *, int *, int *, int) { return nullptr; }
void stbi_image_free(void *) {}
}

static void fallback_cases()
{
    char version_path[] = "/tmp/dcord-client-version-XXXXXX";
    char core_path[] = "/tmp/dcord-client-core-XXXXXX";
    int fd = mkstemp(version_path);
    assert(fd >= 0 && write(fd, "new-version\n", 12) == 12);
    close(fd);
    fd = mkstemp(core_path);
    assert(fd >= 0 && write(fd, "fake-elf", 8) == 8);
    close(fd);
    fixture_version = version_path;
    fixture_core = core_path;
    using namespace discord;
    auto reset = [&] {
        g_core_launcher.reset();
        g_core_launcher.sends = 3; // three bundled starts failed
        fail_upload = refuse_http = false;
        http_requests.clear();
        fallback_files = legacy_fallback_files = bundled_files = 0;
        http_status = quit_status = 200;
        state_body = R"({"api_version":6,"version":"alpha.2","state":"ready"})";
    };
    auto quits = [&] {
        int n = 0;
        for (const auto &request : http_requests)
            if (request.find("POST /api/quit ") == 0) ++n;
        return n;
    };
    reset();
    start_core();
    assert(fallback_files == 1 && legacy_fallback_files == 0 && bundled_files == 0);
    assert(!g_core_launcher.pending_fallback_path.empty() && g_core_launcher.confirmed_fallback_path.empty()); // upload alone is not confirmation
    {
        Client client;
        http_status = 500;
        ClientTestAccess::poll(client);
        assert(g_core_launcher.confirmed_fallback_path.empty() && !g_core_launcher.pending_fallback_path.empty() && quits() == 0);
        const std::string pending = g_core_launcher.pending_fallback_path;
        fail_upload = true;
        g_core_launcher.has_last_start = false;
        start_core();
        fail_upload = false;
        assert(fallback_files == 1 && legacy_fallback_files == 1 && bundled_files == 0);
        assert(g_core_launcher.pending_fallback_path == pending);
        http_status = 200;
        ClientTestAccess::poll(client); // usable fallback needs no voice probe before Home
        assert(!g_core_launcher.confirmed_fallback_path.empty() && !ClientTestAccess::replaced(client));
        assert(quits() == 0 && ClientTestAccess::connection(client) == Connection::ready);
        assert(g_core_launcher.sends == 0);
        // A later refusal must launch the fallback again despite the reset send count.
        refuse_http = true;
        for (int i = 0; i < 3; ++i) {
            g_core_launcher.has_last_start = false;
            ClientTestAccess::poll(client);
        }
        // Failed retry read the legacy fallback; only the third refusal rereads the confirmed fallback.
        assert(fallback_files == 2 && legacy_fallback_files == 1 && bundled_files == 0);
        assert(!g_core_launcher.pending_fallback_path.empty());
        refuse_http = false;
        ClientTestAccess::poll(client);
        assert(quits() == 0 && ClientTestAccess::connection(client) == Connection::ready);
        // Compatibility is mandatory even for this confirmed fallback version.
        ClientTestAccess::idle_voice(client);
        state_body = R"({"api_version":4,"version":"alpha.2","state":"ready"})";
        ClientTestAccess::poll(client);
        assert(quits() == 1 && ClientTestAccess::connection(client) != Connection::ready);
        assert(g_core_launcher.confirmed_fallback_path.empty()); // same version string cannot retain an incompatible fallback
        assert(ClientTestAccess::replaced(client));
        // Replacement must try the bundled core on the very next refusal.
        const int previous_fallback_files = fallback_files;
        const int previous_bundled_files = bundled_files;
        refuse_http = true;
        g_core_launcher.has_last_start = false; // bypass the upload throttle without waiting
        ClientTestAccess::poll(client);
        assert(g_core_launcher.sends == 1 && g_core_launcher.pending_fallback_path.empty());
        assert(fallback_files == previous_fallback_files);
        assert(bundled_files == previous_bundled_files + 1);
    }
    for (bool failed_send : {false, true}) {
        reset();
        fail_upload = failed_send;
        if (failed_send) start_core(); // full-send requirement
        else {
            g_core_launcher.confirmed_fallback_path = "/app0/assets/dcord.prev.elf";
            g_core_launcher.confirmed_fallback_version = "different-version";
        }
        assert(g_core_launcher.pending_fallback_path.empty());
        Client client;
        ClientTestAccess::idle_voice(client);
        ClientTestAccess::poll(client);
        assert(quits() == 1 && ClientTestAccess::replaced(client));
    }
    // Live client path: accepted replacement, refused port, three unanswered
    // bundled starts, then an incompatible fallback that owns the port. Retirement
    // must retry independently of replaced_core_, including the same version string.
    reset();
    g_core_launcher.sends = 0;
    {
        Client client;
        ClientTestAccess::idle_voice(client);
        state_body = R"({"api_version":4,"version":"alpha.2","state":"ready"})";
        ClientTestAccess::poll(client);
        assert(quits() == 1 && ClientTestAccess::replaced(client));
        for (int i = 0; i < 4; ++i)
        {
            refuse_http = true;
            g_core_launcher.has_last_start = false;
            ClientTestAccess::poll(client); // real refusal decision invokes start_core
        }
        assert(fallback_files == 1 && bundled_files == 3);
        assert(g_core_launcher.pending_fallback_path == "/app0/assets/dcord.prev.elf");
        refuse_http = false;
        // Failed retry upload must retain the earlier incompatible candidate marker.
        fail_upload = true;
        g_core_launcher.has_last_start = false;
        start_core();
        fail_upload = false;
        assert(g_core_launcher.unconfirmed_candidate);
        static std::int64_t retry_now = 100000;
        ClientTestAccess::clock(client, []() -> std::int64_t { return retry_now; });
        const int launches = fallback_files + bundled_files + legacy_fallback_files;
        quit_status = 503; // state succeeds; retirement quit fails
        ClientTestAccess::poll(client);
        assert(quits() == 2 && ClientTestAccess::connection(client) == Connection::starting);
        assert(g_core_launcher.sends == 5); // incompatible answer must not restart bundled attempts
        quit_status = 202;
        retry_now += 2000;
        ClientTestAccess::poll(client);
        assert(quits() == 3 && ClientTestAccess::replaced(client));
        assert(!g_core_launcher.unconfirmed_candidate);
        ClientTestAccess::poll(client); // accepted quit still winding down: no second quit/upload
        assert(quits() == 3);
        assert(fallback_files + bundled_files + legacy_fallback_files == launches);
        for (int i = 0; i < 3; ++i)
        {
            refuse_http = true;
            g_core_launcher.has_last_start = false;
            ClientTestAccess::poll(client);
        }
        assert(legacy_fallback_files == 2);
        assert(g_core_launcher.pending_fallback_path == "/app0/assets/ps5-discord.prev.elf");
        refuse_http = false;
        state_body = R"({"api_version":6,"version":"legacy-compatible","state":"ready"})";
        ClientTestAccess::poll(client);
        assert(ClientTestAccess::connection(client) == Connection::ready && quits() == 3);
        assert(g_core_launcher.confirmed_fallback_path == "/app0/assets/ps5-discord.prev.elf");
        quit_status = 200;
    }
    // A bundled response to a successful fallback attempt must not retain fallback status.
    reset();
    start_core();
    state_body = R"({"api_version":6,"version":"new-version","state":"ready"})";
    {
        Client client;
        ClientTestAccess::poll(client);
        assert(g_core_launcher.confirmed_fallback_path.empty() && quits() == 0);
    }
    unlink(version_path);
    unlink(core_path);
}

// R20-3: expanded mentions can contain many unmatched Markdown link openings.
static void readable_unmatched_links()
{
    using nlohmann::json;
    const std::string name(8192, '[');
    const json message = {{"mentions", json::array({{{"id", "2"}, {"username", name}}})}};
    std::string content, expected;
    for (int i = 0; i < 128; ++i)
    {
        content += "<@2>";
        expected += "@" + name;
    }
    assert(discord::readable(content, message) == expected);
    // A later rejected delimiter must not restart a search for every opening.
    for (const char *suffix : {"](x)", "](ftp://example.com)", "\n](https://example.com)"})
        assert(discord::readable(content + suffix, message) == expected + suffix);
    // Over the scan limit links stay as written (fast); a normal-size message is stripped.
    const json linked_message = {{"mentions", json::array({{{"id", "2"}, {"username", "[label](https://example.com)"}}})}};
    std::string big;
    for (int i = 0; i < 1024; ++i)
        big += "<@2>";
    assert(discord::readable(big, linked_message).find("](https://example.com)") != std::string::npos);
    assert(discord::readable("<@2> <@2>", linked_message) == "@label @label");
    assert(discord::readable("[[a](http://x)](http://y)", json::object()) == "[a](http://y)");
    assert(discord::readable("[a[b](http://x) [c](http://y)", json::object()) == "ab [c");
    assert(discord::readable("[](http://x)[b](http://y)", json::object()) == "[b](http://y)");
    assert(discord::readable("[[[no link", json::object()) == "[[[no link");
    assert(discord::readable("[label](https://example.com) [unfinished](", json::object()) ==
           "label [unfinished](");
    assert(discord::readable("[one](ftp://example.com) [two](https://example.com)", json::object()) ==
           "[one](ftp://example.com) two");
}

int main()
{
    readable_unmatched_links();
    for (int cmd : {F_GETFL, F_SETFL})
    {
        fail_fcntl = cmd;
        const int before = connect_calls;
        (void)discord::upload_core_elf("elf", discord::steady_ms() + 1000);
        assert(connect_calls == before + 1); // R19-2: fcntl failing (as on the console) must not stop the upload
    }
    fail_fcntl = 0;
    fallback_cases();
    using discord::clamp_num;
    using nlohmann::json;

    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const int imin = std::numeric_limits<int>::min();
    const int imax = std::numeric_limits<int>::max();
    const std::int64_t i64min = std::numeric_limits<std::int64_t>::min();
    const std::int64_t i64max = std::numeric_limits<std::int64_t>::max();
    const std::uint64_t u64max = std::numeric_limits<std::uint64_t>::max();

    // Full-range int: NaN maps to default; out-of-range and inf clamp cleanly.
    assert(clamp_num(nan, 7) == 7);
    assert(clamp_num(-nan, -1) == -1);
    assert(clamp_num(inf, 7) == imax);
    assert(clamp_num(-inf, 7) == imin);
    assert(clamp_num(1e300, 7) == imax);
    assert(clamp_num(-1e300, 7) == imin);
    assert(clamp_num(555555555555550.0, 0) == imax);
    assert(clamp_num(-555555555555550.0, 0) == imin);
    assert(clamp_num(2147483647.0, 0) == imax);
    assert(clamp_num(2147483647.9, 0) == imax);
    assert(clamp_num(2147483648.0, 0) == imax);
    assert(clamp_num(-2147483648.0, 0) == imin);
    assert(clamp_num(-2147483648.9, 0) == imin);
    assert(clamp_num(-2147483649.0, 0) == imin);
    assert(clamp_num(0.0, 7) == 0);
    assert(clamp_num(-0.0, 7) == 0);
    assert(clamp_num(42.0, 0) == 42);
    assert(clamp_num(-42.0, 0) == -42);
    assert(clamp_num(42.9, 0) == 42);
    assert(clamp_num(-42.9, 0) == -42);
    assert(clamp_num(2147483646.9, 0) == imax - 1);
    assert(clamp_num(-2147483647.9, 0) == imin + 1);

    // Bounded int: preserves caller bounds before casting.
    assert(clamp_num(nan, 5, 0, 10) == 5);
    assert(clamp_num(nan, 99, 0, 10) == 10);
    assert(clamp_num(inf, 5, 0, 10) == 10);
    assert(clamp_num(-inf, 5, 0, 10) == 0);
    assert(clamp_num(1e300, 0, 0, 65535) == 65535);
    assert(clamp_num(-1e300, 0, 0, 65535) == 0);
    assert(clamp_num(555555555555550.0, 0, 0, 4) == 4);
    assert(clamp_num(-0.5, 1, 0, 4) == 0);
    assert(clamp_num(4.9, 1, 0, 4) == 4);
    assert(clamp_num(2.9, 1, 0, 4) == 2);

    // 64-bit signed (std::int64_t, long, long long): upper bound 2^63 must not overflow.
    assert(clamp_num<std::int64_t>(nan, -1) == -1);
    assert(clamp_num<std::int64_t>(inf, 0) == i64max);
    assert(clamp_num<std::int64_t>(-inf, 0) == i64min);
    assert(clamp_num<std::int64_t>(1e300, 0) == i64max);
    assert(clamp_num<std::int64_t>(-1e300, 0) == i64min);
    assert(clamp_num<std::int64_t>(9223372036854775808.0, 0) == i64max);
    assert(clamp_num<std::int64_t>(-9223372036854775808.0, 0) == i64min);
    assert(clamp_num<std::int64_t>(std::nextafter(9223372036854775808.0, 0.0), 0) == 9223372036854774784LL);
    assert(clamp_num<std::int64_t>(555555555555550.0, 0) == 555555555555550LL);
    assert(clamp_num<long>(1e300, 0) == std::numeric_limits<long>::max());
    assert(clamp_num<long long>(-1e300, -1) == std::numeric_limits<long long>::min());

    // 64-bit unsigned (std::uint64_t): negatives clamp to 0; >= 2^64 clamps to UINT64_MAX.
    assert(clamp_num<std::uint64_t>(nan, 9) == 9ULL);
    assert(clamp_num<std::uint64_t>(-inf, 9) == 0ULL);
    assert(clamp_num<std::uint64_t>(-1e300, 9) == 0ULL);
    assert(clamp_num<std::uint64_t>(-0.5, 9) == 0ULL);
    assert(clamp_num<std::uint64_t>(inf, 0) == u64max);
    assert(clamp_num<std::uint64_t>(1e300, 0) == u64max);
    assert(clamp_num<std::uint64_t>(18446744073709551616.0, 0) == u64max);
    assert(clamp_num<std::uint64_t>(std::nextafter(18446744073709551616.0, 0.0), 0) == 18446744073709549568ULL);
    assert(clamp_num<std::uint64_t>(555555555555550.0, 0) == 555555555555550ULL);

    // apply_tree with out-of-range channel/DM/sticker/member numbers must not trip UBSan.
    const json tree = json::parse(R"({
        "me": {"id": "1", "username": "me"},
        "users": {
            "2": {"id": "2", "username": "bob"},
            "3": {"id": "3", "username": "cara"}
        },
        "guilds": [{
            "id": "g1",
            "name": "Guild",
            "member_count": 555555555555550,
            "stickers": [{"id": "s1", "name": "wave", "format_type": 555555555555550}],
            "channels": [
                {"id": "cat1", "name": "Main", "type": 4, "position": 0},
                {"id": "ch1", "name": "general", "type": 555555555555550, "parent_id": "cat1", "position": 1},
                {"id": "ch2", "name": "news", "type": 5, "position": 0}
            ]
        }],
        "dms": [
            {"id": "dm1", "type": 555555555555550, "recipient_ids": ["2"]},
            {"id": "dm2", "type": 1, "recipient_ids": ["3"]}
        ]
    })");
    discord::Snapshot snap;
    discord::apply_tree(snap, tree);
    assert(snap.guilds.size() == 1);
    assert(snap.guilds[0].members == imax);
    assert(snap.guilds[0].stickers.size() == 1 && snap.guilds[0].stickers[0].format == imax);
    assert(snap.guilds[0].channels.size() == 2);
    assert(snap.guilds[0].channels[0].id == "ch2" &&
           snap.guilds[0].channels[0].kind == discord::ChannelKind::announcement);
    assert(snap.guilds[0].channels[1].id == "ch1" &&
           snap.guilds[0].channels[1].kind == discord::ChannelKind::text &&
           snap.guilds[0].channels[1].category == "Main");
    assert(snap.dm_by_user.count("2") == 0);
    assert(snap.dm_by_user.at("3") == "dm2");

    // message_from with out-of-range type, sticker format_type and reaction count.
    const json msg = json::parse(R"({
        "id": "100",
        "channel_id": "ch1",
        "content": "hi",
        "type": 555555555555550,
        "sticker_items": [{"id": "s1", "name": "wave", "format_type": 555555555555550}],
        "reactions": [{"emoji": {"name": "ok"}, "count": 555555555555550, "me": false}]
    })");
    const discord::Message m = discord::message_from(msg, "1");
    assert(m.content == "hi");
    assert(m.stickers.size() == 1 && m.stickers[0].format == imax);
    assert(m.reactions.size() == 1 && m.reactions[0].count == imax);

    // R10-2: failed() deduplicates, closes its fd, and is safe across concurrent HTTP worker threads.
    {
        g_log_calls.store(0, std::memory_order_relaxed);
        int pfd[2] = {-1, -1};
        assert(pipe(pfd) == 0);
        errno = ECONNREFUSED;
        const discord::Reply r1 = discord::failed(discord::Reply{}, "connect-test-stage", pfd[0]);
        assert(r1.status == -1);
        assert(fcntl(pfd[0], F_GETFD) == -1 && errno == EBADF);
        close(pfd[1]);
        const int after_first = g_log_calls.load(std::memory_order_relaxed);
        assert(after_first == 1);

        errno = ECONNREFUSED;
        (void)discord::failed(discord::Reply{}, "connect-test-stage");
        assert(g_log_calls.load(std::memory_order_relaxed) == after_first);

        errno = ETIMEDOUT;
        (void)discord::failed(discord::Reply{}, "connect-test-stage");
        assert(g_log_calls.load(std::memory_order_relaxed) == after_first + 1);

        // Concurrent calls with non-SSO strings across 4 threads must not race or corrupt heap.
        static constexpr const char *kStages[] = {
            "recv (over 16 MiB) worker",
            "recv (over 256 MiB) worker",
            "recv (no HTTP head) worker",
            "connect (loopback core) worker",
        };
        static constexpr int kErrnos[] = {ECONNREFUSED, EPIPE, ETIMEDOUT, ECONNRESET};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t)
        {
            workers.emplace_back([t] {
                for (int i = 0; i < 1000; ++i)
                {
                    errno = kErrnos[(i + t) & 3];
                    (void)discord::failed(discord::Reply{}, kStages[(i * 3 + t) & 3]);
                }
            });
        }
        for (std::thread &w : workers)
            w.join();
    }

    std::cout << "client num: fallback retention, NaN/inf/out-of-range clamping, apply_tree and failed() concurrency passed\n";
}
