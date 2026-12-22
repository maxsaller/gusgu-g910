/* test_gone.c - device gone / re-enumerated (GUSGU_E_DISCONNECTED, gusgu_is_gone, gusgu_reopen) and the USB runtime
 * resume tolerance, library level, SIMULATION ONLY (GUSGU_SIM_GONE / GUSGU_SIM_SUSPEND; no camera is ever touched).
 * The sim's request audit (GUSGU_SIM_AUDIT) is the count of transport calls: after the gone request it must not grow.
 * Exit 0 = pass. */
#define _DEFAULT_SOURCE            /* glibc: usleep() is hidden under a bare _POSIX_C_SOURCE 200809L */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gusgu.h"

static long n_checks, n_fail;
#define CHECK(cond, ...) do { n_checks++; if (!(cond)) { n_fail++; if (n_fail <= 60) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static char g_audit[512];
static char g_log[1 << 17];
static size_t g_logn;
static void logcb(void *ctx, const char *line) {
    (void)ctx;
    size_t n = strlen(line);
    if (g_logn + n + 2 < sizeof g_log) { memcpy(g_log + g_logn, line, n); g_logn += n; g_log[g_logn++] = '\n'; g_log[g_logn] = 0; }
}
static void log_reset(void) { g_logn = 0; g_log[0] = 0; }
static int log_has(const char *s) { return strstr(g_log, s) != NULL; }

static long audit_lines(void) {
    FILE *f = fopen(g_audit, "r");
    if (!f) return 0;
    long n = 0; int c;
    while ((c = fgetc(f)) != EOF) if (c == '\n') n++;
    fclose(f);
    return n;
}

static void env_reset(const char *settle) {
    unsetenv("GUSGU_SIM_GONE"); unsetenv("GUSGU_SIM_SUSPEND"); unsetenv("GUSGU_SIM_DEVICE"); unsetenv("GUSGU_SIM_STREAM");
    unsetenv("LIGHTLAB_SIM_GONE"); unsetenv("LIGHTLAB_SIM_SUSPEND"); unsetenv("GUSGU_SIM_COLD_BOOT"); unsetenv("GUSGU_SIM_FAIL_AT");
    unlink(g_audit);
    setenv("GUSGU_SIM_AUDIT", g_audit, 1);
    setenv("GUSGU_SIM_SETTLE_MS", settle, 1);
}

static gusgu_dev *open_sim(int *rc) {
    gusgu_open_opts o;
    gusgu_open_opts_init(&o);
    o.backend = GUSGU_BACKEND_SIM;
    o.log = logcb;
    gusgu_dev *d = NULL;
    char err[200] = "";
    int r = gusgu_open(&d, &o, err, sizeof err);
    if (rc) *rc = r;
    if (r) printf("open failed: %d %s\n", r, err);
    return d;
}

static gusgu_result g_res;   /* ~25 KB: static */

