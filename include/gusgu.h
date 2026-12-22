/* gusgu.h - libgusgu: ring light (and standard camera controls) of the GUSGU G910 webcam
 * (USB 1bcf:2cb4, Sunplus SPCA2650 controller, two-channel cold/warm ring light).
 *
 * Version 0.3.0 (pre-release: the API may change before 1.0).
 *
 * ============================== THE SAFETY RULE ==============================
 * The camera hung twice (all USB endpoints silent until a physical replug) inside one of our vendor (extension unit)
 * requests while a video stream was running: about 1 % per register access during a stream, none in tens of
 * thousands without one (docs/stream-hang.md). Therefore this library sends NO control request of any kind while
 * a video stream from the camera is running anywhere on the host, while that is unknown, or within 2 s after a stream
 * stops ("settling"). Every request passes one gate (src/core.c) that asks the OS first; there is no switch to turn
 * it off (the one exception: GUSGU_OPEN_CAMERA_UNGATED lets the STANDARD camera controls through, never the light).
 *
 * Consequences for a caller with live video:
 *  - Light changes need the stream stopped: stop video, gusgu_light_can_apply() == GUSGU_OK, apply, start video.
 *  - A light set before a stream starts survives the start. EVERY STREAM STOP SWITCHES THE LIGHT OFF (the firmware's
 *    stream-stop routine) and resets the firmware's own light state; the PWM mode and duty registers keep their values
 *    (gusgu_light_after_video() puts them back to rest).
 *  - After a power cycle the light controller is uninitialised (GUSGU_E_COLD_BOOT): the PWM blocks and 0x2c05 read 00.
 *    gusgu_light_init_blocks() (command init-blocks) writes the block constants the firmware's button routine writes,
 *    only from that pristine power-up state with the light off; tapping the ring-light button through one full cycle
 *    back to off does the same.
 *
 * What the library can write (and nothing else; enforced by one table and a request policy below the API):
 *   cold switch 0x2050 bit 2; warm switch 0x204c bit 2 (bit 3 is hardware status, never written);
 *   cold 0x2c83 00<->03, 0x2c80 00<->01, duty 0x2c8a 0x01..0x62; warm 0x2c93 00<->03, 0x2c90 00<->01, duty 0x2c9a 0x01..0x62;
 *   init-blocks only (power-up state, both switches off): 0x2c81 00->04, 0x2c84 00->63, 0x2c8a 00->42, 0x2c05 00->01,
 *   0x2c91 00->04, 0x2c94 00->63, 0x2c9a 00->42.
 *   Both channels on at once is not possible through this library, by design (a permanent decision).
 *   No request of any kind reaches the camera's firmware-update selectors (XU4 9-13/15/22) or extension unit 3, and
 *   there is no raw control-request function in this API.
 *
 * Threading: a gusgu_dev is not thread-safe; use it from one thread. One open handle per camera per host (a device
 * lock enforces it across processes).
 * ============================================================================== */
#ifndef GUSGU_H
#define GUSGU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GUSGU_VERSION_MAJOR 0
#define GUSGU_VERSION_MINOR 3
#define GUSGU_VERSION_PATCH 0
#define GUSGU_VERSION_STRING "0.3.0"
#define GUSGU_PROTOCOL "lightlab-5"   /* the light lab line protocol whose semantics this library implements */
const char *gusgu_version(void);      /* GUSGU_VERSION_STRING */

/* ---------------------------------------------------------------- errors ---- */
typedef enum gusgu_err {
    GUSGU_OK = 0,
    GUSGU_E_INVALID     = -1,  /* bad argument (e.g. duty outside the allowed range); nothing sent */
    GUSGU_E_REFUSED     = -2,  /* the light state does not allow this command (precondition); nothing written */
    GUSGU_E_COLD_BOOT   = -3,  /* camera power-cycled: run init-blocks (gusgu_light_init_blocks), or tap the ring-light
                                  button through one full cycle back to off */
    GUSGU_E_STREAMING   = -4,  /* video running or its state unknown: nothing (more) sent; see result.stream_abort */
    GUSGU_E_SETTLING    = -5,  /* camera settling after video (GUSGU_SETTLE_MS after a stop): retry after settle_left_ms */
    GUSGU_E_SLOW        = -6,  /* a request completed but took > slow limit: command stopped, light left as is; the next
                                  command waits GUSGU_SLOW_BACKOFF_MS. Not a hang. */
    GUSGU_E_MISMATCH    = -7,  /* a register read back (or read just before a write) unexpectedly; the failure off ran */
    GUSGU_E_DEVICE_GONE = -8,  /* a control request failed or timed out (possible hang): failure off attempted; close the
                                  handle, the camera probably needs an unplug/replug. (Name kept for API compatibility;
                                  a camera that went away or re-enumerated is GUSGU_E_DISCONNECTED, never this.) */
    GUSGU_E_NOT_FOUND   = -9,  /* open: no G910 found, or it cannot be opened */
    GUSGU_E_BUSY        = -10, /* open: another process holds the device lock */
    GUSGU_E_UNSUPPORTED = -11, /* not available on this backend or for this control */
    GUSGU_E_CANCELLED   = -12, /* stopped by the caller's wait hook (interrupt / signal); see result.ramp.result */
    GUSGU_E_INTERNAL    = -13, /* library bug guard: the request policy refused a request before it was sent */
    GUSGU_E_DISCONNECTED = -14 /* the camera was unplugged or re-enumerated (the OS answered "no such device" at once): this
                                  handle is dead and sends nothing more, not even an off; not a hang. gusgu_close() it and
                                  open again, or gusgu_reopen() it. A replugged camera is in the cold-boot state. */
} gusgu_err;
#define GUSGU_NOOP 1           /* gusgu_light_check(): already in that state (the command would answer ok, no write) */
const char *gusgu_strerror(int err);   /* short English text; never NULL */

