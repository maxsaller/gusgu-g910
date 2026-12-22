/* xuinfo.c - READ-ONLY probe (used for the Linux bring-up): GET_LEN and GET_INFO of XU4 selectors 2 and 3, nothing
 * else. Every request goes through the library's choke point (gusgu__req -> gusgu__request: request policy, then the
 * stream gate with its settle period, then the transport), so it cannot run during a stream or within the settle period
 * after one. It takes the device lock like every other gusgu process. No SET of any kind, no GET_CUR, no other selector.
 * Stops at the first failure or gate refusal (no retries).
 *
 * Expected (macOS, rounds 1-14): sel 2 len 2 info 0x03; sel 3 len 1 info 0x0b.
 *
 * Build (not part of the Makefile; links the static library, which keeps the internal symbols):
 *   cc -std=gnu11 -O2 -Wall -Wextra -Iinclude -Isrc tests/tools/xuinfo.c build/libgusgu.a -lm -o build/xuinfo
 *   (macOS: add -framework IOKit -framework CoreFoundation -framework CoreMediaIO)
 * Run: build/xuinfo [--sim]
 * Exit: 0 all four answered, 4 gate closed (stream / settling / slow: nothing more sent), 8 not found, 9 busy,
 *       10 a request failed, 15 camera gone, 1 usage. */
#include <stdio.h>
#include <string.h>
#include "core.h"

int main(int argc, char **argv) {
    int sim = argc == 2 && !strcmp(argv[1], "--sim");
    if (argc > 2 || (argc == 2 && !sim)) { fprintf(stderr, "usage: %s [--sim]\n", argv[0]); return 1; }
    gusgu_open_opts o;
    gusgu_open_opts_init(&o);
    o.backend = sim ? GUSGU_BACKEND_SIM : GUSGU_BACKEND_AUTO;
    gusgu_dev *d = NULL;
    char err[256];
    double t_open = gusgu__mono_ms();
    int rc = gusgu_open(&d, &o, err, sizeof err);
    printf("open: rc %d (%s) %.1f ms%s%s\n", rc, gusgu_strerror(rc), gusgu__mono_ms() - t_open, err[0] ? " - " : "", err);
    if (rc) return rc == GUSGU_E_BUSY ? 9 : 8;
    printf("device: %s %s\n", gusgu_device(d)->backend, gusgu_device(d)->path);
    double waited = 0;
    int g = gusgu_wait_settled(d, NULL, &waited);
    printf("settle: waited %.0f ms, gate %d (%s)\n", waited, g, gusgu_strerror(g));
    if (g) { gusgu_close(d); return 4; }
    static const struct { uint8_t sel, req; uint16_t len; const char *name; } q[] = {
        {2, GUSGU__GET_LEN, 2, "GET_LEN"}, {2, GUSGU__GET_INFO, 1, "GET_INFO"},
        {3, GUSGU__GET_LEN, 2, "GET_LEN"}, {3, GUSGU__GET_INFO, 1, "GET_INFO"}};
    int code = 0;
    for (unsigned i = 0; i < sizeof q / sizeof q[0]; i++) {
        uint8_t b[2] = {0, 0};
        double t = gusgu__mono_ms();
        int r = gusgu__req(d, q[i].req, q[i].sel, GUSGU__XU4, q[i].len, b);
        double ms = gusgu__mono_ms() - t;
        if (r == GUSGU__RC_GATE) { printf("XU4 sel %u %s: gate closed, nothing sent (%.1f ms)\n", q[i].sel, q[i].name, ms); code = 4; break; }
        if (r) {
            printf("XU4 sel %u %s: FAILED rc 0x%08x (%d) after %.1f ms; gone %d\n", q[i].sel, q[i].name, (unsigned)r, r, ms, gusgu_is_gone(d));
            code = gusgu_is_gone(d) ? 15 : 10;
            break;
        }
        if (q[i].len == 2) printf("XU4 sel %u %s: %u (bytes %02x %02x) %.2f ms\n", q[i].sel, q[i].name, (unsigned)(b[0] | (b[1] << 8)), b[0], b[1], ms);
        else printf("XU4 sel %u %s: 0x%02x %.2f ms\n", q[i].sel, q[i].name, b[0], ms);
    }
    gusgu_close(d);
    return code;
}
