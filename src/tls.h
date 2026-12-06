// Blocking TLS client over mbedTLS, with monotonic deadlines and optional wake/cancel.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>

typedef int (*tls_cancel_fn)(void *ctx);

typedef struct {
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    int64_t deadline_ms;      // 0 = none; >0 = overall monotonic ms deadline
    int64_t read_deadline_ms; // internal per-read wait deadline for tls_read_wake
    int wake_fd;              // -1 = none; readable interrupts tls_read_wake
    int woke;                 // set when wake_fd or read timeout interrupted tls_read_wake
    int timed_out;            // set when overall deadline_ms expired
    tls_cancel_fn cancel;
    void *cancel_ctx;
} tls_conn;

// DNS only: positive address count, or a negative TLS error; deadline/cancel stay bounded.
int tls_resolve(const char *host, const char *port, int64_t deadline_ms, tls_cancel_fn cancel, void *ctx);
int tls_global_init(void); // once per process; 0 on success
// Process CSPRNG (seeded by tls_global_init), mbedTLS f_rng signature.
int tls_random(void *unused, unsigned char *out, size_t len);
int64_t tls_now_ms(void);
void tls_set_deadline(tls_conn *c, int64_t deadline_ms);
int tls_connect(tls_conn *c, const char *host, const char *port);
int tls_connect_deadline(tls_conn *c, const char *host, const char *port, int64_t deadline_ms);
int tls_connect_cancel(tls_conn *c, const char *host, const char *port, int64_t deadline_ms,
                       tls_cancel_fn cancel, void *ctx);
// Wait until data is readable or timeout_ms passes: 1 readable, 0 timeout, <0 error.
int tls_wait(tls_conn *c, int timeout_ms);
int tls_read(tls_conn *c, void *buf, size_t len); // >0 bytes, 0 closed, <0 error
// Like tls_read, but returns MBEDTLS_ERR_SSL_WANT_READ on wake_fd or timeout_ms.
int tls_read_wake(tls_conn *c, void *buf, size_t len, int timeout_ms, int wake_fd);
int tls_write_all(tls_conn *c, const void *buf, size_t len); // 0 ok, <0 error
void tls_close(tls_conn *c);
