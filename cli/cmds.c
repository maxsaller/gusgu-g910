/* cmds.c - the one-shot device commands: status, light ..., cam .... Each opens the device (waiting up to 10 s for
 * the lock), runs the command through the library (whose settle wait a new process always pays), puts selector 2
 * back (gusgu_restore_sel2) and closes. One-shot commands never switch the light off at exit. */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cli.h"

static gusgu_result g_res;    /* the command's result (~25 KB: static) */
static gusgu_result g_res2;   /* a second one (status read before a ramp, selector 2 restore) */
static int g_json;

/* ---- hooks: cancellation by signal (SIGINT / SIGTERM / SIGHUP), progress lines in JSON mode ---- */
static int oneshot_wait(void *ctx, int max_ms) {
    gusgu_dev *d = ctx;
    double end = mono_ms() + (max_ms > 0 ? max_ms : 0);
    for (;;) {
        gusgu_stream_poll(d);
        if (g_stop) return GUSGU_WAIT_SIGNAL;
        double left = end - mono_ms();
        if (max_ms <= 0 || left <= 0) return GUSGU_WAIT_CONTINUE;
        poll(NULL, 0, left > 50 ? 50 : (int)left + 1);   /* a signal ends the sleep early */
        if (g_stop) return GUSGU_WAIT_SIGNAL;
    }
}
static void oneshot_progress(void *ctx, const gusgu_progress *p) {
    if (g_json) emit_progress(ctx, -1, p);
}
static gusgu_hooks hooks_for(gusgu_dev *d) {
    gusgu_hooks h;
    memset(&h, 0, sizeof h);
    h.wait = oneshot_wait;
    h.progress = oneshot_progress;
    h.ctx = d;
    return h;
}

int cli_err_exit(int err, const gusgu_result *res) {
    switch (err) {
    case GUSGU_E_INVALID: case GUSGU_E_REFUSED: return 2;
    case GUSGU_E_COLD_BOOT: return 12;
    case GUSGU_E_STREAMING: case GUSGU_E_SETTLING: return res && res->stream_abort ? 5 : 4;
    case GUSGU_E_SLOW: return 6;
    case GUSGU_E_MISMATCH: return 7;
    case GUSGU_E_DEVICE_GONE: return 10;
    case GUSGU_E_NOT_FOUND: return 8;
    case GUSGU_E_BUSY: return 9;
    case GUSGU_E_UNSUPPORTED: return 1;
    case GUSGU_E_CANCELLED: return 13;
    case GUSGU_E_INTERNAL: return 14;
    case GUSGU_E_DISCONNECTED: return 15;
    default: return err >= 0 ? 0 : 14;
    }
}

/* Open for a one-shot command; prints the failure (text, or JSON of the given kind) and sets *code. */
static gusgu_dev *open_dev(const cli_opts *o, unsigned flags, const char *cmd, int *code, int quiet) {
    gusgu_open_opts oo;
    cli_open_opts(&oo, o, flags, 10);
    gusgu_dev *d = NULL;
    char err[300] = "";
    int rc = gusgu_open(&d, &oo, err, sizeof err);
    if (rc == GUSGU_OK) return d;
    *code = cli_open_errcode(rc);
    const char *msg = err[0] ? err : gusgu_strerror(rc);
    if (rc == GUSGU_E_BUSY) msg = strstr(err, "unusable") ? "device lock file unusable" : "another lightlab process holds the device lock (a helper is running?)";
    if (rc == GUSGU_E_NOT_FOUND) msg = "GUSGU G910 (1bcf:2cb4) VC interface 0 not found or not openable";
    if (quiet) return NULL;
    if (o->json && !strcmp(cmd, "status")) emit_exit_line(NULL, rc == GUSGU_E_BUSY ? "busy" : "no-device", msg, NULL);
    else if (o->json) {
        jreset();
        jb("{\"cmd\":");
        jstr(cmd);
        jb(",\"ok\":false,\"refused\":false,\"error\":");
        jstr(msg);
        jb(",\"msg\":\"\",\"exit\":%d}", *code);
        jemit();
    } else fprintf(stderr, "%s: %s\n", o->prog, msg);
    return NULL;
}

