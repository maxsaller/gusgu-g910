/* light_session.c - controller session of libgusgu: startup, quit, shutdown, one-shot status, selector-2 restore, the
 * friendly wrappers, brightness levels and the level ramp. Port of iokit_uvc.c 2144-2357 (serve_shutdown, startup_init,
 * the startup part of mode_serve, mode_status) and the quit branch of handle_line; the level API is new. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "core.h"

#define SV(s, a) gusgu__sv((s), (a))

#define MONITOR_GUARD(d, res) do { if ((d)->flags & GUSGU_OPEN_MONITOR) { \
    (res)->ok = 0; (res)->refused = 1; snprintf((res)->error, sizeof (res)->error, "monitor handle: no request possible"); \
    (res)->err = GUSGU_E_UNSUPPORTED; return gusgu__classify((d), (res)); } } while (0)

/* ------------------------------------------------------------- small accessors ---- */
int gusgu_initialized(const gusgu_dev *d) { return d->inited; }
int gusgu_sel2_orig(const gusgu_dev *d) { return d->inited ? (int)d->sel2_orig : -1; }
int gusgu_last_state(const gusgu_dev *d, gusgu_light_state *out, double *age_ms) {
    if (!d->last.valid) return 0;
    if (out) *out = d->last;
    if (age_ms) *age_ms = gusgu__mono_ms() - d->last.mono_ms;
    return 1;
}

/* ---------------------------------------------------------------------- startup ---- */
/* 0 = done, -1 = the gate closed before it finished (deferred), else the exit code (7/8); res carries the error. */
/* The camera went away during a startup / status step: the one wording for it (nothing was written, nothing more is sent). */
static void gone_text(gusgu_dev *d, char *out, size_t n, const char *what) {
    snprintf(out, n, "gone: %s: the camera was unplugged or re-enumerated (request #%ld, %s); this handle is dead, nothing more is sent",
             what, d->rq.fail.set ? d->rq.fail.no : d->rq.n, d->rq.fail.set ? d->rq.fail.req : "-");
}

static int startup_init(gusgu_dev *d, gusgu_result *res, gusgu_light_state *s) {
    if (gusgu__check_lens(d)) {
        if (d->rq.gated) return -1;
        res->ok = 0; res->usb = 1; res->err = gusgu__usb_err(d);
        if (d->gone) gone_text(d, res->error, sizeof res->error, "GET_LEN check of XU4 selectors");
        else snprintf(res->error, sizeof res->error, "%s", d->rq.fail.set ? "GET_LEN check of XU4 selectors: request failed (camera not answering?)"
                                                                          : "GET_LEN check of XU4 selectors: unexpected lengths");
        return 8;
    }
    gusgu__step_set(d, "GET selector 2 (original value)");
    int rc;
    if ((rc = gusgu__sel2_get(d, &d->sel2_orig))) {
        if (rc == GUSGU__RC_GATE) return -1;
        res->ok = 0; res->usb = 1; res->err = gusgu__usb_err(d);
        if (d->gone) gone_text(d, res->error, sizeof res->error, "GET selector 2");
        else snprintf(res->error, sizeof res->error, "GET selector 2 failed");
        return 7;
    }
    if ((rc = gusgu__read_status(d, s, "status read"))) {
        if (rc == GUSGU__RC_GATE) return -1;
        res->ok = 0; res->usb = 1; res->err = gusgu__usb_err(d);
        if (d->gone) gone_text(d, res->error, sizeof res->error, "status read");
        else snprintf(res->error, sizeof res->error, "status read failed");
        return 7;
    }
    d->inited = 1;
    return 0;
}

