/* light_state.c - light state decoding, the precondition of every command (precheck / gusgu_light_check), names, and the
 * brightness level curve. Port of iokit_uvc.c lines 981-1193 (decoders, precheck). Pure functions: no device access. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "core.h"

/* ------------------------------------------------------------------ names ---- */
const char *gusgu_mode_name(gusgu_mode m) {
    static const char *const n[] = {"unknown", "off", "cold-pwm", "cold-bright", "cold-other", "warm-pwm", "warm-bright", "warm-other", "both-on"};
    return ((int)m >= 0 && (int)m <= GUSGU_MODE_BOTH_ON) ? n[m] : "unknown";
}
const char *gusgu_chan_mode_name(gusgu_chan_mode m) {
    static const char *const n[] = {"off", "pwm", "bright", "other"};
    return ((int)m >= 0 && (int)m <= GUSGU_CH_OTHER) ? n[m] : "other";
}
const char *gusgu_block_name(gusgu_block b) {
    static const char *const n[] = {"unknown", "button", "cold-boot", "other"};
    return ((int)b >= 0 && (int)b <= GUSGU_BLOCK_OTHER) ? n[b] : "unknown";
}

static const char *const CMD_NAMES[GUSGU_NCMD] = {
    "cold-on-dim", "cold-on-bright", "cold-bright", "cold-pwm", "warm-on-dim", "warm-on-bright", "warm-on", "warm-bright",
    "warm-pwm", "duty", "duty-checked", "duty-bracketed", "ramp", "warm-off", "off",
    "status", "after-video", "sample", "sim-button-cycle", "init-blocks"};
const char *gusgu_cmd_name(gusgu_cmd c) { return ((int)c >= 0 && (int)c < GUSGU_NCMD) ? CMD_NAMES[c] : "?"; }
int gusgu_cmd_from_name(const char *name) {
    for (int i = 0; name && i < GUSGU_NCMD; i++) if (!strcmp(CMD_NAMES[i], name)) return i;
    return -1;
}

/* ---------------------------------------------------------------- decoders ---- */
uint8_t gusgu__sv(const gusgu_light_state *s, uint16_t a) {
    int i = gusgu__status_index(a);
    if (i < 0) abort();
    return s->v[i];
}
#define SV(s, a) gusgu__sv((s), (a))

int gusgu__duty_in(int v) { return v >= GUSGU_DUTY_MIN && v <= GUSGU_DUTY_MAX; }

int gusgu_light_reg(const gusgu_light_state *s, uint16_t reg) {
    int i = gusgu__status_index(reg);
    if (!s || !s->valid || i < 0) return -1;
    return s->v[i];
}

int gusgu__is_rest(const gusgu_light_state *s) {
    if (!s->valid) return 0;
    size_t n; const gusgu_reg_value *r = gusgu_rest_regs(&n);
    for (size_t i = 0; i < n; i++) if (SV(s, r[i].reg) != r[i].val) return 0;
    return 1;
}

/* Per channel: pwm (enable bit 0 set, mode 03), bright (enable clear, mode 00), other; off if the switch is clear.
 * 0x204c: bit 2 only (bit 3 is hardware status). */
static gusgu_chan_mode chan_mode(const gusgu_light_state *s, int warm) {
    uint8_t sw = warm ? SV(s, 0x204c) : SV(s, 0x2050), p = SV(s, warm ? 0x2c90 : 0x2c80), m = SV(s, warm ? 0x2c93 : 0x2c83);
    if (!(sw & 0x04)) return GUSGU_CH_OFF;
    if ((p & 0x01) && m == 0x03) return GUSGU_CH_PWM;
    if (!(p & 0x01) && m == 0x00) return GUSGU_CH_BRIGHT;
    return GUSGU_CH_OTHER;
}