static int arg_uint(const char *s, int lo, int hi, int *out) {
    if (!s || !*s || strlen(s) > 7) return -1;
    for (const char *p = s; *p; p++) if (*p < '0' || *p > '9') return -1;
    long v = strtol(s, NULL, 10);
    if (v < lo || v > hi) return -1;
    *out = (int)v;
    return 0;
}
static int arg_pct(const char *s, double *out) {
    char *end = NULL;
    if (!s || !*s) return -1;
    double v = strtod(s, &end);
    if (*end || !isfinite(v) || v < 0 || v > 100) return -1;
    *out = v;
    return 0;
}

static void state_text(const gusgu_light_state *s, char *out, size_t n) {
    const char *m = gusgu_mode_name(s->mode);
    if (s->mode == GUSGU_MODE_COLD_PWM || s->mode == GUSGU_MODE_WARM_PWM) snprintf(out, n, "%s, duty %d", m, s->duty);
    else snprintf(out, n, "%s", m);
}

/* ================================================================== status ==== */
static void status_stream_line(const gusgu_dev *d, const gusgu_status_info *si, const gusgu_result *res) {
    char e[420];
    snprintf(e, sizeof e, "%s", si->error);
    if (!strstr(e, "no camera request sent") && !strstr(e, "light state not fully read"))
        snprintf(e + strlen(e), sizeof e - strlen(e), "; %s", res->req.n ? "light state not fully read" : "no camera request sent");
    jreset();
    jb("{\"event\":\"status\",\"ts\":");
    jstr(ts_now());
    jb(",\"sim\":%s,\"read_ok\":false,\"refused\":true,\"error\":", gusgu_device(d)->sim ? "true" : "false");
    jstr(e);
    emit_stream(d);
    emit_req(res, d);
    jb("}");
    jemit();
}

int cmd_status(const cli_opts *o) {
    int code = 0;
    g_json = o->json;
    setvbuf(stdout, NULL, _IOLBF, 0);
    gusgu_dev *d = open_dev(o, o->raw ? GUSGU_OPEN_RAW_DUTY : 0, "status", &code, 0);
    if (!d) return code;
    cli_install_signals();
    gusgu_hooks h = hooks_for(d);
    gusgu_status_info si;
    memset(&si, 0, sizeof si);
    memset(&g_res, 0, sizeof g_res);
    gusgu_status_once(d, &h, &g_res, &si);
    int startup_fail = (si.exit_code == 7 || si.exit_code == 8) && !si.gone;
    if (si.gone) code = 15;   /* camera unplugged / re-enumerated: nothing more was sent */
    else if (startup_fail) code = 10;
    else if (si.refused) code = si.exit_code == 11 ? 6 : 4;   /* a slow request that closed the gate before the read began: 6 (contract), not 4 */
    else if (si.slow) code = 6;
    else code = (si.read_ok && si.sel2_restored == 1) ? 0 : 10;
    if (g_stop && si.refused) code = 13;   /* a signal ended the settle wait early */
    if (o->json) {
        if (si.gone) {
            emit_exit_line(d, "device-gone", si.error, &g_res);
        } else if (startup_fail) {
            emit_exit_line(d, startup_reason(&g_res), si.exit_code == 8 ? "GET_LEN check of XU4 selectors failed" : "GET selector 2 failed", &g_res);
        } else if (si.refused) {
            status_stream_line(d, &si, &g_res);
        } else {
            jreset();
            jb("{\"event\":\"status\",\"ts\":");
            jstr(ts_now());
            jb(",\"sim\":%s,\"sel2_orig\":\"%04x\",\"sel2_restored\":%s,\"read_ok\":%s,\"settle_wait_ms\":%.0f", gusgu_device(d)->sim ? "true" : "false",
               si.sel2_orig < 0 ? 0 : si.sel2_orig, si.sel2_restored == 1 ? "true" : "false", si.read_ok ? "true" : "false", si.settle_wait_ms);
            if (si.slow) { jb(",\"error\":"); jstr(si.error); }
            emit_device(d);
            emit_stream(d);
            emit_req(&g_res, d);
            if (si.read_ok && g_res.state_kind) emit_jstate(d, &g_res.state, 1);
            jb("}");
            jemit();
        }
    } else if (code == 0) {
        char t[80];
        state_text(&g_res.state, t, sizeof t);
        printf("light: %s\n", t);
        printf("channels: cold %s (duty %d), warm %s (duty %d)\n", gusgu_chan_mode_name(g_res.state.ch[0].mode), g_res.state.ch[0].duty,
               gusgu_chan_mode_name(g_res.state.ch[1].mode), g_res.state.ch[1].duty);
        if (g_res.state.cold_boot) printf("note: light controller not initialised (cold boot): run `%s light init-blocks`, or tap the ring-light button through one full cycle back to off\n", o->prog);
        gusgu_stream_info st;
        gusgu_stream_last(d, &st);
        printf("stream: %s (%s)\n", gusgu_stream_state_name(st.state), st.why);
    } else {
        fprintf(stderr, "%s: status: %s\n", o->prog, si.error[0] ? si.error : startup_fail ? "camera did not answer" : "read or selector 2 restore failed");
    }
    gusgu_close(d);
    return code;
}

