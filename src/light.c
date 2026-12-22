/* light.c - the lightlab commands of libgusgu: status read, every cmd_*, the off sequence, the failure policy, the
 * duty-space ramp, sample, after-video, and gusgu_exec(). Port of iokit_uvc.c lines 1003-1005, 1318-1930 and the
 * device part of handle_line (2010-2142). Behaviour (request sequences, texts, classification) is the helper's.
 * Session functions (startup / quit / shutdown / status_once), the friendly wrappers and the level ramp are in
 * light_session.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "core.h"

#define SV(s, a) gusgu__sv((s), (a))
#define DUTY_REG GUSGU__DUTY_REG
#define WDUTY_REG GUSGU__WDUTY_REG
#define IS_MODE(s, M) (gusgu__mode_of(s) == GUSGU_MODE_##M)
#define USB_RES (d->gone ? "gone" : "usb-error")   /* ramp / sample result after a request failure */
#define USB_TAG gusgu__usb_tag(d)   /* "usb-error: ", or "gone: " when the handle is dead (camera unplugged / re-enumerated) */
#define RAMP_RB_EVERY 5

static int idx_of(uint16_t a) { return gusgu__status_index(a); }

/* ------------------------------------------------------------------ state read ---- */
int gusgu__read_status(gusgu_dev *d, gusgu_light_state *s, const char *why) {
    size_t n; const uint16_t *regs = gusgu_status_regs(&n);
    memset(s, 0, sizeof *s);
    for (size_t i = 0; i < n; i++) {
        gusgu__step_set(d, "%s (read 0x%04x, %d of %d)", why, regs[i], (int)i + 1, (int)n);
        int rc = gusgu__rd(d, regs[i], &s->v[i]);
        if (rc) { s->valid = 0; return rc; }
    }
    s->valid = 1; s->full = 1;
    s->mono_ms = gusgu__mono_ms();
    gusgu__ts(s->ts);
    gusgu__state_sync(s);
    d->last = *s;
    return 0;
}

/* The result's state: kind 1 = full read, 2 = partial (duty fast path). */
void gusgu__set_cst(gusgu_result *c, const gusgu_light_state *s, int kind) {
    c->state = *s;
    c->state.full = kind == 1;
    gusgu__state_sync(&c->state);
    c->state_kind = kind;
}

const char *gusgu__gate_result(const gusgu_dev *d) { return d->gate_kind == GUSGU__GATE_SLOW ? "slow" : "stream"; }

/* --------------------------------------------------------------- result plumbing ---- */
void gusgu__result_begin(gusgu_dev *d, gusgu_result *c, const char *label) {
    memset(c, 0, sizeof *c);
    c->t0_mono_ms = gusgu__mono_ms();
    c->ok = 1;
    gusgu__call_begin(d, label);
}

static void cls(gusgu_result *c, int e) { if (!c->err) c->err = e; }
static int usb_cls(const gusgu_dev *d) { return d->gone ? GUSGU_E_DISCONNECTED : d->last_rc == GUSGU__RC_POLICY ? GUSGU_E_INTERNAL : GUSGU_E_DEVICE_GONE; }
static int wr_cls(const gusgu_dev *d, int r) {
    return r == GUSGU__WR_USB ? usb_cls(d) : r == GUSGU__WR_MISMATCH ? GUSGU_E_MISMATCH : r == GUSGU__WR_GATE ? gusgu__gate_class(d) : GUSGU_E_REFUSED;
}

int gusgu__classify(gusgu_dev *d, gusgu_result *c) {
    int e;
    if (c->ok) {
        e = GUSGU_OK;
        if (c->has_ramp && c->ramp.result && (!strcmp(c->ramp.result, "interrupted") || !strcmp(c->ramp.result, "signal"))) e = GUSGU_E_CANCELLED;
        if (c->has_sample && c->sample.result && !strcmp(c->sample.result, "interrupted")) e = GUSGU_E_CANCELLED;
    } else if (c->err) e = c->err;
    else e = c->usb ? usb_cls(d) : c->gate ? gusgu__gate_class(d) : GUSGU_E_REFUSED;
    if (d->gone && c->usb) {   /* a dead handle overrides any other classification; its error text always starts "gone: " */
        c->gone = 1; e = GUSGU_E_DISCONNECTED;
        if (strncmp(c->error, "gone: ", 6)) {
            char t[sizeof c->error];
            snprintf(t, sizeof t, "gone: %.*s", (int)sizeof t - 7, c->error[0] ? c->error : "the camera was unplugged or re-enumerated");
            memcpy(c->error, t, sizeof c->error);
        }
    }
    c->err = e;
    c->req = d->rq;
    return e;
}

static int any_sent(const gusgu_result *c) { for (int i = 0; i < c->nwrites; i++) if (c->writes[i].sent) return 1; return 0; }

int gusgu__do_w(gusgu_dev *d, gusgu_result *c, uint16_t reg, uint8_t pre, uint8_t nv, unsigned how) {
    gusgu_write spare;
    gusgu_write *w = c->nwrites < GUSGU__MAXW ? &c->writes[c->nwrites] : &spare;
    double at = gusgu__mono_ms() - c->t0_mono_ms;
    int r = gusgu__light_write(d, reg, pre, nv, how, w);
    w->at_ms = at;
    if (c->nwrites < GUSGU__MAXW) c->nwrites++;
    if (r == GUSGU__WR_USB) c->usb = 1;
    if (r == GUSGU__WR_GATE) c->gate = 1;
    return r;
}
#define do_w(c, a, p, n, how) gusgu__do_w(d, (c), (a), (p), (n), (how))

int gusgu__refuse(gusgu_dev *d, gusgu_result *c, int cl, const char *fmt, ...) {
    c->ok = 0; c->refused = !any_sent(c);
    cls(c, cl);
    va_list ap; va_start(ap, fmt); vsnprintf(c->error, sizeof c->error, fmt, ap); va_end(ap);
    return GUSGU__WR_REFUSED;
}
#define refuse(c, cl, ...) gusgu__refuse(d, (c), (cl), __VA_ARGS__)

/* ----------------------------------------------------------------- off sequence ---- */
/* Off, safe order: warm switch, warm PWM enable, warm mode, warm duty back to rest; cold switch (stops on any failure
 * here: clearing 0x2c80/0x2c83 with the switch still on could go to full brightness); cold PWM enable; cold mode; duty
 * back to rest. Each step only if needed. Stops at the first failure. */
int gusgu__off_sequence(gusgu_dev *d, gusgu_result *c) {
    uint8_t v; int rc, r; char gm[280];
#define OFF_RD(a) do { gusgu__step_set(d, "off sequence: read 0x%04x", (a)); if ((rc = gusgu__rd(d, (a), &v))) { \
    if (rc == GUSGU__RC_GATE) { c->gate = 1; snprintf(c->off_error, sizeof c->off_error, "%s; off stopped, light left as is", gusgu__gate_msg(d, gm, sizeof gm)); return GUSGU__WR_GATE; } \
    c->usb = 1; snprintf(c->off_error, sizeof c->off_error, "%soff: read 0x%04x: IOReturn 0x%08x", USB_TAG, (a), (unsigned)rc); return GUSGU__WR_USB; } } while (0)
