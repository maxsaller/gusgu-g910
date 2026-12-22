/* regs.c - XU4 register access of libgusgu: address select (selector 2 only), register read, the GET_LEN check, the
 * selector-2 pin / restore and light_write(), the ONLY place a selector-3 SET is built (only after a write-table match).
 * Port of iokit_uvc.c lines 644-720 and 840-979. There is no selector-14 / flash path in this library.
 * Every request goes through gusgu__request() (core.c). */
#include <stdio.h>
#include <string.h>
#include "core.h"

int gusgu__req(gusgu_dev *d, uint8_t breq, uint8_t sel, uint8_t unit, uint16_t len, uint8_t *buf) {
    return gusgu__request(d, unit, sel, breq, buf, len);
}

/* SET_CUR XU4 selector 2 (16-bit register address). The only address-select builder. */
int gusgu__set_reg_addr(gusgu_dev *d, uint16_t a) {
    uint8_t b[2] = {(uint8_t)(a & 0xff), (uint8_t)(a >> 8)};
    d->sel2_pinned = 0;
    return gusgu__request(d, GUSGU__XU4, GUSGU__SEL_REG_ADDR, GUSGU__SET_CUR, b, 2);
}

int gusgu__sel2_get(gusgu_dev *d, uint16_t *a) {
    uint8_t b[2] = {0, 0};
    int rc = gusgu__req(d, GUSGU__GET_CUR, GUSGU__SEL_REG_ADDR, GUSGU__XU4, 2, b);
    *a = (uint16_t)(b[0] | (b[1] << 8));
    return rc;
}

int gusgu__rd(gusgu_dev *d, uint16_t a, uint8_t *v) {
    *v = 0xee;
    int rc = gusgu__set_reg_addr(d, a);
    if (rc) return rc;
    return gusgu__req(d, GUSGU__GET_CUR, GUSGU__SEL_REG_DATA, GUSGU__XU4, 1, v);
}

/* SET sel 2 = a, then a GET of sel 2 must read a; only then is the pin set. 0 ok, 1 USB error / gate (status in
 * *rcp), -1 mismatch. */
int gusgu__pin_sel2(gusgu_dev *d, uint16_t a, int *rcp) {
    int rc = gusgu__set_reg_addr(d, a);
    *rcp = rc;
    if (rc) return 1;
    uint16_t got = 0;
    if ((rc = gusgu__sel2_get(d, &got))) { *rcp = rc; return 1; }
    if (got != a) { GUSGU__LOG(d, "pin: sel 2 reads 0x%04x, expected 0x%04x", got, a); return -1; }
    d->sel2_pinned = a;
    return 0;
}

/* Check GET_LEN of the four selectors we use matches the fwupd protocol; refuse to run otherwise. */
int gusgu__check_lens(gusgu_dev *d) {
    static const struct { int sel, want; } t[] = {{2, 2}, {3, 1}, {14, 4}, {22, 64}};
    gusgu__step_set(d, "GET_LEN check of XU4 selectors 2/3/14/22");
    for (int i = 0; i < 4; i++) {
        uint8_t lb[2] = {0, 0};
        int rc = gusgu__req(d, GUSGU__GET_LEN, (uint8_t)t[i].sel, GUSGU__XU4, 2, lb);
        int L = lb[0] | (lb[1] << 8);
        if (rc || L != t[i].want) {
            GUSGU__LOG(d, "GET_LEN sel %d: rc 0x%08x len %d (want %d) -> refusing", t[i].sel, (unsigned)rc, L, t[i].want);
            return -1;
        }
    }
    return 0;
}

void gusgu__sel2_restore(gusgu_dev *d, int *r1, int *r2, uint16_t *back) {
    gusgu__step_set(d, "selector 2 restore");
    *back = 0;
    *r1 = gusgu__set_reg_addr(d, GUSGU__SEL2_HOME);
    *r2 = *r1 ? *r1 : gusgu__sel2_get(d, back);
}

/* ------------------------------------------------------------ light_write ---- */
static int wr_usb(int rc) { return rc == GUSGU__RC_GATE ? GUSGU__WR_GATE : GUSGU__WR_USB; }
static void set_os(gusgu_write *w, int rc) { w->os_status = (rc && rc != GUSGU__RC_GATE) ? rc : 0; }

