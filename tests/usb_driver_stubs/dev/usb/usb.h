// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-only USB descriptor definitions for usb_headset_driver.cpp.
#pragma once
#include <cstdint>

#define USB_EP_MAX 128

struct usb_device_request {
    std::uint8_t bmRequestType, bRequest;
    std::uint8_t wValue[2], wIndex[2], wLength[2];
};

struct usb_device_descriptor {
    std::uint8_t bLength, bDescriptorType;
    std::uint8_t bcdUSB[2];
    std::uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize;
    std::uint8_t idVendor[2], idProduct[2], bcdDevice[2];
    std::uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
};

#define USETW(field, value) do { \
    (field)[0] = static_cast<std::uint8_t>((value) & 0xffu); \
    (field)[1] = static_cast<std::uint8_t>(((value) >> 8) & 0xffu); \
} while (0)
#define UGETW(field) static_cast<std::uint16_t>((field)[0] | (static_cast<std::uint16_t>((field)[1]) << 8))
