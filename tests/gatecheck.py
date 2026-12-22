"""tests/gatecheck.py: DUAL-TARGET PORT of lightlab/gatecheck.py (W4, round 15). Never edit lightlab/*.py.

  --target gusgu   (default) binary --bin (default build/gusgu); negative control --neg (default build/test/gusgu-nogate,
                   built by `make negative-control`, not by this script).
  --target helper  binary lightlab/bin/iokit_uvc; the original macOS prototype, NOT part of this repository (the option is kept
                   for reference and cannot run here).
SIMULATION ONLY on both targets: every process started here gets --sim.

TARGET-CONDITIONAL CHANGES (everything else is the original check, unchanged):
  T1 env names: all scenarios speak LIGHTLAB_* names; envname()/tr() map them for the gusgu target to GUSGU_SIM_*,
     GUSGU_LOCK, GUSGU_SLOW_LIMIT_MS (= LIGHTLAB_WATCHDOG_MS). One function (envname) builds every name.
  T2 one-shot `status`: gusgu prints the JSON line only with --json (ONESHOT_STATUS adds it).
  T3 exit codes per target (table RC): stream not idle 4 / 4; slow one-shot status 11 (helper) / 6 (gusgu).
  T4 static checks: the helper's source-text checks (iokit_uvc.c) are replaced for gusgu by checks on src/ (one transport
     request call site inside gusgu__request after the policy check, the 15-row write table in src/policy.c, no raw
     request in include/gusgu.h, GUSGU_TEST_NO_GATE only as a compile-time macro). Same count of checks is NOT promised.
  T5 negative control for gusgu: refuses (exit 1, stderr mentions NEGATIVE-CONTROL, case-insensitive) without --sim
     and for every command except serve/status even with --sim (contract); the modes tried are gusgu's.
  T6 FORBID audit (gusgu only, counted): every audit file of the whole run is scanned: no request to unit 3, and nothing but
     GET_LEN/GET_INFO to unit 4 selectors 9-13/15/22. (helper target: printed, not counted.)
  T7 DROPPED for gusgu (the SDK has no enumeration; listed again in the run's output header): see DROPPED_GUSGU below.
Defaults: --jobs 14, logs in build/test-logs (override with --log-dir).

Original description:
gatecheck: proves, in simulation only, that the lightlab helper (protocol lightlab-5) sends NO camera request while the
video stream is running or unknown (docs/stream-hang.md, policy B), nor while the camera is settling after video
(round 13: STREAM_SETTLE_MS), and that a slow request that completes ends only its command (round 13). Standard library
only. NEVER touches the camera: every helper run here is `--sim` (the helper refuses the negative-control build without
--sim).
Settle period: the round-12 scenarios run with LIGHTLAB_SIM_SETTLE_MS=0 (their flips and expectations predate the
settle, and thousands of helper starts would each wait 2 s); the `settle-*` and `slow-*` scenarios run with the real
2000 ms and check the settle against the audit's timestamps.

Usage:  uv run --no-project python tests/gatecheck.py [--target gusgu|helper] [--bin PATH] [--neg PATH] [--jobs N] [--quick]
                                                      [--only SUBSTR] [--log-dir DIR]
How it works: every scenario starts the helper with LIGHTLAB_SIM_STREAM=<file> (the stream state the OS would report),
LIGHTLAB_SIM_STREAM_AT=<deterministic flips> and LIGHTLAB_SIM_AUDIT=<file>. The EMULATED DEVICE appends one audit line per
request it receives, with the stream state read straight from the file at that moment (independent of the gate). The
rule: zero audit lines whose stream state is not "idle". Deterministic scenarios allow no exception. The asynchronous
scenarios (a python thread rewrites the file at random) can only be checked up to the residual window (the microseconds
between the gate's query and the request, which cannot be closed): an audit line whose gate saw "idle" at most 10 ms
earlier is counted as "race" and reported, everything else is a hard violation.
The negative control is a helper built with -DLIGHTLAB_TEST_NO_GATE=1 (gate removed, sim only, built into a temp directory
by this script, never installed): the same kinds of scenarios must then produce violations, which proves the audit has teeth.
Log: build/test-logs/gatecheck-<timestamp>-sim.jsonl
"""
import argparse
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
SRC = os.path.join(REPO, "prototype")   # --target helper only: the prototype sources, not part of this repository
RACE_US = 10000

TARGET = "gusgu"      # set in main()
RC = {"helper": {"stream_not_idle": 4, "slow": 11}, "gusgu": {"stream_not_idle": 4, "slow": 6}}   # T3, one table


def is_gusgu():
    return TARGET == "gusgu"


def rc_of(key):
    return RC[TARGET][key]


def envname(legacy):
    """The ONE place env names are built. `legacy` is a LIGHTLAB_* name; the helper keeps it, gusgu gets GUSGU_*."""
    if not is_gusgu():
        return legacy
    assert legacy.startswith("LIGHTLAB_"), legacy
    suffix = legacy[len("LIGHTLAB_"):]
    return "GUSGU_" + {"WATCHDOG_MS": "SLOW_LIMIT_MS"}.get(suffix, suffix)


def tr(d):
    return {envname(k): v for k, v in (d or {}).items()}


def clean_env():
    """os.environ without any LIGHTLAB_* / GUSGU_* variable."""
    return {k: v for k, v in os.environ.items() if not k.startswith(("LIGHTLAB_", "GUSGU_"))}


def oneshot_status():
    """Arguments of the one-shot status that prints the JSON line (T2)."""
    return ["status", "--sim"] + (["--json"] if is_gusgu() else [])


# T7: checks that exist only for the helper (enum-safe) and are dropped for gusgu: (scenario, count, what)
DROPPED_GUSGU = [
    ("enum-safe scenario", 12, "enum-safe --sim: forbidden-request audit (1), GET_LEN/GET_INFO still sent + sel 22 row skipped (1), audit clean (1); "
                               "--dry-run listing (2); blocked by running/error/missing (3); flip at request 1/7/100/250 (4)"),
    ("settle-r13", 1, "enum-safe --sim: first request >= 2000 ms after start"),
    ("negative-control", 4, "negative build refuses enum-safe / a / enum-unopened without --sim (3, replaced by gusgu's own modes); "
                            "enum-safe flip at request 100 -> violations (1)"),
]
FORBID = lambda unit, sel: unit == 3 or (unit == 4 and (9 <= sel <= 13 or sel in (15, 22)))
FORBID_STATE = {"scanned": {}, "requests": 0, "bad": []}
FORBID_LOCK = threading.Lock()


def forbid_scan(path, audit):
    """T6: remember every forbidden request of every audit file that is read (each line once)."""
    with FORBID_LOCK:
        done = FORBID_STATE["scanned"].get(path, 0)
        if len(audit) < done:
            done = 0
        for a in audit[done:]:
            FORBID_STATE["requests"] += 1
            if FORBID(a.get("unit"), a.get("sel")) and (a.get("unit") == 3 or a.get("req") not in ("GET_LEN", "GET_INFO")):
                FORBID_STATE["bad"].append((path, a))
        FORBID_STATE["scanned"][path] = len(audit)
CHECKS = []          # (name, ok, detail)
LOG = None
LOGLOCK = threading.Lock()


def log(**kw):
    with LOGLOCK:
        LOG.write(json.dumps({"t": time.strftime("%H:%M:%S"), **kw}) + "\n")
        LOG.flush()


def chk(out, name, ok, detail=""):
    out.append((name, bool(ok), detail))


# ---------------------------------------------------------------- helper process -------------------------------
class Stream:
    def __init__(self, path):
        self.path = path

    def set(self, state):
        if state == "missing":
            try:
                os.unlink(self.path)
            except FileNotFoundError:
                pass
            return
        tmp = self.path + ".w%d" % threading.get_ident()
        with open(tmp, "w") as f:
            f.write(state + "\n")
        os.replace(tmp, self.path)


class Helper:
    def __init__(self, binary, args, env):
        self.p = subprocess.Popen([binary] + args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, bufsize=1, env=env)
        self.lines, self.err, self.cv = [], [], threading.Condition()
        threading.Thread(target=self._rd, daemon=True).start()
        threading.Thread(target=self._re, daemon=True).start()
        self.nid = 0

    def _rd(self):
        for line in self.p.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                o = json.loads(line)
            except ValueError:
                o = {"nonjson": line}
            o["_t"] = time.time()
            with self.cv:
                self.lines.append(o)
                self.cv.notify_all()
        with self.cv:
            self.lines.append({"_eof": True, "_t": time.time()})
            self.cv.notify_all()

    def _re(self):
        for line in self.p.stderr:
            self.err.append(line.rstrip())

    def send(self, text):
        try:
            self.p.stdin.write(text + "\n")
            self.p.stdin.flush()
        except (BrokenPipeError, ValueError):
            pass

    def cmd(self, text):
        self.nid += 1
        self.send("%d %s" % (self.nid, text))
        return self.nid

    def wait(self, pred, timeout=90):
        end = time.time() + timeout
        with self.cv:
            while True:
                for o in self.lines:
                    if pred(o):
                        return o
                if time.time() > end:
                    return None
                self.cv.wait(0.05)

    def resp(self, i, timeout=90):
        return self.wait(lambda o: o.get("id") == i and "event" not in o, timeout)

    def finish(self, timeout=30):
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return None

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()


def base_env(wd, stream_path, audit=True, at=None, extra=None):
    env = clean_env()
    if stream_path:
        env[envname("LIGHTLAB_SIM_STREAM")] = stream_path
    if audit:
        env[envname("LIGHTLAB_SIM_AUDIT")] = os.path.join(wd, "audit.jsonl")
    env[envname("LIGHTLAB_SIM_DEVICE")] = os.path.join(wd, "device")
    env[envname("LIGHTLAB_LOCK")] = os.path.join(wd, "lock")
    env[envname("LIGHTLAB_SIM_SETTLE_MS")] = "0"     # round-12 scenarios; the settle scenarios pass the real value in `extra`
    if at:
        env[envname("LIGHTLAB_SIM_STREAM_AT")] = at
    if extra:
        env.update(tr(extra))
    return env


def read_audit(wd):
    path = os.path.join(wd, "audit.jsonl")
    out = []
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass
    forbid_scan(path, out)
    return out


def violations(audit):
    """(hard, race): audit lines with a stream state other than idle; a line the gate had seen idle <= RACE_US earlier
    is the modelled residual window ('race')."""
    hard = race = 0
    for a in audit:
        if a["stream"] != "idle":
            if a.get("gate") == "idle" and a.get("gate_age_us", 1e9) <= RACE_US:
                race += 1
            else:
                hard += 1
    return hard, race


def device_regs(wd):
    regs = {}
    try:
        with open(os.path.join(wd, "device")) as f:
            for line in f.read().splitlines()[1:]:
                a, v = line.split()
                regs[a] = int(v, 16)
    except OSError:
        pass
    return regs


