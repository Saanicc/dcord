// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-only USB descriptor definitions for ds5_usb.c.
#pragma once
#include <stdint.h>

#define USB_EP_MAX 128

struct usb_device_request {
    uint8_t bmRequestType, bRequest;
    uint8_t wValue[2], wIndex[2], wLength[2];
};

struct usb_device_descriptor {
    uint8_t bLength, bDescriptorType;
    uint8_t bcdUSB[2];
    uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize;
    uint8_t idVendor[2], idProduct[2], bcdDevice[2];
    uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
};

#define USETW(field, value) do { \
    (field)[0] = (uint8_t)((value) & 0xffu); \
    (field)[1] = (uint8_t)(((value) >> 8) & 0xffu); \
} while (0)
#define UGETW(field) (uint16_t)((field)[0] | ((uint16_t)((field)[1]) << 8))
