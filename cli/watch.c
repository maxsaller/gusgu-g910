/* watch.c - stream state only (no lock, no request): stream-state, stream-watch (the helper's modes, JSON lines),
 * and `watch` (the same engine; text by default). */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cli.h"

void emit_stream_event(const gusgu_stream_info *si, int hb) {
    jreset();
    jb("{\"event\":\"stream\",\"state\":\"%s\",\"source\":", gusgu_stream_state_name(si->state));
    jstr(si->source);
    jb(",\"why\":");
    jstr(si->why);
    jb(",\"query_ms\":%.3f,\"ts\":", si->query_ms);
    jstr(ts_now());
    if (hb) jb(",\"hb\":true");
    jb("}");
    jemit();
}

static void text_line(const gusgu_stream_info *si) {
    printf("%s  %-7s %s (%s)\n", ts_now(), gusgu_stream_state_name(si->state), si->why, si->source);
    fflush(stdout);
}

static gusgu_dev *open_monitor(const cli_opts *o, int *code) {
    gusgu_open_opts oo;
    cli_open_opts(&oo, o, GUSGU_OPEN_MONITOR, 0);
    gusgu_dev *d = NULL;
    char err[300] = "";
    int rc = gusgu_open(&d, &oo, err, sizeof err);
    if (rc != GUSGU_OK) {
        fprintf(stderr, "%s: %s\n", o->prog, err[0] ? err : gusgu_strerror(rc));
        *code = cli_open_errcode(rc);
        return NULL;
    }
    return d;
}

static int state_code(gusgu_stream_state s) { return s == GUSGU_STREAM_IDLE ? 0 : s == GUSGU_STREAM_RUNNING ? 3 : 4; }

/* One query. json: the helper's line; else a text line. Exit 0 idle / 3 running / 4 unknown. */
static int once(const cli_opts *o, int json) {
    int code = 0;
    gusgu_dev *d = open_monitor(o, &code);
    if (!d) return code;
    setvbuf(stdout, NULL, _IOLBF, 0);
    gusgu_stream_info si;
    gusgu_stream_check(d, &si);
    if (json) emit_stream_event(&si, 0); else text_line(&si);
    code = state_code(si.state);
    gusgu_close(d);
    return code;
}

int cmd_stream_state(const cli_opts *o) { return once(o, 1); }
int cmd_watch_once(const cli_opts *o) { return once(o, o->json); }

static int loop(const cli_opts *o, int interval_ms, int json) {
    int code = 0;
    gusgu_dev *d = open_monitor(o, &code);
    if (!d) return code;
    cli_install_signals();
    setvbuf(stdout, NULL, _IOLBF, 0);
    gusgu_stream_info si, last;
    int first = 1;
    double last_emit = 0;
    memset(&last, 0, sizeof last);
    while (!g_stop) {
        gusgu_stream_check(d, &si);
        double now = mono_ms();
        int changed = first || si.state != last.state || strcmp(si.why, last.why);
        if (json) {
            if (changed || now - last_emit >= 1000) { emit_stream_event(&si, !changed); last_emit = now; }
        } else if (changed) text_line(&si);
        last = si;
        first = 0;
        if (ferror(stdout)) break;   /* the reader went away */
        struct pollfd p = {0, POLLIN, 0};
        int n = poll(&p, 1, interval_ms);
        if (n > 0) {
            char buf[256];
            ssize_t k = read(0, buf, sizeof buf);
            if (k == 0 || (k < 0 && errno != EINTR && errno != EAGAIN)) break;   /* EOF on stdin: leave */
        }
    }
    gusgu_close(d);
    return 0;
}

int cmd_stream_watch(const cli_opts *o, int interval_ms) { return loop(o, interval_ms, 1); }
int cmd_watch(const cli_opts *o, int interval_ms) { return loop(o, interval_ms, o->json); }