/* ------------------------------------------------------- constants (registers) ---- */
#define GUSGU_DUTY_MIN 1              /* hardware duty range (register 0x01..0x62); 99 (0x63) = period: darker, excluded */
#define GUSGU_DUTY_MAX 98
#define GUSGU_DUTY_REST 66            /* 0x42: the duty the firmware leaves; `off` restores it */
#define GUSGU_BRIGHT 100              /* "duty" value meaning bright mode (switch on, PWM off): 100 % */
#define GUSGU_MIN_VISIBLE_DUTY 15     /* default lowest duty the library uses (both channels). The author's ESTIMATE from
                                         watching the light (2026-12-07: below ~10-15 it drops out or flickers), not a
                                         measured value. Per channel in gusgu_open_opts.min_duty; GUSGU_OPEN_RAW_DUTY
                                         re-opens 1..GUSGU_MIN_VISIBLE_DUTY-1 for exploration. */
#define GUSGU_SETTLE_MS 2000          /* nothing is sent until the camera has been idle this long after video */
#define GUSGU_SLOW_LIMIT_MS 200       /* default slow limit for one request (normal: 5-6 ms; 26 ms slowest without video) */
#define GUSGU_SLOW_BACKOFF_MS 1000    /* pause after a slow request before the next command */
#define GUSGU_REQUEST_TIMEOUT_MS 1500 /* USB completion timeout (hard failure) on macOS; Linux uses uvcvideo's own */
#define GUSGU_NSTATUS 32              /* registers in one full status read */

typedef enum gusgu_channel { GUSGU_COLD = 0, GUSGU_WARM = 1 } gusgu_channel;   /* there is no "both" */
#define GUSGU_ACTIVE_NONE (-1)        /* gusgu_light_state.active: light off */
#define GUSGU_ACTIVE_BOTH (-2)        /* both switches read on: never produced by this library; decode only */
#define GUSGU_ACTIVE_UNKNOWN (-3)

/* The write table: the complete set of register writes the library can make (src/policy.c). */
#define GUSGU_WF_COLD_ON   1u  /* can switch cold on: re-reads warm (0x204c bit 2, 0x2c90 bit 0) just before; refuses if on */
#define GUSGU_WF_WARM_ON   2u  /* can switch warm on: re-reads cold (0x2050 bit 2, 0x2c80 bit 0) just before; refuses if on */
#define GUSGU_WF_PINNED_OK 4u  /* duty rows: may use the fast path (selector 2 already confirmed at the register) */
#define GUSGU_WF_INIT      8u  /* power-up init rows: only inside init-blocks (and nothing else then); re-reads both
                                  switches (0x2050 bit 2, 0x204c bit 2) just before; refuses if either is on */
typedef struct gusgu_write_rule {
    uint16_t reg;
    uint8_t pre_lo, pre_hi;    /* allowed value read just before the write */
    uint8_t new_lo, new_hi;    /* allowed value written */
    uint8_t rb_ignore;         /* bits not compared on read-back / pre-read (0x204c bit 3) */
    unsigned flags;            /* GUSGU_WF_* */
    const char *name;
} gusgu_write_rule;
typedef struct gusgu_reg_value { uint16_t reg; uint8_t val; } gusgu_reg_value;
const gusgu_write_rule *gusgu_write_table(size_t *n);   /* 22 rows (15 light rows + 7 init-blocks rows) */
const uint16_t *gusgu_status_regs(size_t *n);           /* the GUSGU_NSTATUS registers of a status read, in read order */
const gusgu_reg_value *gusgu_rest_regs(size_t *n);      /* register values that define "at rest" */
const uint16_t *gusgu_duty_fresh_regs(size_t *n);       /* registers the duty fast path re-reads (partial state) */

/* ------------------------------------------------------------- open / close ---- */
typedef struct gusgu_dev gusgu_dev;