/* The single register-write function. No request is built unless (reg, pre, nv) matches a write-table row.
 * Guarded (how = LW_GUARDED): interlock re-read (WF_COLD_ON: 0x204c bit 2 and 0x2c90 bit 0 must be 0; WF_WARM_ON:
 *   0x2050 bit 2 and 0x2c80 bit 0 must be 0), re-select + read the register (must equal pre), GET sel 2 (must equal
 *   reg), SET sel 3, GET sel 2 (did the SET move it? learns set_keeps_sel2), GET sel 3 read-back.
 * Pinned (LW_PINNED, WF_PINNED_OK rows only): needs sel 2 confirmed at reg and set_keeps_sel2; SET sel 3 only; with
 *   LW_VERIFY also GET sel 2 (must still be reg) + GET sel 3 read-back.
 * Returns WR_OK, WR_REFUSED (nothing sent), WR_MISMATCH (sent, read-back differs), WR_USB or WR_GATE. */
int gusgu__light_write(gusgu_dev *d, uint16_t reg, uint8_t pre, uint8_t nv, unsigned how, gusgu_write *w) {
    memset(w, 0, sizeof *w);
    w->reg = reg; w->pre = pre; w->nv = nv; w->rb = -1; w->pinned = (how & GUSGU__LW_PINNED) != 0;
    double t0 = gusgu__mono_ms();
    const gusgu_write_rule *r = gusgu__rule_find(reg, pre, nv);
    if (!r) { snprintf(w->error, sizeof w->error, "0x%04x %02x -> %02x is not in the write table", reg, pre, nv); return GUSGU__WR_REFUSED; }
    w->name = r->name;
    /* init rows only inside init-blocks, and nothing else while it runs (the request policy checks the same) */
    if (!(r->flags & GUSGU_WF_INIT) != !d->init_active) {
        snprintf(w->error, sizeof w->error, "0x%04x %02x -> %02x: %s", reg, pre, nv, d->init_active ? "not an init-blocks row" : "init-blocks row outside init-blocks");
        return GUSGU__WR_REFUSED;
    }
    gusgu__step_set(d, "write %s (0x%04x %02x -> %02x, %s)", r->name, reg, pre, nv, (how & GUSGU__LW_PINNED) ? "pinned" : "guarded");
    int rc;
    if (how & GUSGU__LW_PINNED) {
        if (!(r->flags & GUSGU_WF_PINNED_OK)) { snprintf(w->error, sizeof w->error, "no pinned path for 0x%04x", reg); return GUSGU__WR_REFUSED; }
        if (d->sel2_pinned != reg || !d->set_keeps_sel2) { snprintf(w->error, sizeof w->error, "selector 2 not confirmed at 0x%04x", reg); return GUSGU__WR_REFUSED; }
    } else {
        uint8_t v = 0xee;
#define IL_READ(a, label) do { if ((rc = gusgu__rd(d, (a), &v))) { set_os(w, rc); \
            snprintf(w->error, sizeof w->error, "interlock read " label ": IOReturn 0x%08x", (unsigned)rc); return wr_usb(rc); } } while (0)
        if (r->flags & GUSGU_WF_COLD_ON) {
            IL_READ(0x204c, "0x204c");
            if (v & 0x04) { snprintf(w->error, sizeof w->error, "interlock: 0x204c reads %02x (warm on)", v); return GUSGU__WR_REFUSED; }
            IL_READ(0x2c90, "0x2c90");
            if (v & 0x01) { snprintf(w->error, sizeof w->error, "interlock: 0x2c90 reads %02x (warm PWM on)", v); return GUSGU__WR_REFUSED; }
        }
        if (r->flags & GUSGU_WF_WARM_ON) {
            IL_READ(0x2050, "0x2050");
            if (v & 0x04) { snprintf(w->error, sizeof w->error, "interlock: 0x2050 reads %02x (cold on)", v); return GUSGU__WR_REFUSED; }
            IL_READ(0x2c80, "0x2c80");
            if (v & 0x01) { snprintf(w->error, sizeof w->error, "interlock: 0x2c80 reads %02x (cold PWM on)", v); return GUSGU__WR_REFUSED; }
        }
        if (r->flags & GUSGU_WF_INIT) {   /* the block init runs with the light off only */
            IL_READ(0x2050, "0x2050");
            if (v & 0x04) { snprintf(w->error, sizeof w->error, "interlock: 0x2050 reads %02x (cold on)", v); return GUSGU__WR_REFUSED; }
            IL_READ(0x204c, "0x204c");
            if (v & 0x04) { snprintf(w->error, sizeof w->error, "interlock: 0x204c reads %02x (warm on)", v); return GUSGU__WR_REFUSED; }
        }
