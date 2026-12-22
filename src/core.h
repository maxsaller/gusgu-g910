/* core.h - PRIVATE. The device handle (every former global of the helper lives here) and the contracts between
 * core.c (open/close, stream gate, request choke point), regs.c (register access, the only selector-3 writer) and
 * light.c (state, commands, session). Owner: W1. */
#ifndef GUSGU_CORE_H
#define GUSGU_CORE_H

#include "internal.h"

#ifndef GUSGU_TEST_NO_GATE
#define GUSGU_TEST_NO_GATE 0
#endif
#define GUSGU_STREAM_BLACKOUT 1
#if !GUSGU_STREAM_BLACKOUT && !GUSGU_TEST_NO_GATE
#error "STREAM_BLACKOUT is policy (docs/stream-hang.md); it cannot be compiled out. The sim-only negative control is -DGUSGU_TEST_NO_GATE=1."
#endif

#define GUSGU__STREAM_POLL_MS 100.0
#define GUSGU__SETTLE_WAIT_MAX_MS 10000.0
#define GUSGU__SLOW_BACKOFF_MS 1000.0
#define GUSGU__RESUME_ALLOW_MS 1000.0   /* a GET that completed after a USB runtime resume within this is not "slow" */
/* Private status of gusgu__request(): the handle is dead (the camera was gone / re-enumerated); the transport was NOT
 * called. Not a backend value (never collides with IOReturn / -errno); private to the core, not in transport.h. */
#define GUSGU__RC_GONE   ((int)0xe3ff0004)

enum { GUSGU__GATE_OPEN = 0, GUSGU__GATE_STREAM = 1, GUSGU__GATE_SETTLE = 2, GUSGU__GATE_SLOW = 3 };

struct gusgu_dev {
    gusgu_open_opts opts;               /* copy (the transport env points here) */
    unsigned flags;
    double slow_ms;                     /* the slow limit */
    int min_duty[2];
    gusgu_log_fn log; void *log_ctx;
    const gusgu_transport_ops *ops; void *tp;
    gusgu_device_info info;
    int lock_fd;
    int gone;                           /* 1: a request reported the camera gone / re-enumerated; the handle is dead */

    /* stream gate */
    gusgu_stream_info stream;           /* latest query (checked, checked_ts filled by the core) */
    double gate_mono_ms;                /* mono time of the latest query */
    const char *gate_state_name;        /* "idle" ... "none" (sim audit) */
    double settle_ms;                   /* the settle period */
    double idle_since;                  /* -1 while not idle */
    int video_seen;
    int gate_kind; char gate_why[240];
    long gate_attempts;
    int slow_hold; double backoff_until; int wd_armed; int in_failure_off;
    int init_active;                    /* 1 only while init-blocks writes: the GUSGU_WF_INIT rows apply, no other row does */
    int settle_cancelled;               /* the latest settle wait was ended by GUSGU_WAIT_SIGNAL */

    /* request accounting of the current call */
    gusgu_req_stats rq;
    int last_rc;                        /* status of the latest failed gusgu__request() */
    char step[160]; char step_cmd[40];

    /* selector 2 */
    uint16_t sel2_last; int sel2_known;
    uint16_t sel2_pinned;               /* 0 = unknown */
    int set_keeps_sel2;

    /* session */
    int inited; uint16_t sel2_orig;
    gusgu_light_state last;             /* last full read */
    gusgu_light_state pre_video;        /* d->last when this process last saw a video start (valid = 0 if none) */
};

#define GUSGU__LOG(d, ...) gusgu__logf((d)->log, (d)->log_ctx, __VA_ARGS__)

/* ---- core.c ---- */
int gusgu__stream_check(gusgu_dev *d) GUSGU__HIDDEN;                 /* one OS query; returns gusgu_stream_state */
void gusgu__stream_poll(gusgu_dev *d) GUSGU__HIDDEN;
double gusgu__settle_left_ms(const gusgu_dev *d) GUSGU__HIDDEN;      /* -1 while not idle, else what is left */
const char *gusgu__gate_msg(const gusgu_dev *d, char *buf, size_t n) GUSGU__HIDDEN;
int gusgu__stream_blocked(gusgu_dev *d) GUSGU__HIDDEN;
int gusgu__gate_class(const gusgu_dev *d) GUSGU__HIDDEN;             /* GUSGU_E_STREAMING / _SETTLING / _SLOW */
void gusgu__hook(gusgu_dev *d, char kind, long n) GUSGU__HIDDEN;     /* sim trigger */
/* The error a failed (not gated, not policy) request maps to: GUSGU_E_DISCONNECTED on a dead handle, else DEVICE_GONE. */
int gusgu__usb_err(const gusgu_dev *d) GUSGU__HIDDEN;
/* A dead handle's answer to a command-level call: fills res (ok 0, usb 1, gone 1, err DISCONNECTED, error "gone: ...")
 * without any request. Returns GUSGU_E_DISCONNECTED. */
int gusgu__dead_result(gusgu_dev *d, gusgu_result *res) GUSGU__HIDDEN;
/* Failure prefix of a request failure's error text: "gone: " or "usb-error: ". */
const char *gusgu__usb_tag(const gusgu_dev *d) GUSGU__HIDDEN;
void gusgu__step_set(gusgu_dev *d, const char *fmt, ...) GUSGU__HIDDEN GUSGU__PRINTF(2, 3);

