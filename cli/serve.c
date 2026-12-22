/* serve.c - `gusgu serve`: the light lab line protocol lightlab-5 on stdin/stdout, a port of the helper's mode_serve,
 * handle_line, serve_shutdown and input buffering. The device logic is the library's (gusgu_startup / gusgu_exec /
 * gusgu_quit / gusgu_shutdown); this file parses request lines and prints the response lines. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cli.h"

/* ---- stdin line buffer (the library's waits poll it, so that any new line interrupts a ramp) ---- */
static char g_in[8192];
static size_t g_inn = 0;
static int g_eof = 0;
static int input_pending(void) { return g_eof || memchr(g_in, '\n', g_inn) != NULL; }
static void input_fill(int timeout_ms) {
    struct pollfd p = {0, POLLIN, 0};
    int n = poll(&p, 1, timeout_ms);
    if (n <= 0) return;   /* timeout or EINTR (a signal: the caller checks g_stop) */
    if (g_inn == sizeof g_in) g_inn = 0;   /* a line longer than the buffer: drop it */
    ssize_t k = read(0, g_in + g_inn, sizeof g_in - g_inn);
    if (k > 0) g_inn += (size_t)k;
    else if (k == 0 || (errno != EINTR && errno != EAGAIN)) g_eof = 1;
}
static int input_take_line(char *out, size_t cap) {
    char *nl = memchr(g_in, '\n', g_inn);
    if (!nl) return 0;
    size_t L = (size_t)(nl - g_in);
    size_t n = L < cap - 1 ? L : cap - 1;
    memcpy(out, g_in, n);
    out[n] = 0;
    memmove(g_in, nl + 1, g_inn - L - 1);
    g_inn -= L + 1;
    return 1;
}

/* ---- hooks ---- */
static long g_cur_id = 0;   /* id of the request being handled (progress lines carry it) */

/* The helper's wait_until() split in two: this hook polls the OS and stdin for up to max_ms (in slices of at most
 * 100 ms, so that the stream is watched), and reports; the library keeps the schedule. */
static int serve_wait(void *ctx, int max_ms) {
    gusgu_dev *d = ctx;
    double end = mono_ms() + (max_ms > 0 ? max_ms : 0);
    for (;;) {
        gusgu_stream_poll(d);
        if (g_stop) return GUSGU_WAIT_SIGNAL;
        if (input_pending()) return GUSGU_WAIT_INTERRUPT;
        double left = end - mono_ms();
        if (max_ms <= 0 || left <= 0) return GUSGU_WAIT_CONTINUE;
        input_fill(left > 100 ? 100 : (int)left + 1);
        if (g_stop) return GUSGU_WAIT_SIGNAL;
    }
}
static void serve_progress(void *ctx, const gusgu_progress *p) { emit_progress(ctx, g_cur_id, p); }

static gusgu_hooks serve_hooks(gusgu_dev *d, const char *label) {
    gusgu_hooks h;
    memset(&h, 0, sizeof h);
    h.wait = serve_wait;
    h.progress = serve_progress;
    h.ctx = d;
    h.label = label;
    return h;
}

/* ---- request lines ---- */
static int arg_int(const char *s, int lo, int hi, int *out) {
    if (!s || !*s || strlen(s) > 7) return -1;
    for (const char *p = s; *p; p++) if (*p < '0' || *p > '9') return -1;
    long v = strtol(s, NULL, 10);
    if (v < lo || v > hi) return -1;
    *out = (int)v;
    return 0;
}

enum { K_NOARG, K_DUTY, K_RAMP, K_SAMPLE };
static const struct { const char *name; gusgu_cmd cmd; int kind; } CMDS[] = {
    {"cold-on-bright", GUSGU_CMD_COLD_ON_BRIGHT, K_NOARG}, {"cold-bright", GUSGU_CMD_COLD_BRIGHT, K_NOARG},
    {"cold-pwm", GUSGU_CMD_COLD_PWM, K_NOARG},             {"warm-on", GUSGU_CMD_WARM_ON, K_NOARG},
    {"warm-on-bright", GUSGU_CMD_WARM_ON_BRIGHT, K_NOARG},  {"warm-bright", GUSGU_CMD_WARM_BRIGHT, K_NOARG},
    {"warm-pwm", GUSGU_CMD_WARM_PWM, K_NOARG},             {"warm-off", GUSGU_CMD_WARM_OFF, K_NOARG},
    {"off", GUSGU_CMD_OFF, K_NOARG},                       {"cold-on-dim", GUSGU_CMD_COLD_ON_DIM, K_DUTY},
    {"warm-on-dim", GUSGU_CMD_WARM_ON_DIM, K_DUTY},         {"duty", GUSGU_CMD_DUTY, K_DUTY},
    {"duty-checked", GUSGU_CMD_DUTY_CHECKED, K_DUTY},       {"duty-bracketed", GUSGU_CMD_DUTY_BRACKETED, K_DUTY},
    {"ramp", GUSGU_CMD_RAMP, K_RAMP},                      {"sample", GUSGU_CMD_SAMPLE, K_SAMPLE},
    {"after-video", GUSGU_CMD_AFTER_VIDEO, K_NOARG},        {"sim-button-cycle", GUSGU_CMD_SIM_BUTTON_CYCLE, K_NOARG},
    {"init-blocks", GUSGU_CMD_INIT_BLOCKS, K_NOARG},
};

