/* camera.c - the standard camera controls (UVC Camera Terminal unit 1 / Processing Unit unit 2) of the public API.
 *
 * A thin module: every request goes through gusgu__request() (policy check, stream gate, accounting), exactly like the
 * light's. The gate applies to these requests unless the handle was opened with GUSGU_OPEN_CAMERA_UNGATED (the core
 * decides; nothing here bypasses it). Values are little endian, signed or unsigned by the control's table row
 * (src/policy.c, from docs/g910-reference.md).
 *
 * Not available on the "linux" backend (V4L2 owns these controls there; uvcvideo has no raw path for units 1/2 in this
 * library) and not with GUSGU_OPEN_MONITOR (no request can be sent): GUSGU_E_UNSUPPORTED.
 */
#include <string.h>
#include "internal.h"

#define STALL_RC ((int)0xe000404f)   /* kIOUSBPipeStalled: the camera answered "no" (MIN/MAX of some controls) */

static const gusgu_cam_desc *cam_check(gusgu_dev *d, gusgu_cam_ctrl c, int *err) {
    const gusgu_cam_desc *desc = gusgu_cam_describe(c);
    if (!d || !desc) { *err = GUSGU_E_INVALID; return NULL; }
    if ((gusgu_flags(d) & GUSGU_OPEN_MONITOR) || strcmp(gusgu_device(d)->backend, "linux") == 0) { *err = GUSGU_E_UNSUPPORTED; return NULL; }
    *err = GUSGU_OK;
    return desc;
}

static int32_t decode(const uint8_t *b, uint8_t len, int is_signed) {
    uint32_t v = 0;
    for (unsigned i = 0; i < len && i < 4; i++) v |= (uint32_t)b[i] << (8 * i);
    if (is_signed && len < 4 && (v & (1u << (8 * len - 1)))) v |= ~0u << (8 * len);
    return (int32_t)v;
}

static void encode(uint8_t *b, uint8_t len, int32_t val) {
    for (unsigned i = 0; i < len && i < 4; i++) b[i] = (uint8_t)((uint32_t)val >> (8 * i));
}

/* Can val be carried in the control's wire length? (4-byte unsigned controls are limited to int32's non-negative part.) */
static int representable(const gusgu_cam_desc *d, int32_t val) {
    if (d->len >= 4) return d->is_signed || val >= 0;
    int bits = 8 * d->len;
    int64_t lo = d->is_signed ? -((int64_t)1 << (bits - 1)) : 0;
    int64_t hi = d->is_signed ? ((int64_t)1 << (bits - 1)) - 1 : ((int64_t)1 << bits) - 1;
    return val >= lo && val <= hi;
}

/* One IN query. Returns the gusgu__request() status; *val is set on success. */
static int query(gusgu_dev *dev, const gusgu_cam_desc *d, uint8_t req, int32_t *val) {
    uint8_t buf[4] = {0, 0, 0, 0};
    int rc = gusgu__request(dev, d->unit, d->selector, req, buf, d->len);
    if (rc == 0) *val = decode(buf, d->len, d->is_signed);
    return rc;
}

int gusgu_cam_get(gusgu_dev *dev, gusgu_cam_ctrl c, int32_t *val) {
    int err;
    const gusgu_cam_desc *d = cam_check(dev, c, &err);
    if (!d) return err;
    if (!val) return GUSGU_E_INVALID;
    gusgu__call_begin(dev, "cam-get");
    gusgu__settle_wait(dev, NULL, 1);
    int32_t v = 0;
    int rc = query(dev, d, GUSGU__GET_CUR, &v);
    if (rc) return gusgu__map_rc(dev, rc);
    *val = v;
    return GUSGU_OK;
}

int gusgu_cam_set(gusgu_dev *dev, gusgu_cam_ctrl c, int32_t val) {
    int err;
    const gusgu_cam_desc *d = cam_check(dev, c, &err);
    if (!d) return err;
    if (!d->settable) return GUSGU_E_UNSUPPORTED;
    if (!representable(d, val)) return GUSGU_E_INVALID;
    gusgu__call_begin(dev, "cam-set");
    gusgu__settle_wait(dev, NULL, 1);
    /* Check against the camera's own MIN/MAX where it answers them; where it stalls (AE mode, auto focus, auto white
     * balance) there is no range to check and the camera judges the value itself. Any other failure stops here. */
    static const uint8_t which[2] = {GUSGU__GET_MIN, GUSGU__GET_MAX};
    for (int i = 0; i < 2; i++) {
        int32_t lim = 0;
        int rc = query(dev, d, which[i], &lim);
        if (rc == STALL_RC) continue;
        if (rc) return gusgu__map_rc(dev, rc);
        if (i == 0 ? val < lim : val > lim) return GUSGU_E_INVALID;
    }
    uint8_t buf[4] = {0, 0, 0, 0};
    encode(buf, d->len, val);
    int rc = gusgu__request(dev, d->unit, d->selector, GUSGU__SET_CUR, buf, d->len);
    return rc ? gusgu__map_rc(dev, rc) : GUSGU_OK;
}

int gusgu_cam_range_get(gusgu_dev *dev, gusgu_cam_ctrl c, gusgu_cam_range *out) {
    int err;
    const gusgu_cam_desc *d = cam_check(dev, c, &err);
    if (!d) return err;
    if (!out) return GUSGU_E_INVALID;
    memset(out, 0, sizeof *out);
    gusgu__call_begin(dev, "cam-range");
    gusgu__settle_wait(dev, NULL, 1);
    struct { uint8_t req; int *has; int32_t *dst; } q[4] = {
        {GUSGU__GET_MIN, &out->has_min, &out->min}, {GUSGU__GET_MAX, &out->has_max, &out->max},
        {GUSGU__GET_RES, &out->has_res, &out->res}, {GUSGU__GET_DEF, &out->has_def, &out->def}};
    for (int i = 0; i < 4; i++) {
        int rc = query(dev, d, q[i].req, q[i].dst);
        if (rc == STALL_RC) continue;
        if (rc) return gusgu__map_rc(dev, rc);
        *q[i].has = 1;
    }
    uint8_t info = 0;
    int rc = gusgu__request(dev, d->unit, d->selector, GUSGU__GET_INFO, &info, 1);
    if (rc == 0) { out->has_info = 1; out->info = info; }
    else if (rc != STALL_RC) return gusgu__map_rc(dev, rc);
    return GUSGU_OK;
}
