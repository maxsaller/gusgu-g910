/* transport_linux.c - Linux backend: uvcvideo's UVCIOC_CTRL_QUERY on the capture node, stream state from sysfs.
 *
 * STATUS: compiled and unit/sim-tested on a Raspberry Pi 400 (Debian 13, kernel 6.18.65+rpt-rpi-v8, gcc 14.2, 0 warnings
 * from this file) with the simulation backend, and confirmed on the real camera there on 2026-12-20 (status, cold/warm PWM and bright,
 * off, the stream round trip, init-blocks). Its design was taken from the kernel source of that kernel line (raspberrypi/linux rpi-6.18.y: drivers/media/usb/uvc/uvc_v4l2.c,
 * uvc_ctrl.c, uvc_video.c, uvc_status.c, uvc_driver.c, drivers/media/v4l2-core/v4l2-dev.c); see
 * docs/g910-reference.md (Linux). Notes below marked UNTESTED were written before the device runs and may be stale.
 *
 * Discovery: opts->linux_device if given (a /dev/videoN node, resolved with realpath so by-id symlinks work), else every
 * /sys/class/video4linux/video* in node-number order. A node is ours if its device's parent USB device has idVendor 1bcf
 * and idProduct 2cb4 (sysfs). uvcvideo registers the capture node first and the metadata node second, both on the same
 * USB interface, so the sysfs attribute "index" is 0 for the capture node and 1 for the metadata node (v4l2-dev.c
 * get_index()); only the node with index 0 is ever opened. The metadata node is never opened (an ioctl there would be
 * ENOTTY anyway: it has no vidioc_default). The capture node is opened O_RDWR | O_NONBLOCK | O_CLOEXEC; open runs
 * uvc_v4l2_open(), which only allocates a file handle: no runtime resume, no USB traffic, no status URB. Then VIDIOC_QUERYCAP
 * (not one of the ioctls that resume the device: the "need to turn on the camera" list in uvc_v4l2_unlocked_ioctl does
 * not contain it) confirms driver "uvcvideo" and V4L2_CAP_VIDEO_CAPTURE in device_caps; anything else (or a failing
 * QUERYCAP) refuses the node. With GUSGU_OPEN_MONITOR nothing under /dev is opened at all (sysfs only).
 *
 * Requests: only unit 4 (the vendor extension unit), through ioctl(fd, UVCIOC_CTRL_QUERY, struct uvc_xu_control_query
 * {unit, selector, query = the UVC request code, size, data}). Success 0, failure -errno. Units 1/2 (standard controls)
 * return -EOPNOTSUPP (V4L2 owns them on Linux; camera.c refuses earlier); unit 3 and anything else too. The library's
 * request policy and stream gate sit above this and are the same as on macOS. No retries, no probing, nothing sent
 * that the core did not ask for (but see "kernel-side traffic" below: the kernel adds some requests of its own).
 *
 * What the kernel does inside one UVCIOC_CTRL_QUERY (read from source):
 *  - uvc_v4l2_unlocked_ioctl() takes a runtime-PM reference for it (uvc_pm_get(): usb_autopm_get_interface() = resume the
 *    USB device if it is suspended, then uvc_status_get() = submit the status-interrupt URB on EP 0x87 for the duration)
 *    and drops it after (uvc_pm_put()): the device may then autosuspend again after power/autosuspend_delay_ms (2000 ms
 *    here). An open but idle fd keeps nothing resumed. So the first request after an idle period includes a USB resume;
 *    that is what tp_req.resumed reports.
 *  - uvc_xu_ctrl_query() finds the entity (extension unit with that id in this video chain, else -ENOENT) and the control
 *    (bit selector-1 must be set in the unit's bmControls, else -ENOENT). The first time a control is used since the driver
 *    bound (and on every later fd too: the state lives in the device, not in the fd), uvc_ctrl_init_xu_ctrl() sends
 *    GET_LEN (2 bytes) and GET_INFO (1 byte) to that selector itself (failure -> -ENOENT). Then it checks the user size:
 *    GET_LEN needs size 2, GET_INFO size 1, everything else the control's GET_LEN value (else -ENOBUFS); GET_CUR/MIN/MAX/
 *    DEF/RES/SET_CUR need the matching GET_INFO capability flag (GET_MIN/MAX/RES/DEF are assumed set, GET_CUR/SET_CUR come
 *    from GET_INFO; else -EBADRQC); any other request code is -EINVAL; copy_from/to_user failures are -EFAULT. So a
 *    library GET_LEN as the very first request on a selector reaches the camera as GET_LEN, GET_INFO, GET_LEN.
 *  - uvc_query_ctrl(): usb_control_msg() with a fixed 5000 ms timeout (UVC_CTRL_CONTROL_TIMEOUT; the gusgu
 *    GUSGU_REQUEST_TIMEOUT_MS cannot be passed through and is ignored here). A short IN transfer is zero-filled and
 *    treated as success. After a STALL (-EPIPE) the kernel sends one more request of its own, GET_CUR of the
 *    VideoControl request-error-code control (unit 0, interface 0), and maps the code: 1 -> -EBUSY, 2 -> -EACCES, 3 ->
 *    -EREMOTE, 4 -> -ERANGE, 5/6/7 -> -EIO, 8 -> -EINVAL, 0/other -> -EPIPE. Other USB errors pass through
 *    (-ETIMEDOUT after 5 s, -EPROTO, -EILSEQ, -ENODEV, -ESHUTDOWN, -EOVERFLOW ...).
 *  - XU controls never get a V4L2 mapping for this camera (no GUID match), so uvc_ctrl_set() never marks them modified and
 *    uvc_ctrl_restore_values() (reset-resume only) never writes them.
 *
 * Gone: a stale fd (the USB device was unplugged or re-enumerated; the node was unregistered) makes every ioctl return
 * -ENODEV straight from v4l2_ioctl(), before any USB access. A request in flight at the moment of unplug fails with the
 * USB core's status: -ENODEV (device already NOTATTACHED when submitted) or -ESHUTDOWN (endpoint disabled) are mapped to
 * tp_req.gone = 1. Other unplug-time statuses (-EPROTO, -EILSEQ, -ETIMEDOUT, -EACCES from a PM race) are NOT classified
 * as gone: they stay ordinary failures, and the next request then returns -ENODEV. A timeout is never "gone".
 *
 * Resumed: tp_req.resumed = 1 when /sys/.../<usb device>/power/runtime_status, read just before the ioctl, is anything
 * other than "active" ("suspended", "resuming", "suspending"). Reading it does not wake the device. If it cannot be read
 * the field stays 0 and one line is logged (once per handle).
 *
 * Stream state: the USB device directory in sysfs is found from the video node; its child directories named
 * "<bus-port>:<config>.<n>" with bInterfaceClass 0e and bInterfaceSubClass 02 are the VideoStreaming interface(s). Each
 * one's bAlternateSetting is read (the sysfs text is e.g. " 0" with a leading space when idle and "11" while streaming;
 * strtol takes both): any non-zero = running (decisive even if another file could not be read); all zero = idle; any
 * read/parse error, no VideoStreaming interface, or a vanished device = unknown (fail closed). Source "sysfs"; why names the
 * file and the value. No USB traffic (the attribute is read from the kernel's copy of the descriptor; a suspended device is
 * not woken).
 *
 * LIMITS (UNTESTED unless said otherwise):
 *  - bAlternateSetting reflects any process's stream through uvcvideo (the alternate setting is a property of the USB
 *    interface), unlike CoreMediaIO's per-process view. It says nothing about a stream that is set up but not yet started
 *    (format chosen / buffers requested, no STREAMON yet): it is stricter-only evidence of "running", like the macOS
 *    registry property, never proof of "idle" for such an application. A user-space USB driver (libusb) is invisible.
 *  - Application rule: the application that owns the stream stops it (VIDIOC_STREAMOFF), the library's settle period
 *    passes, the light is applied, then streaming starts again. Never apply the light while streaming; the firmware's
 *    stream-stop routine also switches the light off (see gusgu.h).
 *  - UVCIOC_CTRL_QUERY needs the node opened read-write; permissions (video group / root) vary.
 *  - UNTESTED on the device: how long the first request after a runtime resume takes (the core allows a resumed GET up to
 *    GUSGU__RESUME_ALLOW_MS), what the kernel's own GET_LEN/GET_INFO on first use cost, and whether the camera answers
 *    GET_INFO for selectors 2 and 3 as on macOS.
 *  - 32-bit userland on a 64-bit kernel needs the compat ioctl (UVCIOC_CTRL_QUERY32 exists in uvc_v4l2.c); not exercised.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <linux/uvcvideo.h>
#include <linux/usb/video.h>
#include <linux/videodev2.h>
#include "internal.h"

#define VID_STR "1bcf"
#define PID_STR "2cb4"
#define USB_CC_VIDEO 0x0e        /* bInterfaceClass of UVC interfaces (USB_CLASS_VIDEO) */
#define MAXNODES 32
#define NODENAME 16              /* "video" + up to 3 digits + NUL; longer names are skipped */
#define SYSPATH (PATH_MAX + NAME_MAX + 64)

