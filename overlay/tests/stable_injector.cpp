// SPDX-License-Identifier: AGPL-3.0-or-later
// Production injector + payload constructor: allocation and descriptor ledger.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
extern "C" {
#include <ps5/kernel.h>
#include "../vendor/shellui-loader/pt.h"
#include "../vendor/shellui-loader/payload_resources.h"
#include "../vendor/shellui-loader/elf_bounds.h"
}
#define PAGE_SIZE 16384
#ifndef IPV6_2292PKTOPTIONS
#define IPV6_2292PKTOPTIONS 25
#endif
static std::map<intptr_t, size_t> maps;
static std::vector<int> fds, closed;
static intptr_t next_map;
static int fail_write, writes, fail_socket, sockets, fail_option, options;
static int cancel_after_mmap, mmaps, cancel_after_socket, munmap_cleanup_calls;
static bool fail_stager_copy, rwx_seen, dirty, dirty_after_mmap, fail_munmap_once;
static std::uint64_t startup_epoch;
static bool helper_called, helper_runs_target;
static constexpr size_t image_size = sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr) + 1;

static void make_elf(uint8_t (&elf)[image_size])
{
    Elf64_Ehdr header{};
    memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS64;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_ident[EI_VERSION] = EV_CURRENT;
    header.e_type = ET_DYN;
    header.e_machine = EM_X86_64;
    header.e_version = EV_CURRENT;
    header.e_entry = image_size - 1;
    header.e_ehsize = sizeof header;
    header.e_phoff = sizeof header;
    header.e_phentsize = sizeof(Elf64_Phdr);
    header.e_phnum = 1;
    Elf64_Phdr load{};
    load.p_type = PT_LOAD;
    load.p_flags = PF_R | PF_X;
    load.p_filesz = load.p_memsz = image_size;
    load.p_align = PAGE_SIZE;
    memcpy(elf, &header, sizeof header);
    memcpy(elf + header.e_phoff, &load, sizeof load);
    elf[header.e_entry] = 0xc3; // ret: the entry lies in file-backed executable bytes.
    assert(elf_image_valid(elf, sizeof elf, PAGE_SIZE));
}

static int kill_stub(pid_t, int) { return 0; }
// Put an unrelated 0xcc before the end marker, inside the copied span.
// The trap must come from its instruction label, not a raw byte count.
asm(".pushsection .commonfps_stager.1,\"ax\",@progbits\n"
    ".popsection\n"
    ".pushsection .commonfps_stager.2,\"ax\",@progbits\n"
    ".byte 0xcc\n"
    ".popsection");