/* ---- regs.c ---- */
int gusgu__req(gusgu_dev *d, uint8_t breq, uint8_t sel, uint8_t unit, uint16_t len, uint8_t *buf) GUSGU__HIDDEN;
int gusgu__rd(gusgu_dev *d, uint16_t a, uint8_t *v) GUSGU__HIDDEN;
int gusgu__sel2_get(gusgu_dev *d, uint16_t *a) GUSGU__HIDDEN;
int gusgu__set_reg_addr(gusgu_dev *d, uint16_t a) GUSGU__HIDDEN;
int gusgu__pin_sel2(gusgu_dev *d, uint16_t a, int *rcp) GUSGU__HIDDEN;   /* 0 ok, 1 usb/gate (*rcp), -1 mismatch */
int gusgu__check_lens(gusgu_dev *d) GUSGU__HIDDEN;
/* Selector 2 back to 0x2000 and read back: r1 = SET status, r2 = GET status, *back = what it read. */
void gusgu__sel2_restore(gusgu_dev *d, int *r1, int *r2, uint16_t *back) GUSGU__HIDDEN;

enum { GUSGU__WR_OK = 0, GUSGU__WR_REFUSED = 1, GUSGU__WR_MISMATCH = 2, GUSGU__WR_USB = 3, GUSGU__WR_GATE = 4 };
enum { GUSGU__LW_GUARDED = 0, GUSGU__LW_PINNED = 1, GUSGU__LW_VERIFY = 2 };
int gusgu__light_write(gusgu_dev *d, uint16_t reg, uint8_t pre, uint8_t nv, unsigned how, gusgu_write *w) GUSGU__HIDDEN;

/* ---- light.c / light_session.c internals (shared between the two) ---- */
#define GUSGU__MAXW GUSGU_MAX_WRITES
#define GUSGU__RAMP_MAXN 128
void gusgu__result_begin(gusgu_dev *d, gusgu_result *c, const char *label) GUSGU__HIDDEN;   /* clear, t0, ok = 1, call_begin */
int gusgu__classify(gusgu_dev *d, gusgu_result *c) GUSGU__HIDDEN;      /* final c->err; copies d->rq; returns c->err */
int gusgu__read_status(gusgu_dev *d, gusgu_light_state *s, const char *why) GUSGU__HIDDEN;
void gusgu__set_cst(gusgu_result *c, const gusgu_light_state *s, int kind) GUSGU__HIDDEN;
int gusgu__off_sequence(gusgu_dev *d, gusgu_result *c) GUSGU__HIDDEN;
void gusgu__failure_off(gusgu_dev *d, gusgu_result *c) GUSGU__HIDDEN;
int gusgu__gate_abort(gusgu_dev *d, gusgu_result *c) GUSGU__HIDDEN;
int gusgu__usbfail(gusgu_dev *d, gusgu_result *c, int rc, const char *what) GUSGU__HIDDEN;
int gusgu__fail(gusgu_dev *d, gusgu_result *c, int r, const char *what) GUSGU__HIDDEN;
int gusgu__refuse(gusgu_dev *d, gusgu_result *c, int cls, const char *fmt, ...) GUSGU__HIDDEN GUSGU__PRINTF(4, 5);
int gusgu__do_w(gusgu_dev *d, gusgu_result *c, uint16_t reg, uint8_t pre, uint8_t nv, unsigned how) GUSGU__HIDDEN;
int gusgu__exec_core(gusgu_dev *d, gusgu_result *c, gusgu_cmd cmd, const int *a, int na, const gusgu_hooks *h, const char *label) GUSGU__HIDDEN;
void gusgu__exec_tail(gusgu_dev *d, gusgu_result *c, int want, int is_status) GUSGU__HIDDEN;
int gusgu__ensure_init(gusgu_dev *d, gusgu_result *c, const gusgu_hooks *h) GUSGU__HIDDEN;
int gusgu__ramp_run(gusgu_dev *d, gusgu_result *c, const gusgu_hooks *h, uint16_t dr, int from, int to, int n,
                    const int *vals, const double *offs) GUSGU__HIDDEN;
const char *gusgu__gate_result(const gusgu_dev *d) GUSGU__HIDDEN;      /* "slow" or "stream" */

/* ---- light_state.c: state decoders, precheck, level curve ---- */
#define GUSGU__DUTY_REG  0x2c8a
#define GUSGU__WDUTY_REG 0x2c9a
uint8_t gusgu__sv(const gusgu_light_state *s, uint16_t a) GUSGU__HIDDEN;   /* register value (aborts if not in the set) */
int gusgu__duty_in(int v) GUSGU__HIDDEN;
gusgu_mode gusgu__mode_of(const gusgu_light_state *s) GUSGU__HIDDEN;
int gusgu__active_of(const gusgu_light_state *s) GUSGU__HIDDEN;           /* GUSGU_COLD / _WARM / GUSGU_ACTIVE_* */
uint16_t gusgu__pwm_duty_reg(const gusgu_light_state *s) GUSGU__HIDDEN;   /* 0 if neither channel is in PWM */
int gusgu__shown_duty(const gusgu_light_state *s) GUSGU__HIDDEN;
int gusgu__is_rest(const gusgu_light_state *s) GUSGU__HIDDEN;
void gusgu__state_sync(gusgu_light_state *s) GUSGU__HIDDEN;              /* fill mode/active/duty/rest/block/ch[] from v[] */
/* The helper's precheck(): 0 = the command would act; 1 = refused (why filled) or "already" (*noop = 1). *cold = 1 when
 * the reason is the cold-boot state. */
int gusgu__precheck(gusgu_cmd cmd, const gusgu_light_state *s, char *why, size_t n, int *noop, int *cold) GUSGU__HIDDEN;
/* init-blocks' precondition: 0 = the pristine power-up state with the light off; 1 = refused (why) or *noop = 1
 * (already initialised). */
int gusgu__init_check(const gusgu_light_state *s, char *why, size_t n, int *noop) GUSGU__HIDDEN;

#endif
