// SPDX-License-Identifier: AGPL-3.0-or-later
// Host regression tests for vendor/shellui-loader/remote_call.cpp + pt.c (R8-1):
// both FP and GPR restores are always attempted, failures report unrestored state
// (including real pt_mmap/pt_munmap -> pt_syscall GPR restore failures), register ops
// stay pinned to the captured LWP across multi-thread stops, and RFLAGS clears
// TF/DF/NT/RF/AC for the stager call. The bootstrap wait itself is exercised
// (trap after 3 s, cancellation during the wait) and cleanup-only syscalls must
// still release a known mapping after the watchdog abort, under their own budget.
#include <cassert>
#include <csignal>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <type_traits>
#include <sys/syscall.h>
#include <sys/wait.h>

static int fake_kill_calls = 0;
static pid_t fake_kill_pid = 0;
static int fake_kill_sig = 0;
static int fake_kill_rc = 0;
static int fake_kill(pid_t pid, int sig) {
    ++fake_kill_calls;
    fake_kill_pid = pid;
    fake_kill_sig = sig;
    return fake_kill_rc;
}

#define kill fake_kill
#include "../vendor/shellui-loader/remote_call.cpp"
#undef kill

static uint64_t fake_time_ms;
static int fake_clock_gettime(clockid_t, struct timespec* ts) {
    ts->tv_sec = static_cast<time_t>(fake_time_ms / 1000);
    ts->tv_nsec = static_cast<long>((fake_time_ms % 1000) * 1000000);
    return 0;
}
extern "C" { int overlay_abort_requested = 0; }
#define clock_gettime fake_clock_gettime
#define kill fake_kill
#define PT_HOST_TEST
#include "../vendor/shellui-loader/pt.c"
#undef PT_HOST_TEST
#undef kill
#undef clock_gettime

