/* core.c - libgusgu core: open/close, the device lock, the stream gate and THE request choke point.
 * Port of the prototype helper iokit_uvc.c (helper lightlab-5): dev_request(), the gate (stream_check, gate_open, settle_wait),
 * take_lock(). Every former global of the helper is a member of struct gusgu_dev (core.h); there is no mutable
 * file-scope state in the library.
 *
 * gusgu__request() is the ONLY caller of ops->request. In order: request policy (policy.c), the stream gate, the
 * transport, accounting and the slow limit. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include "core.h"

/* ------------------------------------------------------------------ names ---- */
const char *gusgu_version(void) { return GUSGU_VERSION_STRING; }

const char *gusgu_strerror(int err) {
    switch (err) {
    case GUSGU_OK: return "ok";
    case GUSGU_NOOP: return "already in that state";
    case GUSGU_E_INVALID: return "invalid argument";
    case GUSGU_E_REFUSED: return "refused: the light state does not allow this command";
    case GUSGU_E_COLD_BOOT: return "camera was power-cycled: run init-blocks, or tap the ring-light button through one full cycle back to off";
    case GUSGU_E_STREAMING: return "video running or its state unknown: nothing sent";
    case GUSGU_E_SETTLING: return "camera settling after video: retry shortly";
    case GUSGU_E_SLOW: return "a request was slow: command stopped, retry after a pause";
    case GUSGU_E_MISMATCH: return "register read-back mismatch: the failure off ran";
    case GUSGU_E_DEVICE_GONE: return "a control request failed or timed out (possible hang): failure off attempted, the camera probably needs an unplug/replug";
    case GUSGU_E_NOT_FOUND: return "camera not found or cannot be opened";
    case GUSGU_E_BUSY: return "another process holds the device lock";
    case GUSGU_E_UNSUPPORTED: return "not supported on this backend";
    case GUSGU_E_CANCELLED: return "cancelled";
    case GUSGU_E_INTERNAL: return "internal error: the request policy refused a request";
    case GUSGU_E_DISCONNECTED: return "camera unplugged or re-enumerated: this handle is dead; close it and open again (a replugged camera needs the button cycle first)";
    default: return "unknown error";
    }
}

const char *gusgu_stream_state_name(gusgu_stream_state s) {
    return s == GUSGU_STREAM_IDLE ? "idle" : s == GUSGU_STREAM_RUNNING ? "running" : "unknown";
}

/* ------------------------------------------------------------- accessors ---- */
const gusgu_device_info *gusgu_device(const gusgu_dev *d) { return &d->info; }
unsigned gusgu_flags(const gusgu_dev *d) { return d->flags; }
double gusgu_slow_limit_ms(const gusgu_dev *d) { return d->slow_ms; }
double gusgu_settle_ms(const gusgu_dev *d) { return d->settle_ms; }
int gusgu_min_duty(const gusgu_dev *d, gusgu_channel ch) {
    if (d->flags & GUSGU_OPEN_RAW_DUTY) return GUSGU_DUTY_MIN;
    return d->min_duty[ch == GUSGU_WARM ? 1 : 0];
}

void gusgu__hook(gusgu_dev *d, char kind, long n) { if (d->ops && d->ops->hook && d->tp) d->ops->hook(d->tp, kind, n); }

int gusgu__usb_err(const gusgu_dev *d) { return d->gone ? GUSGU_E_DISCONNECTED : GUSGU_E_DEVICE_GONE; }
const char *gusgu__usb_tag(const gusgu_dev *d) { return d->gone ? "gone: " : "usb-error: "; }

int gusgu__dead_result(gusgu_dev *d, gusgu_result *res) {
    res->ok = 0; res->usb = 1; res->gone = 1; res->refused = 0;
    res->err = GUSGU_E_DISCONNECTED;
    snprintf(res->error, sizeof res->error, "gone: the camera was unplugged or re-enumerated: this handle is dead, nothing sent (close it and open again)");
    res->req = d->rq;
    return GUSGU_E_DISCONNECTED;
}
void gusgu_sim_trigger(gusgu_dev *d, char kind, long n) { if (d) gusgu__hook(d, kind, n); }