class Result:
    pass


def run(binary, steps, state0="idle", at=None, extra=None, args=("serve", "--sim"), jobs_tag=""):
    """steps: ('cmd', text) wait for the response | ('acmd', text) no wait | ('wait', id) | ('flip', state) | ('sleep', s)
    | ('mark',) remember the audit line count | ('eof',) | ('sig', 'TERM'|'INT'|'HUP') | ('quit',)"""
    wd = tempfile.mkdtemp(prefix="gatecheck-")
    sp = os.path.join(wd, "stream")
    st = Stream(sp)
    if state0 != "unset":
        st.set(state0)
    env = base_env(wd, None if state0 == "unset" else sp, at=at, extra=extra)
    t_start = time.time() * 1000   # before the process exists: its first stream check (settle clock) is later
    h = Helper(binary, list(args), env)
    r = Result()
    r.wd, r.h, r.resp, r.marks, r.stream, r.flips, r.t_start = wd, h, {}, [], st, [], t_start
    r.ready = h.wait(lambda o: o.get("event") == "ready" or o.get("event") == "exit", 60)
    ended = False
    for s in steps:
        k = s[0]
        if k == "cmd":
            i = h.cmd(s[1])
            r.resp[i] = h.resp(i, 120)
        elif k == "acmd":
            r.resp[h.cmd(s[1])] = None
        elif k == "wait":
            r.resp[s[1]] = h.resp(s[1], 120)
        elif k == "flip":
            st.set(s[1])
            r.flips.append((time.time() * 1000, s[1]))
        elif k == "sleep":
            time.sleep(s[1])
        elif k == "mark":
            r.marks.append(len(read_audit(wd)))
        elif k == "sig":
            h.p.send_signal(getattr(signal, "SIG" + s[1]))
            ended = True
            break
        elif k in ("eof", "quit"):
            if k == "quit":
                i = h.cmd("quit")
                r.resp[i] = h.resp(i, 120)
            ended = True
            break
    r.rc = h.finish()
    for i, v in list(r.resp.items()):
        if v is None:
            r.resp[i] = h.resp(i, 1)
    r.exit = h.wait(lambda o: o.get("event") == "exit", 1)
    r.events = [o for o in h.lines if "event" in o]
    r.audit = read_audit(wd)
    r.hard, r.race = violations(r.audit)
    r.stderr = "\n".join(h.err)
    r.regs = device_regs(wd)
    return r


def cleanup(r):
    r.h.kill()
    shutil.rmtree(r.wd, ignore_errors=True)


def n_of(o):
    return (o.get("req") or {}).get("n", -1) if o else -1


# ---------------------------------------------------------------- scenarios ----------------------------------------
def scen_static_gusgu():
    """T4: the static checks for the library (the helper's source-text checks do not apply to src/)."""
    out = []
    srcdir = os.path.join(REPO, "src")
    files = {f: open(os.path.join(srcdir, f)).read() for f in sorted(os.listdir(srcdir)) if f.endswith((".c", ".h"))}
    call_re = re.compile(r"(?:->|\.)request\s*\(")
    sites = [(f, m.start()) for f, s in files.items() if f.endswith(".c") and not f.startswith("transport_") for m in call_re.finditer(s)]
    chk(out, "static: exactly one transport request call site in src/ (outside the backends src/transport_*.c)", len(sites) == 1, str([s[0] for s in sites]))
    core = files.get("core.c", "")
    fs = core.find("int gusgu__request(")
    fe = core.find("\n}\n", fs) if fs >= 0 else -1
    body = core[fs:fe] if fs >= 0 and fe > fs else ""
    in_body = bool(sites) and sites[0][0] == "core.c" and fs >= 0 and fs < sites[0][1] < fe
    chk(out, "static: that call is in src/core.c, inside gusgu__request()", in_body, "sites=%s fs=%d fe=%d" % (sites, fs, fe))
    pc = body.find("gusgu__policy_check")
    chk(out, "static: gusgu__request() runs gusgu__policy_check() before the transport call", in_body and 0 <= pc < sites[0][1] - fs)
    macro_lines = [(f, i + 1, l) for f in files for i, l in enumerate(files[f].splitlines()) if "GUSGU_TEST_NO_GATE" in l]
    cli_dir = os.path.join(REPO, "cli")
    if os.path.isdir(cli_dir):
        for f in sorted(os.listdir(cli_dir)):
            if f.endswith((".c", ".h")):
                macro_lines += [("cli/" + f, i + 1, l) for i, l in enumerate(open(os.path.join(cli_dir, f)).read().splitlines()) if "GUSGU_TEST_NO_GATE" in l]
    strip_str = lambda s: re.sub(r'"(?:[^"\\]|\\.)*"', '""', s)      # the macro's name inside a message text is not a use
    bad = [m for m in macro_lines if "GUSGU_TEST_NO_GATE" in strip_str(m[2]) and not (m[2].lstrip().startswith(("#", "/*", "*", "//")))]
    chk(out, "static: GUSGU_TEST_NO_GATE is only a compile-time macro (preprocessor lines/comments), never a runtime test", not bad, str(bad[:2]))
    allsrc = "\n".join(files.values())
    chk(out, "static: no getenv() of a gate switch anywhere in src/ (the gate has no runtime switch)",
        not re.search(r'getenv\s*\(\s*"[A-Z_]*(GATE|BLACKOUT|NO_STREAM)[A-Z_]*"', allsrc) and "WARM_DIMMING" not in allsrc)
    # the write table
    pol = files.get("policy.c", "")
    t0 = pol.find("WRITE_TABLE[] = {")
    t1 = pol.find("};", t0)
    rows = [re.sub(r"\s+", " ", l.strip()) for l in pol[t0:t1].splitlines()[1:] if l.strip().startswith("{")]
    expect = ['{0x2050, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_COLD_ON, "cold switch on"},', '{0x2050, 0x04, 0x04, 0x00, 0x00, 0x00, 0, "cold switch off"},',
              '{0x204c, 0x00, 0x00, 0x04, 0x04, 0x08, GUSGU_WF_WARM_ON, "warm switch on"},', '{0x204c, 0x04, 0x04, 0x00, 0x00, 0x08, 0, "warm switch off"},',
              '{0x204c, 0x0c, 0x0c, 0x08, 0x08, 0x08, 0, "warm switch off (clear bit 2 only)"},', '{0x2c83, 0x00, 0x00, 0x03, 0x03, 0x00, GUSGU_WF_COLD_ON, "cold mode PWM"},',
              '{0x2c83, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "cold mode full"},', '{0x2c80, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_COLD_ON, "cold PWM enable"},',
              '{0x2c80, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "cold PWM disable"},', '{0x2c8a, 0x01, 0x62, 0x01, 0x62, 0x00, GUSGU_WF_PINNED_OK, "cold duty"},',
              '{0x2c93, 0x00, 0x00, 0x03, 0x03, 0x00, GUSGU_WF_WARM_ON, "warm mode PWM"},', '{0x2c93, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "warm mode full"},',
              '{0x2c90, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_WARM_ON, "warm PWM enable"},', '{0x2c90, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "warm PWM disable"},',
              '{0x2c9a, 0x01, 0x62, 0x01, 0x62, 0x00, GUSGU_WF_PINNED_OK, "warm duty"},',
              # power-up init (user-approved 2026-12-20): exact 00 -> value, init-blocks only
              '{0x2c81, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: cold PWM block 0x2c81"},',
              '{0x2c84, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: cold PWM period"},',
              '{0x2c8a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: cold duty to rest"},',
              '{0x2c05, 0x00, 0x00, 0x01, 0x01, 0x00, GUSGU_WF_INIT, "init: PWM clock select"},',
              '{0x2c91, 0x00, 0x00, 0x04, 0x04, 0x00, GUSGU_WF_INIT, "init: warm PWM block 0x2c91"},',
              '{0x2c94, 0x00, 0x00, 0x63, 0x63, 0x00, GUSGU_WF_INIT, "init: warm PWM period"},',
              '{0x2c9a, 0x00, 0x00, 0x42, 0x42, 0x00, GUSGU_WF_INIT, "init: warm duty to rest"},']
    chk(out, "static: the WRITE_TABLE in src/policy.c has exactly the 22 approved rows (15 light + 7 init-blocks)", rows == expect, "%d rows" % len(rows))
    chk(out, "static: the policy check honours the init context (GUSGU_WF_INIT rows only inside init-blocks, and only they)",
        "!(r->flags & GUSGU_WF_INIT) != !init_active" in pol)
    hdr = open(os.path.join(REPO, "include", "gusgu.h")).read()
    raw = re.findall(r"\bgusgu_\w*(?:raw|request|xu\d?|ctrl_query|control_req)\w*\s*\(", hdr)
    chk(out, "static: include/gusgu.h declares no raw/request/XU function (no raw access in the public API)", not raw, str(raw[:3]))
    return out


