/* transport.h - PRIVATE (not installed). The contract between the core (src/core.c) and the backends
 * (src/transport_macos.c, src/transport_linux.c, src/transport_sim.c).
 *
 * A backend knows how to find/identify the camera, send ONE class-specific control request to the VideoControl
 * interface, and answer "is a video stream running" WITHOUT any USB traffic. It knows nothing about the light, the
 * write table, the stream gate or the settle period: the core calls request() only after its request policy and its
 * stream gate have both said yes, and it is the only caller. Backends must never send a request on their own (no
 * probing at open, no GET_LEN, nothing).
 */
#ifndef GUSGU_TRANSPORT_H
#define GUSGU_TRANSPORT_H

#include "gusgu.h"

/* UVC class-specific request codes (bRequest). Direction: 0x01 is OUT (host to device), 0x81..0x87 are IN. */
enum {
    GUSGU__SET_CUR = 0x01, GUSGU__GET_CUR = 0x81, GUSGU__GET_MIN = 0x82, GUSGU__GET_MAX = 0x83,
    GUSGU__GET_RES = 0x84, GUSGU__GET_LEN = 0x85, GUSGU__GET_INFO = 0x86, GUSGU__GET_DEF = 0x87
};

/* Private status codes of the core (not backend values; chosen so they never collide with IOReturn or -errno). */
#define GUSGU__RC_GATE   ((int)0xe3ff0002)   /* the stream gate refused: nothing sent, NOT a USB failure */
#define GUSGU__RC_POLICY ((int)0xe3ff0003)   /* the request policy refused: nothing sent (library bug guard) */

typedef struct gusgu_tp_req {
    uint8_t unit;           /* entity id: 1 CT, 2 PU, 4 XU4 (3 = XU3 is never passed) */
    uint8_t selector;
    uint8_t request;        /* GUSGU__SET_CUR / GUSGU__GET_* */
    uint16_t len;           /* wLength */
    uint8_t *data;          /* len bytes: in for SET_CUR, out for GET_* */
    unsigned timeout_ms;    /* GUSGU_REQUEST_TIMEOUT_MS (macOS noData/completion timeout; sim: delay >= this = timeout) */
    /* For the sim's request audit only (the core fills them, real backends ignore them): */
    const char *gate_state; /* the gate's latest stream state: "idle", "running", "unknown", "none" */
    double gate_mono_ms;    /* gusgu__mono_ms() of the gate's latest OS query */
    /* Out (the core zeroes the struct before the call; the backend sets them on return): */
    int gone;               /* 1 = this failure means the camera is gone or was re-enumerated: this handle can never reach
                             * it again. Only together with a non-zero return. macOS and sim: kIOReturnNoDevice
                             * (0xe00002c0) or kIOReturnNotAttached (0xe00002d9); Linux: -ENODEV (unregistered video
                             * device / removed USB device) or -ESHUTDOWN. Never set for a timeout, a stall or "not
                             * responding": those stay ordinary request failures (the hang path). */
    int resumed;            /* 1 = the device was not runtime-active just before this request, so the request's time
                             * includes a USB runtime resume (Linux: power/runtime_status of the USB device, read from
                             * sysfs just before the ioctl, was not "active"; sim: GUSGU_SIM_SUSPEND; macOS: always 0). */
} gusgu_tp_req;

typedef struct gusgu_tp_env {
    const gusgu_open_opts *opts;   /* never NULL */
    unsigned flags;                /* opts->flags (GUSGU_OPEN_MONITOR: stream queries only; request() is never called) */
    gusgu_log_fn log; void *log_ctx;   /* use gusgu__logf(env->log, env->log_ctx, ...) for diagnostics */
} gusgu_tp_env;

typedef struct gusgu_transport_ops {
    const char *name;   /* "macos", "linux", "sim" */
    /* Find the camera and prepare to send requests (MONITOR: prepare stream queries only). Sends NO control request.
     * Fills info (backend, sim, vid/pid, location/session ids, path, stream_source). Returns GUSGU_OK,
     * GUSGU_E_NOT_FOUND, GUSGU_E_INVALID (bad sim environment) or GUSGU_E_UNSUPPORTED; err gets one line. */
    int (*open)(void **state, const gusgu_tp_env *env, gusgu_device_info *info, char *err, size_t errlen);
    /* Release. Sim: save the emulated device file (GUSGU_SIM_DEVICE, "hung" or "ok") unless MONITOR. */
    void (*close)(void *state);
    /* Send exactly one control request to interface 0, entity r->unit. Returns 0 on success, else the backend status
     * (macOS / sim: the IOReturn as int, e.g. 0xe00002ed not responding, 0xe000404f stall, 0xe00002d6 timeout;
     * Linux: -errno). No retries. */
    int (*request)(void *state, gusgu_tp_req *r);
    /* "Is a video stream from this camera running anywhere on the host?" NEVER causes a USB request to the camera.
     * Fills out->state, source, why, query_ms only (the core fills the rest). Fail closed: any error, no match or an
     * ambiguous match -> GUSGU_STREAM_UNKNOWN. Returns out->state. */
    int (*stream_query)(void *state, gusgu_stream_info *out);
    /* Sim only (NULL elsewhere): fire stream-flip triggers ('q' gate check n, 'c' command n, 's' shutdown, 'f' failure
     * off, 'r' ramp step n, 'm' sample iteration n). */
    void (*hook)(void *state, char kind, long n);
    /* Sim only (NULL elsewhere): GUSGU_SIM_SETTLE_MS override of the settle period in ms, or < 0 if not set. */
    double (*settle_override_ms)(void *state);
    /* Sim only (NULL elsewhere): set the emulated PWM blocks as a button cycle to off leaves them. 0 ok. */
    int (*button_cycle)(void *state);
} gusgu_transport_ops;

extern const gusgu_transport_ops gusgu__tp_sim;
#if defined(__APPLE__)
extern const gusgu_transport_ops gusgu__tp_macos;
#endif
#if defined(__linux__)
extern const gusgu_transport_ops gusgu__tp_linux;
#endif

#endif /* GUSGU_TRANSPORT_H */
