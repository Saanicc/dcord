// ps5-discord - Voice audio on the console (see voice_audio.hpp).
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "platform/ps5/voice_audio.hpp"
#include "../../../../src/voice_relay.h"
#include "../../../../src/mic_owner.h"

#include "platform/ps5/sce_module.hpp"
#include "platform/ps5/system.hpp"

#include <cerrno>
#include <csignal>
#include <cmath>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern "C"
{
    int sceKernelLoadStartModule(const char *path, std::size_t argc, const void *argv,
                                 std::uint32_t flags, void *option, int *result);
    const char *sceKernelGetFsSandboxRandomWord();
    int sceAudioInOpen(int user, int type, int index, unsigned int grain_frames,
                       unsigned int frequency, unsigned int format);
    int sceAudioInInput(int handle, void *buffer);
    int sceAudioInClose(int handle);
}

namespace hui::ps5
{

namespace
{

// Capture for the core-published effective console user: type 0 (voice),
// 48 kHz, format 1 (S16 mono).
constexpr int kPortType = 0;
constexpr unsigned int kFrequency = 48000;
constexpr unsigned int kFormatS16Mono = 1;
constexpr std::size_t kPendingMax = 9600 * 2; // 200 ms of mic PCM waiting for the socket, bytes
// RMS of a full-scale-ish speech grain on the DualSense mic is about 6000-10000.
constexpr float kLevelFullScale = 6000.0f;

using OpenFn = int (*)(int, int, int, unsigned int, unsigned int, unsigned int);
using InputFn = int (*)(int, void *);
using CloseFn = int (*)(int);

struct MicApi
{
    OpenFn open = nullptr;
    InputFn input = nullptr;
    CloseFn close = nullptr;
    bool ok() const
    {
        return open && input && close;
    }
};

// The port's functions, found once; retried on the next open until they are.
const MicApi &mic_api()
{
    static MicApi api;
    if (api.ok())
        return api;
    const char *sandbox = sceKernelGetFsSandboxRandomWord();
    if (!sandbox)
        return api;
    const std::string path = std::string("/") + sandbox + "/common/lib/libSceAudioIn.sprx";
    const int lib = sceKernelLoadStartModule(path.c_str(), 0, nullptr, 0, nullptr, nullptr);
    MicApi found;
    resolve(lib, "libSceAudioIn.sprx", "sceAudioInOpen", found.open);
    resolve(lib, "libSceAudioIn.sprx", "sceAudioInInput", found.input);
    resolve(lib, "libSceAudioIn.sprx", "sceAudioInClose", found.close);
    if (found.ok())
        api = found;
    return api;
}

std::int64_t real_mono_ms()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

// Bounded non-blocking connect and framed hello send so a stalled loopback listener
// never blocks the link thread or VoiceAudio::stop().
int connect_core_with_key(std::uint16_t port, const std::string &key,
                          const std::atomic<bool> *stop = nullptr, int timeout_ms = 2000, bool *refused = nullptr)
{
    if (refused) *refused = false;
    if (key.empty() || timeout_ms <= 0 || (stop && stop->load(std::memory_order_relaxed)))
        return -1;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    // Best effort only: O_NONBLOCK from fcntl does not take on the console (see link_run).
    // Every call below polls first and passes MSG_DONTWAIT, so a blocking socket still
    // honours the deadline; loopback connect answers at once.
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            sys::log("[HUI] voice link: O_NONBLOCK not set (errno=%d), continuing", errno);
        }
    }
    sockaddr_in to{};
#ifdef __FreeBSD__
    to.sin_len = sizeof to;
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const std::int64_t deadline = real_mono_ms() + timeout_ms;
    bool connected = connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof to) == 0;
    int err = connected ? 0 : errno;
    if (!connected && err == EINPROGRESS)
    {
        for (;;)
        {
            if (stop && stop->load(std::memory_order_relaxed))
            {
                err = ECANCELED;
                break;
            }
            const std::int64_t rem = deadline - real_mono_ms();
            if (rem <= 0)
            {
                err = ETIMEDOUT;
                break;
            }
            const int slice = rem > 50 ? 50 : static_cast<int>(rem);
            pollfd p{fd, POLLOUT, 0};
            const int pr = poll(&p, 1, slice);
            if (pr < 0)
            {
                if (errno == EINTR)
                    continue;
                err = errno;
                break;
            }
            if (pr == 0)
                continue;
            socklen_t elen = sizeof err;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0)
                err = errno;
            connected = err == 0;
            break;
        }
    }
    if (!connected)
    {
        static int failures = 0; // every 20th (10 s at the retry pace), so the log stays readable
        if (err != ECANCELED && failures++ % 20 == 0)
            sys::log("[HUI] voice link connect to %u failed errno=%d", port, err);
        close(fd);
        return -1;
    }
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    // The key first (src/core_key.h), bounded by the same monotonic deadline.
    const std::string hello = std::string("@") + char(VOICE_RELAY_VERSION) + key; // Opt in to framed C/P/M/A/L on existing 9042.
    std::size_t sent = 0;
    while (sent < hello.size())
    {
        if (stop && stop->load(std::memory_order_relaxed))
        {
            close(fd);
            return -1;
        }
        const std::int64_t rem = deadline - real_mono_ms();
        if (rem <= 0)
        {
            close(fd);
            return -1;
        }
        const int slice = rem > 50 ? 50 : static_cast<int>(rem);
        pollfd p{fd, POLLOUT, 0};
        const int pr = poll(&p, 1, slice);
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        if (pr == 0)
            continue;
        const ssize_t w = send(fd, hello.data() + sent, hello.size() - sent, MSG_DONTWAIT);
        if (w > 0)
        {
            sent += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        close(fd);
        return -1;
    }
    // Older cores reject v3 before taking ownership. Never fall back to v2:
    // its controls cannot identify the capture user safely.
    char ack[2]{};
    std::size_t have = 0;
    while (have < sizeof ack) {
        if ((stop && stop->load(std::memory_order_relaxed)) || real_mono_ms() >= deadline) {
            close(fd); return -1;
        }
        pollfd p{fd, POLLIN, 0};
        const int ready = poll(&p, 1, 20);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { close(fd); return -1; }
        if (!ready) continue;
        const ssize_t n = recv(fd, ack + have, sizeof ack - have, MSG_DONTWAIT);
        if (n > 0) { have += static_cast<std::size_t>(n); continue; }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (refused) *refused = true;
        close(fd); return -1;
    }
    if (ack[0] != 'O' || ack[1] != 'K') {
        if (refused) *refused = true;
        close(fd); return -1;
    }
    return fd;
}