void gusgu__step_set(gusgu_dev *d, const char *fmt, ...) {
    char t[100];
    va_list ap; va_start(ap, fmt); vsnprintf(t, sizeof t, fmt, ap); va_end(ap);
    snprintf(d->step, sizeof d->step, "%.30s: %s%.100s", d->step_cmd, d->in_failure_off ? "failure off: " : "", t);   /* 30 + 2 + 13 + 100 < 160 */
}

/* ----------------------------------------------------------- device lock ---- */
/* The default lock path on Linux: one fixed file for every process of the host, whoever runs it (a system service has
 * no XDG_RUNTIME_DIR, an SSH session has /run/user/<uid>: a per-session directory would not exclude the two).
 * <runlock>/gusgu-g910-xu4.lock if runlock is a directory this user may create files in (Debian / Raspberry Pi OS:
 * /run/lock, a tmpfs with mode 1777), else /tmp/gusgu-g910-xu4.lock. Returns 0 for the first, 1 for the fallback. */
int gusgu__linux_lock_path(char *out, size_t n, const char *runlock) {
    struct stat sb;
    if (runlock && *runlock && stat(runlock, &sb) == 0 && S_ISDIR(sb.st_mode) && access(runlock, W_OK | X_OK) == 0) {
        snprintf(out, n, "%s/" GUSGU__LOCK_NAME, runlock);
        return 0;
    }
    snprintf(out, n, "/tmp/" GUSGU__LOCK_NAME);
    return 1;
}

/* Open the lock file so that any local user can share it: an existing file is opened without O_CREAT (with
 * fs.protected_regular a sticky directory refuses O_CREAT on another user's file), read-only if it is not writable for
 * us (flock needs no write access); a missing one is created 0644. Returns the fd or -1 (errno set). */
int gusgu__lock_open(const char *p) {
    for (int tries = 0; tries < 3; tries++) {
        int fd = open(p, O_RDWR | O_CLOEXEC);
        if (fd >= 0) return fd;
        if (errno == EACCES || errno == EPERM) return open(p, O_RDONLY | O_CLOEXEC);
        if (errno != ENOENT) return -1;
        fd = open(p, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;   /* EEXIST: another process created it just now: open it as it is */
    }
    return -1;
}

/* Exclusive advisory lock for every handle that selects registers: two processes must never interleave address selects
 * and data writes. The kernel releases it when the process ends. GUSGU_LOCK overrides the path. Returns 0 locked,
 * -1 busy after wait_s, -2 unusable. */
static int take_lock(const gusgu_open_opts *o, double wait_s, int *fd_out, char *err, size_t errlen) {
    char path[1024];
    const char *p = gusgu__env("LOCK");
    if (!p) {
#if defined(__APPLE__)
        const char *h = getenv("HOME");
        snprintf(path, sizeof path, "%s/Library/Caches/" GUSGU__LOCK_NAME, h ? h : "");
#else
        if (gusgu__linux_lock_path(path, sizeof path, GUSGU__LINUX_LOCK_DIR))
            gusgu__logf(o->log, o->log_ctx, "lock: %s is not a writable directory: using %s", GUSGU__LINUX_LOCK_DIR, path);
#endif
        p = path;
    }
    int fd = gusgu__lock_open(p);
    if (fd < 0) {
        gusgu__logf(o->log, o->log_ctx, "lock: cannot open %s: %s", p, strerror(errno));
        snprintf(err, errlen, "device lock file unusable (%s: %s)", p, strerror(errno));
        return -2;
    }
    double end = gusgu__mono_ms() + wait_s * 1000.0;
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) { *fd_out = fd; return 0; }
        if (errno != EWOULDBLOCK) {
            gusgu__logf(o->log, o->log_ctx, "lock: flock %s: %s", p, strerror(errno));
            snprintf(err, errlen, "device lock file unusable (flock %s: %s)", p, strerror(errno));
            close(fd); return -2;
        }
        if (gusgu__mono_ms() >= end) {
            gusgu__logf(o->log, o->log_ctx, "lock: %s is held by another process (helper running?)", p);
            snprintf(err, errlen, "another gusgu/lightlab process holds the device lock (%s)", p);
            close(fd); return -1;
        }
        gusgu__sleep_ms(50);
    }
}