_Static_assert(GUSGU__SET_CUR == UVC_SET_CUR && GUSGU__GET_CUR == UVC_GET_CUR && GUSGU__GET_MIN == UVC_GET_MIN &&
               GUSGU__GET_MAX == UVC_GET_MAX && GUSGU__GET_RES == UVC_GET_RES && GUSGU__GET_LEN == UVC_GET_LEN &&
               GUSGU__GET_INFO == UVC_GET_INFO && GUSGU__GET_DEF == UVC_GET_DEF, "request codes must match the UVC codes");

typedef struct lin {
    gusgu_log_fn log; void *log_ctx;
    int monitor;
    int fd;                          /* -1 in monitor mode */
    int rt_warned;                   /* the "cannot read runtime_status" line was logged */
    char usbdev[PATH_MAX];           /* sysfs directory of the USB device, e.g. /sys/devices/.../usb1/1-1/1-1.2 */
} lin;

#define LOG(s, ...) gusgu__logf((s)->log, (s)->log_ctx, __VA_ARGS__)

/* Read a small sysfs attribute into buf (trailing whitespace trimmed; a leading space is kept). 0 ok, -1 error. */
static int read_attr(const char *dir, const char *name, char *buf, size_t n) {
    char path[SYSPATH];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(buf, (int)n, f)) { fclose(f); return -1; }
    fclose(f);
    size_t L = strlen(buf);
    while (L && (buf[L - 1] == '\n' || buf[L - 1] == ' ' || buf[L - 1] == '\r' || buf[L - 1] == '\t')) buf[--L] = 0;
    return 0;
}