typedef enum gusgu_backend {
    GUSGU_BACKEND_AUTO = 0,    /* macOS on Apple, Linux on Linux */
    GUSGU_BACKEND_MACOS,       /* IOKit control requests on the UNOPENED VideoControl interface (no sudo, no seize) */
    GUSGU_BACKEND_LINUX,       /* uvcvideo UVCIOC_CTRL_QUERY on /dev/videoN. UNTESTED (never run on Linux yet) */
    GUSGU_BACKEND_SIM          /* emulated camera, no device access at all (GUSGU_SIM_* environment, see README) */
} gusgu_backend;

#define GUSGU_OPEN_MONITOR        0x1u  /* stream state only: no device lock, no control interface, no request possible */
#define GUSGU_OPEN_RAW_DUTY       0x2u  /* allow duty GUSGU_DUTY_MIN..98 instead of min_duty..98 (threshold exploration) */
#define GUSGU_OPEN_CAMERA_UNGATED 0x4u  /* standard camera controls (CT/PU) bypass the stream gate; the light never does */

typedef void (*gusgu_log_fn)(void *ctx, const char *line);   /* one diagnostic line, no trailing newline */

typedef struct gusgu_open_opts {
    gusgu_backend backend;
    unsigned flags;                 /* GUSGU_OPEN_* */
    const char *linux_device;       /* Linux: "/dev/videoN"; NULL = find 1bcf:2cb4 through sysfs */
    double lock_wait_s;             /* wait this long for the device lock (0: fail at once with GUSGU_E_BUSY) */
    double slow_limit_ms;           /* 0 = GUSGU_SLOW_LIMIT_MS; else 20..1400 */
    int min_duty[2];                /* [GUSGU_COLD], [GUSGU_WARM]; 0 = GUSGU_MIN_VISIBLE_DUTY; else 1..98 */
    gusgu_log_fn log; void *log_ctx;/* diagnostics; NULL = stderr */
} gusgu_open_opts;
void gusgu_open_opts_init(gusgu_open_opts *o);   /* zeroes; backend AUTO */

/* Finds the camera, takes the device lock (not for SIM or MONITOR) and prepares the transport. Sends NO control
 * request. err (may be NULL) receives a one-line reason on failure. Returns GUSGU_OK, GUSGU_E_NOT_FOUND, GUSGU_E_BUSY,
 * GUSGU_E_INVALID (bad options, e.g. a malformed GUSGU_SIM_* variable) or GUSGU_E_UNSUPPORTED. */
int gusgu_open(gusgu_dev **out, const gusgu_open_opts *o, char *err, size_t errlen);
/* Releases everything. Sends nothing: no off, no selector restore (gusgu_shutdown() does those first). Sim: saves the
 * emulated device file (GUSGU_SIM_DEVICE) unless MONITOR. NULL is ignored. */
void gusgu_close(gusgu_dev *d);

/* 1 once a request failed because the camera is gone or was re-enumerated (macOS kIOReturnNoDevice / NotAttached, Linux
 * -ENODEV / -ESHUTDOWN; the simulation: GUSGU_SIM_GONE). From then on every request, command and shutdown step returns
 * GUSGU_E_DISCONNECTED without calling the transport: nothing is sent, no failure off, no selector-2 restore. */
int gusgu_is_gone(const gusgu_dev *d);
/* Closes the transport and opens it again with the same options, on a completely fresh handle state (stream history,
 * settle clock: the first request after it waits a full settle period; selector-2 knowledge, last register read, slow
 * state, request counters), keeping the device lock held throughout (no window for another process). Sends no request.
 * Works on a live or a dead handle. The handle is reset in place (*d keeps its value; it is a pointer-to-pointer so a
 * future version may replace it, always use the value after the call). On failure the handle is still valid and still
 * dead (gusgu_is_gone() == 1): the caller can try again or gusgu_close() it. Returns what gusgu_open() returns
 * (GUSGU_E_NOT_FOUND while the camera has not come back, ...).
 * A replugged camera is in the cold-boot state: the light commands refuse (GUSGU_E_COLD_BOOT) until
 * gusgu_light_init_blocks() or a ring-light button cycle has initialised the PWM blocks. */
int gusgu_reopen(gusgu_dev **d, char *err, size_t errlen);

typedef struct gusgu_device_info {
    char backend[8];                /* "macos", "linux", "sim" */
    int sim;
    uint16_t vid, pid;              /* 0x1bcf, 0x2cb4 */
    long long location_id;          /* macOS IORegistry locationID, -1 if n/a */
    long long session_id;           /* macOS IORegistry sessionID (changes with every replug), -1 if n/a */
    char path[256];                 /* Linux: /dev/videoN and the sysfs interface; macOS: "" */
    char stream_source[24];         /* "ioreg+cmio", "sysfs", "sim" */
} gusgu_device_info;
const gusgu_device_info *gusgu_device(const gusgu_dev *d);
unsigned gusgu_flags(const gusgu_dev *d);
double gusgu_slow_limit_ms(const gusgu_dev *d);
double gusgu_settle_ms(const gusgu_dev *d);   /* effective settle period (GUSGU_SETTLE_MS; sim: GUSGU_SIM_SETTLE_MS) */
int gusgu_min_duty(const gusgu_dev *d, gusgu_channel ch);   /* effective lower duty bound (1 with RAW_DUTY) */