/* ------------------------------------------------------------ open / close ---- */
void gusgu_open_opts_init(gusgu_open_opts *o) { memset(o, 0, sizeof *o); o->backend = GUSGU_BACKEND_AUTO; }

/* The state of a handle that was never used (d is zeroed). Shared by gusgu_open() and gusgu_reopen(). */
static void dev_init(gusgu_dev *d, const gusgu_open_opts *o, const gusgu_transport_ops *ops, double slow, const int mind[2]) {
    d->opts = *o;
    d->flags = o->flags;
    d->slow_ms = slow;
    d->min_duty[0] = mind[0]; d->min_duty[1] = mind[1];
    d->log = o->log; d->log_ctx = o->log_ctx;
    d->ops = ops;
    d->lock_fd = -1;
    d->wd_armed = 1;
    d->settle_ms = GUSGU_SETTLE_MS;
    d->idle_since = -1;
    d->gate_state_name = "none";
    d->gate_kind = GUSGU__GATE_OPEN;
    d->stream.state = GUSGU_STREAM_UNKNOWN;
    snprintf(d->stream.source, sizeof d->stream.source, "none");
    snprintf(d->stream.why, sizeof d->stream.why, "not checked yet");
    snprintf(d->step, sizeof d->step, "startup");
    snprintf(d->step_cmd, sizeof d->step_cmd, "startup");
}

/* Open the transport of d (its opts are d->opts: the transport env points at them). */
static int tp_open(gusgu_dev *d, char *err, size_t errlen) {
    gusgu_tp_env env;
    env.opts = &d->opts; env.flags = d->opts.flags; env.log = d->opts.log; env.log_ctx = d->opts.log_ctx;
    int rc = d->ops->open(&d->tp, &env, &d->info, err, errlen);
    if (rc) { d->tp = NULL; return rc; }
    if (d->ops->settle_override_ms) {
        double v = d->ops->settle_override_ms(d->tp);
        if (v >= 0) d->settle_ms = v;
    }
    return GUSGU_OK;
}

int gusgu_open(gusgu_dev **out, const gusgu_open_opts *o, char *err, size_t errlen) {
    char e0[256]; if (!err || !errlen) { err = e0; errlen = sizeof e0; }
    err[0] = 0;
    if (out) *out = NULL;
    if (!out || !o) { snprintf(err, errlen, "gusgu_open: NULL argument"); return GUSGU_E_INVALID; }
    double slow = o->slow_limit_ms == 0 ? GUSGU_SLOW_LIMIT_MS : o->slow_limit_ms;
    if (!(slow >= 20 && slow <= 1400)) { snprintf(err, errlen, "slow limit must be 20..1400 ms (got %g)", o->slow_limit_ms); return GUSGU_E_INVALID; }
    int mind[2];
    for (int i = 0; i < 2; i++) {
        mind[i] = o->min_duty[i] == 0 ? GUSGU_MIN_VISIBLE_DUTY : o->min_duty[i];
        if (mind[i] < 1 || mind[i] > 98) { snprintf(err, errlen, "min_duty must be 1..98 (got %d)", o->min_duty[i]); return GUSGU_E_INVALID; }
    }
    const gusgu_transport_ops *ops = NULL;
    switch (o->backend) {
    case GUSGU_BACKEND_AUTO:
#if defined(__APPLE__)
        ops = &gusgu__tp_macos;
#elif defined(__linux__)
        ops = &gusgu__tp_linux;
#endif
        break;
    case GUSGU_BACKEND_MACOS:
#if defined(__APPLE__)
        ops = &gusgu__tp_macos;
#endif
        break;
    case GUSGU_BACKEND_LINUX:
#if defined(__linux__)
        ops = &gusgu__tp_linux;
#endif
        break;
    case GUSGU_BACKEND_SIM: ops = &gusgu__tp_sim; break;
    default: snprintf(err, errlen, "unknown backend %d", (int)o->backend); return GUSGU_E_INVALID;
    }
    if (!ops) { snprintf(err, errlen, "backend not available on this platform"); return GUSGU_E_UNSUPPORTED; }
#if GUSGU_TEST_NO_GATE
    if (ops != &gusgu__tp_sim) {
        snprintf(err, errlen, "negative-control build: simulation only");
        gusgu__logf(o->log, o->log_ctx, "NEGATIVE-CONTROL BUILD (-DGUSGU_TEST_NO_GATE=1: the stream gate is removed): simulation only. Refusing.");
        return GUSGU_E_UNSUPPORTED;
    }
    gusgu__logf(o->log, o->log_ctx, "WARNING: NEGATIVE-CONTROL BUILD, the stream gate is removed (simulation only)");
#endif
    gusgu_dev *d = calloc(1, sizeof *d);
    if (!d) { snprintf(err, errlen, "out of memory"); return GUSGU_E_INVALID; }
    dev_init(d, o, ops, slow, mind);

    if (ops != &gusgu__tp_sim && !(o->flags & GUSGU_OPEN_MONITOR)) {
        int st = take_lock(o, o->lock_wait_s, &d->lock_fd, err, errlen);
        if (st) { free(d); return st == -1 ? GUSGU_E_BUSY : GUSGU_E_BUSY; }
    }
    int rc = tp_open(d, err, errlen);
    if (rc) {
        if (d->lock_fd >= 0) close(d->lock_fd);
        free(d);
        return rc;
    }
    *out = d;
    return GUSGU_OK;
}

