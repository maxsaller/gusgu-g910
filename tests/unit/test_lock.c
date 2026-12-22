/* test_lock.c - the device lock's path and open (src/core.c: gusgu__linux_lock_path, gusgu__lock_open). Linux's default
 * is one fixed file for every process of the host (/run/lock/gusgu-g910-xu4.lock, fallback /tmp/...), so that a system
 * service and an SSH session exclude each other; GUSGU_LOCK overrides it. The path choice is a plain function, tested
 * on every platform with temporary directories. No device access. Exit 0 = pass. */
#define _DEFAULT_SOURCE            /* glibc: flock(); (no _POSIX_C_SOURCE: macOS would hide flock) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include "internal.h"

static long n_checks, n_fail;
#define CHECK(cond, ...) do { n_checks++; if (!(cond)) { n_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    char base[512], dir[600], ro[600], file[700], out[1024], want[1024];
    const char *t = getenv("TMPDIR");
    snprintf(base, sizeof base, "%s/gusgu-test-lock-%d", (t && *t) ? t : "/tmp", (int)getpid());
    snprintf(dir, sizeof dir, "%s/runlock", base);
    snprintf(ro, sizeof ro, "%s/readonly", base);
    CHECK(mkdir(base, 0700) == 0 && mkdir(dir, 01777) == 0 && mkdir(ro, 0555) == 0, "temp dirs (%s)", strerror(errno));
    chmod(dir, 01777);   /* (umask) */

    /* ---- path choice ---- */
    int r = gusgu__linux_lock_path(out, sizeof out, dir);
    snprintf(want, sizeof want, "%s/gusgu-g910-xu4.lock", dir);
    CHECK(r == 0 && !strcmp(out, want), "writable lock dir: %s (r %d)", out, r);
    r = gusgu__linux_lock_path(out, sizeof out, "/nonexistent-gusgu-dir");
    CHECK(r == 1 && !strcmp(out, "/tmp/gusgu-g910-xu4.lock"), "missing lock dir: fallback %s (r %d)", out, r);
    snprintf(file, sizeof file, "%s/plainfile", base);
    int fd0 = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd0 >= 0) close(fd0);
    r = gusgu__linux_lock_path(out, sizeof out, file);
    CHECK(r == 1 && !strcmp(out, "/tmp/gusgu-g910-xu4.lock"), "lock 'dir' is a file: fallback (r %d)", r);
    if (geteuid() != 0) {   /* root may write anywhere: the read-only case is meaningless then */
        r = gusgu__linux_lock_path(out, sizeof out, ro);
        CHECK(r == 1 && !strcmp(out, "/tmp/gusgu-g910-xu4.lock"), "read-only lock dir: fallback (r %d)", r);
    }
    r = gusgu__linux_lock_path(out, sizeof out, "");
    CHECK(r == 1, "empty lock dir: fallback (r %d)", r);
    r = gusgu__linux_lock_path(out, sizeof out, NULL);
    CHECK(r == 1, "NULL lock dir: fallback (r %d)", r);
    CHECK(!strcmp(GUSGU__LINUX_LOCK_DIR, "/run/lock"), "the Linux default directory is /run/lock (%s)", GUSGU__LINUX_LOCK_DIR);

    /* ---- open: create, exclusion between two opens, a read-only lock file still locks ---- */
    snprintf(file, sizeof file, "%s/gusgu-g910-xu4.lock", dir);
    unlink(file);
    mode_t um = umask(0); umask(um);
    int a = gusgu__lock_open(file);
    struct stat sb;
    CHECK(a >= 0 && stat(file, &sb) == 0 && (sb.st_mode & 0777) == (0644 & ~um), "created 0644 minus umask (mode %o)", (unsigned)(sb.st_mode & 0777));
    int b = gusgu__lock_open(file);
    CHECK(b >= 0, "second open of the existing file");
    CHECK(a >= 0 && flock(a, LOCK_EX | LOCK_NB) == 0, "first flock");
    CHECK(b >= 0 && flock(b, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK, "second flock on another open of the same path: EWOULDBLOCK");
    if (a >= 0) close(a);
    CHECK(b >= 0 && flock(b, LOCK_EX | LOCK_NB) == 0, "after the first is closed the second gets the lock");
    if (b >= 0) close(b);
    if (geteuid() != 0) {   /* a lock file this user may not write (e.g. created by another user): opened read-only, still locks */
        chmod(file, 0444);
        int c = gusgu__lock_open(file);
        int fl = c >= 0 ? fcntl(c, F_GETFL) : -1;
        CHECK(c >= 0 && (fl & O_ACCMODE) == O_RDONLY, "read-only lock file: opened read-only (fd %d, flags %x)", c, fl);
        int d = gusgu__lock_open(file);
        CHECK(c >= 0 && flock(c, LOCK_EX | LOCK_NB) == 0, "read-only fd: flock works");
        CHECK(d >= 0 && flock(d, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK, "read-only: the second open is excluded");
        if (c >= 0) close(c);
        if (d >= 0) close(d);
        chmod(file, 0644);
    }
    snprintf(out, sizeof out, "%s/missing-dir/x.lock", base);
    CHECK(gusgu__lock_open(out) < 0 && errno == ENOENT, "a lock file in a missing directory: -1 ENOENT");

    unlink(file);
    snprintf(out, sizeof out, "%s/plainfile", base); unlink(out);
    rmdir(dir); rmdir(ro); rmdir(base);
    printf("test_lock: %ld checks, %ld failed\n", n_checks, n_fail);
    if (n_fail) { printf("test_lock: FAIL\n"); return 1; }
    printf("test_lock: PASS\n");
    return 0;
}
