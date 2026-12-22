/* transport_sim.c - the emulated camera (backend "sim"). No device access of any kind.
 *
 * A port of the reference helper's emulated camera (the prototype helper iokit_uvc.c, "Transport" and "Sim stream state and the
 * request audit" sections, rounds 12-14): the register file with its power-up / cold-boot state, fault injection
 * (GUSGU_SIM_FAIL_AT, DROP_WRITES, HANG_ON, SLOW_ON, SLOW_AT, FW_STOP, W3_TOGGLE, STOP_SLOW, COLD_BOOT, REGS), the device
 * file (SIM_DEVICE), the stream file and its triggers (SIM_STREAM, SIM_STREAM_AT), the emulated device's own observation
 * of the stream, and the request audit (SIM_AUDIT). Every variable is read with gusgu__env() (GUSGU_ prefix first, then
 * the legacy LIGHTLAB_ prefix). Diagnostics keep the helper's texts and go through gusgu__logf().
 *
 * New in the library (not in the helper): the Camera Terminal (unit 1) and Processing Unit (unit 2) controls of the real
 * camera (docs/g910-reference.md): cur/min/max/res/def/info/len, SET_CUR stored within min..max else stalled, and the
 * requests the real camera stalls stall here. Other units (3) keep the helper's behaviour: IN answers zeros, OUT stalls.
 *
 * GUSGU_OPEN_MONITOR: the stream part only (no register file, no device-file read, no save at close).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "internal.h"

/* Status codes as plain ints (IOKit values; the sim has no IOKit headers so it also builds on Linux). */
#define SIM_OK            0
#define SIM_NOT_RESPONDING ((int)0xe00002ed)   /* kIOReturnNotResponding */
#define SIM_STALLED       ((int)0xe000404f)    /* kIOUSBPipeStalled */
#define SIM_TIMEOUT       ((int)0xe00002d6)    /* kIOReturnTimeout */
#define SIM_NO_DEVICE     ((int)0xe00002c0)    /* kIOReturnNoDevice: the camera is gone / was re-enumerated */

/* The one piece of process-wide state of the sim: the previous sim handle of this process ended "gone" (GUSGU_SIM_GONE), so
 * the next sim open presents the camera as it is after a re-enumeration (power-up registers, cold-boot PWM block) and does
 * not fire GUSGU_SIM_GONE again. Consumed by that open. (A device file, if any, was saved as "cold-boot" at the close.) */
static int g_reenumerated = 0;

#define SEL_READ_ADDR  14
#define SEL_READ_CHUNK 22

/* ---- the standard controls of the real camera (docs/g910-reference.md, 2026-12-07) ---- */
typedef struct {
    uint8_t unit, sel, len;
    int is_signed;
    uint8_t info;
    int32_t cur, min, max, res, def;
    int has_minmax, has_res;       /* the real camera stalls GET_MIN/GET_MAX resp. GET_RES where 0 */
    int32_t set_lo, set_hi;        /* SET_CUR bounds (= min/max where the camera answers them) */
} sim_ctl;
static const sim_ctl SIM_CTL[] = {
    /* Camera Terminal (unit 1) */
    {1, 2, 1, 0, 0x03, 8, 0, 0, 9, 8, 0, 1, 1, 8},           /* AE_MODE: MIN/MAX stall; res 9 = modes 1 and 8 */
    {1, 4, 4, 0, 0x0f, 166, 3, 2047, 1, 166, 1, 1, 3, 2047},  /* EXPOSURE_TIME_ABS */
    {1, 6, 2, 0, 0x03, 340, 0, 1023, 1, 0, 1, 1, 0, 1023},    /* FOCUS_ABS */
    {1, 8, 1, 0, 0x03, 1, 0, 0, 1, 0, 0, 1, 0, 1},            /* FOCUS_AUTO: MIN/MAX stall */
    /* Processing Unit (unit 2) */
    {2, 2, 2, 1, 0x03, 0, -64, 64, 1, 0, 1, 1, -64, 64},      /* BRIGHTNESS */
    {2, 3, 2, 0, 0x03, 0, 0, 95, 1, 0, 1, 1, 0, 95},          /* CONTRAST */
    {2, 6, 2, 1, 0x03, 0, -2000, 2000, 1, 0, 1, 1, -2000, 2000}, /* HUE */
    {2, 7, 2, 0, 0x03, 32, 0, 100, 1, 32, 1, 1, 0, 100},      /* SATURATION */
    {2, 8, 2, 0, 0x03, 1, 1, 7, 1, 1, 1, 1, 1, 7},            /* SHARPNESS */
    {2, 9, 2, 0, 0x03, 100, 100, 300, 1, 100, 1, 1, 100, 300},/* GAMMA */
    {2, 10, 2, 0, 0x0f, 4600, 2800, 6500, 1, 4600, 1, 1, 2800, 6500}, /* WHITE_BALANCE_TEMPERATURE */
    {2, 1, 2, 0, 0x03, 0, 0, 1, 1, 0, 1, 1, 0, 1},            /* BACKLIGHT_COMPENSATION */
    {2, 5, 1, 0, 0x03, 1, 0, 2, 1, 1, 1, 1, 0, 2},            /* POWER_LINE_FREQUENCY */
    {2, 11, 1, 0, 0x03, 1, 0, 0, 0, 1, 0, 0, 0, 1},           /* WHITE_BALANCE_TEMPERATURE_AUTO: MIN/MAX/RES stall */
};
enum { NSIMCTL = sizeof SIM_CTL / sizeof SIM_CTL[0] };