int gusgu_startup(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *res, int *fail_stage) {
    int fs0; if (!fail_stage) fail_stage = &fs0;
    *fail_stage = 0;
    if (!d || !res) return GUSGU_E_INVALID;
    gusgu__result_begin(d, res, "startup");
    MONITOR_GUARD(d, res);
    if (d->gone) { *fail_stage = 7; return gusgu__dead_result(d, res); }
    gusgu_light_state s; memset(&s, 0, sizeof s);
    int deferred = 1;
    /* Ask the OS first. Not idle (or unknown): send NOTHING; the first command that finds the gate open does the init.
     * Idle: wait out the settle period first (this process has no history). */
    if (gusgu__stream_check(d) == GUSGU_STREAM_IDLE) {
        res->settle_wait_ms = gusgu__settle_wait(d, h, 1);
        int st = startup_init(d, res, &s);
        if (st > 0) { *fail_stage = st; return gusgu__classify(d, res); }
        deferred = st != 0;
    }
    if (!deferred) {
        res->init_ran = 1;
        gusgu__set_cst(res, &s, 1);
        return gusgu__classify(d, res);
    }
    /* deferred: not an error */
    res->gate = 1; res->refused = 1;
    if (d->rq.slow.set) snprintf(res->msg, sizeof res->msg, "light state not read: a startup request was slow (it completed); the first command reads it after a short pause");
    else if (d->gate_kind == GUSGU__GATE_SETTLE) snprintf(res->msg, sizeof res->msg, "light state not read: camera settling after video");
    else snprintf(res->msg, sizeof res->msg, "light state not read: video running or unknown");
    int e = d->stream.state != GUSGU_STREAM_IDLE ? GUSGU_E_STREAMING : gusgu__gate_class(d);
    gusgu__classify(d, res);
    res->err = e;
    return e;
}

/* ------------------------------------------------------------------------ quit ---- */
int gusgu_quit(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *c) {
    if (!d || !c) return GUSGU_E_INVALID;
    gusgu__result_begin(d, c, "quit");
    MONITOR_GUARD(d, c);
    if (d->gone) { snprintf(c->msg, sizeof c->msg, "quitting; light left as is (camera gone)"); return gusgu__dead_result(d, c); }
    char gm[280];
    /* The off is gate-checked here so that the response carries its writes; a closed gate leaves the light as it is. */
    c->settle_wait_ms = gusgu__settle_wait(d, h, 0);
    if (gusgu__stream_blocked(d)) snprintf(c->msg, sizeof c->msg, "quitting; light left as is (stream: %s)", d->stream.why);
    else {
        int r = gusgu__off_sequence(d, c);
        if (r == GUSGU__WR_GATE) snprintf(c->msg, sizeof c->msg, "quitting; light left as is (%s)", gusgu__gate_msg(d, gm, sizeof gm));
        else {
            if (r) {
                c->ok = 0; snprintf(c->error, sizeof c->error, "%.359s", c->off_error);
                c->err = r == GUSGU__WR_USB ? gusgu__usb_err(d) : r == GUSGU__WR_MISMATCH ? GUSGU_E_MISMATCH : GUSGU_E_REFUSED;
            }
            if (c->usb) gusgu__failure_off(d, c);
            snprintf(c->msg, sizeof c->msg, "quitting");
        }
    }
    return gusgu__classify(d, c);
}

