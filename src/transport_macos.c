/* transport_macos.c - macOS backend: IOKit control requests on the UNOPENED VideoControl interface 0, and the stream
 * state from the IORegistry first, CoreMediaIO second.
 *
 * Port of the prototype helper iokit_uvc.c (open_device, close_device, ioreg_location_id, dev_request's ControlRequestTO call,
 * req()) and the prototype stream_state_macos.c . This backend has NOT run on the real camera yet: it is
 * compile-checked and reviewed against the prototype, whose light control was confirmed on the camera.
 *
 * Requests: IOUSBInterfaceInterface942::ControlRequestTO(intf, 0, &req) on the interface service of 1bcf:2cb4
 * bInterfaceNumber 0. The interface is never opened: no USBInterfaceOpen, no Seize. bmRequestType = class | interface,
 * IN for the GET_* codes (0x81..0x87), OUT for SET_CUR (0x01); wValue = selector << 8; wIndex = unit << 8 | 0 (interface
 * 0); noDataTimeout = completionTimeout = req->timeout_ms. Nothing is sent at open (no probe, no GET_LEN).
 *
 * Stream state (never a USB request): 1. the IORegistry node of the VideoStreaming interface (bInterfaceNumber 1) and
 * its bAlternateSetting. Non-zero = running, decided, and CoreMediaIO is NOT touched at all (a CMIO client connect makes
 * macOS's UVCAssistant send Camera-Terminal GET_CUR requests to the camera). 2. Only when the registry reads 0, or
 * cannot be read, CoreMediaIO's kCMIODevicePropertyDeviceIsRunningSomewhere of the camera's CMIO device is asked. Fail
 * closed: any error, no match, an ambiguous match or an unexpected value -> unknown. CMIO is first touched by the first
 * such query, never at open (the "connection" is the process's implicit CMIO client; its device matching strings live in
 * the open state). The device list is re-read on every CMIO query, so a replug never reads a stale object.
 *
 * MONITOR: registry lookups only (location / session id); no plug-in interface is created, request() is never called.
 * Unlike the helper, a MONITOR open does not fail when the camera is not in the registry: the stream query then reports
 * unknown (fail closed) and the CMIO ModelUID fallback applies.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/usb/USB.h>
#include <CoreMediaIO/CMIOHardware.h>
#include "internal.h"

#define VID 0x1bcf
#define PID 0x2cb4

typedef struct mac {
    gusgu_log_fn log; void *log_ctx;
    int monitor;
    IOCFPlugInInterface **plug;            /* non-monitor only */
    IOUSBInterfaceInterface942 **intf;     /* the unopened VideoControl interface 0 (non-monitor only) */
    io_service_t svc;                      /* its registry entry */
    long long loc, session;                /* IORegistry locationID / sessionID of the USB device, -1 unknown */
    char uid[64];                          /* CMIO DeviceUID "0x<loc><vid><pid>", "" if loc unknown */
    char model[64];                        /* CMIO ModelUID fragment "VendorID_7119 ProductID_11444" */
} mac;

#define LOG(s, ...) gusgu__logf((s)->log, (s)->log_ctx, __VA_ARGS__)

/* A matching dictionary for an IOUSBHost class with idVendor/idProduct (+ bInterfaceNumber if ifn >= 0). Consumed by the
 * IOService call it is given to. */
static CFMutableDictionaryRef match_dict(const char *cls, int ifn) {
    SInt32 vid = VID, pid = PID, n = ifn;
    CFMutableDictionaryRef m = IOServiceMatching(cls);
    CFNumberRef cv = CFNumberCreate(NULL, kCFNumberSInt32Type, &vid);
    CFNumberRef cp = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
    CFMutableDictionaryRef pm = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(pm, CFSTR("idVendor"), cv);
    CFDictionarySetValue(pm, CFSTR("idProduct"), cp);
    CFRelease(cv); CFRelease(cp);
    if (ifn >= 0) {
        CFNumberRef ci = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);
        CFDictionarySetValue(pm, CFSTR("bInterfaceNumber"), ci);
        CFRelease(ci);
    }
    CFDictionarySetValue(m, CFSTR("IOPropertyMatch"), pm);
    CFRelease(pm);
    return m;
}

static long long reg_number(io_registry_entry_t e, CFStringRef key, long long dflt) {
    long long v = dflt;
    CFTypeRef p = IORegistryEntryCreateCFProperty(e, key, kCFAllocatorDefault, 0);
    if (p) { if (CFGetTypeID(p) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)p, kCFNumberLongLongType, &v); CFRelease(p); }
    return v;
}