#define OFF_W(a, p, n) do { if ((r = do_w(c, (a), (p), (n), GUSGU__LW_GUARDED))) { \
    const char *we = c->nwrites ? c->writes[c->nwrites - 1].error : ""; \
    if (r == GUSGU__WR_GATE) snprintf(c->off_error, sizeof c->off_error, "%s; off stopped, light left as is", gusgu__gate_msg(d, gm, sizeof gm)); \
    else snprintf(c->off_error, sizeof c->off_error, "%soff: 0x%04x %02x -> %02x: %s", r == GUSGU__WR_USB ? USB_TAG : "", (a), (p), (n), we); \
    return r; } } while (0)
    OFF_RD(0x204c);
    if (v & 0x04) OFF_W(0x204c, v, (uint8_t)(v & ~0x04));   /* bit 2 only: 04->00 or 0c->08 (bit 3 hardware) */
    OFF_RD(0x2c90);
    if (v & 0x01) OFF_W(0x2c90, v, (uint8_t)(v & ~0x01));
    OFF_RD(0x2c93);
    if (v == 0x03) OFF_W(0x2c93, 0x03, 0x00);
    OFF_RD(WDUTY_REG);
    if (v != GUSGU_DUTY_REST) {
        if (gusgu__duty_in(v)) OFF_W(WDUTY_REG, v, GUSGU_DUTY_REST);
        else GUSGU__LOG(d, "off: 0x2c9a reads %02x (outside the table), left as is", v);
    }
    OFF_RD(0x2050);
    if (v & 0x04) OFF_W(0x2050, v, (uint8_t)(v & ~0x04));
    OFF_RD(0x2c80);
    if (v & 0x01) OFF_W(0x2c80, v, (uint8_t)(v & ~0x01));
    OFF_RD(0x2c83);
    if (v == 0x03) OFF_W(0x2c83, 0x03, 0x00);
    OFF_RD(DUTY_REG);
    if (v != GUSGU_DUTY_REST) {
        if (gusgu__duty_in(v)) OFF_W(DUTY_REG, v, GUSGU_DUTY_REST);
        else GUSGU__LOG(d, "off: 0x2c8a reads %02x (outside the table), left as is", v);
    }
#undef OFF_RD
#undef OFF_W
    return GUSGU__WR_OK;
}

/* The one off attempt after a failure. Not subject to the slow limit. At most once per command. Goes through the gate
 * like every request: a closed gate leaves the light as it is (off_gated). */
void gusgu__failure_off(gusgu_dev *d, gusgu_result *c) {
    if (d->gone) return;   /* the camera is gone / re-enumerated: nothing can be sent, there is no failure off */
    if (c->off_tried) return;
    c->off_tried = 1;
    gusgu__hook(d, 'f', 0);
    int armed = d->wd_armed;
    d->wd_armed = 0; d->in_failure_off = 1;
    long n0 = d->rq.n;
    int r = gusgu__off_sequence(d, c);
    c->fail_off_ok = r == GUSGU__WR_OK;
    if (r == GUSGU__WR_GATE) c->off_gated = 1;
    c->off_ran = d->rq.n > n0 || r != GUSGU__WR_GATE;   /* false only if the gate stopped it before anything was sent */
    d->in_failure_off = 0;
    d->wd_armed = armed;
}

/* The gate refused a request of this command: not a failure. Nothing is sent from here on. */
int gusgu__gate_abort(gusgu_dev *d, gusgu_result *c) {
    char gm[280];
    c->ok = 0; c->gate = 1;
    cls(c, gusgu__gate_class(d));
    if (d->gate_kind == GUSGU__GATE_SLOW && d->rq.slow.set) {
        c->refused = 0; c->stream_abort = 0; c->slow_abort = 1;
        snprintf(c->error, sizeof c->error, "slow: request #%ld (%s) took %.0f ms (limit %.0f ms) but completed; command stopped after %ld requests, "
                 "nothing more sent; light left as is; registers not fresh; next command after a %.0f ms pause",
                 d->rq.slow.no, d->rq.slow.req, d->rq.slow.ms, d->slow_ms, d->rq.n, (double)GUSGU_SLOW_BACKOFF_MS);
    } else if (d->rq.n == 0) {
        c->refused = 1; c->stream_abort = 0;
        snprintf(c->error, sizeof c->error, "%s; no camera request sent", gusgu__gate_msg(d, gm, sizeof gm));
    } else {
        c->refused = 0; c->stream_abort = 1;
        if (d->gate_kind == GUSGU__GATE_SETTLE)
            snprintf(c->error, sizeof c->error, "stream: video came and went during the command (%s) after %ld requests; light left as is", d->gate_why, d->rq.n);
        else
            snprintf(c->error, sizeof c->error, "stream: video started during the command after %ld requests; light left as is", d->rq.n);
    }
    return GUSGU__WR_GATE;
}

/* A write of this command failed (r = do_w result). Refused with nothing sent -> plain refusal; otherwise the off
 * sequence runs once. */
int gusgu__fail(gusgu_dev *d, gusgu_result *c, int r, const char *what) {
    if (r == GUSGU__WR_GATE) return gusgu__gate_abort(d, c);
    c->ok = 0;
    cls(c, wr_cls(d, r));
    const gusgu_write *w = c->nwrites ? &c->writes[c->nwrites - 1] : NULL;
    snprintf(c->error, sizeof c->error, "%s%s: %s", r == GUSGU__WR_USB ? USB_TAG : "", what,
             (w && w->error[0]) ? w->error : (r == GUSGU__WR_MISMATCH ? "read-back mismatch" : "refused"));
    if (r == GUSGU__WR_REFUSED && !any_sent(c)) { c->refused = 1; return r; }
    gusgu__failure_off(d, c);
    return r;
}
#define fail(c, r, what) gusgu__fail(d, (c), (r), (what))

int gusgu__usbfail(gusgu_dev *d, gusgu_result *c, int rc, const char *what) {
    if (rc == GUSGU__RC_GATE) return gusgu__gate_abort(d, c);
    c->ok = 0; c->usb = 1;
    cls(c, usb_cls(d));
    snprintf(c->error, sizeof c->error, "%s%s: IOReturn 0x%08x", USB_TAG, what, (unsigned)rc);
    gusgu__failure_off(d, c);
    return GUSGU__WR_USB;
}
#define usbfail(c, rc, what) gusgu__usbfail(d, (c), (rc), (what))

#define W(c, a, p, n, what) do { int r_ = do_w((c), (a), (p), (n), GUSGU__LW_GUARDED); if (r_) return fail((c), r_, (what)); } while (0)
#define STATE(c, s) do { int rc_ = gusgu__read_status(d, (s), "status read"); if (rc_) return usbfail((c), rc_, "status read"); } while (0)
/* Fresh read + precheck; a refusal returns from the command, an "already ..." answers ok without writing. */
#define PRECHECK(c, s, cmd) do { char why_[300]; int noop_, cold_; if (gusgu__precheck((cmd), (s), why_, sizeof why_, &noop_, &cold_)) { \
    if (noop_) { snprintf((c)->msg, sizeof (c)->msg, "%.239s", why_); (c)->noop = 1; return 0; } \
    return refuse((c), cold_ ? GUSGU_E_COLD_BOOT : GUSGU_E_REFUSED, "%s", why_); } } while (0)