/* --------------------------------------------------------- stream state / gate ---- */
typedef enum gusgu_stream_state { GUSGU_STREAM_IDLE = 0, GUSGU_STREAM_RUNNING = 1, GUSGU_STREAM_UNKNOWN = 2 } gusgu_stream_state;
typedef struct gusgu_stream_info {
    gusgu_stream_state state;
    char source[16];                /* "ioreg", "ioreg+cmio", "sysfs", "sim", "none" */
    char why[160];                  /* the OS's answer in words */
    double query_ms;
    int checked;                    /* 0 until the first query */
    char checked_ts[16];            /* wall clock HH:MM:SS.mmm of the query */
    double settle_left_ms;          /* -1 while not idle; else what is left of the settle period (0 = settled) */
} gusgu_stream_info;
const char *gusgu_stream_state_name(gusgu_stream_state s);   /* "idle", "running", "unknown" */

/* One OS query now (never a USB request). Updates the gate's view and the settle clock. Returns the state. */
int gusgu_stream_check(gusgu_dev *d, gusgu_stream_info *out);
/* gusgu_stream_check() if the latest query is older than 100 ms. Long-running callers call this while idle so the
 * settle clock sees every stream (a stream shorter than the poll interval between two polls is not seen). */
void gusgu_stream_poll(gusgu_dev *d);
void gusgu_stream_last(const gusgu_dev *d, gusgu_stream_info *out);   /* latest query, no new query */

typedef struct gusgu_gate_info {
    int err;                        /* GUSGU_OK, GUSGU_E_STREAMING, GUSGU_E_SETTLING, GUSGU_E_SLOW */
    gusgu_stream_info stream;
    double settle_left_ms;          /* > 0 while settling */
    double backoff_left_ms;         /* > 0 during the pause after a slow request */
    char why[280];                  /* plain-language reason a GUI can show ("" when OK) */
} gusgu_gate_info;
/* Fresh OS query; GUSGU_OK if a light command would be allowed to send now. GUIs: call before enabling light controls
 * and show gi->why otherwise. (The command itself checks again before every request.) */
int gusgu_light_can_apply(gusgu_dev *d, gusgu_gate_info *gi);

/* ------------------------------------------------------------------- hooks ---- */
#define GUSGU_WAIT_CONTINUE  0
#define GUSGU_WAIT_INTERRUPT 1      /* new input is waiting (serve: a request line): ramp/sample stop, result "interrupted" */
#define GUSGU_WAIT_SIGNAL    2      /* stop now (signal / user cancel): ramp "signal"; the settle wait ends early */
typedef struct gusgu_progress { int duty, step, of; double t_ms; } gusgu_progress;
typedef struct gusgu_hooks {
    /* Called while the library waits (settle wait, between ramp steps, between samples). max_ms = 0: only report;
     * max_ms > 0: the hook MAY block up to max_ms waiting for its own event source (serve: stdin), then report.
     * Returns GUSGU_WAIT_*. NULL hook: the library sleeps and never stops early. */
    int (*wait)(void *ctx, int max_ms);
    /* Ramp progress (every 5th step and the last one). */
    void (*progress)(void *ctx, const gusgu_progress *p);
    void *ctx;
    const char *label;              /* command name used in step texts (e.g. "stop" for a status); NULL: canonical */
} gusgu_hooks;

/* Wait until the camera has settled after video and any slow-request pause is over (polls the OS every 50 ms, sends
 * nothing, gives up after 10 s). Returns at once if the stream is not idle. *waited_ms may be NULL. */
int gusgu_wait_settled(gusgu_dev *d, const gusgu_hooks *h, double *waited_ms);

/* ------------------------------------------------------------- light state ---- */
typedef enum gusgu_mode {
    GUSGU_MODE_UNKNOWN = 0, GUSGU_MODE_OFF,
    GUSGU_MODE_COLD_PWM, GUSGU_MODE_COLD_BRIGHT, GUSGU_MODE_COLD_OTHER,
    GUSGU_MODE_WARM_PWM, GUSGU_MODE_WARM_BRIGHT, GUSGU_MODE_WARM_OTHER,
    GUSGU_MODE_BOTH_ON              /* decode only; never produced by this library */
} gusgu_mode;
typedef enum gusgu_chan_mode { GUSGU_CH_OFF = 0, GUSGU_CH_PWM, GUSGU_CH_BRIGHT, GUSGU_CH_OTHER } gusgu_chan_mode;
typedef enum gusgu_block { GUSGU_BLOCK_UNKNOWN = 0, GUSGU_BLOCK_BUTTON, GUSGU_BLOCK_COLD_BOOT, GUSGU_BLOCK_OTHER } gusgu_block;
const char *gusgu_mode_name(gusgu_mode m);          /* "off", "cold-pwm", ... "both-on", "unknown" (protocol names) */
const char *gusgu_chan_mode_name(gusgu_chan_mode m);/* "off", "pwm", "bright", "other" */
const char *gusgu_block_name(gusgu_block b);        /* "button", "cold-boot", "other", "unknown" */