#define kill kill_stub
#include "../vendor/shellui-loader/stable_shellui_injector.cpp"
#undef kill
extern "C" {
#include "../vendor/shellui-loader/payload_args.inc"
}
static void reset()
{
    assert(maps.empty() && fds.empty());
    next_map = 0x100000;
    fail_write = writes = fail_socket = sockets = fail_option = options = 0;
    cancel_after_mmap = mmaps = cancel_after_socket = munmap_cleanup_calls = 0;
    fail_stager_copy = rwx_seen = dirty = dirty_after_mmap = fail_munmap_once = false;
    helper_called = helper_runs_target = false;
    closed.clear();
}
extern "C" {
uint64_t kernel_get_ucred_authid(pid_t) { return 1; }
int kernel_set_ucred_authid(pid_t, uint64_t) { return 0; }
int kernel_mprotect(pid_t, intptr_t addr, size_t, int prot)
{
    assert(maps.count(addr));
    rwx_seen = (prot & PROT_EXEC) != 0;
    return 0;
}
int kernel_overlap_sockets(pid_t, int, int) { return 0; }
intptr_t kernel_get_proc_file(pid_t, int) { return 0x1234; }
int nid_encode(const char*, char* nid) { strcpy(nid, "fake"); return 1; }
intptr_t pt_resolve(pid_t, const char*) { return 0x5000; }
int pt_attach(pid_t) { return 0; }
int pt_detach(pid_t, int) { return 0; }
void pt_clear_regs_dirty() { dirty = false; }
int pt_regs_dirty() { return dirty; }
int pt_wait_stop(pid_t, int*, unsigned) { return 0; }
int pt_mmap_ex(pid_t pid, intptr_t addr, size_t len, int prot, int flags, int fd, off_t off, pt_call_result* out)
{
    const intptr_t mapped = pt_mmap(pid, addr, len, prot, flags, fd, off);
    ++mmaps;
    if (out) { out->completed = 1; out->value = static_cast<long>(mapped); }
    if (cancel_after_mmap && mmaps == cancel_after_mmap) {
        if (dirty_after_mmap) dirty = true;
        return -1;
    }
    return 0;
}
intptr_t pt_mmap(pid_t, intptr_t, size_t len, int, int, int, off_t)
{
    const intptr_t addr = next_map;
    next_map += 0x10000;
    maps.emplace(addr, len);
    return addr;
}
int pt_munmap(pid_t, intptr_t addr, size_t len)
{
    assert(maps.count(addr) && maps.at(addr) == len);
    maps.erase(addr);
    return 0;
}
int pt_munmap_cleanup(pid_t pid, intptr_t addr, size_t len)
{
    ++munmap_cleanup_calls;
    if (fail_munmap_once) {
        fail_munmap_once = false;
        return -1;
    }
    return pt_munmap(pid, addr, len);
}
int pt_copyin(pid_t, const void* bytes, intptr_t at, size_t size)
{
    if(size==sizeof startup_epoch){
        assert(maps.count(at - offsetof(common_fps::ps5::PayloadStartupContext, expected_epoch)));
        memcpy(&startup_epoch,bytes,size);return 0;
    }
    if (fail_stager_copy) { assert(rwx_seen); return -1; }
    return 0;
}
int pt_copyout(pid_t, intptr_t, void* out, size_t len)
{
    assert(len == 2 * sizeof(int));
    int pipes[2] = {12, 13};
    memcpy(out, pipes, len);
    return 0;
}
int pt_setint(pid_t, intptr_t, int) { return ++writes == fail_write ? -1 : 0; }
int pt_setlong(pid_t, intptr_t, long) { return ++writes == fail_write ? -1 : 0; }
int pt_socket_ex(pid_t pid, int domain, int type, int protocol, pt_call_result* out)
{
    const int fd = pt_socket(pid, domain, type, protocol);
    if (out) { out->completed = 1; out->value = fd; }
    if (fd < 0) return -1;
    return (cancel_after_socket && sockets == cancel_after_socket) ? -1 : 0;
}
int pt_socket(pid_t, int, int, int)
{
    if (++sockets == fail_socket) return -1;
    int fd = 9 + sockets;
    fds.push_back(fd);
    return fd;
}
int pt_setsockopt(pid_t, int, int, int, intptr_t, uint32_t)
{
    return ++options == fail_option ? -1 : 0;
}
int pt_pipe_ex(pid_t pid, intptr_t pipefd, pt_call_result* out)
{
    const int rc = pt_pipe(pid, pipefd);
    if (out) { out->completed = 1; out->value = rc; }
    return rc;
}
int pt_pipe(pid_t, intptr_t) { fds.push_back(12); fds.push_back(13); return 0; }
int pt_close(pid_t, int fd)
{
    auto it = std::find(fds.begin(), fds.end(), fd);
    assert(it != fds.end());
    fds.erase(it);
    closed.push_back(fd);
    return 0;
}
int pt_close_cleanup(pid_t pid, int fd) { return pt_close(pid, fd); }
void pt_perror(pid_t, const char*) {}
intptr_t commonfps_stable_elfldr_load(pid_t pid, const uint8_t* image, size_t bytes, intptr_t* base, size_t* size)
{
    assert(bytes == image_size && elf_image_valid(image, bytes, PAGE_SIZE));
    *base = 0;
    *size = 0;
    pt_call_result map_res{0, -1};
    const int map_rc = pt_mmap_ex(pid, 0, 4096, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &map_res);
    if (map_res.completed && map_res.value > 0) {
        *base = static_cast<intptr_t>(map_res.value);
        *size = 4096;
    }
    if (map_rc != 0 || *base <= 0) {
        if (*base > 0 && !pt_regs_dirty()) {
            if (pt_munmap_cleanup(pid, *base, *size) == 0) {
                *base = 0;
                *size = 0;
            }
        }
        return 0;
    }
    return *base + image_size - 1;
}
intptr_t commonfps_stable_elfldr_payload_args(pid_t pid, elfldr_payload_resources* owned)
{
    return elfldr_payload_args_owned(pid, owned);
}
int commonfps_stable_trace_continue_seen() { return 0; }
int commonfps_stable_trace_stop_seen() { return 0; }
unsigned commonfps_stable_import_resolved_count() { return 0; }
unsigned commonfps_stable_import_unresolved_count() { return 0; }
const char* commonfps_stable_first_unresolved() { return ""; }
}
namespace common_fps::ps5 {
long call_until_breakpoint_on_private_stack(pid_t, uintptr_t entry, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t, uintptr_t trap, bool* registers_restored,
    bool* target_executed) noexcept
{
    // Never reached when the stager copy failed: nothing may have run.
    assert(!fail_stager_copy);
    const auto begin = reinterpret_cast<uintptr_t>(&commonfps_stable_stager);
    const auto local_trap = reinterpret_cast<uintptr_t>(commonfps_stable_stager_trap);
    assert(local_trap >= begin && local_trap - begin < maps.at(entry));
    assert(trap == entry + (local_trap - begin));
    assert(*commonfps_stable_stager_trap == 0xcc);
    helper_called = true;
    if (registers_restored) *registers_restored = !dirty;
    if (target_executed) *target_executed = helper_runs_target;
    return -1; // e.g. pt_getfpregs failed before the target ever executed.
}
}
int main()
{
    reset();
    fail_stager_copy = true;
    uint8_t elf[image_size]{};
    make_elf(elf);
    const auto result = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf,
        common_fps::ps5::StableInjectionMode::StartRendererThread,123456);
    assert(startup_epoch==123456);
    assert(rwx_seen && !result.remote_stager_ready && !result.bootstrap_started);
    assert(maps.empty() && fds.empty());
    assert((closed == std::vector<int>{13, 12, 11, 10}));

    elfldr_payload_resources owned{};
    for (int i = 1; i <= 2; ++i) {
        reset(); fail_socket = i;
        assert(!elfldr_payload_args_owned(42, &owned));
        assert(maps.empty() && fds.empty());
    }
    // Every remote write failure, including final args publication, unwinds.
    for (int i = 1; i <= 22; ++i) {
        reset();
        fail_write = i;
        assert(!elfldr_payload_args_owned(42, &owned));
        assert(maps.empty() && fds.empty());
    }
    for (int i = 1; i <= 2; ++i) {
        reset(); fail_option = i;
        assert(!elfldr_payload_args_owned(42, &owned));
        assert(maps.empty() && fds.empty());
    }
    // Helper failed before the target ever executed (e.g. pt_getfpregs): the
    // stager, functions, payload and ELF mappings are all known-safe to release.
    {
        reset();
        const auto never_ran = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf);
        assert(helper_called && !helper_runs_target);
        assert(!never_ran.bootstrap_started && !never_ran.pthread_create_ok);
        assert(never_ran.registers_restored && never_ran.detached);
        assert(maps.empty() && fds.empty());
        assert((closed == std::vector<int>{13, 12, 11, 10}));
    }
    // Contrast: once target execution began, nothing may be released.
    {
        reset();
        helper_runs_target = true;
        const auto ran = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf);
        assert(helper_called && !ran.bootstrap_started);
        assert(maps.size() == 4 && fds.size() == 4 && closed.empty());
        maps.clear();
        fds.clear();
    }
    // R17-6: completed-before-cancel mmap/socket still records ownership so cleanup releases it.
    for (int which : {1, 2, 3, 4}) {
        reset();
        cancel_after_mmap = which;
        const auto res = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf);
        assert(!res.bootstrap_started && !res.pthread_create_ok);
        assert(maps.empty() && fds.empty());
    }
    // Published ELF base/size ownership survives failed immediate cleanup so caller still unmaps it.
    {
        reset();
        cancel_after_mmap = 1;
        fail_munmap_once = true;
        const auto res = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf);
        assert(!res.elf_loaded && !res.bootstrap_started && res.registers_restored && res.detached);
        assert(maps.empty() && fds.empty() && munmap_cleanup_calls == 2);
    }
    // When registers are dirty after a completed ELF mmap, caller retains ownership and leaves target stopped.
    {
        reset();
        cancel_after_mmap = 1;
        dirty_after_mmap = true;
        const auto res = common_fps::ps5::inject_shellui_stable(42, elf, sizeof elf);
        assert(!res.elf_loaded && !res.registers_restored && !res.detached && res.target_left_stopped);
        assert(maps.size() == 1 && fds.empty() && munmap_cleanup_calls == 0);
        maps.clear();
    }
    for (int which : {1, 2}) {
        reset();
        cancel_after_socket = which;
        assert(!elfldr_payload_args_owned(42, &owned));
        assert(maps.empty() && fds.empty());
        assert(static_cast<int>(closed.size()) == which);
    }
    return 0;
}