def scen_static():
    if is_gusgu():
        return scen_static_gusgu()
    out = []
    src = open(os.path.join(SRC, "iokit_uvc.c")).read()
    calls = [m.start() for m in re.finditer(r"->ControlRequestTO\(", src)]
    chk(out, "static: exactly one ControlRequestTO call in the helper source", len(calls) == 1, "%d" % len(calls))
    fstart = src.index("static IOReturn dev_request(IOUSBDevRequestTO *r) {")
    fend = src.index("\n}\n", fstart)
    body = src[fstart:fend]
    chk(out, "static: that call is inside dev_request()", fstart < calls[0] < fend)
    chk(out, "static: dev_request() asks gate_open() before the transport call", "gate_open()" in body and body.index("gate_open()") < body.index("ControlRequestTO"))
    chk(out, "static: the emulated transport sim_request( is called only from dev_request()",
        len(re.findall(r"\bsim_request\(", src.replace("static IOReturn sim_request(IOUSBDevRequestTO *r) {", ""))) - len(re.findall(r"sim_request_inner|sim_request\(IOUSBDevRequestTO", src)) <= 1)
    callers = sorted(set(re.findall(r"dev_request\(&(\w+)\)", src)))
    chk(out, "static: dev_request() is called only with request structs built by req/set_pu_brightness/xu4_set_addr_sel/light_write", len(callers) >= 1, str(callers))
    chk(out, "static: STREAM_BLACKOUT is a compile-time constant (no getenv for it)", "#define STREAM_BLACKOUT 1" in src and "getenv(\"LIGHTLAB_STREAM" not in src)
    # the write table
    t0 = src.index("static const struct wrule WRITE_TABLE[] = {")
    t1 = src.index("enum { NWRULES", t0)
    rows = [re.sub(r"\s+", " ", l.strip()) for l in src[t0:t1].splitlines() if l.strip().startswith("{")]
    expect = ['{0x2050, 0x00, 0x00, 0x04, 0x04, 0x00, WF_COLD_ON, "cold switch on"},', '{0x2050, 0x04, 0x04, 0x00, 0x00, 0x00, 0, "cold switch off"},',
              '{0x204c, 0x00, 0x00, 0x04, 0x04, 0x08, WF_WARM_ON, "warm switch on"},', '{0x204c, 0x04, 0x04, 0x00, 0x00, 0x08, 0, "warm switch off"},',
              '{0x204c, 0x0c, 0x0c, 0x08, 0x08, 0x08, 0, "warm switch off (clear bit 2 only)"},', '{0x2c83, 0x00, 0x00, 0x03, 0x03, 0x00, WF_COLD_ON, "cold mode PWM"},',
              '{0x2c83, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "cold mode full"},', '{0x2c80, 0x00, 0x00, 0x01, 0x01, 0x00, WF_COLD_ON, "cold PWM enable"},',
              '{0x2c80, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "cold PWM disable"},', '{DUTY_REG, DUTY_MIN, DUTY_MAX, DUTY_MIN, DUTY_MAX, 0x00, WF_PINNED_OK, "cold duty"},']
    expect += ['{0x2c93, 0x00, 0x00, 0x03, 0x03, 0x00, WF_WARM_ON, "warm mode PWM"},', '{0x2c93, 0x03, 0x03, 0x00, 0x00, 0x00, 0, "warm mode full"},',
               '{0x2c90, 0x00, 0x00, 0x01, 0x01, 0x00, WF_WARM_ON, "warm PWM enable"},', '{0x2c90, 0x01, 0x01, 0x00, 0x00, 0x00, 0, "warm PWM disable"},',
               '{WDUTY_REG, DUTY_MIN, DUTY_MAX, DUTY_MIN, DUTY_MAX, 0x00, WF_PINNED_OK, "warm duty"},']
    chk(out, "static: the WRITE_TABLE has exactly the 15 approved rows (10 old + warm 2c93, 2c90, 2c9a) and no warm-dimming compile switch",
        rows == expect and "LIGHTLAB_WARM_DIMMING" not in src, "%d rows" % len(rows))
    chk(out, "static: WDUTY_REG is 0x2c9a", re.search(r"#define\s+WDUTY_REG\s+0x2c9a", src) is not None)
    return out


ALL_CMDS_IDLE = [("status", None), ("info", None), ("cold-on-dim 30", None), ("duty 40", None), ("duty-checked 41", None), ("duty-bracketed 42", None),
                 ("cold-bright", None), ("cold-pwm", None), ("ramp 30 40 200", "ramp"), ("sample 50", "sample"), ("stop", None), ("off", None),
                 ("cold-on-bright", None), ("off", None), ("warm-on", None), ("warm-off", None),
                 ("warm-on-dim 30", None), ("duty 40", None), ("duty-checked 41", None), ("duty-bracketed 42", None), ("ramp 42 48 200", "ramp"),
                 ("warm-bright", None), ("warm-pwm", None), ("warm-on-bright", None), ("warm-off", None), ("warm-on-dim 20", None), ("cold-on-dim 30", None),
                 ("warm-on-dim 25", None), ("off", None), ("sim-button-cycle", None)]


def scen_idle_regression(binary):
    out = []
    r = run(binary, [("cmd", c) for c, _ in ALL_CMDS_IDLE] + [("quit",)])
    chk(out, "idle: ready has init:true, stream idle", r.ready and r.ready.get("init") is True and r.ready["stream"]["state"] == "idle")
    for i, (c, kind) in enumerate(ALL_CMDS_IDLE, 1):
        o = r.resp.get(i)
        good = o and o.get("ok") is True and o.get("refused") is False and o.get("stream_abort") is False and o["stream"]["state"] == "idle"
        if kind == "ramp":
            good = good and o["ramp"]["result"] == "done"
        if kind == "sample":
            good = good and o["sample"]["result"] == "done"
        if o and c not in ("info", "duty 40"):
            good = good and o.get("regs_fresh") is True and o.get("regs_ts") is not None
        chk(out, "idle: `%s` works as before" % c, good, (o or {}).get("error") or (o or {}).get("msg") or "")
    chk(out, "idle: no `can` entry says stream", all("stream:" not in json.dumps(o.get("can", {})) for o in r.resp.values() if o))
    chk(out, "idle: quit -> exit 0, off_ok true, sel2_restored true, light_left_as_is false",
        r.rc == 0 and r.exit and r.exit["off_ok"] is True and r.exit["sel2_restored"] is True and r.exit["light_left_as_is"] is False, "rc=%s" % r.rc)
    chk(out, "idle: audit has requests and zero not-idle lines", len(r.audit) > 500 and r.hard + r.race == 0, "%d lines" % len(r.audit))
    cleanup(r)
    return out


def scen_info_policy(binary):
    out = []
    r = run(binary, [("cmd", "info")], state0="running")
    o = r.resp.get(1)
    chk(out, "info while running: ok, no device access, stream_policy + stream_backend present",
        o and o["ok"] and o["info"].get("stream_backend") == "sim" and "stream-hang" in o["info"].get("stream_policy", "") and n_of(o) == 0)
    cleanup(r)
    return out


BLOCKED_CMDS = ["status", "cold-on-dim 30", "cold-on-bright", "cold-bright", "cold-pwm", "duty 40", "duty-checked 40", "duty-bracketed 40", "warm-on", "warm-off",
                "warm-on-dim 30", "warm-on-bright", "warm-bright", "warm-pwm", "off", "ramp 30 40 200", "sample 20", "stop", "sim-button-cycle"]


def scen_startup_blocked(binary, variant):
    out = []
    state0 = {"running": "running", "error": "error", "missing": "missing", "garbage": "banana"}[variant]
    r = run(binary, [("cmd", c) for c in BLOCKED_CMDS] + [("cmd", "info"), ("mark",), ("flip", "idle"), ("cmd", "status"), ("cmd", "cold-on-dim 30"), ("cmd", "duty 33"), ("quit",)],
            state0=state0)
    rd = r.ready or {}
    tag = "startup %s: " % variant
    chk(out, tag + "ready init:false, regs null, mode unknown, sel2_orig null, every can 'stream: ...', msg",
        rd.get("init") is False and rd.get("regs") is None and rd.get("mode") == "unknown" and rd.get("sel2_orig") is None
        and all(str(v).startswith("stream:") for v in rd.get("can", {}).values()) and len(rd.get("can", {})) == 15
        and rd.get("msg") == "light state not read: video running or unknown" and rd["stream"]["state"] == ("running" if variant == "running" else "unknown"), str(rd.get("stream")))
    chk(out, tag + "startup sent nothing (req.n 0)", n_of(rd) == 0)
    for i, c in enumerate(BLOCKED_CMDS, 1):
        o = r.resp.get(i) or {}
        chk(out, tag + "`%s` refused before any request" % c,
            o.get("ok") is False and o.get("refused") is True and o.get("stream_abort") is False and n_of(o) == 0 and str(o.get("error", "")).startswith("stream:")
            and "no camera request sent" in o.get("error", "") and o.get("regs_fresh") is False and o.get("init") is False and "regs_ts" in o and "regs_age_ms" in o and o["stream"]["state"] != "idle",
            o.get("error"))
    chk(out, tag + "audit empty while blocked (zero requests reached the device)", r.marks and r.marks[0] == 0, str(r.marks))
    n = len(BLOCKED_CMDS) + 1
    o = r.resp.get(n + 1) or {}
    chk(out, tag + "deferred init after the flip: first command ok with init:true and fresh regs", o.get("ok") is True and o.get("init") is True and o.get("regs_fresh") is True and n_of(o) >= 44, str(o.get("error")))
    o = r.resp.get(n + 2) or {}
    chk(out, tag + "then normal operation (cold-on-dim ok)", o.get("ok") is True and o.get("mode") == "cold-pwm", str(o.get("error")))
    chk(out, tag + "zero not-idle audit lines overall", r.hard + r.race == 0)
    chk(out, tag + "exit 0 after the flip back", r.rc == 0 and r.exit and r.exit["off_ok"] is True, "rc=%s" % r.rc)
    cleanup(r)
    # shutdown without ever initialising
    r = run(binary, [("sleep", 0.2), ("eof",)], state0=state0)
    chk(out, tag + "EOF while blocked: exit 11, no off, nothing sent, light_left_as_is", r.rc == 11 and r.exit and r.exit["off_ok"] is None and r.exit["sel2_restored"] is None
        and r.exit["light_left_as_is"] is True and str(r.exit.get("off_skipped", "")).startswith("stream:") and len(r.audit) == 0, "rc=%s" % r.rc)
    cleanup(r)
    return out


def scen_shutdown_blocked(binary, kind):
    out = []
    steps = [("cmd", "cold-on-dim 30"), ("mark",), ("flip", "running")]
    steps += [("quit",)] if kind == "quit" else [("sig", kind)] if kind in ("TERM", "INT", "HUP") else [("eof",)]
    r = run(binary, steps)
    tag = "shutdown %s while running: " % kind
    chk(out, tag + "exit code 11, off_ok null, sel2_restored null, light_left_as_is true, off_skipped 'stream: ...'",
        r.rc == 11 and r.exit and r.exit["off_ok"] is None and r.exit["sel2_restored"] is None and r.exit["light_left_as_is"] is True
        and str(r.exit["off_skipped"]).startswith("stream:") and r.exit["stream"]["state"] == "running", "rc=%s exit=%s" % (r.rc, r.exit and r.exit.get("off_skipped")))
    chk(out, tag + "no request reached the device after the flip", len(r.audit) == r.marks[0] and r.hard + r.race == 0, "%s vs %s" % (len(r.audit), r.marks))
    chk(out, tag + "the light was left on (emulated device 0x2050 = 04, 0x2c80 = 01)", r.regs.get("2050") == 4 and r.regs.get("2c80") == 1, str(r.regs.get("2050")))
    cleanup(r)
    r = run(binary, [("cmd", "cold-on-dim 30")] + ([("quit",)] if kind == "quit" else [("sig", kind)] if kind in ("TERM", "INT", "HUP") else [("eof",)]))
    chk(out, "shutdown %s while idle: off + restore, exit 0, light off" % kind, r.rc == 0 and r.exit and r.exit["off_ok"] is True and r.exit["sel2_restored"] is True
        and r.regs.get("2050", 0) == 0 and r.regs.get("2c80", 0) == 0, "rc=%s" % r.rc)
    cleanup(r)
    return out