/* Everything a dead handle can be asked: each must answer GUSGU_E_DISCONNECTED and never reach the transport. */
static void dead_handle_calls(gusgu_dev *d, long frozen) {
    gusgu_result *r = &g_res;
    int e;
    e = gusgu_light_status(d, r);            CHECK(e == GUSGU_E_DISCONNECTED && r->gone && r->usb && !r->ok, "dead: light_status -> %d", e);
    CHECK(strncmp(r->error, "gone: ", 6) == 0 && !r->off_ran && !r->req.off_fail.set, "dead: light_status error '%s'", r->error);
    e = gusgu_light_off(d, r);               CHECK(e == GUSGU_E_DISCONNECTED, "dead: light_off -> %d", e);
    e = gusgu_light_on(d, GUSGU_COLD, 30, r);CHECK(e == GUSGU_E_DISCONNECTED, "dead: light_on -> %d", e);
    e = gusgu_light_set_duty(d, 30, r);      CHECK(e == GUSGU_E_DISCONNECTED, "dead: light_set_duty -> %d", e);
    e = gusgu_light_set_bright(d, 1, r);     CHECK(e == GUSGU_E_DISCONNECTED, "dead: light_set_bright -> %d", e);
    e = gusgu_light_after_video(d, r);       CHECK(e == GUSGU_E_DISCONNECTED, "dead: after_video -> %d", e);
    e = gusgu_light_set_level(d, GUSGU_WARM, 50, NULL, r); CHECK(e == GUSGU_E_DISCONNECTED, "dead: set_level -> %d", e);
    gusgu_ramp rp; memset(&rp, 0, sizeof rp); rp.channel = GUSGU_COLD; rp.from_pct = 10; rp.to_pct = 60; rp.ms = 100;
    e = gusgu_light_ramp(d, &rp, r);         CHECK(e == GUSGU_E_DISCONNECTED, "dead: light_ramp -> %d", e);
    int args[3] = {20, 40, 100};
    e = gusgu_exec(d, GUSGU_CMD_RAMP, args, 3, NULL, r); CHECK(e == GUSGU_E_DISCONNECTED, "dead: exec ramp -> %d", e);
    int fs = -1;
    e = gusgu_startup(d, NULL, r, &fs);      CHECK(e == GUSGU_E_DISCONNECTED, "dead: startup -> %d", e);
    e = gusgu_quit(d, NULL, r);              CHECK(e == GUSGU_E_DISCONNECTED && strstr(r->msg, "light left as is"), "dead: quit -> %d (%s)", e, r->msg);
    gusgu_shutdown_info si;
    e = gusgu_shutdown(d, 0, NULL, NULL, r, &si);
    CHECK(e == GUSGU_E_DISCONNECTED && si.off_ok == -1 && si.sel2_restored == -1 && si.light_left_as_is && si.exit_code == 15,
          "dead: shutdown(0) -> %d off_ok %d sel2 %d as_is %d exit %d", e, si.off_ok, si.sel2_restored, si.light_left_as_is, si.exit_code);
    gusgu_result last; memset(&last, 0, sizeof last); last.usb = 1; last.off_tried = 1; last.fail_off_ok = 1;
    e = gusgu_shutdown(d, 1, &last, NULL, r, &si);
    CHECK(e == GUSGU_E_DISCONNECTED && si.off_ok == -1 && si.sel2_restored == -1 && si.exit_code == 15, "dead: shutdown(fatal) -> %d off_ok %d sel2 %d", e, si.off_ok, si.sel2_restored);
    gusgu_status_info st;
    e = gusgu_status_once(d, NULL, r, &st);  CHECK(e == GUSGU_E_DISCONNECTED && st.gone && st.exit_code == 15, "dead: status_once -> %d", e);
    int restored = 7;
    e = gusgu_restore_sel2(d, NULL, &restored); CHECK(e == GUSGU_E_DISCONNECTED && restored == -1, "dead: restore_sel2 -> %d (%d)", e, restored);
    int32_t v = 0;
    e = gusgu_cam_get(d, GUSGU_CAM_BRIGHTNESS, &v);   CHECK(e == GUSGU_E_DISCONNECTED, "dead: cam_get -> %d", e);
    e = gusgu_cam_set(d, GUSGU_CAM_BRIGHTNESS, 1);    CHECK(e == GUSGU_E_DISCONNECTED, "dead: cam_set -> %d", e);
    gusgu_cam_range rg;
    e = gusgu_cam_range_get(d, GUSGU_CAM_CONTRAST, &rg); CHECK(e == GUSGU_E_DISCONNECTED, "dead: cam_range_get -> %d", e);
    gusgu_gate_info gi;
    e = gusgu_light_can_apply(d, &gi);       CHECK(e == GUSGU_E_DISCONNECTED, "dead: can_apply -> %d", e);
    CHECK(gusgu_is_gone(d) == 1, "dead handle stays dead");
    CHECK(audit_lines() == frozen, "dead: the transport was called %ld more time(s) (audit %ld, frozen at %ld)", audit_lines() - frozen, audit_lines(), frozen);
}