/* PWM blocks as a button cycle to off leaves them (registers/00-off.tsv). */
static const struct { uint16_t a; uint8_t v; } SIM_BUTTON_OFF[] = {
    {0x2c81, 0x04}, {0x2c84, 0x63}, {0x2c8a, 0x42}, {0x2c8d, 0x5a}, {0x2c05, 0x01},
    {0x2c91, 0x04}, {0x2c94, 0x63}, {0x2c9a, 0x42}, {0x2c9d, 0x5a}};

typedef struct sim_trig { char kind; long n; char state[16]; int fired; } sim_trig;

typedef struct sim {
    gusgu_log_fn log; void *log_ctx;
    int monitor;
    double settle_ms;                       /* GUSGU_SIM_SETTLE_MS or -1 */
    /* device */
    uint8_t *reg;                           /* 64 KiB register file (NULL when monitor) */
    uint16_t sel2; uint32_t sel14;
    long fail_at, nreq, drop;
    long hang_reg, hang_val, hang_k, hang_left;
    long slow_reg, slow_val, slow_ms;
    long slow_at, slow_at_ms;
    int fw_stop, w3_toggle;
    long stop_slow_ms, stop_slow_win;
    int hung;
    long gone_at; int gone;                 /* GUSGU_SIM_GONE: from the n-th request every request fails at once (0 ms), gone */
    double susp_idle_ms, susp_resume_ms;    /* GUSGU_SIM_SUSPEND idle:resume (idle < 0: off) */
    double last_req_ms;                     /* mono time of the end of the previous request (of the open) */
    const char *dev_file;
    unsigned w3n;
    int32_t ctl_cur[NSIMCTL];
    /* stream and audit */
    const char *stream_file, *audit;
    char stream_mem[16];
    sim_trig trig[32]; int ntrig;
    /* the emulated device's own view of the stream */
    int simdev_streaming, simdev_stop_slow_armed;
    double simdev_stop_wall_ms;
} sim;

#define LOG(s, ...) gusgu__logf((s)->log, (s)->log_ctx, __VA_ARGS__)

/* ---------------------------------------------------------------- device ---- */
static void block_button_off(sim *s) {
    for (size_t i = 0; i < sizeof SIM_BUTTON_OFF / sizeof SIM_BUTTON_OFF[0]; i++) s->reg[SIM_BUTTON_OFF[i].a] = SIM_BUTTON_OFF[i].v;
}

/* Power-up state (registers/13-off-after-replug.tsv: 0x2c80-0x2c8c, 0x2c90-0x2c9c and 0x2c05 read 00, 0x2c8d/0x2c9d = 1a). */
static void power_up(sim *s, int cold_boot) {
    memset(s->reg, 0, 0x10000);
    s->reg[0x20ff] = 0x04;
    if (cold_boot) { s->reg[0x2c8d] = 0x1a; s->reg[0x2c9d] = 0x1a; }
    else block_button_off(s);
    /* GUSGU_SIM_REGS=<reg>:<val>[,...] (hex): presets applied at every emulated power-up, before a device file is read
     * (an `ok` device file replaces them). */
    const char *e = gusgu__env("SIM_REGS");
    for (const char *p = e; p && *p; ) {
        unsigned a, v; int k = 0;
        if (sscanf(p, "%x:%x%n", &a, &v, &k) == 2 && a < 0x10000 && v < 0x100) { s->reg[a] = (uint8_t)v; LOG(s, "sim: preset 0x%04x = %02x", a, v); }
        const char *q = strchr(p, ',');
        p = q ? q + 1 : NULL;
    }
}