/* The USB device directory of /sys/class/video4linux/<name>, if that is a 1bcf:2cb4 device. 0 ok, -1 not ours / error. */
static int node_usbdev(const char *name, char *usbdev, size_t n) {
    char link[PATH_MAX], real[PATH_MAX], v[32], p[32];
    snprintf(link, sizeof link, "/sys/class/video4linux/%.*s/device/..", NODENAME - 1, name);   /* device = the USB interface; .. = the USB device */
    if (!realpath(link, real)) return -1;
    if (read_attr(real, "idVendor", v, sizeof v) || read_attr(real, "idProduct", p, sizeof p)) return -1;
    if (strcasecmp(v, VID_STR) || strcasecmp(p, PID_STR)) return -1;
    return snprintf(usbdev, n, "%s", real) < (int)n ? 0 : -1;
}

/* sysfs "index" of the node: 0 = the capture node, 1 = the metadata node (see the header comment). -1 = unreadable. */
static int node_index(const char *name) {
    char dir[64], v[16], *end;
    snprintf(dir, sizeof dir, "/sys/class/video4linux/%.*s", NODENAME - 1, name);
    if (read_attr(dir, "index", v, sizeof v) || !v[0]) return -1;
    long x = strtol(v, &end, 10);
    return (*end || x < 0 || x > 1000) ? -1 : (int)x;
}

static int node_number(const char *name) {   /* "video12" -> 12, else -1 */
    if (strncmp(name, "video", 5) || !name[5]) return -1;
    char *end; long v = strtol(name + 5, &end, 10);
    return (*end || v < 0 || v > 255) ? -1 : (int)v;
}

/* Is fd a uvcvideo node with video capture (device_caps, else capabilities)? 1 yes, 0 no, -1 could not tell. */
static int is_uvc_capture(int fd) {
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) return -1;
    if (strncmp((const char *)cap.driver, "uvcvideo", sizeof cap.driver) != 0) return 0;
    unsigned caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    return (caps & V4L2_CAP_VIDEO_CAPTURE) != 0;
}

