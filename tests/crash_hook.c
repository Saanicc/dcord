// SPDX-License-Identifier: AGPL-3.0-or-later
#define main crash_core_main
#define usb_headset_rescue crash_usb_rescue
#define bc_rescue_controller crash_controller_rescue
#define stream_golive lifecycle_stream_golive
#define bc_stop_user_changed lifecycle_bc_stop_user_changed
#define gateway_switch lifecycle_gateway_switch
#define gateway_switching lifecycle_gateway_switching
#define chat_token lifecycle_chat_token
#define http_request lifecycle_http_request
// end_calls' teardown, recorded in order (R14-7, R14-12).
#define voice_leave_deferred teardown_voice_leave
#define cv_stop teardown_cv_stop
#define cv_shutdown teardown_cv_shutdown
#define vau_usb_release teardown_vau_usb_release
#define stream_stop teardown_stream_stop
#define bc_stop teardown_bc_stop
#define cv_holds_controller teardown_cv_holds_controller
#define bc_holds_controller teardown_bc_holds_controller
#define bc_state teardown_bc_state
#define voice_wait_stopped teardown_voice_wait
#define stream_wait_stopped teardown_stream_wait
#define log_flush teardown_log_flush
#define voice_mute_shutdown teardown_voice_mute_shutdown
#define usb_headset_shutdown teardown_usb_shutdown
#define hs_shutdown teardown_hs_shutdown
#define ga_tv_unmute teardown_ga_tv_unmute
#define overlay_shutdown teardown_overlay_shutdown
#define remove test_remove
#define tls_global_init startup_tls_init
#define tls_random startup_tls_random
#define core_key_make startup_core_key_make
#define voice_init startup_voice_init
#define cv_init startup_cv_init
#define rp_init startup_rp_init
#define hs_init startup_hs_init
#define usb_headset_init startup_usb_init
#define ga_tv_start startup_ga_start
#define overlay_init startup_overlay_init
#define stream_init startup_stream_init
#include "../src/main.c"
#undef main
#undef usb_headset_rescue
#undef bc_rescue_controller
#undef stream_golive
#undef bc_stop_user_changed
#undef gateway_switch
#undef gateway_switching
#undef chat_token
#undef http_request
#undef voice_leave_deferred
#undef cv_stop
#undef cv_shutdown
#undef vau_usb_release
#undef stream_stop
#undef bc_stop
#undef cv_holds_controller
#undef bc_holds_controller
#undef bc_state
#undef voice_wait_stopped
#undef stream_wait_stopped
#undef log_flush
#undef voice_mute_shutdown
#undef usb_headset_shutdown
#undef hs_shutdown
#undef ga_tv_unmute
#undef overlay_shutdown
#undef remove
#undef tls_global_init
#undef tls_random
#undef core_key_make
#undef voice_init
#undef cv_init
#undef rp_init
#undef hs_init
#undef usb_headset_init
#undef ga_tv_start
#undef overlay_init
#undef stream_init
#include <assert.h>
#include <sys/wait.h>

static char teardown[64];
static int cv_holding;
static void teardown_note(char c)
{
    size_t n = strlen(teardown);
    if (n + 1 < sizeof teardown) {
        teardown[n] = c;
        teardown[n + 1] = 0;
    }
}
void teardown_voice_leave(void) { teardown_note('L'); }
void teardown_cv_stop(void) { teardown_note('c'); }
int teardown_cv_shutdown(unsigned timeout_ms) { assert(timeout_ms == 3000); return 0; }
void teardown_vau_usb_release(void) { teardown_note('u'); }
void teardown_stream_stop(void) { teardown_note('s'); }
void teardown_bc_stop(void) { teardown_note('b'); }
int teardown_cv_holds_controller(void)
{
    teardown_note('w');
    return cv_holding > 0 ? cv_holding-- : 0;
}
int teardown_bc_holds_controller(void) { return 0; }
const char *teardown_bc_state(void) { return "off"; }
int teardown_voice_wait(int timeout_ms) { assert(timeout_ms > 0); teardown_note('V'); return 0; }
int teardown_stream_wait(int timeout_ms) { assert(timeout_ms > 0); teardown_note('S'); return 0; }
static int flush_pipe = -1;
void teardown_log_flush(int timeout_ms)
{
    assert(timeout_ms > 0);
    if (flush_pipe >= 0 && write(flush_pipe, "F", 1) != 1)
        _exit(4);
}
void teardown_voice_mute_shutdown(void) {}
void teardown_usb_shutdown(void) {}
void teardown_hs_shutdown(void) {}
void teardown_ga_tv_unmute(int force) { (void)force; }
void teardown_overlay_shutdown(void) {}

