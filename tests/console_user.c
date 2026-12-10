// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/console_user.h"
#include "../src/console_user_test.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#define A 0x100
#define B 0x200
#define DUMMY 0x300

static void setup(void)
{
    console_user_test_reset();
    console_user_test_name(A, "Alice", 1);
    console_user_test_name(B, "Bob", 1);
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1);
}

static uint32_t expect(int32_t raw, int32_t wanted)
{
    console_user_test_foreground(raw);
    assert(console_foreground_raw() == raw);
    assert(console_effective_user() == wanted);
    return console_identity_generation();
}

static void transitions(void)
{
    setup();
    uint32_t gen = expect(A, A);
    assert(gen != 0);
    assert(expect(DUMMY, A) == gen);
    assert(expect(A, A) == gen); // A -> dummy -> A keeps one identity.
    assert(expect(DUMMY, A) == gen);
    assert(expect(B, B) == gen + 1); // A -> dummy -> B switches once.
    assert(expect(DUMMY, B) == gen + 1);
}

static void dummy_first(void)
{
    setup();
    assert(console_dummy_user() == DUMMY); // Inventory lookup, before any foreground sample.
    assert(expect(DUMMY, -1) == 0);
    assert(expect(DUMMY, -1) == 0); // Dummy never seeds last-real.
    assert(expect(-1, -1) == 0);
    assert(expect(DUMMY, -1) == 0); // Unknown ticks cannot create an owner.
    assert(expect(A, A) == 1);
    assert(expect(DUMMY, A) == 1);
}

static void unknown(void)
{
    setup();
    uint32_t gen = expect(A, A);
    assert(expect(-1, -1) == gen + 1);
    assert(expect(-1, -1) == gen + 1);
    assert(expect(DUMMY, A) == gen + 2); // Unknown ticks preserve last-real cache.
    assert(expect(A, A) == gen + 2);
}

static void name_failure(void)
{
    setup();
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 0);
    assert(!console_is_dummy(DUMMY));
    assert(console_dummy_user() == -1);
    expect(DUMMY, DUMMY); // Failed lookup never classifies this uid as dummy.
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1);
    expect(DUMMY, -1); // Unverified name did not seed last-real.

    setup();
    uint32_t gen = expect(A, A);
    assert(expect(DUMMY, A) == gen);
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 0);
    console_user_test_advance(5);
    assert(!console_is_dummy(DUMMY)); // Failed periodic recheck invalidates cache.
    assert(expect(DUMMY, DUMMY) == gen + 1);
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1);
    assert(expect(DUMMY, A) == gen + 2);
}

static void revalidation(void)
{
    setup();
    uint32_t gen = expect(A, A);
    assert(expect(DUMMY, A) == gen);
    console_user_test_name(DUMMY, "Carol", 1);
    console_user_test_advance(5);
    assert(!console_is_dummy(DUMMY)); // Reused/renamed uid no longer suppresses switches.
    assert(expect(DUMMY, DUMMY) == gen + 1);
    console_user_test_name(B, CONSOLE_DUMMY_NAME, 1);
    assert(console_dummy_user() == B);
    assert(expect(B, DUMMY) == gen + 1);

    // A cache miss revalidates the old uid without waiting for the periodic timer.
    setup();
    assert(console_is_dummy(DUMMY));
    console_user_test_name(DUMMY, "Carol", 1);
    console_user_test_name(B, CONSOLE_DUMMY_NAME, 1);
    assert(console_is_dummy(B));
    assert(!console_is_dummy(DUMMY));
    assert(console_dummy_user() == B);

    setup();
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME "-extra", 1);
    assert(!console_is_dummy(DUMMY)); // Exact names only.
    console_user_test_name(DUMMY, "Dcord-live-dummy", 1);
    assert(!console_is_dummy(DUMMY));
}

static void *sample(void *unused)
{
    (void)unused;
    for (int i = 0; i < 1000; ++i) {
        assert(console_effective_user() == A);
        assert(console_identity_generation() == 1);
        assert(console_is_dummy(DUMMY));
    }
    return NULL;
}

static void concurrent_samples(void)
{
    setup();
    expect(A, A);
    console_user_test_foreground(DUMMY);
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) assert(pthread_create(&threads[i], NULL, sample, NULL) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(threads[i], NULL) == 0);
}

int main(void)
{
    transitions();
    dummy_first();
    unknown();
    name_failure();
    revalidation();
    concurrent_samples();
    puts("console identity: ok");
    return 0;
}