/* -------------------------------------------------------------------- shutdown ---- */
int gusgu_shutdown(gusgu_dev *d, int fatal, const gusgu_result *last, const gusgu_hooks *h, gusgu_result *c, gusgu_shutdown_info *si) {
    gusgu_shutdown_info si0; if (!si) si = &si0;
    memset(si, 0, sizeof *si);
    if (!d || !c) return GUSGU_E_INVALID;
    int off_ok = 0, as_is = 0, skipped = 0, may_restore = 0;
    char skip[300] = "", gm[280];
    /* what the failed command left (copied first: last may be c itself) */
    int l_tried = last ? last->off_tried : 0, l_ok = last ? last->fail_off_ok : 0, l_gated = last ? last->off_gated : 0;
    char l_err[360] = "", l_off[480] = "";
    if (last) { snprintf(l_err, sizeof l_err, "%s", last->error); snprintf(l_off, sizeof l_off, "%s", last->off_error); }
    if (d->gone) {   /* the camera is gone / re-enumerated: no off, no final status read, no selector-2 restore: nothing can be sent */
        char e[sizeof c->off_error];
        snprintf(e, sizeof e, "%s%s%s", l_err, l_off[0] ? "; " : "", l_off);
        memset(c, 0, sizeof *c);
        c->t0_mono_ms = gusgu__mono_ms();
        snprintf(c->off_error, sizeof c->off_error, "%s", e);
        c->ok = 0; c->usb = 1; c->gone = 1;
        c->req = d->rq;   /* the request stats of the failed command continue */
        c->err = GUSGU_E_DISCONNECTED;
        si->off_ok = -1; si->sel2_restored = -1; si->light_left_as_is = 1;
        snprintf(si->off_skipped, sizeof si->off_skipped, "gone: the camera was unplugged or re-enumerated; nothing sent (no off, no selector-2 restore)");
        si->exit_code = 15;
        return GUSGU_E_DISCONNECTED;
    }
    if (d->flags & GUSGU_OPEN_MONITOR) {
        gusgu__result_begin(d, c, "shutdown");
        MONITOR_GUARD(d, c);
    }
    if (fatal) {   /* the failed command already made its one off attempt; no further requests but the restore */
        off_ok = l_tried && l_ok;
        may_restore = off_ok && !l_gated;
        if (l_gated) { as_is = 1; skipped = 1; off_ok = 0; snprintf(skip, sizeof skip, "%s; failure off not sent", gusgu__gate_msg(d, gm, sizeof gm)); }
        char e[sizeof c->off_error];
        snprintf(e, sizeof e, "%s%s%s", l_err, l_off[0] ? "; " : "", l_off);
        memset(c, 0, sizeof *c);   /* the request stats of the failed command (d->rq) continue */
        c->t0_mono_ms = gusgu__mono_ms();
        snprintf(c->off_error, sizeof c->off_error, "%s", e);
        d->wd_armed = 0;
    } else {   /* a normal end: the off is not subject to the slow limit */
        gusgu__result_begin(d, c, "shutdown");
        d->wd_armed = 0;
        c->settle_wait_ms = gusgu__settle_wait(d, h, 0);
        if (gusgu__stream_blocked(d)) { as_is = skipped = 1; snprintf(skip, sizeof skip, "stream: %s", d->stream.why); }
        else {
            int r = gusgu__off_sequence(d, c);
            if (r == GUSGU__WR_GATE) { as_is = skipped = 1; snprintf(skip, sizeof skip, "%s; off stopped", gusgu__gate_msg(d, gm, sizeof gm)); }
            else {
                off_ok = r == GUSGU__WR_OK;
                gusgu_light_state s;
                int rc = c->usb ? 1 : gusgu__read_status(d, &s, "final status read");
                if (rc == GUSGU__RC_GATE) { skipped = 1; snprintf(skip, sizeof skip, "%s; final status read and selector 2 restore skipped", gusgu__gate_msg(d, gm, sizeof gm)); }
                else if (rc) c->usb = 1;
                else gusgu__set_cst(c, &s, 1);
            }
        }
        may_restore = !c->usb && !skipped;
    }
    int restored = 0;
    if (may_restore) {
        int r1, r2; uint16_t back;
        gusgu__sel2_restore(d, &r1, &r2, &back);
        if (r1 == GUSGU__RC_GATE || r2 == GUSGU__RC_GATE) { skipped = 1; snprintf(skip, sizeof skip, "%s; selector 2 restore skipped", gusgu__gate_msg(d, gm, sizeof gm)); }
        else if (r1 == 0 && r2 == 0 && back == GUSGU__SEL2_HOME) restored = 1;
    }
    si->off_ok = as_is ? -1 : off_ok;
    si->sel2_restored = skipped ? -1 : restored;
    si->light_left_as_is = as_is;
    if (skipped) snprintf(si->off_skipped, sizeof si->off_skipped, "%s", skip);
    si->exit_code = fatal ? 10 : skipped ? 11 : (off_ok && restored) ? 0 : 10;
    int e = si->exit_code == 0 ? GUSGU_OK : si->exit_code == 11 ? (d->stream.state != GUSGU_STREAM_IDLE ? GUSGU_E_STREAMING : gusgu__gate_class(d))
            : (fatal || c->usb) ? GUSGU_E_DEVICE_GONE : GUSGU_E_MISMATCH;
    if (d->gone) { e = GUSGU_E_DISCONNECTED; si->exit_code = 15; c->gone = 1; }   /* the camera went away during the shutdown itself */
    c->ok = si->exit_code == 0;
    c->req = d->rq;
    c->err = e;
    return e;
}

/* ----------------------------------------------------------------- status_once ---- */
static int status_refused(gusgu_dev *d, gusgu_result *res, gusgu_status_info *si) {
    char gm[280];
    si->read_ok = 0; si->refused = 1;
    snprintf(si->error, sizeof si->error, "%s; %s", gusgu__gate_msg(d, gm, sizeof gm), d->rq.n ? "light state not fully read" : "no camera request sent");
    si->exit_code = d->gate_kind == GUSGU__GATE_SLOW ? 11 : 4;
    res->ok = 0; res->gate = 1; res->refused = d->rq.n == 0;
    snprintf(res->error, sizeof res->error, "%s", si->error);
    res->err = gusgu__gate_class(d);
    return gusgu__classify(d, res);
}

