// SPDX-License-Identifier: AGPL-3.0-or-later
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef int (*tls_cancel_fn)(void *);
#define CONNECT_MS 1000
#define MBEDTLS_ERR_NET_UNKNOWN_HOST -1
#define MBEDTLS_ERR_NET_CONNECT_FAILED -2
#define MBEDTLS_ERR_SSL_TIMEOUT -3
static int64_t tls_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static atomic_int live_jobs, allocations, frees, saturation_logs;
static void *resolver_calloc(size_t n, size_t size)
{
    void *p = calloc(n, size);
    if (p) {
        atomic_fetch_add(&live_jobs, 1);
        atomic_fetch_add(&allocations, 1);
    }
    return p;
}
static void resolver_free(void *p)
{
    if (p) {
        atomic_fetch_sub(&live_jobs, 1);
        atomic_fetch_add(&frees, 1);
    }
    free(p);
}
static void resolver_log(const char *message)
{
    assert(strstr(message, "all 4 DNS resolver slots busy"));
    atomic_fetch_add(&saturation_logs, 1);
}
#define LOG(message) resolver_log(message)
#define calloc resolver_calloc
#define free resolver_free
#include "../src/tls_resolver.h"
#undef calloc
#undef free
#undef LOG

static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_wake = PTHREAD_COND_INITIALIZER;
static int entered[4], release_lookup[4], worker_count;
static pthread_t workers[4];
static void tls_dns_lookup(tls_dns_job *job)
{
    pthread_mutex_lock(&test_lock);
    int known = 0;
    for (int i = 0; i < worker_count; i++)
        known |= pthread_equal(workers[i], pthread_self());
    if (!known) {
        assert(worker_count < 4);
        workers[worker_count++] = pthread_self();
    }
    if (!strncmp(job->host, "stall-", 6)) {
        int id = job->host[6] - '0';
        assert(id >= 0 && id < 4 && job->host[7] == 0);
        entered[id] = 1;
        pthread_cond_broadcast(&test_wake);
        while (!release_lookup[id]) pthread_cond_wait(&test_wake, &test_lock);
        // Caller may already have overwritten its host buffer and returned.
        assert(job->host[6] == '0' + id && job->host[7] == 0);
    } else {
        assert(!strcmp(job->host, "quick.example"));
    }
    assert(!strcmp(job->port, "443"));
    pthread_mutex_unlock(&test_lock);
    if (!dns_abandoned(job)) {
        job->n = 1;
        job->addrs[0].ss_family = AF_INET;
        job->lens[0] = sizeof(struct sockaddr);
    }
}
static int cancelled(void *ctx)
{
    return tls_now_ms() >= *(int64_t *)ctx;
}
static void wait_entered(int id)
{
    pthread_mutex_lock(&test_lock);
    while (!entered[id]) pthread_cond_wait(&test_wake, &test_lock);
    pthread_mutex_unlock(&test_lock);
}
static void release_stalled(void)
{
    pthread_mutex_lock(&test_lock);
    for (int i = 0; i < 4; i++) release_lookup[i] = 1;
    pthread_cond_broadcast(&test_wake);
    pthread_mutex_unlock(&test_lock);
    pthread_mutex_lock(&dns_lock);
    for (int i = 0; i < 4; i++)
        while (dns_slots[i].job) pthread_cond_wait(&dns_slots[i].wake, &dns_lock);
    pthread_mutex_unlock(&dns_lock);
}
static void *release_later(void *unused)
{
    (void)unused;
    usleep(150000);
    pthread_mutex_lock(&test_lock);
    for (int i = 0; i < 4; i++) release_lookup[i] = 1;
    pthread_cond_broadcast(&test_wake);
    pthread_mutex_unlock(&test_lock);
    return NULL;
}
int main(void)
{
    alarm(10);
    struct sockaddr_storage addrs[10];
    socklen_t lens[10];
    char host[] = "stall-0";
    int64_t start = tls_now_ms();
    assert(resolve_timed(host, "443", addrs, lens, start + 40, NULL, NULL) == MBEDTLS_ERR_SSL_TIMEOUT);
    assert(tls_now_ms() - start < 500);
    memset(host, 'x', sizeof host - 1);
    wait_entered(0);
    assert(atomic_load(&live_jobs) == 1 && atomic_load(&frees) == 0);

    // A stalled lookup must not delay another connection's DNS.
    start = tls_now_ms();
    assert(resolve_timed("quick.example", "443", addrs, lens, start + 1000, NULL, NULL) == 1);
    assert(tls_now_ms() - start < 500);
    assert(addrs[0].ss_family == AF_INET && lens[0] == sizeof(struct sockaddr));
    assert(atomic_load(&live_jobs) == 1 && atomic_load(&frees) == 1);
    pthread_mutex_lock(&test_lock);
    assert(worker_count == 2);
    pthread_mutex_unlock(&test_lock);

    for (int i = 1; i < 4; i++) {
        char stalled[] = "stall-0";
        stalled[6] = (char)('0' + i);
        assert(resolve_timed(stalled, "443", addrs, lens, tls_now_ms() + 40, NULL, NULL) == MBEDTLS_ERR_SSL_TIMEOUT);
        wait_entered(i);
    }
    assert(atomic_load(&live_jobs) == 4);
    int allocated = atomic_load(&allocations);
    start = tls_now_ms();
    assert(resolve_timed("quick.example", "443", addrs, lens, start + 60, NULL, NULL) == MBEDTLS_ERR_SSL_TIMEOUT);
    assert(tls_now_ms() - start >= 50 && tls_now_ms() - start < 500);
    int64_t saturated_stop = tls_now_ms() + 20;
    assert(resolve_timed("quick.example", "443", addrs, lens, tls_now_ms() + 1000, cancelled, &saturated_stop) == MBEDTLS_ERR_NET_CONNECT_FAILED);
    assert(atomic_load(&allocations) == allocated && atomic_load(&saturation_logs) == 1);
    pthread_t releaser;
    assert(!pthread_create(&releaser, NULL, release_later, NULL));
    start = tls_now_ms();
    assert(resolve_timed("quick.example", "443", addrs, lens, start + 1000, NULL, NULL) == 1);
    assert(tls_now_ms() - start >= 100 && tls_now_ms() - start < 900);
    assert(!pthread_join(releaser, NULL));
    allocated++;
    release_stalled();
    assert(atomic_load(&live_jobs) == 0 && atomic_load(&frees) == allocated);

    // Detached workers are reused after all abandoned jobs have been freed.
    assert(resolve_timed("quick.example", "443", addrs, lens, tls_now_ms() + 1000, NULL, NULL) == 1);
    pthread_mutex_lock(&test_lock);
    assert(worker_count == 4);
    entered[0] = release_lookup[0] = 0;
    pthread_mutex_unlock(&test_lock);
    int64_t stop = tls_now_ms() + 20;
    start = tls_now_ms();
    assert(resolve_timed("stall-0", "443", addrs, lens, start + 1000, cancelled, &stop) == MBEDTLS_ERR_NET_CONNECT_FAILED);
    assert(tls_now_ms() - start < 250); // cancellation wakes within a 100 ms slice
    wait_entered(0);
    assert(atomic_load(&live_jobs) == 1);
    release_stalled();
    assert(atomic_load(&live_jobs) == 0 && atomic_load(&frees) == atomic_load(&allocations));
    alarm(0);
    return 0;
}