typedef struct gusgu_light_state {
    int valid;
    int full;                       /* 1: all GUSGU_NSTATUS registers fresh; 0: only gusgu_duty_fresh_regs() fresh */
    uint8_t v[GUSGU_NSTATUS];       /* values in gusgu_status_regs() order */
    gusgu_mode mode;
    int active;                     /* GUSGU_COLD, GUSGU_WARM, GUSGU_ACTIVE_NONE / _BOTH / _UNKNOWN */
    int duty;                       /* duty shown by the protocol: the active channel's (cold's when off) */
    int rest;                       /* everything at rest */
    gusgu_block block;              /* button only if both blocks are as the button leaves them; cold-boot if either is */
    int cold_boot;                  /* block == GUSGU_BLOCK_COLD_BOOT */
    struct { gusgu_chan_mode mode; int duty; gusgu_block block; } ch[2];   /* [GUSGU_COLD], [GUSGU_WARM] */
    char ts[16];                    /* wall clock HH:MM:SS.mmm of the read */
    double mono_ms;                 /* monotonic ms of the read */
} gusgu_light_state;
int gusgu_light_reg(const gusgu_light_state *s, uint16_t reg);   /* register value, or -1 (not in the set / invalid) */

/* The lightlab commands. The first GUSGU_NCAN have a precondition (`can` entry), in the protocol's order. */
typedef enum gusgu_cmd {
    GUSGU_CMD_COLD_ON_DIM = 0, GUSGU_CMD_COLD_ON_BRIGHT, GUSGU_CMD_COLD_BRIGHT, GUSGU_CMD_COLD_PWM,
    GUSGU_CMD_WARM_ON_DIM, GUSGU_CMD_WARM_ON_BRIGHT, GUSGU_CMD_WARM_ON /* alias of WARM_ON_BRIGHT */,
    GUSGU_CMD_WARM_BRIGHT, GUSGU_CMD_WARM_PWM,
    GUSGU_CMD_DUTY, GUSGU_CMD_DUTY_CHECKED, GUSGU_CMD_DUTY_BRACKETED, GUSGU_CMD_RAMP,
    GUSGU_CMD_WARM_OFF, GUSGU_CMD_OFF,
    GUSGU_NCAN,                     /* 15 */
    GUSGU_CMD_STATUS = GUSGU_NCAN, GUSGU_CMD_AFTER_VIDEO, GUSGU_CMD_SAMPLE, GUSGU_CMD_SIM_BUTTON_CYCLE,
    GUSGU_CMD_INIT_BLOCKS,          /* "init-blocks": gusgu_light_init_blocks() */
    GUSGU_NCMD
} gusgu_cmd;
const char *gusgu_cmd_name(gusgu_cmd c);     /* protocol name, e.g. "cold-on-dim" */
int gusgu_cmd_from_name(const char *name);   /* -1 if unknown */

/* Precondition of a command on a given state (pure; no device access; the commands call the same function on a fresh
 * read). Returns GUSGU_OK (would act), GUSGU_NOOP (already there), GUSGU_E_REFUSED or GUSGU_E_COLD_BOOT, with the
 * reason in why (may be NULL). It does NOT consider the stream gate: combine with gusgu_light_can_apply(). */
int gusgu_light_check(const gusgu_light_state *s, gusgu_cmd cmd, char *why, size_t n);

/* --------------------------------------------------------------- results ---- */
#define GUSGU_MAX_WRITES 48
typedef struct gusgu_write {
    uint16_t reg;
    int pre, nv, rb;                /* rb -1: not read back */
    int ok, sent, pinned;           /* sent 0: refused before the SET (or the gate refused the SET) */
    double set_ms, total_ms, at_ms; /* at_ms: since the start of the command */
    int os_status;                  /* backend status of a failed request (IOReturn / -errno), 0 if none */
    const char *name;               /* write-table row, NULL if no row matched */
    char error[120];                /* "" if none */
} gusgu_write;
typedef struct gusgu_req_fail {
    int set;
    char kind[16];                  /* "usb-error", "slow" or "gone" (camera unplugged / re-enumerated) */
    char step[120];                 /* what the command was doing */
    char req[80];                   /* the request, e.g. "SET_CUR XU4 sel 2 = 0x2050" */
    long no;                        /* request number within the command */
    int os_status;
    double ms;
} gusgu_req_fail;
typedef struct gusgu_req_stats {
    long n;                         /* requests SENT by this call */
    long gated;                     /* requests the gate refused */
    double slowest_ms; char slowest[80];
    gusgu_req_fail fail, off_fail, slow;
    long resumed;                   /* requests that completed after a USB runtime resume (the camera was suspended: the
                                       request's time includes the resume) */
    double resumed_max_ms;          /* the longest of them */
    long resumed_exempt;            /* of those, the ones not counted against the slow limit (GET requests <= 1000 ms) */
} gusgu_req_stats;
typedef struct gusgu_ramp_info {
    const char *result;             /* "done" "interrupted" "signal" "mismatch" "usb-error" "refused" "stream" "slow" */
    int from, to, step, ms, n, sent, last;   /* last -1: unknown */
    double set_med_ms, set_max_ms, late_max_ms, elapsed_ms;
} gusgu_ramp_info;
typedef struct gusgu_sample_info {
    const char *result;             /* "done" "interrupted" "stream" "slow" "usb-error" "refused" */
    uint16_t reg; int n, reselect; double ms;
    unsigned hist[256], bits[8]; uint8_t seq[5000];
} gusgu_sample_info;

