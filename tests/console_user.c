// SPDX-License-Identifier: AGPL-3.0-or-later
#define _POSIX_C_SOURCE 200809L
#include "../src/console_user.h"
#include "../src/console_user_test.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdatomic.h>
#include <sched.h>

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
    console_user_poll();
    assert(console_foreground_raw() == raw);
    int32_t uid;
    uint32_t gen;
    console_effective_snapshot(&uid, &gen);
    assert(uid == wanted);
    assert(console_effective_user() == uid);
    assert(console_identity_generation() == gen);
    return gen;
}

static void transitions(void)
{
    setup();
    uint32_t gen = expect(A, A);
    assert(gen == 1);
    assert(expect(DUMMY, A) == gen);
    assert(expect(A, A) == gen);
    assert(expect(DUMMY, A) == gen);
    assert(expect(B, B) == gen + 1);
    assert(expect(DUMMY, B) == gen + 1);
    assert(expect(-1, -1) == gen + 2);
    assert(expect(DUMMY, B) == gen + 3);
}

static void dummy_first(void)
{
    setup();
    assert(expect(DUMMY, -1) == 0);
    assert(console_dummy_user() == DUMMY);
    assert(expect(DUMMY, -1) == 0);
    assert(expect(-1, -1) == 0);
    assert(expect(DUMMY, -1) == 0);
    assert(expect(A, A) == 1);
    assert(expect(DUMMY, A) == 1);
}

static void saved_dummy_first(void)
{
    char dir[] = "/tmp/dcord-console-user-XXXXXX";
    assert(mkdtemp(dir));
    char path[128];
    snprintf(path, sizeof path, "%s/last-real-user", dir);
    setup();
    console_user_test_path(path);
    expect(A, A);
    struct stat before, after;
    assert(stat(path, &before) == 0);
    expect(A, A);
    expect(DUMMY, A);
    assert(stat(path, &after) == 0 && before.st_ino == after.st_ino);

    setup(); // Simulated core restart retains the file, resets memory.
    console_user_test_path(path);
    assert(expect(DUMMY, A) == 1);
    assert(console_is_dummy(DUMMY));
    assert(stat(path, &after) == 0 && before.st_ino == after.st_ino);

    console_user_test_reset();
    console_user_test_path(path);
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1); // A no longer registered.
    assert(expect(DUMMY, -1) == 0);

    setup();
    console_user_test_path(path);
    console_user_test_name(A, "Alice", 0);
    assert(expect(DUMMY, -1) == 0); // Cannot confirm saved user is not dummy.

    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "%d\n", DUMMY) > 0 && fclose(f) == 0);
    setup();
    console_user_test_path(path);
    assert(expect(DUMMY, -1) == 0); // Saved dummy is never an account.

    setup();
    console_user_test_path(path);
    expect(B, B); // A real foreground user supersedes the saved value.
    setup();
    console_user_test_path(path);
    assert(expect(DUMMY, B) == 1);

    setup(); // An unknown first foreground must not skip the restore.
    console_user_test_path(path);
    expect(-1, -1);
    expect(DUMMY, B);

    setup(); // A failed save is retried: A replaces B once A's name lookup works.
    console_user_test_path(path);
    console_user_test_name(A, "Alice", 0);
    expect(A, A);
    console_user_test_name(A, "Alice", 1);
    expect(A, A);
    setup();
    console_user_test_path(path);
    expect(DUMMY, A);

    assert(unlink(path) == 0);
    assert(rmdir(dir) == 0); // No temporary file left after atomic writes.
    console_user_test_reset();
}

static void name_failure(void)
{
    setup();
    console_user_test_name(B, "Bob", 0);
    uint32_t gen = expect(A, A);
    assert(expect(B, B) == gen + 1);
    assert(expect(DUMMY, B) == gen + 1); // Never returns stale A.
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 0);
    console_user_test_advance(5);
    assert(expect(DUMMY, B) == gen + 1); // Transient errors retain verified dummy.
    assert(console_is_dummy(DUMMY));

    setup();
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 0);
    expect(DUMMY, DUMMY); // Unknown names cannot suppress a real foreground id.
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1);
    console_user_test_advance(5);
    expect(DUMMY, -1); // Newly verified dummy cannot be its own fallback.
}

