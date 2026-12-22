/* test_curve.c - gusgu_level_to_duty / gusgu_duty_to_level (src/light.c): endpoints, range, monotonicity, round trip,
 * linear vs gamma against the documented formula  duty = min + (98 - min) * (pct/100)^gamma  (rounded, clamped).
 * Pure functions: no device, no simulation. Exit 0 = pass.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "gusgu.h"

static long n_checks, n_fail;
#define CHECK(cond, ...) do { n_checks++; if (!(cond)) { n_fail++; if (n_fail <= 40) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static int ref_duty(int min, double pct, double gamma) {   /* the documented formula, +-1 tolerated by the callers */
    return (int)floor(min + (GUSGU_DUTY_MAX - min) * pow(pct / 100.0, gamma) + 0.5);
}

int main(void) {
    static const int MINS[] = {1, 10, 15, 30, 50, 97, 98};
    gusgu_curve lin = {GUSGU_CURVE_LINEAR, 0};
    gusgu_curve gam2 = {GUSGU_CURVE_GAMMA, 2.0};
    gusgu_curve gam0 = {GUSGU_CURVE_GAMMA, 0};          /* 0 = GUSGU_DEFAULT_GAMMA */
    gusgu_curve gam3 = {GUSGU_CURVE_GAMMA, 3.0};
    gusgu_curve gam05 = {GUSGU_CURVE_GAMMA, 0.5};
    gusgu_curve dflt = GUSGU_CURVE_DEFAULT_INIT;
    struct { const char *name; const gusgu_curve *c; double gamma; } CURVES[] = {
        {"linear", &lin, 1.0}, {"gamma 2", &gam2, 2.0}, {"gamma 0 (default)", &gam0, GUSGU_DEFAULT_GAMMA}, {"gamma 3", &gam3, 3.0},
        {"gamma 0.5", &gam05, 0.5}, {"default init", &dflt, GUSGU_DEFAULT_GAMMA}};

    CHECK(GUSGU_DEFAULT_GAMMA == 2.0, "default gamma is %g (design: 2.0, provisional)", GUSGU_DEFAULT_GAMMA);
    CHECK(GUSGU_BRIGHT == 100, "GUSGU_BRIGHT is %d", GUSGU_BRIGHT);

    for (size_t ci = 0; ci < sizeof CURVES / sizeof CURVES[0]; ci++) {
        const gusgu_curve *c = CURVES[ci].c;
        const char *cn = CURVES[ci].name;
        for (size_t mi = 0; mi < sizeof MINS / sizeof MINS[0]; mi++) {
            int min = MINS[mi];
            /* endpoints */
            CHECK(gusgu_level_to_duty(c, min, 0.0) == 0, "%s min %d: 0%% -> %d, want 0 (off)", cn, min, gusgu_level_to_duty(c, min, 0.0));
            CHECK(gusgu_level_to_duty(c, min, 100.0) == GUSGU_BRIGHT, "%s min %d: 100%% -> %d, want GUSGU_BRIGHT", cn, min, gusgu_level_to_duty(c, min, 100.0));
            CHECK(gusgu_duty_to_level(c, min, 0) == 0.0, "%s min %d: duty 0 -> level %g, want 0", cn, min, gusgu_duty_to_level(c, min, 0));
            CHECK(gusgu_duty_to_level(c, min, GUSGU_BRIGHT) == 100.0, "%s min %d: bright -> level %g, want 100", cn, min, gusgu_duty_to_level(c, min, GUSGU_BRIGHT));
            /* sweep 0 < pct < 100 in steps of 0.01 */
            int prev = 0;
            for (int k = 1; k < 10000; k++) {
                double pct = k / 100.0;
                int d = gusgu_level_to_duty(c, min, pct);
                CHECK(d >= min && d <= GUSGU_DUTY_MAX, "%s min %d: %.2f%% -> duty %d outside [%d..98]", cn, min, pct, d, min);
                CHECK(d >= prev, "%s min %d: %.2f%% -> %d < previous %d (not monotonic)", cn, min, pct, d, prev);
                int r = ref_duty(min, pct, CURVES[ci].gamma);
                if (r < min) r = min;
                if (r > GUSGU_DUTY_MAX) r = GUSGU_DUTY_MAX;
                CHECK(abs(d - r) <= 1, "%s min %d: %.2f%% -> duty %d, documented formula gives %d", cn, min, pct, d, r);
                prev = d;
            }
            /* the smallest positive level is on at the minimum visible duty; 99.99 % stays below bright */
            CHECK(gusgu_level_to_duty(c, min, 0.0001) >= min, "%s min %d: 0.0001%% below min", cn, min);
            CHECK(gusgu_level_to_duty(c, min, 99.99) <= GUSGU_DUTY_MAX, "%s min %d: 99.99%% above 98", cn, min);
            /* inverse: levels in (0, 100) for duties min..98, increasing; round trip lands on the same duty (+-1) */
            double plev = 0;
            for (int d = min; min < GUSGU_DUTY_MAX && d <= GUSGU_DUTY_MAX; d++) {   /* min 98: no range to invert */
                double lv = gusgu_duty_to_level(c, min, d);
                /* duty == min is the inverse of level 0 (formula: min + range*(0)^gamma), so level 0 is right there */
                CHECK(lv >= 0.0 && lv <= 100.0 && (d > min ? lv > 0.0 : 1), "%s min %d: duty %d -> level %g not in range", cn, min, d, lv);
                CHECK(lv >= plev, "%s min %d: duty %d -> level %g < previous %g", cn, min, d, lv, plev);
                int back = gusgu_level_to_duty(c, min, lv);
                if (d > min)
                    CHECK(back == GUSGU_BRIGHT ? d == GUSGU_DUTY_MAX : abs(back - d) <= 1, "%s min %d: duty %d -> level %g -> duty %d (round trip)", cn, min, d, lv, back);
                plev = lv;
            }
        }
    }

    /* linear vs gamma: gamma 2 is darker than linear in the middle (same endpoints), gamma 0 equals gamma 2, default init equals gamma 2 */
    for (int pct = 1; pct < 100; pct++) {
        int l = gusgu_level_to_duty(&lin, 15, pct), g = gusgu_level_to_duty(&gam2, 15, pct);
        CHECK(g <= l, "15: %d%% gamma 2 duty %d above linear %d", pct, g, l);
        CHECK(gusgu_level_to_duty(&gam0, 15, pct) == g, "gamma 0 differs from gamma 2 at %d%%", pct);
        CHECK(gusgu_level_to_duty(&dflt, 15, pct) == g, "default curve differs from gamma 2 at %d%%", pct);
    }
    CHECK(gusgu_level_to_duty(&lin, 15, 50.0) == 57 || gusgu_level_to_duty(&lin, 15, 50.0) == 56 || gusgu_level_to_duty(&lin, 15, 50.0) == 58,
          "linear 50%% min 15 -> %d, want about 56.5", gusgu_level_to_duty(&lin, 15, 50.0));
    CHECK(abs(gusgu_level_to_duty(&gam2, 15, 50.0) - 36) <= 1, "gamma 2, 50%% min 15 -> %d, want about 36", gusgu_level_to_duty(&gam2, 15, 50.0));
    /* different curves differ on the same input somewhere */
    int differs = 0;
    for (int pct = 1; pct < 100; pct++) differs |= gusgu_level_to_duty(&lin, 15, pct) != gusgu_level_to_duty(&gam3, 15, pct);
    CHECK(differs, "linear and gamma 3 never differ");

    printf("test_curve: %ld checks, %ld failed\n", n_checks, n_fail);
    if (n_fail) {
        printf("test_curve: FAIL\n");
        return 1;
    }
    printf("test_curve: PASS\n");
    return 0;
}
