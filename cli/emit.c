/* emit.c - the JSON line builders of the light lab line protocol lightlab-5 (ports of the helper's jstate / jcan /
 * jstream / jregs_age / jdevice / jfail / jreq / jwrites / jinfo / respond / exit_line). Byte-compatible key order. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>

#include "cli.h"

static int is_idle_unsettled(const gusgu_stream_info *si) { return si->state == GUSGU_STREAM_IDLE && si->settle_left_ms > 0; }

/* The latest stream check: the helper starts with {unknown, "none", "not checked yet"}. */
static void stream_view(const gusgu_dev *d, gusgu_stream_info *si) {
    memset(si, 0, sizeof *si);
    if (d) gusgu_stream_last(d, si);
    if (!d || !si->checked) {
        memset(si, 0, sizeof *si);
        si->state = GUSGU_STREAM_UNKNOWN;
        snprintf(si->source, sizeof si->source, "none");
        snprintf(si->why, sizeof si->why, "not checked yet");
        si->settle_left_ms = -1;
    }
}

void emit_stream(const gusgu_dev *d) {
    gusgu_stream_info si;
    stream_view(d, &si);
    jb(",\"stream\":{\"state\":\"%s\",\"source\":", gusgu_stream_state_name(si.state));
    jstr(si.source);
    jb(",\"why\":");
    jstr(si.why);
    jb(",\"checked\":");
    if (si.checked) jstr(si.checked_ts); else jb("null");
    if (si.settle_left_ms < 0) jb(",\"settle_left_ms\":null"); else jb(",\"settle_left_ms\":%.0f", si.settle_left_ms);
    jb("}");
}

void emit_device(const gusgu_dev *d) {
    const gusgu_device_info *di = d ? gusgu_device(d) : NULL;
    jb(",\"device\":{\"sim\":%s,\"session_id\":", di && di->sim ? "true" : "false");
    if (!di || di->session_id < 0) jb("null"); else jb("%lld", di->session_id);
    jb(",\"location_id\":");
    if (!di || di->location_id < 0) jb("null"); else jb("\"0x%08llx\"", di->location_id);
    jb("}");
}

static void emit_fail(const char *key, const gusgu_req_fail *f, const gusgu_dev *d) {
    if (!f->set) return;
    jb(",\"%s\":{\"kind\":\"%s\",\"step\":", key, f->kind);
    jstr(f->step);
    jb(",\"req\":");
    jstr(f->req);
    jb(",\"req_no\":%ld,\"ioreturn\":\"0x%08x\",\"ms\":%.1f", f->no, (unsigned)f->os_status, f->ms);
    if (!strcmp(f->kind, "slow"))
        jb(",\"limit_ms\":%.0f,\"completed\":true,\"backoff_ms\":%.0f", d ? gusgu_slow_limit_ms(d) : (double)GUSGU_SLOW_LIMIT_MS,
           (double)GUSGU_SLOW_BACKOFF_MS);
    jb("}");
}

void emit_req(const gusgu_result *res, const gusgu_dev *d) {
    jb(",\"req\":{\"n\":%ld,\"slowest_ms\":%.2f,\"slowest\":", res->req.n, res->req.slowest_ms);
    jstr(res->req.slowest);
    jb("}");
    emit_fail("fail", &res->req.fail, d);
    emit_fail("off_fail", &res->req.off_fail, d);
    emit_fail("slow", &res->req.slow, d);
    /* new in 0.1 (absent when no request was resumed, so lines of a normal run are unchanged): USB runtime resume stats */
    if (res->req.resumed)
        jb(",\"resumed\":{\"n\":%ld,\"exempt\":%ld,\"max_ms\":%.1f,\"allow_ms\":%.0f}", res->req.resumed, res->req.resumed_exempt,
           res->req.resumed_max_ms, 1000.0);
}