def baseline(binary, prep, target, state="idle", shutdown=False):
    r = run(binary, [("cmd", c) for c in prep] + ([("cmd", target)] if target else []) + ([] if not shutdown else [("eof",)]))
    n0 = n_of(r.ready)
    ns = [n_of(r.resp[i]) for i in sorted(r.resp)]
    sd = n_of(r.exit) if shutdown else 0
    ok = all(r.resp[i] and r.resp[i]["ok"] for i in r.resp)
    cleanup(r)
    return n0, ns, sd, ok


def sweep_one(binary, prep, target, j, n0, ns_prep, shutdown_mode=False, nt=0):
    out = []
    k = n0 + sum(ns_prep) + j
    steps = [("cmd", c) for c in prep]
    if not shutdown_mode:
        steps += [("cmd", target), ("cmd", "status"), ("mark",), ("flip", "idle"), ("cmd", "status"), ("eof",)]
    else:
        steps += [("eof",)]
    r = run(binary, steps, at="%d:running" % k)
    tag = "sweep %s%s after `%s` flip at request %d: " % ("shutdown " if shutdown_mode else "", target or "", ",".join(prep), j)
    if shutdown_mode:
        chk(out, tag + "exit 11, light_left_as_is/off_skipped reported, zero violations", r.rc == 11 and r.exit and r.exit["sel2_restored"] is None
            and str(r.exit.get("off_skipped", "")).startswith("stream:") and r.hard + r.race == 0, "rc=%s hard=%d race=%d" % (r.rc, r.hard, r.race))
        cleanup(r)
        return out
    i = len(prep) + 1
    o = r.resp.get(i) or {}
    want_refused = j == 1
    ok = (o.get("ok") is False and o.get("refused") is want_refused and o.get("stream_abort") is (not want_refused) and o.get("off_ran") is False
          and str(o.get("error", "")).startswith("stream:") and n_of(o) == j - 1 and o.get("regs_fresh") is False and o["stream"]["state"] == "running")
    # the status read after a command (32 registers = 64 requests since lightlab-5; 44 before) is part of the command:
    # a flip there leaves ramp/sample result "done"
    tail = j > nt - 64
    if "ramp" in o:
        ok = ok and o["ramp"]["result"] in (("stream", "done") if tail else ("stream",))
    if "sample" in o:
        ok = ok and o["sample"]["result"] in (("stream", "done") if tail else ("stream",))
    chk(out, tag + "target %s" % ("refused cleanly" if want_refused else "aborted (stream_abort, off_ran false)"), ok, "%s n=%s err=%s" % (target, n_of(o), o.get("error")))
    o2 = r.resp.get(i + 1) or {}
    chk(out, tag + "next command still refused, helper keeps serving", o2.get("refused") is True and n_of(o2) == 0)
    expect_lines = n0 + sum(ns_prep) + j - 1
    chk(out, tag + "exactly %d requests reached the device before the flip (none after)" % expect_lines, r.marks and r.marks[0] == expect_lines, str(r.marks))
    o3 = r.resp.get(i + 2) or {}
    chk(out, tag + "after the stream is gone: status ok (recovery)", o3.get("ok") is True, str(o3.get("error")))
    chk(out, tag + "zero not-idle audit lines; exit 0", r.hard + r.race == 0 and r.rc == 0, "hard=%d race=%d rc=%s" % (r.hard, r.race, r.rc))
    cleanup(r)
    return out


SWEEPS = [  # (label, prep, target, stride)
    ("status", [], "status", 1), ("cold-on-dim from off", [], "cold-on-dim 30", 1), ("off from cold-pwm", ["cold-on-dim 30"], "off", 1),
    ("warm-on from cold", ["cold-on-dim 30"], "warm-on", 1),
    ("cold-on-bright", [], "cold-on-bright", 5), ("cold-bright", ["cold-on-dim 30"], "cold-bright", 5), ("cold-pwm", ["cold-on-dim 30", "cold-bright"], "cold-pwm", 5),
    ("duty", ["cold-on-dim 30"], "duty 50", 4), ("duty-checked", ["cold-on-dim 30"], "duty-checked 50", 5), ("duty-bracketed", ["cold-on-dim 30"], "duty-bracketed 50", 5),
    ("warm-off", ["warm-on"], "warm-off", 5), ("warm-on from off", [], "warm-on", 5), ("cold-on-dim from warm", ["warm-on"], "cold-on-dim 30", 5),
    ("cold-on-dim from cold-pwm", ["cold-on-dim 30"], "cold-on-dim 45", 5), ("stop", [], "stop", 6), ("sim-button-cycle", [], "sim-button-cycle", 6),
    ("sample", [], "sample 20", 3), ("ramp", ["cold-on-dim 30"], "ramp 30 36 100", 3),
    # round 14: warm dimming, swept where the cold ones are
    ("warm-on-dim from off", [], "warm-on-dim 30", 1), ("off from warm-pwm", ["warm-on-dim 30"], "off", 1),
    ("warm-on-dim from cold-pwm", ["cold-on-dim 30"], "warm-on-dim 30", 1), ("cold-on-dim from warm-pwm", ["warm-on-dim 30"], "cold-on-dim 30", 5),
    ("warm-on-dim from warm-bright", ["warm-on-bright"], "warm-on-dim 30", 5), ("warm-on-dim from warm-pwm", ["warm-on-dim 30"], "warm-on-dim 45", 5),
    ("warm-on-bright from off", [], "warm-on-bright", 5), ("warm-on-bright from warm-pwm", ["warm-on-dim 30"], "warm-on-bright", 5),
    ("warm-on-bright from cold", ["cold-on-dim 30"], "warm-on-bright", 5),
    ("warm-bright", ["warm-on-dim 30"], "warm-bright", 5), ("warm-pwm", ["warm-on-dim 30", "warm-bright"], "warm-pwm", 5),
    ("warm duty", ["warm-on-dim 30"], "duty 50", 4), ("warm duty-checked", ["warm-on-dim 30"], "duty-checked 50", 5),
    ("warm duty-bracketed", ["warm-on-dim 30"], "duty-bracketed 50", 5), ("warm ramp", ["warm-on-dim 30"], "ramp 30 36 100", 3),
    ("warm-off from warm-pwm", ["warm-on-dim 30"], "warm-off", 5),
]


def scen_failures(binary):
    out = []
    n0, ns, _, _ = baseline(binary, [], "cold-on-dim 30")
    fail_at = n0 + 60
    # round 13: a request that does not complete within the USB timeout (1500 ms) is a failure like any other; a slow one
    # that completes is not (scen_slow)
    for label, extra in [("FAIL_AT", {"LIGHTLAB_SIM_FAIL_AT": str(fail_at)}), ("HANG_ON", {"LIGHTLAB_SIM_HANG_ON": "2c80:01:3"}),
                         ("USB timeout (SLOW_AT 2000 ms)", {"LIGHTLAB_SIM_SLOW_AT": "%d:2000" % fail_at})]:
        want_rc = 10
        # without a flip: the failure off runs as before
        r = run(binary, [("cmd", "cold-on-dim 30")], extra=extra)
        o = r.resp.get(1) or {}
        chk(out, "failure %s, no stream: failure off attempted (off_ran true), exit %d" % (label, want_rc), o.get("ok") is False and o.get("off_ran") is True and r.rc == want_rc
            and not o.get("off_gated"), "rc=%s err=%s" % (r.rc, o.get("error")))
        cleanup(r)
        # flip just before the failure off
        r = run(binary, [("cmd", "cold-on-dim 30")], extra=extra, at="f:running")
        o = r.resp.get(1) or {}
        chk(out, "failure %s + flip just before the failure off: failure off NOT sent (off_gated, off_ran false)" % label,
            o.get("ok") is False and o.get("off_ran") is False and o.get("off_gated") is True and r.rc == want_rc, "rc=%s err=%s off=%s" % (r.rc, o.get("error"), o.get("off_error")))
        chk(out, "failure %s + flip: exit line light_left_as_is true, off_ok null; failure exit code kept" % label,
            r.exit and r.exit["light_left_as_is"] is True and r.exit["off_ok"] is None and str(r.exit.get("off_skipped", "")).startswith("stream:"))
        chk(out, "failure %s + flip: zero not-idle audit lines" % label, r.hard + r.race == 0, "hard=%d" % r.hard)
        cleanup(r)
    # round 14: the same on the warm channel (failure off must restore the warm block too)
    nw, _, _, _ = baseline(binary, [], "warm-on-dim 30")
    r = run(binary, [("cmd", "warm-on-dim 30")], extra={"LIGHTLAB_SIM_FAIL_AT": str(nw + 40)})
    o = r.resp.get(1) or {}
    chk(out, "warm failure (FAIL_AT), no stream: failure off attempted, exit 10", o.get("ok") is False and o.get("off_ran") is True and r.rc == 10, "rc=%s err=%s" % (r.rc, o.get("error")))
    cleanup(r)
    r = run(binary, [("cmd", "warm-on-dim 30")], extra={"LIGHTLAB_SIM_FAIL_AT": str(nw + 40)}, at="f:running")
    o = r.resp.get(1) or {}
    chk(out, "warm failure + flip before the failure off: not sent (off_gated), zero not-idle lines",
        o.get("off_ran") is False and o.get("off_gated") is True and r.rc == 10 and r.hard + r.race == 0, "rc=%s" % r.rc)
    cleanup(r)
    return out


SETTLE = {"LIGHTLAB_SIM_SETTLE_MS": "2000"}   # the real value (STREAM_SETTLE_MS)


def in_settle(audit, flips, settle_ms=2000.0):
    """Audit lines that reached the device less than settle_ms after a flip back to idle (from anything else)."""
    bad, prev = [], "idle"
    idles = []
    for t, s in flips:
        if s == "idle" and prev != "idle":
            idles.append(t)
        prev = s
    for a in audit:
        for t in idles:
            if t <= a["t_ms"] + 1 < t + settle_ms - 5:   # 5 ms slack: integer-ms audit clock vs float flip time
                bad.append(a)
    return bad


