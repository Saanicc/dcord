// SPDX-License-Identifier: AGPL-3.0-or-later
// Minimal FreeBSD amd64 register structs for host tests of shellui-loader.
#pragma once
#include <cstdint>

struct reg {
    std::int64_t r_r15, r_r14, r_r13, r_r12, r_r11, r_r10, r_r9, r_r8;
    std::int64_t r_rdi, r_rsi, r_rbp, r_rbx, r_rdx, r_rcx, r_rax;
    std::uint32_t r_trapno;
    std::uint16_t r_fs, r_gs;
    std::uint32_t r_err;
    std::uint16_t r_es, r_ds;
    std::int64_t r_rip, r_cs, r_rflags, r_rsp, r_ss;
};

struct fpreg {
    std::uint64_t fpr_env[4];
    std::uint8_t fpr_acc[8][16];
    std::uint8_t fpr_xacc[16][16];
    std::uint8_t fpr_spare[96];
};
