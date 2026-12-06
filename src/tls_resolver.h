// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Stalled libc DNS may occupy a slot indefinitely, but cannot grow the pool or
// delay callers using another slot. No worker retains caller memory or callbacks.
typedef struct {
    char host[256], port[16];
    struct sockaddr_storage addrs[10];
    socklen_t lens[10];
    int n, done, abandoned;
} tls_dns_job;

typedef struct {
    pthread_cond_t wake;
    tls_dns_job *job;
    int started;
} tls_dns_slot;

static pthread_mutex_t dns_lock = PTHREAD_MUTEX_INITIALIZER;
static tls_dns_slot dns_slots[4] = {
    {.wake = PTHREAD_COND_INITIALIZER},
    {.wake = PTHREAD_COND_INITIALIZER},
    {.wake = PTHREAD_COND_INITIALIZER},
    {.wake = PTHREAD_COND_INITIALIZER},
};
static pthread_cond_t dns_available = PTHREAD_COND_INITIALIZER;
static int dns_saturation_logged;
static void tls_dns_lookup(tls_dns_job *job);

static int dns_abandoned(tls_dns_job *job)
{
    pthread_mutex_lock(&dns_lock);
    int abandoned = job->abandoned;
    pthread_mutex_unlock(&dns_lock);
    return abandoned;
}

static void *dns_loop(void *ctx)
{
    tls_dns_slot *slot = ctx;
    pthread_mutex_lock(&dns_lock);
    for (;;) {
        while (!slot->job || slot->job->done)
            pthread_cond_wait(&slot->wake, &dns_lock);
        tls_dns_job *job = slot->job;
        pthread_mutex_unlock(&dns_lock);
        tls_dns_lookup(job);
        pthread_mutex_lock(&dns_lock);
        job->done = 1;
        if (job->abandoned) {
            slot->job = NULL;
            free(job);
            pthread_cond_broadcast(&dns_available);
        }
        pthread_cond_broadcast(&slot->wake);
    }
    return NULL;
}

static int dns_start(tls_dns_slot *slot)
{
    pthread_t thread;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    int r = pthread_attr_setstacksize(&attr, 256 * 1024);
    if (!r) r = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!r) r = pthread_create(&thread, &attr, dns_loop, slot);
    pthread_attr_destroy(&attr);
    if (!r) slot->started = 1;
    return r;
}

static int resolve_timed(const char *host, const char *port, struct sockaddr_storage addrs[10],
                         socklen_t lens[10], int64_t deadline_ms, tls_cancel_fn cancel, void *ctx)
{
    if (strlen(host) >= sizeof ((tls_dns_job *)0)->host ||
        strlen(port) >= sizeof ((tls_dns_job *)0)->port)
        return MBEDTLS_ERR_NET_UNKNOWN_HOST;
    int64_t end = tls_now_ms() + CONNECT_MS;
    if (deadline_ms > 0 && deadline_ms < end) end = deadline_ms;
    if (cancel && cancel(ctx)) return MBEDTLS_ERR_NET_CONNECT_FAILED;
    if (tls_now_ms() >= end) return MBEDTLS_ERR_SSL_TIMEOUT;
    pthread_mutex_lock(&dns_lock);
    tls_dns_slot *slot = NULL;
    while (!slot) {
        pthread_mutex_unlock(&dns_lock);
        int stopped = cancel && cancel(ctx);
        int64_t remaining = end - tls_now_ms();
        pthread_mutex_lock(&dns_lock);
        if (stopped || remaining <= 0) {
            pthread_mutex_unlock(&dns_lock);
            return stopped ? MBEDTLS_ERR_NET_CONNECT_FAILED : MBEDTLS_ERR_SSL_TIMEOUT;
        }
        for (int pass = 0; pass < 2 && !slot; pass++)
            for (int i = 0; i < 4; i++)
                if (!dns_slots[i].job && dns_slots[i].started == (pass == 0)) {
                    slot = &dns_slots[i];
                    break;
                }
        if (slot) break;
        if (!dns_saturation_logged) {
            dns_saturation_logged = 1;
            pthread_mutex_unlock(&dns_lock); // never log while holding the global DNS lock
            LOG("tls: all 4 DNS resolver slots busy");
            pthread_mutex_lock(&dns_lock);
            continue; // a slot may have freed meanwhile: look again
        }
        if (remaining > 100) remaining = 100;
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += remaining / 1000;
        until.tv_nsec += (long)(remaining % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&dns_available, &dns_lock, &until);
    }
    tls_dns_job *job = calloc(1, sizeof *job);
    if (!job || (!slot->started && dns_start(slot) != 0)) {
        free(job);
        pthread_mutex_unlock(&dns_lock);
        return MBEDTLS_ERR_NET_UNKNOWN_HOST;
    }
    strcpy(job->host, host);
    strcpy(job->port, port);
    slot->job = job;
    pthread_cond_broadcast(&slot->wake);
    for (;;) {
        pthread_mutex_unlock(&dns_lock);
        int stopped = cancel && cancel(ctx);
        int64_t remaining = end - tls_now_ms();
        pthread_mutex_lock(&dns_lock);
        if (stopped || remaining <= 0) {
            if (job->done) {
                slot->job = NULL;
                free(job);
                pthread_cond_broadcast(&dns_available);
            } else {
                job->abandoned = 1;
            }
            pthread_mutex_unlock(&dns_lock);
            return stopped ? MBEDTLS_ERR_NET_CONNECT_FAILED : MBEDTLS_ERR_SSL_TIMEOUT;
        }
        if (job->done) {
            int n = job->n;
            memcpy(addrs, job->addrs, sizeof job->addrs);
            memcpy(lens, job->lens, sizeof job->lens);
            slot->job = NULL;
            free(job);
            pthread_cond_broadcast(&dns_available);
            pthread_mutex_unlock(&dns_lock);
            return n ? n : MBEDTLS_ERR_NET_UNKNOWN_HOST;
        }
        if (cancel && remaining > 100) remaining = 100;
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += remaining / 1000;
        until.tv_nsec += (long)(remaining % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&slot->wake, &dns_lock, &until);
    }
}