/* Duty below the user's minimum visible duty (no write was sent). */
static int refuse_min(gusgu_dev *d, gusgu_result *c, int duty, gusgu_channel ch) {
    return refuse(c, GUSGU_E_INVALID, "duty %d is below the minimum visible duty %d (the user's estimate; open with GUSGU_OPEN_RAW_DUTY to go lower)",
                  duty, gusgu_min_duty(d, ch));
}

/* If the OTHER channel is on (bright or PWM), switch everything off first, read the state again; the caller repeats
 * its precheck on it. Both channels are never on. */
static int other_out_of_the_way(gusgu_dev *d, gusgu_result *c, gusgu_light_state *s, int target_warm) {
    if (gusgu__active_of(s) != (target_warm ? GUSGU_COLD : GUSGU_WARM)) return 0;
    int r = gusgu__off_sequence(d, c);
    if (r == GUSGU__WR_GATE) return gusgu__gate_abort(d, c);
    if (r) { snprintf(c->error, sizeof c->error, "%.359s", c->off_error); c->ok = 0; c->usb = c->usb || r == GUSGU__WR_USB; cls(c, wr_cls(d, r)); return r; }
    STATE(c, s);
    return 0;
}

/* ----------------------------------------------------------------- cold commands ---- */
/* Cold PWM at duty dv. The ONLY command that writes the duty while the PWM is not running: it writes 0x2c8a first, as
 * the firmware's own switch-on sequence does. */
static int cmd_cold_on_dim(gusgu_dev *d, gusgu_result *c, int dv) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_COLD_ON_DIM);
    int r = other_out_of_the_way(d, c, &s, 0); if (r) return r;
    PRECHECK(c, &s, GUSGU_CMD_COLD_ON_DIM);
    int off = IS_MODE(&s, OFF), pwm = IS_MODE(&s, COLD_PWM);
    uint8_t m83 = SV(&s, 0x2c83), cur = SV(&s, DUTY_REG);
    if (cur != dv) W(c, DUTY_REG, cur, (uint8_t)dv, pwm ? "duty" : "starting duty");
    if (pwm) { snprintf(c->msg, sizeof c->msg, "cold PWM already on: duty %d", dv); return 0; }
    if (m83 == 0x00) W(c, 0x2c83, 0x00, 0x03, "cold mode PWM");
    if (off) W(c, 0x2050, 0x00, 0x04, "cold switch on");
    W(c, 0x2c80, 0x00, 0x01, "cold PWM enable");
    snprintf(c->msg, sizeof c->msg, "cold PWM on at duty %d (from %s)", dv, off ? "off" : "cold-bright");
    return 0;
}

static int cmd_cold_on_bright(gusgu_dev *d, gusgu_result *c) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_COLD_ON_BRIGHT);
    if (IS_MODE(&s, COLD_PWM)) {
        W(c, 0x2c80, 0x01, 0x00, "cold PWM disable");
        W(c, 0x2c83, 0x03, 0x00, "cold mode full");
        snprintf(c->msg, sizeof c->msg, "cold bright (from cold-pwm)");
        return 0;
    }
    int r = other_out_of_the_way(d, c, &s, 0); if (r) return r;
    PRECHECK(c, &s, GUSGU_CMD_COLD_ON_BRIGHT);
    if (!IS_MODE(&s, OFF)) return refuse(c, GUSGU_E_REFUSED, "state %s: send off first", gusgu_mode_name(gusgu__mode_of(&s)));
    if (SV(&s, 0x2c83) == 0x03) W(c, 0x2c83, 0x03, 0x00, "cold mode full");
    W(c, 0x2050, 0x00, 0x04, "cold switch on");
    snprintf(c->msg, sizeof c->msg, "cold bright on");
    return 0;
}

static int cmd_cold_bright(gusgu_dev *d, gusgu_result *c) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_COLD_BRIGHT);
    W(c, 0x2c80, 0x01, 0x00, "cold PWM disable");
    W(c, 0x2c83, 0x03, 0x00, "cold mode full");
    snprintf(c->msg, sizeof c->msg, "cold PWM -> bright");
    return 0;
}

static int cmd_cold_pwm(gusgu_dev *d, gusgu_result *c) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_COLD_PWM);
    uint8_t dv = SV(&s, DUTY_REG);
    W(c, 0x2c83, 0x00, 0x03, "cold mode PWM");
    W(c, 0x2c80, 0x00, 0x01, "cold PWM enable");
    snprintf(c->msg, sizeof c->msg, "cold bright -> PWM at duty %d", dv);
    return 0;
}

/* Live duty change: needs a channel in PWM, checked on a fresh read of the mode registers and the duties before the
 * write, then one guarded write. */
static int cmd_duty(gusgu_dev *d, gusgu_result *c, int dv) {
    gusgu_light_state s;
    size_t nf; const uint16_t *fresh = gusgu_duty_fresh_regs(&nf);
    if (!d->last.valid) STATE(c, &s); else s = d->last;
    for (size_t i = 0; i < nf; i++) {
        gusgu__step_set(d, "mode check (read 0x%04x)", fresh[i]);
        uint8_t v; int rc = gusgu__rd(d, fresh[i], &v);
        if (rc) return usbfail(c, rc, "duty: mode check read");
        s.v[idx_of(fresh[i])] = v;
    }
    s.valid = 1; gusgu__state_sync(&s); d->last = s;
    gusgu__set_cst(c, &s, 2);
    PRECHECK(c, &s, GUSGU_CMD_DUTY);
    uint16_t dr = gusgu__pwm_duty_reg(&s);   /* the channel in PWM mode (precheck guarantees one) */
    if (dv < gusgu_min_duty(d, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD)) return refuse_min(d, c, dv, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD);
    W(c, dr, SV(&s, dr), (uint8_t)dv, "duty");
    const gusgu_write *w = &c->writes[c->nwrites - 1];
    if (w->rb >= 0) { d->last.v[idx_of(dr)] = (uint8_t)w->rb; gusgu__state_sync(&d->last); }
    gusgu__set_cst(c, &d->last, 2);
    snprintf(c->msg, sizeof c->msg, "%s duty %d", dr == WDUTY_REG ? "warm" : "cold", dv);
    return 0;
}

static int cmd_duty_checked(gusgu_dev *d, gusgu_result *c, int dv) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_DUTY_CHECKED);
    uint16_t dr = gusgu__pwm_duty_reg(&s);
    if (dv < gusgu_min_duty(d, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD)) return refuse_min(d, c, dv, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD);
    W(c, dr, SV(&s, dr), (uint8_t)dv, "duty (checked)");
    snprintf(c->msg, sizeof c->msg, "%s duty %d (checked)", dr == WDUTY_REG ? "warm" : "cold", dv);
    return 0;
}

