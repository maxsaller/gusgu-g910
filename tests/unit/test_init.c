/* test_init.c - init-blocks (gusgu_light_init_blocks, GUSGU_CMD_INIT_BLOCKS): the software initialisation of the PWM
 * blocks after a power cycle, library level, SIMULATION ONLY (GUSGU_SIM_COLD_BOOT / GUSGU_SIM_REGS / DROP_WRITES /
 * FAIL_AT / GONE / STREAM; no camera is ever touched). The sim's request audit (GUSGU_SIM_AUDIT) is the independent
 * record of what reached the emulated camera: every selector-3 SET is paired with the selector-2 address before it.
 * Exit 0 = pass. */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gusgu.h"

static long n_checks, n_fail;
#define CHECK(cond, ...) do { n_checks++; if (!(cond)) { n_fail++; if (n_fail <= 60) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static char g_audit[512], g_stream[512];
static gusgu_result g_res;   /* ~25 KB: static */

static void logcb(void *ctx, const char *line) { (void)ctx; (void)line; }

/* The seven approved init writes, in the firmware's order. */
static const uint16_t IREG[7] = {0x2c81, 0x2c84, 0x2c8a, 0x2c05, 0x2c91, 0x2c94, 0x2c9a};
static const uint8_t IVAL[7] = {0x04, 0x63, 0x42, 0x01, 0x04, 0x63, 0x42};

/* ---- audit: selector-3 SETs with their register (the latest selector-2 SET before them) ---- */
typedef struct { uint16_t reg; uint8_t val; int saw_2050, saw_204c; } aset;
static aset g_sets[512];
static int g_nsets;
static long g_nreq;
static void audit_load(void) {
    g_nsets = 0; g_nreq = 0;
    FILE *f = fopen(g_audit, "r");
    if (!f) return;
    char line[700];
    uint16_t sel2 = 0;
    int s2050 = 0, s204c = 0;
    while (fgets(line, sizeof line, f)) {
        g_nreq++;
        if (!strstr(line, "\"req\":\"SET_CUR\"") || !strstr(line, "\"unit\":4,")) continue;
        const char *v = strstr(line, "\"value\":\"");
        if (!v) continue;
        v += 9;
        unsigned b0 = 0, b1 = 0;
        if (strstr(line, "\"sel\":2,")) {
            if (sscanf(v, "%2x%2x", &b0, &b1) == 2) sel2 = (uint16_t)(b0 | (b1 << 8));
            if (sel2 == 0x2050) s2050 = 1;
            if (sel2 == 0x204c) s204c = 1;
        } else if (strstr(line, "\"sel\":3,") && sscanf(v, "%2x", &b0) == 1 && g_nsets < 512) {
            g_sets[g_nsets].reg = sel2; g_sets[g_nsets].val = (uint8_t)b0;
            g_sets[g_nsets].saw_2050 = s2050; g_sets[g_nsets].saw_204c = s204c;
            g_nsets++;
            s2050 = s204c = 0;
        }
    }
    fclose(f);
}

static void env_reset(void) {
    static const char *const V[] = {"GUSGU_SIM_COLD_BOOT", "GUSGU_SIM_REGS", "GUSGU_SIM_DROP_WRITES", "GUSGU_SIM_FAIL_AT", "GUSGU_SIM_GONE",
                                    "GUSGU_SIM_STREAM", "GUSGU_SIM_DEVICE", "GUSGU_SIM_SUSPEND", "LIGHTLAB_SIM_COLD_BOOT", "LIGHTLAB_SIM_REGS"};
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) unsetenv(V[i]);
    unlink(g_audit);
    setenv("GUSGU_SIM_AUDIT", g_audit, 1);
    setenv("GUSGU_SIM_SETTLE_MS", "0", 1);
}

static gusgu_dev *open_sim(void) {
    gusgu_open_opts o;
    gusgu_open_opts_init(&o);
    o.backend = GUSGU_BACKEND_SIM;
    o.log = logcb;
    gusgu_dev *d = NULL;
    char err[200] = "";
    int r = gusgu_open(&d, &o, err, sizeof err);
    if (r) { printf("open failed: %d %s\n", r, err); return NULL; }
    return d;
}

static int n_init_sets(void) {   /* audit SETs that are init writes */
    int n = 0;
    for (int i = 0; i < g_nsets; i++)
        for (int k = 0; k < 7; k++) if (g_sets[i].reg == IREG[k] && g_sets[i].val == IVAL[k]) { n++; break; }
    return n;
}