gusgu_mode gusgu__mode_of(const gusgu_light_state *s) {
    if (!s->valid) return GUSGU_MODE_UNKNOWN;
    gusgu_chan_mode c = chan_mode(s, 0), w = chan_mode(s, 1);
    int con = c != GUSGU_CH_OFF, won = w != GUSGU_CH_OFF;
    if (con && won) return GUSGU_MODE_BOTH_ON;
    if (con) return c == GUSGU_CH_PWM ? GUSGU_MODE_COLD_PWM : c == GUSGU_CH_BRIGHT ? GUSGU_MODE_COLD_BRIGHT : GUSGU_MODE_COLD_OTHER;
    if (won) return w == GUSGU_CH_PWM ? GUSGU_MODE_WARM_PWM : w == GUSGU_CH_BRIGHT ? GUSGU_MODE_WARM_BRIGHT : GUSGU_MODE_WARM_OTHER;
    return GUSGU_MODE_OFF;
}

int gusgu__active_of(const gusgu_light_state *s) {
    gusgu_mode m = gusgu__mode_of(s);
    if (m == GUSGU_MODE_UNKNOWN) return GUSGU_ACTIVE_UNKNOWN;
    if (m == GUSGU_MODE_OFF) return GUSGU_ACTIVE_NONE;
    if (m == GUSGU_MODE_BOTH_ON) return GUSGU_ACTIVE_BOTH;
    return (m == GUSGU_MODE_COLD_PWM || m == GUSGU_MODE_COLD_BRIGHT || m == GUSGU_MODE_COLD_OTHER) ? GUSGU_COLD : GUSGU_WARM;
}

/* The duty register of the channel in PWM mode (0 if neither is), and the duty the status reports. */
uint16_t gusgu__pwm_duty_reg(const gusgu_light_state *s) {
    gusgu_mode m = gusgu__mode_of(s);
    return m == GUSGU_MODE_COLD_PWM ? GUSGU__DUTY_REG : m == GUSGU_MODE_WARM_PWM ? GUSGU__WDUTY_REG : 0;
}
int gusgu__shown_duty(const gusgu_light_state *s) {
    return SV(s, gusgu__active_of(s) == GUSGU_WARM ? GUSGU__WDUTY_REG : GUSGU__DUTY_REG);
}

/* PWM block as the button's cold_setlevel(100, ...) leaves it (everything but the duty), and the PWM clock select. */
static int block_ok(const gusgu_light_state *s) {
    return SV(s, 0x2c81) == 0x04 && SV(s, 0x2c82) == 0x00 && SV(s, 0x2c84) == 0x63 && SV(s, 0x2c85) == 0x00 &&
           SV(s, 0x2c86) == 0x00 && SV(s, 0x2c87) == 0x00 && SV(s, 0x2c88) == 0x00 && SV(s, 0x2c89) == 0x00 &&
           SV(s, 0x2c8b) == 0x00 && SV(s, 0x2c8c) == 0x00;
}
static int wblock_ok(const gusgu_light_state *s) {
    return SV(s, 0x2c91) == 0x04 && SV(s, 0x2c92) == 0x00 && SV(s, 0x2c94) == 0x63 && SV(s, 0x2c95) == 0x00 &&
           SV(s, 0x2c96) == 0x00 && SV(s, 0x2c97) == 0x00 && SV(s, 0x2c98) == 0x00 && SV(s, 0x2c99) == 0x00 &&
           SV(s, 0x2c9b) == 0x00 && SV(s, 0x2c9c) == 0x00;
}
static int wcold_boot(const gusgu_light_state *s) {   /* the warm block in the power-up state (all 00) */
    for (uint16_t a = 0x2c91; a <= 0x2c9c; a++) if (SV(s, a)) return 0;
    return 1;
}
static int clk_ok(const gusgu_light_state *s) { return SV(s, 0x2c05) == 0x01 && SV(s, 0x20ff) != 0x0e && SV(s, 0x20ff) != 0x0f; }
/* Power-up state: the whole cold PWM block and 0x2c05 read 00 until the button initialises them. */
static int cold_boot(const gusgu_light_state *s) {
    for (uint16_t a = 0x2c81; a <= 0x2c8c; a++) if (SV(s, a)) return 0;
    return SV(s, 0x2c05) == 0x00;
}
static gusgu_block chan_block(const gusgu_light_state *s, int warm) {
    if (warm) return (wblock_ok(s) && clk_ok(s)) ? GUSGU_BLOCK_BUTTON : wcold_boot(s) ? GUSGU_BLOCK_COLD_BOOT : GUSGU_BLOCK_OTHER;
    return (block_ok(s) && clk_ok(s)) ? GUSGU_BLOCK_BUTTON : cold_boot(s) ? GUSGU_BLOCK_COLD_BOOT : GUSGU_BLOCK_OTHER;
}
static gusgu_block block_of(const gusgu_light_state *s) {
    return (block_ok(s) && wblock_ok(s) && clk_ok(s)) ? GUSGU_BLOCK_BUTTON :
           (cold_boot(s) || wcold_boot(s)) ? GUSGU_BLOCK_COLD_BOOT : GUSGU_BLOCK_OTHER;
}