void gusgu_close(gusgu_dev *d) {
    if (!d) return;
    if (d->ops && d->ops->close && d->tp) d->ops->close(d->tp);
    if (d->lock_fd >= 0) close(d->lock_fd);
    free(d);
}

int gusgu_is_gone(const gusgu_dev *d) { return d && d->gone; }

int gusgu_reopen(gusgu_dev **dp, char *err, size_t errlen) {
    char e0[256]; if (!err || !errlen) { err = e0; errlen = sizeof e0; }
    err[0] = 0;
    if (!dp || !*dp) { snprintf(err, errlen, "gusgu_reopen: NULL argument"); return GUSGU_E_INVALID; }
    gusgu_dev *d = *dp;
    /* Keep: the options, the backend, the validated limits and the device lock (held across the reopen: no window for
     * another process). Everything else is reset to a handle that was never used. */
    gusgu_open_opts o = d->opts;
    const gusgu_transport_ops *ops = d->ops;
    double slow = d->slow_ms;
    int mind[2] = {d->min_duty[0], d->min_duty[1]};
    int lock_fd = d->lock_fd;
    if (d->tp && ops->close) ops->close(d->tp);   /* the sim saves its device file here (a gone camera: "cold-boot") */
    d->tp = NULL;
    memset(d, 0, sizeof *d);
    dev_init(d, &o, ops, slow, mind);
    d->lock_fd = lock_fd;
    int rc = tp_open(d, err, errlen);
    if (rc) {
        d->gone = 1;   /* no transport: still dead, still closable; every request answers GUSGU__RC_GONE */
        GUSGU__LOG(d, "reopen failed: %s", err[0] ? err : gusgu_strerror(rc));
        return rc;
    }
    GUSGU__LOG(d, "reopened: fresh handle state (stream history, settle clock, selector-2 knowledge, register cache)");
    return GUSGU_OK;
}

/* -------------------------------------------------------------- the gate ---- */
double gusgu__settle_left_ms(const gusgu_dev *d) {
    if (!d->stream.checked || d->stream.state != GUSGU_STREAM_IDLE || d->idle_since < 0) return -1;
    double left = d->settle_ms - (gusgu__mono_ms() - d->idle_since);
    return left > 0 ? left : 0;
}