static int lin_open(void **state, const gusgu_tp_env *env, gusgu_device_info *info, char *err, size_t errlen) {
    lin *s = calloc(1, sizeof *s);
    if (!s) { snprintf(err, errlen, "linux: out of memory"); return GUSGU_E_INTERNAL; }
    s->log = env->log; s->log_ctx = env->log_ctx;
    s->monitor = (env->flags & GUSGU_OPEN_MONITOR) != 0;
    s->fd = -1;

    char names[MAXNODES][NODENAME];
    int nn = 0;
    const char *want = env->opts->linux_device;
    int forced = want && *want;
    if (forced) {
        char real[PATH_MAX];
        if (!realpath(want, real)) { snprintf(err, errlen, "%.200s: %s", want, strerror(errno)); free(s); return GUSGU_E_NOT_FOUND; }
        const char *base = strrchr(real, '/');
        base = base ? base + 1 : real;
        if (node_number(base) < 0 || strlen(base) >= NODENAME) {
            snprintf(err, errlen, "%.200s is not a /dev/videoN node", want); free(s); return GUSGU_E_INVALID;
        }
        snprintf(names[nn++], NODENAME, "%.*s", NODENAME - 1, base);
    } else {
        DIR *d = opendir("/sys/class/video4linux");
        if (!d) { snprintf(err, errlen, "cannot read /sys/class/video4linux: %s", strerror(errno)); free(s); return GUSGU_E_NOT_FOUND; }
        struct dirent *e;
        while ((e = readdir(d)) && nn < MAXNODES) {
            if (node_number(e->d_name) < 0 || strlen(e->d_name) >= NODENAME) continue;
            snprintf(names[nn++], NODENAME, "%.*s", NODENAME - 1, e->d_name);
        }
        closedir(d);
        for (int i = 1; i < nn; i++)   /* by node number */
            for (int j = i; j > 0 && node_number(names[j - 1]) > node_number(names[j]); j--) {
                char t[NODENAME]; memcpy(t, names[j], sizeof t); memcpy(names[j], names[j - 1], sizeof t); memcpy(names[j - 1], t, sizeof t);
            }
    }

    /* Choose the capture node (sysfs index 0) of a 1bcf:2cb4 device, without opening anything. */
    int chosen = -1, ours = 0, other_idx = -1;
    char usbdev[PATH_MAX] = "";
    for (int i = 0; i < nn && chosen < 0; i++) {
        if (node_usbdev(names[i], usbdev, sizeof usbdev)) continue;
        ours++;
        int idx = node_index(names[i]);
        if (idx == 0) chosen = i;
        else { other_idx = idx; LOG(s, "linux: %s is a 1bcf:2cb4 node with sysfs index %d (not the capture node); not opened", names[i], idx); }
    }
    if (chosen < 0) {
        if (forced && ours)
            snprintf(err, errlen, "%.200s is not the capture node of the camera (sysfs index %d; the capture node has index 0)", want, other_idx);
        else if (forced)
            snprintf(err, errlen, "%.200s is not a 1bcf:2cb4 video node", want);
        else
            snprintf(err, errlen, "no 1bcf:2cb4 camera capture node found in /sys/class/video4linux");
        free(s);
        return GUSGU_E_NOT_FOUND;
    }

    int fd = -1;
    if (!s->monitor) {
        char dev[64]; snprintf(dev, sizeof dev, "/dev/%.*s", NODENAME - 1, names[chosen]);
        fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            snprintf(err, errlen, "cannot open %s: %s%s", dev, strerror(errno),
                     errno == EACCES || errno == EPERM ? " (the user needs access to the video node, e.g. the video group)" : "");
            free(s);
            return GUSGU_E_NOT_FOUND;
        }
        if (is_uvc_capture(fd) != 1) {   /* fail closed: also when QUERYCAP itself failed */
            snprintf(err, errlen, "%s is not a uvcvideo video-capture node (VIDIOC_QUERYCAP)", dev);
            close(fd); free(s);
            return GUSGU_E_NOT_FOUND;
        }
    }
    s->fd = fd;
    snprintf(s->usbdev, sizeof s->usbdev, "%s", usbdev);

    memset(info, 0, sizeof *info);
    snprintf(info->backend, sizeof info->backend, "linux");
    info->sim = 0; info->vid = 0x1bcf; info->pid = 0x2cb4;
    info->location_id = -1; info->session_id = -1;
    snprintf(info->path, sizeof info->path, "/dev/%.*s %.200s", NODENAME - 1, names[chosen], s->usbdev);
    snprintf(info->stream_source, sizeof info->stream_source, "sysfs");
    LOG(s, "linux: %s (%s)", s->monitor ? "monitor (sysfs only)" : info->path, s->usbdev);
    *state = s;
    return GUSGU_OK;
}

static void lin_close(void *st) {
    lin *s = st;
    if (!s) return;
    if (s->fd >= 0) close(s->fd);
    free(s);
}

/* 1 if the USB device is not runtime-active right now (the request will include a resume), 0 if active or unknown. */
static int device_not_active(lin *s) {
    char b[32];
    if (read_attr(s->usbdev, "power/runtime_status", b, sizeof b)) {
        if (!s->rt_warned) { s->rt_warned = 1; LOG(s, "linux: cannot read %.200s/power/runtime_status: %s (resumed stays 0)", s->usbdev, strerror(errno)); }
        return 0;
    }
    return strcmp(b, "active") != 0;
}