/* locationID and sessionID of the camera's IOUSBHostDevice node: a registry property lookup, not an open. */
static void ioreg_device_ids(long long *loc, long long *session) {
    *loc = -1; *session = -1;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match_dict("IOUSBHostDevice", -1));   /* consumes the dict */
    if (!svc) return;
    *loc = reg_number(svc, CFSTR("locationID"), -1);
    *session = reg_number(svc, CFSTR("sessionID"), -1);
    IOObjectRelease(svc);
}

/* ---------------------------------------------------------------- open / close ---- */
static int mac_open(void **state, const gusgu_tp_env *env, gusgu_device_info *info, char *err, size_t errlen) {
    mac *s = calloc(1, sizeof *s);
    if (!s) { snprintf(err, errlen, "macos: out of memory"); return GUSGU_E_INTERNAL; }
    s->log = env->log; s->log_ctx = env->log_ctx;
    s->monitor = (env->flags & GUSGU_OPEN_MONITOR) != 0;
    ioreg_device_ids(&s->loc, &s->session);

    if (!s->monitor) {
        /* The unopened VideoControl interface 0 (helper open_device). */
        s->svc = IOServiceGetMatchingService(kIOMainPortDefault, match_dict("IOUSBHostInterface", 0));   /* consumes the dict */
        if (!s->svc) { snprintf(err, errlen, "G910 (1bcf:2cb4) VideoControl interface not found in the IORegistry"); free(s); return GUSGU_E_NOT_FOUND; }
        SInt32 score = 0;
        kern_return_t kr = IOCreatePlugInInterfaceForService(s->svc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &s->plug, &score);
        if (kr || !s->plug) {
            snprintf(err, errlen, "IOCreatePlugInInterfaceForService failed: 0x%08x", (unsigned)kr);
            IOObjectRelease(s->svc); free(s); return GUSGU_E_NOT_FOUND;
        }
        HRESULT hr = (*s->plug)->QueryInterface(s->plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID942), (LPVOID *)&s->intf);
        if (hr || !s->intf) {
            snprintf(err, errlen, "QueryInterface(IOUSBInterfaceInterface942) failed: 0x%08x", (unsigned)hr);
            IODestroyPlugInInterface(s->plug); IOObjectRelease(s->svc); free(s); return GUSGU_E_NOT_FOUND;
        }
        UInt8 num = 255;
        (*s->intf)->GetInterfaceNumber(s->intf, &num);   /* property read of the plug-in; no USB traffic */
        if (num != 0) {
            snprintf(err, errlen, "unexpected interface number %d (wanted 0, VideoControl)", num);
            (*s->intf)->Release(s->intf); IODestroyPlugInInterface(s->plug); IOObjectRelease(s->svc); free(s); return GUSGU_E_NOT_FOUND;
        }
    }
    LOG(s, "device sessionID %lld locationID 0x%08llx", s->session, s->loc);

    /* What the CMIO fallback matches on (strings only; CoreMediaIO is not touched here). */
    if (s->loc >= 0) snprintf(s->uid, sizeof s->uid, "0x%llx%04x%04x", s->loc, VID, PID);
    snprintf(s->model, sizeof s->model, "VendorID_%u ProductID_%u", (unsigned)VID, (unsigned)PID);
    LOG(s, "stream backend: IORegistry first, CoreMediaIO only after the registry shows alt 0; device location id %s",
        s->loc >= 0 ? "from the IORegistry" : "unknown (ModelUID fallback)");

    memset(info, 0, sizeof *info);
    snprintf(info->backend, sizeof info->backend, "macos");
    info->sim = 0; info->vid = VID; info->pid = PID;
    info->location_id = s->loc; info->session_id = s->session;
    snprintf(info->stream_source, sizeof info->stream_source, "ioreg+cmio");
    *state = s;
    return GUSGU_OK;
}

static void mac_close(void *st) {
    mac *s = st;
    if (!s) return;
    if (s->intf) (*s->intf)->Release(s->intf);
    if (s->plug) IODestroyPlugInInterface(s->plug);
    if (s->svc) IOObjectRelease(s->svc);
    free(s);
}

