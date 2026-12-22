/* SHIM for a macOS syntax check of src/transport_linux.c only. Not a Linux header; never used for a real build.
 * Definitions copied verbatim (reduced to what transport_linux.c uses) from the Linux kernel UAPI
 * include/uapi/linux/uvcvideo.h, torvalds/linux master at commit 36727e33dc6a (2026-12-07), fetched with gh api.
 * Layout on 64-bit Linux: unit @0, selector @1, query @2, size @4, data @8, sizeof 16; so
 * UVCIOC_CTRL_QUERY = _IOWR('u', 0x21, 16 bytes) = 0xc0107521 on x86-64 / arm64 (Linux ioctl encoding). */
#ifndef GUSGU_SHIM_LINUX_UVCVIDEO_H
#define GUSGU_SHIM_LINUX_UVCVIDEO_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct uvc_xu_control_query {
	__u8 unit;
	__u8 selector;
	__u8 query;		/* Video Class-Specific Request Code, */
				/* defined in linux/usb/video.h A.8.  */
	__u16 size;
	__u8 __user *data;
};

#define UVCIOC_CTRL_QUERY	_IOWR('u', 0x21, struct uvc_xu_control_query)

#endif
