/* internal.h - PRIVATE (not installed). Cross-module internals of libgusgu.
 */
#ifndef GUSGU_INTERNAL_H
#define GUSGU_INTERNAL_H

#include "gusgu.h"
#include "transport.h"

#if defined(__GNUC__)
#define GUSGU__HIDDEN __attribute__((visibility("hidden")))
#define GUSGU__PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define GUSGU__HIDDEN
#define GUSGU__PRINTF(a, b)
#endif

/* Register-access selectors of extension unit 4 (fwupd sunplus-camera protocol). */
#define GUSGU__XU4 4
#define GUSGU__SEL_REG_ADDR 2   /* SET/GET: 16-bit register address, little endian (len 2) */
#define GUSGU__SEL_REG_DATA 3   /* SET/GET: 8-bit register value at that address (len 1) */
#define GUSGU__SEL2_HOME 0x2000 /* selector 2 as the camera leaves it; restored at the end of a session */

/* ---------------------------------------------------------------- policy.c ----------
 * The request policy: the second, independent layer below every API. core.c calls it for EVERY request just before
 * the transport; a refusal returns GUSGU__RC_POLICY and nothing is sent.
 *  - XU4 (unit 4): SET_CUR only sel 2 (len 2, address in the status-register set or 0x2000) and sel 3 (len 1, and
 *    (sel2_last, value) must match the `new` range of a write-table row; sel2_known must be 1; rows flagged
 *    GUSGU_WF_INIT count only while init_active is 1, and then only they count); GET_CUR only sel 2
 *    (len 2) and sel 3 (len 1); GET_LEN / GET_INFO any selector (the init's GET_LEN check reads sel 2/3/14/22).
 *    Nothing else: no GET_CUR/MIN/MAX/RES/DEF on any other selector, so never sel 9-13/15/22 (firmware update).
 *  - XU3 (unit 3): nothing at all.
 *  - CT (unit 1) / PU (unit 2): only the controls in the camera table; GET_CUR/MIN/MAX/RES/DEF/INFO/LEN with the
 *    table's length (GET_INFO 1, GET_LEN 2); SET_CUR only for settable controls with the table's length.
 *  - Any other unit: nothing.
 * Returns 0 if allowed, else -1 and a reason in why (may be NULL). */
int gusgu__policy_check(uint8_t unit, uint8_t sel, uint8_t req, uint16_t len, const uint8_t *data,
                        uint16_t sel2_last, int sel2_known, int init_active, char *why, size_t n) GUSGU__HIDDEN;
/* The write-table row allowing reg: pre -> nv, or NULL. */
const gusgu_write_rule *gusgu__rule_find(uint16_t reg, uint8_t pre, uint8_t nv) GUSGU__HIDDEN;
int gusgu__status_index(uint16_t reg) GUSGU__HIDDEN;   /* index in gusgu_status_regs(), or -1 */
const gusgu_cam_desc *gusgu__cam_table(size_t *n) GUSGU__HIDDEN;

/* Register addresses used by the light layer (all in the status set). */
#define GUSGU__R_COLD_SW   0x2050   /* bit 2 */
#define GUSGU__R_WARM_SW   0x204c   /* bit 2; bit 3 = hardware status */
#define GUSGU__R_COLD_EN   0x2c80   /* bit 0 PWM enable */
#define GUSGU__R_COLD_MODE 0x2c83   /* 03 PWM, 00 full */
#define GUSGU__R_COLD_DUTY 0x2c8a
#define GUSGU__R_WARM_EN   0x2c90
#define GUSGU__R_WARM_MODE 0x2c93
#define GUSGU__R_WARM_DUTY 0x2c9a
#define GUSGU__R_CLK       0x2c05   /* PWM clock select, 01 */
#define GUSGU__R_20FF      0x20ff   /* 0e / 0f: firmware's alternate clock path (refused) */
#define GUSGU__R_2040      0x2040   /* must read 00 for warm-on */
#define GUSGU__R_SAMPLE    0x2c8d   /* cold PWM status (bit 3 = PWM output); read-only diagnostic */

/* ------------------------------------------------------------------ util.c ---------- */
double gusgu__mono_ms(void) GUSGU__HIDDEN;              /* CLOCK_MONOTONIC in ms */
double gusgu__wall_ms(void) GUSGU__HIDDEN;              /* gettimeofday in ms */
void gusgu__sleep_ms(double ms) GUSGU__HIDDEN;
const char *gusgu__ts(char out[16]) GUSGU__HIDDEN;      /* local wall clock "HH:MM:SS.mmm"; returns out */
/* Environment with the legacy prefix: GUSGU_<name>, else LIGHTLAB_<name>; NULL if neither is set (or empty).
 * name without prefix, e.g. "SIM_STREAM". */
const char *gusgu__env(const char *name) GUSGU__HIDDEN;

/* ---- the device lock (core.c) ---- */
#define GUSGU__LOCK_NAME "gusgu-g910-xu4.lock"
#define GUSGU__LINUX_LOCK_DIR "/run/lock"   /* Linux default directory; fallback /tmp (gusgu__linux_lock_path) */
int gusgu__linux_lock_path(char *out, size_t n, const char *runlock) GUSGU__HIDDEN;   /* 0: <runlock>/..., 1: /tmp/... */
int gusgu__lock_open(const char *path) GUSGU__HIDDEN;                                 /* fd (shareable by any user) or -1 */
void gusgu__logf(gusgu_log_fn log, void *ctx, const char *fmt, ...) GUSGU__HIDDEN GUSGU__PRINTF(3, 4);
/* "SET_CUR XU4 sel 2 = 0x2050", "GET_CUR XU4 sel 3 (reg 0x2050)", "GET_INFO unit 2 sel 2 len 1" - the helper's texts. */
void gusgu__describe_req(const gusgu_tp_req *r, uint16_t sel2_last, char *out, size_t n) GUSGU__HIDDEN;

/* ------------------------------------------------------------------ core.c (W1) ----
 * THE choke point: every control request of the library goes through here and nowhere else. In order: policy check
 * (gusgu__policy_check), the stream gate (stream state idle, settled, no slow hold/back-off; CT/PU requests skip it
 * only with GUSGU_OPEN_CAMERA_UNGATED), the transport, accounting (request count, slowest, failure / slow detail for
 * the current call), the slow limit. Returns 0, GUSGU__RC_POLICY, GUSGU__RC_GATE or the backend status. */
int gusgu__request(gusgu_dev *d, uint8_t unit, uint8_t sel, uint8_t req, uint8_t *buf, uint16_t len) GUSGU__HIDDEN;
/* Map a gusgu__request() status to a gusgu_err: 0 -> GUSGU_OK; GATE -> GUSGU_E_STREAMING / _SETTLING / _SLOW by the
 * gate's latest reason; POLICY -> GUSGU_E_INTERNAL; anything else -> GUSGU_E_DEVICE_GONE. */
int gusgu__map_rc(const gusgu_dev *d, int rc) GUSGU__HIDDEN;
/* Per-call bookkeeping used by camera.c: reset the request stats for a call named label; wait for settle like a
 * command does before its first request. */
void gusgu__call_begin(gusgu_dev *d, const char *label) GUSGU__HIDDEN;
double gusgu__settle_wait(gusgu_dev *d, const gusgu_hooks *h, int interruptible) GUSGU__HIDDEN;

#endif /* GUSGU_INTERNAL_H */
