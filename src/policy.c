/* policy.c - THE allowed-write table, the register sets and the request policy of libgusgu.
 *
 * Everything the library may write, and every request it may send, is decided by the data and the one function in
 * this file. Port of the prototype helper iokit_uvc.c (helper lightlab-5): WRITE_TABLE, ST_REGS, REST, DUTY_FRESH are
 * byte-identical in content and order. New in libgusgu: gusgu__policy_check(), a second layer called by the core for
 * every request just before the transport (the first layer is that only regs.c builds XU4 requests, and only after a
 * write-table match).
 *
 * The allowed writes, each confirmed on the real camera before it entered the table: cold 0x2050 bit 2, warm 0x204c
 * bit 2, cold 0x2c83 00<->03 / 0x2c80 00<->01 / 0x2c8a duty (clamped to 0x01..0x62), warm 0x2c93 / 0x2c90 / 0x2c9a
 * (all 2026-12-07). Both channels on at once: excluded by design (permanent). Power-up init (added 2026-12-20,
 * exactly these, before -> after): 0x2c81 00->04, 0x2c84
 * 00->63, 0x2c8a 00->42, 0x2c05 00->01 (only if 0x20ff reads 04), 0x2c91 00->04, 0x2c94 00->63, 0x2c9a 00->42; rows
 * flagged GUSGU_WF_INIT, usable only inside init-blocks (and then nothing else is). Never: XU4 selectors 9-13/15/22
 * (firmware update; a SET to sel 10 wedged a sibling camera), anything on XU3, soft reset 0x2030-0x2034, download state
 * 0x2501, any other PWM block register (0x2c82, 0x2c85-0x2c89, 0x2c8b/c and the warm mirror), the other 0x20xx
 * registers that differ between the power-up and button-cycled states, 0x2040, 0x2050 bit 1, 0x2770/0x3770,
 * 0x3304/0x3305.
 */
#include <string.h>
#include <stdio.h>
#include "internal.h"