/* One stream query, stored as the latest check. Never sends a USB request. */
int gusgu__stream_check(gusgu_dev *d) {
    gusgu_stream_info si;
    memset(&si, 0, sizeof si);
    si.state = GUSGU_STREAM_UNKNOWN;
    if (d->tp) d->ops->stream_query(d->tp, &si);
    else snprintf(si.why, sizeof si.why, "no transport (handle dead and not reopened)");
    int first = !d->stream.checked, changed = first || si.state != d->stream.state;
    if (changed) GUSGU__LOG(d, "stream: %s (%s) %s", gusgu_stream_state_name(si.state), si.source, si.why);
    if (si.state != GUSGU_STREAM_IDLE && (first || d->stream.state == GUSGU_STREAM_IDLE)) d->pre_video = d->last;   /* note_video_start */
    if (si.state != GUSGU_STREAM_IDLE) { d->idle_since = -1; d->video_seen = 1; }
    else if (changed) {
        d->idle_since = gusgu__mono_ms();
        if (d->settle_ms > 0)
            GUSGU__LOG(d, "settle: camera settling after video: idle %s, nothing is sent for %.0f ms",
                       first ? "at this process's first check (its start; no history available)" : "again", d->settle_ms);
    }
    si.checked = 1;
    gusgu__ts(si.checked_ts);
    si.settle_left_ms = -1;
    d->stream = si;
    d->gate_mono_ms = gusgu__mono_ms();
    d->gate_state_name = gusgu_stream_state_name(si.state);
    return (int)si.state;
}

void gusgu__stream_poll(gusgu_dev *d) {
    if (gusgu__mono_ms() - d->gate_mono_ms >= GUSGU__STREAM_POLL_MS) gusgu__stream_check(d);
}

/* The gate proper: 1 = the request may be sent now. */
static int gate_open(gusgu_dev *d) {
    d->gate_attempts++;
    gusgu__hook(d, 'q', d->gate_attempts);
    int st = gusgu__stream_check(d);
#if GUSGU_TEST_NO_GATE
    (void)st; return 1;   /* NEGATIVE CONTROL: sim only; the audit must then show requests during a stream */
#else
    if (st != GUSGU_STREAM_IDLE) { d->gate_kind = GUSGU__GATE_STREAM; snprintf(d->gate_why, sizeof d->gate_why, "%s", d->stream.why); return 0; }
    double left = gusgu__settle_left_ms(d);
    if (left > 0) {
        d->gate_kind = GUSGU__GATE_SETTLE;
        snprintf(d->gate_why, sizeof d->gate_why, "camera settling after video (idle for %.0f ms of %.0f ms)", d->settle_ms - left, d->settle_ms);
        return 0;
    }
    if (d->slow_hold || gusgu__mono_ms() < d->backoff_until) {
        d->gate_kind = GUSGU__GATE_SLOW;
        if (d->slow_hold && d->rq.slow.set)
            snprintf(d->gate_why, sizeof d->gate_why, "request #%ld (%s) took %.0f ms (limit %.0f ms) but completed: nothing more is sent in this command",
                     d->rq.slow.no, d->rq.slow.req, d->rq.slow.ms, d->slow_ms);
        else
            snprintf(d->gate_why, sizeof d->gate_why, "pausing %.0f ms after a slow request", d->backoff_until - gusgu__mono_ms());
        return 0;
    }
    d->gate_kind = GUSGU__GATE_OPEN;
    return 1;
#endif
}

/* "stream: <OS reason>", "stream: camera settling after video (...)" or "slow: ...". */
const char *gusgu__gate_msg(const gusgu_dev *d, char *buf, size_t n) {
    snprintf(buf, n, "%s%s", d->gate_kind == GUSGU__GATE_SLOW ? "slow: " : "stream: ",
             d->gate_kind == GUSGU__GATE_OPEN ? d->stream.why : d->gate_why);
    return buf;
}

/* Early "is the stream not idle?" question for the shutdown and quit (a second layer on top of the gate). */
int gusgu__stream_blocked(gusgu_dev *d) {
    int st = gusgu__stream_check(d);
#if GUSGU_TEST_NO_GATE
    (void)st; return 0;
#else
    if (st != GUSGU_STREAM_IDLE) { d->gate_kind = GUSGU__GATE_STREAM; snprintf(d->gate_why, sizeof d->gate_why, "%s", d->stream.why); }
    return st != GUSGU_STREAM_IDLE;
#endif
}