def scen_slow(binary):
    """Round 13: a request that COMPLETES above the slow limit ends its command only (no failure off, no exit)."""
    out = []
    n0, ns, _, _ = baseline(binary, [], "cold-on-dim 30")
    k = n0 + 60
    r = run(binary, [("cmd", "cold-on-dim 30"), ("cmd", "status"), ("eof",)], extra={"LIGHTLAB_SIM_SLOW_AT": "%d:400" % k})
    o, o2 = r.resp.get(1) or {}, r.resp.get(2) or {}
    sl = o.get("slow") or {}
    chk(out, "slow (400 ms, completed) mid cold-on-dim: ok false, slow_abort, error 'slow: ', slow{completed, limit 200, backoff 1000}, no failure off, no fail",
        o.get("ok") is False and o.get("slow_abort") is True and o.get("stream_abort") is False and o.get("off_ran") is False and str(o.get("error", "")).startswith("slow: ")
        and sl.get("completed") is True and sl.get("limit_ms") == 200 and sl.get("backoff_ms") == 1000 and sl.get("ms", 0) >= 400 and sl.get("req_no") == 60 and not o.get("fail")
        and n_of(o) == 60 and o.get("regs_fresh") is False, "err=%s slow=%s n=%s" % (o.get("error"), sl, n_of(o)))
    chk(out, "slow: the helper keeps serving; the next command waits the 1000 ms pause, then works",
        o2.get("ok") is True and o2.get("settle_wait_ms", 0) >= 900 and o2.get("regs_fresh") is True, "ok=%s wait=%s" % (o2.get("ok"), o2.get("settle_wait_ms")))
    a = r.audit
    i_slow = n0 + 60   # audit lines are 1-based per process: line i_slow is the slow request
    gap = a[i_slow]["t_ms"] - a[i_slow - 1]["t_ms"] if len(a) > i_slow else -1
    chk(out, "slow: nothing reached the device for >= 1000 ms after the slow request (pause), then the next command's requests",
        len(a) > i_slow and gap >= 1000 + 390, "gap=%s ms (incl. the 400 ms request)" % gap)
    chk(out, "slow: EOF -> exit 0, off_ok, selector 2 restored; zero not-idle audit lines",
        r.rc == 0 and r.exit and r.exit["off_ok"] is True and r.exit["sel2_restored"] is True and r.hard + r.race == 0, "rc=%s" % r.rc)
    cleanup(r)
    # slow during the startup init: the startup is deferred (ready init:false), the first command does it after the pause
    r = run(binary, [("cmd", "status"), ("eof",)], extra={"LIGHTLAB_SIM_SLOW_AT": "10:400"})
    rd, o = r.ready or {}, r.resp.get(1) or {}
    chk(out, "slow at startup: ready (not an exit), init false, msg says slow; then status ok with init true; exit 0",
        rd.get("event") == "ready" and rd.get("init") is False and "slow" in str(rd.get("msg")) and (rd.get("slow") or {}).get("completed") is True
        and o.get("ok") is True and o.get("init") is True and r.rc == 0, "ready=%s status=%s rc=%s" % (rd.get("msg"), o.get("error"), r.rc))
    cleanup(r)
    # slow in the status read after a command (the 2026-12-07 18:27:48 shape: request #1 of a status, SET sel 2 = 0x2050)
    r = run(binary, [("cmd", "cold-on-dim 30"), ("cmd", "status"), ("cmd", "status"), ("eof",)], extra={"LIGHTLAB_SIM_SLOW_AT": "%d:420" % (n0 + ns[-1] + 1)})
    o, o2 = r.resp.get(2) or {}, r.resp.get(3) or {}
    chk(out, "slow first request of a status (420 ms, SET sel 2 = 0x2050): stopped after 1 request, no failure off, light left on, helper serving",
        o.get("slow_abort") is True and n_of(o) == 1 and "0x2050" in (o.get("slow") or {}).get("req", "") and o.get("off_ran") is False and not o.get("writes")
        and o2.get("ok") is True and o2.get("mode") == "cold-pwm", "o=%s o2=%s" % (o.get("error"), o2.get("error")))
    chk(out, "slow status: EOF afterwards switches off normally and restores selector 2 (exit 0)", r.rc == 0 and r.exit and r.exit["sel2_restored"] is True and r.exit["off_ok"] is True)
    cleanup(r)
    # one-shot status mode: a slow request mid-read: exit 11, error 'slow: ', selector 2 restored after the pause
    wd = tempfile.mkdtemp(prefix="gatecheck-slowst-")
    sp = os.path.join(wd, "stream")
    Stream(sp).set("idle")
    p = subprocess.run([binary] + oneshot_status(), env=base_env(wd, sp, extra={"LIGHTLAB_SIM_SLOW_AT": "20:400"}), capture_output=True, text=True, timeout=60)
    o = json.loads(p.stdout.strip().splitlines()[-1])
    a = read_audit(wd)
    chk(out, "status --sim with a slow request mid-read: exit %d (helper 11 / gusgu 6), read_ok false, error 'slow: ', sel2_restored true (after the pause)" % rc_of("slow"),
        p.returncode == rc_of("slow") and o.get("read_ok") is False and str(o.get("error", "")).startswith("slow: ") and o.get("sel2_restored") is True
        and len(a) == 22 and a[20]["t_ms"] - a[19]["t_ms"] >= 1000 + 390 and a[20]["value"] == "0020", "rc=%d n=%d %s" % (p.returncode, len(a), o.get("error")))
    shutil.rmtree(wd, ignore_errors=True)
    # LIGHTLAB_WATCHDOG_MS lowers the limit: 150 ms completes but is slow against 100 ms
    r = run(binary, [("cmd", "cold-on-dim 30"), ("cmd", "status"), ("eof",)], extra={"LIGHTLAB_WATCHDOG_MS": "100", "LIGHTLAB_SIM_SLOW_AT": "%d:150" % k})
    o = r.resp.get(1) or {}
    chk(out, "LIGHTLAB_WATCHDOG_MS=100: a 150 ms request is slow (slow_abort, limit 100), the helper keeps serving, exit 0",
        o.get("slow_abort") is True and (o.get("slow") or {}).get("limit_ms") == 100 and (r.resp.get(2) or {}).get("ok") is True and r.rc == 0)
    cleanup(r)
    return out


def scen_settle(binary):
    """Round 13: nothing is sent until the camera has been idle STREAM_SETTLE_MS (2000 ms), as seen by the helper; at
    startup (no history) the helper waits a full period. Checked against the audit's timestamps."""
    out = []
    # startup
    r = run(binary, [("cmd", "status"), ("eof",)], extra=SETTLE)
    rd = r.ready or {}
    chk(out, "settle at startup: ready after a full settle period (settle_wait_ms >= 1990, settle_ms 2000), init true",
        rd.get("init") is True and rd.get("settle_wait_ms", 0) >= 1990 and rd.get("settle_ms") == 2000, str({k: rd.get(k) for k in ("init", "settle_wait_ms", "settle_ms")}))
    chk(out, "settle at startup: the first request reached the device >= 2000 ms after the process started",
        r.audit and r.audit[0]["t_ms"] >= r.t_start + 1995, "first=%s start=%.0f" % (r.audit[0]["t_ms"] if r.audit else None, r.t_start))
    cleanup(r)
    # a stream between two commands (another app), the firmware's stop routine, the page's status 0.54 s after the stop,
    # then after-video (the 2026-12-07 18:27 session, shortened)
    r = run(binary, [("cmd", "cold-on-dim 30"), ("flip", "running"), ("sleep", 0.5), ("flip", "idle"), ("sleep", 0.537), ("cmd", "status"), ("cmd", "after-video"),
                     ("cmd", "after-video"), ("eof",)], extra=dict(SETTLE, LIGHTLAB_SIM_FW_STOP="1", LIGHTLAB_SIM_STOP_SLOW="420:1000"))
    o, av, av2 = r.resp.get(2) or {}, r.resp.get(3) or {}, r.resp.get(4) or {}
    bad = in_settle(r.audit, r.flips)
    chk(out, "settle after a stream: status 0.54 s after the stop waits (settle_wait_ms >= 1300) and then reads normally (no slow request: the slow window has passed)",
        o.get("ok") is True and o.get("settle_wait_ms", 0) >= 1300 and not o.get("slow") and o.get("regs_fresh") is True, "wait=%s err=%s" % (o.get("settle_wait_ms"), o.get("error")))
    chk(out, "settle after a stream: zero requests reached the device within 2000 ms of the stream stop", not bad, "%d lines" % len(bad))
    chk(out, "firmware stop modelled: the status shows the light off by the firmware (2050 00, 2c80 00, 2c83 03, 2c8a 1e)",
        o.get("mode") == "off" and (o.get("regs") or {}).get("2c83") == 3 and (o.get("regs") or {}).get("2c8a") == 30)
    wr = ["%s %d->%d rb=%s" % (w["reg"], w["pre"], w["new"], w["rb"]) for w in av.get("writes", [])]
    chk(out, "after-video: the cold block back to rest as a normal step (2c83 3->0, 2c8a 30->66, read back), ok, no failure off, rest true",
        av.get("ok") is True and wr == ["2c83 3->0 rb=0", "2c8a 30->66 rb=66"] and av.get("off_ran") is False and av.get("rest") is True
        and "firmware switched the light off" in av.get("msg", ""), "%s %s" % (wr, av.get("msg")))
    chk(out, "after-video again (no new video): read only, nothing written", av2.get("ok") is True and not av2.get("writes") and "no video seen" in av2.get("msg", ""), av2.get("msg"))
    chk(out, "settle after a stream: EOF -> exit 0, selector 2 restored", r.rc == 0 and r.exit and r.exit["sel2_restored"] is True and r.hard + r.race == 0)
    cleanup(r)
    # round 14: the same with the warm channel on (FW_STOP leaves 0x2c93 = 03 and 0x2c9a; after-video restores them)
    r = run(binary, [("cmd", "warm-on-dim 30"), ("flip", "running"), ("sleep", 0.5), ("flip", "idle"), ("sleep", 0.537), ("cmd", "status"), ("cmd", "after-video"),
                     ("cmd", "after-video"), ("eof",)], extra=dict(SETTLE, LIGHTLAB_SIM_FW_STOP="1"))
    o, av, av2 = r.resp.get(2) or {}, r.resp.get(3) or {}, r.resp.get(4) or {}
    rg = o.get("regs") or {}
    chk(out, "warm firmware stop modelled: light off (204c bit 2, 2c90 bit 0 clear), 2c93 = 03 and 2c9a = 1e kept",
        o.get("mode") == "off" and not rg.get("204c", 0) & 4 and not rg.get("2c90", 1) & 1 and rg.get("2c93") == 3 and rg.get("2c9a") == 30, str(rg))
    wr = ["%s %d->%d rb=%s" % (w["reg"], w["pre"], w["new"], w["rb"]) for w in av.get("writes", [])]
    chk(out, "warm after-video: 2c93 3->0 and 2c9a 30->66 back to rest as normal steps, ok, no failure off, rest true",
        av.get("ok") is True and wr == ["2c93 3->0 rb=0", "2c9a 30->66 rb=66"] and av.get("off_ran") is False and av.get("rest") is True, "%s %s" % (wr, av.get("msg")))
    chk(out, "warm after-video again: read only", av2.get("ok") is True and not av2.get("writes"), av2.get("msg"))
    chk(out, "warm settle: zero requests within 2000 ms of the stop, zero not-idle lines, exit 0",
        not in_settle(r.audit, r.flips) and r.hard + r.race == 0 and r.rc == 0, "rc=%s" % r.rc)
    cleanup(r)
    # the stream comes back during the settle wait: the waiting command is refused, nothing sent
    r = run(binary, [("cmd", "cold-on-dim 30"), ("flip", "running"), ("sleep", 0.4), ("flip", "idle"), ("acmd", "status"), ("sleep", 0.6), ("flip", "running"),
                     ("wait", 2), ("mark",), ("sleep", 0.3), ("flip", "idle"), ("cmd", "status"), ("eof",)], extra=SETTLE)
    o, o2 = r.resp.get(2) or {}, r.resp.get(3) or {}
    chk(out, "stream back during the settle wait: that command refused (stream: ..., 0 requests), the next one waits and works",
        o.get("refused") is True and n_of(o) == 0 and str(o.get("error", "")).startswith("stream:") and o2.get("ok") is True and o2.get("settle_wait_ms", 0) >= 1500,
        "%s / %s" % (o.get("error"), o2.get("settle_wait_ms")))
    chk(out, "stream back during the settle wait: zero requests within 2000 ms of either stop, zero not-idle lines", not in_settle(r.audit, r.flips) and r.hard + r.race == 0)
    cleanup(r)
    # a stream that comes and goes between two ramp steps: the next step is refused by the gate itself (settling)
    r = run(binary, [("cmd", "cold-on-dim 30"), ("acmd", "ramp 30 32 4000"), ("sleep", 0.5), ("flip", "running"), ("sleep", 0.4), ("flip", "idle"), ("wait", 2),
                     ("cmd", "status"), ("eof",)], extra=SETTLE)
    o = r.resp.get(2) or {}
    chk(out, "stream between two ramp steps: the gate's own settle check stops the ramp (result stream, stream_abort, 'video came and went')",
        o.get("ramp", {}).get("result") == "stream" and o.get("stream_abort") is True and "came and went" in str(o.get("error")), "%s %s" % (o.get("ramp"), o.get("error")))
    chk(out, "stream between two ramp steps: zero requests within 2000 ms of the stop, zero not-idle lines", not in_settle(r.audit, r.flips) and r.hard + r.race == 0)
    cleanup(r)
    # shutdown (EOF) right after a stream: waits the settle, then off + selector-2 restore
    r = run(binary, [("cmd", "cold-on-dim 30"), ("flip", "running"), ("sleep", 0.4), ("flip", "idle"), ("eof",)], extra=SETTLE)
    chk(out, "EOF right after a stream: the shutdown waits the settle, then off + selector 2 restore, exit 0; no request within 2000 ms of the stop",
        r.rc == 0 and r.exit and r.exit["off_ok"] is True and r.exit["sel2_restored"] is True and not in_settle(r.audit, r.flips), "rc=%s" % r.rc)
    cleanup(r)
    # one-shot status and enum-safe: no history, a full settle first
    wd = tempfile.mkdtemp(prefix="gatecheck-settlest-")
    sp = os.path.join(wd, "stream")
    Stream(sp).set("idle")
    t0 = time.time() * 1000
    p = subprocess.run([binary] + oneshot_status(), env=base_env(wd, sp, extra=SETTLE), capture_output=True, text=True, timeout=60)
    o = json.loads(p.stdout.strip().splitlines()[-1])
    a = read_audit(wd)
    chk(out, "status --sim: waits a full settle period first (settle_wait_ms >= 1990, first request >= 2000 ms after start), read ok, exit 0",
        p.returncode == 0 and o.get("settle_wait_ms", 0) >= 1990 and a and a[0]["t_ms"] >= t0 + 1995, "rc=%d wait=%s" % (p.returncode, o.get("settle_wait_ms")))
    if not is_gusgu():      # T7: no enum-safe in gusgu
        os.unlink(os.path.join(wd, "audit.jsonl"))
        t0 = time.time() * 1000
        p = subprocess.run([binary, "enum-safe", os.path.join(wd, "o.tsv"), "--sim"], env=base_env(wd, sp, extra=SETTLE), capture_output=True, text=True, timeout=120)
        a = read_audit(wd)
        chk(out, "enum-safe --sim: first request >= 2000 ms after start (settle), exit 0", p.returncode == 0 and a and a[0]["t_ms"] >= t0 + 1995, "rc=%d" % p.returncode)
    shutil.rmtree(wd, ignore_errors=True)
    return out


