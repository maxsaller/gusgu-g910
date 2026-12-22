/* lin_selftest.c - native Linux self-test of src/transport_linux.c WITHOUT a camera and without opening any /dev node.
 * It #includes the backend, replaces ioctl() with a scripted mock, and points the backend at a fake sysfs tree in a
 * temporary directory. It checks: the stream-state parser (" 0" with a leading space, "11", garbage, vanished device,
 * no VideoStreaming interface), tp_req.resumed (runtime_status "active" / "suspended" / "resuming" / unreadable),
 * tp_req.gone (-ENODEV and -ESHUTDOWN only), the UVCIOC_CTRL_QUERY argument layout, and the unit filter.
 * Build and run on Linux: make linux-selftest. Never talks to a device.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <sys/stat.h>
#include "../../src/transport_linux.c"

static int g_checks, g_failed;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failed++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- scripted ioctl mock (replaces libc's ioctl for everything in this program) ---- */
static int g_next_errno;                 /* 0 = succeed */
static int g_ioctl_calls;
static struct uvc_xu_control_query g_last;
static unsigned long g_last_req;
int ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    g_ioctl_calls++;
    g_last_req = req;
    if (req == UVCIOC_CTRL_QUERY) g_last = *(struct uvc_xu_control_query *)arg;
    if (g_next_errno) { errno = g_next_errno; return -1; }
    return 0;
}

static char root[256];
static void put(const char *rel, const char *content) {   /* create/overwrite root/rel (parent dirs must exist) */
    char p[512]; snprintf(p, sizeof p, "%s/%s", root, rel);
    FILE *f = fopen(p, "w"); if (!f) { printf("cannot write %s\n", p); exit(2); }
    fputs(content, f); fclose(f);
}
static void mk(const char *rel) { char p[512]; snprintf(p, sizeof p, "%s/%s", root, rel); mkdir(p, 0755); }
static void rmtree(const char *p) { char c[PATH_MAX + 32]; snprintf(c, sizeof c, "rm -rf '%s'", p); if (system(c)) {} }

static int nlogs; static char lastlog[256];
static void logfn(void *ctx, const char *line) { nlogs++; snprintf(lastlog, sizeof lastlog, "%s", line); }

static int qstream(lin *s, gusgu_stream_info *o) { memset(o, 0, sizeof *o); return lin_stream_query(s, o); }