/* =================================================================== light ==== */
enum { L_OFF, L_ON, L_DUTY, L_LEVEL, L_RAMP, L_AFTER, L_INIT };
struct lreq {
    int kind;
    int has_ch; gusgu_channel ch;
    int bright, duty;
    double pct, from, to;
    int ifrom, ito, ms;
};

static int light_usage(const cli_opts *o, const char *why) {
    if (why) fprintf(stderr, "%s: light: %s\n", o->prog, why);
    fprintf(stderr,
            "usage: %s light off\n"
            "       %s light cold|warm <duty 1..98 | bright>   (duty below 15 needs --raw)\n"
            "       %s light duty <n>\n"
            "       %s light level cold|warm <pct 0..100> [--linear | --gamma G]\n"
            "       %s light ramp [cold|warm] <from%%> <to%%> <ms 0..600000> [--linear | --gamma G]\n"
            "       %s light ramp [--duty [--step n]] <from> <to> <ms>   (duties; the channel in PWM mode)\n"
            "       %s light after-video\n"
            "       %s light init-blocks   (after a power cycle: initialise the PWM blocks; cold-boot state only)\n",
            o->prog, o->prog, o->prog, o->prog, o->prog, o->prog, o->prog, o->prog);
    return 1;
}

static int parse_channel(const char *s, gusgu_channel *ch) {
    if (!strcmp(s, "cold")) { *ch = GUSGU_COLD; return 0; }
    if (!strcmp(s, "warm")) { *ch = GUSGU_WARM; return 0; }
    return -1;
}