#undef IL_READ
        if ((rc = gusgu__rd(d, reg, &v))) { set_os(w, rc); snprintf(w->error, sizeof w->error, "pre-read: IOReturn 0x%08x", (unsigned)rc); return wr_usb(rc); }
        uint8_t ign = r->rb_ignore;   /* 0x204c bit 3 (hardware-driven): not compared here either */
        if ((v & (uint8_t)~ign) != (pre & (uint8_t)~ign)) { snprintf(w->error, sizeof w->error, "0x%04x reads %02x just before the write, expected %02x", reg, v, pre); return GUSGU__WR_REFUSED; }
        if (v != pre) {
            /* Only ignored bits changed since the caller's read: keep them as just read and re-check the pair. */
            uint8_t nv2 = (uint8_t)((nv & (uint8_t)~ign) | (v & ign));
            const gusgu_write_rule *r2 = gusgu__rule_find(reg, v, nv2);
            if (!r2) { snprintf(w->error, sizeof w->error, "0x%04x reads %02x just before the write; %02x -> %02x is not in the write table", reg, v, v, nv2); return GUSGU__WR_REFUSED; }
            GUSGU__LOG(d, "note: 0x%04x reads %02x (caller saw %02x; only ignored bits differ): writing %02x", reg, v, pre, nv2);
            r = r2; w->name = r->name; w->pre = pre = v; w->nv = nv = nv2;
        }
        uint16_t sa = 0;
        if ((rc = gusgu__sel2_get(d, &sa))) { set_os(w, rc); snprintf(w->error, sizeof w->error, "sel 2 check: IOReturn 0x%08x", (unsigned)rc); return wr_usb(rc); }
        if (sa != reg) { snprintf(w->error, sizeof w->error, "selector 2 holds 0x%04x, expected 0x%04x", sa, reg); return GUSGU__WR_REFUSED; }
        d->sel2_pinned = reg;
    }
    /* ---- the only selector-3 SET (ASIC register write) in the library; the request policy checks it again ---- */
    uint8_t b = nv;
    double a = gusgu__mono_ms();
    rc = gusgu__request(d, GUSGU__XU4, GUSGU__SEL_REG_DATA, GUSGU__SET_CUR, &b, 1);
    w->set_ms = gusgu__mono_ms() - a;
    w->sent = rc != GUSGU__RC_GATE;   /* a gate refusal sent nothing */
    set_os(w, rc);
    if (!w->pinned || rc) GUSGU__LOG(d, "SET_CUR unit4 sel3 (reg 0x%04x) %02x -> %02x: IOReturn 0x%08x (%s, %s)",
                                     reg, pre, nv, (unsigned)rc, r->name, w->pinned ? "pinned" : "guarded");
    if (rc) { d->sel2_pinned = 0; snprintf(w->error, sizeof w->error, "SET: IOReturn 0x%08x", (unsigned)rc); w->total_ms = gusgu__mono_ms() - t0; return wr_usb(rc); }
    if (!d->set_keeps_sel2 && w->pinned) d->sel2_pinned = 0;   /* unreachable (pinned needs it); kept as a guard */
    if (w->pinned && !(how & GUSGU__LW_VERIFY)) { w->ok = 1; w->total_ms = gusgu__mono_ms() - t0; return GUSGU__WR_OK; }
    /* read-back */
    uint16_t s2 = 0;
    if ((rc = gusgu__sel2_get(d, &s2))) { d->sel2_pinned = 0; set_os(w, rc); snprintf(w->error, sizeof w->error, "read-back sel 2: IOReturn 0x%08x", (unsigned)rc); w->total_ms = gusgu__mono_ms() - t0; return wr_usb(rc); }
    uint8_t got = 0xee;
    if (s2 == reg) {
        if (!w->pinned) d->set_keeps_sel2 = 1;
        d->sel2_pinned = reg;
        rc = gusgu__req(d, GUSGU__GET_CUR, GUSGU__SEL_REG_DATA, GUSGU__XU4, 1, &got);
    } else {
        d->set_keeps_sel2 = 0; d->sel2_pinned = 0;
        GUSGU__LOG(d, "note: selector 2 read 0x%04x right after the SET (expected 0x%04x)", s2, reg);
        if (w->pinned) { snprintf(w->error, sizeof w->error, "selector 2 moved to 0x%04x after the SET", s2); w->total_ms = gusgu__mono_ms() - t0; return GUSGU__WR_MISMATCH; }
        rc = gusgu__rd(d, reg, &got);
    }
    w->total_ms = gusgu__mono_ms() - t0;
    if (rc) { set_os(w, rc); snprintf(w->error, sizeof w->error, "read-back: IOReturn 0x%08x", (unsigned)rc); return wr_usb(rc); }
    w->rb = got;
    if ((got & (uint8_t)~r->rb_ignore) != (nv & (uint8_t)~r->rb_ignore)) {
        snprintf(w->error, sizeof w->error, "read-back %02x, wrote %02x", got, nv);
        return GUSGU__WR_MISMATCH;
    }
    w->ok = 1;
    return GUSGU__WR_OK;
}