int main(void) {
    snprintf(root, sizeof root, "/tmp/lin_selftest.%d", (int)getpid());
    mkdir(root, 0755);
    mk("1-1.2"); mk("1-1.2/power"); mk("1-1.2/1-1.2:1.0"); mk("1-1.2/1-1.2:1.1"); mk("1-1.2/1-1.2:1.2");
    put("1-1.2/idVendor", "1bcf\n"); put("1-1.2/idProduct", "2cb4\n");
    put("1-1.2/power/runtime_status", "suspended\n");
    put("1-1.2/1-1.2:1.0/bInterfaceClass", "0e\n"); put("1-1.2/1-1.2:1.0/bInterfaceSubClass", "01\n");
    put("1-1.2/1-1.2:1.1/bInterfaceClass", "0e\n"); put("1-1.2/1-1.2:1.1/bInterfaceSubClass", "02\n");
    put("1-1.2/1-1.2:1.1/bAlternateSetting", " 0\n");                      /* what sysfs prints when idle */
    put("1-1.2/1-1.2:1.2/bInterfaceClass", "01\n"); put("1-1.2/1-1.2:1.2/bInterfaceSubClass", "02\n");   /* audio: ignored */
    put("1-1.2/1-1.2:1.2/bAlternateSetting", "5\n");

    lin s; memset(&s, 0, sizeof s);
    s.fd = 3; s.log = NULL; s.log_ctx = NULL;
    snprintf(s.usbdev, sizeof s.usbdev, "%s/1-1.2", root);
    gusgu_stream_info si;

    /* --- stream state --- */
    CHECK(qstream(&s, &si) == GUSGU_STREAM_IDLE, "' 0' must parse as idle, got %d (%s)", si.state, si.why);
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "11\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_RUNNING, "'11' must be running, got %d (%s)", si.state, si.why);
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "1\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_RUNNING, "'1' must be running");
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "garbage\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "garbage must be unknown, got %d", si.state);
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "empty must be unknown");
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "-1\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "negative must be unknown");
    put("1-1.2/1-1.2:1.1/bAlternateSetting", "0\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_IDLE, "'0' must be idle");
    { char p[512]; snprintf(p, sizeof p, "%s/1-1.2/1-1.2:1.1/bAlternateSetting", root); remove(p); }
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "missing bAlternateSetting must be unknown (fail closed)");
    put("1-1.2/1-1.2:1.1/bAlternateSetting", " 0\n");
    put("1-1.2/1-1.2:1.1/bInterfaceSubClass", "01\n");                   /* now no VideoStreaming interface at all */
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "no VideoStreaming interface must be unknown");
    put("1-1.2/1-1.2:1.1/bInterfaceSubClass", "02\n");
    CHECK(qstream(&s, &si) == GUSGU_STREAM_IDLE, "restored: idle");
    CHECK(!strcmp(si.source, "sysfs"), "source is sysfs");
    rmtree(s.usbdev);                                                    /* device vanished */
    CHECK(qstream(&s, &si) == GUSGU_STREAM_UNKNOWN, "vanished device must be unknown, got %d", si.state);

    /* rebuild for the request tests */
    mk("1-1.2"); mk("1-1.2/power");
    gusgu_tp_req r;
    memset(&r, 0, sizeof r);
    uint8_t buf[4] = {0xaa, 0xbb, 0, 0};
    r.unit = GUSGU__XU4; r.selector = 3; r.request = GUSGU__GET_LEN; r.len = 2; r.data = buf;

    /* --- resumed --- */
    s.log = logfn;
    CHECK(lin_request(&s, &r) == 0 && r.resumed == 0 && nlogs == 1, "unreadable runtime_status: ok, resumed 0, one log line (rc/resumed=%d nlogs=%d)", r.resumed, nlogs);
    memset(&r, 0, sizeof r); r.unit = GUSGU__XU4; r.selector = 3; r.request = GUSGU__GET_LEN; r.len = 2; r.data = buf;
    lin_request(&s, &r);
    CHECK(nlogs == 1, "the unreadable-runtime_status line is logged only once, nlogs=%d", nlogs);
    const char *st[][2] = {{"active\n", "0"}, {"suspended\n", "1"}, {"resuming\n", "1"}, {"suspending\n", "1"}, {"unsupported\n", "1"}};
    for (unsigned i = 0; i < sizeof st / sizeof st[0]; i++) {
        put("1-1.2/power/runtime_status", st[i][0]);
        memset(&r, 0, sizeof r); r.unit = GUSGU__XU4; r.selector = 3; r.request = GUSGU__GET_LEN; r.len = 2; r.data = buf;
        int rc = lin_request(&s, &r);
        CHECK(rc == 0 && r.resumed == atoi(st[i][1]) && r.gone == 0, "runtime_status %s: resumed=%d expected %s gone=%d", st[i][0], r.resumed, st[i][1], r.gone);
    }

    /* --- ioctl layout --- */
    put("1-1.2/power/runtime_status", "active\n");
    memset(&r, 0, sizeof r); r.unit = GUSGU__XU4; r.selector = 3; r.request = GUSGU__SET_CUR; r.len = 2; r.data = buf;
    g_ioctl_calls = 0;
    lin_request(&s, &r);
    CHECK(g_ioctl_calls == 1 && g_last_req == UVCIOC_CTRL_QUERY, "one UVCIOC_CTRL_QUERY ioctl per request (calls=%d)", g_ioctl_calls);
    CHECK(g_last.unit == 4 && g_last.selector == 3 && g_last.query == UVC_SET_CUR && g_last.size == 2 && g_last.data == buf,
          "query struct: unit %d sel %d query 0x%02x size %d", g_last.unit, g_last.selector, g_last.query, g_last.size);

    /* --- unit filter: nothing is sent for anything but XU4 --- */
    for (int u = 0; u < 256; u++) {
        if (u == GUSGU__XU4) continue;
        memset(&r, 0, sizeof r); r.unit = (uint8_t)u; r.selector = 3; r.request = GUSGU__GET_LEN; r.len = 2; r.data = buf;
        g_ioctl_calls = 0;
        int rc = lin_request(&s, &r);
        if (rc != -EOPNOTSUPP || g_ioctl_calls) { CHECK(0, "unit %d: rc %d, ioctl calls %d (want -EOPNOTSUPP and none)", u, rc, g_ioctl_calls); break; }
        g_checks++;
    }
    { lin m = s; m.fd = -1; memset(&r, 0, sizeof r); r.unit = GUSGU__XU4; g_ioctl_calls = 0;
      CHECK(lin_request(&m, &r) == -EBADF && !g_ioctl_calls, "monitor handle (fd -1) never sends"); }

    /* --- gone / errno mapping --- */
    struct { int err; int gone; } em[] = {
        {ENODEV, 1}, {ESHUTDOWN, 1},
        {ETIMEDOUT, 0}, {EPIPE, 0}, {EPROTO, 0}, {EILSEQ, 0}, {EIO, 0}, {EBUSY, 0}, {EACCES, 0}, {EREMOTE, 0}, {ERANGE, 0},
        {EINVAL, 0}, {ENOENT, 0}, {ENOBUFS, 0}, {EBADRQC, 0}, {EFAULT, 0}, {ENOTTY, 0}, {EINTR, 0}, {EOVERFLOW, 0},
    };
    for (unsigned i = 0; i < sizeof em / sizeof em[0]; i++) {
        memset(&r, 0, sizeof r); r.unit = GUSGU__XU4; r.selector = 2; r.request = GUSGU__GET_CUR; r.len = 1; r.data = buf;
        g_next_errno = em[i].err;
        int rc = lin_request(&s, &r);
        CHECK(rc == -em[i].err && r.gone == em[i].gone, "errno %d (%s): rc %d gone %d (want rc %d gone %d)", em[i].err, strerror(em[i].err), rc, r.gone, -em[i].err, em[i].gone);
    }
    g_next_errno = 0;

    rmtree(root);
    printf("lin_selftest: %d checks, %d failed\n", g_checks, g_failed);
    printf("lin_selftest: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed != 0;
}