static void dev_save(sim *s, const char *state) {
    if (!s->dev_file) return;
    FILE *f = fopen(s->dev_file, "w");
    if (!f) { LOG(s, "sim: cannot write %s: %s", s->dev_file, strerror(errno)); return; }
    fprintf(f, "%s\n", state);
    if (!strcmp(state, "ok")) for (unsigned a = 0x2000; a <= 0x2fff; a++) if (s->reg[a]) fprintf(f, "%04x %02x\n", a, s->reg[a]);
    fclose(f);
}

/* ---------------------------------------------------------------- stream ---- */
static void stream_set(sim *s, const char *state) {
    if (!s->stream_file) { snprintf(s->stream_mem, sizeof s->stream_mem, "%s", state); return; }
    if (!strcmp(state, "missing")) { unlink(s->stream_file); return; }
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", s->stream_file, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) { LOG(s, "sim: cannot write %s: %s", tmp, strerror(errno)); return; }
    fprintf(f, "%s\n", state);
    fclose(f);
    if (rename(tmp, s->stream_file)) LOG(s, "sim: cannot rename %s: %s", tmp, strerror(errno));
}

static void fire(sim *s, char kind, long n) {
    for (int i = 0; i < s->ntrig; i++) {
        sim_trig *t = &s->trig[i];
        if (t->fired || t->kind != kind || ((kind == 'q' || kind == 'c' || kind == 'r' || kind == 'm') && t->n != n)) continue;
        t->fired = 1;
        stream_set(s, t->state);
        LOG(s, "sim: stream state -> %s (trigger %c%ld)", t->state, kind == 'q' ? ' ' : kind, n);
    }
}

static void stream_init(sim *s) {
    const char *e;
    snprintf(s->stream_mem, sizeof s->stream_mem, "idle");
    if ((e = gusgu__env("SIM_STREAM"))) s->stream_file = e;
    if ((e = gusgu__env("SIM_AUDIT"))) s->audit = e;
    if ((e = gusgu__env("SIM_STREAM_AT"))) {
        char buf[512]; snprintf(buf, sizeof buf, "%s", e);
        for (char *p = strtok(buf, ","); p && s->ntrig < 32; p = strtok(NULL, ",")) {
            char *colon = strchr(p, ':');
            if (!colon) { LOG(s, "sim: bad LIGHTLAB_SIM_STREAM_AT entry %s", p); continue; }
            *colon = 0;
            sim_trig *t = &s->trig[s->ntrig];
            memset(t, 0, sizeof *t);
            if (*p >= '0' && *p <= '9') { t->kind = 'q'; t->n = strtol(p, NULL, 10); }
            else { t->kind = *p; t->n = strtol(p + 1, NULL, 10); }
            if (!t->kind || !strchr("qcsfrm", t->kind)) { LOG(s, "sim: bad trigger %s", p); continue; }
            snprintf(t->state, sizeof t->state, "%s", colon + 1);
            if (strcmp(t->state, "idle") && strcmp(t->state, "running") && strcmp(t->state, "error") && strcmp(t->state, "missing")) { LOG(s, "sim: bad state %s", t->state); continue; }
            s->ntrig++;
        }
    }
    LOG(s, "sim: stream file %s, %d trigger(s), audit %s", s->stream_file ? s->stream_file : "(memory, idle)", s->ntrig, s->audit ? s->audit : "-");
}

/* The emulated camera's own view of its stream (round 13). It learns the stream state when the library asks the sim "OS"
 * (every gate check, every poll), which is before any request can reach it after a change. running -> idle: the
 * firmware's stream-stop routine (FW_STOP) and the slow first request after it (STOP_SLOW). The stop is timed from the
 * stream file's mtime (when it was written idle), not from when the library noticed it. */
