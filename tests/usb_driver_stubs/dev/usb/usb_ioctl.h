// SPDX-License-Identifier: AGPL-3.0-or-later
// Host-only FreeBSD ugen ioctl definitions for usb_headset_driver.cpp.
#pragma once
#include "usb.h"

#define USB_DEVICE_PORT_PATH_MAX 32
#define USB_FS_MAX_BUFSIZE (1u << 25)
#define USB_FS_MAX_FRAMES (1u << 12)

#define USB_FS_FLAG_SINGLE_SHORT_OK 0x0001
#define USB_FS_FLAG_MULTI_SHORT_OK 0x0002
#define USB_FS_FLAG_FORCE_SHORT 0x0004

struct usb_ctl_request {
    void *ucr_data;
    std::uint16_t ucr_flags;
    std::uint16_t ucr_actlen;
    std::uint8_t ucr_addr;
    struct usb_device_request ucr_request;
};

struct usb_alt_interface {
    std::uint8_t uai_interface_index;
    std::uint8_t uai_alt_index;
};

struct usb_gen_descriptor {
    void *ugd_data;
    std::uint16_t ugd_lang_id;
    std::uint16_t ugd_maxlen;
    std::uint16_t ugd_actlen;
    std::uint16_t ugd_offset;
    std::uint8_t ugd_config_index;
    std::uint8_t ugd_string_index;
    std::uint8_t ugd_iface_index;
    std::uint8_t ugd_altif_index;
    std::uint8_t ugd_endpt_index;
    std::uint8_t ugd_report_type;
    std::uint8_t reserved[8];
};

struct usb_device_port_path {
    std::uint8_t udp_bus;
    std::uint8_t udp_index;
    std::uint8_t udp_port_level;
    std::uint8_t udp_port_no[USB_DEVICE_PORT_PATH_MAX];
};

struct usb_fs_start { std::uint8_t ep_index; };
struct usb_fs_stop { std::uint8_t ep_index; };
struct usb_fs_complete { std::uint8_t ep_index; };

struct usb_fs_endpoint {
    void **ppBuffer;
    std::uint32_t *pLength;
    std::uint32_t nFrames, aFrames;
    std::uint16_t flags, timeout, isoc_time_complete;
    int status;
};

struct usb_fs_init {
    struct usb_fs_endpoint *pEndpoints;
    std::uint8_t ep_index_max;
};

struct usb_fs_uninit { std::uint8_t dummy; };

struct usb_fs_open {
    std::uint32_t max_bufsize, max_frames;
    std::uint16_t max_packet_length;
    std::uint8_t dev_index, ep_index, ep_no;
};

struct usb_fs_close { std::uint8_t ep_index; };

#define USB_DEVICEENUMERATE 1001UL
#define USB_GET_CONFIG 1002UL
#define USB_SET_ALTINTERFACE 1003UL
#define USB_GET_DEVICE_DESC 1004UL
#define USB_GET_FULL_DESC 1005UL
#define USB_DO_REQUEST 1006UL
#define USB_IFACE_DRIVER_ACTIVE 1007UL
#define USB_IFACE_DRIVER_DETACH 1008UL
#define USB_GET_PLUGTIME 1009UL
#define USB_GET_DEV_PORT_PATH 1010UL
#define USB_FS_START 1011UL
#define USB_FS_STOP 1012UL
#define USB_FS_COMPLETE 1013UL
#define USB_FS_INIT 1014UL
#define USB_FS_UNINIT 1015UL
#define USB_FS_OPEN 1016UL
#define USB_FS_CLOSE 1017UL