void gusgu__state_sync(gusgu_light_state *s) {
    if (!s->valid) {
        s->mode = GUSGU_MODE_UNKNOWN; s->active = GUSGU_ACTIVE_UNKNOWN; s->duty = 0; s->rest = 0;
        s->block = GUSGU_BLOCK_UNKNOWN; s->cold_boot = 0;
        memset(s->ch, 0, sizeof s->ch);
        return;
    }
    s->mode = gusgu__mode_of(s);
    s->active = gusgu__active_of(s);
    s->duty = gusgu__shown_duty(s);
    s->rest = gusgu__is_rest(s);
    s->block = block_of(s);
    s->cold_boot = s->block == GUSGU_BLOCK_COLD_BOOT;
    for (int w = 0; w < 2; w++) {
        s->ch[w].mode = chan_mode(s, w);
        s->ch[w].duty = SV(s, w ? GUSGU__WDUTY_REG : GUSGU__DUTY_REG);
        s->ch[w].block = chan_block(s, w);
    }
}

/* ---------------------------------------------------------------- precheck ---- */
#define COLD_BOOT_WHY "camera was power-cycled: the PWM blocks (0x2c81-0x2c8c, 0x2c91-0x2c9c) and 0x2c05 read 00 (light controller not initialised); " \
                      "run init-blocks, or tap the ring-light button through one full cycle back to off, then refresh"

/* The precondition of init-blocks (pure). 0 = the init would act: the pristine power-up state with the light off.
 * 1 = refused (why), or *noop = 1 when both blocks are already as the button leaves them. */
int gusgu__init_check(const gusgu_light_state *s, char *why, size_t wn, int *noop) {
    *noop = 0;
    if (wn) why[0] = 0;
#define NO(...) do { snprintf(why, wn, __VA_ARGS__); return 1; } while (0)
    if (!s->valid) NO("state unknown");
    /* (block_ok leaves out the duty; a block whose duty reads 00 is not initialised, e.g. an init stopped at its last write) */
    if (block_ok(s) && wblock_ok(s) && clk_ok(s) && gusgu__duty_in(SV(s, GUSGU__DUTY_REG)) && gusgu__duty_in(SV(s, GUSGU__WDUTY_REG))) {
        *noop = 1;
        NO("already initialised: both PWM blocks are as the button leaves them (block button): nothing written");
    }
    uint8_t sw = SV(s, 0x2050), w4c = SV(s, 0x204c);
    if ((sw & 0x04) || (w4c & 0x04)) NO("the light is on (0x2050 %02x, 0x204c %02x): init-blocks runs with both switches off only; nothing written", sw, w4c);
    if (sw != 0x00 || w4c != 0x00) NO("0x2050 / 0x204c read %02x / %02x (expected 00 / 00 at power-up); nothing written", sw, w4c);
    if (SV(s, 0x2040) != 0x00) NO("0x2040 reads %02x (expected 00); nothing written", SV(s, 0x2040));
    if (SV(s, 0x20ff) != 0x04)
        NO("0x20ff reads %02x (expected 04; the firmware selects 0x2c05 = 05 when it is 0e/0f, which is not approved); nothing written", SV(s, 0x20ff));
    if (SV(s, 0x2c05) != 0x00) NO("0x2c05 reads %02x (expected 00 at power-up): not the pristine power-up state; nothing written", SV(s, 0x2c05));
    for (uint16_t a = 0x2c80; a <= 0x2c8c; a++)
        if (SV(s, a)) NO("0x%04x reads %02x (expected 00): the cold PWM block is not in the pristine power-up state (partly initialised?); nothing written", a, SV(s, a));
    for (uint16_t a = 0x2c90; a <= 0x2c9c; a++)
        if (SV(s, a)) NO("0x%04x reads %02x (expected 00): the warm PWM block is not in the pristine power-up state (partly initialised?); nothing written", a, SV(s, a));
#undef NO
    return 0;
}