static void simdev_observe(sim *s, const char *tok) {
    if (!strcmp(tok, "running")) { s->simdev_streaming = 1; return; }
    if (strcmp(tok, "idle") || !s->simdev_streaming) return;
    s->simdev_streaming = 0;
    s->simdev_stop_wall_ms = gusgu__wall_ms();
    struct stat sb;
    if (s->stream_file && stat(s->stream_file, &sb) == 0) {
#if defined(__APPLE__)
        s->simdev_stop_wall_ms = sb.st_mtimespec.tv_sec * 1e3 + sb.st_mtimespec.tv_nsec / 1e6;
#else
        s->simdev_stop_wall_ms = sb.st_mtim.tv_sec * 1e3 + sb.st_mtim.tv_nsec / 1e6;
#endif
    }
    s->simdev_stop_slow_armed = s->stop_slow_ms > 0;
    if (s->fw_stop && s->reg) {
        uint8_t c = s->reg[0x2050], p = s->reg[0x2c80], w = s->reg[0x204c], wp = s->reg[0x2c90];
        s->reg[0x2050] &= (uint8_t)~0x04; s->reg[0x2c80] &= (uint8_t)~0x01; s->reg[0x204c] &= (uint8_t)~0x0c;
        s->reg[0x2c90] &= (uint8_t)~0x01;   /* warm_off (round 14): 0x204c &= ~04; 0x2c90 &= ~01 */
        LOG(s, "sim: emulated firmware stream-stop routine: 0x2050 %02x->%02x, 0x2c80 %02x->%02x, 0x204c %02x->%02x, 0x2c90 %02x->%02x "
               "(0x2c83 %02x, 0x2c8a %02x, 0x2c93 %02x, 0x2c9a %02x kept)",
            c, s->reg[0x2050], p, s->reg[0x2c80], w, s->reg[0x204c], wp, s->reg[0x2c90],
            s->reg[0x2c83], s->reg[0x2c8a], s->reg[0x2c93], s->reg[0x2c9a]);
    }
    if (s->simdev_stop_slow_armed) LOG(s, "sim: the first request within %ld ms of this stream stop will take %ld ms", s->stop_slow_win, s->stop_slow_ms);
}

/* The first token of the stream file (or the in-memory state); returns 0, or -1 with errno text in err if unreadable. */
static int read_tok(sim *s, char tok[32], char *err, size_t en) {
    tok[0] = 0;
    if (!s->stream_file) { snprintf(tok, 32, "%s", s->stream_mem); return 0; }
    FILE *f = fopen(s->stream_file, "r");
    if (!f) { snprintf(err, en, "%s", strerror(errno)); return -1; }
    if (fscanf(f, "%31s", tok) != 1) tok[0] = 0;
    fclose(f);
    return 0;
}

static int sim_stream_query(void *st, gusgu_stream_info *o) {
    sim *s = st;
    double t0 = gusgu__mono_ms();
    o->state = GUSGU_STREAM_UNKNOWN;
    snprintf(o->source, sizeof o->source, "sim");
    char tok[32], err[80] = "";
    if (read_tok(s, tok, err, sizeof err)) {
        snprintf(o->why, sizeof o->why, "sim: stream file missing or unreadable (%s)", err);
        o->query_ms = gusgu__mono_ms() - t0;
        return o->state;
    }
    simdev_observe(s, tok);
    if (!strcmp(tok, "idle")) { o->state = GUSGU_STREAM_IDLE; snprintf(o->why, sizeof o->why, "sim: idle"); }
    else if (!strcmp(tok, "running")) { o->state = GUSGU_STREAM_RUNNING; snprintf(o->why, sizeof o->why, "sim: running"); }
    else if (!strcmp(tok, "error")) snprintf(o->why, sizeof o->why, "sim: stream query failed (file says error)");
    else snprintf(o->why, sizeof o->why, "sim: stream file unparsable (%.20s)", tok);
    o->query_ms = gusgu__mono_ms() - t0;
    return o->state;
}

/* What the emulated device sees: read straight from the stream file, independent of the gate and of the code above. */
static const char *audit_stream(sim *s) {
    char tok[32], err[8];
    if (read_tok(s, tok, err, sizeof err)) tok[0] = 0;
    return !strcmp(tok, "idle") ? "idle" : !strcmp(tok, "running") ? "running" : "unknown";
}

static void sim_hook(void *st, char kind, long n) { fire((sim *)st, kind, n); }

/* ---------------------------------------------------------------- requests ---- */
/* A delay at or above the request's completion timeout cannot "complete late" on a real bus: the host gives up at the
 * timeout and the request fails (kIOReturnTimeout). Shorter delays complete normally. */
static int sim_delay(const gusgu_tp_req *r, double ms) {
    double to = r->timeout_ms ? (double)r->timeout_ms : (double)GUSGU_REQUEST_TIMEOUT_MS;
    if (ms <= 0) return 0;
    if (ms >= to) { gusgu__sleep_ms(to); return 1; }
    gusgu__sleep_ms(ms);
    return 0;
}

static void put_le(uint8_t *b, uint16_t len, int32_t v) { for (uint16_t i = 0; i < len && i < 4; i++) b[i] = (uint8_t)((uint32_t)v >> (8 * i)); }
static int32_t get_le(const uint8_t *b, uint16_t len, int is_signed) {
    uint32_t v = 0;
    for (uint16_t i = 0; i < len && i < 4; i++) v |= (uint32_t)b[i] << (8 * i);
    if (is_signed && len < 4 && (v & (1u << (8 * len - 1)))) v |= ~0u << (8 * len);
    return (int32_t)v;
}