int gusgu__gate_class(const gusgu_dev *d) {
    return d->gate_kind == GUSGU__GATE_SLOW ? GUSGU_E_SLOW : d->gate_kind == GUSGU__GATE_SETTLE ? GUSGU_E_SETTLING : GUSGU_E_STREAMING;
}

int gusgu__map_rc(const gusgu_dev *d, int rc) {
    if (rc == 0) return GUSGU_OK;
    if (rc == GUSGU__RC_GATE) return gusgu__gate_class(d);
    if (rc == GUSGU__RC_POLICY) return GUSGU_E_INTERNAL;
    return gusgu__usb_err(d);
}

void gusgu__call_begin(gusgu_dev *d, const char *label) {
    memset(&d->rq, 0, sizeof d->rq);
    snprintf(d->step_cmd, sizeof d->step_cmd, "%s", label ? label : "call");
    d->step[0] = 0;
    d->slow_hold = 0;
}

/* Wait until the camera has settled after video and any slow-request back-off is over, polling the OS every 50 ms.
 * Never sends anything. Returns the time waited (ms). */
double gusgu__settle_wait(gusgu_dev *d, const gusgu_hooks *h, int interruptible) {
    double t0 = gusgu__mono_ms();
    int said = 0;
    d->settle_cancelled = 0;
    for (;;) {
        if (gusgu__stream_check(d) != GUSGU_STREAM_IDLE) break;
        double s = gusgu__settle_left_ms(d), b = d->backoff_until - gusgu__mono_ms(), left = s > b ? s : b;
        if (left <= 0) break;
        if (!said) {
            GUSGU__LOG(d, "settle: %s: waiting %.0f ms before the next request",
                       s >= b ? "camera settling after video" : "pause after a slow request", left);
            said = 1;
        }
        if (interruptible && h && h->wait && h->wait(h->ctx, 0) == GUSGU_WAIT_SIGNAL) { d->settle_cancelled = 1; break; }
        if (gusgu__mono_ms() - t0 > GUSGU__SETTLE_WAIT_MAX_MS) break;
        gusgu__sleep_ms(left < 50 ? left : 50);
    }
    double w = gusgu__mono_ms() - t0;
    if (said) GUSGU__LOG(d, "settle: waited %.0f ms", w);
    return w;
}

/* ------------------------------------------------------ the choke point ---- */
static void describe(const gusgu_dev *d, const gusgu_tp_req *r, char *out, size_t n) {
    gusgu__describe_req(r, d->sel2_last, out, n);
}