static int cmd_duty_bracketed(gusgu_dev *d, gusgu_result *c, int dv) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_DUTY_BRACKETED);
    uint16_t dr = gusgu__pwm_duty_reg(&s), en = dr == WDUTY_REG ? 0x2c90 : 0x2c80;
    if (dv < gusgu_min_duty(d, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD)) return refuse_min(d, c, dv, dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD);
    uint8_t cur = SV(&s, dr);
    W(c, en, 0x01, 0x00, "bracket: PWM disable");
    W(c, dr, cur, (uint8_t)dv, "bracket: duty");
    W(c, en, 0x00, 0x01, "bracket: PWM enable");
    const gusgu_write *a = &c->writes[c->nwrites - 3], *b = &c->writes[c->nwrites - 1];
    double off_ms = b->at_ms - a->at_ms + (b->total_ms - b->set_ms);   /* approx: SET(00) to SET(01) */
    snprintf(c->msg, sizeof c->msg, "%s duty %d (bracketed; PWM disabled for about %.0f ms)", dr == WDUTY_REG ? "warm" : "cold", dv, off_ms);
    return 0;
}

/* ----------------------------------------------------------------- warm commands ---- */
/* Warm PWM at duty dv, in cold-on-dim's device-confirmed order: duty, mode, switch, enable. */
static int cmd_warm_on_dim(gusgu_dev *d, gusgu_result *c, int dv) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_WARM_ON_DIM);
    int r = other_out_of_the_way(d, c, &s, 1); if (r) return r;
    PRECHECK(c, &s, GUSGU_CMD_WARM_ON_DIM);
    int off = IS_MODE(&s, OFF), wpwm = IS_MODE(&s, WARM_PWM);
    uint8_t m93 = SV(&s, 0x2c93), cur = SV(&s, WDUTY_REG);
    if (cur != dv) W(c, WDUTY_REG, cur, (uint8_t)dv, wpwm ? "warm duty" : "warm starting duty");
    if (wpwm) { snprintf(c->msg, sizeof c->msg, "warm PWM already on: duty %d", dv); return 0; }
    if (m93 == 0x00) W(c, 0x2c93, 0x00, 0x03, "warm mode PWM");
    if (off) W(c, 0x204c, 0x00, 0x04, "warm switch on");
    W(c, 0x2c90, 0x00, 0x01, "warm PWM enable");
    snprintf(c->msg, sizeof c->msg, "warm PWM on at duty %d (from %s)", dv, off ? "off" : "warm-bright");
    return 0;
}

static int cmd_warm_on_bright(gusgu_dev *d, gusgu_result *c, gusgu_cmd cmd) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, cmd);
    if (IS_MODE(&s, WARM_PWM)) {
        W(c, 0x2c90, 0x01, 0x00, "warm PWM disable");
        W(c, 0x2c93, 0x03, 0x00, "warm mode full");
        snprintf(c->msg, sizeof c->msg, "warm bright (from warm-pwm)");
        return 0;
    }
    int r = other_out_of_the_way(d, c, &s, 1); if (r) return r;
    PRECHECK(c, &s, cmd);
    if (!IS_MODE(&s, OFF)) return refuse(c, GUSGU_E_REFUSED, "state %s: send off first", gusgu_mode_name(gusgu__mode_of(&s)));
    if (SV(&s, 0x2c93) == 0x03) W(c, 0x2c93, 0x03, 0x00, "warm mode full");
    W(c, 0x204c, 0x00, 0x04, "warm switch on");
    snprintf(c->msg, sizeof c->msg, "warm bright on (0x204c read back %02x)", c->writes[c->nwrites - 1].rb);
    return 0;
}

static int cmd_warm_bright(gusgu_dev *d, gusgu_result *c) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_WARM_BRIGHT);
    W(c, 0x2c90, 0x01, 0x00, "warm PWM disable");
    W(c, 0x2c93, 0x03, 0x00, "warm mode full");
    snprintf(c->msg, sizeof c->msg, "warm PWM -> bright");
    return 0;
}

static int cmd_warm_pwm(gusgu_dev *d, gusgu_result *c) {
    gusgu_light_state s; STATE(c, &s);
    PRECHECK(c, &s, GUSGU_CMD_WARM_PWM);
    uint8_t dv = SV(&s, WDUTY_REG);
    W(c, 0x2c93, 0x00, 0x03, "warm mode PWM");
    W(c, 0x2c90, 0x00, 0x01, "warm PWM enable");
    snprintf(c->msg, sizeof c->msg, "warm bright -> PWM at duty %d", dv);
    return 0;
}

/* warm-off = the firmware's warm_off: switch bit 2 clear, then PWM enable clear (mode and duty stay). */
static int cmd_warm_off(gusgu_dev *d, gusgu_result *c) {
    uint8_t v; int rc;
    if ((rc = gusgu__rd(d, 0x204c, &v))) return usbfail(c, rc, "read 0x204c");
    if (!(v & 0x04)) { snprintf(c->msg, sizeof c->msg, "already off (0x204c = %02x)", v); c->noop = 1; return 0; }
    W(c, 0x204c, v, (uint8_t)(v & ~0x04), "warm switch off");
    uint8_t wp = 0;
    if ((rc = gusgu__rd(d, 0x2c90, &wp))) return usbfail(c, rc, "read 0x2c90");
    if (wp & 0x01) W(c, 0x2c90, 0x01, 0x00, "warm PWM disable");
    snprintf(c->msg, sizeof c->msg, "warm off%s", (wp & 0x01) ? " (PWM disabled too)" : "");
    return 0;
}

static int cmd_off(gusgu_dev *d, gusgu_result *c) {
    int r = gusgu__off_sequence(d, c);
    if (r == GUSGU__WR_GATE) return gusgu__gate_abort(d, c);
    if (r) { c->ok = 0; cls(c, wr_cls(d, r)); snprintf(c->error, sizeof c->error, "%.359s", c->off_error); return r; }
    snprintf(c->msg, sizeof c->msg, "off");
    return 0;
}

/* after-video: the automatic read once the camera has settled after its video stopped. The firmware switches the light
 * off at every stream stop but leaves 0x2c83 / 0x2c8a (and the warm mirror). If this process saw video since the last
 * after-video, the light is off, and the blocks differ from rest ONLY in those, put them back to rest with the
 * approved rows. Anything else: read only. *wrote = 1 if a write was made. */