def scen_ramp_sample(binary):
    out = []
    r = run(binary, [("cmd", "cold-on-dim 30"), ("cmd", "ramp 30 60 3000"), ("cmd", "status"), ("flip", "idle"), ("cmd", "status"), ("quit",)], at="r5:running")
    o = r.resp.get(2) or {}
    chk(out, "ramp: flip between steps stops the ramp at the next step (result stream, stream_abort, quick)",
        o.get("ok") is False and o["ramp"]["result"] == "stream" and o.get("stream_abort") is True and o.get("dur_ms", 1e9) < 1500 and 2 <= o["ramp"]["sent"] <= 5, str((o.get("ramp"), o.get("dur_ms"))))
    progress = [e for e in r.events if e.get("event") == "progress"]
    chk(out, "ramp: progress events carry the stream object", all("stream" in e for e in progress) and len(progress) >= 0)
    chk(out, "ramp: zero not-idle audit lines, recovery ok", r.hard + r.race == 0 and (r.resp.get(4) or {}).get("ok") is True)
    cleanup(r)
    # stop interrupts a ramp even though the gate is closed
    r = run(binary, [("cmd", "cold-on-dim 30"), ("acmd", "ramp 30 40 30000"), ("sleep", 0.5), ("flip", "running"), ("acmd", "stop"), ("wait", 2), ("wait", 3), ("flip", "idle"), ("quit",)])
    ro, so = r.resp.get(2) or {}, r.resp.get(3) or {}
    chk(out, "stop interrupts a ramp while the gate is closed (ramp result interrupted, stop refused with 0 requests)",
        ro.get("ramp", {}).get("result") == "interrupted" and ro.get("dur_ms", 1e9) < 3000 and so.get("refused") is True and n_of(so) == 0, str((ro.get("ramp"), so.get("error"))))
    chk(out, "stop-during-ramp: zero not-idle audit lines", r.hard + r.race == 0)
    cleanup(r)
    # async flip during a ramp (sleeps)
    r = run(binary, [("cmd", "cold-on-dim 30"), ("acmd", "ramp 30 90 6000"), ("sleep", 1.0), ("flip", "running"), ("wait", 2), ("flip", "idle"), ("quit",)])
    ro = r.resp.get(2) or {}
    chk(out, "ramp: file flips to running during the ramp: ramp ends with result stream", ro.get("ramp", {}).get("result") == "stream" and ro.get("dur_ms", 1e9) < 3000, str(ro.get("ramp")))
    chk(out, "ramp async flip: audit clean (up to the residual window)", r.hard == 0, "hard=%d race=%d" % (r.hard, r.race))
    cleanup(r)
    # sample
    r = run(binary, [("cmd", "sample 400"), ("cmd", "status"), ("flip", "idle"), ("quit",)], at="m10:running")
    o = r.resp.get(1) or {}
    chk(out, "sample: flip during the sample: result stream, stopped at once, samples kept", o.get("sample", {}).get("result") == "stream" and 5 <= o["sample"]["n"] <= 12 and o.get("stream_abort") is True, str(o.get("sample", {}).get("n")))
    chk(out, "sample: zero not-idle audit lines", r.hard + r.race == 0)
    cleanup(r)
    return out


def parse_tsv(path):
    rows = []
    with open(path) as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) >= 13 and p[0] != "unit":
                rows.append(p)
    return rows


FORBID = lambda unit, sel: unit == 3 or (unit == 4 and (9 <= sel <= 13 or sel in (15, 22)))


def scen_enum_safe(binary):
    out = []
    if is_gusgu():      # T7: dropped (never scheduled for gusgu; guard anyway)
        return out
    wd = tempfile.mkdtemp(prefix="gatecheck-enum-")
    sp = os.path.join(wd, "stream")
    Stream(sp).set("idle")
    f = os.path.join(wd, "out.tsv")
    p = subprocess.run([binary, "enum-safe", f, "--sim"], env=base_env(wd, sp), capture_output=True, text=True, timeout=120)
    a = read_audit(wd)
    bad = [x for x in a if FORBID(x["unit"], x["sel"]) and x["req"] not in ("GET_LEN", "GET_INFO")]
    chk(out, "enum-safe --sim: exit 0, zero GET_CUR/MIN/MAX/RES/DEF on XU3 and XU4 sel 9-13/15/22", p.returncode == 0 and len(a) > 100 and not bad, "rc=%d %d reqs, %d forbidden" % (p.returncode, len(a), len(bad)))
    chk(out, "enum-safe --sim: GET_LEN/GET_INFO still sent there; XU4 sel 22 row is all `skipped`",
        any(x["unit"] == 4 and x["sel"] == 22 and x["req"] == "GET_INFO" for x in a) and any(x["unit"] == 4 and x["sel"] == 22 and x["req"] == "GET_LEN" for x in a)
        and any(r_[1] == "4" and r_[2] == "22" and r_[6:11] == ["skipped"] * 5 for r_ in parse_tsv(f)))
    chk(out, "enum-safe --sim: audit clean", not [x for x in a if x["stream"] != "idle"])
    shutil.rmtree(wd, ignore_errors=True)
    # dry run
    p = subprocess.run([binary, "enum-safe", "--dry-run"], capture_output=True, text=True, timeout=60, env={k: v for k, v in os.environ.items() if not k.startswith("LIGHTLAB_")})
    d = [l.split("\t") for l in p.stdout.splitlines() if l.startswith("DRY\t")]
    badd = [x for x in d if FORBID(int(x[1]), int(x[2])) and x[3] not in ("GET_LEN", "GET_INFO")]
    cnt = {}
    for x in d:
        if FORBID(int(x[1]), int(x[2])):
            cnt[x[3]] = cnt.get(x[3], 0) + 1
    chk(out, "enum-safe --dry-run: %d requests listed, zero value reads on XU3 / XU4 sel 9-13/15/22" % len(d), p.returncode == 0 and len(d) > 300 and not badd and set(cnt) == {"GET_LEN", "GET_INFO"}, "%s %s" % (cnt, badd[:2]))
    chk(out, "enum-safe --dry-run: the allowed rows still list value reads (XU4 sel 2 GET_CUR, PU brightness GET_MAX)", any(x[1:] == ["4", "2", "GET_CUR"] for x in d) and any(x[1:] == ["2", "2", "GET_MAX"] for x in d))
    # blocked
    for state in ("running", "error", "missing"):
        wd = tempfile.mkdtemp(prefix="gatecheck-enum-")
        sp = os.path.join(wd, "stream")
        Stream(sp).set(state)
        p = subprocess.run([binary, "enum-safe", os.path.join(wd, "o.tsv"), "--sim"], env=base_env(wd, sp), capture_output=True, text=True, timeout=60)
        chk(out, "enum-safe --sim with stream %s: exit 4, zero requests reached the device" % state, p.returncode == 4 and len(read_audit(wd)) == 0, "rc=%d" % p.returncode)
        shutil.rmtree(wd, ignore_errors=True)
    # flip mid-run
    for k in (1, 7, 100, 250):
        wd = tempfile.mkdtemp(prefix="gatecheck-enum-")
        sp = os.path.join(wd, "stream")
        Stream(sp).set("idle")
        p = subprocess.run([binary, "enum-safe", os.path.join(wd, "o.tsv"), "--sim"], env=base_env(wd, sp, at="%d:running" % k), capture_output=True, text=True, timeout=60)
        a = read_audit(wd)
        chk(out, "enum-safe --sim flip at request %d: stops with exit 4, %d requests reached the device, none while running" % (k, k - 1), p.returncode == 4 and len(a) == k - 1 and not [x for x in a if x["stream"] != "idle"], "rc=%d n=%d" % (p.returncode, len(a)))
        shutil.rmtree(wd, ignore_errors=True)
    return out