static int lin_request(void *st, gusgu_tp_req *r) {
    lin *s = st;
    r->gone = 0; r->resumed = 0;
    if (s->fd < 0) return -EBADF;                       /* MONITOR never sends */
    if (r->unit != GUSGU__XU4) return -EOPNOTSUPP;      /* units 1/2 belong to V4L2 here; 3 is never sent */
    struct uvc_xu_control_query q;
    memset(&q, 0, sizeof q);
    q.unit = r->unit;
    q.selector = r->selector;
    q.query = r->request;                               /* the UVC request code itself (UVC_SET_CUR ... UVC_GET_DEF) */
    q.size = r->len;
    q.data = r->data;
    r->resumed = device_not_active(s);                  /* sysfs only; does not wake the device */
    if (ioctl(s->fd, UVCIOC_CTRL_QUERY, &q) < 0) {
        int rc = errno ? -errno : -EIO;
        if (rc == -ENODEV || rc == -ESHUTDOWN) r->gone = 1;
        return rc;
    }
    return 0;
}

/* ---------------------------------------------------------------- stream state ---- */
static int lin_stream_query(void *st, gusgu_stream_info *out) {
    lin *s = st;
    double t0 = gusgu__mono_ms();
    out->state = GUSGU_STREAM_UNKNOWN;
    snprintf(out->source, sizeof out->source, "sysfs");
    snprintf(out->why, sizeof out->why, "sysfs: no VideoStreaming interface found");

    char base[NAME_MAX + 1];
    const char *slash = strrchr(s->usbdev, '/');
    snprintf(base, sizeof base, "%.*s", NAME_MAX, slash ? slash + 1 : s->usbdev);
    size_t bl = strlen(base);
    DIR *d = opendir(s->usbdev);
    if (!d) {
        snprintf(out->why, sizeof out->why, "sysfs: cannot read %.100s: %s", s->usbdev, strerror(errno));
        out->query_ms = gusgu__mono_ms() - t0;
        return out->state;
    }
    int nvs = 0, nerr = 0, nonzero = 0;
    char first_ok[SYSPATH] = "", bad[SYSPATH] = "";
    int first_val = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, base, bl) || e->d_name[bl] != ':') continue;   /* "<bus-port>:<cfg>.<n>" interfaces only */
        char dir[PATH_MAX + NAME_MAX + 2], cls[16], sub[16], alt[16];
        if (snprintf(dir, sizeof dir, "%s/%s", s->usbdev, e->d_name) >= (int)sizeof dir) continue;
        if (read_attr(dir, "bInterfaceClass", cls, sizeof cls) || read_attr(dir, "bInterfaceSubClass", sub, sizeof sub)) continue;
        char *c1, *c2;
        long cc = strtol(cls, &c1, 16), sc = strtol(sub, &c2, 16);
        if (*c1 || *c2 || cc != USB_CC_VIDEO || sc != UVC_SC_VIDEOSTREAMING) continue;
        nvs++;
        char path[SYSPATH];
        snprintf(path, sizeof path, "%.*s/bAlternateSetting", PATH_MAX + NAME_MAX + 1, dir);
        char *end;
        long v;
        if (read_attr(dir, "bAlternateSetting", alt, sizeof alt) || !alt[0] || (v = strtol(alt, &end, 10), *end) || v < 0) {
            nerr++;
            if (!bad[0]) snprintf(bad, sizeof bad, "%s", path);
            continue;
        }
        if (v != 0 && !nonzero) { nonzero = 1; snprintf(first_ok, sizeof first_ok, "%s", path); first_val = (int)v; }
        else if (!first_ok[0]) { snprintf(first_ok, sizeof first_ok, "%s", path); first_val = (int)v; }
    }
    closedir(d);
    if (nonzero) {   /* a running stream is decisive, whatever else could not be read */
        out->state = GUSGU_STREAM_RUNNING;
        snprintf(out->why, sizeof out->why, "sysfs: %.120s=%d", first_ok, first_val);
    } else if (nerr) {
        snprintf(out->why, sizeof out->why, "sysfs: cannot read/parse %.120s", bad);
    } else if (nvs) {
        out->state = GUSGU_STREAM_IDLE;
        snprintf(out->why, sizeof out->why, "sysfs: %.110s=0 (%d VideoStreaming interface%s)", first_ok, nvs, nvs == 1 ? "" : "s");
    }
    out->query_ms = gusgu__mono_ms() - t0;
    return out->state;
}

const gusgu_transport_ops gusgu__tp_linux = {
    "linux", lin_open, lin_close, lin_request, lin_stream_query, NULL, NULL, NULL
};
