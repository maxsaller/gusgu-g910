/* SHIM for a macOS syntax check of src/transport_linux.c only. Not a Linux header; never used for a real build.
 * Definitions copied verbatim (reduced) from the Linux kernel UAPI include/uapi/linux/videodev2.h,
 * torvalds/linux master at commit 36727e33dc6a (2026-12-07), fetched with curl from raw.githubusercontent.com. */
#ifndef GUSGU_SHIM_LINUX_VIDEODEV2_H
#define GUSGU_SHIM_LINUX_VIDEODEV2_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct v4l2_capability {
	__u8	driver[16];
	__u8	card[32];
	__u8	bus_info[32];
	__u32   version;
	__u32	capabilities;
	__u32	device_caps;
	__u32	reserved[3];
};

/* Values for 'capabilities' field */
#define V4L2_CAP_VIDEO_CAPTURE		0x00000001  /* Is a video capture device */
#define V4L2_CAP_DEVICE_CAPS            0x80000000  /* sets device capabilities field */

#define VIDIOC_QUERYCAP		 _IOR('V',  0, struct v4l2_capability)

#endif