/* A state that must be refused: nothing at all may be written. */
static void refused_case(const char *regs, const char *label) {
    env_reset();
    setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
    if (regs) setenv("GUSGU_SIM_REGS", regs, 1);
    gusgu_dev *d = open_sim();
    if (!d) { CHECK(0, "%s: open", label); return; }
    int e = gusgu_light_init_blocks(d, &g_res);
    CHECK(e == GUSGU_E_REFUSED && g_res.refused && !g_res.ok && g_res.nwrites == 0, "%s: refused with no write (e %d, refused %d, nwrites %d)", label, e, g_res.refused, g_res.nwrites);
    CHECK(!strncmp(g_res.error, "init-blocks refused: ", 21), "%s: error text '%s'", label, g_res.error);
    CHECK(g_res.state_kind == 1 && g_res.state.valid, "%s: the response carries the state that was read", label);
    gusgu_close(d);
    audit_load();
    CHECK(g_nsets == 0, "%s: %d selector-3 SETs reached the emulated camera (want 0)", label, g_nsets);
}

int main(void) {
    snprintf(g_audit, sizeof g_audit, "/tmp/gusgu-test-init-%d.audit", (int)getpid());
    snprintf(g_stream, sizeof g_stream, "/tmp/gusgu-test-init-%d.stream", (int)getpid());
    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir && *tmpdir) {
        snprintf(g_audit, sizeof g_audit, "%s/gusgu-test-init-%d.audit", tmpdir, (int)getpid());
        snprintf(g_stream, sizeof g_stream, "%s/gusgu-test-init-%d.stream", tmpdir, (int)getpid());
    }
    int e;

    /* ---- 1. the pristine power-up state: init, verify, then the light works; a second init is a no-op ---- */
    env_reset();
    setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
    gusgu_dev *d = open_sim();
    CHECK(d != NULL, "open sim (cold boot)");
    if (!d) return 1;
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.state.cold_boot && g_res.state.block == GUSGU_BLOCK_COLD_BOOT, "status: cold-boot (block %s)", gusgu_block_name(g_res.state.block));
    e = gusgu_light_on(d, GUSGU_COLD, 50, &g_res);
    CHECK(e == GUSGU_E_COLD_BOOT && g_res.nwrites == 0, "cold-on-dim 50 before the init: GUSGU_E_COLD_BOOT, nothing written (%d)", e);
    CHECK(strstr(g_res.error, "run init-blocks") != NULL, "the cold-boot refusal names init-blocks: %s", g_res.error);
    unlink(g_audit);
    e = gusgu_light_init_blocks(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.ok && !g_res.refused && !g_res.noop, "init-blocks: ok (%d, %s)", e, g_res.error);
    CHECK(g_res.nwrites == 7, "init-blocks: 7 writes (%d)", g_res.nwrites);
    for (int i = 0; i < 7 && i < g_res.nwrites; i++) {
        const gusgu_write *w = &g_res.writes[i];
        CHECK(w->reg == IREG[i] && w->pre == 0 && w->nv == IVAL[i] && w->rb == IVAL[i] && w->ok && w->sent && !w->pinned,
              "write %d: 0x%04x %02x -> %02x rb %d ok %d (want 0x%04x 00 -> %02x read back)", i, w->reg, w->pre, w->nv, w->rb, w->ok, IREG[i], IVAL[i]);
        CHECK(w->name && !strncmp(w->name, "init: ", 6), "write %d: an init row (%s)", i, w->name ? w->name : "NULL");
    }
    CHECK(g_res.state_kind == 1 && g_res.state.mode == GUSGU_MODE_OFF && g_res.state.rest && g_res.state.block == GUSGU_BLOCK_BUTTON &&
              g_res.state.ch[0].block == GUSGU_BLOCK_BUTTON && g_res.state.ch[1].block == GUSGU_BLOCK_BUTTON && !g_res.state.cold_boot,
          "after the init: mode off, rest, both blocks button (mode %s, rest %d, block %s)", gusgu_mode_name(g_res.state.mode), g_res.state.rest,
          gusgu_block_name(g_res.state.block));
    CHECK(!g_res.off_ran && !g_res.usb && !g_res.gate, "no failure off, no usb/gate flag");
    CHECK(strstr(g_res.msg, "PWM blocks initialised") == g_res.msg, "msg: %s", g_res.msg);
    audit_load();
    CHECK(g_nsets == 7, "audit: exactly 7 selector-3 SETs during the init (%d)", g_nsets);
    for (int i = 0; i < 7 && i < g_nsets; i++) {
        CHECK(g_sets[i].reg == IREG[i] && g_sets[i].val == IVAL[i], "audit SET %d: 0x%04x = %02x (want 0x%04x = %02x)", i, g_sets[i].reg, g_sets[i].val, IREG[i], IVAL[i]);
        CHECK(g_sets[i].saw_2050 && g_sets[i].saw_204c, "audit SET %d: both switches re-read just before it (0x2050 %d, 0x204c %d)", i, g_sets[i].saw_2050, g_sets[i].saw_204c);
    }
    unlink(g_audit);
    e = gusgu_light_init_blocks(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.ok && g_res.noop && g_res.nwrites == 0 && strstr(g_res.msg, "already initialised") == g_res.msg,
          "second init-blocks: ok, noop, nothing written (%d, %s)", e, g_res.msg);
    audit_load();
    CHECK(g_nsets == 0, "second init-blocks: no selector-3 SET (%d)", g_nsets);
    e = gusgu_light_on(d, GUSGU_COLD, 50, &g_res);
    CHECK(e == GUSGU_OK && g_res.state.mode == GUSGU_MODE_COLD_PWM && g_res.state.duty == 50, "cold-on-dim 50 after the init: cold-pwm 50 (%d, %s)", e, g_res.error);
    e = gusgu_light_on(d, GUSGU_COLD, GUSGU_BRIGHT, &g_res);
    CHECK(e == GUSGU_OK && g_res.state.mode == GUSGU_MODE_COLD_BRIGHT, "cold bright (%d)", e);
    e = gusgu_light_on(d, GUSGU_WARM, 50, &g_res);
    CHECK(e == GUSGU_OK && g_res.state.mode == GUSGU_MODE_WARM_PWM && g_res.state.duty == 50, "warm-on-dim 50 (%d, %s)", e, g_res.error);
    e = gusgu_light_init_blocks(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.noop && g_res.nwrites == 0, "init-blocks with the warm light on and the blocks initialised: noop, nothing written (%d)", e);
    e = gusgu_light_off(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.state.mode == GUSGU_MODE_OFF && g_res.state.rest, "off: rest (%d)", e);
    gusgu_close(d);

    /* ---- 2. already initialised (the sim's default: after a button cycle): noop ---- */
    env_reset();
    d = open_sim();
    e = d ? gusgu_light_init_blocks(d, &g_res) : -99;
    CHECK(e == GUSGU_OK && g_res.noop && g_res.nwrites == 0, "button-cycled camera: init-blocks is a no-op (%d)", e);
    if (d) gusgu_close(d);
    audit_load();
    CHECK(g_nsets == 0, "button-cycled camera: no selector-3 SET (%d)", g_nsets);

    /* ---- 3. everything that is not the pristine power-up state with the light off: refused, nothing written ---- */
    char buf[64];
    for (uint16_t a = 0x2c80; a <= 0x2c8c; a++) { snprintf(buf, sizeof buf, "%04x:01", a); refused_case(buf, buf); }
    for (uint16_t a = 0x2c90; a <= 0x2c9c; a++) { snprintf(buf, sizeof buf, "%04x:01", a); refused_case(buf, buf); }
    refused_case("2c8a:42", "cold duty already at rest, rest of the block 00");
    refused_case("2c84:63", "cold period only");
    refused_case("2c05:01", "0x2c05 01 with both blocks 00");
    refused_case("2c05:05", "0x2c05 05");
    refused_case("20ff:0e", "0x20ff 0e");
    refused_case("20ff:0f", "0x20ff 0f");
    refused_case("20ff:00", "0x20ff 00");
    refused_case("20ff:05", "0x20ff 05");
    refused_case("2050:04", "cold switch on");
    refused_case("2050:02", "0x2050 bit 1");
    refused_case("204c:04", "warm switch on");
    refused_case("204c:08", "0x204c bit 3 alone");
    refused_case("2040:20", "0x2040 20");
    refused_case("2040:40", "0x2040 40");
    refused_case("2c81:04,2c84:63,2c8a:42,2c05:01", "cold initialised, warm block power-up (partly initialised)");
    refused_case("2c91:04,2c94:63,2c9a:42", "warm initialised, cold block power-up");
    refused_case("2c81:04,2c84:63,2c8a:21,2c05:01,2c80:01,2c83:03,2050:04", "button cold dim, warm block power-up (light on)");

    /* ---- 4. a write that does not read back: stop there, nothing after it, no off, no repair ---- */
    for (int k = 0; k < 7; k++) {
        env_reset();
        setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
        snprintf(buf, sizeof buf, "%04x", IREG[k]);
        setenv("GUSGU_SIM_DROP_WRITES", buf, 1);
        d = open_sim();
        if (!d) { CHECK(0, "drop %s: open", buf); continue; }
        e = gusgu_light_init_blocks(d, &g_res);
        CHECK(e == GUSGU_E_MISMATCH && !g_res.ok && !g_res.refused && !g_res.off_ran, "drop 0x%04x: GUSGU_E_MISMATCH, no failure off (%d, off_ran %d)", IREG[k], e, g_res.off_ran);
        CHECK(g_res.nwrites == k + 1 && g_res.writes[k].reg == IREG[k] && g_res.writes[k].sent && !g_res.writes[k].ok && g_res.writes[k].rb == 0,
              "drop 0x%04x: stopped at write %d with read-back 00 (nwrites %d)", IREG[k], k + 1, g_res.nwrites);
        CHECK(strstr(g_res.error, "read-back 00") != NULL, "drop 0x%04x: error names the read-back: %s", IREG[k], g_res.error);
        CHECK(g_res.state_kind == 1 && g_res.state.mode == GUSGU_MODE_OFF, "drop 0x%04x: the status read after the stop shows the light off", IREG[k]);
        audit_load();
        CHECK(g_nsets == k + 1 && n_init_sets() == k + 1, "drop 0x%04x: %d selector-3 SETs (want %d, all init writes)", IREG[k], g_nsets, k + 1);
        /* a second attempt on the partly initialised blocks: refused, never repaired */
        unlink(g_audit);
        e = gusgu_light_init_blocks(d, &g_res);
        if (k == 0) CHECK(e == GUSGU_E_MISMATCH || e == GUSGU_OK || e == GUSGU_E_REFUSED, "drop 0x2c81 again: %d", e);   /* nothing landed: may run again */
        else CHECK(e == GUSGU_E_REFUSED && g_res.nwrites == 0, "drop 0x%04x, second attempt: refused, nothing written (%d, %d writes)", IREG[k], e, g_res.nwrites);
        gusgu_close(d);
    }

    /* ---- 5. a USB failure part-way: GUSGU_E_DEVICE_GONE, no failure off ---- */
    for (int at = 75; at <= 140; at += 13) {
        env_reset();
        setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
        snprintf(buf, sizeof buf, "%d", at);
        setenv("GUSGU_SIM_FAIL_AT", buf, 1);
        d = open_sim();
        if (!d) { CHECK(0, "fail_at %d: open", at); continue; }
        e = gusgu_light_init_blocks(d, &g_res);
        CHECK(e == GUSGU_E_DEVICE_GONE && g_res.usb && !g_res.ok && !g_res.off_ran, "fail_at %d: DEVICE_GONE, no failure off (%d, off_ran %d)", at, e, g_res.off_ran);
        gusgu_close(d);
        audit_load();
        CHECK(n_init_sets() == g_nsets, "fail_at %d: only init writes reached the camera (%d SETs)", at, g_nsets);
    }

    /* ---- 6. stream running: the gate sends nothing ---- */
    env_reset();
    setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
    FILE *sf = fopen(g_stream, "w");
    if (sf) { fprintf(sf, "running\n"); fclose(sf); }
    setenv("GUSGU_SIM_STREAM", g_stream, 1);
    d = open_sim();
    e = d ? gusgu_light_init_blocks(d, &g_res) : -99;
    CHECK(e == GUSGU_E_STREAMING && g_res.nwrites == 0 && g_res.req.n == 0, "stream running: GUSGU_E_STREAMING, no request (%d, %ld requests)", e, g_res.req.n);
    if (d) gusgu_close(d);
    audit_load();
    CHECK(g_nreq == 0, "stream running: the emulated camera received %ld requests (want 0)", g_nreq);
    unlink(g_stream);

    /* ---- 7. the camera goes away part-way: GUSGU_E_DISCONNECTED (last: the next sim open would be re-enumerated) ---- */
    env_reset();
    setenv("GUSGU_SIM_COLD_BOOT", "1", 1);
    setenv("GUSGU_SIM_GONE", "100", 1);
    d = open_sim();
    e = d ? gusgu_light_init_blocks(d, &g_res) : -99;
    CHECK(e == GUSGU_E_DISCONNECTED && g_res.gone && !g_res.off_ran, "gone part-way: GUSGU_E_DISCONNECTED (%d)", e);
    if (d) gusgu_close(d);
    audit_load();
    CHECK(n_init_sets() == g_nsets, "gone part-way: only init writes reached the camera (%d SETs)", g_nsets);

    unlink(g_audit);
    printf("test_init: %ld checks, %ld failed\n", n_checks, n_fail);
    if (n_fail) { printf("test_init: FAIL\n"); return 1; }
    printf("test_init: PASS\n");
    return 0;
}