// The core's audio socket on loopback; -1 when it is not listening (yet).
int connect_core(std::uint16_t port, const std::atomic<bool> *stop, bool *refused)
{
    return connect_core_with_key(port, core_key(), stop, 2000, refused);
}

void sleep_ms(std::uint32_t ms)
{
    sys::sleep_us(ms * 1000);
}

// Invalid/revoked OS handles can fail every close. Bound retries so handoff
// and stop/join finish; after exhaustion log and retire the handle locally.
void close_mic(int &handle)
{
    if (handle < 0) return;
    int rc = 0;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        rc = mic_api().close(handle);
        if (rc >= 0) break;
        if (attempt < 2) sleep_ms(5);
    }
    if (rc < 0) sys::log("[HUI] voice mic close failed after 3 attempts rc=0x%08x; treating as closed",
                         static_cast<unsigned>(rc));
    handle = -1;
}

} // namespace

VoiceAudio::VoiceAudio() = default;

VoiceAudio::~VoiceAudio()
{
    stop();
}

void VoiceAudio::start()
{
    if (started_)
        return;
    mic_user_ = -1;
    mic_identity_generation_ = 0;
    std::signal(SIGPIPE, SIG_IGN); // a core that closes mid-write is an error, not a crash
    stop_.store(false);
    mic_command_.store(256);
    mic_closed_.store(256);
    mic_finished_.store(false);
    if (pthread_create(&mic_thread_, nullptr, &VoiceAudio::mic_main, this) != 0)
    {
        sys::log("[HUI] voice mic thread creation failed");
        return;
    }
    if (pthread_create(&link_thread_, nullptr, &VoiceAudio::link_main, this) != 0)
    {
        sys::log("[HUI] voice link thread creation failed");
        stop_.store(true);
        pthread_join(mic_thread_, nullptr);
        return;
    }
    started_ = true;
}

