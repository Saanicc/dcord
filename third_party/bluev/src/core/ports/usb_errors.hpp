// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstdint>

namespace bluev {
inline bool usbDeviceGone(int error)
{
    return error == ENXIO || error == ENODEV || error == EIO || error == EBADF;
}
inline bool usbRetryable(int error)
{
    return error == EBUSY || error == EAGAIN || error == EINTR;
}
// Bulk/interrupt failure requires both a long run and many errors. ISO errors
// never feed this policy: they must not take down the ACL session.
struct UsbErrorRun
{
    unsigned count = 0;
    std::uint64_t since = 0;
    bool failed(std::uint64_t now)
    {
        if (count++ == 0) since = now;
        return count >= 32 && now - since >= 2000;
    }
};
}
