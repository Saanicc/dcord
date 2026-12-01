// Host-only ABI substitute. Production is separately checked with PS5 SDK headers.
#pragma once
#include "usb.h"
struct usb_fs_endpoint {
    void** ppBuffer;
    std::uint32_t* pLength;
    std::uint32_t nFrames, aFrames, flags, timeout, status;
};
struct usb_fs_init { usb_fs_endpoint* pEndpoints; std::uint8_t ep_index_max; };
struct usb_fs_open {
    std::uint32_t max_bufsize, max_frames, max_packet_length;
    std::uint8_t ep_index, ep_no;
};
struct usb_alt_interface { std::uint8_t uai_interface_index, uai_alt_index; };
struct usb_ctl_request { usb_device_request ucr_request; void* ucr_data; };
#define USB_FS_FLAG_SINGLE_SHORT_OK 1
#define USB_FS_FLAG_FORCE_SHORT 2
#define USB_FS_FLAG_MULTI_SHORT_OK 4
#define USB_SET_ALTINTERFACE 101UL
#define USB_FS_INIT 102UL
#define USB_FS_OPEN 103UL
#define USB_FS_START 104UL
#define USB_FS_STOP 105UL
#define USB_FS_UNINIT 106UL
#define USB_FS_COMPLETE 107UL
#define USB_DO_REQUEST 108UL