int main(void) {
    snprintf(g_audit, sizeof g_audit, "/tmp/gusgu-test-gone-%d.audit", (int)getpid());
    int rc;

    CHECK(GUSGU_E_DISCONNECTED == -14, "E_DISCONNECTED is -14");
    CHECK(strstr(gusgu_strerror(GUSGU_E_DISCONNECTED), "unplugged or re-enumerated") && strstr(gusgu_strerror(GUSGU_E_DISCONNECTED), "dead"), "strerror: %s", gusgu_strerror(GUSGU_E_DISCONNECTED));
    CHECK(strstr(gusgu_strerror(GUSGU_E_DEVICE_GONE), "possible hang") && strstr(gusgu_strerror(GUSGU_E_DEVICE_GONE), "failure off attempted"), "DEVICE_GONE strerror: %s", gusgu_strerror(GUSGU_E_DEVICE_GONE));

    /* ---- baseline: how many requests do an init + one status read take? (no fault) ---- */
    env_reset("150");
    gusgu_dev *d = open_sim(&rc);
    CHECK(d && rc == GUSGU_OK, "open sim");
    if (!d) return 1;
    CHECK(gusgu_is_gone(d) == 0, "fresh handle is not gone");
    int e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.ok, "baseline status: %d", e);
    long n1 = audit_lines();
    e = gusgu_light_status(d, &g_res);
    long n2 = audit_lines();
    CHECK(e == GUSGU_OK, "baseline second status: %d", e);
    long per_read = n2 - n1;
    CHECK(n1 > 50 && per_read > 50, "request counts: first status %ld, second %ld", n1, per_read);
    gusgu_close(d);

    /* ---- gone at the first request of the second command (a clean boundary), then every call on the dead handle ---- */
    for (int mid = 0; mid < 2; mid++) {
        env_reset("150");
        char gv[32]; snprintf(gv, sizeof gv, "%ld", n1 + 1 + (mid ? 11 : 0));   /* mid: inside the second status read */
        setenv("GUSGU_SIM_GONE", gv, 1);
        log_reset();
        d = open_sim(&rc);
        if (!d) return 1;
        e = gusgu_light_status(d, &g_res);
        CHECK(e == GUSGU_OK && !gusgu_is_gone(d), "gone/%d: first status ok before the fault (%d)", mid, e);
        e = gusgu_light_status(d, &g_res);
        CHECK(e == GUSGU_E_DISCONNECTED, "gone/%d: status at the gone request -> %d (gone at %s, audit %ld, n1 %ld)", mid, e, gv, audit_lines(), n1);
        CHECK(gusgu_is_gone(d) == 1 && g_res.gone && g_res.usb && !g_res.ok, "gone/%d: handle dead, result gone", mid);
        CHECK(g_res.req.fail.set && !strcmp(g_res.req.fail.kind, "gone") && (unsigned)g_res.req.fail.os_status == 0xe00002c0u,
              "gone/%d: failure recorded as kind '%s' status 0x%x", mid, g_res.req.fail.kind, (unsigned)g_res.req.fail.os_status);
        CHECK(!g_res.req.off_fail.set && !g_res.off_ran && !g_res.off_tried, "gone/%d: no failure off", mid);
        CHECK(strncmp(g_res.error, "gone: ", 6) == 0, "gone/%d: error text '%s'", mid, g_res.error);
        long frozen = audit_lines();
        CHECK(frozen == n1 + 1 + (mid ? 11 : 0), "gone/%d: the gone request is the last one the camera saw (%ld)", mid, frozen);
        CHECK(!log_has("usb-error") && !log_has("FATAL-GUARD") && log_has("GONE: request #"), "gone/%d: log says GONE, never usb-error", mid);
        dead_handle_calls(d, frozen);
        gusgu_close(d);
        /* closing a gone sim handle makes the NEXT sim open the re-enumerated camera (GUSGU_SIM_GONE is not armed on it):
         * consume that here so the next scenario starts from a normal open */
        env_reset("0");
        gusgu_dev *x = open_sim(NULL);
        gusgu_close(x);
    }

    /* ---- a command that already wrote: gone mid-light-command -> no failure off, nothing after ---- */
    env_reset("150");
    d = open_sim(&rc);
    e = gusgu_light_on(d, GUSGU_COLD, 30, &g_res);   /* COLD_BOOT is not expected here (the sim starts after a button cycle) */
    long total = audit_lines();
    CHECK(e == GUSGU_OK, "light_on baseline: %d", e);
    int nw = g_res.nwrites;
    gusgu_close(d);
    long first_write_req = 0;
    {   /* the request number of the first selector-3 SET in the audit */
        FILE *f = fopen(g_audit, "r"); char line[600]; long k = 0;
        while (f && fgets(line, sizeof line, f)) { k++; if (strstr(line, "\"req\":\"SET_CUR\"") && strstr(line, "\"sel\":3,") && !first_write_req) first_write_req = k; }
        if (f) fclose(f);
    }
    CHECK(first_write_req > 0 && nw >= 3 && total > first_write_req, "first write is request %ld of %ld, %d writes", first_write_req, total, nw);
    env_reset("150");
    char gv[32]; snprintf(gv, sizeof gv, "%ld", first_write_req + 1);   /* the read-back right after the first write */
    setenv("GUSGU_SIM_GONE", gv, 1);
    d = open_sim(&rc);
    e = gusgu_light_on(d, GUSGU_COLD, 30, &g_res);
    CHECK(e == GUSGU_E_DISCONNECTED && g_res.gone && !g_res.off_ran && !g_res.off_tried && !g_res.req.off_fail.set, "light_on with gone after the first write -> %d, off_ran %d", e, g_res.off_ran);
    CHECK(g_res.nwrites >= 1 && g_res.writes[0].sent && g_res.req.fail.set && !strcmp(g_res.req.fail.kind, "gone"), "the write that was sent is reported, failure kind gone");
    CHECK(audit_lines() == first_write_req + 1, "nothing after the gone request (audit %ld, gone request %ld)", audit_lines(), first_write_req + 1);
    {
        long sets3 = 0; FILE *f = fopen(g_audit, "r"); char line[600];
        while (f && fgets(line, sizeof line, f)) if (strstr(line, "\"req\":\"SET_CUR\"") && strstr(line, "\"sel\":3,")) sets3++;
        if (f) fclose(f);
        CHECK(sets3 == 1, "exactly the one write before the fault, no off writes (%ld selector-3 SETs)", sets3);
    }
    dead_handle_calls(d, audit_lines());

    /* ---- reopen: fresh state, settle wait, cold-boot register state, lock kept (sim: no lock) ---- */
    log_reset();
    rc = gusgu_reopen(&d, NULL, 0);
    CHECK(rc == GUSGU_OK && d, "reopen -> %d", rc);
    CHECK(!gusgu_is_gone(d) && !gusgu_initialized(d), "reopened handle: alive, not initialised");
    gusgu_stream_info sinfo; gusgu_stream_last(d, &sinfo);
    CHECK(!sinfo.checked, "reopened handle: no stream history");
    gusgu_light_state ls;
    CHECK(gusgu_last_state(d, &ls, NULL) == 0 && gusgu_sel2_orig(d) == -1, "reopened handle: no register cache, no selector-2 knowledge");
    CHECK(log_has("re-enumerated camera") && log_has("reopened"), "log mentions the re-enumerated camera and the reopen");
    long before = audit_lines();
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.ok, "status after reopen -> %d", e);
    CHECK(g_res.settle_wait_ms >= 140, "the first request after a reopen waits a full settle period (%.0f ms of 150)", g_res.settle_wait_ms);
    CHECK(g_res.state.valid && g_res.state.cold_boot && g_res.state.block == GUSGU_BLOCK_COLD_BOOT, "state after reopen is the cold-boot state (block %s)", gusgu_block_name(g_res.state.block));
    CHECK(audit_lines() - before == n1, "requests flow again after the reopen (%ld new; a fresh init + read = %ld)", audit_lines() - before, n1);
    e = gusgu_light_on(d, GUSGU_COLD, 30, &g_res);
    CHECK(e == GUSGU_E_COLD_BOOT, "a light command right after the reopen: GUSGU_E_COLD_BOOT (%d)", e);
    {   /* the sim fires GUSGU_SIM_GONE once: the re-enumerated camera stays up */
        e = gusgu_light_status(d, &g_res);
        CHECK(e == GUSGU_OK && !gusgu_is_gone(d), "the re-enumerated camera does not go away again (%d)", e);
    }
    /* a second reopen of a live handle also works, and the button-cycle emulation works on the fresh handle */
    rc = gusgu_reopen(&d, NULL, 0);
    CHECK(rc == GUSGU_OK && !gusgu_is_gone(d), "reopen of a live handle -> %d", rc);
    gusgu_close(d);

    /* ---- a failed reopen leaves a dead, closable handle; a later reopen works ---- */
    env_reset("150");
    setenv("GUSGU_SIM_GONE", "1", 1);
    d = open_sim(&rc);
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_E_DISCONNECTED && gusgu_is_gone(d), "gone at request 1 -> %d", e);
    setenv("GUSGU_SIM_SETTLE_MS", "bogus", 1);   /* the sim refuses to open (bad environment) */
    char err[200] = "";
    rc = gusgu_reopen(&d, err, sizeof err);
    CHECK(rc == GUSGU_E_INVALID && err[0], "reopen with a bad environment fails (%d: %s)", rc, err);
    CHECK(d && gusgu_is_gone(d), "after a failed reopen the handle is still valid and dead");
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_E_DISCONNECTED, "failed-reopen handle answers GUSGU_E_DISCONNECTED (%d)", e);
    gusgu_stream_info si2;
    gusgu_stream_check(d, &si2);   /* must not crash without a transport */
    CHECK(gusgu_wait_settled(d, NULL, NULL) == GUSGU_E_DISCONNECTED, "wait_settled on a dead handle without transport");
    setenv("GUSGU_SIM_SETTLE_MS", "150", 1);
    rc = gusgu_reopen(&d, err, sizeof err);
    CHECK(rc == GUSGU_OK && !gusgu_is_gone(d), "retry reopen -> %d", rc);
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK, "status after the retried reopen (%d)", e);
    gusgu_close(d);
    CHECK(gusgu_reopen(NULL, NULL, 0) == GUSGU_E_INVALID, "reopen(NULL)");
    CHECK(gusgu_is_gone(NULL) == 0, "is_gone(NULL)");

    /* ---- the legacy variable name ---- */
    env_reset("0");
    setenv("LIGHTLAB_SIM_GONE", "2", 1);
    d = open_sim(&rc);
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_E_DISCONNECTED && audit_lines() == 2, "LIGHTLAB_SIM_GONE=2 works too (%d, audit %ld)", e, audit_lines());
    gusgu_close(d);
    env_reset("0");
    { gusgu_dev *x = open_sim(NULL); gusgu_close(x); }   /* consume the re-enumeration the gone handle left behind */
    setenv("GUSGU_SIM_GONE", "0", 1);
    d = open_sim(&rc);
    CHECK(d == NULL && rc == GUSGU_E_INVALID, "GUSGU_SIM_GONE=0 is invalid (%d)", rc);
    env_reset("0");
    setenv("GUSGU_SIM_SUSPEND", "50", 1);
    d = open_sim(&rc);
    CHECK(d == NULL && rc == GUSGU_E_INVALID, "GUSGU_SIM_SUSPEND=50 (no resume time) is invalid (%d)", rc);

    /* ---- resume tolerance ---- */
    /* a GET after the idle time, 300 ms with the resume: not slow (limit 200 ms) */
    env_reset("0");
    setenv("GUSGU_SIM_SUSPEND", "50:300", 1);
    log_reset();
    d = open_sim(&rc);
    usleep(80 * 1000);
    int32_t val = 0;
    e = gusgu_cam_get(d, GUSGU_CAM_BRIGHTNESS, &val);
    CHECK(e == GUSGU_OK, "resumed GET (300 ms) -> %d", e);
    CHECK(log_has("resume: request #1") && log_has("not counted against the slow limit") && !log_has("SLOW:"), "resumed GET logged as resume, not slow");
    /* the same handle: a SET_CUR (selector 2 of a register read) right after another idle period is resumed and slow */
    e = gusgu_light_status(d, &g_res);   /* init: no idle gap, no resume */
    CHECK(e == GUSGU_OK, "status without an idle gap -> %d", e);
    usleep(80 * 1000);
    log_reset();
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_E_SLOW, "a resumed SET_CUR of 300 ms keeps the strict slow limit -> %d", e);
    CHECK(g_res.req.slow.set && g_res.req.resumed == 1 && g_res.req.resumed_exempt == 0 && g_res.req.resumed_max_ms >= 290,
          "stats: slow %d, resumed %ld, exempt %ld, max %.0f", g_res.req.slow.set, g_res.req.resumed, g_res.req.resumed_exempt, g_res.req.resumed_max_ms);
    CHECK(log_has("SET_CUR keeps the strict slow limit") && log_has("SLOW: request #1"), "log: SET_CUR resumed and slow");
    gusgu_close(d);
    /* GET stats through a light command: first request GET_LEN resumed, exempt, counted */
    env_reset("0");
    setenv("GUSGU_SIM_SUSPEND", "50:300", 1);
    d = open_sim(&rc);
    usleep(80 * 1000);
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.req.resumed == 1 && g_res.req.resumed_exempt == 1 && !g_res.req.slow.set, "status with a resumed first GET: ok, counted (resumed %ld, exempt %ld)", g_res.req.resumed, g_res.req.resumed_exempt);
    gusgu_close(d);
    /* a GET resume beyond 1000 ms counts against the slow limit */
    env_reset("0");
    setenv("GUSGU_SIM_SUSPEND", "50:1200", 1);
    log_reset();
    d = open_sim(&rc);
    usleep(80 * 1000);
    e = gusgu_cam_get(d, GUSGU_CAM_BRIGHTNESS, &val);
    CHECK(e == GUSGU_OK, "resumed GET of 1200 ms still completes (%d)", e);
    CHECK(log_has("beyond the allowed resume time") && log_has("SLOW: request #1"), "resume beyond 1000 ms is slow");
    gusgu_close(d);
    /* no suspend variable: nothing is resumed */
    env_reset("0");
    d = open_sim(&rc);
    usleep(80 * 1000);
    e = gusgu_light_status(d, &g_res);
    CHECK(e == GUSGU_OK && g_res.req.resumed == 0, "without GUSGU_SIM_SUSPEND nothing is resumed");
    gusgu_close(d);

    unlink(g_audit);
    printf("test_gone: %ld checks, %ld failed\n", n_checks, n_fail);
    return n_fail ? 1 : 0;
}