int gusgu__request(gusgu_dev *d, uint8_t unit, uint8_t sel, uint8_t req, uint8_t *buf, uint16_t len) {
    /* 1. the request policy (second layer below the API) */
    char why[160];
    if (d->flags & GUSGU_OPEN_MONITOR) {
        GUSGU__LOG(d, "FATAL-GUARD: monitor handle: no request possible");
        return GUSGU__RC_POLICY;
    }
    /* 0. a dead handle (the camera was gone / re-enumerated) never reaches the transport again */
    if (d->gone) { d->last_rc = GUSGU__RC_GONE; return GUSGU__RC_GONE; }
    if (gusgu__policy_check(unit, sel, req, len, buf, d->sel2_last, d->sel2_known, d->init_active, why, sizeof why)) {
        GUSGU__LOG(d, "FATAL-GUARD: refused request unit %u sel %u req 0x%02x len %u: %s", unit, sel, req, len, why);
        d->last_rc = GUSGU__RC_POLICY;
        return GUSGU__RC_POLICY;
    }
    /* 2. the gate (standard camera controls skip it only with CAMERA_UNGATED) */
    int ungated = (unit == 1 || unit == 2) && (d->flags & GUSGU_OPEN_CAMERA_UNGATED);
    if (!ungated && !gate_open(d)) {
        d->rq.gated++; d->sel2_pinned = 0;
        d->last_rc = GUSGU__RC_GATE;
        return GUSGU__RC_GATE;
    }
    /* 3. the transport, accounting, the slow limit */
    gusgu_tp_req r;
    memset(&r, 0, sizeof r);
    r.unit = unit; r.selector = sel; r.request = req; r.len = len; r.data = buf;
    r.timeout_ms = GUSGU_REQUEST_TIMEOUT_MS;
    r.gate_state = d->gate_state_name; r.gate_mono_ms = d->gate_mono_ms;
    double t = gusgu__mono_ms();   /* the slow limit times the request only, not the gate's query */
    int real = d->ops->request(d->tp, &r);
    double ms = gusgu__mono_ms() - t;
    int rc = real;
    d->rq.n++;
    int gone = real && r.gone;
    /* USB runtime resume: the request's time includes the camera waking up. A GET that completed within
     * GUSGU__RESUME_ALLOW_MS is not slow; SET_CUR keeps the strict slow limit (the resume delay is not a reason to let a
     * register write take long). */
    int resumed = !real && r.resumed;
    int resume_ok = resumed && req != GUSGU__SET_CUR && ms <= GUSGU__RESUME_ALLOW_MS;
    int slow = !real && d->wd_armed && ms > d->slow_ms && !resume_ok;
    if (resumed) {
        char ds[80]; describe(d, &r, ds, sizeof ds);
        d->rq.resumed++;
        if (ms > d->rq.resumed_max_ms) d->rq.resumed_max_ms = ms;
        if (resume_ok) d->rq.resumed_exempt++;
        if (resume_ok && ms > d->slow_ms)
            GUSGU__LOG(d, "resume: request #%ld (%s) took %.1f ms after a USB runtime resume: not counted against the slow limit (%.0f ms; allowed up to %.0f ms for a GET)",
                       d->rq.n, ds, ms, d->slow_ms, GUSGU__RESUME_ALLOW_MS);
        else
            GUSGU__LOG(d, "resume: request #%ld (%s) took %.1f ms after a USB runtime resume%s", d->rq.n, ds, ms,
                       req == GUSGU__SET_CUR ? "; SET_CUR keeps the strict slow limit" :
                       ms > GUSGU__RESUME_ALLOW_MS ? ": beyond the allowed resume time, counted against the slow limit" : "");
    }
    if (ms > d->rq.slowest_ms || rc || slow) {
        char ds[80]; describe(d, &r, ds, sizeof ds);
        if (ms > d->rq.slowest_ms) { d->rq.slowest_ms = ms; snprintf(d->rq.slowest, sizeof d->rq.slowest, "%s", ds); }
        if (slow) {   /* completed, but slow: keep the answer, send nothing more in this command (the gate closes) */
            d->slow_hold = 1; d->backoff_until = gusgu__mono_ms() + GUSGU_SLOW_BACKOFF_MS;
            if (!d->rq.slow.set) {
                gusgu_req_fail *f = &d->rq.slow;
                f->set = 1; snprintf(f->kind, sizeof f->kind, "slow");
                snprintf(f->step, sizeof f->step, "%.119s", d->step); snprintf(f->req, sizeof f->req, "%s", ds);
                f->no = d->rq.n; f->os_status = 0; f->ms = ms;
            }
            GUSGU__LOG(d, "SLOW: request #%ld (%s) took %.1f ms (limit %.0f ms) but COMPLETED (IOReturn 0): not a hang; "
                          "this command sends nothing more, no failure off, the helper keeps serving; next command after %.0f ms (step: %s)",
                       d->rq.n, ds, ms, d->slow_ms, (double)GUSGU_SLOW_BACKOFF_MS, d->step);
        }
        if (gone) {   /* the camera is gone / re-enumerated: the handle is dead (not a hang, not a usb-error) */
            d->gone = 1; d->sel2_pinned = 0;
            gusgu_req_fail *f = d->in_failure_off ? &d->rq.off_fail : &d->rq.fail;
            if (!f->set) {
                f->set = 1; snprintf(f->kind, sizeof f->kind, "gone");
                snprintf(f->step, sizeof f->step, "%.119s", d->step); snprintf(f->req, sizeof f->req, "%s", ds);
                f->no = d->rq.n; f->os_status = real; f->ms = ms;
            }
            GUSGU__LOG(d, "GONE: request #%ld (%s) failed with IOReturn/status 0x%08x after %.1f ms: the camera was unplugged or re-enumerated; "
                          "this handle is dead, nothing more is sent through it (no failure off, no selector-2 restore); close it and open again (step: %s)",
                       d->rq.n, ds, (unsigned)real, ms, d->step);
        } else if (rc) {
            gusgu_req_fail *f = d->in_failure_off ? &d->rq.off_fail : &d->rq.fail;
            if (!f->set) {
                f->set = 1; snprintf(f->kind, sizeof f->kind, "usb-error");
                snprintf(f->step, sizeof f->step, "%.119s", d->step); snprintf(f->req, sizeof f->req, "%s", ds);
                f->no = d->rq.n; f->os_status = real; f->ms = ms;
            }
            GUSGU__LOG(d, "request #%ld failed (usb-error): %s: IOReturn 0x%08x after %.1f ms; step: %s", d->rq.n, ds, (unsigned)real, ms, d->step);
        }
    }
    if (!real && unit == GUSGU__XU4 && sel == GUSGU__SEL_REG_ADDR && req == GUSGU__SET_CUR && len == 2) {
        d->sel2_last = (uint16_t)(buf[0] | (buf[1] << 8));
        d->sel2_known = 1;
    }
    if (rc) d->last_rc = rc;
    return rc;
}

