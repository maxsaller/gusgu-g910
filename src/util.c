/* util.c - small helpers shared by every module . */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <sys/time.h>
#include "internal.h"

double gusgu__mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

double gusgu__wall_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

void gusgu__sleep_ms(double ms) {
    if (ms <= 0) return;
    struct timespec ts = {(time_t)(ms / 1000), (long)(((long long)(ms * 1e6)) % 1000000000LL)};
    while (nanosleep(&ts, &ts) != 0) { /* EINTR: sleep the rest */ }
}

const char *gusgu__ts(char out[16]) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    char h[12];
    strftime(h, sizeof h, "%H:%M:%S", &tm);
    snprintf(out, 16, "%s.%03d", h, (int)(tv.tv_usec / 1000));
    return out;
}

const char *gusgu__env(const char *name) {
    char k[96];
    snprintf(k, sizeof k, "GUSGU_%s", name);
    const char *v = getenv(k);
    if (v && *v) return v;
    snprintf(k, sizeof k, "LIGHTLAB_%s", name);
    v = getenv(k);
    return (v && *v) ? v : NULL;
}

void gusgu__logf(gusgu_log_fn log, void *ctx, const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    size_t L = strlen(line);
    while (L && line[L - 1] == '\n') line[--L] = 0;
    if (log) log(ctx, line);
    else { fprintf(stderr, "%s\n", line); fflush(stderr); }
}

static const char *req_name(uint8_t r) {
    return r == GUSGU__SET_CUR ? "SET_CUR" : r == GUSGU__GET_CUR ? "GET_CUR" : r == GUSGU__GET_MIN ? "GET_MIN" :
           r == GUSGU__GET_MAX ? "GET_MAX" : r == GUSGU__GET_RES ? "GET_RES" : r == GUSGU__GET_LEN ? "GET_LEN" :
           r == GUSGU__GET_INFO ? "GET_INFO" : r == GUSGU__GET_DEF ? "GET_DEF" : "request";
}

void gusgu__describe_req(const gusgu_tp_req *r, uint16_t sel2_last, char *out, size_t n) {
    int in = r->request != GUSGU__SET_CUR;
    if (r->unit == GUSGU__XU4 && r->selector == GUSGU__SEL_REG_DATA && r->request == GUSGU__GET_CUR)
        snprintf(out, n, "GET_CUR XU4 sel 3 (reg 0x%04x)", sel2_last);
    else if (r->unit == GUSGU__XU4 && r->selector == GUSGU__SEL_REG_DATA && !in)
        snprintf(out, n, "SET_CUR XU4 sel 3 = 0x%02x (reg 0x%04x)", r->data ? r->data[0] : 0, sel2_last);
    else if (r->unit == GUSGU__XU4 && r->selector == GUSGU__SEL_REG_ADDR && !in && r->len == 2)
        snprintf(out, n, "SET_CUR XU4 sel 2 = 0x%04x", r->data ? (r->data[0] | (r->data[1] << 8)) : 0);
    else
        snprintf(out, n, "%s unit %u sel %u len %u", req_name(r->request), r->unit, r->selector, r->len);
}