/* Units 1 (Camera Terminal) and 2 (Processing Unit): the camera's standard controls. */
static int ctl_request(sim *s, gusgu_tp_req *r) {
    int idx = -1;
    for (int i = 0; i < NSIMCTL; i++) if (SIM_CTL[i].unit == r->unit && SIM_CTL[i].sel == r->selector) { idx = i; break; }
    if (idx < 0) return SIM_STALLED;                       /* a control the camera does not have: INFO stalls */
    const sim_ctl *c = &SIM_CTL[idx];
    uint8_t *b = r->data; uint16_t len = r->len;
    if (r->request == GUSGU__SET_CUR) {
        if (len != c->len || !(c->info & 0x02)) return SIM_STALLED;
        int32_t v = get_le(b, len, c->is_signed);
        if (v < c->set_lo || v > c->set_hi) return SIM_STALLED;
        if (c->unit == 1 && c->sel == 2 && v != 1 && v != 8) return SIM_STALLED;   /* AE_MODE: only the modes res (9) lists */
        s->ctl_cur[idx] = v;
        return SIM_OK;
    }
    if (len) memset(b, 0, len);
    switch (r->request) {
    case GUSGU__GET_LEN:  if (len < 2) return SIM_STALLED; b[0] = c->len; b[1] = 0; return SIM_OK;
    case GUSGU__GET_INFO: if (len < 1) return SIM_STALLED; b[0] = c->info; return SIM_OK;
    case GUSGU__GET_CUR: if (len != c->len) return SIM_STALLED; put_le(b, len, s->ctl_cur[idx]); return SIM_OK;
    case GUSGU__GET_MIN: if (len != c->len || !c->has_minmax) return SIM_STALLED; put_le(b, len, c->min); return SIM_OK;
    case GUSGU__GET_MAX: if (len != c->len || !c->has_minmax) return SIM_STALLED; put_le(b, len, c->max); return SIM_OK;
    case GUSGU__GET_RES: if (len != c->len || !c->has_res) return SIM_STALLED; put_le(b, len, c->res); return SIM_OK;
    case GUSGU__GET_DEF: if (len != c->len) return SIM_STALLED; put_le(b, len, c->def); return SIM_OK;
    default: return SIM_STALLED;
    }
}