/* The precondition of every light command (the command itself calls it on a fresh read). Returns 0 if the command
 * would act now, else 1 with the reason in why; *noop = 1 when the reason is "already ..." (the command then answers
 * ok without writing), *cold = 1 when the reason is the cold-boot state. */
int gusgu__precheck(gusgu_cmd cmd, const gusgu_light_state *s, char *why, size_t wn, int *noop, int *cold) {
    *noop = 0; *cold = 0;
    if (wn) why[0] = 0;
#define NO(...) do { snprintf(why, wn, __VA_ARGS__); return 1; } while (0)
#define NO_COLD() do { *cold = 1; snprintf(why, wn, "%s", COLD_BOOT_WHY); return 1; } while (0)
#define ALREADY(...) do { *noop = 1; snprintf(why, wn, __VA_ARGS__); return 1; } while (0)
    if (!s->valid) NO("state unknown");
    gusgu_mode mm = gusgu__mode_of(s);
    const char *m = gusgu_mode_name(mm);
    int off = mm == GUSGU_MODE_OFF, bright = mm == GUSGU_MODE_COLD_BRIGHT, pwm = mm == GUSGU_MODE_COLD_PWM;
    int wbright = mm == GUSGU_MODE_WARM_BRIGHT, wpwm = mm == GUSGU_MODE_WARM_PWM, warm = wbright || wpwm, cold_on = bright || pwm;
    int cb = cold_boot(s), cbw = cold_boot(s) || wcold_boot(s);
    int blk = block_ok(s) && clk_ok(s), wblk = wblock_ok(s) && clk_ok(s);
    uint8_t duty = SV(s, GUSGU__DUTY_REG), wduty = SV(s, GUSGU__WDUTY_REG), m83 = SV(s, 0x2c83), m93 = SV(s, 0x2c93);
    uint8_t w90 = SV(s, 0x2c90), p80 = SV(s, 0x2c80), w4c = (uint8_t)(SV(s, 0x204c) & ~0x08), x40 = SV(s, 0x2040);
    int duty_ok = gusgu__duty_in(duty), wduty_ok = gusgu__duty_in(wduty);
    switch (cmd) {
    case GUSGU_CMD_OFF: return 0;
    case GUSGU_CMD_WARM_OFF:
        if (!(SV(s, 0x204c) & 0x04)) ALREADY("already off (0x204c = %02x)", SV(s, 0x204c));
        return 0;
    case GUSGU_CMD_DUTY: case GUSGU_CMD_DUTY_CHECKED: case GUSGU_CMD_DUTY_BRACKETED: case GUSGU_CMD_RAMP:
        if (!pwm && !wpwm) NO("needs cold-pwm or warm-pwm (state %s)%s", m, (off || bright || wbright) ? ": use cold-on-dim / warm-on-dim <duty> to switch on at a duty" : "");
        if (pwm && !duty_ok) NO("0x2c8a reads %02x (outside %02x..%02x)", duty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        if (wpwm && !wduty_ok) NO("0x2c9a reads %02x (outside %02x..%02x)", wduty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        return 0;
    case GUSGU_CMD_WARM_BRIGHT:
        if (wbright) ALREADY("already warm-bright");
        if (!wpwm) NO("needs warm-pwm (state %s)", m);
        return 0;
    case GUSGU_CMD_WARM_PWM:
        if (wpwm) ALREADY("already warm-pwm");
        if (!wbright) NO("needs warm-bright (state %s)", m);
        if (cbw) NO_COLD();
        if (!wblk) NO("warm PWM block or clock not as the button leaves it (0x2c94 = %02x, 0x2c05 = %02x): not touched", SV(s, 0x2c94), SV(s, 0x2c05));
        if (x40) NO("0x2040 reads %02x (expected 00; the firmware clears bit 6 before warm PWM, never written here): not touched", x40);
        if (!wduty_ok) NO("0x2c9a reads %02x (outside %02x..%02x)", wduty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        return 0;
    case GUSGU_CMD_WARM_ON_DIM:   /* cold on: the command switches everything off first, then checks again */
        if (cbw) NO_COLD();
        if (!off && !cold_on && !warm) NO("state %s: send off first", m);
        if ((p80 & 0x01) && !pwm) NO("cold PWM enable set with the cold switch off (0x2c80 = %02x): send off first", p80);
        if (!wblk) NO("warm PWM block or clock not as the button leaves it (0x2c94 = %02x, 0x2c05 = %02x): not touched", SV(s, 0x2c94), SV(s, 0x2c05));
        if (x40) NO("0x2040 reads %02x (expected 00; the firmware clears bit 6 before warm PWM, never written here): not touched", x40);
        if (off && (w4c != 0x00 || SV(s, 0x2050) != 0x00 || w90 != 0x00 || (m93 != 0x00 && m93 != 0x03)))
            NO("off state not as expected (0x204c %02x, 0x2050 %02x, 0x2c90 %02x, 0x2c93 %02x): send off first", SV(s, 0x204c), SV(s, 0x2050), w90, m93);
        if (!wduty_ok) NO("0x2c9a reads %02x (outside %02x..%02x)", wduty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        return 0;
    case GUSGU_CMD_WARM_ON_BRIGHT: case GUSGU_CMD_WARM_ON:   /* cold on: off first, then checks again */
        if (wbright) ALREADY("already warm-bright");
        if (cbw) NO_COLD();
        if (wpwm) return 0;
        if (!off && !cold_on) NO("state %s: send off first", m);
        if ((p80 & 0x01) && !pwm) NO("cold PWM enable set with the cold switch off (0x2c80 = %02x): send off first", p80);
        if (w90 != 0x00 || (m93 != 0x00 && m93 != 0x03) || x40 != 0x00 || SV(s, 0x2c05) != 0x01 ||
            (off && (w4c != 0x00 || SV(s, 0x2050) != 0x00)))
            NO("warm-on preconditions not met (0x204c %02x, 0x2050 %02x, 0x2c80 %02x, 0x2c90 %02x, 0x2c93 %02x, 0x2040 %02x, 0x2c05 %02x)",
               SV(s, 0x204c), SV(s, 0x2050), p80, w90, m93, x40, SV(s, 0x2c05));
        return 0;
    case GUSGU_CMD_COLD_BRIGHT:
        if (bright) ALREADY("already cold-bright");
        if (!pwm) NO("needs cold-pwm (state %s)", m);
        return 0;
    case GUSGU_CMD_COLD_PWM:
        if (pwm) ALREADY("already cold-pwm");
        if (!bright) NO("needs cold-bright (state %s)", m);
        if (cb) NO_COLD();
        if (!blk) NO("cold PWM block or clock not as the button leaves it (0x2c84 = %02x, 0x2c05 = %02x): not touched", SV(s, 0x2c84), SV(s, 0x2c05));
        if (!duty_ok) NO("0x2c8a reads %02x (outside %02x..%02x)", duty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        return 0;
    case GUSGU_CMD_COLD_ON_DIM:   /* warm on: the command switches everything off first, then checks again */
        if (cb) NO_COLD();
        if (!off && !warm && !bright && !pwm) NO("state %s: send off first", m);
        if ((w90 & 0x01) && !wpwm) NO("warm PWM enable set with the warm switch off (0x2c90 = %02x): send off first", w90);
        if (!blk) NO("cold PWM block or clock not as the button leaves it (0x2c84 = %02x, 0x2c05 = %02x): not touched", SV(s, 0x2c84), SV(s, 0x2c05));
        if (off && (SV(s, 0x2050) != 0x00 || SV(s, 0x2c80) != 0x00 || (m83 != 0x00 && m83 != 0x03)))
            NO("off state not as expected (0x2050 %02x, 0x2c80 %02x, 0x2c83 %02x): send off first", SV(s, 0x2050), SV(s, 0x2c80), m83);
        if (!duty_ok) NO("0x2c8a reads %02x (outside %02x..%02x)", duty, GUSGU_DUTY_MIN, GUSGU_DUTY_MAX);
        return 0;
    case GUSGU_CMD_COLD_ON_BRIGHT:   /* warm on: the command switches everything off first, then checks again */
        if (bright) ALREADY("already cold-bright");
        if (cb) NO_COLD();
        if (pwm) return 0;
        if (!off && !warm) NO("state %s: send off first", m);
        if ((w90 & 0x01) && !wpwm) NO("warm PWM enable set with the warm switch off (0x2c90 = %02x): send off first", w90);
        if (SV(s, 0x2c05) != 0x01) NO("0x2c05 reads %02x (expected 01): not touched", SV(s, 0x2c05));
        if (off && (SV(s, 0x2050) != 0x00 || SV(s, 0x2c80) != 0x00 || (m83 != 0x00 && m83 != 0x03)))
            NO("off state not as expected (0x2050 %02x, 0x2c80 %02x, 0x2c83 %02x): send off first", SV(s, 0x2050), SV(s, 0x2c80), m83);
        return 0;
    default:
        NO("not a light command");
    }
#undef NO
#undef NO_COLD
#undef ALREADY
}

int gusgu_light_check(const gusgu_light_state *s, gusgu_cmd cmd, char *why, size_t n) {
    char w[300]; int noop, cold;
    if (why && n) why[0] = 0;
    if (!s || (int)cmd < 0 || (int)cmd >= GUSGU_NCAN) {
        if (why && n) snprintf(why, n, "not a light command");
        return GUSGU_E_INVALID;
    }
    int r = gusgu__precheck(cmd, s, w, sizeof w, &noop, &cold);
    if (why && n) snprintf(why, n, "%s", w);
    if (!r) return GUSGU_OK;
    if (noop) return GUSGU_NOOP;
    return cold ? GUSGU_E_COLD_BOOT : GUSGU_E_REFUSED;
}

/* ------------------------------------------------------------ level curve ---- */
static double curve_gamma(const gusgu_curve *c) {
    if (!c) return GUSGU_DEFAULT_GAMMA;
    if (c->type == GUSGU_CURVE_LINEAR) return 1.0;
    return c->gamma > 0 ? c->gamma : GUSGU_DEFAULT_GAMMA;
}

int gusgu_level_to_duty(const gusgu_curve *c, int min_duty, double pct) {
    if (min_duty < 1) min_duty = 1;
    if (min_duty > GUSGU_DUTY_MAX) min_duty = GUSGU_DUTY_MAX;
    if (!(pct > 0)) return 0;   /* also NaN */
    if (pct >= 100) return GUSGU_BRIGHT;
    double x = pow(pct / 100.0, curve_gamma(c));
    long v = lround(min_duty + (GUSGU_DUTY_MAX - min_duty) * x);
    if (v < min_duty) v = min_duty;
    if (v > GUSGU_DUTY_MAX) v = GUSGU_DUTY_MAX;
    return (int)v;
}

double gusgu_duty_to_level(const gusgu_curve *c, int min_duty, int duty) {
    if (min_duty < 1) min_duty = 1;
    if (min_duty > GUSGU_DUTY_MAX) min_duty = GUSGU_DUTY_MAX;
    if (duty >= GUSGU_BRIGHT) return 100.0;
    if (duty <= min_duty) return 0.0;
    if (duty >= GUSGU_DUTY_MAX) return 100.0;
    double x = (double)(duty - min_duty) / (double)(GUSGU_DUTY_MAX - min_duty);
    return 100.0 * pow(x, 1.0 / curve_gamma(c));
}