/* The write table: the complete set of selector-3 (register) writes. Nothing else gets a request. */
static const gusgu_write_rule WRITE_TABLE[] = {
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
    {0x2c81, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: cold PWM block 0x2c81"},
    {0x2c84, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: cold PWM period"},
    {0x2c8a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: cold duty to rest"},
    {0x2c05, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_INIT, "init: PWM clock select"},
    {0x2c91, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: warm PWM block 0x2c91"},
    {0x2c94, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: warm PWM period"},
    {0x2c9a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: warm duty to rest"},
};
enum { NWRULES = sizeof WRITE_TABLE / sizeof WRITE_TABLE[0] };

/* One full status read, in this order (0x2c8d, 0x20ff, 0x2040 and the rest of the warm block are read-only). */
static const uint16_t ST_REGS[] = {
    0x2050, 0x204c, 0x2c80, 0x2c81, 0x2c82, 0x2c83, 0x2c84, 0x2c85, 0x2c86, 0x2c87, 0x2c88,
    0x2c89, 0x2c8a, 0x2c8b, 0x2c8c, 0x2c05,
    0x2c8d, 0x2c90, 0x2c93, 0x2c9a, 0x20ff, 0x2040,
    0x2c91, 0x2c92, 0x2c94, 0x2c95, 0x2c96, 0x2c97, 0x2c98, 0x2c99, 0x2c9b, 0x2c9c};
enum { NST = sizeof ST_REGS / sizeof ST_REGS[0] };
_Static_assert(NST == GUSGU_NSTATUS, "GUSGU_NSTATUS must match the status register list");

static const gusgu_reg_value REST[] = {
    {0x2050, 0x00}, {0x204c, 0x00}, {0x2c80, 0x00}, {0x2c81, 0x04}, {0x2c82, 0x00}, {0x2c83, 0x00}, {0x2c84, 0x63},
    {0x2c85, 0x00}, {0x2c86, 0x00}, {0x2c87, 0x00}, {0x2c88, 0x00}, {0x2c89, 0x00}, {0x2c8a, 0x42}, {0x2c8b, 0x00},
    {0x2c8c, 0x00}, {0x2c05, 0x01}, {0x2c90, 0x00}, {0x2c93, 0x00}, {0x2c9a, 0x42}};
enum { NREST = sizeof REST / sizeof REST[0] };

/* Registers the `duty` fast path re-reads (the ones that decide cold-pwm / warm-pwm, and both duties). */
static const uint16_t DUTY_FRESH[] = {0x204c, 0x2050, 0x2c80, 0x2c83, 0x2c8a, 0x2c90, 0x2c93, 0x2c9a};
enum { NDUTY_FRESH = sizeof DUTY_FRESH / sizeof DUTY_FRESH[0] };

/* Standard camera controls (docs/g910-reference.md, 2026-12-07 enumeration; only controls the camera answers). Order
 * = enum gusgu_cam_ctrl. unit 1 = Camera Terminal, 2 = Processing Unit. */
static const gusgu_cam_desc CAM_TABLE[] = {
    {GUSGU_CAM_BRIGHTNESS, "brightness", 2, 2, 2, 1, 1},
    {GUSGU_CAM_CONTRAST, "contrast", 2, 3, 2, 0, 1},
    {GUSGU_CAM_HUE, "hue", 2, 6, 2, 1, 1},
    {GUSGU_CAM_SATURATION, "saturation", 2, 7, 2, 0, 1},
    {GUSGU_CAM_SHARPNESS, "sharpness", 2, 8, 2, 0, 1},
    {GUSGU_CAM_GAMMA, "gamma", 2, 9, 2, 0, 1},
    {GUSGU_CAM_WB_TEMPERATURE, "white-balance-temperature", 2, 10, 2, 0, 1},
    {GUSGU_CAM_WB_TEMPERATURE_AUTO, "white-balance-auto", 2, 11, 1, 0, 1},
    {GUSGU_CAM_BACKLIGHT_COMPENSATION, "backlight-compensation", 2, 1, 2, 0, 1},
    {GUSGU_CAM_POWER_LINE_FREQUENCY, "power-line-frequency", 2, 5, 1, 0, 1},
    {GUSGU_CAM_AE_MODE, "exposure-mode", 1, 2, 1, 0, 1},
    {GUSGU_CAM_EXPOSURE_TIME_ABS, "exposure-time", 1, 4, 4, 0, 1},
    {GUSGU_CAM_FOCUS_ABS, "focus", 1, 6, 2, 0, 1},
    {GUSGU_CAM_FOCUS_AUTO, "focus-auto", 1, 8, 1, 0, 1},
};
enum { NCAM = sizeof CAM_TABLE / sizeof CAM_TABLE[0] };
_Static_assert((int)NCAM == (int)GUSGU_CAM_NCTRL, "camera table must cover enum gusgu_cam_ctrl");   /* casts: gcc -Wenum-compare */

const gusgu_write_rule *gusgu_write_table(size_t *n) { if (n) *n = NWRULES; return WRITE_TABLE; }
const uint16_t *gusgu_status_regs(size_t *n) { if (n) *n = NST; return ST_REGS; }
const gusgu_reg_value *gusgu_rest_regs(size_t *n) { if (n) *n = NREST; return REST; }
const uint16_t *gusgu_duty_fresh_regs(size_t *n) { if (n) *n = NDUTY_FRESH; return DUTY_FRESH; }

const gusgu_write_rule *gusgu__rule_find(uint16_t reg, uint8_t pre, uint8_t nv) {
    for (int i = 0; i < NWRULES; i++) {
        const gusgu_write_rule *r = &WRITE_TABLE[i];
        if (r->reg == reg && pre >= r->pre_lo && pre <= r->pre_hi && nv >= r->new_lo && nv <= r->new_hi) return r;
    }
    return NULL;
}

int gusgu__status_index(uint16_t reg) {
    for (int i = 0; i < NST; i++) if (ST_REGS[i] == reg) return i;
    return -1;
}

const gusgu_cam_desc *gusgu__cam_table(size_t *n) { if (n) *n = NCAM; return CAM_TABLE; }
const gusgu_cam_desc *gusgu_cam_describe(gusgu_cam_ctrl c) {
    return ((int)c >= 0 && (int)c < NCAM) ? &CAM_TABLE[c] : NULL;
}
int gusgu_cam_from_name(const char *name) {
    for (int i = 0; name && i < NCAM; i++) if (!strcmp(CAM_TABLE[i].name, name)) return i;
    return -1;
}

#define REFUSE(...) do { if (why && n) snprintf(why, n, __VA_ARGS__); return -1; } while (0)

static int sel2_address_ok(uint16_t a) {
    return a == GUSGU__SEL2_HOME || gusgu__status_index(a) >= 0;
}

int gusgu__policy_check(uint8_t unit, uint8_t sel, uint8_t req, uint16_t len, const uint8_t *data,
                        uint16_t sel2_last, int sel2_known, int init_active, char *why, size_t n) {
    if (why && n) why[0] = 0;
    int is_get = req >= GUSGU__GET_CUR && req <= GUSGU__GET_DEF;
    if (req != GUSGU__SET_CUR && !is_get) REFUSE("request 0x%02x is not a UVC SET_CUR/GET_*", req);
    if (req == GUSGU__GET_LEN && len != 2) REFUSE("GET_LEN needs len 2");
    if (req == GUSGU__GET_INFO && len != 1) REFUSE("GET_INFO needs len 1");

    if (unit == GUSGU__XU4) {
        if (req == GUSGU__GET_LEN || req == GUSGU__GET_INFO) return 0;   /* descriptor-level queries, any selector */
        if (sel == GUSGU__SEL_REG_ADDR) {
            if (len != 2) REFUSE("XU4 sel 2 needs len 2");
            if (req == GUSGU__GET_CUR) return 0;
            if (req == GUSGU__SET_CUR) {
                if (!data) REFUSE("XU4 sel 2 SET without data");
                uint16_t a = (uint16_t)(data[0] | (data[1] << 8));
                if (!sel2_address_ok(a)) REFUSE("XU4 sel 2 address 0x%04x is not a status register or 0x2000", a);
                return 0;
            }
            REFUSE("XU4 sel 2: only GET_CUR/SET_CUR");
        }
        if (sel == GUSGU__SEL_REG_DATA) {
            if (len != 1) REFUSE("XU4 sel 3 needs len 1");
            if (req == GUSGU__GET_CUR) return 0;
            if (req == GUSGU__SET_CUR) {
                if (!data) REFUSE("XU4 sel 3 SET without data");
                if (!sel2_known) REFUSE("XU4 sel 3 SET with the register address unknown");
                for (int i = 0; i < NWRULES; i++) {
                    const gusgu_write_rule *r = &WRITE_TABLE[i];
                    if (!(r->flags & GUSGU_WF_INIT) != !init_active) continue;   /* init rows only inside init-blocks, and only they */
                    if (r->reg == sel2_last && data[0] >= r->new_lo && data[0] <= r->new_hi) return 0;
                }
                REFUSE("XU4 sel 3 SET 0x%02x to register 0x%04x matches no write-table row%s", data[0], sel2_last,
                       init_active ? " of init-blocks" : "");
            }
            REFUSE("XU4 sel 3: only GET_CUR/SET_CUR");
        }
        REFUSE("XU4 selector %u: only GET_LEN/GET_INFO", sel);   /* covers 9-13/15/22 and everything else */
    }
    if (unit == 1 || unit == 2) {
        for (int i = 0; i < NCAM; i++) {
            const gusgu_cam_desc *c = &CAM_TABLE[i];
            if (c->unit != unit || c->selector != sel) continue;
            if (req == GUSGU__GET_LEN || req == GUSGU__GET_INFO) return 0;
            if (len != c->len) REFUSE("%s needs len %u", c->name, c->len);
            if (req == GUSGU__SET_CUR && !c->settable) REFUSE("%s is not settable", c->name);
            return 0;
        }
        REFUSE("unit %u selector %u is not in the camera control table", unit, sel);
    }
    REFUSE("unit %u: no request allowed", unit);   /* XU3 and anything else */
}