void VoiceAudio::stop()
{
    if (!started_)
        return;
    stop_.store(true);
    pthread_join(mic_thread_, nullptr);
    pthread_join(link_thread_, nullptr);
    started_ = false;
}

void *VoiceAudio::mic_main(void *self)
{
    static_cast<VoiceAudio *>(self)->mic_run();
    return nullptr;
}

void *VoiceAudio::link_main(void *self)
{
    static_cast<VoiceAudio *>(self)->link_run();
    return nullptr;
}

void VoiceAudio::mic_run()
{
    int handle = -1;
    int opened_user = -1;
    std::uint32_t opened_identity = 0;
    bool reported = false; // the first failure to open is logged, then only retried quietly
    std::int64_t retry_at = 0;
    std::int16_t grain[kGrainFrames];
    while (!stop_.load(std::memory_order_relaxed))
    {
        std::uint64_t command;
        std::int32_t user;
        std::uint32_t identity;
        {
            std::lock_guard<std::mutex> guard(mic_control_lock_);
            command = mic_command_.load(std::memory_order_acquire);
            user = mic_user_;
            identity = mic_identity_generation_;
        }
        if (!(command & 2) || !want_mic_.load(std::memory_order_relaxed) || user < 0)
        {
            if (handle >= 0)
            {
                close_mic(handle);
                sys::log("[HUI] voice mic closed");
            }
            mic_closed_.store(command, std::memory_order_release);
            level_.store(0.0f, std::memory_order_relaxed);
            sleep_ms(5);
            continue;
        }
        if (handle >= 0 && (user != opened_user || identity != opened_identity)) {
            close_mic(handle);
            retry_at = 0;
        }
        if (handle < 0)
        {
            if (sys::monotonic_us() < retry_at)
            {
                sleep_ms(50);
                continue;
            }
            const MicApi &api = mic_api();
            if (api.ok() && user >= 0)
                handle = api.open(user, kPortType, 0, kGrainFrames, kFrequency, kFormatS16Mono);
            opened_user = user;
            opened_identity = identity;
            if (handle < 0)
            {
                if (!reported)
                    sys::log("[HUI] voice mic open failed handle=0x%08x",
                             static_cast<unsigned>(handle));
                reported = true;
                handle = -1;
                retry_at = sys::monotonic_us() + 2000000;
                continue;
            }
            reported = false;
            sys::log("[HUI] voice mic open handle=%d", handle);
        }
        const int rc = mic_api().input(handle, grain);
        if (rc < 0)
        {
            sys::log("[HUI] voice mic read failed rc=0x%08x", static_cast<unsigned>(rc));
            close_mic(handle);
            retry_at = sys::monotonic_us() + 1000000;
            continue;
        }
        // A grant/identity update during blocking input makes this grain stale.
        std::lock_guard<std::mutex> guard(mic_control_lock_);
        if (mic_command_.load(std::memory_order_acquire) != command ||
            mic_user_ != opened_user || mic_identity_generation_ != opened_identity ||
            !want_mic_.load(std::memory_order_relaxed)) continue;
        double sum_sq = 0.0;
        for (const std::int16_t s : grain)
            sum_sq += static_cast<double>(s) * s;
        const float rms = static_cast<float>(std::sqrt(sum_sq / kGrainFrames));
        level_.store(std::fmin(1.0f, rms / kLevelFullScale), std::memory_order_relaxed);
        mic_ring_.push(grain, kGrainFrames);
    }
    close_mic(handle);
    mic_finished_.store(true, std::memory_order_release);
}