enum { H_CONTINUE = 0, H_QUIT = 1, H_FATAL = 2, H_GONE = 3 };
static long g_line_no = 0;
static gusgu_result g_res;    /* the latest command's result (kept: the fatal shutdown needs it) */
static gusgu_result g_sres;   /* startup / shutdown result */

static void refuse(const char *fmt, ...) GUSGU_PRINTF(1, 2);
static void refuse(const char *fmt, ...) {
    memset(&g_res, 0, sizeof g_res);
    g_res.ok = 0;
    g_res.refused = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_res.error, sizeof g_res.error, fmt, ap);
    va_end(ap);
}

/* One request line -> one response line. Returns H_QUIT after quit, H_FATAL after a USB error (exit follows). */
static int handle_line(gusgu_dev *d, char *line) {
    size_t L = strlen(line);
    while (L && (line[L - 1] == '\r' || line[L - 1] == ' ' || line[L - 1] == '\t')) line[--L] = 0;
    char *tok[10];
    int nt = 0;
    for (char *p = strtok(line, " \t"); p && nt < 10; p = strtok(NULL, " \t")) tok[nt++] = p;
    if (!nt) return H_CONTINUE;
    double t0 = mono_ms();
    g_line_no++;
    gusgu_sim_trigger(d, 'c', g_line_no);
    memset(&g_res, 0, sizeof g_res);
    g_res.ok = 1;
    int ai = 0, idv = 0;
    long id = 0;
    if (arg_int(tok[0], 1, 2147483647, &idv) == 0 || (strlen(tok[0]) <= 10 && strspn(tok[0], "0123456789") == strlen(tok[0]))) {
        id = strtol(tok[0], NULL, 10);
        ai = 1;
    }
    g_cur_id = id;
    char name[32];
    if (ai >= nt) {
        snprintf(name, sizeof name, "?");
        refuse("missing command");
        emit_response(d, id, name, &g_res, mono_ms() - t0, 0, -1);
        return H_CONTINUE;
    }
    snprintf(name, sizeof name, "%s", tok[ai]);
    char **a = tok + ai + 1;
    int na = nt - ai - 1;
    const char *n = name;
    int v = 0, from = 0, to = 0, ms = 0, step = 1, has_info = 0, quit = 0;
    int ret = 0, ran = 0;
    if (L > 200) refuse("line too long");
    else if (!strcmp(n, "status") || !strcmp(n, "stop")) {
        if (na) refuse("usage: %s", n);
        else {
            gusgu_hooks h = serve_hooks(d, !strcmp(n, "stop") ? "stop" : NULL);
            ret = gusgu_exec(d, GUSGU_CMD_STATUS, NULL, 0, &h, &g_res);
            ran = 1;
        }
    } else if (!strcmp(n, "info")) {
        if (na) refuse("usage: info");
        else {
            has_info = 1;
            snprintf(g_res.msg, sizeof g_res.msg, "info");
        }
    } else if (!strcmp(n, "quit")) {
        if (na) refuse("usage: quit");
        else {
            quit = 1;
            ret = gusgu_quit(d, NULL, &g_res);   /* the settle wait of a quit is not interruptible (as in the helper) */
            ran = 1;
        }
    } else {
        int k = -1;
        for (size_t i = 0; i < sizeof CMDS / sizeof CMDS[0]; i++)
            if (!strcmp(n, CMDS[i].name)) { k = (int)i; break; }
        if (k < 0) refuse("unknown command");
        else {
            gusgu_hooks h = serve_hooks(d, NULL);
            int args[4];
            int nargs = 0, bad = 0;
            switch (CMDS[k].kind) {
            case K_NOARG:
                if (na) { refuse("usage: %s", n); bad = 1; }
                break;
            case K_DUTY:
                if (na != 1 || arg_int(a[0], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &v)) {
                    refuse("usage: %s <duty %d..%d>", n, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
                    bad = 1;
                } else { args[0] = v; nargs = 1; }
                break;
            case K_RAMP:
                if ((na != 3 && na != 4) || arg_int(a[0], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &from) ||
                    arg_int(a[1], GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, &to) || arg_int(a[2], 0, 600000, &ms) ||
                    (na == 4 && arg_int(a[3], 1, GUSGU_DUTY_MAX - GUSGU_DUTY_MIN, &step))) {
                    refuse("usage: ramp <from %d..%d> <to %d..%d> <ms 0..600000> [step 1..%d]", GUSGU_DUTY_MIN, GUSGU_DUTY_MAX,
                           GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, GUSGU_DUTY_MAX - GUSGU_DUTY_MIN);
                    bad = 1;
                } else { args[0] = from; args[1] = to; args[2] = ms; args[3] = step; nargs = na; }
                break;
            case K_SAMPLE:
                if (na != 1 || arg_int(a[0], 1, 5000, &v)) { refuse("usage: sample <n 1..5000>"); bad = 1; }
                else { args[0] = v; nargs = 1; }
                break;
            }
            if (!bad) {
                ret = gusgu_exec(d, CMDS[k].cmd, nargs ? args : NULL, nargs, &h, &g_res);
                ran = 1;
            }
        }
    }
    (void)ret;
    (void)ran;
    int gone = g_res.gone || ret == GUSGU_E_DISCONNECTED || gusgu_is_gone(d);
    int fatal = g_res.usb || ret == GUSGU_E_DEVICE_GONE;
    emit_response(d, id, name, &g_res, mono_ms() - t0, has_info, -1);
    if (gone) return H_GONE;   /* the camera was unplugged / re-enumerated: serve ends at once, nothing more is sent */
    if (quit) return fatal ? H_FATAL : H_QUIT;
    return fatal ? H_FATAL : H_CONTINUE;
}

/* End of serve: the library's shutdown (off, final status, selector 2 restore, all through the gate), then the exit line. */
static int serve_shutdown(gusgu_dev *d, const char *reason, int fatal) {
    gusgu_shutdown_info si;
    memset(&si, 0, sizeof si);
    char err[sizeof g_res.error + sizeof g_res.off_error + 4] = "";
    if (fatal) {   /* the failed command already made its one off attempt; the error is its text (+ the off's) */
        snprintf(err, sizeof err, "%s%s%s", g_res.error, g_res.off_error[0] ? "; " : "", g_res.off_error);
        gusgu_shutdown(d, 1, &g_res, NULL, &g_sres, &si);
    } else {
        memset(&g_sres, 0, sizeof g_sres);
        gusgu_sim_trigger(d, 's', 0);
        gusgu_shutdown(d, 0, NULL, NULL, &g_sres, &si);
        snprintf(err, sizeof err, "%s", g_sres.off_error);
    }
    if (si.exit_code == 15) reason = "device-gone";   /* the camera went away (also: during the shutdown itself) */
    int as_is = si.light_left_as_is, skipped = si.sel2_restored < 0;
    jreset();
    jb("{\"event\":\"exit\",\"reason\":\"%s\",\"off_ok\":", reason);
    if (as_is || si.off_ok < 0) jb("null"); else jb("%s", si.off_ok ? "true" : "false");
    jb(",\"sel2_restored\":");
    if (si.sel2_restored < 0) jb("null"); else jb("%s", si.sel2_restored ? "true" : "false");
    jb(",\"light_left_as_is\":%s,\"off_skipped\":", as_is ? "true" : "false");
    if (si.off_skipped[0]) jstr(si.off_skipped); else jb("null");
    jb(",\"init\":%s,\"ts\":", gusgu_initialized(d) ? "true" : "false");
    jstr(ts_now());
    if (err[0]) { jb(",\"error\":"); jstr(err); }
    emit_stream(d);
    emit_regs_age(d, g_sres.state_kind != 0);
    emit_req(&g_sres, d);
    emit_writes(&g_sres);
    if (g_sres.state_kind) emit_jstate(d, &g_sres.state, 1);
    jb("}");
    jemit();
    fprintf(stderr, "serve: exit (%s), off %s, sel 2 %s%s%s\n", reason, as_is ? "NOT SENT (light left as is)" : si.off_ok == 1 ? "ok" : "NOT CONFIRMED",
            skipped ? "not restored (skipped)" : si.sel2_restored == 1 ? "restored" : "NOT restored", skipped ? ": " : "", skipped ? si.off_skipped : "");
    return si.exit_code;
}

int cmd_serve(const cli_opts *o) {
    cli_install_signals();
    setvbuf(stdout, NULL, _IOLBF, 0);
    gusgu_open_opts oo;
    cli_open_opts(&oo, o, GUSGU_OPEN_RAW_DUTY, 0);
    gusgu_dev *d = NULL;
    char oerr[300] = "";
    int rc = gusgu_open(&d, &oo, oerr, sizeof oerr);
    if (rc != GUSGU_OK) {
        if (rc == GUSGU_E_BUSY) {
            emit_exit_line(NULL, "busy", strstr(oerr, "unusable") ? "device lock file unusable" : "another lightlab process holds the device lock (a helper is running?)", NULL);
            return 9;
        }
        if (rc == GUSGU_E_NOT_FOUND) {
            emit_exit_line(NULL, "no-device", "GUSGU G910 (1bcf:2cb4) VC interface 0 not found or not openable", NULL);
            return 8;
        }
        fprintf(stderr, "%s serve: %s\n", o->prog, oerr[0] ? oerr : gusgu_strerror(rc));
        return rc == GUSGU_E_INVALID || rc == GUSGU_E_UNSUPPORTED ? 1 : 14;
    }

    /* Startup: the library asks the OS first and sends nothing unless the stream is idle and settled; a closed gate
     * defers the init to the first command (not an error). */
    memset(&g_sres, 0, sizeof g_sres);
    gusgu_hooks sh = serve_hooks(d, NULL);
    int stage = 0;
    rc = gusgu_startup(d, &sh, &g_sres, &stage);
    if (rc == GUSGU_E_DISCONNECTED) {   /* the camera went away during the startup: nothing more is sent */
        emit_exit_line(d, "device-gone", g_sres.error[0] ? g_sres.error : gusgu_strerror(rc), &g_sres);
        gusgu_close(d);
        return 15;
    }
    if (rc == GUSGU_E_DEVICE_GONE) {
        const char *why;
        if (stage == 8) why = g_sres.req.fail.set ? "GET_LEN check of XU4 selectors: request failed (camera not answering?)" : "GET_LEN check of XU4 selectors: unexpected lengths";
        else why = strstr(g_sres.req.fail.step, "selector 2") ? "GET selector 2 failed" : "status read failed";
        emit_exit_line(d, startup_reason(&g_sres), why, &g_sres);
        gusgu_close(d);
        return stage == 8 ? 8 : 7;
    }
    if (rc != GUSGU_OK && rc != GUSGU_E_STREAMING && rc != GUSGU_E_SETTLING && rc != GUSGU_E_SLOW) {
        fprintf(stderr, "%s serve: startup failed: %s\n", o->prog, gusgu_strerror(rc));
        gusgu_close(d);
        return 14;
    }
    int deferred = !gusgu_initialized(d);
    const gusgu_device_info *di = gusgu_device(d);
    jreset();
    jb("{\"event\":\"ready\",\"version\":\"%s\",\"impl\":\"%s\",\"sim\":%s,\"init\":%s,\"sel2_orig\":", GUSGU_PROTOCOL, CLI_IMPL,
       di->sim ? "true" : "false", deferred ? "false" : "true");
    if (deferred) jb("null"); else jb("\"%04x\"", gusgu_sel2_orig(d));
    jb(",\"pid\":%d,\"watchdog_ms\":%.0f,\"slow_backoff_ms\":%.0f,\"settle_ms\":%.0f,\"settle_wait_ms\":%.0f,\"ts\":", (int)getpid(),
       gusgu_slow_limit_ms(d), (double)GUSGU_SLOW_BACKOFF_MS, gusgu_settle_ms(d), g_sres.settle_wait_ms);
    jstr(ts_now());
    emit_device(d);
    emit_stream(d);
    emit_regs_age(d, !deferred);
    emit_req(&g_sres, d);
    if (!deferred) {
        gusgu_light_state s;
        if (gusgu_last_state(d, &s, NULL)) emit_jstate(d, &s, 1);
    } else {
        jb(",\"regs\":null,\"regs_full\":false,\"mode\":\"unknown\",\"channel\":null,\"rest\":false,\"duty\":null,\"block\":\"unknown\",\"blocks\":null");
        emit_can(d, NULL);
        jb(",\"msg\":");
        if (g_sres.req.slow.set || rc == GUSGU_E_SLOW) jstr("light state not read: a startup request was slow (it completed); the first command reads it after a short pause");
        else if (rc == GUSGU_E_SETTLING) jstr("light state not read: camera settling after video");
        else jstr("light state not read: video running or unknown");
    }
    jb("}");
    jemit();

    char line[512];
    int code;
    for (;;) {
        if (g_stop) { code = serve_shutdown(d, "signal", 0); break; }
        if (input_take_line(line, sizeof line)) {
            int h = handle_line(d, line);
            if (h == H_QUIT) { code = serve_shutdown(d, "quit", 0); break; }
            if (h == H_FATAL) { code = serve_shutdown(d, "usb-error", 1); break; }
            if (h == H_GONE) { code = serve_shutdown(d, "device-gone", 1); break; }
            continue;
        }
        if (g_eof) { code = serve_shutdown(d, "eof", 0); break; }
        input_fill(100);
        gusgu_stream_poll(d);   /* watch the OS between commands (settle clock) */
    }
    gusgu_close(d);
    return code;
}