static int cmd_after_video(gusgu_dev *d, gusgu_result *c, int *wrote) {
    *wrote = 0;
    int seen = d->video_seen;
    gusgu_light_state s; STATE(c, &s);
    gusgu__set_cst(c, &s, 1);
    d->video_seen = 0;
    const char *m = gusgu_mode_name(gusgu__mode_of(&s));
    const char *pm = d->pre_video.valid ? gusgu_mode_name(gusgu__mode_of(&d->pre_video)) : NULL;
    char before[96] = "";
    if (seen && pm && strcmp(pm, "off") && !strcmp(m, "off"))
        snprintf(before, sizeof before, "the firmware switched the light off when the video stopped (it was %s, duty %d); ", pm, gusgu__shown_duty(&d->pre_video));
    if (!seen) { snprintf(c->msg, sizeof c->msg, "after video: no video seen by the helper since the last after-video: read only (mode %s)", m); return 0; }
    if (strcmp(m, "off")) { snprintf(c->msg, sizeof c->msg, "after video: light is %s (not off): nothing written", m); return 0; }
    if (gusgu__is_rest(&s)) { snprintf(c->msg, sizeof c->msg, "after video: %slight off and at rest: nothing written", before); return 0; }
    size_t nr; const gusgu_reg_value *rest = gusgu_rest_regs(&nr);
    for (size_t i = 0; i < nr; i++)
        if (rest[i].reg != 0x2c83 && rest[i].reg != DUTY_REG && rest[i].reg != 0x2c93 && rest[i].reg != WDUTY_REG && SV(&s, rest[i].reg) != rest[i].val) {
            snprintf(c->msg, sizeof c->msg, "after video: %slight off, but 0x%04x reads %02x (rest %02x): not the stream-stop pattern, nothing written",
                     before, rest[i].reg, SV(&s, rest[i].reg), rest[i].val);
            return 0;
        }
    uint8_t m83 = SV(&s, 0x2c83), duty = SV(&s, DUTY_REG), m93 = SV(&s, 0x2c93), wduty = SV(&s, WDUTY_REG);
    int w83 = m83 == 0x03, wd = duty != GUSGU_DUTY_REST && gusgu__duty_in(duty), w93 = m93 == 0x03, wwd = wduty != GUSGU_DUTY_REST && gusgu__duty_in(wduty);
    if (!w83 && !wd && !w93 && !wwd) {
        snprintf(c->msg, sizeof c->msg, "after video: %slight off; 0x2c83 %02x / 0x2c8a %02x / 0x2c93 %02x / 0x2c9a %02x outside the table: nothing written",
                 before, m83, duty, m93, wduty);
        return 0;
    }
    GUSGU__LOG(d, "after video: %sputting the PWM blocks back to rest (0x2c83 %02x, 0x2c8a %02x, 0x2c93 %02x, 0x2c9a %02x)", before, m83, duty, m93, wduty);
    *wrote = 1;
    if (w83) W(c, 0x2c83, 0x03, 0x00, "after video: cold mode back to rest");
    if (wd) W(c, DUTY_REG, duty, GUSGU_DUTY_REST, "after video: duty back to rest");
    if (w93) W(c, 0x2c93, 0x03, 0x00, "after video: warm mode back to rest");
    if (wwd) W(c, WDUTY_REG, wduty, GUSGU_DUTY_REST, "after video: warm duty back to rest");
    char t1[24] = "", t2[24] = "";
    if (wd) snprintf(t1, sizeof t1, " 0x2c8a %02x->42", duty);
    if (wwd) snprintf(t2, sizeof t2, " 0x2c9a %02x->42", wduty);
    snprintf(c->msg, sizeof c->msg, "after video: %s%s back to rest:%s%s%s%s", before,
             (w83 || wd) && (w93 || wwd) ? "cold and warm blocks" : (w83 || wd) ? "cold block" : "warm block",
             w83 ? " 0x2c83 03->00" : "", t1, w93 ? " 0x2c93 03->00" : "", t2);
    return 0;
}

/* ------------------------------------------------------------------------- ramp ---- */
/* 0: due time reached; 1: new input is waiting; 2: stop (signal). Keeps polling the OS, so a stream that comes and goes
 * between two ramp steps is seen and the next step is refused by the gate (settling). */
static int wait_until(gusgu_dev *d, const gusgu_hooks *h, double due) {
    int w;
    for (;;) {
        gusgu__stream_poll(d);
        w = (h && h->wait) ? h->wait(h->ctx, 0) : 0;
        if (w == GUSGU_WAIT_SIGNAL) return 2;
        if (w) return 1;
        double dd = due - gusgu__mono_ms();
        if (dd <= 0) return 0;
        if (dd >= 2) {
            int t = (int)(dd - 1); if (t > 100) t = 100;
            if (h && h->wait) { w = h->wait(h->ctx, t); if (w == GUSGU_WAIT_SIGNAL) return 2; if (w) return 1; }
            else gusgu__sleep_ms(t);
            continue;
        }
        w = (h && h->wait) ? h->wait(h->ctx, 0) : 0;
        if (w == GUSGU_WAIT_SIGNAL) return 2;
        if (w) return 1;
        dd = due - gusgu__mono_ms();
        if (dd > 0) gusgu__sleep_ms(dd);
        return 0;
    }
}

