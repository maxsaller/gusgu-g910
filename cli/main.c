/* main.c - gusgu: command line for the GUSGU G910 webcam's ring light. Argument parsing, environment, dispatch.
 * Sits on the public API only (include/gusgu.h). `serve` speaks the light lab line protocol lightlab-5. */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli.h"

volatile sig_atomic_t g_stop = 0;
static void on_stop_signal(int s) { g_stop = s; }

void cli_install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   /* no SA_RESTART: poll() must return */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

void cli_open_opts(gusgu_open_opts *oo, const cli_opts *c, unsigned flags, double lock_wait_s) {
    gusgu_open_opts_init(oo);
    oo->backend = c->sim ? GUSGU_BACKEND_SIM : GUSGU_BACKEND_AUTO;
    oo->flags = flags;
    if (!(flags & GUSGU_OPEN_MONITOR)) {
        if (c->raw) oo->flags |= GUSGU_OPEN_RAW_DUTY;
        if (c->ungated) oo->flags |= GUSGU_OPEN_CAMERA_UNGATED;
    }
    oo->lock_wait_s = lock_wait_s;
    oo->slow_limit_ms = c->slow_limit_ms;
}

int cli_open_errcode(int err) {
    switch (err) {
    case GUSGU_E_BUSY: return 9;
    case GUSGU_E_NOT_FOUND: return 8;
    case GUSGU_E_INVALID: case GUSGU_E_UNSUPPORTED: return 1;
    default: return 14;
    }
}

static void usage(FILE *f, const char *prog) {
    fprintf(f,
            "usage: %s [--sim] [--json] [--raw] [--ungated] <command> [args]\n"
            "\n"
            "  status                               read the light (one-shot)\n"
            "  light off                            everything off, back to rest\n"
            "  light cold|warm <duty 1..98>         that channel on in PWM (duty below 15 needs --raw)\n"
            "  light cold|warm bright               that channel on at full brightness\n"
            "  light duty <n>                       live duty change on the channel in PWM mode\n"
            "  light level cold|warm <pct>          0 = off, 100 = bright, else PWM via the curve (--linear, --gamma G)\n"
            "  light ramp [cold|warm] <from%%> <to%%> <ms>   level ramp (--linear, --gamma G)\n"
            "  light ramp --duty [--step n] <from> <to> <ms>   duty ramp on the channel in PWM mode\n"
            "  light after-video                    restore the leftovers of a video stop\n"
            "  light init-blocks                    initialise the PWM blocks after a power cycle (cold-boot state only)\n"
            "  cam list | get <name> | set <name> <value>   the standard camera controls\n"
            "  watch [--once] [interval_ms 20..1000]   stream state only (no request); --json: stream-watch lines\n"
            "  serve                                the light lab line protocol (%s) on stdin/stdout\n"
            "  stream-state | stream-watch [ms]     light lab compatibility (JSON lines)\n"
            "\n"
            "  --sim: simulated camera, no device access   --json: one JSON object per line   --raw: duty 1..98\n"
            "  --ungated: standard camera controls bypass the stream gate (cam only)   --version, -h/--help\n"
            "Environment: GUSGU_SLOW_LIMIT_MS (or LIGHTLAB_WATCHDOG_MS) 20..1400; GUSGU_SIM_* / LIGHTLAB_SIM_* (--sim).\n"
            "Exit codes: 0 ok, 1 usage, 2 refused, 3/4 stream running/not idle, 5 video started, 6 slow request, 7 mismatch,\n"
            "  8 no camera, 9 busy, 10 USB error, 12 cold boot, 13 cancelled, 14 internal, 15 camera unplugged / re-enumerated\n"
            "  (nothing more sent, no failure off; not a hang); serve: 0/1/7/8/9/10/11/15.\n",
            prog, GUSGU_PROTOCOL);
}

/* GUSGU_SLOW_LIMIT_MS, else the legacy LIGHTLAB_WATCHDOG_MS: 20..1400. Returns 0 or prints and returns 1. */
static int read_env(cli_opts *o) {
    const char *name = "GUSGU_SLOW_LIMIT_MS";
    const char *e = getenv(name);
    if (!e || !*e) { name = "LIGHTLAB_WATCHDOG_MS"; e = getenv(name); }
    if (!e || !*e) return 0;
    char *end = NULL;
    double v = strtod(e, &end);
    if (!end || *end || !isfinite(v) || v < 20 || v > 1400) {
        fprintf(stderr, "%s must be 20..1400 (got %s)\n", name, e);
        return 1;
    }
    o->slow_limit_ms = v;
    return 0;
}

static int all_digits(const char *s) { return *s && strspn(s, "0123456789") == strlen(s) && strlen(s) <= 7; }

int main(int argc, char **argv) {
    cli_opts o;
    memset(&o, 0, sizeof o);
    o.prog = argc > 0 ? argv[0] : "gusgu";
    char *pos[64];
    int np = 0, help = 0, version = 0;

#if GUSGU_TEST_NO_GATE
    {   /* NEGATIVE-CONTROL build: no stream gate. Simulation only, and only the commands the gate checks drive. */
        int sim_arg = 0;
        const char *cmd = NULL;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--sim")) sim_arg = 1;
            else if (!cmd && argv[i][0] != '-') cmd = argv[i];
        }
        if (!sim_arg || !cmd || (strcmp(cmd, "serve") && strcmp(cmd, "status"))) {
            fprintf(stderr, "NEGATIVE-CONTROL BUILD (-DGUSGU_TEST_NO_GATE=1: the stream gate is removed): runs only as `serve|status --sim`. Refusing.\n");
            return 1;
        }
        fprintf(stderr, "WARNING: NEGATIVE-CONTROL BUILD, the stream gate is removed (simulation only)\n");
    }
