/* test_policy.c - exhaustive test of the request policy (src/policy.c, gusgu__policy_check) and the write table.
 *
 * Enumerates units 0..255 x selectors 0..255 x UVC request codes (valid and invalid) x relevant lengths x data values
 * and checks every answer against (a) the explicit safety statements of the brief, each as its own assertion, and
 * (b) an independent oracle written here from the documented rules. Also compares the write table, field by field,
 * with a literal copy of the 22 approved rows (15 light rows + 7 init-blocks rows), and the
 * status register set. Every policy probe runs in both contexts (outside init-blocks and inside it).
 *
 * Exit 0 = pass. Build: make test-unit (links build/libgusgu.a), or
 *   clang -std=gnu11 -Iinclude -Isrc tests/unit/test_policy.c src/policy.c src/util.c -o <out>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

static long n_checks, n_fail, n_calls;

#define CHECK(cond, ...) do { n_checks++; if (!(cond)) { n_fail++; if (n_fail <= 40) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* ----------------------------------------------------------------------- the approved rows (literal copy) */
typedef struct { uint16_t reg; uint8_t pre_lo, pre_hi, new_lo, new_hi, rb_ignore; unsigned flags; const char *name; } row_t;
#define NAPPROVED 22
static const row_t APPROVED[NAPPROVED] = {
    {0x2050, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_COLD_ON, "cold switch on"},
    {0x2050, 0x04, 0x04, 0x00, 0x00, 0x00, 0, "cold switch off"},
    {0x204c, 0x00, 0x00, 0x04, 0x04, 0x08, GUSGU_WF_WARM_ON, "warm switch on"},
    {0x204c, 0x04, 0x04, 0x00, 0x00, 0x08, 0, "warm switch off"},
    {0x204c, 0x0c, 0x0c, 0x08, 0x08, 0x08, 0, "warm switch off (clear bit 2 only)"},
    {0x2c83, 0x00, 0x00, 0x03, 0x03, 0x00, GUSGU_WF_COLD_ON, "cold mode PWM"},
    {0x2c83, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "cold mode full"},
    {0x2c80, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_COLD_ON, "cold PWM enable"},
    {0x2c80, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "cold PWM disable"},
    {0x2c8a, 0x01, 0x62, 0x01, 0x62, 0x00, GUSGU_WF_PINNED_OK, "cold duty"},
    {0x2c93, 0x00, 0x00, 0x03, 0x03, 0x00, GUSGU_WF_WARM_ON, "warm mode PWM"},
    {0x2c93, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "warm mode full"},
    {0x2c90, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_WARM_ON, "warm PWM enable"},
    {0x2c90, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "warm PWM disable"},
    {0x2c9a, 0x01, 0x62, 0x01, 0x62, 0x00, GUSGU_WF_PINNED_OK, "warm duty"},
    /* power-up init (added 2026-12-20): exactly these before -> after values, init-blocks only */
    {0x2c81, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: cold PWM block 0x2c81"},
    {0x2c84, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: cold PWM period"},
    {0x2c8a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: cold duty to rest"},
    {0x2c05, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_INIT, "init: PWM clock select"},
    {0x2c91, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: warm PWM block 0x2c91"},
    {0x2c94, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: warm PWM period"},
    {0x2c9a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: warm duty to rest"},
};
/* The status register set (32), literal. */
static const uint16_t STATUS[32] = {
    0x2050, 0x204c, 0x2c80, 0x2c81, 0x2c82, 0x2c83, 0x2c84, 0x2c85, 0x2c86, 0x2c87, 0x2c88, 0x2c89, 0x2c8a, 0x2c8b, 0x2c8c, 0x2c05,
    0x2c8d, 0x2c90, 0x2c93, 0x2c9a, 0x20ff, 0x2040, 0x2c91, 0x2c92, 0x2c94, 0x2c95, 0x2c96, 0x2c97, 0x2c98, 0x2c99, 0x2c9b, 0x2c9c};

static int in_status(uint16_t a) { for (int i = 0; i < 32; i++) if (STATUS[i] == a) return 1; return 0; }
static int sel2_addr_ok(uint16_t a) { return a == 0x2000 || in_status(a); }
/* init = 0: the light rows only; init = 1 (init-blocks running): the init rows only */
static int row_matches_new(uint16_t reg, uint8_t v, int init) {
    for (int i = 0; i < NAPPROVED; i++)
        if (!(APPROVED[i].flags & GUSGU_WF_INIT) == !init && APPROVED[i].reg == reg && v >= APPROVED[i].new_lo && v <= APPROVED[i].new_hi) return 1;
    return 0;
}
static int row_matches_full(uint16_t reg, uint8_t pre, uint8_t nv) {
    for (int i = 0; i < NAPPROVED; i++)
        if (APPROVED[i].reg == reg && pre >= APPROVED[i].pre_lo && pre <= APPROVED[i].pre_hi && nv >= APPROVED[i].new_lo && nv <= APPROVED[i].new_hi) return 1;
    return 0;
}

/* camera controls, literal copy of docs/g910-reference.md's 14 (unit, selector, len, settable) */
typedef struct { uint8_t unit, sel, len; int settable; const char *name; } cam_t;
static const cam_t CAM[14] = {
    {2, 2, 2, 1, "brightness"}, {2, 3, 2, 1, "contrast"}, {2, 6, 2, 1, "hue"}, {2, 7, 2, 1, "saturation"}, {2, 8, 2, 1, "sharpness"},
    {2, 9, 2, 1, "gamma"}, {2, 10, 2, 1, "white-balance-temperature"}, {2, 11, 1, 1, "white-balance-auto"},
    {2, 1, 2, 1, "backlight-compensation"}, {2, 5, 1, 1, "power-line-frequency"}, {1, 2, 1, 1, "exposure-mode"},
    {1, 4, 4, 1, "exposure-time"}, {1, 6, 2, 1, "focus"}, {1, 8, 1, 1, "focus-auto"}};
static const cam_t *cam_find(uint8_t unit, uint8_t sel) {
    for (int i = 0; i < 14; i++) if (CAM[i].unit == unit && CAM[i].sel == sel) return &CAM[i];
    return NULL;
}

/* ----------------------------------------------------------------------- the oracle */
static int oracle(uint8_t unit, uint8_t sel, uint8_t req, uint16_t len, const uint8_t *data, uint16_t s2, int known, int init) {
    int is_set = req == 0x01, is_get = req >= 0x81 && req <= 0x87;
    if (!is_set && !is_get) return 0;
    if (req == 0x85 && len != 2) return 0;
    if (req == 0x86 && len != 1) return 0;
    if (unit == 3) return 0;
    if (unit == 4) {
        if (req == 0x85 || req == 0x86) return 1;
        if (sel == 2) {
            if (len != 2) return 0;
            if (req == 0x81) return 1;
            if (req == 0x01) return data && sel2_addr_ok((uint16_t)(data[0] | (data[1] << 8)));
            return 0;
        }
        if (sel == 3) {
            if (len != 1) return 0;
            if (req == 0x81) return 1;
            if (req == 0x01) return data && known && row_matches_new(s2, data[0], init);
            return 0;
        }
        return 0;
    }
    if (unit == 1 || unit == 2) {
        const cam_t *c = cam_find(unit, sel);
        if (!c) return 0;
        if (req == 0x85 || req == 0x86) return 1;
        if (len != c->len) return 0;
        if (is_set && !c->settable) return 0;
        return 1;
    }
    return 0;
}

static int forbidden_sel(uint8_t sel) { return (sel >= 9 && sel <= 13) || sel == 15 || sel == 22; }

/* One call: compare with the oracle and with the explicit safety statements. */
static void probe1(uint8_t unit, uint8_t sel, uint8_t req, uint16_t len, const uint8_t *data, uint16_t s2, int known, int init) {
    char why[160];
    why[0] = 'x';
    int got = gusgu__policy_check(unit, sel, req, len, data, s2, known, init, why, sizeof why) == 0;
    int want = oracle(unit, sel, req, len, data, s2, known, init);
    n_calls++;
    if (got != want) CHECK(0, "unit %u sel %u req 0x%02x len %u data %s s2 0x%04x known %d init %d: policy %s, oracle %s", unit, sel, req, len,
                           data ? "set" : "NULL", s2, known, init, got ? "allows" : "refuses", want ? "allows" : "refuses");
    if (!got && why[0] == 0) CHECK(0, "refusal without a reason: unit %u sel %u req 0x%02x len %u", unit, sel, req, len);
    if (got) {
        /* S1: nothing to unit 3 or to anything but units 1, 2, 4 */
        if (unit == 3 || !(unit == 1 || unit == 2 || unit == 4)) CHECK(0, "unit %u allowed: sel %u req 0x%02x", unit, sel, req);
        /* S2: only UVC SET_CUR / GET_* codes */
        if (!(req == 0x01 || (req >= 0x81 && req <= 0x87))) CHECK(0, "invalid request code 0x%02x allowed (unit %u sel %u)", req, unit, sel);
        if (unit == 4) {
            int lens = req == 0x85 || req == 0x86;
            /* S3: unit 4: SET/GET_CUR only on sel 2 (len 2) and sel 3 (len 1); everything else only GET_LEN/GET_INFO */
            if (!lens) {
                if (!(req == 0x01 || req == 0x81)) CHECK(0, "XU4 sel %u: request 0x%02x allowed (only SET_CUR/GET_CUR on sel 2/3)", sel, req);
                if (!((sel == 2 && len == 2) || (sel == 3 && len == 1))) CHECK(0, "XU4 sel %u len %u: value request 0x%02x allowed", sel, len, req);
            }
            /* S4: never anything but GET_LEN/GET_INFO on sel 9-13/15/22 */
            if (forbidden_sel(sel) && !lens) CHECK(0, "XU4 firmware selector %u: request 0x%02x allowed", sel, req);
            /* S5: sel-2 SET only to a status register or 0x2000 */
            if (sel == 2 && req == 0x01 && !(data && sel2_addr_ok((uint16_t)(data[0] | (data[1] << 8)))))
                CHECK(0, "XU4 sel 2 SET to an address outside the status set / 0x2000 allowed");
            /* S6: sel-3 SET only when (selected register, value) matches a write-table row's `new` range, of the light
             * rows outside init-blocks and of the init rows inside it */
            if (sel == 3 && req == 0x01 && !(data && known && row_matches_new(s2, data[0], init)))
                CHECK(0, "XU4 sel 3 SET 0x%02x to 0x%04x (known %d, init %d) allowed without a matching row", data ? data[0] : 0, s2, known, init);
            /* S8: inside init-blocks only the seven approved (register, value) pairs */
            if (sel == 3 && req == 0x01 && init && data) {
                static const uint16_t IR[7] = {0x2c81, 0x2c84, 0x2c8a, 0x2c05, 0x2c91, 0x2c94, 0x2c9a};
                static const uint8_t IV[7] = {0x04, 0x63, 0x42, 0x01, 0x04, 0x63, 0x42};
                int ok = 0;
                for (int k = 0; k < 7; k++) ok |= s2 == IR[k] && data[0] == IV[k];
                if (!ok) CHECK(0, "init-blocks: sel 3 SET 0x%02x to 0x%04x allowed (not one of the seven approved init writes)", data[0], s2);
            }
        }
        /* S7: CT/PU only the camera table */
        if ((unit == 1 || unit == 2) && !cam_find(unit, sel)) CHECK(0, "unit %u sel %u allowed but not in the camera table", unit, sel);
    }
}
/* every probe in both contexts: outside init-blocks and inside it */
static void probe(uint8_t unit, uint8_t sel, uint8_t req, uint16_t len, const uint8_t *data, uint16_t s2, int known) {
    probe1(unit, sel, req, len, data, s2, known, 0);
    probe1(unit, sel, req, len, data, s2, known, 1);
}

int main(void) {
    /* ------------------------------------------------------------------ the write table, field by field */
    size_t n = 0;
    const gusgu_write_rule *t = gusgu_write_table(&n);
    CHECK(n == NAPPROVED, "write table has %zu rows, want exactly %d", n, NAPPROVED);
    for (size_t i = 0; i < n && i < NAPPROVED; i++) {
        const row_t *a = &APPROVED[i];
        CHECK(t[i].reg == a->reg && t[i].pre_lo == a->pre_lo && t[i].pre_hi == a->pre_hi && t[i].new_lo == a->new_lo && t[i].new_hi == a->new_hi &&
                  t[i].rb_ignore == a->rb_ignore && t[i].flags == a->flags && t[i].name && !strcmp(t[i].name, a->name),
              "row %zu differs from the approved row (%s): reg %04x pre %02x-%02x new %02x-%02x rb %02x flags %u name %s", i, a->name, t[i].reg,
              t[i].pre_lo, t[i].pre_hi, t[i].new_lo, t[i].new_hi, t[i].rb_ignore, t[i].flags, t[i].name ? t[i].name : "(null)");
    }
    /* the writable registers are exactly the 8 of the light approval record plus the 5 init-only registers; no row writes
     * anything else, no light row writes 0x63 or above; the init rows are exact single values from 00 */
    static const uint16_t WRITABLE[8] = {0x2050, 0x204c, 0x2c83, 0x2c80, 0x2c8a, 0x2c93, 0x2c90, 0x2c9a};
    static const uint16_t INIT_ONLY[5] = {0x2c81, 0x2c84, 0x2c05, 0x2c91, 0x2c94};
    int ninit = 0;
    for (size_t i = 0; i < n; i++) {
        int ok = 0, init_only = 0;
        for (int k = 0; k < 8; k++) ok |= t[i].reg == WRITABLE[k];
        for (int k = 0; k < 5; k++) init_only |= t[i].reg == INIT_ONLY[k];
        int is_init = (t[i].flags & GUSGU_WF_INIT) != 0;
        ninit += is_init;
        CHECK(ok || (init_only && is_init), "row %zu writes register 0x%04x, which is not approved (or not as an init row)", i, t[i].reg);
        if (is_init) {
            CHECK(t[i].pre_lo == 0 && t[i].pre_hi == 0 && t[i].new_lo == t[i].new_hi && t[i].flags == GUSGU_WF_INIT && t[i].rb_ignore == 0,
                  "init row %zu (0x%04x) is not an exact 00 -> value row without other flags", i, t[i].reg);
            continue;
        }
        CHECK(t[i].new_hi <= 0x62, "row %zu can write 0x%02x (duty 0x63 and above are excluded)", i, t[i].new_hi);
        if (t[i].reg == 0x2050 || t[i].reg == 0x204c) CHECK((t[i].new_lo & ~0x0c) == 0 && (t[i].new_hi & ~0x0c) == 0, "switch row %zu writes bits other than 2/3", i);
        if (t[i].reg == 0x204c) CHECK(t[i].rb_ignore == 0x08, "warm switch row %zu does not mask bit 3", i);
    }
    CHECK(ninit == 7, "%d init rows, want exactly 7", ninit);
    /* no init row overlaps a light row (rule_find returns the first match: an overlap could hide a row) */
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++)
            if (i != j && t[i].reg == t[j].reg && ((t[i].flags ^ t[j].flags) & GUSGU_WF_INIT))
                CHECK(t[i].pre_hi < t[j].pre_lo || t[j].pre_hi < t[i].pre_lo, "rows %zu and %zu (0x%04x) overlap in pre across init/light", i, j, t[i].reg);
    /* the status set */
    const uint16_t *st = gusgu_status_regs(&n);
    CHECK(n == 32, "status register set has %zu entries, want 32", n);
    for (size_t i = 0; i < n && i < 32; i++) CHECK(st[i] == STATUS[i], "status register %zu is 0x%04x, want 0x%04x", i, st[i], STATUS[i]);
    /* the camera table */
    for (int i = 0; i < 14; i++) {
        const gusgu_cam_desc *c = gusgu_cam_describe((gusgu_cam_ctrl)i);
        CHECK(c && c->unit == CAM[i].unit && c->selector == CAM[i].sel && c->len == CAM[i].len && !strcmp(c->name, CAM[i].name),
              "camera control %d differs from the literal table", i);
    }
    CHECK(gusgu_cam_describe((gusgu_cam_ctrl)14) == NULL, "camera control 14 exists");

    /* ------------------------------------------------------------------ gusgu__rule_find against the literal rows */
    {
        static const uint16_t regs[] = {0x2050, 0x204c, 0x2c80, 0x2c83, 0x2c8a, 0x2c90, 0x2c93, 0x2c9a, 0x2c05, 0x20ff, 0x2040, 0x2c81, 0x2c8c, 0x2030, 0x2501, 0x2000, 0x0000, 0xffff};
        for (size_t r = 0; r < sizeof regs / sizeof regs[0]; r++)
            for (int pre = 0; pre < 256; pre++)
                for (int nv = 0; nv < 256; nv++) {
                    const gusgu_write_rule *f = gusgu__rule_find(regs[r], (uint8_t)pre, (uint8_t)nv);
                    CHECK((f != NULL) == row_matches_full(regs[r], (uint8_t)pre, (uint8_t)nv), "rule_find(0x%04x, %02x, %02x) = %s", regs[r], pre, nv, f ? "row" : "NULL");
                }
    }

    /* ------------------------------------------------------------------ the request policy: general enumeration */
    static const uint8_t REQS[] = {0x01, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x00, 0x02, 0x03, 0x80, 0x88, 0x8f, 0xa1, 0xff};
    static const uint16_t LENS[] = {0, 1, 2, 3, 4, 5, 8, 255, 256, 65535};
    static const uint8_t D_BUF[][4] = {{0x50, 0x20, 0, 0}, {0x00, 0x20, 0, 0}, {0x34, 0x12, 0, 0}, {0x04, 0x00, 0, 0}};
    static const uint16_t S2V[] = {0x2050, 0x204c, 0x2c8a, 0x2c05, 0x1234};
    static const uint8_t VAL[] = {0x00, 0x01, 0x03, 0x04, 0x08, 0x62, 0x63, 0xff};
    for (int unit = 0; unit < 256; unit++)
        for (int sel = 0; sel < 256; sel++)
            for (size_t ri = 0; ri < sizeof REQS; ri++) {
                uint8_t req = REQS[ri];
                for (size_t li = 0; li < sizeof LENS / sizeof LENS[0]; li++) {
                    uint16_t len = LENS[li];
                    if (unit == 4 && (sel == 2 || sel == 3) && req == 0x01) {
                        probe((uint8_t)unit, (uint8_t)sel, req, len, NULL, 0x2050, 1);
                        if (sel == 2) {
                            for (int d = 0; d < 4; d++) probe((uint8_t)unit, (uint8_t)sel, req, len, D_BUF[d], 0, 0);
                        } else {
                            for (size_t s = 0; s < sizeof S2V / sizeof S2V[0]; s++)
                                for (size_t v = 0; v < sizeof VAL; v++)
                                    for (int known = 0; known < 2; known++) {
                                        uint8_t b[2] = {VAL[v], 0};
                                        probe((uint8_t)unit, (uint8_t)sel, req, len, b, S2V[s], known);
                                    }
                        }
                    } else {
                        probe((uint8_t)unit, (uint8_t)sel, req, len, D_BUF[0], 0x2050, 1);
                    }
                }
                /* camera controls: also with the exact table length, SET with data */
                const cam_t *c = cam_find((uint8_t)unit, (uint8_t)sel);
                if (c) {
                    uint8_t b[4] = {1, 0, 0, 0};
                    probe((uint8_t)unit, (uint8_t)sel, req, c->len, b, 0, 0);
                }
            }

    /* ------------------------------------------------------------------ exhaustive: every selector-2 address */
    for (uint32_t a = 0; a <= 0xffff; a++) {
        uint8_t b[2] = {(uint8_t)(a & 0xff), (uint8_t)(a >> 8)};
        probe(4, 2, 0x01, 2, b, 0, 0);
        probe(4, 2, 0x01, 2, b, (uint16_t)a, 1);
    }
    /* ------------------------------------------------------------------ exhaustive: every (selected register, value), known or not */
    for (uint32_t r = 0; r <= 0xffff; r++)
        for (int v = 0; v < 256; v++) {
            uint8_t b[1] = {(uint8_t)v};
            probe(4, 3, 0x01, 1, b, (uint16_t)r, 1);
            if (r < 0x100) probe(4, 3, 0x01, 1, b, (uint16_t)r, 0);
        }
    /* the writable set from the other side: with the register known, the allowed (reg, value) pairs are exactly the table's new ranges */
    {
        long allowed = 0, allowed_init = 0;
        for (uint32_t r = 0; r <= 0xffff; r++)
            for (int v = 0; v < 256; v++) {
                uint8_t b[1] = {(uint8_t)v};
                if (gusgu__policy_check(4, 3, 0x01, 1, b, (uint16_t)r, 1, 0, NULL, 0) == 0) {
                    allowed++;
                    int ok = 0;
                    for (int k = 0; k < 8; k++) ok |= r == WRITABLE[k];
                    CHECK(ok, "sel-3 SET 0x%02x to unapproved register 0x%04x allowed", v, r);
                }
                if (gusgu__policy_check(4, 3, 0x01, 1, b, (uint16_t)r, 1, 1, NULL, 0) == 0) allowed_init++;
            }
        /* 2050: {04, 00} 2; 204c: {04, 00, 08} 3; 2c83: {03, 00} 2; 2c80: {01, 00} 2; 2c93 2; 2c90 2; duty 0x01..0x62 = 98 each, x2.
         * Outside init-blocks the init rows add nothing (0x2c8a/0x2c9a = 42 is a duty already; 2c81/2c84/2c05/2c91/2c94 are refused). */
        CHECK(allowed == 13 + 2 * 98, "%ld (register, value) pairs allowed for sel-3 SET, want %d", allowed, 13 + 2 * 98);
        /* inside init-blocks: exactly the seven init writes */
        CHECK(allowed_init == 7, "%ld (register, value) pairs allowed for sel-3 SET inside init-blocks, want 7", allowed_init);
        static const uint16_t NOT_OUTSIDE[5] = {0x2c81, 0x2c84, 0x2c05, 0x2c91, 0x2c94};
        for (int k = 0; k < 5; k++)
            for (int v = 0; v < 256; v++) {
                uint8_t b[1] = {(uint8_t)v};
                CHECK(gusgu__policy_check(4, 3, 0x01, 1, b, NOT_OUTSIDE[k], 1, 0, NULL, 0) != 0, "outside init-blocks: SET 0x%02x to 0x%04x allowed", v, NOT_OUTSIDE[k]);
            }
    }
    /* sel 3 SET with the register unknown is refused for every value, in both contexts */
    for (int v = 0; v < 256; v++) {
        uint8_t b[1] = {(uint8_t)v};
        CHECK(gusgu__policy_check(4, 3, 0x01, 1, b, 0x2050, 0, 0, NULL, 0) != 0, "sel-3 SET with the register address unknown allowed (value 0x%02x)", v);
        CHECK(gusgu__policy_check(4, 3, 0x01, 1, b, 0x2c81, 0, 1, NULL, 0) != 0, "init: sel-3 SET with the register address unknown allowed (value 0x%02x)", v);
    }

    printf("test_policy: %ld calls, %ld checks, %ld failed\n", n_calls, n_checks, n_fail);
    if (n_fail) {
        printf("test_policy: FAIL\n");
        return 1;
    }
    printf("test_policy: PASS\n");
    return 0;
}