static int remove_calls;
static char removed_paths[2][128];
int test_remove(const char *path)
{
    if (remove_calls < 2)
        snprintf(removed_paths[remove_calls], sizeof removed_paths[0], "%s", path);
    remove_calls++;
    if (remove_calls == 1) {
        // Simulate a concurrent user switch right between the two deletes (R1-8).
        pthread_mutex_lock(&name_lock);
        snprintf(token_name, sizeof token_name, "token-00000002");
        pthread_mutex_unlock(&name_lock);
    }
    return 0;
}

static int fail_tls_init, fail_tls_rand, worker_inits;
int startup_tls_init(void) { return fail_tls_init ? -1 : 0; }
int startup_tls_random(void *unused, unsigned char *out, size_t len)
{
    (void)unused;
    if (fail_tls_rand)
        return -1;
    memset(out, 0x5a, len);
    return 0;
}
int startup_core_key_make(const char *dir, const unsigned char raw[32])
{
    (void)dir;
    (void)raw;
    return 0;
}
void startup_voice_init(const char *d) { (void)d; worker_inits++; }
void startup_cv_init(void) { worker_inits++; }
void startup_rp_init(const char *d) { (void)d; worker_inits++; }
void startup_hs_init(const char *d, const char *f) { (void)d; (void)f; worker_inits++; }
void startup_usb_init(void) { worker_inits++; }
void startup_ga_start(const char *d) { (void)d; worker_inits++; }
void startup_overlay_init(void) { worker_inits++; }
void startup_stream_init(void) { worker_inits++; }

// The call ends before capture teardown and the controller handback wait: the app is gone,
// so the call must not stay up, silent, holding the console mic mute meanwhile.
static void end_calls_order_case(void)
{
    teardown[0] = 0;
    cv_holding = 1; // one handback poll still waits
    end_calls();
    assert(!strncmp(teardown, "Lcusbww", 7)); // leave, stops, then the handback wait
    // Two handback loop polls (hold, release), the post-loop timeout check (cv_holds_controller),
    // then bounded voice and stream worker drains (R14-12).
    assert(!strcmp(teardown, "LcusbwwwVS"));
    assert(strchr(teardown, 'L') == strrchr(teardown, 'L'));
}

// R1-8: forget_token_files must snapshot token_name once so a user switch between
// deletes cannot remove another user's rollback copy.
static void forget_token_snapshot_case(void)
{
    pthread_mutex_lock(&name_lock);
    snprintf(token_name, sizeof token_name, "token-00000001");
    pthread_mutex_unlock(&name_lock);
    remove_calls = 0;
    forget_token_files(NULL);
    assert(remove_calls == 2);
    assert(strcmp(removed_paths[0], DATA_DIR "/token-00000001") == 0);
    assert(strcmp(removed_paths[1], "/data/ps5-discord/token-00000001") == 0);
}

// R2-14 / R1-11: TLS and random initialization must run before detached C++/audio workers start.
static void startup_order_case(void)
{
    worker_inits = 0;
    fail_tls_init = 1;
    fail_tls_rand = 0;
    assert(init_core_subsystems() == -1 && worker_inits == 0);

    worker_inits = 0;
    fail_tls_init = 0;
    fail_tls_rand = 1;
    assert(init_core_subsystems() == -1 && worker_inits == 0);

    worker_inits = 0;
    fail_tls_init = 0;
    fail_tls_rand = 0;
    assert(init_core_subsystems() == 0 && worker_inits == 8);
}

static int marker;
void crash_usb_rescue(void) { if (write(marker, "U", 1) != 1) _exit(3); }
void crash_controller_rescue(void) { if (write(marker, "C", 1) != 1) _exit(3); }

