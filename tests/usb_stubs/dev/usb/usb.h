// Host-only USB descriptors used by the ioctl fake in bt_session.cpp.
#pragma once
#include <cstdint>
struct usb_device_request {
    std::uint8_t bmRequestType, bRequest;
    std::uint8_t wValue[2], wIndex[2], wLength[2];
};
#define UT_WRITE_CLASS_DEVICE 0x20
#define USETW(field, value) do { (field)[0] = (value) & 255; (field)[1] = (value) >> 8; } while (0)