static int parse_light(const cli_opts *o, int argc, char **argv, struct lreq *r, int *code) {
    memset(r, 0, sizeof *r);
    *code = 1;
    if (argc < 1) { light_usage(o, NULL); return -1; }
    const char *sub = argv[0];
    int na = argc - 1;
    char **a = argv + 1;
    int uses_curve = 0;
    if (!strcmp(sub, "off")) {
        if (na) { light_usage(o, "off takes no arguments"); return -1; }
        r->kind = L_OFF;
    } else if (!strcmp(sub, "cold") || !strcmp(sub, "warm")) {
        r->kind = L_ON; r->has_ch = 1; r->ch = !strcmp(sub, "cold") ? GUSGU_COLD : GUSGU_WARM;
        if (na != 1) { light_usage(o, "expected <duty 1..98 | bright>"); return -1; }
        if (!strcmp(a[0], "bright")) r->bright = 1;
        else if (arg_uint(a[0], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &r->duty)) { light_usage(o, "duty must be an integer 1..98 or \"bright\""); return -1; }
    } else if (!strcmp(sub, "duty")) {
        r->kind = L_DUTY;
        if (na != 1 || arg_uint(a[0], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &r->duty)) { light_usage(o, "duty needs one integer 1..98"); return -1; }
    } else if (!strcmp(sub, "level")) {
        r->kind = L_LEVEL; uses_curve = 1;
        if (na != 2 || parse_channel(a[0], &r->ch) || arg_pct(a[1], &r->pct)) { light_usage(o, "level needs cold|warm and a percentage 0..100"); return -1; }
        r->has_ch = 1;
    } else if (!strcmp(sub, "ramp")) {
        r->kind = L_RAMP;
        if (na == 4) {
            if (parse_channel(a[0], &r->ch)) { light_usage(o, "ramp: the first argument must be cold or warm"); return -1; }
            r->has_ch = 1; a++; na--;
        }
        if (na != 3) { light_usage(o, "ramp needs [cold|warm] <from> <to> <ms>"); return -1; }
        if (arg_uint(a[2], 0, 600000, &r->ms)) { light_usage(o, "ramp: ms must be an integer 0..600000"); return -1; }
        if (o->duty_space) {
            if (r->has_ch) { light_usage(o, "ramp --duty works on the channel in PWM mode: leave out cold|warm"); return -1; }
            if (arg_uint(a[0], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &r->ifrom) || arg_uint(a[1], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &r->ito)) {
                light_usage(o, "ramp --duty: from and to must be integer duties 1..98"); return -1;
            }
            if (o->linear || o->has_gamma) { light_usage(o, "--linear/--gamma do not apply to --duty"); return -1; }
        } else {
            uses_curve = 1;
            if (arg_pct(a[0], &r->from) || arg_pct(a[1], &r->to)) { light_usage(o, "ramp: from and to must be percentages 0..100"); return -1; }
            if (o->has_step) { light_usage(o, "--step needs --duty"); return -1; }
        }
    } else if (!strcmp(sub, "after-video")) {
        if (na) { light_usage(o, "after-video takes no arguments"); return -1; }
        r->kind = L_AFTER;
    } else if (!strcmp(sub, "init-blocks")) {
        if (na) { light_usage(o, "init-blocks takes no arguments"); return -1; }
        r->kind = L_INIT;
    } else { light_usage(o, "unknown subcommand"); return -1; }
    if (o->duty_space && r->kind != L_RAMP) { light_usage(o, "--duty is a ramp option"); return -1; }
    if (o->has_step && r->kind != L_RAMP) { light_usage(o, "--step is a ramp option"); return -1; }
    if ((o->linear || o->has_gamma) && !uses_curve) { light_usage(o, "--linear/--gamma apply to level and ramp only"); return -1; }
    if (o->linear && o->has_gamma) { light_usage(o, "--linear and --gamma exclude each other"); return -1; }
    return 0;
}

static const char *light_cmd_name(const struct lreq *r) {
    switch (r->kind) {
    case L_OFF: return "light off";
    case L_ON: return r->bright ? "light bright" : "light on";
    case L_DUTY: return "light duty";
    case L_LEVEL: return "light level";
    case L_RAMP: return "light ramp";
    case L_INIT: return "light init-blocks";
    default: return "light after-video";
    }
}

static void print_light_result(const cli_opts *o, const char *name, int ret, const gusgu_result *res, int code) {
    if (!strcmp(name, "light init-blocks"))   /* every write with its read-back, also when it stopped part-way */
        for (int i = 0; i < res->nwrites; i++) {
            const gusgu_write *w = &res->writes[i];
            char rb[16] = "-";
            if (w->rb >= 0) snprintf(rb, sizeof rb, "%02x", (unsigned)(w->rb & 0xff));
            printf("write 0x%04x %02x -> %02x: %s, read back %s%s%s\n", w->reg, w->pre, w->nv, w->ok ? "ok" : w->sent ? "FAILED" : "not sent", rb,
                   w->error[0] ? ": " : "", w->error);
        }
    if (code == 0) {
        char t[80] = "";
        if (res->state_kind) state_text(&res->state, t, sizeof t);
        if (res->msg[0] && t[0]) printf("%s (%s)\n", res->msg, t);
        else if (res->msg[0]) printf("%s\n", res->msg);
        else if (t[0]) printf("light: %s\n", t);
        else printf("ok\n");
        return;
    }
    const char *e = res->error[0] ? res->error : gusgu_strerror(ret);
    fprintf(stderr, "%s: %s: %s\n", o->prog, name, e);
    if (res->off_ran) fprintf(stderr, "%s: the failure off ran%s%s\n", o->prog, res->off_error[0] ? ": " : "", res->off_error);
    if (code == 12) fprintf(stderr, "%s: run `%s light init-blocks`, or tap the ring-light button through one full cycle back to off\n", o->prog, o->prog);
    if (code == 6) fprintf(stderr, "%s: the camera is most likely fine: retry after 1 s\n", o->prog);
    if (code == 15) fprintf(stderr, "%s: nothing more was sent (no failure off, no selector-2 restore); a replugged camera needs `light init-blocks` (or the ring-light button cycled) before the light commands work\n", o->prog);
}