static int lifecycle_step, switching, logout_status;
static const char *logout_token = "test-token";
static int user_stops, switch_during_logout;
void lifecycle_bc_stop_user_changed(void)
{
    assert(lifecycle_step == 0);
    user_stops++;
}
int lifecycle_stream_golive(int on, const char **why)
{
    assert(!on && !why && (lifecycle_step == 0 || lifecycle_step == 1));
    lifecycle_step++;
    return 0;
}
int lifecycle_gateway_switching(void) { return switching; }
void lifecycle_gateway_switch(int on)
{
    assert(on == 1 && lifecycle_step == 1);
    lifecycle_step = 2;
    switching = on;
}
void lifecycle_chat_token(char *out, size_t cap)
{
    assert(lifecycle_step == 0);
    snprintf(out, cap, "%s", logout_token);
    lifecycle_step = 1;
}
http_response lifecycle_http_request(const char *method, const char *path, const char *json, const char *token)
{
    assert(lifecycle_step == 2 && !strcmp(method, "POST") && !strcmp(path, "/auth/logout"));
    assert(json && !strcmp(token, "test-token"));
    lifecycle_step = 3;
    if (switch_during_logout) {
        pthread_mutex_lock(&name_lock);
        snprintf(token_name, sizeof token_name, "token-00000002");
        pthread_mutex_unlock(&name_lock);
        logout_token = "other-token";
    }
    return (http_response){.status = logout_status};
}

static void user_lifecycle_cases(void)
{
    session_user = 1;
    check_user(1);
    assert(lifecycle_step == 0 && !switching && user_stops == 0); // unchanged user keeps Go Live
    check_user(2);
    assert(lifecycle_step == 2 && switching && user_stops == 1); // capture stops before gateway switch
    lifecycle_step = 0;
    check_user(2);
    assert(lifecycle_step == 0 && user_stops == 1); // switch already underway
    switching = 0;
    check_user(-1);check_user(-1);
    assert(lifecycle_step == 0 && user_stops == 1);
    check_user(1); // a known tick resets the grace period
    check_user(-1);check_user(-1);
    assert(lifecycle_step == 0 && user_stops == 1);
    check_user(-1);
    assert(lifecycle_step == 1 && !switching && session_user == 1 && user_stops == 2); // console sign-out/unknown
    session_user = -1;
    lifecycle_step = 0;
    check_user(-1);
    assert(lifecycle_step == 1 && !switching && user_stops == 3); // unknown session also stops capture
    const int statuses[] = {204, 401, 500};
    for (unsigned i = 0; i < sizeof statuses / sizeof *statuses; i++) {
        lifecycle_step = 0; logout_status = statuses[i];
        assert(core_sign_out() == (logout_status == 500 ? -1 : 0));
        assert(lifecycle_step == 3); // Go Live stops even if Discord logout fails
    }
    lifecycle_step = 0;logout_status = 204;switch_during_logout = 1;
    snprintf(token_name, sizeof token_name, "token-00000001");
    assert(core_sign_out() == 0 && lifecycle_step == 3);
    remove_calls = 0;
    forget_token_files(signout_name);
    assert(!strcmp(removed_paths[0], DATA_DIR "/token-00000001"));
    assert(!strcmp(removed_paths[1], "/data/ps5-discord/token-00000001"));
    switch_during_logout = 0;
    logout_token = "";
    for (int i = 0; i < 2; i++) {
        lifecycle_step = 0;
        assert(core_sign_out() == 0);
        assert(lifecycle_step == 2); // no token: no remote logout, even on a second sign-out
    }
    logout_token = "test-token";
}

int main(void)
{
    user_lifecycle_cases();
    end_calls_order_case();
    forget_token_snapshot_case();
    startup_order_case();
    // R1-11: core_quit must flush logs before calling _exit(0).
    {
        int fpipe[2];
        assert(pipe(fpipe) == 0);
        pid_t qchild = fork();
        assert(qchild >= 0);
        if (!qchild) {
            close(fpipe[0]);
            flush_pipe = fpipe[1];
            core_quit(0);
            _exit(2);
        }
        close(fpipe[1]);
        int qstatus;
        assert(waitpid(qchild, &qstatus, 0) == qchild && WIFEXITED(qstatus) && WEXITSTATUS(qstatus) == 0);
        char fbuf[2] = {0};
        assert(read(fpipe[0], fbuf, sizeof fbuf) == 1 && fbuf[0] == 'F');
        close(fpipe[0]);
    }
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(pipefd[0]);
        marker = pipefd[1];
        on_crash(SIGABRT, NULL, NULL);
        _exit(1);
    }
    close(pipefd[1]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    assert(WEXITSTATUS(status) == 128 + SIGABRT);
    char result[3] = {0};
    assert(read(pipefd[0], result, sizeof result) == 2 && !strcmp(result, "CU"));
    close(pipefd[0]);
}