#endif

    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(a, "--sim")) o.sim = 1;
        else if (!strcmp(a, "--json")) o.json = 1;
        else if (!strcmp(a, "--raw")) o.raw = 1;
        else if (!strcmp(a, "--ungated")) o.ungated = 1;
        else if (!strcmp(a, "--once")) o.once = 1;
        else if (!strcmp(a, "--linear")) o.linear = 1;
        else if (!strcmp(a, "--duty")) o.duty_space = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) help = 1;
        else if (!strcmp(a, "--version")) version = 1;
        else if (!strcmp(a, "--gamma") || !strncmp(a, "--gamma=", 8) || !strcmp(a, "--step") || !strncmp(a, "--step=", 7)) {
            int is_gamma = !strncmp(a, "--gamma", 7);
            const char *val = strchr(a, '=') ? strchr(a, '=') + 1 : (i + 1 < argc ? argv[++i] : NULL);
            char *end = NULL;
            if (!val || !*val) { fprintf(stderr, "%s: %.*s needs a value\n", o.prog, is_gamma ? 7 : 6, a); return 1; }
            if (is_gamma) {
                double g = strtod(val, &end);
                if (*end || !isfinite(g) || g < 0.1 || g > 10) { fprintf(stderr, "%s: --gamma must be 0.1..10 (got %s)\n", o.prog, val); return 1; }
                o.has_gamma = 1; o.gamma = g;
            } else {
                long s = strtol(val, &end, 10);
                if (*end || s < 1 || s > GUSGU_DUTY_MAX - GUSGU_DUTY_MIN) { fprintf(stderr, "%s: --step must be 1..%d (got %s)\n", o.prog, GUSGU_DUTY_MAX - GUSGU_DUTY_MIN, val); return 1; }
                o.has_step = 1; o.step = (int)s;
            }
        } else if (a[0] == '-' && a[1]) { fprintf(stderr, "%s: unknown option %s (try --help)\n", o.prog, a); return 1; }
        else if (np < 64) pos[np++] = a;
    }
    if (help) { usage(stdout, o.prog); return 0; }
    if (version) { printf("gusgu %s (libgusgu %s, protocol %s)\n", GUSGU_VERSION_STRING, gusgu_version(), GUSGU_PROTOCOL); return 0; }
    if (np < 1) { usage(stderr, o.prog); return 1; }

    const char *cmd = pos[0];
    int stream_mode = !strcmp(cmd, "stream-state") || !strcmp(cmd, "stream-watch");
    int is_watch = !strcmp(cmd, "watch");
    int dev_cmd = !strcmp(cmd, "serve") || !strcmp(cmd, "status") || !strcmp(cmd, "light") || !strcmp(cmd, "cam");
    if (!stream_mode && !is_watch && !dev_cmd) { fprintf(stderr, "%s: unknown command \"%s\" (try --help)\n", o.prog, cmd); return 1; }

    /* options that belong to one command only */
    int curve_opts = o.linear || o.has_gamma || o.duty_space || o.has_step;
    if ((curve_opts && strcmp(cmd, "light")) || (o.once && !is_watch) || (o.ungated && strcmp(cmd, "cam") && dev_cmd)) {
        fprintf(stderr, "%s: option not valid for \"%s\" (try --help)\n", o.prog, cmd);
        return 1;
    }

    if (stream_mode || is_watch) {
        int interval = 100, num = 0;
        for (int i = 1; i < np; i++) {
            if (!num && all_digits(pos[i])) { num = 1; interval = (int)strtol(pos[i], NULL, 10); }
            else {
                if (stream_mode) fprintf(stderr, "usage: %s stream-state [--sim] | stream-watch [--sim] [interval_ms 20..1000]\n", o.prog);
                else fprintf(stderr, "usage: %s watch [--sim] [--json] [--once] [interval_ms 20..1000]\n", o.prog);
                return 1;
            }
        }
        if (!strcmp(cmd, "stream-state") && num) { fprintf(stderr, "usage: %s stream-state [--sim]\n", o.prog); return 1; }
        if (!strcmp(cmd, "stream-state")) return cmd_stream_state(&o);
        if (interval < 20 || interval > 1000) { fprintf(stderr, "%s: interval must be 20..1000 ms\n", !strcmp(cmd, "watch") ? "watch" : "stream-watch"); return 1; }
        if (is_watch) return o.once ? cmd_watch_once(&o) : cmd_watch(&o, interval);
        return cmd_stream_watch(&o, interval);
    }

    if (read_env(&o)) return 1;
    if (!strcmp(cmd, "serve") || !strcmp(cmd, "status")) {
        if (np != 1) { fprintf(stderr, "usage: %s %s [--sim]\n", o.prog, cmd); return 1; }
        return !strcmp(cmd, "serve") ? cmd_serve(&o) : cmd_status(&o);
    }
    if (!strcmp(cmd, "light")) return cmd_light(&o, np - 1, pos + 1);
    return cmd_cam(&o, np - 1, pos + 1);
}