/* The camera was unplugged / re-enumerated: the handle is dead, nothing more is sent (no restore). */
static int status_gone(gusgu_dev *d, gusgu_result *res, gusgu_status_info *si, const char *what) {
    si->gone = 1; si->read_ok = 0; si->refused = 0; si->exit_code = 15;
    gone_text(d, si->error, sizeof si->error, what);
    res->ok = 0; res->usb = 1; res->gone = 1; res->refused = 0;
    snprintf(res->error, sizeof res->error, "%s", si->error);
    res->err = GUSGU_E_DISCONNECTED;
    return gusgu__classify(d, res);
}

int gusgu_status_once(gusgu_dev *d, const gusgu_hooks *h, gusgu_result *res, gusgu_status_info *si) {
    gusgu_status_info si0; if (!si) si = &si0;
    memset(si, 0, sizeof *si);
    si->sel2_orig = -1;
    if (!d || !res) return GUSGU_E_INVALID;
    gusgu__result_begin(d, res, "status");
    MONITOR_GUARD(d, res);
    if (d->gone) { si->gone = 1; si->exit_code = 15; gusgu__dead_result(d, res); snprintf(si->error, sizeof si->error, "%s", res->error); return GUSGU_E_DISCONNECTED; }
    if (gusgu__stream_check(d) != GUSGU_STREAM_IDLE) return status_refused(d, res, si);
    double waited = gusgu__settle_wait(d, h, 1);   /* a one-shot process has no history: it waits a full settle period first */
    si->settle_wait_ms = res->settle_wait_ms = waited;
    if (gusgu__check_lens(d)) {
        if (d->gone) return status_gone(d, res, si, "GET_LEN check of XU4 selectors");
        if (d->rq.gated) return status_refused(d, res, si);
        si->exit_code = 8; res->ok = 0; res->usb = 1; res->err = gusgu__usb_err(d);
        snprintf(si->error, sizeof si->error, "GET_LEN check of XU4 selectors failed");
        snprintf(res->error, sizeof res->error, "%s", si->error);
        return gusgu__classify(d, res);
    }
    uint16_t orig = 0;
    gusgu__step_set(d, "GET selector 2 (original value)");
    int rc0 = gusgu__sel2_get(d, &orig);
    if (rc0) {
        if (d->gone) return status_gone(d, res, si, "GET selector 2");
        if (rc0 == GUSGU__RC_GATE) return status_refused(d, res, si);
        si->exit_code = 7; res->ok = 0; res->usb = 1; res->err = gusgu__usb_err(d);
        snprintf(si->error, sizeof si->error, "GET selector 2 failed");
        snprintf(res->error, sizeof res->error, "%s", si->error);
        return gusgu__classify(d, res);
    }
    si->sel2_orig = orig;
    gusgu_light_state s;
    int rc = gusgu__read_status(d, &s, "status read");
    if (d->gone) return status_gone(d, res, si, "status read");
    int slow = rc == GUSGU__RC_GATE && d->gate_kind == GUSGU__GATE_SLOW;
    if (rc == GUSGU__RC_GATE && !slow) return status_refused(d, res, si);
    int restored = 0;
    if (!rc || slow) {
        if (slow) {   /* the read stopped; restore selector 2 after the pause */
            d->slow_hold = 0; d->wd_armed = 0; gusgu__settle_wait(d, h, 1);
        }
        int r1, r2; uint16_t back;
        gusgu__sel2_restore(d, &r1, &r2, &back);
        if (d->gone) return status_gone(d, res, si, "selector 2 restore");
        if (r1 == GUSGU__RC_GATE || r2 == GUSGU__RC_GATE) return status_refused(d, res, si);   /* selector 2 left as it is */
        restored = r1 == 0 && r2 == 0 && back == GUSGU__SEL2_HOME;
    }
    si->sel2_restored = restored;
    si->read_ok = !rc;
    si->slow = slow;
    if (slow) snprintf(si->error, sizeof si->error, "slow: request #%ld (%s) took %.0f ms (limit %.0f ms) but completed; read stopped there",
                       d->rq.slow.no, d->rq.slow.req, d->rq.slow.ms, d->slow_ms);
    si->exit_code = (rc || !restored) ? 11 : 0;
    if (!rc) gusgu__set_cst(res, &s, 1);
    res->ok = si->exit_code == 0;
    if (!res->ok) { snprintf(res->error, sizeof res->error, "%s", si->error); res->usb = rc && !slow; }
    res->err = res->ok ? GUSGU_OK : slow ? GUSGU_E_SLOW : gusgu__usb_err(d);
    return gusgu__classify(d, res);   /* keeps the err set above (classify only fills it in when empty) */
}

