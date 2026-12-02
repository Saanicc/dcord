// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "../../../src/data_path_errors.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace overlay {
enum class LegacyLocks { clear, unavailable, busy };
inline LegacyLocks probe_legacy_locks()
{
    const char* paths[]={"/data/discord-overlay-poc/parent.lock","/data/discord-overlay-poc/worker.lock"};
    for(const char* path:paths){
        errno=0;
        int fd=open(path,O_RDWR);
        // EINVAL is not a verified missing-name result for these locks. In particular,
        // never apply the special data_paths existence-probe exception to flock.
        if(fd<0){if(data_path_absent_error(errno))continue;return LegacyLocks::unavailable;}
        bool busy=flock(fd,LOCK_EX|LOCK_NB)!=0;
        close(fd);
        if(busy)return LegacyLocks::busy;
    }
    return LegacyLocks::clear;
}
} // namespace overlay
