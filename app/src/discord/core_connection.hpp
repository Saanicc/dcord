// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <type_traits>

namespace discord
{
// Transport-independent startup decisions. Only ECONNREFUSED proves that the old
// listener is gone; a reset, timeout or HTTP error must never launch another core.
class CoreConnection
{
  public:
    enum class Reply { state, quitting, refused, failed, responding };
    struct Decision
    {
        bool accept_state;
        bool launch;
        bool reconnecting;
    };

    Decision observe(Reply reply, std::int64_t now)
    {
        if (started_ < 0)
            started_ = now;
        if (reply == Reply::quitting)
            quitting_ = true;
        if (reply == Reply::state)
        {
            // Quitting is monotonic within one core. A normal state means a new
            // core took over between polls, without an observed refusal.
            quitting_ = false;
            established_ = true;
            failures_ = 0;
            return {true, false, false};
        }
        if (reply == Reply::refused || reply == Reply::failed)
            ++failures_;
        // Even after the fast-wait cap, never send while a listener still answers.
        const bool launch = reply == Reply::refused &&
                            ((!established_ && fast(now)) || failures_ >= 3);
        if (reply == Reply::refused)
            quitting_ = false;
        return {false, launch, established_};
    }

    bool fast(std::int64_t now) const
    {
        return !established_ && (started_ < 0 || now - started_ < 15000);
    }
    bool quitting() const { return quitting_; }
    bool has_state() const { return established_ && !quitting_; }
    int failures() const { return failures_; }
    void restart() { *this = CoreConnection{}; }

  private:
    std::int64_t started_ = -1;
    int failures_ = 0;
    bool established_ = false;
    bool quitting_ = false;
};

// The pre-display recovery path has no Client thread to retry for it. Keep its
// wait and launch rules injectable so host tests need neither sockets nor ELF files.
template <class Probe, class Launch, class Clock, class Wait>
void ensure_core_started(Probe probe, Launch launch, Clock now, Wait wait)
{
    using Reply = CoreConnection::Reply;
    const auto deadline = now() + 15000;
    bool saw_quitting = false;
    for (;;)
    {
        const Reply reply = probe();
        if (reply == Reply::refused)
        {
            const auto remaining = deadline - now();
            if constexpr (std::is_invocable_v<Launch, std::int64_t>)
            {
                if (remaining > 0)
                    launch(remaining);
            }
            else
            {
                launch();
            }
            return;
        }
        if (reply == Reply::state)
            return; // another launcher already supplied the new core
        saw_quitting |= reply == Reply::quitting;
        if (reply == Reply::responding && !saw_quitting)
            return; // an existing listener owns the port
        const auto remaining = deadline - now();
        if (remaining <= 0)
            return;
        wait(remaining < 200 ? remaining : 200);
    }
}
} // namespace discord