static int cmp_double(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

/* The step loop of a ramp: n duty writes vals[k-1] due at offs[k-1] ms after the start (absolute schedule), pinned
 * writes with a read-back every 5th and the last. The first duty is already written (and selector 2 learnt). */
int gusgu__ramp_run(gusgu_dev *d, gusgu_result *c, const gusgu_hooks *h, uint16_t dr, int from, int to, int n,
                    const int *vals, const double *offs) {
    int r;
    double setv[GUSGU__RAMP_MAXN];
    int ns = 0; double late_max = 0;
    c->ramp.last = from;
    c->ramp.n = n;
    unsigned how_base = d->set_keeps_sel2 ? GUSGU__LW_PINNED : GUSGU__LW_GUARDED;
    if (how_base == GUSGU__LW_PINNED && d->sel2_pinned != dr) {
        int prc = 0;
        int p = gusgu__pin_sel2(d, dr, &prc);
        if (p > 0) { c->ramp.result = prc == GUSGU__RC_GATE ? gusgu__gate_result(d) : USB_RES; return usbfail(c, prc, "ramp: pin sel 2"); }
        if (p < 0) {
            c->ramp.result = "mismatch"; c->ok = 0; cls(c, GUSGU_E_MISMATCH);
            snprintf(c->error, sizeof c->error, "ramp: selector 2 does not read back 0x%04x", dr);
            gusgu__failure_off(d, c);
            return GUSGU__WR_MISMATCH;
        }
    }
    c->ramp.result = "done";
    double t0 = gusgu__mono_ms();
    int prev = from, fr = 0;
    for (int k = 1; k <= n && !fr; k++) {
        double due = t0 + offs[k - 1];
        int wv = wait_until(d, h, due);
        if (wv == 1) { c->ramp.result = "interrupted"; break; }
        if (wv == 2) { c->ramp.result = "signal"; break; }
        double late = gusgu__mono_ms() - due;
        if (late > late_max) late_max = late;
        int v = vals[k - 1];
        int verify = (k % RAMP_RB_EVERY == 0) || k == n;
        gusgu_write w;
        if (how_base == GUSGU__LW_PINNED && d->sel2_pinned != dr) {   /* the pin was lost (should not happen): re-select */
            int prc = 0;
            int p = gusgu__pin_sel2(d, dr, &prc);
            if (p) {
                fr = p > 0 ? (prc == GUSGU__RC_GATE ? GUSGU__WR_GATE : GUSGU__WR_USB) : GUSGU__WR_MISMATCH;
                c->ramp.result = fr == GUSGU__WR_GATE ? gusgu__gate_result(d) : p > 0 ? USB_RES : "mismatch";
                snprintf(c->msg, sizeof c->msg, "ramp stopped before step %d of %d: re-selecting 0x%04x failed", k, n, dr);
                if (fr == GUSGU__WR_USB) c->usb = 1; else if (fr == GUSGU__WR_MISMATCH) c->ramp.last = -1;
                break;
            }
        }
        gusgu__hook(d, 'r', k);
        r = gusgu__light_write(d, dr, (uint8_t)prev, (uint8_t)v, how_base | (verify ? GUSGU__LW_VERIFY : 0), &w);
        if (w.sent) { c->ramp.sent++; if (ns < GUSGU__RAMP_MAXN) setv[ns++] = w.set_ms; }
        if (r) {
            w.at_ms = gusgu__mono_ms() - c->t0_mono_ms;
            if (c->nwrites < GUSGU__MAXW) c->writes[c->nwrites++] = w;
            if (r == GUSGU__WR_USB) c->usb = 1;
            c->ramp.result = r == GUSGU__WR_GATE ? gusgu__gate_result(d) : r == GUSGU__WR_USB ? USB_RES : "mismatch";
            c->ramp.last = (w.rb >= GUSGU_DUTY_MIN && w.rb <= GUSGU_DUTY_MAX) ? w.rb : -1;
            snprintf(c->msg, sizeof c->msg, "ramp stopped at step %d of %d", k, n);
            fr = r;
            break;
        }
        prev = v; c->ramp.last = v;
        if (verify && h && h->progress) {
            gusgu_progress p = {v, k, n, gusgu__mono_ms() - t0};
            h->progress(h->ctx, &p);
        }
    }
    c->ramp.elapsed_ms = gusgu__mono_ms() - t0;
    c->ramp.late_max_ms = late_max;
    if (ns) {
        qsort(setv, (size_t)ns, sizeof setv[0], cmp_double);
        c->ramp.set_med_ms = setv[ns / 2]; c->ramp.set_max_ms = setv[ns - 1];
    }
    if (fr == GUSGU__WR_GATE) return gusgu__gate_abort(d, c);   /* result "stream": the light stays at the last duty written */
    if (fr) {
        if (c->nwrites && c->writes[c->nwrites - 1].reg == dr && c->writes[c->nwrites - 1].error[0]) return fail(c, fr, "ramp step");
        c->ok = 0; cls(c, wr_cls(d, fr));
        snprintf(c->error, sizeof c->error, "%sramp: %s", fr == GUSGU__WR_USB ? USB_TAG : "", c->msg);
        gusgu__failure_off(d, c);
        return fr;
    }
    snprintf(c->msg, sizeof c->msg, "ramp %s: %d -> %d, last duty %d", c->ramp.result, from, to, c->ramp.last);
    return 0;
}

static int cmd_ramp(gusgu_dev *d, gusgu_result *c, int from, int to, int ms, int step, const gusgu_hooks *h) {
    c->has_ramp = 1;
    c->ramp.result = "refused"; c->ramp.from = from; c->ramp.to = to; c->ramp.ms = ms; c->ramp.step = step; c->ramp.last = -1;
    gusgu_light_state s;
    int rc0 = gusgu__read_status(d, &s, "status read");
    if (rc0) { c->ramp.result = rc0 == GUSGU__RC_GATE ? gusgu__gate_result(d) : USB_RES; return usbfail(c, rc0, "status read"); }
    int r;
    /* the ramp needs a channel in PWM (it does not switch the light on; use cold-on-dim <from> first) */
    { char why[300]; int noop, cold; if (gusgu__precheck(GUSGU_CMD_RAMP, &s, why, sizeof why, &noop, &cold)) return refuse(c, GUSGU_E_REFUSED, "%s", why); }
    const uint16_t dr = gusgu__pwm_duty_reg(&s);
    gusgu_channel ch = dr == WDUTY_REG ? GUSGU_WARM : GUSGU_COLD;
    if (from < gusgu_min_duty(d, ch)) return refuse_min(d, c, from, ch);
    if (to < gusgu_min_duty(d, ch)) return refuse_min(d, c, to, ch);
    uint8_t cur = SV(&s, dr);
    if (cur != from || !d->set_keeps_sel2) {
        r = do_w(c, dr, cur, (uint8_t)from, GUSGU__LW_GUARDED);
        if (r) {
            c->ramp.result = r == GUSGU__WR_GATE ? gusgu__gate_result(d) : r == GUSGU__WR_USB ? USB_RES : r == GUSGU__WR_REFUSED && !any_sent(c) ? "refused" : "mismatch";
            return fail(c, r, "ramp: first duty");
        }
    }
    int dir = to > from ? 1 : -1, span = abs(to - from);
    int n = (span + step - 1) / step;
    double dt = n ? (double)ms / n : 0;
    int vals[GUSGU__RAMP_MAXN]; double offs[GUSGU__RAMP_MAXN];
    for (int k = 1; k <= n; k++) {
        int v = from + dir * step * k;
        if ((dir > 0 && v > to) || (dir < 0 && v < to)) v = to;
        vals[k - 1] = v; offs[k - 1] = k * dt;
    }
    return gusgu__ramp_run(d, c, h, dr, from, to, n, vals, offs);
}

/* Read-only diagnostic: n GETs of 0x2c8d (cold PWM block status), selector 2 pinned there. No writes. */
static int cmd_sample(gusgu_dev *d, gusgu_result *c, int n, const gusgu_hooks *h) {
    c->has_sample = 1;
    c->sample.result = "refused";
    c->sample.reg = GUSGU__R_SAMPLE;
    int prc = 0;
    gusgu__step_set(d, "sample: select 0x2c8d");
    int p = gusgu__pin_sel2(d, GUSGU__R_SAMPLE, &prc);
    if (p > 0) { c->sample.result = prc == GUSGU__RC_GATE ? gusgu__gate_result(d) : USB_RES; return usbfail(c, prc, "sample: select 0x2c8d"); }
    if (p < 0) return refuse(c, GUSGU_E_REFUSED, "selector 2 does not read back 0x2c8d after selecting it");
    c->sample.result = "done";
    gusgu__step_set(d, "sample: %d GETs of 0x2c8d", n);
    double t0 = gusgu__mono_ms();
#define SAMPLE_FAIL(rc_, what) do { c->sample.result = (rc_) == GUSGU__RC_GATE ? gusgu__gate_result(d) : USB_RES; c->sample.ms = gusgu__mono_ms() - t0; return usbfail(c, (rc_), (what)); } while (0)
    for (int i = 0; i < n; i++) {
        if (i && (i % 50) == 0) {
            int w = (h && h->wait) ? h->wait(h->ctx, 0) : 0;
            if (w) { c->sample.result = "interrupted"; break; }
        }
        gusgu__hook(d, 'm', i);
        int rc;
        if (c->sample.reselect && (rc = gusgu__set_reg_addr(d, GUSGU__R_SAMPLE))) SAMPLE_FAIL(rc, "sample: re-select");
        uint8_t v = 0;
        if ((rc = gusgu__req(d, GUSGU__GET_CUR, GUSGU__SEL_REG_DATA, GUSGU__XU4, 1, &v))) SAMPLE_FAIL(rc, "sample: GET");
        c->sample.hist[v]++;
        for (int b = 0; b < 8; b++) if (v & (1 << b)) c->sample.bits[b]++;
        c->sample.seq[c->sample.n++] = v;
        if (i == 0) {   /* does a GET of selector 3 move selector 2? */
            uint16_t a = 0;
            if ((rc = gusgu__sel2_get(d, &a))) SAMPLE_FAIL(rc, "sample: GET sel 2");
            if (a != GUSGU__R_SAMPLE) { c->sample.reselect = 1; GUSGU__LOG(d, "sample: selector 2 read 0x%04x after a GET: re-selecting per sample", a); }
        }
    }
#undef SAMPLE_FAIL
    c->sample.ms = gusgu__mono_ms() - t0;
    snprintf(c->msg, sizeof c->msg, "sampled 0x2c8d %d times in %.0f ms%s", c->sample.n, c->sample.ms, c->sample.reselect ? " (re-selecting each time)" : "");
    return 0;
}

/* Sim only (the transport has a button_cycle op): emulate the user tapping the ring-light button through a full cycle
 * back to off. No USB request, not a device write; refused on the real device. */
static int cmd_sim_button_cycle(gusgu_dev *d, gusgu_result *c) {
    if (!d->ops->button_cycle) return refuse(c, GUSGU_E_REFUSED, "sim-button-cycle exists only with --sim");
    gusgu_light_state s; STATE(c, &s);
    if (!IS_MODE(&s, OFF)) return refuse(c, GUSGU_E_REFUSED, "sim-button-cycle needs mode off (state %s)", gusgu_mode_name(gusgu__mode_of(&s)));
    d->ops->button_cycle(d->tp);
    snprintf(c->msg, sizeof c->msg, "sim: PWM blocks set as after a button cycle to off");
    return 0;
}

/* --------------------------------------------------------------- init-blocks ---- */
/* The software replacement for the button cycle after a power cycle (added 2026-12-20). From the pristine
 * power-up state only (gusgu__init_check), it writes the constants the firmware's cold_setlevel and warm_setlevel write,
 * in their order (docs/g910-reference.md: 0x2c81, 0x2c84, the duty, 0x2c05; then the warm mirror, which does not
 * write 0x2c05), leaving the light off with both blocks at rest. Never a switch, enable or mode register, so the light
 * cannot come on: there is no failure off. The first failing write stops it, nothing is repaired. *want = 0 when the
 * result already holds a fresh full read. */
static const struct { uint16_t reg; uint8_t v; const char *what; } INIT_SEQ[] = {
    {0x2c81, 0x04, "init: 0x2c81"}, {0x2c84, 0x63, "init: cold period"}, {0x2c8a, 0x42, "init: cold duty"}, {0x2c05, 0x01, "init: 0x2c05"},
    {0x2c91, 0x04, "init: 0x2c91"}, {0x2c94, 0x63, "init: warm period"}, {0x2c9a, 0x42, "init: warm duty"}};
enum { NINIT = sizeof INIT_SEQ / sizeof INIT_SEQ[0] };

static int init_writes(gusgu_dev *d, gusgu_result *c) {
    for (int i = 0; i < NINIT; i++) {
        int r = do_w(c, INIT_SEQ[i].reg, 0x00, INIT_SEQ[i].v, GUSGU__LW_GUARDED);
        if (r) return fail(c, r, INIT_SEQ[i].what);
    }
    return 0;
}

static int cmd_init_blocks(gusgu_dev *d, gusgu_result *c, int *want) {
    c->off_tried = 1;   /* no failure off: nothing this command writes can switch the light on (see above) */
    gusgu_light_state s; STATE(c, &s);
    gusgu__set_cst(c, &s, 1);
    *want = 0;
    char why[300]; int noop = 0;
    if (gusgu__init_check(&s, why, sizeof why, &noop)) {
        if (noop) { snprintf(c->msg, sizeof c->msg, "%.239s", why); c->noop = 1; return 0; }
        return refuse(c, GUSGU_E_REFUSED, "init-blocks refused: %s", why);
    }
    GUSGU__LOG(d, "init-blocks: power-up state confirmed (both PWM blocks and 0x2c05 read 00, light off, 0x20ff 04): writing the %d block constants", NINIT);
    d->init_active = 1;
    int r = init_writes(d, c);
    d->init_active = 0;
    if (r) { *want = 1; return r; }   /* stopped part-way: the status read after the command shows what is there */
    STATE(c, &s);
    gusgu__set_cst(c, &s, 1);
    if (s.mode != GUSGU_MODE_OFF || !s.rest || s.block != GUSGU_BLOCK_BUTTON || s.ch[0].block != GUSGU_BLOCK_BUTTON || s.ch[1].block != GUSGU_BLOCK_BUTTON) {
        c->ok = 0; cls(c, GUSGU_E_MISMATCH);
        snprintf(c->error, sizeof c->error, "init-blocks: all %d writes read back, but the state afterwards is mode %s, rest %d, blocks %s / %s (expected off, rest, button / button); nothing more written",
                 NINIT, gusgu_mode_name(s.mode), s.rest, gusgu_block_name(s.ch[0].block), gusgu_block_name(s.ch[1].block));
        return GUSGU__WR_MISMATCH;
    }
    snprintf(c->msg, sizeof c->msg, "PWM blocks initialised after power-up: %d writes, all read back; light off, blocks button, at rest", NINIT);
    return 0;
}

/* ----------------------------------------------------------------------- exec ---- */
/* Deferred startup work: the GET_LEN check, the selector-2 save and the first full status read. Also the place where
 * every device command waits for the camera to settle after video (and for the pause after a slow request) before its
 * first request. Returns 0 when done (or already done), else a WR_* code with the result prepared. */
int gusgu__ensure_init(gusgu_dev *d, gusgu_result *c, const gusgu_hooks *h) {
    c->settle_wait_ms = gusgu__settle_wait(d, h, 1);
    if (d->inited) return 0;
    gusgu__step_set(d, "startup check: GET_LEN of XU4 selectors 2/3/14/22");
    if (gusgu__check_lens(d)) {
        if (d->rq.gated) return gusgu__gate_abort(d, c);
        c->off_tried = 1;   /* nothing was written in this session: no failure off to a camera that does not answer */
        if (d->rq.fail.set) return usbfail(c, d->rq.fail.os_status, "GET_LEN check of XU4 selectors");
        c->ok = 0; c->usb = 1; cls(c, usb_cls(d));
        snprintf(c->error, sizeof c->error, "GET_LEN check of XU4 selectors: unexpected lengths");
        return GUSGU__WR_USB;
    }
    int rc;
    gusgu__step_set(d, "GET selector 2 (original value)");
    if ((rc = gusgu__sel2_get(d, &d->sel2_orig))) { c->off_tried = 1; return usbfail(c, rc, "GET selector 2"); }
    gusgu_light_state s;
    if ((rc = gusgu__read_status(d, &s, "status read"))) { c->off_tried = 1; return usbfail(c, rc, "status read"); }
    d->inited = 1; c->init_ran = 1;
    gusgu__set_cst(c, &s, 1);
    return 0;
}

void gusgu__exec_tail(gusgu_dev *d, gusgu_result *c, int want, int is_status) {
    if (c->usb) gusgu__failure_off(d, c);   /* at most one off attempt per command */
    if (want && !c->usb && !c->gate) {
        if (c->init_ran && is_status) { /* the deferred init just read everything */ }
        else {
            gusgu_light_state s;
            int r = gusgu__read_status(d, &s, "status read after the command");
            if (r) { usbfail(c, r, "status read after the command"); c->state.valid = 0; }
            else gusgu__set_cst(c, &s, 1);
        }
    }
}

#define RUN(expr) do { if (gusgu__ensure_init(d, c, h)) want = 0; else (void)(expr); } while (0)

int gusgu__exec_core(gusgu_dev *d, gusgu_result *c, gusgu_cmd cmd, const int *a, int na, const gusgu_hooks *h, const char *label) {
    int want = 1, dv = 0;
    const char *n = cmd == GUSGU_CMD_STATUS ? label : gusgu_cmd_name(cmd);
    switch (cmd) {
    case GUSGU_CMD_STATUS:
        if (na) { refuse(c, GUSGU_E_INVALID, "usage: %s", n); want = 0; }
        else { snprintf(c->msg, sizeof c->msg, "%s", n); if (gusgu__ensure_init(d, c, h)) want = 0; }
        break;
    case GUSGU_CMD_COLD_ON_BRIGHT: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_cold_on_bright(d, c)); break;
    case GUSGU_CMD_COLD_BRIGHT: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_cold_bright(d, c)); break;
    case GUSGU_CMD_COLD_PWM: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_cold_pwm(d, c)); break;
    case GUSGU_CMD_WARM_ON: case GUSGU_CMD_WARM_ON_BRIGHT:
        if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_warm_on_bright(d, c, cmd)); break;
    case GUSGU_CMD_WARM_BRIGHT: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_warm_bright(d, c)); break;
    case GUSGU_CMD_WARM_PWM: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_warm_pwm(d, c)); break;
    case GUSGU_CMD_WARM_OFF: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_warm_off(d, c)); break;
    case GUSGU_CMD_OFF: if (na) refuse(c, GUSGU_E_INVALID, "usage: %s", n); else RUN(cmd_off(d, c)); break;
    case GUSGU_CMD_COLD_ON_DIM: case GUSGU_CMD_WARM_ON_DIM: case GUSGU_CMD_DUTY: case GUSGU_CMD_DUTY_CHECKED: case GUSGU_CMD_DUTY_BRACKETED:
        if (na != 1 || !a || a[0] < GUSGU_DUTY_MIN || a[0] > GUSGU_DUTY_MAX) {
            refuse(c, GUSGU_E_INVALID, "usage: %s <duty %d..%d>", n, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX); want = 0;
            break;
        }
        dv = a[0];
        if ((cmd == GUSGU_CMD_COLD_ON_DIM || cmd == GUSGU_CMD_WARM_ON_DIM) &&
            dv < gusgu_min_duty(d, cmd == GUSGU_CMD_WARM_ON_DIM ? GUSGU_WARM : GUSGU_COLD)) {
            refuse_min(d, c, dv, cmd == GUSGU_CMD_WARM_ON_DIM ? GUSGU_WARM : GUSGU_COLD); want = 0;   /* before any request */
        }
        else if (cmd == GUSGU_CMD_COLD_ON_DIM) RUN(cmd_cold_on_dim(d, c, dv));
        else if (cmd == GUSGU_CMD_WARM_ON_DIM) RUN(cmd_warm_on_dim(d, c, dv));
        else if (cmd == GUSGU_CMD_DUTY) { RUN(cmd_duty(d, c, dv)); want = 0; }
        else if (cmd == GUSGU_CMD_DUTY_CHECKED) RUN(cmd_duty_checked(d, c, dv));
        else RUN(cmd_duty_bracketed(d, c, dv));
        break;
    case GUSGU_CMD_RAMP: {
        int from = 0, to = 0, ms = 0, step = 1;
        if ((na != 3 && na != 4) || !a || a[0] < GUSGU_DUTY_MIN || a[0] > GUSGU_DUTY_MAX || a[1] < GUSGU_DUTY_MIN || a[1] > GUSGU_DUTY_MAX ||
            a[2] < 0 || a[2] > 600000 || (na == 4 && (a[3] < 1 || a[3] > GUSGU_DUTY_MAX - GUSGU_DUTY_MIN))) {
            refuse(c, GUSGU_E_INVALID, "usage: ramp <from %d..%d> <to %d..%d> <ms 0..600000> [step 1..%d]", GUSGU_DUTY_MIN, GUSGU_DUTY_MAX,
                   GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, GUSGU_DUTY_MAX - GUSGU_DUTY_MIN);
            want = 0;
        } else {
            from = a[0]; to = a[1]; ms = a[2]; if (na == 4) step = a[3];
            RUN(cmd_ramp(d, c, from, to, ms, step, h));
        }
        break;
    }
    case GUSGU_CMD_SAMPLE:
        if (na != 1 || !a || a[0] < 1 || a[0] > 5000) { refuse(c, GUSGU_E_INVALID, "usage: sample <n 1..5000>"); want = 0; }
        else RUN(cmd_sample(d, c, a[0], h));
        break;
    case GUSGU_CMD_AFTER_VIDEO: {
        int wrote = 0;
        if (na) { refuse(c, GUSGU_E_INVALID, "usage: after-video"); want = 0; }
        else { RUN(cmd_after_video(d, c, &wrote)); if (!wrote) want = 0; }
        break;
    }
    case GUSGU_CMD_SIM_BUTTON_CYCLE:
        if (na) { refuse(c, GUSGU_E_INVALID, "usage: sim-button-cycle"); want = 0; }
        else { RUN(cmd_sim_button_cycle(d, c)); if (!d->ops->button_cycle) want = 0; }
        break;
    case GUSGU_CMD_INIT_BLOCKS:
        if (na) { refuse(c, GUSGU_E_INVALID, "usage: init-blocks"); want = 0; }
        else RUN(cmd_init_blocks(d, c, &want));
        break;
    default:
        refuse(c, GUSGU_E_INVALID, "unknown command"); want = 0;
        break;
    }
    gusgu__exec_tail(d, c, want, cmd == GUSGU_CMD_STATUS);
    return c->ok ? GUSGU_OK : c->err;
}

int gusgu_exec(gusgu_dev *d, gusgu_cmd cmd, const int *args, int nargs, const gusgu_hooks *h, gusgu_result *res) {
    if (!d || !res) return GUSGU_E_INVALID;
    const char *label = (h && h->label) ? h->label : gusgu_cmd_name(cmd);
    if ((int)cmd < 0 || (int)cmd >= GUSGU_NCMD) label = "?";
    gusgu__result_begin(d, res, label);
    if (d->flags & GUSGU_OPEN_MONITOR) {
        res->ok = 0; res->refused = 1; res->err = GUSGU_E_UNSUPPORTED;
        snprintf(res->error, sizeof res->error, "monitor handle: no request possible");
        return gusgu__classify(d, res);
    }
    if (d->gone) return gusgu__dead_result(d, res);   /* nothing is sent through a dead handle */
    gusgu__exec_core(d, res, cmd, args, nargs, h, label);
    return gusgu__classify(d, res);
}