/* Everything one call did. Large (~25 KB): allocate it, reuse it. Every command function clears it first. */
typedef struct gusgu_result {
    int err;                        /* the call's return value */
    int ok;                         /* target reached, every read-back as expected (an "already ..." no-op is ok) */
    int refused;                    /* nothing was written (precondition, argument, or gate before the first request) */
    int noop;                       /* "already ..." */
    int off_ran, off_tried, fail_off_ok, off_gated;   /* the failure off: ran / attempted / completed / gate refused it */
    int usb;                        /* a request failed (GUSGU_E_DEVICE_GONE, or GUSGU_E_DISCONNECTED when gone is set) */
    int gone;                       /* the camera is gone / re-enumerated: the handle is dead (GUSGU_E_DISCONNECTED) */
    int gate, stream_abort, slow_abort;
    int init_ran;                   /* this call did the deferred init (GET_LEN check, selector-2 save, status read) */
    double settle_wait_ms;          /* waited before the first request (settling / slow pause) */
    double t0_mono_ms;              /* start of the call */
    char error[360], msg[240], off_error[480];   /* "" = none. error starts "stream: ", "slow: ", "usb-error: " ... */
    int nwrites; gusgu_write writes[GUSGU_MAX_WRITES];
    gusgu_req_stats req;
    int state_kind;                 /* 0 none, 1 full read by this call, 2 partial (duty fast path) */
    gusgu_light_state state;
    int has_ramp; gusgu_ramp_info ramp;
    int has_sample; gusgu_sample_info sample;
} gusgu_result;

/* ------------------------------------------------------ session (controller) ---- */
/* Startup of a long-running controller (serve, a GUI): stream check; if idle: wait for the settle period, then the
 * init (GET_LEN check of XU4 selectors 2/3/14/22, selector-2 save, full status read). If the stream is not idle, or the
 * gate closes during the init, nothing more is sent and the init is deferred to the first command (not an error).
 * Returns GUSGU_OK (init done), GUSGU_E_STREAMING / _SETTLING / _SLOW (deferred), GUSGU_E_DEVICE_GONE (*fail_stage =
 * 8: GET_LEN check failed or unexpected lengths; 7: selector-2 read or status read failed), or GUSGU_E_DISCONNECTED
 * (the camera is gone; *fail_stage as for DEVICE_GONE, or 7 if the handle was already dead). */
int gusgu_startup(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *res, int *fail_stage);
int gusgu_initialized(const gusgu_dev *d);
int gusgu_sel2_orig(const gusgu_dev *d);            /* selector 2 as found by the init (normally 0x2000), -1 before */
/* Last FULL read (any call). Returns 1 and fills *out (and *age_ms if not NULL) if there is one, else 0. */
int gusgu_last_state(const gusgu_dev *d, gusgu_light_state *out, double *age_ms);

/* One command, with the protocol's complete semantics: wait for the settle period / slow pause, deferred init if
 * needed, precondition on a fresh read, the writes (every one through the write table), the one failure off after a
 * mismatch or USB failure, and the status read after the command. args: ON_DIM / DUTY* {duty}; RAMP {from, to, ms
 * [, step]} (duty space, linear, absolute schedule); SAMPLE {n}; others none. Duties must be within
 * gusgu_min_duty()..98 (GUSGU_E_INVALID otherwise). Returns the classification; res has the details. */
int gusgu_exec(gusgu_dev *d, gusgu_cmd cmd, const int *args, int nargs, const gusgu_hooks *h, gusgu_result *res);

/* The protocol's `quit` command: after the settle wait, the full off if the stream is idle (res->msg "quitting" or
 * "quitting; light left as is (...)"). */
int gusgu_quit(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *res);