static int request_inner(sim *s, gusgu_tp_req *r) {
    gusgu__sleep_ms(3);
    s->nreq++;
    if (s->slow_at > 0 && s->nreq == s->slow_at && sim_delay(r, (double)s->slow_at_ms)) return SIM_TIMEOUT;
    if (s->simdev_stop_slow_armed) {   /* the first request after a stream stop (SIM_STOP_SLOW) */
        s->simdev_stop_slow_armed = 0;
        double since = gusgu__wall_ms() - s->simdev_stop_wall_ms;
        if (since <= (double)s->stop_slow_win) {
            LOG(s, "sim: first request %.0f ms after the stream stop: the emulated camera takes %ld ms to answer", since, s->stop_slow_ms);
            if (sim_delay(r, (double)s->stop_slow_ms)) return SIM_TIMEOUT;
        }
    }
    if (s->hung) return SIM_NOT_RESPONDING;
    if (s->hang_left >= 0) {
        if (s->hang_left == 0) { s->hung = 1; dev_save(s, "hung"); LOG(s, "sim: the emulated device stopped answering (LIGHTLAB_SIM_HANG_ON)"); return SIM_NOT_RESPONDING; }
        s->hang_left--;
    }
    if (s->fail_at > 0 && s->nreq >= s->fail_at) return SIM_NOT_RESPONDING;
    uint8_t sel = r->selector, *b = r->data;
    uint16_t len = r->len;
    int in = r->request != GUSGU__SET_CUR;
    if (r->unit == 1 || r->unit == 2) return ctl_request(s, r);
    if (in) {
        if (len) memset(b, 0, len);
        if (r->unit != GUSGU__XU4) return SIM_OK;          /* other units read zeros */
        if (r->request == GUSGU__GET_LEN && len >= 2) {
            int L = sel == GUSGU__SEL_REG_ADDR ? 2 : sel == GUSGU__SEL_REG_DATA ? 1 : sel == SEL_READ_ADDR ? 4 : sel == SEL_READ_CHUNK ? 64 : 0;
            if (!L) return SIM_STALLED;
            b[0] = (uint8_t)L; b[1] = 0;
            return SIM_OK;
        }
        if (r->request == GUSGU__GET_INFO && len >= 1 && (sel == GUSGU__SEL_REG_ADDR || sel == GUSGU__SEL_REG_DATA || sel == SEL_READ_ADDR || sel == SEL_READ_CHUNK)) { b[0] = 0x03; return SIM_OK; }
        if (r->request != GUSGU__GET_CUR) return SIM_STALLED;
        if (sel == GUSGU__SEL_REG_ADDR && len == 2) { b[0] = (uint8_t)(s->sel2 & 0xff); b[1] = (uint8_t)(s->sel2 >> 8); }
        else if (sel == GUSGU__SEL_REG_DATA && len == 1) {
            b[0] = s->reg[s->sel2];
            /* GUSGU_SIM_W3_TOGGLE=1 (round 14): under warm PWM, 0x204c bit 3 alternates per read (pin level) */
            if (s->sel2 == 0x204c && s->w3_toggle && (b[0] & 0x04) && (s->reg[0x2c90] & 0x01))
                b[0] = (uint8_t)((b[0] & ~0x08) | ((s->w3n++ & 1) ? 0x08 : 0x00));
        }
        else if (sel == SEL_READ_ADDR && len == 4) for (int i = 0; i < 4; i++) b[i] = (uint8_t)(s->sel14 >> (8 * i));
        else if (sel == SEL_READ_CHUNK && len == 64) { /* zeros */ }
        else return SIM_STALLED;
        return SIM_OK;
    }
    if (r->unit != GUSGU__XU4) return SIM_STALLED;         /* OUT: SET_CUR on XU4 (and CT/PU above) only */
    if (sel == GUSGU__SEL_REG_ADDR && len == 2) s->sel2 = (uint16_t)(b[0] | (b[1] << 8));
    else if (sel == SEL_READ_ADDR && len == 4) s->sel14 = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    else if (sel == GUSGU__SEL_REG_DATA && len == 1) {
        uint8_t v = b[0];
        if (s->slow_ms > 0 && (long)s->sel2 == s->slow_reg && (long)b[0] == s->slow_val && sim_delay(r, (double)s->slow_ms)) return SIM_TIMEOUT;
        if ((long)s->sel2 == s->drop) return SIM_OK;
        if (s->sel2 == 0x204c) v = (v & 0x04) ? (uint8_t)(v | 0x08) : (uint8_t)(v & (uint8_t)~0x08);   /* bit 3 follows bit 2 (as observed) */
        s->reg[s->sel2] = v;
        if (s->hang_left < 0 && (long)s->sel2 == s->hang_reg && (long)b[0] == s->hang_val) {
            s->hang_left = s->hang_k;
            LOG(s, "sim: hang armed by 0x%04x = %02x: %ld more requests answer", s->sel2, b[0], s->hang_k);
        }
    } else return SIM_STALLED;
    return SIM_OK;
}