void emit_regs_age(const gusgu_dev *d, int fresh) {
    gusgu_light_state last;
    double age = 0;
    jb(",\"regs_fresh\":%s,\"regs_ts\":", fresh ? "true" : "false");
    if (d && gusgu_last_state(d, &last, &age)) {
        jstr(last.ts);
        jb(",\"regs_age_ms\":%.0f", age);
    } else jb("null,\"regs_age_ms\":null");
}

static const char *channel_of(const gusgu_light_state *s) {
    const char *m = gusgu_mode_name(s->mode);
    return !strcmp(m, "unknown") ? "unknown" : !strcmp(m, "off") ? "off" : !strcmp(m, "both-on") ? "both" : !strncmp(m, "cold", 4) ? "cold" : "warm";
}

void emit_can(const gusgu_dev *d, const gusgu_light_state *s) {
    gusgu_stream_info si;
    stream_view(d, &si);
    int blocked = si.checked && (si.state != GUSGU_STREAM_IDLE || si.settle_left_ms > 0);
    jb(",\"can\":{");
    for (int i = 0; i < GUSGU_NCAN; i++) {
        jb("%s\"%s\":", i ? "," : "", gusgu_cmd_name((gusgu_cmd)i));
        if (blocked || !s) {
            char t[240];
            if (si.state == GUSGU_STREAM_IDLE && is_idle_unsettled(&si)) snprintf(t, sizeof t, "stream: camera settling after video (%.0f ms left)", si.settle_left_ms);
            else snprintf(t, sizeof t, "stream: %s", si.why);
            jstr(t);
            continue;
        }
        char why[300] = "";
        int r = gusgu_light_check(s, (gusgu_cmd)i, why, sizeof why);
        if (r == GUSGU_OK) jb("null"); else jstr(why);   /* a no-op carries its "already ..." text, as in the helper */
    }
    jb("}");
}

static void emit_state(const gusgu_light_state *s, int full) {
    size_t n = 0;
    jb(",\"regs\":{");
    if (full) {
        const uint16_t *r = gusgu_status_regs(&n);
        for (size_t i = 0; i < n && i < GUSGU_NSTATUS; i++) jb("%s\"%04x\":%u", i ? "," : "", r[i], s->v[i]);
    } else {
        const uint16_t *r = gusgu_duty_fresh_regs(&n);
        for (size_t i = 0; i < n; i++) jb("%s\"%04x\":%d", i ? "," : "", r[i], gusgu_light_reg(s, r[i]));
    }
    jb("},\"regs_full\":%s,\"mode\":", full ? "true" : "false");
    jstr(gusgu_mode_name(s->mode));
    jb(",\"channel\":");
    jstr(channel_of(s));
    jb(",\"rest\":%s,\"duty\":%u,\"block\":", s->rest ? "true" : "false", (unsigned)s->duty);
    jstr(gusgu_block_name(s->block));
    jb(",\"blocks\":{");
    for (int w = 0; w < 2; w++) {
        jb("%s\"%s\":{\"mode\":", w ? "," : "", w ? "warm" : "cold");
        jstr(gusgu_chan_mode_name(s->ch[w].mode));
        jb(",\"duty\":%u,\"block\":", (unsigned)s->ch[w].duty);
        jstr(gusgu_block_name(s->ch[w].block));
        jb("}");
    }
    jb("}");
}

/* The helper's jstate: emit_state + can. */
void emit_jstate(const gusgu_dev *d, const gusgu_light_state *s, int full) {
    if (!s->valid) return;
    emit_state(s, full);
    emit_can(d, s);
}

void emit_writes(const gusgu_result *res) {
    jb(",\"writes\":[");
    for (int i = 0; i < res->nwrites; i++) {
        const gusgu_write *w = &res->writes[i];
        jb("%s{\"reg\":\"%04x\",\"name\":", i ? "," : "", w->reg);
        jstr(w->name ? w->name : "");
        jb(",\"pre\":%d,\"new\":%d,\"rb\":", w->pre, w->nv);
        if (w->rb < 0) jb("null"); else jb("%d", w->rb);
        jb(",\"ok\":%s,\"sent\":%s,\"path\":\"%s\",\"set_ms\":%.2f,\"total_ms\":%.2f,\"at_ms\":%.1f", w->ok ? "true" : "false",
           w->sent ? "true" : "false", w->pinned ? "pinned" : "guarded", w->set_ms, w->total_ms, w->at_ms);
        if (w->error[0]) { jb(",\"error\":"); jstr(w->error); }
        jb("}");
    }
    jb("]");
}