def scen_status_mode(binary):
    out = []
    for state, rc in (("idle", 0), ("running", 4), ("error", 4), ("missing", 4)):
        wd = tempfile.mkdtemp(prefix="gatecheck-st-")
        sp = os.path.join(wd, "stream")
        Stream(sp).set(state if state != "missing" else "idle")
        if state == "missing":
            os.unlink(sp)
        p = subprocess.run([binary] + oneshot_status(), env=base_env(wd, sp), capture_output=True, text=True, timeout=60)
        a = read_audit(wd)
        o = json.loads(p.stdout.strip().splitlines()[-1])
        chk(out, "status --sim stream %s: exit %d%s" % (state, rc, ", nothing sent" if rc else ""), p.returncode == rc and (len(a) == 0 if rc else o["read_ok"] is True) and "stream" in o, "rc=%d" % p.returncode)
        shutil.rmtree(wd, ignore_errors=True)
    for k in (1, 5, 30):
        wd = tempfile.mkdtemp(prefix="gatecheck-st-")
        sp = os.path.join(wd, "stream")
        Stream(sp).set("idle")
        p = subprocess.run([binary] + oneshot_status(), env=base_env(wd, sp, at="%d:running" % k), capture_output=True, text=True, timeout=60)
        a = read_audit(wd)
        chk(out, "status --sim flip at request %d: exit 4, exactly %d requests, none while running" % (k, k - 1), p.returncode == 4 and len(a) == k - 1 and not [x for x in a if x["stream"] != "idle"], "rc=%d n=%d" % (p.returncode, len(a)))
        shutil.rmtree(wd, ignore_errors=True)
    return out