typedef struct gusgu_shutdown_info {
    int off_ok;                     /* 1, 0, or -1 = null (off not attempted: light left as is) */
    int sel2_restored;              /* 1, 0, or -1 = null (skipped) */
    int light_left_as_is;
    char off_skipped[300];          /* "" = null */
    int exit_code;                  /* protocol exit code: 0 ok, 10 usb-error / not confirmed, 11 stream not idle */
} gusgu_shutdown_info;
/* End of a controller session. Normal (fatal = 0): settle wait, stream check, the full off, final status read,
 * selector 2 back to 0x2000 - all through the gate (stream not idle: nothing sent, light left as is). After a USB
 * failure (fatal = 1, last = the failed command's result): no off (the failure off already ran), only the selector-2
 * restore if that off completed. Does not close the handle. */
int gusgu_shutdown(gusgu_dev *d, int fatal, const gusgu_result *last, const gusgu_hooks *h,
                   gusgu_result *res, gusgu_shutdown_info *si);

typedef struct gusgu_status_info {
    int read_ok;
    int refused;                    /* the gate refused (stream / settling) */
    int slow;                       /* a slow request stopped the read */
    int sel2_orig;                  /* -1 if not read */
    int sel2_restored;
    double settle_wait_ms;
    int gone;                       /* the camera was unplugged / re-enumerated (GUSGU_E_DISCONNECTED; exit_code 15) */
    int exit_code;                  /* protocol one-shot status: 0 ok, 4 stream not idle, 7/8 startup failures, 11 read/restore failed or slow,
                                       15 camera gone (handle dead; nothing more was sent) */
    char error[360];
} gusgu_status_info;
/* One-shot read for a short-lived process: stream check, settle wait (a new process has no history: a full settle
 * period), GET_LEN check, selector-2 read, full status read, selector 2 back to 0x2000. */
int gusgu_status_once(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *res, gusgu_status_info *si);

/* Selector 2 back to 0x2000 (where the camera keeps it) and read back, through the gate, without touching the light:
 * the tidy end of a short-lived process that changed the light (a one-shot CLI command). After a slow request it
 * waits out the pause first (as gusgu_status_once). Sends nothing if the init never ran. *restored: 1 yes, 0 failed,
 * -1 skipped (gate closed / not initialised). Returns GUSGU_OK or the gate / USB classification. */
int gusgu_restore_sel2(gusgu_dev *d, const gusgu_hooks *h, int *restored);

/* --------------------------------------------------------- light, friendly API ---- */
/* Thin wrappers over gusgu_exec(); same semantics and result. */
int gusgu_light_status(gusgu_dev *d, gusgu_result *res);
int gusgu_light_off(gusgu_dev *d, gusgu_result *res);
/* duty_or_bright: gusgu_min_duty()..98 (PWM) or GUSGU_BRIGHT. The other channel, if on, is switched off first. */
int gusgu_light_on(gusgu_dev *d, gusgu_channel ch, int duty_or_bright, gusgu_result *res);
int gusgu_light_set_duty(gusgu_dev *d, int duty, gusgu_result *res);   /* live, on the channel in PWM mode */
int gusgu_light_set_bright(gusgu_dev *d, int bright, gusgu_result *res);/* active channel: 1 bright mode, 0 PWM mode */
/* After video stopped (and settled): puts the PWM mode/duty registers the firmware's stop routine left back to rest. */
int gusgu_light_after_video(gusgu_dev *d, gusgu_result *res);
/* After a power cycle (block "cold-boot"): writes the PWM block constants the firmware's button routine writes, in its
 * order (cold_setlevel, then warm_setlevel): 0x2c81 00->04, 0x2c84 00->63, 0x2c8a 00->42, 0x2c05 00->01, 0x2c91 00->04,
 * 0x2c94 00->63, 0x2c9a 00->42; every write guarded (both switches re-read off, the register re-read 00) and read back.
 * Only from the pristine power-up state: both switches off, 0x2040 00, 0x20ff 04, 0x2c05 00 and every register of
 * 0x2c80-0x2c8c and 0x2c90-0x2c9c 00 (0x2c8d / 0x2c9d are hardware status, not checked); anything else is refused with
 * nothing written (GUSGU_E_REFUSED; "init-blocks refused: ..."), never repaired. Both blocks already as the button
 * leaves them: GUSGU_OK, noop, nothing written. The light stays off throughout (no switch, enable or mode register is
 * written). The first failing write stops it (no failure off, no repair: GUSGU_E_MISMATCH / the USB classification).
 * Success needs a fresh full read afterwards with mode off, rest, and both blocks "button"; then every light command
 * works as after a button cycle. */
int gusgu_light_init_blocks(gusgu_dev *d, gusgu_result *res);

/* Brightness levels: 0 % = off, 100 % = bright mode, 0 < pct < 100 -> PWM duty in [min_duty .. 98] through a curve.
 * The default curve and exponent are PROVISIONAL (chosen without measurements; to be tuned by eye on the real light). */