/* -------------------------------------------------------------- restore_sel2 ---- */
int gusgu_restore_sel2(gusgu_dev *d, const gusgu_hooks *h, int *restored) {
    int r0; if (!restored) restored = &r0;
    *restored = -1;
    if (d && d->gone) return GUSGU_E_DISCONNECTED;   /* nothing can be sent through a dead handle */
    if (!d || (d->flags & GUSGU_OPEN_MONITOR) || !d->inited) return GUSGU_OK;
    int armed = d->wd_armed;
    int paused = d->slow_hold || gusgu__mono_ms() < d->backoff_until;
    gusgu__call_begin(d, "restore");
    if (paused) { d->wd_armed = 0; gusgu__settle_wait(d, h, 1); }   /* a slow request ended the command: wait out the pause */
    int r1, r2; uint16_t back;
    gusgu__sel2_restore(d, &r1, &r2, &back);
    d->wd_armed = armed;
    if (d->gone) return GUSGU_E_DISCONNECTED;
    if (r1 == GUSGU__RC_GATE || r2 == GUSGU__RC_GATE) return gusgu__gate_class(d);
    *restored = (r1 == 0 && r2 == 0 && back == GUSGU__SEL2_HOME);
    if (*restored) return GUSGU_OK;
    return (r1 ? r1 : r2) == GUSGU__RC_POLICY ? GUSGU_E_INTERNAL : gusgu__usb_err(d);
}

/* ---------------------------------------------------------- friendly wrappers ---- */
int gusgu_light_status(gusgu_dev *d, gusgu_result *res) { return gusgu_exec(d, GUSGU_CMD_STATUS, NULL, 0, NULL, res); }
int gusgu_light_off(gusgu_dev *d, gusgu_result *res) { return gusgu_exec(d, GUSGU_CMD_OFF, NULL, 0, NULL, res); }
int gusgu_light_after_video(gusgu_dev *d, gusgu_result *res) { return gusgu_exec(d, GUSGU_CMD_AFTER_VIDEO, NULL, 0, NULL, res); }
int gusgu_light_init_blocks(gusgu_dev *d, gusgu_result *res) { return gusgu_exec(d, GUSGU_CMD_INIT_BLOCKS, NULL, 0, NULL, res); }
int gusgu_light_set_duty(gusgu_dev *d, int duty, gusgu_result *res) { return gusgu_exec(d, GUSGU_CMD_DUTY, &duty, 1, NULL, res); }

int gusgu_light_on(gusgu_dev *d, gusgu_channel ch, int duty_or_bright, gusgu_result *res) {
    if (duty_or_bright == GUSGU_BRIGHT)
        return gusgu_exec(d, ch == GUSGU_WARM ? GUSGU_CMD_WARM_ON_BRIGHT : GUSGU_CMD_COLD_ON_BRIGHT, NULL, 0, NULL, res);
    return gusgu_exec(d, ch == GUSGU_WARM ? GUSGU_CMD_WARM_ON_DIM : GUSGU_CMD_COLD_ON_DIM, &duty_or_bright, 1, NULL, res);
}

