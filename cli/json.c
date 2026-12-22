/* json.c - see json.h. */
#define _POSIX_C_SOURCE 200809L
#include "json.h"

#include <stdarg.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

static char g_jb[1 << 16];
static size_t g_jn;

void jreset(void) { g_jn = 0; }

void jb(const char *fmt, ...) {
    if (g_jn >= sizeof g_jb - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(g_jb + g_jn, sizeof g_jb - g_jn, fmt, ap);
    va_end(ap);
    if (k > 0) g_jn += (size_t)k;
    if (g_jn > sizeof g_jb - 2) g_jn = sizeof g_jb - 2;
}

void jstr(const char *s) {
    jb("\"");
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') jb("\\%c", ch);
        else if (ch < 0x20 || ch >= 0x7f) jb("\\u%04x", ch);
        else jb("%c", ch);
    }
    jb("\"");
}

void jemit(void) {
    g_jb[g_jn++] = '\n';
    fwrite(g_jb, 1, g_jn, stdout);   /* SIGPIPE is ignored in serve/watch: a closed pipe just fails here */
    fflush(stdout);
    g_jn = 0;
}

const char *ts_now(void) {
    static char b[24];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    time_t sec = tv.tv_sec;
    localtime_r(&sec, &tm);
    char h[16];
    strftime(h, sizeof h, "%H:%M:%S", &tm);
    snprintf(b, sizeof b, "%s.%03d", h, (int)(tv.tv_usec / 1000));
    return b;
}

double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