void emit_info(const gusgu_dev *d) {
    const gusgu_device_info *di = gusgu_device(d);
    size_t n = 0;
    jb(",\"info\":{\"version\":\"%s\",\"impl\":\"%s\",\"sim\":%s,\"duty_min\":%d,\"duty_max\":%d,\"duty_rest\":%d,\"warm_dimming\":%s,\"watchdog_ms\":%.0f,\"can_cmds\":[",
       GUSGU_PROTOCOL, CLI_IMPL, di->sim ? "true" : "false", GUSGU_DUTY_MIN, GUSGU_DUTY_MAX, GUSGU_DUTY_REST, "true", gusgu_slow_limit_ms(d));
    for (int i = 0; i < GUSGU_NCAN; i++) jb("%s\"%s\"", i ? "," : "", gusgu_cmd_name((gusgu_cmd)i));
    jb("],\"table\":[");
    const gusgu_write_rule *t = gusgu_write_table(&n);
    for (size_t i = 0; i < n; i++) {
        const gusgu_write_rule *r = &t[i];
        jb("%s{\"reg\":\"%04x\",\"pre\":[%u,%u],\"new\":[%u,%u],\"name\":", i ? "," : "", r->reg, r->pre_lo, r->pre_hi, r->new_lo, r->new_hi);
        jstr(r->name);
        jb(",\"interlock\":\"%s\",\"pinned\":%s,\"init\":%s}",
           (r->flags & GUSGU_WF_COLD_ON) ? "warm off" : (r->flags & GUSGU_WF_WARM_ON) ? "cold off" : (r->flags & GUSGU_WF_INIT) ? "both off" : "",
           (r->flags & GUSGU_WF_PINNED_OK) ? "true" : "false", (r->flags & GUSGU_WF_INIT) ? "true" : "false");
    }
    jb("],\"stream_backend\":\"%s\",\"stream_policy\":", di->sim ? "sim" : di->stream_source);
    jstr("No camera request of any kind (XU3, XU4, IN or OUT) is sent while the video stream is running anywhere on the host or while that is unknown: "
         "the camera hung twice inside our register-address requests during a stream (docs/stream-hang.md).");
    jb(",\"status_regs\":[");
    const uint16_t *sr = gusgu_status_regs(&n);
    for (size_t i = 0; i < n; i++) jb("%s\"%04x\"", i ? "," : "", sr[i]);
    jb("],\"rest\":{");
    const gusgu_reg_value *rv = gusgu_rest_regs(&n);
    for (size_t i = 0; i < n; i++) jb("%s\"%04x\":%u", i ? "," : "", rv[i].reg, rv[i].val);
    jb("}}");
}