/* The active channel is found with a fresh status read (one extra full read); the command then runs on it. */
int gusgu_light_set_bright(gusgu_dev *d, int bright, gusgu_result *res) {
    if (!d || !res) return GUSGU_E_INVALID;
    gusgu_result *probe = malloc(sizeof *probe);
    if (!probe) return GUSGU_E_INTERNAL;
    int e = gusgu_exec(d, GUSGU_CMD_STATUS, NULL, 0, NULL, probe);
    if (e == GUSGU_OK && probe->state_kind && probe->state.active != GUSGU_COLD && probe->state.active != GUSGU_WARM) {
        *res = *probe;
        res->ok = 0; res->refused = 1; res->err = GUSGU_E_REFUSED;
        snprintf(res->error, sizeof res->error, "no single channel is on (state %s)", gusgu_mode_name(res->state.mode));
        e = GUSGU_E_REFUSED;
    } else if (e != GUSGU_OK) *res = *probe;
    else {
        int warm = probe->state.active == GUSGU_WARM;
        gusgu_cmd cmd = bright ? (warm ? GUSGU_CMD_WARM_BRIGHT : GUSGU_CMD_COLD_BRIGHT) : (warm ? GUSGU_CMD_WARM_PWM : GUSGU_CMD_COLD_PWM);
        e = gusgu_exec(d, cmd, NULL, 0, NULL, res);
    }
    free(probe);
    return e;
}

/* ----------------------------------------------------------------- levels ---- */
static int pct_ok(double p) { return p >= 0 && p <= 100; }

int gusgu_light_set_level(gusgu_dev *d, gusgu_channel ch, double pct, const gusgu_curve *curve, gusgu_result *res) {
    if (!d || !res) return GUSGU_E_INVALID;
    if (!pct_ok(pct)) {
        gusgu__result_begin(d, res, "level");
        res->ok = 0; res->refused = 1; res->err = GUSGU_E_INVALID;
        snprintf(res->error, sizeof res->error, "level must be 0..100 %%");
        return gusgu__classify(d, res);
    }
    gusgu_curve def = GUSGU_CURVE_DEFAULT_INIT;
    if (!curve) curve = &def;
    int duty = gusgu_level_to_duty(curve, gusgu_min_duty(d, ch), pct);
    if (duty == 0) return gusgu_light_off(d, res);
    return gusgu_light_on(d, ch, duty, res);   /* GUSGU_BRIGHT -> bright mode */
}

static double gamma_of(const gusgu_curve *c) {
    if (c->type == GUSGU_CURVE_LINEAR) return 1.0;
    return c->gamma > 0 ? c->gamma : GUSGU_DEFAULT_GAMMA;
}
/* duty the ramp uses at level p (0 -> the lowest lit duty, 100 -> 98: the bright mode is entered by the last step) */
static int ramp_duty(const gusgu_curve *c, int mind, double p) {
    if (p <= 0) return mind;
    if (p >= 100) return GUSGU_DUTY_MAX;
    return gusgu_level_to_duty(c, mind, p);
}

