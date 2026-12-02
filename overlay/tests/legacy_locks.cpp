// SPDX-License-Identifier: AGPL-3.0-or-later
#include <cassert>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
static int open_error, lock_error, opens, locks, closes, absent_at;
static int fake_open(const char* path,int flags)
{
    assert(flags==O_RDWR);
    assert(!strcmp(path,opens==0?"/data/discord-overlay-poc/parent.lock":"/data/discord-overlay-poc/worker.lock"));
    int at=opens++;
    if(open_error && at==absent_at){errno=open_error;return -1;}
    return 42;
}
static int fake_flock(int fd,int flags)
{
    assert(fd==42&&flags==(LOCK_EX|LOCK_NB));++locks;
    errno=lock_error;return lock_error?-1:0;
}
static int fake_close(int fd){assert(fd==42);++closes;return 0;}
#define open fake_open
#define flock fake_flock
#define close fake_close
#include "../src/core/legacy_locks.hpp"
#undef open
#undef flock
#undef close
int main()
{
    using overlay::LegacyLocks;
    for(int at:{0,1})for(int error:{ENOENT,EPERM,EACCES,EIO,EINVAL,0}){
        opens=locks=closes=0;open_error=error;lock_error=0;absent_at=at;
        const bool absent=error==ENOENT||error==EPERM;
        assert(overlay::probe_legacy_locks()==(absent||!error?LegacyLocks::clear:LegacyLocks::unavailable));
        assert(locks==closes);
        if(absent)assert(opens==2&&locks==1);
    }
    for(int error:{EWOULDBLOCK,EPERM,EINVAL,EIO}){
        opens=locks=closes=0;open_error=0;lock_error=error;
        assert(overlay::probe_legacy_locks()==LegacyLocks::busy);
        assert(opens==1&&locks==1&&closes==1);
    }
}