/* ----------------------------------------------- public stream / gate API ---- */
static void fill_info(const gusgu_dev *d, gusgu_stream_info *out) {
    *out = d->stream;
    out->settle_left_ms = gusgu__settle_left_ms(d);
}

int gusgu_stream_check(gusgu_dev *d, gusgu_stream_info *out) {
    int st = gusgu__stream_check(d);
    if (out) fill_info(d, out);
    return st;
}
void gusgu_stream_poll(gusgu_dev *d) { gusgu__stream_poll(d); }
void gusgu_stream_last(const gusgu_dev *d, gusgu_stream_info *out) { if (out) fill_info(d, out); }

int gusgu_light_can_apply(gusgu_dev *d, gusgu_gate_info *gi) {
    gusgu_gate_info g0; if (!gi) gi = &g0;
    memset(gi, 0, sizeof *gi);
    gusgu__stream_check(d);
    fill_info(d, &gi->stream);
    gi->settle_left_ms = gi->stream.settle_left_ms > 0 ? gi->stream.settle_left_ms : 0;
    double b = d->backoff_until - gusgu__mono_ms();
    gi->backoff_left_ms = b > 0 ? b : 0;
    if (d->gone) {
        gi->err = GUSGU_E_DISCONNECTED;
        snprintf(gi->why, sizeof gi->why, "gone: camera unplugged or re-enumerated; close the handle and open again");
        return gi->err;
    }
#if GUSGU_TEST_NO_GATE
    gi->err = GUSGU_OK;
#else
    if (d->stream.state != GUSGU_STREAM_IDLE) {
        gi->err = GUSGU_E_STREAMING;
        snprintf(gi->why, sizeof gi->why, "stream: %s", d->stream.why);
    } else if (gi->settle_left_ms > 0) {
        gi->err = GUSGU_E_SETTLING;
        snprintf(gi->why, sizeof gi->why, "stream: camera settling after video (%.0f ms left)", gi->settle_left_ms);
    } else if (gi->backoff_left_ms > 0) {
        gi->err = GUSGU_E_SLOW;
        snprintf(gi->why, sizeof gi->why, "slow: pausing %.0f ms after a slow request", gi->backoff_left_ms);
    }
#endif
    return gi->err;
}

int gusgu_wait_settled(gusgu_dev *d, const gusgu_hooks *h, double *waited_ms) {
    double w = gusgu__settle_wait(d, h, 1);
    if (waited_ms) *waited_ms = w;
    if (d->settle_cancelled) return GUSGU_E_CANCELLED;
    gusgu_gate_info gi;
    return gusgu_light_can_apply(d, &gi);
}