float VoiceAudio::mic_level() const
{
    if (stop_.load(std::memory_order_relaxed) || !want_link_.load(std::memory_order_relaxed) ||
        !want_mic_.load(std::memory_order_relaxed))
        return 0.0f;
    const auto at = core_level_at_.load(std::memory_order_acquire);
    const auto now = sys::monotonic_us();
    const float remote = at && now >= at && now - at < 500000
                             ? core_level_.load(std::memory_order_relaxed) : 0.0f;
    const float local = (mic_command_.load(std::memory_order_acquire) & 2)
                            ? level_.load(std::memory_order_relaxed) : 0.0f;
    return std::fmax(remote, local);
}

int VoiceAudio::link_frame(std::uint8_t type, std::uint8_t flags, const std::uint8_t *data,
                          unsigned n, std::size_t &played)
{
    if (type == 'C') {
        if (n != 12) return 0; // Legacy controls lack a safe capture owner.
        if (!(flags & 1)) playback_.discard_buffered();
        std::lock_guard<std::mutex> guard(mic_control_lock_);
        const auto user = static_cast<std::int32_t>(mic_owner_unpack(data + 4));
        const auto identity = mic_owner_unpack(data + 8);
        if (user != mic_user_ || identity != mic_identity_generation_) {
            mic_ring_.clear();
            level_.store(0.0f, std::memory_order_relaxed);
        }
        mic_user_ = user;
        mic_identity_generation_ = identity;
        mic_command_.store((std::uint64_t(mic_owner_unpack(data)) << 32) | (flags & 2),
                           std::memory_order_release);
    } else if (type == 'L') {
        if (n != 2) return 0;
        if (want_link_.load(std::memory_order_relaxed) && want_mic_.load(std::memory_order_relaxed)) {
            core_level_.store((data[0] | unsigned(data[1]) << 8) / 65535.0f,
                              std::memory_order_relaxed);
            core_level_at_.store(sys::monotonic_us(), std::memory_order_release);
        }
    } else if (type == 'P') {
        if (n & 3) return 0;
        if (want_playback_.load(std::memory_order_relaxed)) {
            float stereo[VOICE_RELAY_MAX / 2];
            for (unsigned i = 0; i < n / 2; ++i)
                stereo[i] = static_cast<std::int16_t>(data[2*i] | data[2*i+1] << 8) / 32768.0f;
            played += playback_.write(stereo, n / 4);
        }
    }
    return 1;
}

