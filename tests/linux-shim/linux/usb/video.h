/* SHIM for a macOS syntax check of src/transport_linux.c only. Not a Linux header; never used for a real build.
 * Definitions copied verbatim (reduced) from the Linux kernel UAPI include/uapi/linux/usb/video.h,
 * torvalds/linux master at commit 36727e33dc6a (2026-12-07), fetched with gh api. */
#ifndef GUSGU_SHIM_LINUX_USB_VIDEO_H
#define GUSGU_SHIM_LINUX_USB_VIDEO_H

#include <linux/types.h>

/* A.2. Video Interface Subclass Codes */
#define UVC_SC_UNDEFINED				0x00
#define UVC_SC_VIDEOCONTROL				0x01
#define UVC_SC_VIDEOSTREAMING				0x02
#define UVC_SC_VIDEO_INTERFACE_COLLECTION		0x03

/* A.8. Video Class-Specific Request Codes */
#define UVC_RC_UNDEFINED				0x00
#define UVC_SET_CUR					0x01
#define UVC_GET_CUR					0x81
#define UVC_GET_MIN					0x82
#define UVC_GET_MAX					0x83
#define UVC_GET_RES					0x84
#define UVC_GET_LEN					0x85
#define UVC_GET_INFO					0x86
#define UVC_GET_DEF					0x87

#endif