void emit_response(const gusgu_dev *d, long id, const char *name, const gusgu_result *res, double dur_ms, int has_info,
                   int exit_code) {
    jreset();
    if (id >= 0) jb("{\"id\":%ld,\"cmd\":", id); else jb("{\"cmd\":");
    jstr(name);
    jb(",\"ok\":%s,\"refused\":%s,\"error\":", res->ok ? "true" : "false", res->refused ? "true" : "false");
    if (res->error[0]) jstr(res->error); else jb("null");
    jb(",\"msg\":");
    jstr(res->msg);
    if (exit_code >= 0) jb(",\"exit\":%d", exit_code);
    jb(",\"ts\":");
    jstr(ts_now());
    jb(",\"dur_ms\":%.1f,\"off_ran\":%s,\"stream_abort\":%s,\"slow_abort\":%s,\"settle_wait_ms\":%.0f,\"init\":%s", dur_ms,
       res->off_ran ? "true" : "false", res->stream_abort ? "true" : "false", res->slow_abort ? "true" : "false", res->settle_wait_ms,
       d && gusgu_initialized(d) ? "true" : "false");
    if (res->off_gated) jb(",\"off_gated\":true");
    if (res->off_error[0] && (res->off_ran || res->off_gated)) { jb(",\"off_error\":"); jstr(res->off_error); }
    emit_stream(d);
    int fresh = res->state_kind != 0 && !res->gate;
    emit_regs_age(d, fresh);
    emit_req(res, d);
    emit_writes(res);
    gusgu_light_state last;
    if (fresh) emit_jstate(d, &res->state, res->state_kind == 1);
    else if (res->gate && d && gusgu_last_state(d, &last, NULL)) emit_jstate(d, &last, 1);
    else if (res->gate) jb(",\"regs\":null");
    if (res->has_ramp) {
        const gusgu_ramp_info *r = &res->ramp;
        jb(",\"ramp\":{\"result\":\"%s\",\"from\":%d,\"to\":%d,\"step\":%d,\"ms\":%d,\"n\":%d,\"sent\":%d,\"last\":", r->result ? r->result : "refused",
           r->from, r->to, r->step, r->ms, r->n, r->sent);
        if (r->last < 0) jb("null"); else jb("%d", r->last);
        jb(",\"set_med_ms\":%.2f,\"set_max_ms\":%.2f,\"late_max_ms\":%.2f,\"elapsed_ms\":%.1f}", r->set_med_ms, r->set_max_ms, r->late_max_ms,
           r->elapsed_ms);
    }
    if (has_info && d) emit_info(d);
    if (res->has_sample) {
        const gusgu_sample_info *sm = &res->sample;
        jb(",\"sample\":{\"result\":\"%s\",\"reg\":\"%04x\",\"n\":%d,\"ms\":%.1f,\"reselect\":%s,\"values\":{", sm->result ? sm->result : "refused", sm->reg,
           sm->n, sm->ms, sm->reselect ? "true" : "false");
        for (int v = 0, k = 0; v < 256; v++)
            if (sm->hist[v]) jb("%s\"%02x\":%u", k++ ? "," : "", v, sm->hist[v]);
        jb("},\"bit_frac\":[");
        for (int b = 0; b < 8; b++) jb("%s%.3f", b ? "," : "", sm->n ? (double)sm->bits[b] / sm->n : 0.0);
        jb("],\"bit3_seq\":\"");
        for (int i = 0; i < sm->n && i < (int)sizeof sm->seq; i++) jb("%c", (sm->seq[i] & 0x08) ? '1' : '0');
        jb("\"}");
    }
    jb("}");
    jemit();
}

const char *startup_reason(const gusgu_result *res) { return res && res->req.fail.set ? "usb-error" : "no-device"; }

void emit_exit_line(const gusgu_dev *d, const char *reason, const char *err, const gusgu_result *res) {
    static gusgu_result none;   /* zero: no requests */
    if (!res) res = &none;
    jreset();
    jb("{\"event\":\"exit\",\"reason\":\"%s\",\"off_ok\":false,\"sel2_restored\":false,\"light_left_as_is\":true,\"off_skipped\":null,\"init\":false,\"ts\":", reason);
    jstr(ts_now());
    jb(",\"error\":");
    jstr(err);
    emit_stream(d);
    emit_req(res, d);
    emit_device(d);
    jb("}");
    jemit();
}

void emit_progress(const gusgu_dev *d, long id, const gusgu_progress *p) {
    jreset();
    if (id >= 0) jb("{\"id\":%ld,\"event\":\"progress\"", id); else jb("{\"event\":\"progress\"");
    jb(",\"duty\":%d,\"step\":%d,\"of\":%d,\"t_ms\":%.1f", p->duty, p->step, p->of, p->t_ms);
    emit_stream(d);
    jb("}");
    jemit();
}