/* ---------------------------------------------------------------- request ---- */
static int mac_request(void *st, gusgu_tp_req *r) {
    mac *s = st;
    if (s->monitor || !s->intf) return (int)kIOReturnNotOpen;   /* MONITOR never sends */
    IOUSBDevRequestTO q;
    memset(&q, 0, sizeof q);
    int in = r->request != GUSGU__SET_CUR;
    q.bmRequestType = USBmakebmRequestType(in ? kUSBIn : kUSBOut, kUSBClass, kUSBInterface);
    q.bRequest = r->request;
    q.wValue = (UInt16)(r->selector << 8);
    q.wIndex = (UInt16)((r->unit << 8) | 0);        /* entity in the high byte, interface 0 in the low byte */
    q.wLength = r->len;
    q.pData = r->data;
    q.noDataTimeout = r->timeout_ms;
    q.completionTimeout = r->timeout_ms;
    int rc = (int)(*s->intf)->ControlRequestTO(s->intf, 0, &q);   /* pipe 0; the interface is never opened */
    /* kIOReturnNoDevice / kIOReturnNotAttached: the camera is gone or was re-enumerated (a stale handle answers at once,
     * 0.0 ms). The handle can never reach it again: the core marks it dead. Never set for a timeout / stall / not responding. */
    if (rc == (int)kIOReturnNoDevice || rc == (int)kIOReturnNotAttached) r->gone = 1;
    return rc;   /* r->resumed stays 0: macOS has no runtime-suspend view here */
}

/* ---------------------------------------------------------------- stream state ---- */
/* bAlternateSetting of the VideoStreaming interface node (bInterfaceNumber 1), by registry property read only.
 * Returns 1 = running (alt non-zero, in *alt), 0 = alt is 0, -1 = could not read (reason in why). */
static int ioreg_alt(const mac *s, int *alt, char *why, size_t n) {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match_dict("IOUSBHostInterface", 1), &it) != KERN_SUCCESS || !it) {
        snprintf(why, n, "ioreg: interface 1 lookup failed");
        return -1;
    }
    int found = 0, value = -1; io_service_t svc;
    while ((svc = IOIteratorNext(it))) {
        int ours = 1;
        if (s->loc >= 0) {   /* several cameras: keep the one whose parent device has our locationID */
            io_registry_entry_t parent = 0; ours = 0;
            if (IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent) == KERN_SUCCESS && parent) {
                ours = reg_number(parent, CFSTR("locationID"), -2) == s->loc;
                IOObjectRelease(parent);
            }
        }
        if (ours) {
            found++;
            long long v = reg_number(svc, CFSTR("bAlternateSetting"), -1);
            if (v >= 0) value = (int)v;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    if (found != 1) { snprintf(why, n, "ioreg: %d interface-1 nodes for the camera", found); return -1; }
    if (value < 0) { snprintf(why, n, "ioreg: interface 1 bAlternateSetting not readable"); return -1; }
    *alt = value;
    return value != 0;
}