int cmd_light(const cli_opts *o, int argc, char **argv) {
    struct lreq r;
    int code = 1;
    g_json = o->json;
    if (parse_light(o, argc, argv, &r, &code)) return code;
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *name = light_cmd_name(&r);
    gusgu_dev *d = open_dev(o, o->raw ? GUSGU_OPEN_RAW_DUTY : 0, name, &code, 0);
    if (!d) return code;
    cli_install_signals();
    gusgu_hooks h = hooks_for(d);
    memset(&g_res, 0, sizeof g_res);
    double t0 = mono_ms();
    int ret = 0;
    int a[4];
    switch (r.kind) {
    case L_OFF:
        ret = gusgu_exec(d, GUSGU_CMD_OFF, NULL, 0, &h, &g_res);
        break;
    case L_ON: {
        gusgu_cmd c = r.ch == GUSGU_COLD ? (r.bright ? GUSGU_CMD_COLD_ON_BRIGHT : GUSGU_CMD_COLD_ON_DIM)
                                          : (r.bright ? GUSGU_CMD_WARM_ON_BRIGHT : GUSGU_CMD_WARM_ON_DIM);
        a[0] = r.duty;
        ret = gusgu_exec(d, c, r.bright ? NULL : a, r.bright ? 0 : 1, &h, &g_res);
        break;
    }
    case L_DUTY:
        a[0] = r.duty;
        ret = gusgu_exec(d, GUSGU_CMD_DUTY, a, 1, &h, &g_res);
        break;
    case L_AFTER:
        ret = gusgu_exec(d, GUSGU_CMD_AFTER_VIDEO, NULL, 0, &h, &g_res);
        break;
    case L_INIT:
        ret = gusgu_exec(d, GUSGU_CMD_INIT_BLOCKS, NULL, 0, &h, &g_res);
        break;
    case L_LEVEL: {
        /* gusgu_light_set_level() semantics (0 -> off, 100 -> bright, else PWM at the curve's duty), issued through
         * gusgu_exec() so that a signal cancels the settle wait. */
        gusgu_curve cv = {o->linear ? GUSGU_CURVE_LINEAR : GUSGU_CURVE_GAMMA, o->has_gamma ? o->gamma : 0};
        int duty = gusgu_level_to_duty(&cv, gusgu_min_duty(d, r.ch), r.pct);
        if (duty == 0) ret = gusgu_exec(d, GUSGU_CMD_OFF, NULL, 0, &h, &g_res);
        else if (duty == GUSGU_BRIGHT) ret = gusgu_exec(d, r.ch == GUSGU_COLD ? GUSGU_CMD_COLD_ON_BRIGHT : GUSGU_CMD_WARM_ON_BRIGHT, NULL, 0, &h, &g_res);
        else {
            a[0] = duty;
            ret = gusgu_exec(d, r.ch == GUSGU_COLD ? GUSGU_CMD_COLD_ON_DIM : GUSGU_CMD_WARM_ON_DIM, a, 1, &h, &g_res);
        }
        break;
    }
    case L_RAMP:
        if (o->duty_space) {
            a[0] = r.ifrom; a[1] = r.ito; a[2] = r.ms; a[3] = o->has_step ? o->step : 1;
            ret = gusgu_exec(d, GUSGU_CMD_RAMP, a, o->has_step ? 4 : 3, &h, &g_res);
        } else {
            if (!r.has_ch) {   /* the active channel; a ramp needs a channel when the light is off */
                ret = gusgu_exec(d, GUSGU_CMD_STATUS, NULL, 0, &h, &g_res2);
                if (ret >= 0 && g_res2.state_kind) {
                    int act = g_res2.state.active;
                    if (act == GUSGU_COLD || act == GUSGU_WARM) { r.ch = (gusgu_channel)act; r.has_ch = 1; }
                    else if (act == GUSGU_ACTIVE_NONE) {
                        snprintf(g_res.error, sizeof g_res.error, "the light is off: name the channel (light ramp cold|warm <from> <to> <ms>)");
                        g_res.refused = 1; ret = GUSGU_E_INVALID;
                    } else {
                        snprintf(g_res.error, sizeof g_res.error, "the light state does not name one active channel (%s): nothing done", gusgu_mode_name(g_res2.state.mode));
                        g_res.refused = 1; ret = GUSGU_E_REFUSED;
                    }
                } else if (ret >= 0) { g_res = g_res2; ret = GUSGU_E_INTERNAL; }
                else g_res = g_res2;
            }
            if (r.has_ch && ret >= 0) {
                gusgu_ramp rp;
                memset(&rp, 0, sizeof rp);
                rp.channel = r.ch; rp.from_pct = r.from; rp.to_pct = r.to; rp.ms = (unsigned)r.ms;
                rp.curve.type = o->linear ? GUSGU_CURVE_LINEAR : GUSGU_CURVE_GAMMA;
                rp.curve.gamma = o->has_gamma ? o->gamma : 0;
                rp.hooks = h;
                ret = gusgu_light_ramp(d, &rp, &g_res);
            }
        }
        break;
    }
    int ecode = ret >= 0 ? 0 : cli_err_exit(ret, &g_res);
    if (r.kind == L_RAMP && !r.has_ch && ret == GUSGU_E_INVALID) ecode = 1;   /* usage: no channel */
    if (g_stop && ret == GUSGU_E_SETTLING) ecode = 13;   /* a signal ended the settle wait early: cancelled */
    /* selector 2 back to 0x2000 (nothing is sent if the init never ran or after a USB failure) */
    int restored = -1;
    if (!g_res.usb && ret != GUSGU_E_DEVICE_GONE && !gusgu_is_gone(d)) {
        memset(&g_res2, 0, sizeof g_res2);
        int rr = gusgu_restore_sel2(d, &h, &restored);
        if (gusgu_is_gone(d)) {   /* the camera went away during the restore itself */
            ecode = 15; g_res.ok = 0; g_res.gone = 1;
            snprintf(g_res.error, sizeof g_res.error, "gone: the camera was unplugged or re-enumerated during the selector 2 restore");
        } else if (ecode == 0 && (rr < 0 || restored == 0)) {
            ecode = 10;
            if (!g_res.error[0]) snprintf(g_res.error, sizeof g_res.error, "selector 2 restore failed");
            g_res.ok = 0;
        }
    }
    double dur = mono_ms() - t0;
    if (o->json) emit_response(d, -1, name, &g_res, dur, 0, ecode);
    else print_light_result(o, name, ret, &g_res, ecode);
    gusgu_close(d);
    return ecode;
}

