// Logging: kernel/stderr, the web view, and a bounded file sink initialized at startup.
#pragma once

#define LOG_FILE_LIMIT (1024 * 1024)
// Initialize once before other threads start. Parent directory must already exist.
// App copies run on a separate thread; NULL disables copying on the host.
// Core file writes use a bounded background queue; busy/full queues drop file copies,
// preserving the existing kernel/web output without waiting for disk I/O.
int log_init(const char *directory, const char *app_source);
void log_flush(int timeout_ms); // bounded wait for queued core.log lines before exit
void log_app_activity(void);
int log_copy_tail(const char *source, const char *destination);
// Startup maintenance audit: synchronous INFO file entry, outside the lossy LOG queue.
// Use only for infrequent maintenance, never on an audio/request hot path.
void log_info_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(fmt, ...) log_printf(fmt, ##__VA_ARGS__)