// Fixed argument types reject the former variadic ABI at compile time.
using Syscall = long (*)(pid_t, int, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
using Call = long (*)(pid_t, intptr_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static_assert(std::is_same_v<decltype(&pt_syscall), Syscall>);
static_assert(std::is_same_v<decltype(&pt_cleanup_syscall), Syscall>);
static_assert(std::is_same_v<decltype(&pt_call), Call>);

namespace {

constexpr pid_t kPid = 42;
constexpr pid_t kLwp1 = 100001;
constexpr pid_t kLwp2 = 100002;
constexpr intptr_t kFakeStack = 0x70000000;
constexpr intptr_t kSyscallGadget = 0x500000;
constexpr std::uintptr_t kEntry = 0x400000;
constexpr std::uintptr_t kTrap = 0x400040;
constexpr std::uint64_t kDirtyFlags = 0x54500ULL; // TF | DF | NT | RF | AC

struct FakeTrace {
    pid_t initial_lwp = kLwp1;
    pid_t stop_lwp = kLwp1;
    bool fail_lwpid = false;
    int wait_rc_1 = 0;
    int wait_rc_2 = 0;
    int wait_status = (SIGTRAP << 8) | 0x7f;
    std::uintptr_t trap_rip = kTrap + 1;
    std::int64_t trap_rax = 7;
    bool fail_setfpregs = false;
    bool fail_setregs_restore = false;

    std::int64_t mmap_result = kFakeStack;
    std::int64_t munmap_result = 0;
    bool fail_mmap_step = false;
    bool slow_steps = false, abort_step = false, abort_after_complete = false;
    bool fail_step_after_complete = false;
    unsigned step_delay_ms = 0;
    bool polling_wait = false;
    unsigned abort_wait_at_ms = 0;
    unsigned trap_after_ms = 0;
    int step_calls = 0;
    unsigned last_step_timeout = 0;
    int cleanup_step_calls = 0;
    unsigned last_cleanup_timeout = 0;
    bool cleanup_slow_steps = false;
    bool fail_mmap_restore = false;
    bool fail_munmap_step = false;
    bool fail_munmap_restore = false;

    reg pid_orig_regs{};
    reg pid_regs{};
    bool pid_in_syscall = false;
    int active_sysno = 0;
    int syscall_at = 0xa;   // where 0f 05 sits in the fake getpid stub; -1 = none
    int copyout_calls = 0;
    bool fail_copyout = false;

    reg lwp1_regs{};
    fpreg lwp1_fp{};
    reg setregs_call{};
    reg restored_regs{};
    fpreg restored_fp{};

    int lwpid_calls = 0;
    int wait_calls = 0;
    int lwp_setregs_calls = 0;
    int setfpregs_calls = 0;
    int mmap_calls = 0;
    int munmap_calls = 0;
    bool saw_wrong_lwp = false;
    bool setregs_restore_attempted = false;
    bool setfpregs_restore_attempted = false;
} g;

void reset_fake() {
    g = FakeTrace{};
    fake_time_ms = 0;
    overlay_abort_requested = 0;
    g.pid_orig_regs.r_rip = 0x111111;
    g.pid_orig_regs.r_rsp = 0x7ffe0000;
    g.pid_orig_regs.r_rax = 55;
    g.pid_regs = g.pid_orig_regs;
    g.lwp1_regs.r_rip = 0x123456;
    g.lwp1_regs.r_rsp = 0x7fff0000;
    g.lwp1_regs.r_rax = 99;
    g.lwp1_regs.r_rflags = static_cast<std::int64_t>(0x202ULL | kDirtyFlags);
    g.lwp1_fp.fpr_env[0] = 0xdeadbeefULL;
    fake_kill_calls = 0;
    fake_kill_rc = 0;
    fake_kill_pid = 0;
    fake_kill_sig = 0;
    pt_clear_regs_dirty();
}

} // namespace

extern "C" {

intptr_t pt_resolve(pid_t pid, const char* nid) {
    assert(pid == kPid && nid && std::strcmp(nid, "HoLVWNanBBc") == 0);
    return kSyscallGadget;
}

int pt_copyout(pid_t pid, intptr_t addr, void* buf, size_t len) {
    assert(pid == kPid && addr == kSyscallGadget && len == 0x20);
    ++g.copyout_calls;
    if (g.fail_copyout) { errno = EFAULT; return -1; }
    // mov rax, sysno; mov r10, rcx; syscall; ...
    std::uint8_t stub[0x20] = {0x48, 0xc7, 0xc0, 0x14, 0, 0, 0, 0x49, 0x89, 0xca};
    std::memset(stub + 0xa, 0xcc, sizeof stub - 0xa);
    if (g.syscall_at >= 0) { stub[g.syscall_at] = 0x0f; stub[g.syscall_at + 1] = 0x05; }
    std::memcpy(buf, stub, len);
    return 0;
}

int pt_step_timeout(pid_t pid, unsigned timeout_ms) {
    assert(pid == kPid && g.pid_in_syscall);
    ++g.step_calls;
    g.last_step_timeout = timeout_ms;
    if (g.abort_step) overlay_cancel();
    if (g.slow_steps || g.abort_step) {
        fake_time_ms += timeout_ms < 2900 ? timeout_ms : 2900;
        return 0; // Successful stop, unchanged RSP: cumulative latency.
    }
    if (g.active_sysno == SYS_mmap && g.fail_mmap_step)
        return -1;
    if (g.active_sysno == SYS_munmap && g.fail_munmap_step)
        return -1;
    fake_time_ms += g.step_delay_ms;
    g.pid_regs.r_rsp += 8;
    if (g.active_sysno == SYS_mmap)
        g.pid_regs.r_rax = g.mmap_result;
    else if (g.active_sysno == SYS_munmap)
        g.pid_regs.r_rax = g.munmap_result;
    else if (g.pid_regs.r_rip == static_cast<std::int64_t>(kEntry))
        g.pid_regs.r_rax = g.trap_rax;
    else
        assert(!"unexpected syscall");
    if (g.abort_after_complete) overlay_cancel();
    if (g.fail_step_after_complete) return -1;
    return 0;
}

int pt_cleanup_step_timeout(pid_t pid, unsigned timeout_ms) {
    assert(pid == kPid && g.pid_in_syscall);
    ++g.cleanup_step_calls;
    g.last_cleanup_timeout = timeout_ms;
    if (g.cleanup_slow_steps) {
        fake_time_ms += timeout_ms < 1900 ? timeout_ms : 1900;
        return 0; // Successful stop, unchanged RSP: cumulative latency.
    }
    if (g.active_sysno == SYS_munmap && g.fail_munmap_step)
        return -1;
    assert(g.active_sysno == SYS_munmap);
    fake_time_ms += g.step_delay_ms;
    g.pid_regs.r_rsp += 8;
    g.pid_regs.r_rax = g.munmap_result;
    return 0;
}

int pt_lwpid(pid_t pid, pid_t* out) {
    assert(pid == kPid);
    ++g.lwpid_calls;
    if (g.fail_lwpid)
        return -1;
    *out = g.lwpid_calls == 1 ? g.initial_lwp : g.stop_lwp;
    return 0;
}

int pt_getregs(pid_t target, struct reg* r) {
    if (target == kPid) {
        *r = g.pid_regs;
        return 0;
    }
    if (target != kLwp1) {
        g.saw_wrong_lwp = true;
        return -1;
    }
    *r = g.lwp1_regs;
    if (g.wait_calls > 0) {
        r->r_rip = static_cast<std::int64_t>(g.trap_rip);
        r->r_rax = g.trap_rax;
    }
    return 0;
}

int pt_getfpregs(pid_t target, struct fpreg* r) {
    if (target != kLwp1) {
        g.saw_wrong_lwp = true;
        return -1;
    }
    *r = g.lwp1_fp;
    return 0;
}

int pt_setregs(pid_t target, const struct reg* r) {
    if (target == kPid) {
        if (!g.pid_in_syscall) {
            g.pid_in_syscall = true;
            g.active_sysno = static_cast<int>(r->r_rax);
            if (g.active_sysno == SYS_mmap) {
                assert(r->r_rip == kSyscallGadget + g.syscall_at);
                assert(r->r_rsi == 128 * 1024);
                assert(r->r_r8 == -1 && r->r_r9 == 0);
                ++g.mmap_calls;
            } else if (g.active_sysno == SYS_munmap) {
                assert(r->r_rdi == kFakeStack && r->r_rsi == 128 * 1024);
                ++g.munmap_calls;
            } else {
                assert(r->r_rip == kEntry); // pt_call regression
                assert(r->r_rflags == (g.pid_orig_regs.r_rflags & ~(1LL << 10)));
            }
            g.pid_regs = *r;
            return 0;
        }
        g.pid_in_syscall = false;
        if (g.active_sysno == SYS_mmap && g.fail_mmap_restore)
            return -1;
        if (g.active_sysno == SYS_munmap && g.fail_munmap_restore)
            return -1;
        g.pid_regs = *r;
        return 0;
    }
    if (target != kLwp1) {
        g.saw_wrong_lwp = true;
        return -1;
    }
    ++g.lwp_setregs_calls;
    if (g.lwp_setregs_calls == 1) {
        g.setregs_call = *r;
        return 0;
    }
    g.setregs_restore_attempted = true;
    g.restored_regs = *r;
    return g.fail_setregs_restore ? -1 : 0;
}

int pt_setfpregs(pid_t target, const struct fpreg* r) {
    if (target != kLwp1) {
        g.saw_wrong_lwp = true;
        return -1;
    }
    ++g.setfpregs_calls;
    g.setfpregs_restore_attempted = true;
    g.restored_fp = *r;
    return g.fail_setfpregs ? -1 : 0;
}

int pt_continue(pid_t pid, int sig) {
    assert(pid == kPid && sig == 0);
    return 0;
}

int pt_wait_stop(pid_t pid, int* status, unsigned timeout_ms) {
    assert(pid == kPid);
    ++g.wait_calls;
    if (g.polling_wait) {
        // The bootstrap wait must poll; only the 1 s recovery stop may block.
        assert(timeout_ms <= PT_CALL_POLL_MS || g.wait_calls > 1);
        fake_time_ms += timeout_ms;
        if (g.trap_after_ms && fake_time_ms >= g.trap_after_ms) {
            if (status)
                *status = g.wait_status;
            return 0;
        }
        if (g.abort_wait_at_ms && fake_time_ms >= g.abort_wait_at_ms)
            overlay_cancel();
        errno = ETIMEDOUT;
        return -1;
    }
    errno = EIO; // Deliberate failures are not polling timeouts.
    if (g.wait_calls == 1) {
        if (g.wait_rc_1 != 0)
            return -1;
        if (status)
            *status = g.wait_status;
        return 0;
    }
    if (g.wait_rc_2 != 0)
        return -1;
    if (status)
        *status = (SIGSTOP << 8) | 0x7f;
    return 0;
}

} // extern "C"

int main() {
    // pt_call clears only DF for execution and restores the complete saved flags.
    for (bool df : {false, true}) for (bool abort : {false, true}) {
        reset_fake();
        g.pid_orig_regs.r_rflags = static_cast<std::int64_t>(0x202ULL | kDirtyFlags);
        if (!df) g.pid_orig_regs.r_rflags &= ~(1LL << 10);
        g.pid_regs = g.pid_orig_regs;
        g.abort_step = abort;
        assert(pt_call(kPid, kEntry, 0, 0, 0, 0, 0, 0) == (abort ? -1 : g.trap_rax));
        assert(g.step_calls == 1 && !pt_regs_dirty());
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    }
    // Both entry points share one deadline; waits shrink to remaining budget.
    for (bool syscall_call : {false, true}) {
        reset_fake();
        g.slow_steps = true;
        const long rc = syscall_call ? pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) :
            pt_call(kPid, kEntry, uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0));
        assert(rc == -1 && fake_time_ms == PT_CALL_TIMEOUT_MS && g.step_calls == 7);
        assert(g.last_step_timeout == 2600 && !pt_regs_dirty());
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    }
    for (bool syscall_call : {false, true}) {
        reset_fake();
        g.abort_step = true;
        const auto invoke = [&]() {
            return syscall_call ? pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) :
                pt_call(kPid, kEntry, uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0), uint64_t(0));
        };
        assert(invoke() == -1 && g.step_calls == 1 && !pt_regs_dirty());
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
        assert(invoke() == -1 && g.step_calls == 1);
    }

    // Slow healthy syscall may take longer than the old 3 s step / 5 s call cap.
    reset_fake();
    g.step_delay_ms = 12000;
    assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == kFakeStack);
    assert(fake_time_ms == 12000 && !pt_regs_dirty());

    // The syscall instruction is found in the getpid stub, not assumed at +0xa;
    // a stub without one is refused before any register is touched.
    for (int at : {0xa, 0xe, -1}) {
        reset_fake();
        g.syscall_at = at;
        assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == (at < 0 ? -1 : kFakeStack));
        assert(g.copyout_calls == 1 && g.mmap_calls == (at < 0 ? 0 : 1) && !pt_regs_dirty());
        assert(pt_stub_syscall_at == (at < 0 ? -3 : at));
    }
    // Execute-only code page: the read fails, the proven +0xa is used.
    reset_fake();
    g.fail_copyout = true;
    assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == kFakeStack);
    assert(g.mmap_calls == 1 && pt_stub_syscall_at == -1 && !pt_regs_dirty());

    // Narrow signed arguments undergo the fixed uint64_t parameter conversion.
    reset_fake();
    assert(pt_syscall(kPid, SYS_mmap, 0, 128 * 1024, 0, 0, -1, 0) == kFakeStack);
    assert(!pt_regs_dirty());

    // Real cancellable wait helper: deadline does not reset per polling slice.
    reset_fake();
    g.polling_wait = true;
    assert(pt_wait_call_stop(kPid, nullptr, PT_CALL_TIMEOUT_MS) == -1);
    assert(fake_time_ms == PT_CALL_TIMEOUT_MS && errno == ETIMEDOUT);
    reset_fake();
    g.polling_wait = true;
    g.abort_wait_at_ms = 100;
    assert(pt_wait_call_stop(kPid, nullptr, PT_CALL_TIMEOUT_MS) == -1);
    assert(fake_time_ms == 100 && g.wait_calls == 2 && errno == ECANCELED);

    // Failed step: failed stop confirmation forbids saved-register writes.
    reset_fake();
    g.fail_mmap_step = true;
    g.wait_rc_1 = -1;
    assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == -1);
    assert(pt_regs_dirty() && g.pid_in_syscall && fake_kill_calls == 1);

    // Confirmed recovery stop restores registers; failed kill must not restore.
    reset_fake();
    g.fail_mmap_step = true;
    assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == -1);
    assert(fake_kill_calls == 1 && g.wait_calls == 1 && !pt_regs_dirty());
    assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    reset_fake();
    g.fail_mmap_step = true;
    fake_kill_rc = -1;
    assert(pt_mmap(kPid, 0, 128*1024, 0, 0, -1, 0) == -1);
    assert(pt_regs_dirty() && g.pid_in_syscall && fake_kill_calls == 1 && g.wait_calls == 0);

    using common_fps::ps5::call_until_breakpoint_on_private_stack;

    // 1. Happy path: RFLAGS masked for stager, exact LWP used, original LWP + syscall GPRs restored.
    {
        reset_fake();
        bool restored = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, kTrap, &restored);
        assert(rc == 7 && restored && !pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.setregs_call.r_rip == static_cast<std::int64_t>(kEntry));
        assert(g.setregs_call.r_rsp == kFakeStack + 128 * 1024 - 8);
        assert((static_cast<std::uint64_t>(g.setregs_call.r_rflags) & kDirtyFlags) == 0);
        assert(g.setregs_call.r_rflags == 0x202);
        assert(g.setfpregs_restore_attempted && g.setregs_restore_attempted);
        assert(std::memcmp(&g.restored_regs, &g.lwp1_regs, sizeof(reg)) == 0);
        assert(std::memcmp(&g.restored_fp, &g.lwp1_fp, sizeof(fpreg)) == 0);
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
        assert(g.mmap_calls == 1 && g.munmap_calls == 1);
    }

    // 2. FP restore failure must NOT short-circuit GPR restore, and reports unrestored.
    {
        reset_fake();
        g.fail_setfpregs = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && !g.saw_wrong_lwp);
        assert(g.setfpregs_restore_attempted && g.setregs_restore_attempted);
        assert(std::memcmp(&g.restored_regs, &g.lwp1_regs, sizeof(reg)) == 0);
        assert(g.munmap_calls == 0);
    }

    // 3. GPR restore failure reports unrestored and does not unmap stack.
    {
        reset_fake();
        g.fail_setregs_restore = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && !g.saw_wrong_lwp);
        assert(g.setfpregs_restore_attempted && g.setregs_restore_attempted);
        assert(g.munmap_calls == 0);
    }

    // 4. Multi-thread LWP mismatch: another thread stops; call fails, LWP1 is still restored.
    {
        reset_fake();
        g.stop_lwp = kLwp2;
        bool restored = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && restored && !pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.setfpregs_restore_attempted && g.setregs_restore_attempted);
        assert(g.munmap_calls == 1);
    }

    // 5. Timeout and SIGSTOP failure: never writes registers/memory, reports unrestored.
    {
        reset_fake();
        g.wait_rc_1 = -1;
        g.wait_rc_2 = -1;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && !g.saw_wrong_lwp);
        assert(fake_kill_calls == 1 && fake_kill_pid == kPid && fake_kill_sig == SIGSTOP);
        assert(!g.setfpregs_restore_attempted && !g.setregs_restore_attempted);
        assert(g.munmap_calls == 0);
    }

    // 6. Real pt_munmap final GPR restore failure after successful bootstrap restore must
    //    report registers_restored=false so the injector leaves SceShellUI stopped.
    {
        reset_fake();
        g.fail_munmap_restore = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.setfpregs_restore_attempted && g.setregs_restore_attempted);
        assert(g.munmap_calls == 1);
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) != 0);
    }

    // 7. Real pt_munmap single-step + recovery GPR restore failure must report unrestored.
    {
        reset_fake();
        g.fail_munmap_step = true;
        g.fail_munmap_restore = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.munmap_calls == 1);
    }

    // 8. Initial real pt_mmap final GPR restore failure must report unrestored.
    {
        reset_fake();
        g.fail_mmap_restore = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.mmap_calls == 1 && g.munmap_calls == 0 && g.lwp_setregs_calls == 0);
    }

    // 9. Error-path cleanup pt_munmap after pt_lwpid failure must propagate dirty restore.
    {
        reset_fake();
        g.fail_lwpid = true;
        g.fail_munmap_restore = true;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && pt_regs_dirty() && !g.saw_wrong_lwp);
        assert(g.mmap_calls == 1 && g.munmap_calls == 1);
    }

    // 10. Clean pt_mmap / pt_munmap syscall errors (GPRs restored) keep registers_restored=true.
    {
        reset_fake();
        g.mmap_result = -1;
        bool restored = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && restored && !pt_regs_dirty() && g.mmap_calls == 1 && g.munmap_calls == 0);
    }
    {
        reset_fake();
        g.munmap_result = -1;
        bool restored = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && restored && !pt_regs_dirty() && g.mmap_calls == 1 && g.munmap_calls == 1);
    }

    // 11. Pre-existing dirty ptrace register state refuses immediately without running syscalls.
    {
        reset_fake();
        g.fail_mmap_restore = true;
        assert(pt_mmap(kPid, 0, 128 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == -1);
        assert(pt_regs_dirty());
        const int mmap_before = g.mmap_calls;
        bool restored = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored);
        assert(rc == -1 && !restored && g.mmap_calls == mmap_before);
    }

    // 12. Bootstrap wait: a healthy INT3 after 3 s must still be accepted. A
    //     reverted fixed pt_wait_stop(...,3000) trips the polling assert instead.
    {
        reset_fake();
        g.polling_wait = true;
        g.trap_after_ms = 3500;
        bool restored = false, executed = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored, &executed);
        assert(rc == 7 && restored && executed && !pt_regs_dirty());
        assert(fake_time_ms == 3500 && g.munmap_calls == 1);
        assert(g.cleanup_step_calls == 1);
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
        assert(std::memcmp(&g.restored_regs, &g.lwp1_regs, sizeof(reg)) == 0);
    }

    // 13. Cancellation during the bootstrap wait fails promptly, one recovery
    //     stop later, and never writes registers or memory.
    {
        reset_fake();
        g.polling_wait = true;
        g.abort_wait_at_ms = 6100;
        bool restored = true, executed = false;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored, &executed);
        assert(rc == -1 && !restored && executed && !pt_regs_dirty());
        assert(fake_time_ms == 6100 + 1000 && fake_time_ms < PT_CALL_TIMEOUT_MS);
        assert(fake_kill_calls == 1 && fake_kill_sig == SIGSTOP);
        assert(!g.setregs_restore_attempted && !g.setfpregs_restore_attempted);
        assert(g.munmap_calls == 0 && g.cleanup_step_calls == 0);
    }

    // 14. After the watchdog abort, new work is still refused but the cleanup
    //     syscall releases a known mapping and restores the target registers.
    {
        reset_fake();
        overlay_cancel();
        assert(pt_mmap(kPid, 0, 128 * 1024, 0, 0, -1, 0) == -1);
        assert(g.mmap_calls == 0 && g.step_calls == 0);
        assert(pt_munmap_cleanup(kPid, kFakeStack, 128 * 1024) == 0);
        assert(g.munmap_calls == 1 && g.cleanup_step_calls == 1);
        assert(!pt_regs_dirty());
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    }

    // 15. Cleanup carries one short deadline of its own.
    {
        reset_fake();
        overlay_cancel();
        g.cleanup_slow_steps = true;
        assert(pt_munmap_cleanup(kPid, kFakeStack, 128 * 1024) == -1);
        assert(fake_time_ms == PT_CLEANUP_TIMEOUT_MS && !pt_regs_dirty());
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    }

    // 16. Cleanup still refuses to touch a target whose saved registers are unknown.
    {
        reset_fake();
        g.fail_mmap_restore = true;
        assert(pt_mmap(kPid, 0, 128 * 1024, 0, 0, -1, 0) == -1);
        assert(pt_regs_dirty());
        const int munmaps_before = g.munmap_calls;
        assert(pt_munmap_cleanup(kPid, kFakeStack, 128 * 1024) == -1);
        assert(g.munmap_calls == munmaps_before && g.cleanup_step_calls == 0);
    }

    // 17. After the abort, all cleanup calls share one window: slow cleanup
    //     stops at abort + PT_CLEANUP_WINDOW_MS instead of 2 s per call.
    {
        reset_fake();
        overlay_cancel();
        g.cleanup_slow_steps = true;
        for (int i = 0; i < 8; ++i)
            (void)pt_munmap_cleanup(kPid, kFakeStack, 128 * 1024);
        assert(fake_time_ms == PT_CLEANUP_WINDOW_MS && !pt_regs_dirty());
        const int steps = g.cleanup_step_calls;
        assert(pt_munmap_cleanup(kPid, kFakeStack, 128 * 1024) == -1);
        assert(g.cleanup_step_calls == steps);
    }

    // 18. R17-6: a remote mmap that completes right as cancellation or deadline fires
    //     (whether pt_step_timeout returns 0 or fails after the step executed)
    //     reports its completed address separately so callers still unmap it.
    for (bool step_failed : {false, true})
    for (bool by_deadline : {false, true}) {
        reset_fake();
        g.fail_step_after_complete = step_failed;
        if (by_deadline) g.step_delay_ms = PT_CALL_TIMEOUT_MS;
        else g.abort_after_complete = true;
        pt_call_result res{0, -1};
        assert(pt_mmap_ex(kPid, 0, 128 * 1024, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &res) == -1);
        assert(res.completed && res.value == kFakeStack && !pt_regs_dirty());
        assert(fake_kill_calls == (step_failed ? 1 : 0));
        assert(std::memcmp(&g.pid_regs, &g.pid_orig_regs, sizeof(reg)) == 0);
    }
    for (bool step_failed : {false, true})
    for (bool by_deadline : {false, true}) {
        reset_fake();
        g.fail_step_after_complete = step_failed;
        if (by_deadline) g.step_delay_ms = PT_CALL_TIMEOUT_MS;
        else g.abort_after_complete = true;
        bool restored = false, executed = true;
        const long rc = call_until_breakpoint_on_private_stack(
            kPid, kEntry, 0x11, 0, 0, 0, 0, 0, kTrap, &restored, &executed);
        assert(rc == -1 && restored && !executed && !pt_regs_dirty());
        assert(g.mmap_calls == 1 && g.munmap_calls == 1 && g.cleanup_step_calls == 1);
    }

    std::puts("PASS: remote_call RFLAGS masking, LWP pinning, FP+GPR restore, pt_syscall helper restore propagation, bootstrap wait and cleanup budget");
}
