/* SHIM for a macOS syntax check of src/transport_linux.c only. Not a Linux header.
 * macOS's <sys/ioccom.h> provides _IOR/_IOWR with the same call syntax as Linux's <linux/ioctl.h>; the resulting
 * NUMBERS differ from Linux's, which does not matter for -fsyntax-only. */
#ifndef GUSGU_SHIM_LINUX_IOCTL_H
#define GUSGU_SHIM_LINUX_IOCTL_H
#include <sys/ioccom.h>
#endif
