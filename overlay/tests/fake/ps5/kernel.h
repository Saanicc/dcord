#pragma once
#include <stdint.h>
#include <sys/types.h>
uint64_t kernel_get_ucred_authid(pid_t pid);
int kernel_set_ucred_authid(pid_t pid, uint64_t auth);
int kernel_mprotect(pid_t pid, intptr_t addr, size_t len, int prot);
int kernel_overlap_sockets(pid_t pid, int master, int victim);
intptr_t kernel_get_proc_file(pid_t pid, int fd);
#define KERNEL_ADDRESS_DATA_BASE ((intptr_t)0xffff800000000000ULL)