typedef enum gusgu_curve_type { GUSGU_CURVE_LINEAR = 0, GUSGU_CURVE_GAMMA = 1 } gusgu_curve_type;
#define GUSGU_DEFAULT_GAMMA 2.0
typedef struct gusgu_curve {
    gusgu_curve_type type;          /* GAMMA: duty = min + (98 - min) * (pct/100)^gamma, rounded, clamped */
    double gamma;                   /* 0 = GUSGU_DEFAULT_GAMMA */
} gusgu_curve;
#define GUSGU_CURVE_DEFAULT_INIT { GUSGU_CURVE_GAMMA, GUSGU_DEFAULT_GAMMA }
int gusgu_level_to_duty(const gusgu_curve *c, int min_duty, double pct);  /* 0 (off), GUSGU_BRIGHT, or min..98 */
double gusgu_duty_to_level(const gusgu_curve *c, int min_duty, int duty); /* inverse (0, 100 for bright) */
/* Light the channel at a level (0 -> off, 100 -> bright, else on at gusgu_level_to_duty(curve, min_duty(ch), pct)).
 * curve NULL: GUSGU_CURVE_DEFAULT_INIT. */
int gusgu_light_set_level(gusgu_dev *d, gusgu_channel ch, double pct, const gusgu_curve *curve, gusgu_result *res);

typedef struct gusgu_ramp {
    gusgu_channel channel;
    double from_pct, to_pct;        /* 0..100 */
    unsigned ms;                    /* duration, 0..600000 */
    gusgu_curve curve;              /* type LINEAR = linear in duty, GAMMA = even steps in level */
    gusgu_hooks hooks;              /* wait = cancellation hook; progress */
} gusgu_ramp;
/* Level ramp: brings the channel to from_pct (set_level), then duty steps on an absolute schedule in level space (one
 * pinned duty write per changed duty, read-back every 5th), ending with bright mode if to_pct == 100 or off if 0.
 * Every write is a write-table row; the gate is checked before every request; the stream stops it (light left at the
 * last duty). Returns GUSGU_E_CANCELLED if the hook stopped it. */
int gusgu_light_ramp(gusgu_dev *d, const gusgu_ramp *r, gusgu_result *res);

/* ----------------------------------------------- standard camera controls (CT/PU) ---- */
/* A thin module over the standard UVC Camera Terminal / Processing Unit controls (not vendor requests). They pass the
 * same stream gate as the light by default: during video they were seen to work once (GET-only, 2026-12-07 10:07),
 * which is thin evidence, and the hang mechanism is unknown. GUSGU_OPEN_CAMERA_UNGATED lets them through during video
 * at the caller's risk. macOS and sim only in 0.1 (Linux: GUSGU_E_UNSUPPORTED; use V4L2 controls there). */
typedef enum gusgu_cam_ctrl {
    GUSGU_CAM_BRIGHTNESS = 0, GUSGU_CAM_CONTRAST, GUSGU_CAM_HUE, GUSGU_CAM_SATURATION, GUSGU_CAM_SHARPNESS,
    GUSGU_CAM_GAMMA, GUSGU_CAM_WB_TEMPERATURE, GUSGU_CAM_WB_TEMPERATURE_AUTO, GUSGU_CAM_BACKLIGHT_COMPENSATION,
    GUSGU_CAM_POWER_LINE_FREQUENCY, GUSGU_CAM_AE_MODE, GUSGU_CAM_EXPOSURE_TIME_ABS, GUSGU_CAM_FOCUS_ABS,
    GUSGU_CAM_FOCUS_AUTO,
    GUSGU_CAM_NCTRL
} gusgu_cam_ctrl;
typedef struct gusgu_cam_desc {
    gusgu_cam_ctrl id;
    const char *name;               /* "brightness", "white-balance-temperature", ... (CLI names) */
    uint8_t unit, selector, len;    /* unit 1 = Camera Terminal, 2 = Processing Unit */
    int is_signed;
    int settable;
} gusgu_cam_desc;
const gusgu_cam_desc *gusgu_cam_describe(gusgu_cam_ctrl c);   /* NULL if out of range */
int gusgu_cam_from_name(const char *name);                    /* -1 if unknown */
typedef struct gusgu_cam_range {
    int has_min, has_max, has_res, has_def, has_info;
    int32_t min, max, res, def; uint8_t info;   /* as the camera answers (some controls stall on MIN/MAX) */
} gusgu_cam_range;
int gusgu_cam_get(gusgu_dev *d, gusgu_cam_ctrl c, int32_t *val);
int gusgu_cam_set(gusgu_dev *d, gusgu_cam_ctrl c, int32_t val);   /* checked against the camera's MIN/MAX when known */
int gusgu_cam_range_get(gusgu_dev *d, gusgu_cam_ctrl c, gusgu_cam_range *out);

/* ----------------------------------------------------------------- testing ---- */
/* Sim backend only (no-op elsewhere): fire the GUSGU_SIM_STREAM_AT triggers of kind 'c' (start of request line n) and
 * 's' (start of the shutdown). The library fires 'q', 'f', 'r', 'm' itself. */
void gusgu_sim_trigger(gusgu_dev *d, char kind, long n);

#ifdef __cplusplus
}
#endif
#endif /* GUSGU_H */