void VoiceAudio::link_run()
{
    int fd = -1;
    std::int64_t retry_at = 0;
    bool refused = false;
    std::vector<std::uint8_t> out;     // mic bytes waiting for the socket (even length kept)
    voice_relay_parser parser{};
    std::size_t st_played = 0;
    struct FrameContext { VoiceAudio *self; std::size_t *played; } context{this, &st_played};
    const auto frame = +[](void *opaque, std::uint8_t type, std::uint8_t flags,
                           const std::uint8_t *data, unsigned n) -> int {
        auto &ctx = *static_cast<FrameContext *>(opaque);
        return ctx.self->link_frame(type, flags, data, n, *ctx.played);
    };
    std::int16_t mic[1024];
    std::uint8_t buf[4096];
    // A stats line every 5 s while linked: where audio stops, at a glance.
    std::size_t st_recv = 0, st_sent = 0;
    std::int64_t st_at = sys::monotonic_us();
    const auto stats = [&]
    {
        const std::int64_t now = sys::monotonic_us();
        if (now - st_at < 5000000)
            return;
        sys::log("[HUI] voice link 5 s: recv %zu B, to playback %zu frames, mic sent %zu B, want mic=%d play=%d, "
                 "buffered %zu",
                 st_recv, st_played, st_sent, want_mic_.load() ? 1 : 0, want_playback_.load() ? 1 : 0,
                 playback_.available());
        st_recv = st_played = st_sent = 0;
        st_at = now;
    };
    std::uint64_t acknowledged = UINT64_MAX;
    std::uint32_t disconnect_serial = 1;
    const auto drop = [&]
    {
        core_level_at_.store(0, std::memory_order_release);
        // Close-before-socket-close: link loss never leaves capture running.
        // Unique local command: an earlier closed state must not satisfy this
        // barrier while a mic thread is still opening from an older grant.
        const std::uint64_t revoke = mic_owner_local_command(++disconnect_serial);
        {
            std::lock_guard<std::mutex> guard(mic_control_lock_);
            mic_command_.store(revoke, std::memory_order_release);
        }
        while (!mic_finished_.load(std::memory_order_acquire) &&
               mic_closed_.load(std::memory_order_acquire) != revoke)
            sleep_ms(1);
        acknowledged = UINT64_MAX;
        if (fd >= 0)
            close(fd);
        fd = -1;
        out.clear();
        parser = {};
    };
    while (!stop_.load(std::memory_order_relaxed))
    {
        if (!want_link_.load(std::memory_order_relaxed))
        {
            refused = false;
            if (fd >= 0)
            {
                drop();
                sys::log("[HUI] voice link closed");
            }
            sleep_ms(50);
            continue;
        }
        if (fd < 0)
        {
            if (refused || sys::monotonic_us() < retry_at)
            {
                sleep_ms(50);
                continue;
            }
            fd = connect_core(kCorePort, &stop_, &refused);
            if (refused) sys::log("[HUI] voice protocol refused; deferring until call ends");
            if (fd < 0)
            {
                retry_at = sys::monotonic_us() + 500000;
                continue;
            }
            // Mic audio from before the connection is stale.
            while (mic_ring_.pop(mic, 1024) > 0)
            {
            }
            sys::log("[HUI] voice link connected");
        }

        stats();
        pollfd p{fd, static_cast<short>(POLLIN | (out.empty() ? 0 : POLLOUT)), 0};
        poll(&p, 1, 5);
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
        {
            sys::log("[HUI] voice link lost, retrying");
            drop();
            retry_at = sys::monotonic_us() + 500000;
            continue;
        }

        const auto command = mic_command_.load(std::memory_order_acquire);
        if (!(command & 2) && mic_owner_is_core_command(command) && command != acknowledged &&
            mic_closed_.load(std::memory_order_acquire) == command) {
            const auto at = out.size(); out.resize(at + 8);
            voice_relay_header(out.data() + at, 'A', 0, 4);
            mic_owner_pack(out.data() + at + 4, std::uint32_t(command >> 32));
            acknowledged = command;
        }

        // Mic: whatever the ring holds, after what is already waiting.
        for (std::size_t n; (n = mic_ring_.pop(mic, 1024)) > 0;)
        {
            if (!(command & 2)) continue;
            const std::size_t at = out.size();
            out.resize(at + 4 + n * 2);
            voice_relay_header(out.data() + at, 'M', 0, unsigned(n * 2));
            std::memcpy(out.data() + at + 4, mic, n * 2);
        }
        // Never truncate a partially sent frame. Reconnect if buffering overruns.
        if (out.size() > kPendingMax) { drop(); continue; }
        if (!out.empty())
        {
            // MSG_DONTWAIT on every call: O_NONBLOCK from fcntl did not take on the console,
            // and a blocking call here stalls both the mic and the playback.
            const ssize_t sent = send(fd, out.data(), out.size(), MSG_DONTWAIT);
            if (sent > 0)
            {
                st_sent += static_cast<std::size_t>(sent);
                out.erase(out.begin(), out.begin() + sent);
            }
            else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            {
                sys::log("[HUI] voice link send failed errno=%d", errno);
                drop();
                retry_at = sys::monotonic_us() + 500000;
                continue;
            }
        }

        // Playback: stereo S16 at 48 kHz, 4 bytes a frame. A partial frame waits for its rest.
        if (p.revents & POLLIN)
        {
            bool closed = false;
            for (int reads = 0; reads < 16; ++reads) // bounded: a steady stream cannot hold the thread
            {
                const ssize_t got = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
                if (got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
                {
                    closed = true;
                    break;
                }
                if (got < 0)
                    break;
                if (!voice_relay_feed(&parser, buf, std::size_t(got), frame, &context)) {
                    closed = true; break;
                }
                st_recv += static_cast<std::size_t>(got);
            }
            if (closed)
            {
                sys::log("[HUI] voice link closed by the core, retrying");
                drop();
                retry_at = sys::monotonic_us() + 500000;
                continue;
            }
        }
    }
    drop();
}

} // namespace hui::ps5