static void revalidation(void)
{
    setup();
    uint32_t gen = expect(A, A);
    assert(expect(DUMMY, A) == gen);
    console_user_test_name(DUMMY, "Carol", 1);
    console_user_test_advance(5);
    assert(expect(DUMMY, DUMMY) == gen + 1);
    assert(!console_is_dummy(DUMMY));
    assert(console_dummy_user() == -1);
    expect(A, A);
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME, 1);
    assert(!console_is_dummy(DUMMY)); // Readers do not refresh names.
    console_user_test_advance(5);
    expect(A, A);
    assert(console_is_dummy(DUMMY) && console_dummy_user() == DUMMY);

    setup();
    console_user_test_name(DUMMY, CONSOLE_DUMMY_NAME "-extra", 1);
    expect(DUMMY, DUMMY);
    assert(!console_is_dummy(DUMMY));
    setup();
    console_user_test_name(DUMMY, "Dcord-live-dummy", 1);
    expect(DUMMY, DUMMY);
    assert(!console_is_dummy(DUMMY));

    console_user_test_reset();
    console_user_test_name(0, CONSOLE_DUMMY_NAME, 1);
    console_user_test_name(-1, CONSOLE_DUMMY_NAME, 1);
    expect(-1, -1);
    assert(console_dummy_user() == -1); // Empty registered slots are never looked up.
    unsigned raw, names;
    console_user_test_calls(&raw, &names);
    assert(raw == 1 && names == 0);
}

static void *sample(void *unused)
{
    (void)unused;
    for (int i = 0; i < 1000; ++i) {
        int32_t uid;
        uint32_t gen;
        console_effective_snapshot(&uid, &gen);
        assert(uid == A && gen == 1);
        assert(console_effective_user() == A);
        assert(console_identity_generation() == 1);
        assert(console_foreground_raw() == A);
        assert(console_is_dummy(DUMMY));
        assert(console_dummy_user() == DUMMY);
    }
    return NULL;
}

static void cached_samples(void)
{
    setup();
    expect(A, A);
    unsigned raw_before, names_before, raw_after, names_after;
    console_user_test_calls(&raw_before, &names_before);
    console_user_test_foreground(DUMMY); // Readers do not call into UserService.
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) assert(pthread_create(&threads[i], NULL, sample, NULL) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(threads[i], NULL) == 0);
    console_user_test_calls(&raw_after, &names_after);
    assert(raw_after == raw_before && names_after == names_before);
    for (int i = 0; i < 10; ++i) console_user_poll();
    console_user_test_calls(&raw_after, &names_after);
    assert(raw_after == raw_before + 10 && names_after == names_before);
}

static atomic_int transition_ready, transition_start, transition_done;

static void transition_barrier(void)
{
    atomic_fetch_add(&transition_ready, 1);
    while (!atomic_load(&transition_start)) sched_yield();
}

static void *poll_transitions(void *unused)
{
    (void)unused;
    transition_barrier();
    for (int i = 0; i < 2000; ++i) {
        console_user_test_foreground(i % 2 ? A : B);
        console_user_poll();
        if (i % 16 == 0) sched_yield();
    }
    atomic_store(&transition_done, 1);
    return NULL;
}

static void *read_transitions(void *unused)
{
    (void)unused;
    transition_barrier();
    unsigned reads = 0;
    do {
        int32_t uid;
        uint32_t gen;
        console_effective_snapshot(&uid, &gen);
        // Initial A is generation 1; each B/A switch increments exactly once.
        assert(gen >= 1 && gen <= 2001);
        assert(uid == (gen % 2 ? A : B));
        ++reads;
    } while (!atomic_load(&transition_done) || reads < 1000);
    return NULL;
}

static void concurrent_transitions(void)
{
    setup();
    expect(A, A);
    atomic_store(&transition_ready, 0);
    atomic_store(&transition_start, 0);
    atomic_store(&transition_done, 0);
    pthread_t writer, readers[4];
    assert(pthread_create(&writer, NULL, poll_transitions, NULL) == 0);
    for (int i = 0; i < 4; ++i)
        assert(pthread_create(&readers[i], NULL, read_transitions, NULL) == 0);
    while (atomic_load(&transition_ready) != 5) sched_yield();
    atomic_store(&transition_start, 1);
    assert(pthread_join(writer, NULL) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(readers[i], NULL) == 0);
    assert(console_identity_generation() == 2001);
}

int main(void)
{
    transitions();
    dummy_first();
    saved_dummy_first();
    name_failure();
    revalidation();
    cached_samples();
    concurrent_transitions();
    puts("console identity: ok");
    return 0;
}