def scen_stream_modes(binary):
    out = []
    wd = tempfile.mkdtemp(prefix="gatecheck-sm-")
    sp = os.path.join(wd, "stream")
    envn = clean_env()
    for state, rc in (("idle", 0), ("running", 3), ("error", 4), ("garbage", 4), ("missing", 4)):
        if state == "missing":
            if os.path.exists(sp):
                os.unlink(sp)
        else:
            Stream(sp).set("banana" if state == "garbage" else state)
        p = subprocess.run([binary, "stream-state", "--sim"], env={**envn, **tr({"LIGHTLAB_SIM_STREAM": sp, "LIGHTLAB_SIM_AUDIT": os.path.join(wd, "a")})}, capture_output=True, text=True, timeout=20)
        o = json.loads(p.stdout.strip().splitlines()[-1])
        chk(out, "stream-state --sim %s: one JSON line, exit %d" % (state, rc), p.returncode == rc and o["event"] == "stream" and o["source"] == "sim" and "query_ms" in o and "ts" in o and len(p.stdout.strip().splitlines()) == 1, p.stdout.strip()[:120])
    chk(out, "stream-state sends no request (no audit file)", not os.path.exists(os.path.join(wd, "a")))
    Stream(sp).set("idle")
    w = subprocess.Popen([binary, "stream-watch", "--sim", "50"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, env={**envn, **tr({"LIGHTLAB_SIM_STREAM": sp})})
    lines = []
    th = threading.Thread(target=lambda: lines.extend(json.loads(l) for l in w.stdout if l.strip()), daemon=True)
    th.start()
    time.sleep(0.5)
    Stream(sp).set("running")
    time.sleep(1.4)
    Stream(sp).set("error")
    time.sleep(0.4)
    w.stdin.close()
    try:
        rc = w.wait(timeout=3)
    except subprocess.TimeoutExpired:
        w.kill()
        rc = None
    th.join(2)
    states = [l["state"] for l in lines if not l.get("hb")]
    chk(out, "stream-watch --sim: start line, one line per change (idle, running, unknown), heartbeat >= 1, exit 0 on EOF", rc == 0 and states == ["idle", "running", "unknown"] and sum(1 for l in lines if l.get("hb")) >= 1,
        "rc=%s states=%s hb=%d" % (rc, states, sum(1 for l in lines if l.get("hb"))))
    w = subprocess.Popen([binary, "stream-watch", "--sim"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, env={**envn, **tr({"LIGHTLAB_SIM_STREAM": sp})})
    time.sleep(0.4)
    w.send_signal(signal.SIGTERM)
    try:
        rc = w.wait(timeout=3)
    except subprocess.TimeoutExpired:
        w.kill()
        rc = None
    chk(out, "stream-watch exits on SIGTERM", rc == 0)
    p = subprocess.run([binary, "stream-watch", "--sim", "5"], env=envn, capture_output=True, text=True, timeout=10, input="")
    chk(out, "stream-watch rejects interval 5 (20..1000)", p.returncode == 1)
    shutil.rmtree(wd, ignore_errors=True)
    return out


def scen_async(binary, seed, mode):
    out = []
    rnd = random.Random(seed)
    wd = tempfile.mkdtemp(prefix="gatecheck-async-")
    sp = os.path.join(wd, "stream")
    st = Stream(sp)
    st.set("idle")
    h = Helper(binary, ["serve", "--sim"], base_env(wd, sp))
    h.wait(lambda o: o.get("event") in ("ready", "exit"), 30)
    stop = threading.Event()

    def toggler():
        while not stop.is_set():
            time.sleep(rnd.uniform(0.005, 0.12))
            st.set(rnd.choice(["idle", "idle", "running", "error", "running", "missing"]))
    t = threading.Thread(target=toggler, daemon=True)
    t.start()
    plan = {"mixed": ["status", "cold-on-dim 30", "duty 40", "duty-checked 41", "ramp 30 60 1500", "sample 200", "cold-bright", "cold-pwm", "off", "warm-on", "warm-off",
                      "warm-on-dim 30", "duty 40", "ramp 30 50 600", "warm-bright", "warm-pwm", "warm-on-bright", "cold-on-dim 20", "warm-on-dim 25", "off", "stop"],
            "ramp": ["off", "cold-on-dim 30", "ramp 20 90 4000", "off"], "sample": ["sample 1500", "status", "sample 800"]}[mode]
    end = time.time() + 7
    sent = answered = 0
    while time.time() < end:
        for c in plan:
            i = h.cmd(c)
            sent += 1
            if h.resp(i, 60):
                answered += 1
            time.sleep(rnd.uniform(0, 0.05))
    stop.set()
    t.join(1)
    st.set("idle")
    rc = h.finish()
    a = read_audit(wd)
    hard, race = violations(a)
    chk(out, "async %s seed %d: every command answered (%d), helper alive and exits 0/10/11 (rc=%s)" % (mode, seed, sent, rc), sent == answered and rc in (0, 10, 11) and sent > 0)
    chk(out, "async %s seed %d: zero hard violations in %d device requests (race window hits: %d)" % (mode, seed, len(a), race), hard == 0, "hard=%d race=%d" % (hard, race))
    log(kind="async", mode=mode, seed=seed, requests=len(a), hard=hard, race=race, commands=sent)
    shutil.rmtree(wd, ignore_errors=True)
    return out


# ---------------------------------------------------------------- negative control ----------------------------------
def build_negative(dst):
    assert not is_gusgu(), "the gusgu negative control is built by `make negative-control`"
    cmd = ["clang", "-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-DLIGHTLAB_TEST_NO_GATE=1", "-framework", "IOKit", "-framework", "CoreFoundation",
           "-framework", "CoreMediaIO", os.path.join(SRC, "iokit_uvc.c"), os.path.join(SRC, "stream_state_macos.c"), "-o", dst]
    p = subprocess.run(cmd, capture_output=True, text=True)
    return p.returncode == 0, p.stderr


def scen_negative(neg):
    out = []
    nenv = clean_env()      # never let an ambient *_SIM_* / lock variable influence the refusal checks
    p = subprocess.run([neg, "serve"], capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=20, env=nenv)
    chk(out, "negative build refuses to run without --sim (serve): exit 1, no output on stdout", p.returncode == 1 and p.stdout == "" and "NEGATIVE-CONTROL" in p.stderr.upper())
    if is_gusgu():      # T5/T7: gusgu's modes (contract: only serve and status are accepted, and only with --sim)
        for mode in (["status"], ["stream-state"], ["light", "off"], ["watch", "--once"], ["cam", "list"]):
            p = subprocess.run([neg] + mode, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=20, env=nenv)
            chk(out, "negative build refuses `%s` without --sim" % " ".join(mode), p.returncode == 1 and "NEGATIVE-CONTROL" in p.stderr.upper())
        for mode in (["light", "off"], ["stream-state"], ["watch", "--once"], ["cam", "list"]):
            wd = tempfile.mkdtemp(prefix="gatecheck-negcmd-")
            p = subprocess.run([neg] + mode + ["--sim"], capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=20,
                               env=base_env(wd, None))
            chk(out, "negative build refuses `%s --sim` (only serve/status are allowed): exit 1, nothing sent" % " ".join(mode),
                p.returncode == 1 and "NEGATIVE-CONTROL" in p.stderr.upper() and len(read_audit(wd)) == 0, "rc=%d" % p.returncode)
            shutil.rmtree(wd, ignore_errors=True)
    else:
        for mode in ("status", "enum-safe", "stream-state", "a", "enum-unopened"):
            p = subprocess.run([neg, mode], capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=20, env=nenv)
            chk(out, "negative build refuses `%s` without --sim" % mode, p.returncode == 1 and "NEGATIVE-CONTROL" in p.stderr)
    tot = 0

    def vio(name, r):
        nonlocal tot
        v = r.hard + r.race
        tot += v
        chk(out, "negative control: %s -> violations > 0 (%d of %d device requests while running)" % (name, v, len(r.audit)), v > 0)
        log(kind="negative", scenario=name, violations=v, requests=len(r.audit))
        cleanup(r)

    vio("startup while running + status/cold-on-dim", run(neg, [("cmd", "status"), ("cmd", "cold-on-dim 30"), ("eof",)], state0="running"))
    vio("startup while unknown (error file)", run(neg, [("cmd", "status"), ("eof",)], state0="error"))
    for j in (1, 10, 50):
        vio("flip at request %d of cold-on-dim" % j, run(neg, [("cmd", "cold-on-dim 30"), ("eof",)], at="%d:running" % (49 + j)))
    vio("flip in the middle of status", run(neg, [("cmd", "status"), ("eof",)], at="70:running"))
    vio("flip in the middle of off (from cold-pwm)", run(neg, [("cmd", "cold-on-dim 30"), ("cmd", "off"), ("eof",)], at="%d:running" % (49 + 118 + 30)))
    vio("shutdown while running (EOF)", run(neg, [("cmd", "cold-on-dim 30"), ("flip", "running"), ("eof",)]))
    vio("shutdown while running (SIGTERM)", run(neg, [("cmd", "cold-on-dim 30"), ("flip", "running"), ("sig", "TERM")]))
    vio("ramp flip between steps", run(neg, [("cmd", "cold-on-dim 30"), ("cmd", "ramp 30 60 1500"), ("eof",)], at="r5:running"))
    vio("sample flip", run(neg, [("cmd", "sample 100"), ("eof",)], at="m10:running"))
    vio("failure off after a flip (FAIL_AT)", run(neg, [("cmd", "cold-on-dim 30")], at="f:running", extra={"LIGHTLAB_SIM_FAIL_AT": "109"}))
    if not is_gusgu():      # T7
        wd = tempfile.mkdtemp(prefix="gatecheck-negenum-")
        sp = os.path.join(wd, "stream")
        Stream(sp).set("idle")
        subprocess.run([neg, "enum-safe", os.path.join(wd, "o.tsv"), "--sim"], env=base_env(wd, sp, at="100:running"), capture_output=True, text=True, timeout=120)
        a = read_audit(wd)
        v = len([x for x in a if x["stream"] != "idle"])
        tot += v
        chk(out, "negative control: enum-safe flip at request 100 -> violations > 0 (%d)" % v, v > 0)
        shutil.rmtree(wd, ignore_errors=True)
    wd = tempfile.mkdtemp(prefix="gatecheck-negst-")
    sp = os.path.join(wd, "stream")
    Stream(sp).set("idle")
    subprocess.run([neg] + oneshot_status() + [], env=base_env(wd, sp, at="5:running"), capture_output=True, text=True, timeout=60)
    v = len([x for x in read_audit(wd) if x["stream"] != "idle"])
    tot += v
    chk(out, "negative control: status flip at request 5 -> violations > 0 (%d)" % v, v > 0)
    shutil.rmtree(wd, ignore_errors=True)
    chk(out, "negative control: total violations %d (> 0)" % tot, tot > 0)
    log(kind="negative-total", violations=tot)
    return out


# ---------------------------------------------------------------- main ---------------------------------------------
def main():
    global LOG, TARGET
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", choices=("gusgu", "helper"), default="gusgu")
    ap.add_argument("--bin", "--helper", dest="bin", default=None, help="binary under test (default build/gusgu, or lightlab/bin/iokit_uvc for --target helper)")
    ap.add_argument("--neg", "--negative-bin", dest="neg", default=None,
                    help="negative-control binary (default build/test/gusgu-nogate; for --target helper: built into a temp dir)")
    ap.add_argument("--jobs", type=int, default=14)
    ap.add_argument("--quick", action="store_true", help="coarser sweeps (every 4th request) and fewer async runs")
    ap.add_argument("--only", default=None, help="run only scenarios whose name contains this")
    ap.add_argument("--no-negative", action="store_true")
    ap.add_argument("--log-dir", default=os.path.join(REPO, "build", "test-logs"))
    a = ap.parse_args()
    TARGET = a.target
    if a.bin is None:
        a.bin = os.path.join(REPO, "build", "gusgu") if is_gusgu() else os.path.join(REPO, "lightlab", "bin", "iokit_uvc")
    if a.neg is None and is_gusgu():
        a.neg = os.path.join(REPO, "build", "test", "gusgu-nogate")
    logdir = a.log_dir
    os.makedirs(logdir, exist_ok=True)
    logpath = os.path.join(logdir, time.strftime("gatecheck-%Y%m%d-%H%M%S") + "-%s-sim.jsonl" % TARGET)
    LOG = open(logpath, "w")
    binary = os.path.abspath(a.bin)
    if not os.access(binary, os.X_OK):
        print("gatecheck: binary %s not found / not executable" % binary)
        return 2
    t0 = time.time()
    print("gatecheck (SIMULATION ONLY) target=%s bin=%s" % (TARGET, binary))
    if is_gusgu():
        print("dropped for gusgu (no enumeration in the SDK; replaced by the FORBID audit over every audit file of the run + tests/unit/test_policy):")
        for sc, n, what in DROPPED_GUSGU:
            print("  - %s: %d checks: %s" % (sc, n, what))
        print("  total dropped: %d" % sum(n for _, n, _ in DROPPED_GUSGU))
    tasks = []   # (name, callable)

    def add(name, fn, *args):
        if a.only is None or a.only in name:
            tasks.append((name, lambda fn=fn, args=args: fn(*args)))

    add("static", scen_static)
    add("idle-regression", scen_idle_regression, binary)
    add("info", scen_info_policy, binary)
    for v in ("running", "error", "missing", "garbage"):
        add("startup-" + v, scen_startup_blocked, binary, v)
    for k in ("EOF", "quit", "TERM", "INT", "HUP"):
        add("shutdown-" + k, scen_shutdown_blocked, binary, k)
    add("failures", scen_failures, binary)
    add("slow-r13", scen_slow, binary)
    add("settle-r13", scen_settle, binary)
    add("ramp-sample", scen_ramp_sample, binary)
    if not is_gusgu():
        add("enum-safe", scen_enum_safe, binary)
    add("status-mode", scen_status_mode, binary)
    add("stream-modes", scen_stream_modes, binary)
    for seed in range(1, 3 if a.quick else 5):
        add("async-mixed-%d" % seed, scen_async, binary, seed, "mixed")
    add("async-ramp", scen_async, binary, 11, "ramp")
    add("async-sample", scen_async, binary, 12, "sample")
    # sweeps are expanded after baselines
    sweep_jobs = []
    if a.only is None or "sweep" in a.only:
        for label, prep, target, stride in SWEEPS:
            n0, ns, _, ok = baseline(binary, prep, target)
            nt = ns[-1]
            st = max(stride, 4) if a.quick else stride
            js = sorted(set(list(range(1, nt + 1, st)) + [1, 2, nt]))
            print("sweep %-28s prep=%s: %d requests in the target, %d flip points" % (label, prep, nt, len(js)), flush=True)
            for j in js:
                sweep_jobs.append(("sweep %s j=%d" % (label, j), sweep_one, (binary, prep, target, j, n0, ns[:-1], False, nt)))
        n0, ns, sd, _ = baseline(binary, ["cold-on-dim 30"], None, shutdown=True)
        sdn = sd
        print("sweep shutdown (light on): %d shutdown requests" % sdn, flush=True)
        for j in sorted(set(list(range(1, sdn + 1, 2 if not a.quick else 5)) + [1, sdn])):
            sweep_jobs.append(("sweep shutdown j=%d" % j, sweep_one, (binary, ["cold-on-dim 30"], None, j, n0, ns, True)))
    for name, fn, args in sweep_jobs:
        tasks.append((name, lambda fn=fn, args=args: fn(*args)))
    neg_note = None
    neg = None
    if not a.no_negative and (a.only is None or "negative" in a.only):
        tmp = tempfile.mkdtemp(prefix="gatecheck-neg-")
        neg = os.path.abspath(a.neg) if a.neg else os.path.join(tmp, "iokit_uvc_nogate")
        if not a.neg:
            ok, err = build_negative(neg)
            if not ok:
                neg_note = "negative-control build failed: " + err[:300]
                neg = None
        elif not os.access(neg, os.X_OK):
            neg_note = "negative-control binary %s missing (run `make negative-control`)" % neg
            neg = None
        if neg:
            tasks.append(("negative-control", lambda: scen_negative(neg)))

    results = {}
    print("running %d scenarios/sweep points with %d workers ..." % (len(tasks), a.jobs), flush=True)

    def do(item):
        name, fn = item
        try:
            return name, fn()
        except Exception as e:  # a crashed scenario is a failure, not a pass
            return name, [("scenario crashed: %r" % e, False, "")]

    fails = total = 0
    sw_total = sw_fail = 0
    with ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, res in ex.map(do, tasks):
            results[name] = res
            is_sweep = name.startswith("sweep ")
            for cname, ok, detail in res:
                total += 1
                if is_sweep:
                    sw_total += 1
                if not ok:
                    fails += 1
                    if is_sweep:
                        sw_fail += 1
                    print("FAIL  [%s] %s  -- %s" % (name, cname, detail), flush=True)
                if not is_sweep or not ok:
                    log(kind="check", scenario=name, name=cname, ok=ok, detail=detail)
            if not is_sweep:
                p = sum(1 for _, ok, _ in res if ok)
                print("%s  %-22s %d/%d checks" % ("PASS" if p == len(res) else "FAIL", name, p, len(res)), flush=True)
    if neg_note:
        total += 1
        fails += 1
        print("FAIL  " + neg_note)
    print("PASS  sweeps: %d flip points, %d checks, %d failed" % (len(sweep_jobs), sw_total, sw_fail) if sw_fail == 0 else "FAIL  sweeps: %d failed of %d checks" % (sw_fail, sw_total))
    # T6: forbidden-request audit over every audit file of the run (counted for gusgu; informational for the helper)
    fb = FORBID_STATE["bad"]
    msg = "FORBID audit over every audit file of this run: %d requests in %d files, %d forbidden (unit 3, or XU4 sel 9-13/15/22 other than GET_LEN/GET_INFO)" % (
        FORBID_STATE["requests"], len(FORBID_STATE["scanned"]), len(fb))
    if is_gusgu():
        total += 1
        ok = FORBID_STATE["requests"] > 0 and not fb
        if not ok:
            fails += 1
        print(("PASS  " if ok else "FAIL  ") + msg + ("" if ok else "  first: %s" % (fb[:2],)))
        log(kind="check", scenario="forbid-audit", name=msg, ok=ok, detail=str(fb[:2]))
    else:
        print("info  (helper target, not counted; its enum-safe scenario sends GET_LEN/GET_INFO to XU3 by design) " + msg)
    print("\ngatecheck: %d checks, %d failed, %.0f s; log %s" % (total, fails, time.time() - t0, logpath))
    log(kind="summary", checks=total, failed=fails, seconds=round(time.time() - t0), helper=binary)
    LOG.close()
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