/* ===================================================================== cam ==== */
static void cam_json_head(const char *cmd, int ok, const char *err, int code) {
    jreset();
    jb("{\"cmd\":");
    jstr(cmd);
    jb(",\"ok\":%s,\"error\":", ok ? "true" : "false");
    if (err && *err) jstr(err); else jb("null");
    jb(",\"exit\":%d", code);
}

static int cam_usage(const cli_opts *o, const char *why) {
    if (why) fprintf(stderr, "%s: cam: %s\n", o->prog, why);
    fprintf(stderr, "usage: %s cam list | get <name> | set <name> <value>\n", o->prog);
    return 1;
}

int cmd_cam(const cli_opts *o, int argc, char **argv) {
    g_json = o->json;
    if (argc < 1) return cam_usage(o, NULL);
    const char *sub = argv[0];
    int list = !strcmp(sub, "list"), get = !strcmp(sub, "get"), set = !strcmp(sub, "set");
    if (!list && !get && !set) return cam_usage(o, "unknown subcommand");
    int ctrl = -1;
    long value = 0;
    if (list) { if (argc != 1) return cam_usage(o, "list takes no arguments"); }
    else {
        if (argc != (get ? 2 : 3)) return cam_usage(o, get ? "get needs a control name" : "set needs a control name and a value");
        ctrl = gusgu_cam_from_name(argv[1]);
        if (ctrl < 0) { fprintf(stderr, "%s: cam: unknown control \"%s\" (see: %s cam list)\n", o->prog, argv[1], o->prog); return 1; }
        if (set) {
            char *end = NULL;
            value = strtol(argv[2], &end, 10);
            if (!*argv[2] || *end) return cam_usage(o, "the value must be an integer");
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    char cmdname[40];
    snprintf(cmdname, sizeof cmdname, "cam %s", sub);
    int code = 0;
    gusgu_dev *d = open_dev(o, o->ungated ? GUSGU_OPEN_CAMERA_UNGATED : 0, cmdname, &code, list);
    if (!d) {
        if (!list) return code;
        if (code != 8) { fprintf(stderr, "%s: %s\n", o->prog, code == 9 ? "another process holds the device lock" : "cannot open the camera"); return code; }
        code = 0;   /* cam list without a camera: the table without values */
    }
    cli_install_signals();
    gusgu_hooks h = d ? hooks_for(d) : (gusgu_hooks){0};
    int ret = 0;
    if (list) {
        if (o->json) { cam_json_head(cmdname, 1, NULL, 0); jb(",\"controls\":["); }
        else printf("%-28s %-6s %8s %8s %8s %8s\n", "control", "unit/s", "cur", "min", "max", "def");
        for (int i = 0; i < GUSGU_CAM_NCTRL; i++) {
            const gusgu_cam_desc *cd = gusgu_cam_describe((gusgu_cam_ctrl)i);
            gusgu_cam_range rg;
            int32_t cur = 0;
            int have_cur = 0;
            memset(&rg, 0, sizeof rg);
            if (d) {
                gusgu_cam_range_get(d, (gusgu_cam_ctrl)i, &rg);
                have_cur = gusgu_cam_get(d, (gusgu_cam_ctrl)i, &cur) == GUSGU_OK;
            }
            if (o->json) {
                jb("%s{\"name\":", i ? "," : "");
                jstr(cd->name);
                jb(",\"unit\":%d,\"selector\":%d,\"len\":%d,\"signed\":%s,\"settable\":%s", cd->unit, cd->selector, cd->len, cd->is_signed ? "true" : "false",
                   cd->settable ? "true" : "false");
                if (have_cur) jb(",\"cur\":%d", (int)cur);
                if (rg.has_min) jb(",\"min\":%d", (int)rg.min);
                if (rg.has_max) jb(",\"max\":%d", (int)rg.max);
                if (rg.has_def) jb(",\"def\":%d", (int)rg.def);
                jb("}");
            } else {
                char us[16], c[16] = "-", mn[16] = "-", mx[16] = "-", df[16] = "-";
                snprintf(us, sizeof us, "%d/%d", cd->unit, cd->selector);
                if (have_cur) snprintf(c, sizeof c, "%d", (int)cur);
                if (rg.has_min) snprintf(mn, sizeof mn, "%d", (int)rg.min);
                if (rg.has_max) snprintf(mx, sizeof mx, "%d", (int)rg.max);
                if (rg.has_def) snprintf(df, sizeof df, "%d", (int)rg.def);
                printf("%-28s %-6s %8s %8s %8s %8s\n", cd->name, us, c, mn, mx, df);
            }
        }
        if (o->json) { jb("]}"); jemit(); }
        if (!d) fprintf(stderr, "%s: no camera: values not shown\n", o->prog);
    } else {
        int32_t v = 0;
        if (get) ret = gusgu_cam_get(d, (gusgu_cam_ctrl)ctrl, &v);
        else ret = gusgu_cam_set(d, (gusgu_cam_ctrl)ctrl, (int32_t)value);
        code = ret >= 0 ? 0 : cli_err_exit(ret, NULL);
        const char *cname = gusgu_cam_describe((gusgu_cam_ctrl)ctrl)->name;
        if (o->json) {
            cam_json_head(cmdname, code == 0, code ? gusgu_strerror(ret) : NULL, code);
            jb(",\"name\":");
            jstr(cname);
            if (code == 0) jb(",\"value\":%d", get ? (int)v : (int)value);
            jb("}");
            jemit();
        } else if (code == 0) {
            if (get) printf("%s = %d\n", cname, (int)v); else printf("%s set to %d\n", cname, (int)value);
        } else fprintf(stderr, "%s: %s %s: %s\n", o->prog, cmdname, cname, gusgu_strerror(ret));
    }
    if (d) {
        int restored = -1;
        if (ret != GUSGU_E_DEVICE_GONE && !gusgu_is_gone(d)) gusgu_restore_sel2(d, &h, &restored);
        gusgu_close(d);
    }
    return code;
}