static CMIOObjectPropertyAddress cmio_addr(UInt32 sel) {
    CMIOObjectPropertyAddress a = {sel, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
    return a;
}

static int cmio_string(CMIOObjectID o, UInt32 sel, char *out, size_t n) {
    CMIOObjectPropertyAddress a = cmio_addr(sel);
    UInt32 size = 0;
    if (CMIOObjectGetPropertyDataSize(o, &a, 0, NULL, &size) != 0 || size != sizeof(CFStringRef)) return -1;
    CFStringRef str = NULL; UInt32 used = 0;
    if (CMIOObjectGetPropertyData(o, &a, 0, NULL, size, &used, &str) != 0 || !str) return -1;
    int ok = CFStringGetCString(str, out, (CFIndex)n, kCFStringEncodingUTF8) ? 0 : -1;
    CFRelease(str);
    return ok;
}

/* THE ONE PLACE CoreMediaIO is touched; called only after the registry showed alt 0 or could not be read. */
static void cmio_query(const mac *s, gusgu_stream_info *o, const char *pre) {
#define FILL(st, ...) do { char t_[160]; o->state = (st); snprintf(t_, sizeof t_, __VA_ARGS__); snprintf(o->why, sizeof o->why, "%s%s", pre, t_); return; } while (0)
    CMIOObjectPropertyAddress la = cmio_addr(kCMIOHardwarePropertyDevices);
    UInt32 size = 0;
    OSStatus st = CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &la, 0, NULL, &size);
    if (st != 0) FILL(GUSGU_STREAM_UNKNOWN, "cmio: device list size failed (OSStatus %d)", (int)st);
    UInt32 count = size / sizeof(CMIOObjectID);
    if (count == 0) FILL(GUSGU_STREAM_UNKNOWN, "cmio: device not found (no CMIO devices)");
    CMIOObjectID *ids = malloc(size);
    if (!ids) FILL(GUSGU_STREAM_UNKNOWN, "cmio: out of memory");
    UInt32 used = 0;
    st = CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &la, 0, NULL, size, &used, ids);
    if (st != 0) { free(ids); FILL(GUSGU_STREAM_UNKNOWN, "cmio: device list failed (OSStatus %d)", (int)st); }
    count = used / sizeof(CMIOObjectID);
    int by_uid = 0, by_model = 0; CMIOObjectID uid_dev = 0, model_dev = 0;
    for (UInt32 i = 0; i < count; i++) {
        char str[200];
        if (s->uid[0] && cmio_string(ids[i], kCMIODevicePropertyDeviceUID, str, sizeof str) == 0 && !strcasecmp(str, s->uid)) { by_uid++; uid_dev = ids[i]; }
        if (s->model[0] && cmio_string(ids[i], kCMIODevicePropertyModelUID, str, sizeof str) == 0 && strstr(str, s->model)) { by_model++; model_dev = ids[i]; }
    }
    free(ids);
    CMIOObjectID dev; const char *how;
    if (by_uid == 1) { dev = uid_dev; how = "DeviceUID"; }
    else if (by_uid > 1) FILL(GUSGU_STREAM_UNKNOWN, "cmio: %d devices have DeviceUID %s", by_uid, s->uid);
    else if (by_model == 1) { dev = model_dev; how = "ModelUID"; }
    else if (by_model > 1) FILL(GUSGU_STREAM_UNKNOWN, "cmio: %d devices match ModelUID %s", by_model, s->model);
    else FILL(GUSGU_STREAM_UNKNOWN, "cmio: device not found (%u CMIO devices; uid %s, model %s)", (unsigned)count, s->uid[0] ? s->uid : "?", s->model);
    CMIOObjectPropertyAddress ra = cmio_addr(kCMIODevicePropertyDeviceIsRunningSomewhere);
    UInt32 v = 0, vs = 0; used = 0;
    if (CMIOObjectGetPropertyDataSize(dev, &ra, 0, NULL, &vs) != 0 || vs != sizeof v) FILL(GUSGU_STREAM_UNKNOWN, "cmio: DeviceIsRunningSomewhere not readable (matched by %s)", how);
    st = CMIOObjectGetPropertyData(dev, &ra, 0, NULL, vs, &used, &v);
    if (st != 0 || used != sizeof v) FILL(GUSGU_STREAM_UNKNOWN, "cmio: DeviceIsRunningSomewhere read failed (OSStatus %d, matched by %s)", (int)st, how);
    if (v == 0) FILL(GUSGU_STREAM_IDLE, "cmio: DeviceIsRunningSomewhere=0 (matched by %s)", how);
    if (v == 1) FILL(GUSGU_STREAM_RUNNING, "cmio: DeviceIsRunningSomewhere=1 (matched by %s)", how);
    FILL(GUSGU_STREAM_UNKNOWN, "cmio: DeviceIsRunningSomewhere=%u (unexpected value)", (unsigned)v);
#undef FILL
}

static int mac_stream_query(void *st, gusgu_stream_info *out) {
    const mac *s = st;
    double t0 = gusgu__mono_ms();
    out->state = GUSGU_STREAM_UNKNOWN;
    out->why[0] = 0;
    char iowhy[100] = ""; int alt = 0;
    int io = ioreg_alt(s, &alt, iowhy, sizeof iowhy);   /* registry first, on every query */
    if (io == 1) {   /* the registry shows a stream: decided; CoreMediaIO is NOT touched */
        out->state = GUSGU_STREAM_RUNNING;
        snprintf(out->source, sizeof out->source, "ioreg");
        snprintf(out->why, sizeof out->why, "ioreg: interface 1 bAlternateSetting=%d", alt);
    } else {
        /* alt == 0 or the registry could not say: CMIO decides (and stays the authority for "idle"; fail closed there) */
        char pre[120];
        snprintf(out->source, sizeof out->source, "ioreg+cmio");
        snprintf(pre, sizeof pre, "%s; ", io == 0 ? "ioreg: interface 1 bAlternateSetting=0" : iowhy);
        cmio_query(s, out, pre);
    }
    out->query_ms = gusgu__mono_ms() - t0;
    return out->state;
}

const gusgu_transport_ops gusgu__tp_macos = {
    "macos", mac_open, mac_close, mac_request, mac_stream_query, NULL, NULL, NULL
};
