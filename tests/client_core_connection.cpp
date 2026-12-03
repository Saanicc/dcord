#include "discord/core_connection.hpp"

#include <cassert>
#include <iostream>
#include <vector>

static void early_recovery()
{
    using Reply = discord::CoreConnection::Reply;
    const auto check = [](const std::vector<Reply> &replies, int launches, std::int64_t elapsed) {
        std::int64_t now = 0;
        std::size_t probes = 0;
        int sent = 0;
        discord::ensure_core_started(
            [&] {
                assert(probes < replies.size());
                return replies[probes++];
            },
            [&] { ++sent; }, [&] { return now; },
            [&](std::int64_t ms) { assert(ms > 0 && ms <= 200); now += ms; });
        assert(sent == launches && now == elapsed && probes == replies.size());
    };
    check({Reply::refused}, 1, 0);
    check({Reply::quitting, Reply::quitting, Reply::refused}, 1, 400);
    check({Reply::quitting, Reply::failed, Reply::responding, Reply::refused}, 1, 600);
    check({Reply::quitting, Reply::state}, 0, 200); // deploy won the race
    check({Reply::failed, Reply::refused}, 1, 200);
    check({Reply::state}, 0, 0);
    check({Reply::responding}, 0, 0);
    check(std::vector<Reply>(76, Reply::quitting), 0, 15000);
    check(std::vector<Reply>(76, Reply::failed), 0, 15000);
    auto busy = std::vector<Reply>(76, Reply::responding);
    busy[0] = Reply::quitting;
    check(busy, 0, 15000);

    // R10-4: remaining startup budget is forwarded to budget-aware launchers.
    {
        std::int64_t now = 0;
        std::size_t probes = 0;
        std::int64_t passed_budget = -1;
        const std::vector<Reply> replies = {Reply::quitting, Reply::quitting, Reply::refused};
        discord::ensure_core_started(
            [&] { assert(probes < replies.size()); return replies[probes++]; },
            [&](std::int64_t remaining) { passed_budget = remaining; },
            [&] { return now; },
            [&](std::int64_t ms) { now += ms; });
        assert(passed_budget == 14600);
    }
    {
        // If probe itself consumed the whole 15 s startup budget, do not launch.
        std::int64_t now = 0;
        int launched = 0;
        discord::ensure_core_started(
            [&] { now += 15000; return Reply::refused; },
            [&](std::int64_t) { ++launched; },
            [&] { return now; },
            [&](std::int64_t ms) { now += ms; });
        assert(launched == 0);
    }
}

int main()
{
    using Connection = discord::CoreConnection;
    using Reply = Connection::Reply;

    early_recovery();

    // Quick Quit/reopen: never attach to the quitting core. A reset is not
    // proof that its listener has closed.
    Connection startup;
    auto decision = startup.observe(Reply::quitting, 0);
    assert(!decision.accept_state && !decision.launch && !decision.reconnecting);
    assert(!startup.has_state());
    for (int now = 200; now < 1000; now += 200)
    {
        decision = startup.observe(Reply::quitting, now);
        assert(!decision.accept_state && !decision.launch && !decision.reconnecting);
        assert(startup.fast(now));
    }
    decision = startup.observe(Reply::failed, 1200);
    assert(!decision.launch && !decision.reconnecting && startup.quitting());
    decision = startup.observe(Reply::refused, 1400);
    assert(decision.launch && !decision.reconnecting); // no three-poll delay
    decision = startup.observe(Reply::state, 1600);
    assert(decision.accept_state && !decision.launch && !startup.fast(1600));
    assert(startup.has_state());

    // A new core can replace the quitting one between polls. No refusal is
    // needed to accept its normal state, and no bundled core should be sent.
    Connection replaced;
    replaced.observe(Reply::quitting, 0);
    decision = replaced.observe(Reply::state, 200);
    assert(decision.accept_state && !decision.launch && !decision.reconnecting);
    assert(!replaced.quitting() && replaced.has_state() && replaced.failures() == 0);
    assert(!replaced.fast(200));
    replaced.observe(Reply::quitting, 400);
    replaced.observe(Reply::failed, 600);
    decision = replaced.observe(Reply::state, 800);
    assert(decision.accept_state && !decision.launch && !replaced.quitting());
    assert(replaced.has_state() && replaced.failures() == 0);

    // A reset during the first exchange also stays in startup. Send only after
    // refusal, never on reset/timeout, HTTP errors or malformed state replies.
    Connection first;
    for (int now = 0; now < 1000; now += 200)
    {
        decision = first.observe(Reply::failed, now);
        assert(!decision.launch && !decision.reconnecting);
        decision = first.observe(Reply::responding, now);
        assert(!decision.accept_state && !decision.launch && !decision.reconnecting);
    }
    assert(first.observe(Reply::refused, 1000).launch);
    Connection absent;
    assert(absent.observe(Reply::refused, 0).launch);

    // A core that served this app keeps the existing three-failure grace period
    // and reports a real reconnect, including after an explicit quitting reply.
    Connection working;
    assert(working.observe(Reply::state, 0).accept_state);
    for (int now = 1000; now <= 3000; now += 1000)
    {
        decision = working.observe(Reply::refused, now);
        assert(decision.reconnecting && decision.launch == (now == 3000));
        assert(!working.fast(now));
    }
    assert(working.observe(Reply::state, 4000).accept_state);
    assert(working.failures() == 0);
    decision = working.observe(Reply::quitting, 5000);
    assert(decision.reconnecting && !decision.launch);
    assert(!working.has_state());
    for (int now = 6000; now <= 9000; now += 1000)
        assert(!working.observe(Reply::failed, now).launch);
    assert(working.observe(Reply::refused, 10000).launch);

    // The fast wait is bounded, including repeated shutdown markers. After the
    // cap, use the existing cadence/backoff but still require explicit refusal.
    Connection stuck;
    stuck.observe(Reply::quitting, 0);
    for (int now = 200; now <= 16000; now += 200)
        assert(!stuck.observe(Reply::quitting, now).launch);
    assert(stuck.fast(14999) && !stuck.fast(15000));
    assert(!stuck.observe(Reply::refused, 17000).launch);
    assert(!stuck.observe(Reply::refused, 18000).launch);
    assert(stuck.observe(Reply::refused, 19000).launch);

    // Version replacement and sign-out deliberately return to startup.
    working.restart();
    decision = working.observe(Reply::refused, 20000);
    assert(decision.launch && !decision.reconnecting && working.fast(20000));

    std::cout << "client core connection: quit handoff, replacement, early recovery, refusal guard, startup, reconnect and cap passed\n";
}
