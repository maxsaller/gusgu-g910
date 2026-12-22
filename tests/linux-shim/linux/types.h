/* SHIM for a macOS syntax check of src/transport_linux.c only. Not a Linux header; never used for a real build.
 * Mirrors the kernel UAPI names of include/uapi/linux/types.h (__u8/__u16/__u32, __user). */
#ifndef GUSGU_SHIM_LINUX_TYPES_H
#define GUSGU_SHIM_LINUX_TYPES_H
#include <stdint.h>
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
#define __user
#endif