static int sim_request(void *st, gusgu_tp_req *r) {
    sim *s = st;
    if (!s->reg) return SIM_STALLED;                       /* MONITOR: no request can reach the emulated camera */
    const char *ss = audit_stream(s);                      /* at the moment the device receives the request */
    const char *gs = r->gate_state ? r->gate_state : "none";
    double at_us = (gusgu__mono_ms() - r->gate_mono_ms) * 1000.0;
    struct timeval tv; gettimeofday(&tv, NULL);
    int rc;
    if (s->gone || (s->gone_at > 0 && s->nreq + 1 >= s->gone_at)) {
        /* GUSGU_SIM_GONE: the OS answers "no such device" at once, from the n-th request on. Not a hang: no delay, never
         * "hung" in the device file (the close saves "cold-boot": a re-enumerated camera). */
        if (!s->gone) LOG(s, "sim: the emulated camera is gone from request %ld on (GUSGU_SIM_GONE): every request fails at once with 0x%08x", s->nreq + 1, (unsigned)SIM_NO_DEVICE);
        s->gone = 1; s->nreq++;
        r->gone = 1;
        rc = SIM_NO_DEVICE;
    } else {
        double now = gusgu__mono_ms();
        if (s->susp_idle_ms >= 0 && now - s->last_req_ms > s->susp_idle_ms) {
            /* GUSGU_SIM_SUSPEND: the camera was runtime-suspended; this request pays the resume (it can time out like any delay) */
            r->resumed = 1;
            LOG(s, "sim: idle for %.0f ms (> %.0f ms): the emulated camera resumes, this request takes %.0f ms longer", now - s->last_req_ms, s->susp_idle_ms, s->susp_resume_ms);
            if (sim_delay(r, s->susp_resume_ms)) { s->last_req_ms = gusgu__mono_ms(); s->nreq++; rc = SIM_TIMEOUT; goto done; }
        }
        rc = request_inner(s, r);
        s->last_req_ms = gusgu__mono_ms();
    }
done:
    if (s->audit) {
        int in = r->request != GUSGU__SET_CUR;
        const char *nm = r->request == GUSGU__SET_CUR ? "SET_CUR" : r->request == GUSGU__GET_CUR ? "GET_CUR" : r->request == GUSGU__GET_MIN ? "GET_MIN" :
                         r->request == GUSGU__GET_MAX ? "GET_MAX" : r->request == GUSGU__GET_RES ? "GET_RES" : r->request == GUSGU__GET_LEN ? "GET_LEN" :
                         r->request == GUSGU__GET_INFO ? "GET_INFO" : r->request == GUSGU__GET_DEF ? "GET_DEF" : "OTHER";
        char hx[140] = "";
        for (int i = 0; i < r->len && i < 32; i++) sprintf(hx + strlen(hx), "%02x", r->data[i]);
        char line[512];
        int n = snprintf(line, sizeof line, "{\"t_ms\":%lld,\"pid\":%d,\"dir\":\"%s\",\"req\":\"%s\",\"unit\":%u,\"sel\":%u,\"value\":\"%s\",\"stream\":\"%s\",\"gate\":\"%s\",\"gate_age_us\":%.0f,\"rc\":\"0x%08x\"}\n",
                         (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000, (int)getpid(), in ? "in" : "out", nm, r->unit, r->selector, hx, ss,
                         gs, at_us, (unsigned)rc);
        int fd = open(s->audit, O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd >= 0) { if (write(fd, line, (size_t)n) < 0) LOG(s, "sim: audit write failed"); close(fd); }
        else LOG(s, "sim: cannot open audit file %s: %s", s->audit, strerror(errno));
    }
    return rc;
}

/* ---------------------------------------------------------------- open / close ---- */
static int sim_open(void **state, const gusgu_tp_env *env, gusgu_device_info *info, char *err, size_t errlen) {
    sim *s = calloc(1, sizeof *s);
    if (!s) { snprintf(err, errlen, "sim: out of memory"); return GUSGU_E_INTERNAL; }
    s->log = env->log; s->log_ctx = env->log_ctx;
    s->monitor = (env->flags & GUSGU_OPEN_MONITOR) != 0;
    s->settle_ms = -1;
    s->hang_k = 40; s->hang_left = -1; s->drop = -1; s->hang_reg = -1; s->hang_val = -1; s->slow_reg = -1; s->slow_val = -1;
    s->stop_slow_win = 1000; s->simdev_stop_wall_ms = -1; s->sel2 = GUSGU__SEL2_HOME;
    for (int i = 0; i < NSIMCTL; i++) s->ctl_cur[i] = SIM_CTL[i].cur;

    /* GUSGU_SIM_SETTLE_MS (0..10000; replaces the settle period; test harness only) */
    const char *e = gusgu__env("SIM_SETTLE_MS");
    if (e) {
        char *end = NULL; double v = strtod(e, &end);
        if (!end || *end || v < 0 || v > 10000) {
            snprintf(err, errlen, "LIGHTLAB_SIM_SETTLE_MS must be 0..10000 (got %s)", e);
            free(s);
            return GUSGU_E_INVALID;
        }
        s->settle_ms = v;
        LOG(s, "sim: settle period %.0f ms (LIGHTLAB_SIM_SETTLE_MS; the real value is %.0f ms)", v, (double)GUSGU_SETTLE_MS);
    }

    if (!s->monitor) {
        s->reg = calloc(0x10000, 1);
        if (!s->reg) { snprintf(err, errlen, "sim: out of memory"); free(s); return GUSGU_E_INTERNAL; }
        int reenum = g_reenumerated;   /* the previous handle of this process was gone: this open is the re-enumerated camera */
        g_reenumerated = 0;
        power_up(s, reenum || ((e = gusgu__env("SIM_COLD_BOOT")) && !strcmp(e, "1")));
        if (reenum) LOG(s, "sim: re-enumerated camera: power-up register state with the cold-boot PWM block (the previous handle was gone)");
        s->susp_idle_ms = -1;
        if ((e = gusgu__env("SIM_GONE")) && !reenum) {
            char *end = NULL; long v = strtol(e, &end, 10);
            if (!end || *end || v < 1) {
                snprintf(err, errlen, "LIGHTLAB_SIM_GONE must be a request number >= 1 (got %s)", e);
                free(s->reg); free(s);
                return GUSGU_E_INVALID;
            }
            s->gone_at = v;
        }
        if ((e = gusgu__env("SIM_SUSPEND"))) {
            double a = -1, b = -1; int k = 0;
            if (sscanf(e, "%lf:%lf%n", &a, &b, &k) != 2 || e[k] || a < 0 || b < 0 || a > 600000 || b > 600000) {
                snprintf(err, errlen, "LIGHTLAB_SIM_SUSPEND must be <idle_ms>:<resume_ms> (0..600000, got %s)", e);
                free(s->reg); free(s);
                return GUSGU_E_INVALID;
            }
            s->susp_idle_ms = a; s->susp_resume_ms = b;
        }
        s->last_req_ms = gusgu__mono_ms();
        if ((e = gusgu__env("SIM_FAIL_AT"))) s->fail_at = strtol(e, NULL, 10);
        if ((e = gusgu__env("SIM_DROP_WRITES"))) s->drop = strtol(e, NULL, 16);
        if ((e = gusgu__env("SIM_HANG_ON")) && sscanf(e, "%lx:%lx:%ld", &s->hang_reg, &s->hang_val, &s->hang_k) < 2) s->hang_reg = -1;
        if ((e = gusgu__env("SIM_SLOW_ON")) && sscanf(e, "%lx:%lx:%ld", &s->slow_reg, &s->slow_val, &s->slow_ms) != 3) s->slow_ms = 0;
        if ((e = gusgu__env("SIM_SLOW_AT")) && sscanf(e, "%ld:%ld", &s->slow_at, &s->slow_at_ms) != 2) s->slow_at = 0;
        if ((e = gusgu__env("SIM_FW_STOP")) && !strcmp(e, "1")) s->fw_stop = 1;
        if ((e = gusgu__env("SIM_W3_TOGGLE")) && !strcmp(e, "1")) s->w3_toggle = 1;
        if ((e = gusgu__env("SIM_STOP_SLOW")) && sscanf(e, "%ld:%ld", &s->stop_slow_ms, &s->stop_slow_win) < 1) s->stop_slow_ms = 0;
        if ((e = gusgu__env("SIM_DEVICE"))) {
            s->dev_file = e;
            FILE *f = fopen(e, "r");
            char line[64];
            if (f && fgets(line, sizeof line, f)) {
                if (!strncmp(line, "hung", 4)) { s->hung = 1; LOG(s, "sim: device file says hung: no request is answered until a replug"); }
                else if (!strncmp(line, "cold-boot", 9)) { power_up(s, 1); LOG(s, "sim: device file says cold-boot (replugged)"); }
                else if (!strncmp(line, "ok", 2)) {
                    memset(s->reg, 0, 0x10000);
                    unsigned a, v;
                    while (fgets(line, sizeof line, f)) if (sscanf(line, "%x %x", &a, &v) == 2 && a < 0x10000 && v < 0x100) s->reg[a] = (uint8_t)v;
                    LOG(s, "sim: device state restored from %s", e);
                }
            }
            if (f) fclose(f);
        }
    }
    stream_init(s);
    if (!s->monitor)
        LOG(s, "sim: fail_at %ld, drop %lx, hang_on %lx:%lx:+%ld, slow_on %lx:%lx:%ldms, slow_at %ld:%ldms, fw_stop %d, stop_slow %ldms/%ldms, cold-boot %s, device file %s",
            s->fail_at, s->drop, s->hang_reg, s->hang_val, s->hang_k, s->slow_reg, s->slow_val, s->slow_ms,
            s->slow_at, s->slow_at_ms, s->fw_stop, s->stop_slow_ms, s->stop_slow_win, s->reg[0x2c05] ? "no" : "yes", s->dev_file ? s->dev_file : "-");

    memset(info, 0, sizeof *info);
    snprintf(info->backend, sizeof info->backend, "sim");
    info->sim = 1; info->vid = 0x1bcf; info->pid = 0x2cb4;
    info->location_id = -1; info->session_id = -1;
    snprintf(info->stream_source, sizeof info->stream_source, "sim");
    *state = s;
    return GUSGU_OK;
}

static void sim_close(void *st) {
    sim *s = st;
    if (!s) return;
    if (s->gone) { g_reenumerated = 1; dev_save(s, "cold-boot"); }   /* a gone camera comes back re-enumerated (never "hung") */
    else if (!s->monitor) dev_save(s, s->hung ? "hung" : "ok");   /* the emulated device keeps its registers for the next process */
    free(s->reg);
    free(s);
}

static double sim_settle_override_ms(void *st) { return ((sim *)st)->settle_ms; }
static int sim_button_cycle(void *st) { sim *s = st; if (!s->reg) return -1; block_button_off(s); return 0; }

const gusgu_transport_ops gusgu__tp_sim = {
    "sim", sim_open, sim_close, sim_request, sim_stream_query, sim_hook, sim_settle_override_ms, sim_button_cycle
};