int gusgu_light_ramp(gusgu_dev *d, const gusgu_ramp *r, gusgu_result *res) {
    if (!d || !r || !res) return GUSGU_E_INVALID;
    gusgu__result_begin(d, res, "ramp");
    MONITOR_GUARD(d, res);
    if (d->gone) { res->has_ramp = 1; res->ramp.result = "gone"; res->ramp.last = -1; return gusgu__dead_result(d, res); }
    res->has_ramp = 1; res->ramp.result = "refused"; res->ramp.last = -1;
    if ((r->channel != GUSGU_COLD && r->channel != GUSGU_WARM) || !pct_ok(r->from_pct) || !pct_ok(r->to_pct) || r->ms > 600000) {
        res->ok = 0; res->refused = 1; res->err = GUSGU_E_INVALID;
        snprintf(res->error, sizeof res->error, "usage: ramp <channel> <from 0..100 %%> <to 0..100 %%> <ms 0..600000>");
        return gusgu__classify(d, res);
    }
    const gusgu_hooks *h = &r->hooks;
    gusgu_channel ch = r->channel;
    const gusgu_curve *cv = &r->curve;
    int mind = gusgu_min_duty(d, ch);
    int a = ramp_duty(cv, mind, r->from_pct), b = ramp_duty(cv, mind, r->to_pct);
    const uint16_t dr = ch == GUSGU_WARM ? GUSGU__WDUTY_REG : GUSGU__DUTY_REG;
    res->ramp.from = a; res->ramp.to = b; res->ramp.ms = (int)r->ms; res->ramp.step = 1;
    int a_args[1];

    /* from == to: just bring the channel to that level */
    if (r->from_pct == r->to_pct) {
        gusgu_cmd cmd; int na = 0;
        if (r->to_pct <= 0) cmd = GUSGU_CMD_OFF;
        else if (r->to_pct >= 100) cmd = ch == GUSGU_WARM ? GUSGU_CMD_WARM_ON_BRIGHT : GUSGU_CMD_COLD_ON_BRIGHT;
        else { cmd = ch == GUSGU_WARM ? GUSGU_CMD_WARM_ON_DIM : GUSGU_CMD_COLD_ON_DIM; a_args[0] = b; na = 1; }
        gusgu__exec_core(d, res, cmd, a_args, na, h, "ramp");
        if (res->ok) { res->ramp.result = "done"; res->ramp.last = r->to_pct > 0 && r->to_pct < 100 ? b : -1; }
        return gusgu__classify(d, res);
    }

    /* 1. bring the channel to the start level: PWM at the start duty (a ramp from 0 starts at the lowest lit duty) */
    a_args[0] = a;
    gusgu__exec_core(d, res, ch == GUSGU_WARM ? GUSGU_CMD_WARM_ON_DIM : GUSGU_CMD_COLD_ON_DIM, a_args, 1, h, "ramp");
    if (!res->ok) return gusgu__classify(d, res);
    if (gusgu__pwm_duty_reg(&res->state) != dr) {
        gusgu__refuse(d, res, GUSGU_E_REFUSED, "ramp: the channel is not in PWM after switching it on (state %s)", gusgu_mode_name(res->state.mode));
        return gusgu__classify(d, res);
    }
    /* 2. learn whether a SET keeps selector 2 (a guarded write of the duty it already has), as the duty-space ramp does */
    uint8_t cur = SV(&res->state, dr);
    if (cur != a || !d->set_keeps_sel2) {
        int w = gusgu__do_w(d, res, dr, cur, (uint8_t)a, GUSGU__LW_GUARDED);
        if (w) {
            res->ramp.result = w == GUSGU__WR_GATE ? gusgu__gate_result(d) : w == GUSGU__WR_USB ? (d->gone ? "gone" : "usb-error") : "mismatch";
            gusgu__fail(d, res, w, "ramp: first duty");
            gusgu__exec_tail(d, res, 1, 0);
            return gusgu__classify(d, res);
        }
    }
    /* 3. the schedule: one write per changed duty, at the time the (level-linear) curve reaches it */
    int dir = b > a ? 1 : -1, n = abs(b - a);
    int vals[GUSGU__RAMP_MAXN]; double offs[GUSGU__RAMP_MAXN];
    double g = gamma_of(cv), p0 = r->from_pct, p1 = r->to_pct, prev_t = 0;
    for (int k = 1; k <= n; k++) {
        int v = a + dir * k;
        double t;
        if (k == n) t = r->ms;
        else {
            double x = dir > 0 ? v - 0.5 : v + 0.5;   /* the continuous duty at which rounding switches to v */
            double frac = (x - mind) / (double)(GUSGU_DUTY_MAX - mind);
            if (frac < 0) { frac = 0; }
            if (frac > 1) { frac = 1; }
            double p = 100.0 * pow(frac, 1.0 / g);
            t = r->ms * (p - p0) / (p1 - p0);
            if (t < 0) { t = 0; }
            if (t > r->ms) { t = r->ms; }
        }
        if (t < prev_t) t = prev_t;
        prev_t = t;
        vals[k - 1] = v; offs[k - 1] = t;
    }
    int rr = gusgu__ramp_run(d, res, h, dr, a, b, n, vals, offs);
    (void)rr;
    /* 4. the end: bright mode or off, through the ordinary commands (each reads the state, checks, writes, reads back) */
    if (res->ok && !strcmp(res->ramp.result, "done") && (r->to_pct >= 100 || r->to_pct <= 0)) {
        char msg[sizeof res->msg]; snprintf(msg, sizeof msg, "%s", res->msg);
        gusgu__exec_core(d, res, r->to_pct >= 100 ? (ch == GUSGU_WARM ? GUSGU_CMD_WARM_BRIGHT : GUSGU_CMD_COLD_BRIGHT) : GUSGU_CMD_OFF,
                         NULL, 0, h, "ramp");
        if (res->ok) {
            snprintf(res->msg, sizeof res->msg, "%.200s; %s", msg, r->to_pct >= 100 ? "then bright" : "then off");
        }
    } else {
        gusgu__exec_tail(d, res, 1, 0);   /* failure off after a USB failure; the status read after the command */
    }
    return gusgu__classify(d, res);
}
