"""tests/simcheck.py: DUAL-TARGET PORT of lightlab/simcheck.py (W4, round 15). Never edit lightlab/*.py.

  --target gusgu   (default) binary --bin (default build/gusgu)
  --target helper  binary lightlab/bin/iokit_uvc: the original macOS prototype, NOT part of this repository
Part B runs lightlab/server.py (read-only use) with --helper <bin> --sim --port <free port, never 8765> --log-dir <dir>;
server.py speaks LIGHTLAB_SIM_* to its helper, so Part B on the gusgu target also exercises gusgu's legacy-name support.

TARGET-CONDITIONAL CHANGES (everything else is the original check, unchanged):
  T1 env names: the scenarios speak LIGHTLAB_* names; envname()/tr() map them for helper processes started DIRECTLY (Part A, A7)
     to GUSGU_SIM_*, GUSGU_SLOW_LIMIT_MS (= LIGHTLAB_WATCHDOG_MS) on the gusgu target. Part B (server.py) always gets the
     LIGHTLAB_* names (that is what server.py reads and passes on). One function (envname) builds the names.
  T2 one-shot status (A2-status): gusgu prints the JSON line only with --json.
  T3 exit codes: none of simcheck's expectations differ (serve keeps the protocol codes 0/1/10/11 on both targets);
     the table RC is kept for symmetry with gatecheck (stream not idle 4/4; slow one-shot status 11/6).
  T6 FORBID audit (gusgu only, counted as one extra check): over EVERY audit file of the run no request to unit 3 and
     nothing but GET_LEN/GET_INFO to unit 4 selectors 9-13/15/22. (helper target: printed, not counted.)
  T7 enum-safe: simcheck never had enum-safe checks, so nothing is dropped here (0 checks dropped).
  T8 Part B passes --helper <bin> to server.py (identical to its default for the helper target); the port is picked free
     (never 8765, the user's live server); log dir default build/test-logs.

Original description:
Round-12 simulation check for the light lab: helper (serve --sim) and server (server.py --sim). Standard library only.

SIMULATION ONLY: every helper and server process this script starts gets --sim; it never touches the camera.

Usage:
  uv run --no-project python tests/simcheck.py [--target gusgu|helper] [--bin PATH] [--part A|B|R|all] [--port N] [--log-dir DIR]

Policy under test (docs/stream-hang.md, section B): NO camera request of any kind while the video stream is
running anywhere on the host or while that is unknown. The proof is the request audit: every helper started here has
LIGHTLAB_SIM_AUDIT set; the emulated device appends one line per request it receives, with the stream state read
DIRECTLY from the sim stream file at that moment. Rule: zero audit lines whose stream is not idle. The totals are
printed at the end.

Part A drives the helper directly: every command, every refusal, the 98/99 clamp, cold-boot state, a device that stops
answering mid-command (the 2026-12-07 incident replayed), reconnect without and with a "replug", the slow-request
watchdog, USB failure mid-ramp, read-back mismatch, SIGTERM mid-ramp; and (A6) the stream gate: refusals, deferred
startup, abort in the middle of a command (flips at chosen request numbers), shutdown with video running (exit 11),
stream-state / stream-watch.
Part B drives server.py --sim over HTTP: every device-touching endpoint refused while the sim OS state is running /
error / unknown (watcher stopped or killed) with nothing sent to the helper; /api/state with last-known registers and
their age; page reports (fresh, stale, none) against OS idle / running; the starting lease; /api/apply in both
outcomes; another app toggling the stream during a ramp, an apply, between commands and at random times; server
shutdown with video running; plus the old checks that still apply (validation, helper death + Reconnect, watchdog,
`stream` field on every log line).
Every write any helper reports is checked against the approved write set. Prints PASS/FAIL lines and a total.
"""
import argparse
import glob
import json
import os
import queue
import random
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
HELPER = os.path.join(REPO, "lightlab", "bin", "iokit_uvc")      # the binary under test (set in main())
SERVER = os.path.join(REPO, "lightlab", "server.py")             # read-only use
DEFAULT_LOG_DIR = os.path.join(REPO, "build", "test-logs")
VERSION = "lightlab-5"
TARGET = "gusgu"                                                 # set in main()
RC = {"helper": {"stream_not_idle": 4, "slow": 11}, "gusgu": {"stream_not_idle": 4, "slow": 6}}   # T3 (unused values here)
FORBID = lambda unit, sel: unit == 3 or (unit == 4 and (9 <= sel <= 13 or sel in (15, 22)))


def is_gusgu():
    return TARGET == "gusgu"


def envname(legacy):
    """The ONE place env names are built for directly started helpers. `legacy` is a LIGHTLAB_* name."""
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
# Round 13: the round-12 scenarios run with the post-stream settle off (LIGHTLAB_SIM_SETTLE_MS=0: their stream flips and
# expectations predate it); A8/B8 replay the 2026-12-07 18:24 session with the real 2000 ms and the emulated firmware.
COLD_ON_DIM_REQS = 122     # requests of `cold-on-dim 30` from rest (lightlab-5: the interlock also reads 0x2c90)
LEGACY_SETTLE = {"LIGHTLAB_SIM_SETTLE_MS": "0"}

RESULTS = {"pass": 0, "fail": 0}
WRITES = []          # every write reported by any helper line: (scenario, reg, pre, new, sent)
LOG = None
LOG_LOCK = threading.Lock()
AUDIT_DIR = None     # every helper process started here writes its own audit file in this directory
AUDIT_SEQ = [0]


def log(kind, **kw):
    if LOG:
        with LOG_LOCK:
            LOG.write(json.dumps({"t": time.strftime("%H:%M:%S"), "kind": kind, **kw}) + "\n")
            LOG.flush()


def check(cond, label, detail=""):
    RESULTS["pass" if cond else "fail"] += 1
    line = f"  {'PASS' if cond else 'FAIL'}  {label}" + (f"   [{detail}]" if detail and not cond else "")
    print(line, flush=True)
    log("check", ok=bool(cond), label=label, detail=str(detail)[:500])
    return cond


def collect_writes(scenario, o):
    for w in (o or {}).get("writes", []) or []:
        WRITES.append((scenario, w["reg"], w["pre"], w["new"], w["sent"]))


# The 22 rows of the write table: the 15 light rows (round 14: fixed-value rows and the two duty rows 01..62 -> 01..62)
# and the 7 init-blocks rows (user-approved 2026-12-20; exact 00 -> value, only inside init-blocks).
FIXED_ROWS = {"2050": ((0x00, 0x04), (0x04, 0x00)), "204c": ((0x00, 0x04), (0x04, 0x00), (0x0c, 0x08)),
              "2c83": ((0x00, 0x03), (0x03, 0x00)), "2c80": ((0x00, 0x01), (0x01, 0x00)),
              "2c93": ((0x00, 0x03), (0x03, 0x00)), "2c90": ((0x00, 0x01), (0x01, 0x00))}
DUTY_REGS = ("2c8a", "2c9a")
INIT_ROWS = {"2c81": (0x00, 0x04), "2c84": (0x00, 0x63), "2c8a": (0x00, 0x42), "2c05": (0x00, 0x01),
             "2c91": (0x00, 0x04), "2c94": (0x00, 0x63), "2c9a": (0x00, 0x42)}


def approved(reg, pre, new):
    if INIT_ROWS.get(reg) == (pre, new):
        return True
    if reg in FIXED_ROWS:
        return (pre, new) in FIXED_ROWS[reg]
    if reg in DUTY_REGS:
        return 0x01 <= pre <= 0x62 and 0x01 <= new <= 0x62
    return False


def approved_self_test():
    """The audit predicate accepts exactly the 22 table rows and flags everything else."""
    rows = sum(len(v) for v in FIXED_ROWS.values()) + len(DUTY_REGS) + len(INIT_ROWS)
    check(rows == 22, "write audit: the predicate has exactly 22 table rows", rows)
    good = [("2050", 0, 4), ("2050", 4, 0), ("204c", 0, 4), ("204c", 4, 0), ("204c", 0x0c, 0x08), ("2c83", 0, 3), ("2c83", 3, 0),
            ("2c80", 0, 1), ("2c80", 1, 0), ("2c8a", 0x42, 0x1e), ("2c93", 0, 3), ("2c93", 3, 0), ("2c90", 0, 1), ("2c90", 1, 0),
            ("2c9a", 0x42, 0x1e), ("2c9a", 1, 0x62), ("2c8a", 0x62, 1),
            ("2c81", 0, 4), ("2c84", 0, 0x63), ("2c8a", 0, 0x42), ("2c05", 0, 1), ("2c91", 0, 4), ("2c94", 0, 0x63), ("2c9a", 0, 0x42)]
    check(all(approved(*g) for g in good), "write audit: accepts every table row (and duty at both ends 01 / 62)")
    bad = [("2050", 4, 0x0c), ("2050", 0, 0x0c), ("204c", 0x08, 0x0c), ("204c", 0x04, 0x0c), ("204c", 0x0c, 0x00), ("2c83", 0, 1), ("2c80", 0, 3),
           ("2c93", 0, 1), ("2c93", 3, 4), ("2c90", 0, 3), ("2c90", 1, 2), ("2c9a", 0, 5), ("2c9a", 0x42, 0x63), ("2c9a", 0x42, 0), ("2c8a", 0x63, 5),
           ("2c91", 4, 0), ("2c94", 0x63, 0x62), ("2c95", 0, 1), ("2040", 0x40, 0), ("2c05", 1, 0), ("2c9b", 0, 1), ("2c9c", 0, 1), ("20ff", 4, 0),
           ("2c8c", 0, 1), ("2c84", 0x63, 0x62),
           ("2c81", 0, 5), ("2c84", 0, 0x62), ("2c8a", 0, 0x21), ("2c05", 0, 5), ("2c91", 1, 4), ("2c9a", 0, 0x41), ("2c82", 0, 0), ("2c85", 0, 1)]
    wrong = [b for b in bad if approved(*b)]
    check(not wrong, "write audit: flags 33 unapproved rows (other registers, wrong values, duty 00 / 63, init rows other than 00 -> value)", wrong)


# ------------------------------------------------------------------ the request audit

def new_audit(name):
    AUDIT_SEQ[0] += 1
    return os.path.join(AUDIT_DIR, "%03d-%s.jsonl" % (AUDIT_SEQ[0], name))


def audit_read(path):
    out = []
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass      # a line being written
    except OSError:
        pass
    return out


def is_window(a):
    """The residual window: the helper's gate saw idle (gate_age_us ago, microseconds) and the stream was flipped from
    outside in between. Only the random-toggling scenario has an outside flipper that can do this."""
    return a.get("gate") == "idle" and isinstance(a.get("gate_age_us"), (int, float)) and a["gate_age_us"] < 2000


WINDOW_FILES = ("server-B4-random",)


def audit_stats():
    """-> (requests audited, violations [(file, line)], residual-window lines) over every audit file of this run.
    A violation is a request that reached the camera while the stream was not idle. In the random-toggling scenario
    only, one whose gate verdict was idle a few microseconds earlier is counted as the residual window instead."""
    n, bad, win = 0, [], []
    for path in sorted(glob.glob(os.path.join(AUDIT_DIR, "*.jsonl"))):
        base = os.path.basename(path)
        for a in audit_read(path):
            n += 1
            if a.get("stream") != "idle":
                if is_window(a) and any(w in base for w in WINDOW_FILES):
                    win.append((base, a))
                else:
                    bad.append((base, a))
    return n, bad, win


def write_stream_file(path, value):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(value + "\n")
    os.replace(tmp, path)


# ------------------------------------------------------------------ helper driver (Part A)

class Helper:
    def __init__(self, scenario, env=None, mode="serve", extra=()):
        args = [HELPER, mode, "--sim"] + list(extra)          # --sim is not optional here
        if mode == "status" and is_gusgu():                   # T2
            args.append("--json")
        e = clean_env()
        self.audit = new_audit(scenario.replace(" ", "_"))
        e[envname("LIGHTLAB_SIM_AUDIT")] = self.audit
        e.update(tr(LEGACY_SETTLE))
        e.update(tr(env))
        self.scenario = scenario
        self.t_start = time.time() * 1000
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, bufsize=1, env=e)
        self.q = queue.Queue()
        self.stderr = []
        self.nid = 0
        threading.Thread(target=self._out, daemon=True).start()
        threading.Thread(target=self._err, daemon=True).start()
        self.first = self.next(15)

    def _out(self):
        for line in self.p.stdout:
            line = line.strip()
            if not line:
                continue
            log("helper-out", scenario=self.scenario, line=line)
            try:
                o = json.loads(line)
            except ValueError:
                o = {"event": "non-json", "line": line}
            collect_writes(self.scenario, o)
            self.q.put(o)
        self.q.put({"event": "eof"})

    def _err(self):
        for line in self.p.stderr:
            self.stderr.append(line.rstrip())
            log("helper-err", scenario=self.scenario, line=line.rstrip())

    def next(self, timeout=30):
        try:
            return self.q.get(timeout=timeout)
        except queue.Empty:
            return {"event": "timeout"}

    def cmd(self, line, timeout=60):
        """Send one line; returns (response or None, [other lines seen before it])."""
        self.nid += 1
        print(f"  --> {line}", flush=True)
        try:
            self.p.stdin.write(f"{self.nid} {line}\n")
            self.p.stdin.flush()
        except (BrokenPipeError, OSError):
            return None, []
        seen = []
        while True:
            o = self.next(timeout)
            if o.get("id") == self.nid and "event" not in o:
                print("      " + brief(o), flush=True)
                return o, seen
            seen.append(o)
            if o.get("event") in ("exit", "eof", "timeout"):
                return None, seen

    def exit_line(self, timeout=20):
        while True:
            o = self.next(timeout)
            if o.get("event") in ("exit", "eof", "timeout"):
                return o

    def audit_n(self):
        return len(audit_read(self.audit))

    def close(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        ex = self.exit_line()
        try:
            self.p.wait(10)
        except subprocess.TimeoutExpired:
            self.p.kill()
        return ex, self.p.returncode


def brief(o):
    can = o.get("can")
    allowed = ",".join(k for k, v in (can or {}).items() if v is None)
    s = (f"ok={o.get('ok')} refused={o.get('refused')} mode={o.get('mode')} block={o.get('block')} duty={o.get('duty')}"
         f" can=[{allowed}] req={(o.get('req') or {}).get('n')} msg={o.get('msg')!r}")
    if o.get("error"):
        s += f" error={o['error']!r}"
    if o.get("fail"):
        f = o["fail"]
        s += f" FAIL={f['kind']} req#{f['req_no']} {f['req']!r} {f['ms']}ms step={f['step']!r}"
    return s


def ex_brief(ex):
    f = ex.get("fail") or {}
    return (f"exit reason={ex.get('reason')} off_ok={ex.get('off_ok')} sel2_restored={ex.get('sel2_restored')}"
            f" mode={ex.get('mode')} error={ex.get('error')!r}" + (f" fail={f.get('kind')} step={f.get('step')!r}" if f else ""))


def part_a(tmp):
    print("\n=== A1 every command, refusals, clamp (normal sim device) ===")
    h = Helper("A1")
    r = h.first
    check(r.get("event") == "ready" and r.get("version") == VERSION, f"ready line, version {VERSION}", r.get("version"))
    check(r.get("watchdog_ms") == 200 and r.get("device", {}).get("sim") is True, "ready: watchdog_ms 200, device.sim true")
    check(r.get("block") == "button" and r.get("rest") is True, "ready: block button, rest")
    check(isinstance(r.get("stream"), dict) and r["stream"].get("state") == "idle", "ready: stream object, state idle", r.get("stream"))
    o, _ = h.cmd("info")
    check(o["info"]["duty_max"] == 98 and o["info"]["version"] == VERSION, "info: duty_max 98, version")
    check(not any(t["reg"] in ("2c8a", "2c9a") and t["new"][1] > 98 for t in o["info"]["table"]), "info: write table duty rows top at 0x62")
    check(len(o["info"]["table"]) == 22 and o["info"].get("warm_dimming") is True, "info: 22 table rows, warm_dimming true", len(o["info"]["table"]))
    check([(t["reg"], t["pre"], t["new"]) for t in o["info"]["table"] if t.get("init")] ==
          [("2c81", [0, 0], [4, 4]), ("2c84", [0, 0], [99, 99]), ("2c8a", [0, 0], [66, 66]), ("2c05", [0, 0], [1, 1]),
           ("2c91", [0, 0], [4, 4]), ("2c94", [0, 0], [99, 99]), ("2c9a", [0, 0], [66, 66])] and
          all(t["interlock"] == "both off" for t in o["info"]["table"] if t.get("init")),
          "info: the 7 init-blocks rows (exact 00 -> value, interlock both off)", [t for t in o["info"]["table"] if t.get("init")])
    check(list(o["info"].get("can_cmds", [])) == ["cold-on-dim", "cold-on-bright", "cold-bright", "cold-pwm", "warm-on-dim", "warm-on-bright", "warm-on",
                                                  "warm-bright", "warm-pwm", "duty", "duty-checked", "duty-bracketed", "ramp", "warm-off", "off"],
          "info: can_cmds in contract order", o["info"].get("can_cmds"))
    check(o["info"].get("rest", {}).get("2c9a") == 66, "info: rest has 2c9a = 66", o["info"].get("rest"))
    check(bool(o["info"].get("stream_policy")) and o["info"].get("stream_backend") == "sim", "info: stream_policy and stream_backend sim")
    for c in ("duty 30", "duty-checked 30", "duty-bracketed 30", "ramp 1 10 100"):
        o, _ = h.cmd(c)
        check(o["refused"] and "needs cold-pwm or warm-pwm (state off)" in o["error"] and not o["writes"], f"{c} refused while off, nothing written")
    o, _ = h.cmd("cold-bright")
    check(o["refused"] and "needs cold-pwm" in o["error"], "cold-bright refused while off")
    o, _ = h.cmd("cold-pwm")
    check(o["refused"] and "needs cold-bright" in o["error"], "cold-pwm refused while off")
    o, _ = h.cmd("warm-off")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already off"), "warm-off while off: ok, no write")
    for c in ("cold-on-dim 99", "duty 99", "duty-checked 99", "duty-bracketed 99", "ramp 1 99 100", "ramp 1 50 100 98", "cold-on-dim 0"):
        o, _ = h.cmd(c)
        check(o["refused"] and o["error"].startswith("usage") and not o["writes"], f"{c}: usage refusal (clamp)")
    o, _ = h.cmd("cold-on-dim 98")
    check(o["ok"] and o["mode"] == "cold-pwm" and o["duty"] == 98, "cold-on-dim 98 from off: cold-pwm at 98")
    check([w["reg"] for w in o["writes"]] == ["2c8a", "2c83", "2050", "2c80"], "cold-on-dim order: duty, 2c83, 2050, 2c80")
    check(o["can"]["duty"] is None and o["can"]["ramp"] is None and o["can"]["cold-pwm"].startswith("already"), "can in cold-pwm: duty/ramp allowed, cold-pwm 'already'")
    check("regs_ts" in o and "regs_age_ms" in o and (o.get("stream") or {}).get("state") == "idle",
          "response carries regs_ts, regs_age_ms and the stream object", {k: o.get(k) for k in ("regs_ts", "regs_age_ms", "stream")})
    o, _ = h.cmd("duty 1")
    check(o["ok"] and o["duty"] == 1 and o["regs_full"] is False and set(o["regs"]) == {"204c", "2050", "2c80", "2c83", "2c8a", "2c90", "2c93", "2c9a"},
          "duty 1: ok, partial regs (the 8 fast-path registers)", sorted(o["regs"]))
    check(o["req"]["n"] >= 14 and o["writes"][0]["path"] == "guarded", "duty: fresh mode read + guarded write", o["req"])
    o, _ = h.cmd("duty-checked 50")
    check(o["ok"] and o["duty"] == 50 and o["regs_full"], "duty-checked 50")
    o, _ = h.cmd("duty-bracketed 60")
    check(o["ok"] and o["duty"] == 60 and [w["reg"] for w in o["writes"]] == ["2c80", "2c8a", "2c80"], "duty-bracketed 60")
    o, seen = h.cmd("ramp 60 98 300")
    check(o["ok"] and o["ramp"]["result"] == "done" and o["ramp"]["last"] == 98 and o["duty"] == 98, "ramp 60->98 done, ends at 98",
          o.get("ramp"))
    check(any(e.get("event") == "progress" for e in seen), "ramp progress events")
    o, _ = h.cmd("ramp 98 1 50 97")
    check(o["ok"] and o["ramp"]["n"] == 1 and o["duty"] == 1, "ramp step 97 (largest allowed)")
    o, _ = h.cmd("sample 20")
    check(o["ok"] and o["sample"]["n"] == 20 and not o["writes"], "sample 20 (read-only)")
    o, _ = h.cmd("cold-bright")
    check(o["ok"] and o["mode"] == "cold-bright", "cold-bright from cold-pwm")
    for c in ("duty 20", "duty-checked 20", "duty-bracketed 20", "ramp 20 30 100"):
        o, _ = h.cmd(c)
        check(o["refused"] and "needs cold-pwm or warm-pwm (state cold-bright)" in o["error"], f"{c} refused in cold-bright")
    o, _ = h.cmd("cold-on-bright")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already"), "cold-on-bright while bright: ok, no write")
    o, _ = h.cmd("cold-pwm")
    check(o["ok"] and o["mode"] == "cold-pwm" and o["duty"] == 1, "cold-pwm from bright at the kept duty")
    o, _ = h.cmd("cold-on-bright")
    check(o["ok"] and o["mode"] == "cold-bright", "cold-on-bright from cold-pwm")
    o, _ = h.cmd("warm-on")
    check(o["ok"] and o["mode"] == "warm-bright" and o["regs"]["204c"] & 4, "warm-on from cold-bright (off first, 204c bit 2 set)")
    o, _ = h.cmd("duty 30")
    check(o["refused"] and "state warm-bright" in o["error"], "duty refused while warm-bright")
    o, _ = h.cmd("cold-on-dim 25")
    check(o["ok"] and o["mode"] == "cold-pwm" and o["duty"] == 25, "cold-on-dim 25 from warm (warm off first)")
    o, _ = h.cmd("cold-on-dim 40")
    check(o["ok"] and o["duty"] == 40 and len(o["writes"]) == 1, "cold-on-dim 40 while cold-pwm: duty write only")
    o, _ = h.cmd("warm-on")
    check(o["ok"] and o["mode"] == "warm-bright", "warm-on from cold-pwm")
    o, _ = h.cmd("warm-on")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already"), "warm-on while warm: ok, no write")
    o, _ = h.cmd("warm-off")
    check(o["ok"] and o["mode"] == "off", "warm-off")
    o, _ = h.cmd("cold-on-bright")
    check(o["ok"] and o["mode"] == "cold-bright", "cold-on-bright from off")
    o, _ = h.cmd("off")
    check(o["ok"] and o["rest"] is True, "off -> rest")
    o, _ = h.cmd("sim-button-cycle")
    check(o["ok"] and not o["writes"], "sim-button-cycle at off (sim memory only)")
    o, _ = h.cmd("stop")
    check(o["ok"], "stop")
    o, _ = h.cmd("status")
    check(o["ok"] and o["rest"], "status")
    o, _ = h.cmd("bogus")
    check(o["refused"] and o["error"] == "unknown command", "unknown command refused")
    o, _ = h.cmd("quit")
    ex = h.exit_line()
    print("      " + ex_brief(ex))
    check(o["msg"] == "quitting" and ex.get("reason") == "quit" and ex.get("off_ok") and ex.get("sel2_restored"), "quit: exit quit, off ok, sel 2 restored")
    check(h.p.wait(10) == 0, "quit with the camera idle: exit code 0")

    print("\n=== A2 cold-boot state (power-up: PWM block and 0x2c05 read 00) ===")
    h = Helper("A2", {"LIGHTLAB_SIM_COLD_BOOT": "1"})
    r = h.first
    check(r.get("block") == "cold-boot" and r.get("rest") is False and r.get("mode") == "off", "ready: block cold-boot, mode off, rest false")
    cb = [k for k, v in r["can"].items() if v and v.startswith("camera was power-cycled")]
    check(set(cb) == {"cold-on-dim", "cold-on-bright", "warm-on-dim", "warm-on-bright", "warm-on"}, "can: every switch-on says 'camera was power-cycled'", cb)
    check(r["can"]["off"] is None, "can: off allowed")
    for c in ("cold-on-dim 30", "cold-on-bright", "warm-on", "warm-on-dim 30", "warm-on-bright"):
        o, _ = h.cmd(c)
        check(o["refused"] and o["error"].startswith("camera was power-cycled") and not o["writes"], f"{c} refused in cold-boot, nothing written")
    o, _ = h.cmd("duty 30")
    check(o["refused"] and "needs cold-pwm" in o["error"], "duty refused in cold-boot (needs cold-pwm)")
    o, _ = h.cmd("off")
    check(o["ok"] and not o["writes"] and o["block"] == "cold-boot" and o["regs"]["2c8a"] == 0, "off in cold-boot: no writes, 2c8a 00 left alone")
    o, _ = h.cmd("sim-button-cycle")
    check(o["ok"] and o["block"] == "button" and o["rest"] is True, "after the (sim) button cycle: block button, rest")
    o, _ = h.cmd("cold-on-dim 30")
    check(o["ok"] and o["mode"] == "cold-pwm", "cold-on-dim works after the button cycle")
    ex, rc = h.close()
    check(ex.get("reason") == "eof" and ex.get("off_ok") and rc == 0, "EOF: light off, exit 0")
    h = Helper("A2-status", {"LIGHTLAB_SIM_COLD_BOOT": "1"}, mode="status")
    st = h.first
    h.p.wait(10)
    check(st.get("event") == "status" and st.get("block") == "cold-boot" and h.p.returncode == 0, "status --sim reports block cold-boot")

    print("\n=== A2b init-blocks: software initialisation of the PWM blocks from the cold-boot state ===")
    h = Helper("A2b", {"LIGHTLAB_SIM_COLD_BOOT": "1", "LIGHTLAB_SIM_FW_STOP": "1"})
    check(h.first.get("block") == "cold-boot", "ready: block cold-boot")
    o, _ = h.cmd("init-blocks extra")
    check(o["refused"] and o["error"] == "usage: init-blocks" and not o["writes"], "init-blocks with an argument: usage, nothing sent")
    o, _ = h.cmd("init-blocks")
    init = [("2c81", 0, 4), ("2c84", 0, 0x63), ("2c8a", 0, 0x42), ("2c05", 0, 1), ("2c91", 0, 4), ("2c94", 0, 0x63), ("2c9a", 0, 0x42)]
    check(o["ok"] and [(w["reg"], w["pre"], w["new"]) for w in o["writes"]] == init and all(w["ok"] and w["rb"] == w["new"] for w in o["writes"]),
          "init-blocks: the seven init writes in firmware order, each read back", o["writes"])
    check(o["block"] == "button" and o["rest"] is True and o["mode"] == "off" and o["blocks"]["cold"]["block"] == "button" and o["blocks"]["warm"]["block"] == "button",
          "after init-blocks: mode off, rest, both blocks button")
    check(o["msg"].startswith("PWM blocks initialised") and not o["off_ran"], "init-blocks msg, no failure off", o["msg"])
    check(all(v is None for k, v in o["can"].items() if k in ("cold-on-dim", "warm-on-dim", "cold-on-bright", "warm-on-bright", "off")), "can: the switch-ons are allowed now", o["can"])
    o, _ = h.cmd("init-blocks")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already initialised"), "init-blocks again: ok, nothing written, already initialised", o["msg"])
    for c, m in (("cold-on-dim 50", "cold-pwm"), ("cold-bright", "cold-bright"), ("warm-on-dim 50", "warm-pwm")):
        o, _ = h.cmd(c)
        check(o["ok"] and o["mode"] == m, f"after init-blocks: {c} -> {m}", o.get("error"))
    o, _ = h.cmd("init-blocks")
    check(o["ok"] and not o["writes"], "init-blocks with the warm light on (initialised): no-op, nothing written")
    o, _ = h.cmd("off")
    check(o["ok"] and o["rest"], "off: rest")
    ex, rc = h.close()
    check(ex.get("reason") == "eof" and ex.get("off_ok") and rc == 0, "EOF: exit 0")
    h = Helper("A2c", {"LIGHTLAB_SIM_COLD_BOOT": "1", "LIGHTLAB_SIM_REGS": "2c8a:42"})
    o, _ = h.cmd("init-blocks")
    check(o["refused"] and o["error"].startswith("init-blocks refused: 0x2c8a reads 42") and not o["writes"], "partly initialised (0x2c8a 42): init-blocks refused, nothing written", o["error"])
    ex, rc = h.close()
    check(rc == 0, "A2c exit 0")

    print("\n=== A3 device stops answering mid-command (incident replay), reconnect, replug ===")
    devfile = os.path.join(tmp, "simdev-A3")
    open(devfile, "w").close()                      # empty = a fresh device
    env = {"LIGHTLAB_SIM_HANG_ON": "2050:04", "LIGHTLAB_SIM_DEVICE": devfile}
    h = Helper("A3", env)
    o, _ = h.cmd("cold-on-bright")
    ex = h.exit_line()
    h.p.wait(10)
    print("      " + ex_brief(ex))
    check(o and o["ok"] is False and o["error"].startswith("usb-error: ") and o["writes"][0]["rb"] == 4,
          "cold-on-bright: switch write read back 04, then usb-error", o and o.get("error"))
    f = (o or {}).get("fail") or {}
    check(f.get("kind") == "usb-error" and "status read after the command" in f.get("step", "") and f.get("ioreturn") == "0xe00002ed",
          "fail: kind usb-error, step 'status read after the command', ioreturn 0xe00002ed", f)
    check(bool((o or {}).get("off_fail")) and o.get("off_ran"), "one failure off attempt, which also failed (off_fail)", (o or {}).get("off_fail"))
    check(ex.get("reason") == "usb-error" and ex.get("off_ok") is False and h.p.returncode == 10, "exit usb-error, off NOT confirmed, code 10")
    check(open(devfile).read().startswith("hung"), "sim device file now says hung")
    h = Helper("A3-reconnect", env)
    r = h.first
    h.p.wait(10)
    print("      " + ex_brief(r))
    check(r.get("event") == "exit" and r.get("reason") == "usb-error" and (r.get("fail") or {}).get("step", "").startswith("startup: GET_LEN"),
          "reconnect without replug: exit usb-error at the GET_LEN check")
    with open(devfile, "w") as fh:
        fh.write("cold-boot\n")                     # the "replug": a power cycle
    h = Helper("A3-replug", env)
    r = h.first
    check(r.get("event") == "ready" and r.get("block") == "cold-boot", "after the replug: ready, block cold-boot")
    o, _ = h.cmd("sim-button-cycle")
    ex, rc = h.close()
    h = Helper("A3-persist", env)
    check(h.first.get("block") == "button", "register state persists across helper processes (sim device file)")
    h.close()

    print("\n=== A4 slow requests (round 13: a slow request that completes ends its command, it does not stop the helper) ===")
    h = Helper("A4-below", {"LIGHTLAB_SIM_SLOW_ON": "2c8a:1e:150"})
    h.cmd("cold-on-dim 20")
    o, _ = h.cmd("duty 30")
    check(o["ok"] and 150 <= o["req"]["slowest_ms"] < 200 and "0x1e" in o["req"]["slowest"] and not o.get("slow"), "150 ms request: below the limit, reported as slowest", o["req"])
    h.close()
    h = Helper("A4-slow", {"LIGHTLAB_SIM_SLOW_ON": "2c8a:1e:300"})
    h.cmd("cold-on-dim 20")
    o, _ = h.cmd("duty 30")
    sl = (o or {}).get("slow") or {}
    check(o and o["error"].startswith("slow: ") and o.get("slow_abort") is True and sl.get("kind") == "slow" and sl.get("completed") is True
          and sl.get("limit_ms") == 200 and sl.get("ms", 0) >= 300 and not o.get("fail"),
          "300 ms SET that completes: error 'slow: ', slow_abort, slow{kind slow, completed, limit 200}, no fail", sl)
    check(o and o.get("off_ran") is False and o.get("regs_fresh") is False, "slow: no failure off; registers marked not fresh (last known)")
    o2, seen = h.cmd("status")
    check(o2 and o2.get("ok") and o2.get("duty") == 30 and o2.get("settle_wait_ms", 0) >= 800 and not [x for x in seen if x.get("event") == "exit"],
          "slow: the helper keeps serving; the next command waits the pause, then reads (the slow write had completed: duty 30)", o2 and brief(o2))
    ex, rc = h.close()
    print("      " + ex_brief(ex))
    check(ex.get("reason") == "eof" and ex.get("off_ok") is True and ex.get("sel2_restored") is True and rc == 0, "slow: normal end later (eof, off ok, sel 2 restored, code 0)")
    h = Helper("A4-startup", {"LIGHTLAB_SIM_SLOW_AT": "10:250"})
    r = h.first
    check(r.get("event") == "ready" and r.get("init") is False and "slow" in str(r.get("msg")), "slow request at startup: ready (no exit), init false, msg says slow", r.get("msg"))
    o, _ = h.cmd("status")
    check(o and o.get("ok") and o.get("init") is True, "slow at startup: the first command does the init after the pause", o and brief(o))
    ex, rc = h.close()
    check(rc == 0 and ex.get("sel2_restored") is True, "slow at startup: normal end, sel 2 restored", rc)
    h = Helper("A4-env", {"LIGHTLAB_WATCHDOG_MS": "100", "LIGHTLAB_SIM_SLOW_ON": "2c8a:1e:150"})
    check(h.first.get("watchdog_ms") == 100, "LIGHTLAB_WATCHDOG_MS=100 reported in ready")
    h.cmd("cold-on-dim 20")
    o, _ = h.cmd("duty 30")
    check(o and o.get("slow_abort") is True and (o.get("slow") or {}).get("limit_ms") == 100, "150 ms request is slow against a 100 ms limit")
    ex, rc = h.close()
    check(rc == 0, "LIGHTLAB_WATCHDOG_MS=100: normal end", rc)
    h = Helper("A4-timeout", {"LIGHTLAB_SIM_SLOW_ON": "2c8a:1e:2000"})
    h.cmd("cold-on-dim 20")
    o, _ = h.cmd("duty 30")
    ex = h.exit_line()
    h.p.wait(10)
    print("      " + ex_brief(ex))
    f = (o or {}).get("fail") or {}
    check(o and o["error"].startswith("usb-error: ") and f.get("kind") == "usb-error" and f.get("ioreturn") == "0xe00002d6" and 1400 <= f.get("ms", 0) < 1700,
          "a request that does not complete within the USB timeout (1500 ms): usb-error (kIOReturnTimeout), not 'slow'", f)
    check(o and o.get("off_ran") and ex.get("reason") == "usb-error" and h.p.returncode == 10 and ex.get("sel2_restored") is True,
          "timeout: failure off ran, exit usb-error code 10; selector 2 restored because the failure off completed", ex_brief(ex))
    p = subprocess.run([HELPER, "serve", "--sim"], env={**clean_env(), **tr({"LIGHTLAB_WATCHDOG_MS": "5"})}, capture_output=True, text=True, timeout=10)
    check(p.returncode == 1 and "20..1400" in p.stderr, "LIGHTLAB_WATCHDOG_MS out of range: refuses to start")

    print("\n=== A5 USB failure mid-ramp, read-back mismatch, SIGTERM mid-ramp ===")
    h = Helper("A5-fail", {"LIGHTLAB_SIM_FAIL_AT": "330"})
    h.cmd("cold-on-dim 10")
    o, seen = h.cmd("ramp 10 90 2000")
    ex = h.exit_line()
    h.p.wait(10)
    f = (o or {}).get("fail") or {}
    check(o and o["ramp"]["result"] == "usb-error" and "write cold duty" in f.get("step", "") and f.get("req_no", 0) > 0,
          "ramp: usb-error with the failing step and request number", f)
    check(ex.get("reason") == "usb-error" and h.p.returncode == 10, "exit usb-error after the ramp failure")
    h = Helper("A5-mismatch", {"LIGHTLAB_SIM_DROP_WRITES": "2c80"})
    o, _ = h.cmd("cold-on-dim 30")
    check(o["ok"] is False and o["off_ran"] and "read-back" in o["error"], "dropped 0x2c80 write: mismatch -> failure off")
    o, _ = h.cmd("status")
    check(o["ok"] and o["mode"] == "off", "helper keeps serving after a mismatch")
    h.close()
    h = Helper("A5-term")
    h.cmd("cold-on-dim 10")
    h.nid += 1
    h.p.stdin.write(f"{h.nid} ramp 10 90 3000\n")
    h.p.stdin.flush()
    time.sleep(0.6)
    h.p.send_signal(signal.SIGTERM)
    seen = []
    while True:
        o = h.next(20)
        seen.append(o)
        if o.get("event") in ("exit", "eof", "timeout"):
            break
    h.p.wait(10)
    resp = [x for x in seen if x.get("id") == h.nid and "event" not in x]
    check(resp and resp[0]["ramp"]["result"] == "signal" and seen[-1].get("reason") == "signal" and seen[-1].get("off_ok"),
          "SIGTERM mid-ramp: ramp result signal, exit signal, light off")

    part_a6(tmp)
    part_a9(tmp)


def wl(o):
    """The sent writes of a response as 'reg pre->new' (hex)."""
    return ["%s %02x->%02x" % (w["reg"], w["pre"], w["new"]) for w in (o or {}).get("writes", []) if w.get("sent")]


class BothOn:
    """Replays the writes of every response on a copy of the registers; at no point may 0x2050 bit 2 (cold switch) and
    0x204c bit 2 (warm switch) both be set."""
    def __init__(self):
        self.regs, self.bad = {}, []

    def feed(self, label, o):
        if not o:
            return
        if o.get("regs"):
            if o.get("regs_full"):
                self.regs = dict(o["regs"])
            else:
                self.regs.update(o["regs"])
        # writes are applied on top of the registers read BEFORE the command: approximate with the pre values
        for w in o.get("writes", []):
            if w.get("sent"):
                self.regs[w["reg"]] = w["new"]
                if self.regs.get("2050", 0) & 4 and self.regs.get("204c", 0) & 4:
                    self.bad.append((label, w["reg"], w["pre"], w["new"]))


def part_a9(tmp):
    print("\n=== A9 warm-channel dimming (lightlab-5) ===")
    h = Helper("A9")
    bo = BothOn()

    def go(c, label=None):
        o, _ = h.cmd(c)
        bo.feed(label or c, o)
        return o

    o = go("status")
    check(o["channel"] == "off" and o["mode"] == "off" and o["blocks"]["cold"]["mode"] == "off" and o["blocks"]["warm"]["mode"] == "off"
          and o["blocks"]["cold"]["block"] == "button" and o["blocks"]["warm"]["block"] == "button" and o["blocks"]["warm"]["duty"] == 66,
          "status at rest: channel off, blocks cold/warm off, block button, warm duty 66", o.get("blocks"))
    check(list(o["can"]) == ["cold-on-dim", "cold-on-bright", "cold-bright", "cold-pwm", "warm-on-dim", "warm-on-bright", "warm-on",
                             "warm-bright", "warm-pwm", "duty", "duty-checked", "duty-bracketed", "ramp", "warm-off", "off"],
          "can: 15 keys in contract order", list(o["can"]))
    check(o["can"]["warm-on-dim"] is None and o["can"]["warm-on-bright"] is None and o["can"]["warm-on"] is None
          and o["can"]["warm-bright"] and o["can"]["warm-pwm"] and o["can"]["duty"],
          "can at rest: warm-on-dim/-bright/warm-on allowed; warm-bright, warm-pwm, duty refused with a reason")
    # refusals before anything is on
    for c in ("warm-on-dim 0", "warm-on-dim 99", "warm-on-dim", "warm-on-dim x"):
        o = go(c)
        check(o["refused"] and o["error"].startswith("usage") and not o["writes"], f"{c}: usage refusal, nothing written")
    for c in ("warm-bright", "warm-pwm", "duty 30", "duty-checked 30", "duty-bracketed 30", "ramp 1 10 100"):
        o = go(c)
        check(o["refused"] and not o["writes"], f"{c} refused while off, nothing written", o.get("error"))
    # warm-on-dim from off
    o = go("warm-on-dim 30")
    check(o["ok"] and o["mode"] == "warm-pwm" and o["channel"] == "warm" and o["duty"] == 30, "warm-on-dim 30 from off: warm-pwm, channel warm, duty 30", brief(o))
    check(wl(o) == ["2c9a 42->1e", "2c93 00->03", "204c 00->04", "2c90 00->01"], "warm-on-dim from off: order duty, 2c93, 204c, 2c90", wl(o))
    check(o["regs"]["204c"] & 4 and o["regs"]["2c90"] == 1 and o["regs"]["2c93"] == 3 and o["regs"]["2c9a"] == 30 and not o["regs"]["2050"] & 4,
          "warm-on-dim: registers as expected, cold switch off")
    check(o["blocks"]["warm"] == {"mode": "pwm", "duty": 30, "block": "button"} and o["blocks"]["cold"]["mode"] == "off", "blocks: warm pwm duty 30, cold off", o["blocks"])
    check(o["can"]["duty"] is None and o["can"]["ramp"] is None and o["can"]["warm-bright"] is None and str(o["can"]["warm-pwm"]).startswith("already")
          and o["can"]["warm-off"] is None, "can in warm-pwm: duty/ramp/warm-bright/warm-off allowed, warm-pwm 'already'", o["can"])
    o = go("cold-bright")
    check(o["refused"] and not o["writes"], "cold-bright refused in warm-pwm", o.get("error"))
    o = go("cold-pwm")
    check(o["refused"] and not o["writes"], "cold-pwm refused in warm-pwm", o.get("error"))
    # duty family acts on the warm channel
    o = go("duty 50")
    check(o["ok"] and o["duty"] == 50 and wl(o) == ["2c9a 1e->32"] and o["regs_full"] is False
          and set(o["regs"]) == {"204c", "2050", "2c80", "2c83", "2c8a", "2c90", "2c93", "2c9a"}, "duty 50 in warm-pwm: only 0x2c9a written, 8-register fast path", wl(o))
    o = go("duty-checked 55")
    check(o["ok"] and o["duty"] == 55 and wl(o) == ["2c9a 32->37"] and o["regs_full"], "duty-checked 55 in warm-pwm: 0x2c9a", wl(o))
    o = go("duty-bracketed 60")
    check(o["ok"] and o["duty"] == 60 and wl(o) == ["2c90 01->00", "2c9a 37->3c", "2c90 00->01"], "duty-bracketed 60 in warm-pwm: 2c90, 2c9a, 2c90", wl(o))
    o, seen = h.cmd("ramp 60 98 300")
    bo.feed("ramp", o)
    check(o["ok"] and o["ramp"]["result"] == "done" and o["ramp"]["last"] == 98 and o["duty"] == 98 and o["regs"]["2c9a"] == 98
          and all(w["reg"] == "2c9a" for w in o["writes"]), "ramp 60->98 in warm-pwm: done, only 0x2c9a", o.get("ramp"))
    check(any(e.get("event") == "progress" for e in seen), "ramp progress events on the warm channel")
    o = go("duty 99")
    check(o["refused"] and o["error"].startswith("usage"), "duty 99 refused (usage)")
    # warm-on-dim while warm-pwm: duty only
    o = go("warm-on-dim 40")
    check(o["ok"] and wl(o) == ["2c9a 62->28"] and o["duty"] == 40, "warm-on-dim 40 from warm-pwm: duty write only", wl(o))
    # mode switches
    o = go("warm-bright")
    check(o["ok"] and o["mode"] == "warm-bright" and wl(o) == ["2c90 01->00", "2c93 03->00"] and o["channel"] == "warm", "warm-bright from warm-pwm: 2c90 01->00, 2c93 03->00", wl(o))
    for c in ("duty 20", "duty-checked 20", "duty-bracketed 20", "ramp 20 30 100"):
        o = go(c)
        check(o["refused"] and "warm-bright" in o["error"] and not o["writes"], f"{c} refused in warm-bright", o.get("error"))
    o = go("warm-bright")
    check(o["refused"] or (o["ok"] and not o["writes"]), "warm-bright again: refused or an ok no-op, nothing written", brief(o))
    o = go("warm-pwm")
    check(o["ok"] and o["mode"] == "warm-pwm" and wl(o) == ["2c93 00->03", "2c90 00->01"] and o["duty"] == 40, "warm-pwm from warm-bright: 2c93 00->03, 2c90 00->01, duty kept", wl(o))
    o = go("warm-pwm")
    check(not o["writes"], "warm-pwm again: nothing written ('already')", brief(o))
    o = go("warm-on-bright")
    check(o["ok"] and o["mode"] == "warm-bright" and wl(o) == ["2c90 01->00", "2c93 03->00"], "warm-on-bright from warm-pwm: 2c90 01->00, 2c93 03->00", wl(o))
    o = go("warm-on-bright")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already"), "warm-on-bright while warm-bright: ok no-op 'already'", o.get("msg"))
    o = go("warm-on")
    check(o["ok"] and not o["writes"] and o["cmd"] == "warm-on" and o["msg"].startswith("already"), "warm-on alias while warm-bright: ok no-op, cmd echoes warm-on", brief(o))
    o = go("warm-on-dim 20")
    check(o["ok"] and o["mode"] == "warm-pwm" and wl(o) == ["2c9a 42->14", "2c93 00->03", "2c90 00->01"] or
          (o["ok"] and o["mode"] == "warm-pwm" and [x.split()[0] for x in wl(o)] == ["2c9a", "2c93", "2c90"]),
          "warm-on-dim 20 from warm-bright: duty, 2c93, 2c90 (no switch write)", wl(o))
    # warm-off from warm-pwm: switch first, then enable; mode and duty left
    o = go("warm-off")
    check(o["ok"] and [x.split()[0] for x in wl(o)] == ["204c", "2c90"] and o["channel"] == "off" and o["mode"] == "off"
          and o["regs"]["2c93"] == 3 and o["regs"]["2c9a"] == 20 and o["regs"]["2c90"] == 0, "warm-off from warm-pwm: 204c then 2c90, 2c93 and duty left", wl(o))
    o = go("warm-off")
    check(o["ok"] and not o["writes"] and o["msg"].startswith("already off"), "warm-off again: already off, no write")
    # warm-on-bright from off with 2c93 = 03 leftover
    o = go("warm-on-bright")
    check(o["ok"] and o["mode"] == "warm-bright" and wl(o)[0] == "2c93 03->00" and [x.split()[0] for x in wl(o)] == ["2c93", "204c"],
          "warm-on-bright from off with 2c93 = 03 left: 2c93 03->00, 204c", wl(o))
    o = go("warm-off")
    check(o["ok"] and o["mode"] == "off" and [x.split()[0] for x in wl(o)] == ["204c"], "warm-off from warm-bright: switch only", wl(o))
    o = go("warm-on-bright")
    check(o["ok"] and [x.split()[0] for x in wl(o)] == ["204c"], "warm-on-bright from off (2c93 already 00): switch only", wl(o))
    o = go("warm-off")
    # warm-on-dim from off with leftovers: 2c93 stays 00 here, duty is 0x14
    o = go("warm-on-dim 25")
    check(o["ok"] and [x.split()[0] for x in wl(o)] == ["2c9a", "2c93", "204c", "2c90"], "warm-on-dim 25 from off: 2c9a, 2c93, 204c, 2c90", wl(o))
    o = go("warm-off")
    o = go("warm-on-dim 25")
    check(o["ok"] and [x.split()[0] for x in wl(o)] == ["204c", "2c90"], "warm-on-dim 25 from off with 2c93 = 03 and duty 25 left: only 204c, 2c90", wl(o))
    # off from warm-pwm restores everything
    o = go("warm-on-dim 33")
    o = go("off")
    check(o["ok"] and o["rest"] is True and o["regs"]["2c90"] == 0 and o["regs"]["2c93"] == 0 and o["regs"]["2c9a"] == 0x42 and not o["regs"]["204c"] & 4,
          "off from warm-pwm: rest, 2c90 00, 2c93 00, 2c9a 42, warm switch off", wl(o))
    check([x.split()[0] for x in wl(o)] == ["204c", "2c90", "2c93", "2c9a"], "off from warm-pwm: order warm switch, enable, mode, duty", wl(o))
    o = go("off")
    check(o["ok"] and not o["writes"], "off at rest: nothing written")
    # channel switches
    o = go("cold-on-dim 30")
    check(o["ok"] and o["channel"] == "cold" and o["mode"] == "cold-pwm" and o["blocks"]["cold"]["mode"] == "pwm", "cold-on-dim 30 from rest: cold channel")
    o = go("warm-on-dim 35")
    ws = wl(o)
    check(o["ok"] and o["channel"] == "warm" and o["mode"] == "warm-pwm" and o["duty"] == 35 and o["regs"]["2c80"] == 0 and o["regs"]["2c83"] == 0 and o["regs"]["2c8a"] == 0x42
          and not o["regs"]["2050"] & 4, "warm-on-dim from cold-pwm: cold fully off first (2050, 2c80, 2c83, 2c8a back to rest), then warm-pwm", ws)
    check(ws.index("2050 04->00") < [i for i, x in enumerate(ws) if x.startswith("204c")][0], "cold switch off before the warm switch on", ws)
    o = go("cold-on-dim 45")
    ws = wl(o)
    check(o["ok"] and o["channel"] == "cold" and o["mode"] == "cold-pwm" and o["duty"] == 45 and o["regs"]["2c90"] == 0 and o["regs"]["2c93"] == 0
          and o["regs"]["2c9a"] == 0x42 and not o["regs"]["204c"] & 4, "cold-on-dim from warm-pwm: warm fully off first (204c, 2c90, 2c93, 2c9a back to rest), then cold-pwm", ws)
    check([i for i, x in enumerate(ws) if x.startswith("204c")][0] < ws.index("2050 00->04"), "warm switch off before the cold switch on", ws)
    o = go("warm-on-bright")
    check(o["ok"] and o["mode"] == "warm-bright" and o["regs"]["2c80"] == 0 and o["regs"]["2c83"] == 0 and not o["regs"]["2050"] & 4, "warm-on-bright from cold-pwm: cold off first", wl(o))
    o = go("cold-on-bright")
    check(o["ok"] and o["mode"] == "cold-bright" and not o["regs"]["204c"] & 4, "cold-on-bright from warm-bright: warm off first", wl(o))
    o = go("warm-on")
    check(o["ok"] and o["mode"] == "warm-bright" and o["cmd"] == "warm-on" and not o["regs"]["2050"] & 4, "warm-on from cold-bright: cold off first, cmd echoes warm-on", wl(o))
    o = go("cold-on-dim 20")
    o = go("warm-on-dim 20")
    o = go("off")
    check(o["ok"] and o["rest"] is True, "off after the channel switches: rest")
    check(not bo.bad, "at no point were 0x2050 bit 2 and 0x204c bit 2 both set (replayed writes)", bo.bad[:3])
    ex, rc = h.close()
    check(rc == 0 and ex.get("off_ok") and ex.get("sel2_restored"), "A9: normal end, exit 0")

    print("\n=== A9b warm refusals: cold-boot, warm block not button-like, 0x2040, clock ===")
    h = Helper("A9-cold-boot", {"LIGHTLAB_SIM_COLD_BOOT": "1"})
    r = h.first
    check(r.get("block") == "cold-boot" and r["blocks"]["warm"]["block"] == "cold-boot" and r["channel"] == "off", "cold-boot: block cold-boot, blocks.warm.block cold-boot, channel off", r.get("blocks"))
    for c in ("warm-on-dim 30", "warm-on-bright", "warm-on"):
        o, _ = h.cmd(c)
        check(o["refused"] and o["error"].startswith("camera was power-cycled") and not o["writes"], f"{c} refused in cold-boot, nothing written")
    o, _ = h.cmd("off")
    check(o["ok"] and not o["writes"], "off in cold-boot: nothing written")
    h.close()
    for label, regs, text in (("warm block 0x2c94 = 00", "2c94:00", "warm block"), ("warm block 0x2c91 = 05", "2c91:05", "warm block"),
                              ("warm block 0x2c95 = 01", "2c95:01", "warm block"), ("warm block 0x2c9b = 01", "2c9b:01", "warm block"),
                              ("0x2040 = 40", "2040:40", "2040"), ("clock 0x2c05 = 00", "2c05:00", "2c05"), ("0x20ff = 0e", "20ff:0e", "20ff"),
                              ("0x2c9a = 00", "2c9a:00", "2c9a"), ("0x2c9a = 63", "2c9a:63", "2c9a")):
        h = Helper("A9-" + label.replace(" ", "_").replace("=", ""), {"LIGHTLAB_SIM_REGS": regs})
        o, _ = h.cmd("status")
        o2, _ = h.cmd("warm-on-dim 30")
        check(o2["refused"] and not o2["writes"] and h.audit_n() > 0, f"{label}: warm-on-dim refused, nothing written", o2.get("error"))
        o3, _ = h.cmd("warm-on-bright")
        print("      warm-on-bright with " + label + ": " + brief(o3))
        check(not o3["writes"] or o3["ok"], f"{label}: warm-on-bright either refused with no write or ok", o3.get("error"))
        if label.startswith("warm block 0x2c94") or label.startswith("0x2040") or label.startswith("0x2c9a = 00"):
            check(o["can"]["warm-on-dim"] is not None, f"{label}: can['warm-on-dim'] carries a reason", o["can"]["warm-on-dim"])
        h.close()

    print("\n=== A9c firmware stream stop with warm leftovers (LIGHTLAB_SIM_FW_STOP=1) ===")
    sf = os.path.join(tmp, "stream-A9c")
    write_stream_file(sf, "idle")
    h = Helper("A9c-fwstop", {"LIGHTLAB_SIM_STREAM": sf, "LIGHTLAB_SIM_FW_STOP": "1"})
    o, _ = h.cmd("warm-on-dim 30")
    check(o["ok"] and o["mode"] == "warm-pwm", "warm-on-dim 30 before the stream")
    write_stream_file(sf, "running")
    time.sleep(0.4)
    write_stream_file(sf, "idle")
    time.sleep(0.3)
    o, _ = h.cmd("status")
    rg = o["regs"]
    check(o["ok"] and o["mode"] == "off" and not rg["204c"] & 4 and not rg["2c90"] & 1 and rg["2c93"] == 3 and rg["2c9a"] == 30,
          "after the stream: the firmware switched the warm light off (204c bit 2, 2c90 bit 0 clear), 2c93 = 03 and 2c9a = 1e left", rg)
    o, _ = h.cmd("after-video")
    check(o["ok"] and wl(o) == ["2c93 03->00", "2c9a 1e->42"] and o["rest"] is True and o.get("off_ran") is False, "after-video: 2c93 03->00, 2c9a 1e->42 (warm back to rest)", wl(o))
    o, _ = h.cmd("after-video")
    check(o["ok"] and not o["writes"], "after-video again: read only")
    # cold and warm leftovers together are not a legal pattern (only one channel can have been on): cold first, then warm if both
    h.close()
    h = Helper("A9c-fwstop2", {"LIGHTLAB_SIM_STREAM": sf, "LIGHTLAB_SIM_FW_STOP": "1"})
    h.cmd("cold-on-dim 22")
    write_stream_file(sf, "running"); time.sleep(0.3); write_stream_file(sf, "idle"); time.sleep(0.3)
    o, _ = h.cmd("after-video")
    check(o["ok"] and wl(o) == ["2c83 03->00", "2c8a 16->42"] and o["rest"] is True, "after-video with cold leftovers still works (cold first)", wl(o))
    h.cmd("warm-on-dim 22")
    write_stream_file(sf, "running"); time.sleep(0.3); write_stream_file(sf, "idle"); time.sleep(0.3)
    o, _ = h.cmd("after-video")
    check(o["ok"] and wl(o) == ["2c93 03->00", "2c9a 16->42"] and o["rest"] is True, "after-video with warm leftovers works after a cold round", wl(o))
    h.close()

    print("\n=== A9d LIGHTLAB_SIM_W3_TOGGLE=1 (0x204c bit 3 alternates on reads while warm PWM is on) ===")
    h = Helper("A9d-w3", {"LIGHTLAB_SIM_W3_TOGGLE": "1"})
    o, _ = h.cmd("warm-on-dim 30")
    check(o["ok"] and o["mode"] == "warm-pwm", "w3 toggle: warm-on-dim 30 ok", brief(o))
    seen3 = set()
    for i in range(6):
        o, _ = h.cmd("status")
        seen3.add(o["regs"]["204c"] & 8)
        check(o["ok"] and o["mode"] == "warm-pwm", f"w3 toggle: status {i + 1} ok, mode warm-pwm", brief(o))
    check(seen3 == {0, 8}, "w3 toggle: 0x204c bit 3 does alternate across status reads", seen3)
    for c in ("duty 45", "duty 46", "duty 47", "duty-checked 48", "duty-bracketed 49", "warm-bright", "warm-pwm", "warm-on-dim 31", "duty 32", "ramp 32 40 200"):
        o, _ = h.cmd(c)
        check(o["ok"] and not o.get("off_ran") and "mismatch" not in str(o.get("error")), f"w3 toggle: {c} succeeds, no false mismatch", brief(o))
    o, _ = h.cmd("warm-off")
    check(o["ok"] and o["mode"] == "off", "w3 toggle: warm-off succeeds")
    h.cmd("warm-on-dim 30")
    o, _ = h.cmd("off")
    check(o["ok"] and o["rest"] is True and not o.get("off_ran"), "w3 toggle: off succeeds from warm-pwm, rest", brief(o))
    h.cmd("warm-on-dim 30")
    o, _ = h.cmd("cold-on-dim 30")
    check(o["ok"] and o["channel"] == "cold", "w3 toggle: cold-on-dim from warm-pwm succeeds", brief(o))
    ex, rc = h.close()
    check(rc == 0 and ex.get("off_ok") is True, "w3 toggle: exit 0, off ok")

    print("\n=== A9e warm failure paths ===")
    h = Helper("A9e-drop", {"LIGHTLAB_SIM_DROP_WRITES": "2c90"})
    o, _ = h.cmd("warm-on-dim 30")
    check(o["ok"] is False and o["off_ran"] and "read-back" in o["error"], "dropped 0x2c90 write: mismatch -> failure off", brief(o))
    o, _ = h.cmd("status")
    check(o["ok"] and o["mode"] == "off" and o["regs"]["2c9a"] == 0x42 and o["regs"]["2c93"] == 0, "after the failure off: warm block back at rest (2c93 00, 2c9a 42)", o["regs"])
    h.close()
    h = Helper("A9e-drop2", {"LIGHTLAB_SIM_DROP_WRITES": "2c9a"})
    o, _ = h.cmd("warm-on-dim 30")
    check(o["ok"] is False and not o["regs"]["204c"] & 4, "dropped 0x2c9a write: mismatch, warm light not on", brief(o))
    h.close()



def is_stream_refusal(o):
    return bool(o) and o.get("ok") is False and o.get("refused") is True and str(o.get("error", "")).startswith("stream:")


def part_a6(tmp):
    print("\n=== A6 the stream gate (helper level, sim stream file) ===")
    sf = os.path.join(tmp, "stream-A6")
    write_stream_file(sf, "running")
    h = Helper("A6-startup-running", {"LIGHTLAB_SIM_STREAM": sf})
    r = h.first
    print("      ready: " + json.dumps({k: r.get(k) for k in ("init", "mode", "regs", "sel2_orig", "msg", "stream")})[:300])
    check(r.get("event") == "ready" and r.get("init") is False and r.get("regs") is None and r.get("mode") == "unknown"
          and r.get("sel2_orig") is None, "startup with video running: ready, init false, regs null, mode unknown, sel2_orig null")
    check(all(isinstance(v, str) and v.startswith("stream") for v in (r.get("can") or {}).values()) and bool(r.get("can")),
          "startup with video running: every can entry says stream: ...", r.get("can"))
    check(r.get("msg") == "light state not read: video running or unknown", "startup msg: light state not read: video running or unknown", r.get("msg"))
    check(h.audit_n() == 0, "startup with video running: zero requests reached the camera", h.audit_n())
    for c in ("status", "cold-on-dim 30", "off", "sample 10", "cold-on-bright"):
        o, _ = h.cmd(c)
        check(is_stream_refusal(o) and "no camera request sent" in o["error"] and not o["writes"] and o.get("regs_fresh") is False,
              f"{c}: refused 'stream: ...; no camera request sent', no writes, regs_fresh false", o and o.get("error"))
    check(h.audit_n() == 0, "five refused commands: still zero requests reached the camera", h.audit_n())
    o, _ = h.cmd("stop")
    check(o is not None and h.audit_n() == 0, "stop while video runs: answered, no request reached the camera")
    write_stream_file(sf, "idle")
    o, _ = h.cmd("status")
    check(o["ok"] and o.get("init") is True and o.get("regs") and o.get("mode") == "off", "video gone: first command does the deferred startup (init true, regs read)", brief(o))
    n_idle = h.audit_n()
    check(n_idle > 0, "deferred startup reached the camera only now", n_idle)
    o, _ = h.cmd("cold-on-dim 30")
    check(o["ok"] and o["mode"] == "cold-pwm", "cold-on-dim after the deferred startup")
    n1 = h.audit_n()
    write_stream_file(sf, "running")
    for c in ("duty 40", "duty-checked 40", "ramp 30 60 100", "sample 10", "status", "cold-bright", "warm-on", "off",
              "warm-on-dim 30", "warm-on-bright", "warm-bright", "warm-pwm", "warm-off"):
        o, _ = h.cmd(c)
        check(is_stream_refusal(o), f"{c} while video runs: refused", o and o.get("error"))
    check(h.audit_n() == n1, "13 refused commands: no request reached the camera", (h.audit_n(), n1))
    write_stream_file(sf, "error")
    o, _ = h.cmd("duty 41")
    check(is_stream_refusal(o) and h.audit_n() == n1, "stream query error (unknown): refused, nothing reached the camera")
    os.unlink(sf)
    o, _ = h.cmd("duty 42")
    check(is_stream_refusal(o) and h.audit_n() == n1, "stream file missing (unknown): refused, nothing reached the camera")
    write_stream_file(sf, "idle")
    o, _ = h.cmd("duty 43")
    check(o["ok"] and o["duty"] == 43, "idle again: the helper kept serving (a closed gate is not a failure)")
    write_stream_file(sf, "running")
    n2 = h.audit_n()
    ex, rc = h.close()
    print("      " + json.dumps({k: ex.get(k) for k in ("reason", "off_ok", "sel2_restored", "light_left_as_is", "off_skipped")}) + f" code={rc}")
    check(rc == 11 and ex.get("light_left_as_is") is True and ex.get("off_ok") is None and ex.get("sel2_restored") is None
          and str(ex.get("off_skipped", "")).startswith("stream:"),
          "EOF while video runs: no off, no sel 2 restore, light_left_as_is true, exit code 11")
    check(h.audit_n() == n2, "shutdown with video running: no request reached the camera", (h.audit_n(), n2))

    # flips at chosen request numbers (LIGHTLAB_SIM_STREAM_AT: written just before the gate check of request k)
    outcomes = {}
    for k in (2, 5, 9, 14, 20, 27, 35, 50, 70, 100):
        write_stream_file(sf, "idle")
        h = Helper(f"A6-flip-{k}", {"LIGHTLAB_SIM_STREAM": sf, "LIGHTLAB_SIM_STREAM_AT": f"{k}:running"})
        r = h.first
        o, _ = h.cmd("cold-on-dim 30")
        o2, _ = h.cmd("ramp 30 60 200") if o and o.get("ok") else (None, None)
        o3, _ = h.cmd("status")
        kind = "startup" if r.get("init") is False else ("abort" if o and o.get("stream_abort") else
                                                        ("refused" if is_stream_refusal(o) else "after"))
        outcomes[kind] = outcomes.get(kind, 0) + 1
        ok = True
        if o and o.get("stream_abort"):
            ok = o.get("ok") is False and o.get("refused") is False and o.get("off_ran") is False and "light left as is" in o.get("error", "")
        check(ok and (o3 is None or is_stream_refusal(o3) or o3.get("ok")), f"flip at request {k}: outcome {kind}, no failure off, helper still serving",
              (o and o.get("error"), o3 and o3.get("error")))
        stray = [a for a in audit_read(h.audit) if a.get("stream") != "idle"]
        check(not stray, f"flip at request {k}: no request reached the camera while the stream was not idle", stray[:2])
        ex, rc = h.close()
        check(rc in (0, 11), f"flip at request {k}: clean exit (0 idle / 11 video running), never 10 or 13", rc)
    print("      flip outcomes: " + json.dumps(outcomes))

    print("\n=== A7 stream-state and stream-watch (no device, no lock) ===")
    for val, code in (("idle", 0), ("running", 3), ("error", 4)):
        write_stream_file(sf, val)
        p = subprocess.run([HELPER, "stream-state", "--sim"], env={**clean_env(), **tr({"LIGHTLAB_SIM_STREAM": sf, "LIGHTLAB_SIM_AUDIT": new_audit("A7-state")})},
                           capture_output=True, text=True, timeout=10)
        try:
            o = json.loads(p.stdout.strip().splitlines()[0])
        except (ValueError, IndexError):
            o = {}
        want = {"idle": "idle", "running": "running", "error": "unknown"}[val]
        check(p.returncode == code and o.get("state") == want and o.get("event") == "stream", f"stream-state --sim ({val}): exit {code}, state {want}", (p.returncode, p.stdout[:120]))
    os.unlink(sf)
    p = subprocess.run([HELPER, "stream-state", "--sim"], env={**clean_env(), **tr({"LIGHTLAB_SIM_STREAM": sf})}, capture_output=True, text=True, timeout=10)
    check(p.returncode == 4, "stream-state --sim with a missing file: unknown, exit 4", p.returncode)
    write_stream_file(sf, "idle")
    w = subprocess.Popen([HELPER, "stream-watch", "--sim", "50"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         text=True, env={**clean_env(), **tr({"LIGHTLAB_SIM_STREAM": sf})})
    wq = queue.Queue()
    threading.Thread(target=lambda: [wq.put(json.loads(x)) for x in w.stdout if x.strip()], daemon=True).start()
    first = wq.get(timeout=5)
    check(first.get("state") == "idle", "stream-watch: first line is the current state (idle)", first)
    time.sleep(0.2)
    write_stream_file(sf, "running")
    seen_run = None
    end = time.time() + 2
    while time.time() < end and seen_run is None:
        try:
            x = wq.get(timeout=0.5)
        except queue.Empty:
            continue
        if x.get("state") == "running":
            seen_run = x
    check(seen_run is not None, "stream-watch: a line when the state changes to running (within 2 s at 50 ms)")
    hb = None
    end = time.time() + 2.5
    while time.time() < end and hb is None:
        try:
            x = wq.get(timeout=0.5)
        except queue.Empty:
            continue
        if x.get("hb"):
            hb = x
    check(hb is not None, "stream-watch: heartbeat line (hb true) within 2.5 s")
    w.stdin.close()
    try:
        rc = w.wait(5)
    except subprocess.TimeoutExpired:
        w.kill()
        rc = None
    check(rc == 0, "stream-watch: exits 0 on EOF on stdin", rc)


# ------------------------------------------------------------------ server driver (Part B)

class Server:
    def __init__(self, port, log_dir, env=None, name="B", idle_wait=6):
        e = clean_env()
        self.name = name
        self.audit = new_audit("server-" + name)
        # server.py reads and passes on the LEGACY names, on both targets (gusgu accepts them: legacy-name support under test)
        e["LIGHTLAB_SIM_AUDIT"] = self.audit
        e.update(LEGACY_SETTLE)
        e.update(env or {})
        assert port != 8765, "8765 is the user's live light lab server"
        self.base = f"http://127.0.0.1:{port}"
        args = [sys.executable, SERVER, "--sim", "--port", str(port), "--log-dir", log_dir, "--helper", HELPER]   # --sim is not optional
        self.p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=e)
        self.out = []
        threading.Thread(target=self._read, daemon=True).start()
        end = time.time() + 20
        while time.time() < end:
            try:
                st, _ = self.http("GET", "/api/state")
                if st == 200:
                    break
            except OSError:
                pass
            time.sleep(0.2)
        self.log_file = None
        for line in self.out:
            if line.startswith("log: "):
                self.log_file = line[5:].strip()
        self.wait_eff("idle", idle_wait)

    def _read(self):
        for line in self.p.stdout:
            self.out.append(line.rstrip())
            log("server-out", line=line.rstrip())

    def http(self, method, path, body=None, timeout=60):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.base + path, data=data, method=method,
                                     headers={"Content-Type": "application/json"} if data is not None else {})
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                raw = r.read()
                status = r.status
        except urllib.error.HTTPError as e:
            raw = e.read()
            status = e.code
        try:
            o = json.loads(raw or b"{}")
        except ValueError:
            o = {"raw": raw[:80].decode("utf-8", "replace")}
        if isinstance(o, dict):
            collect_writes("B", o)
            for r in o.get("results") or []:
                collect_writes("B-apply", r)
        log("http", method=method, path=path, body=body, status=status, resp=o)
        return status, o

    def call(self, method, path, body=None, quiet=False):
        st, o = self.http(method, path, body)
        if not quiet:
            extra = ""
            if isinstance(o, dict):
                eff = (o.get("stream") or {}).get("effective") if isinstance(o.get("stream"), dict) else (o.get("stream_view") or {}).get("effective")
                extra = (f" ok={o.get('ok')} refused={o.get('refused')} mode={o.get('mode')} effective={eff}"
                         + (f" error={str(o.get('error'))[:90]!r}" if o.get("error") else ""))
            print(f"  {method} {path} {json.dumps(body) if body is not None else ''} -> {st}{extra}", flush=True)
        return st, o

    # -- helpers for the checks

    def view(self):
        st, s = self.http("GET", "/api/state")
        return s.get("stream") or {}

    def wait_eff(self, eff, timeout=6.0):
        end = time.time() + timeout
        v = {}
        while time.time() < end:
            try:
                v = self.view()
            except OSError:
                v = {}
            if v.get("effective") == eff:
                return True
            time.sleep(0.05)
        return False

    def wait_os(self, state, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                if self.view().get("os") == state:
                    return True
            except OSError:
                pass
            time.sleep(0.05)
        return False

    def set_os(self, state, wait=None):
        st, o = self.call("POST", "/api/sim/os-stream", {"state": state}, quiet=True)
        want = wait or {"idle": "idle", "running": "running", "error": "unknown"}[state]
        ok = self.wait_eff(want, 6)
        print(f"  sim OS stream -> {state} ({'effective ' + want if ok else 'NOT reached ' + want})", flush=True)
        return ok

    def page(self, state, reason="simcheck", page="simcheck-1"):
        return self.call("POST", "/api/stream", {"page": page, "state": state, "reason": reason})

    def n_requests(self):
        n = 0
        try:
            with open(self.log_file, encoding="utf-8") as f:
                for line in f:
                    if '"kind":"request"' in line:
                        n += 1
        except OSError:
            pass
        return n

    def audit_n(self):
        return len(audit_read(self.audit))

    def violations(self, tolerate_window=False):
        v = [a for a in audit_read(self.audit) if a.get("stream") != "idle"]
        return [a for a in v if not (tolerate_window and is_window(a))] if tolerate_window else v

    def watcher_pid(self):
        p = subprocess.run(["pgrep", "-P", str(self.p.pid), "-f", "stream-watch"], capture_output=True, text=True)
        pids = [int(x) for x in p.stdout.split()]
        return pids[0] if pids else None

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        try:
            self.p.wait(20)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
        time.sleep(0.3)
        return self.p.returncode


TOUCH = [
    ("GET", "/api/status", None),
    ("POST", "/api/cold-on-bright", None), ("POST", "/api/cold-bright", None), ("POST", "/api/cold-pwm", None),
    ("POST", "/api/warm-on", None), ("POST", "/api/warm-off", None), ("POST", "/api/off", None),
    ("POST", "/api/warm-on-bright", None), ("POST", "/api/warm-bright", None), ("POST", "/api/warm-pwm", None),
    ("POST", "/api/warm-on-dim", {"duty": 20}), ("POST", "/api/apply", {"cmds": [["warm-on-dim", 20]], "wait_ms": 0}),
    ("POST", "/api/cold-on-dim", {"duty": 20}),
    ("POST", "/api/duty", {"duty": 40}), ("POST", "/api/duty", {"duty": 41, "how": "checked"}),
    ("POST", "/api/duty", {"duty": 42, "how": "bracketed"}),
    ("POST", "/api/ramp", {"from": 1, "to": 10, "ms": 100}), ("POST", "/api/sample", {"n": 10}),
    ("POST", "/api/sim/button-cycle", None),
    ("POST", "/api/apply", {"cmds": [["off"]], "wait_ms": 0}),
]


def stream(srv, state, reason, page="simcheck-1", settings=None):
    body = {"page": page, "state": state, "reason": reason}
    if settings:
        body["settings"] = settings
    return srv.call("POST", "/api/stream", body)


def refuse_all(srv, label):
    """Every device-touching endpoint is refused with 409 and a plain reason; nothing reaches the helper."""
    a0, r0 = srv.audit_n(), srv.n_requests()
    bad = []
    for method, path, body in TOUCH:
        st, o = srv.call(method, path, body, quiet=True)
        if not (st == 409 and o.get("refused") is True and len(str(o.get("error", ""))) > 40 and isinstance(o.get("stream"), dict)
                and o["stream"].get("effective") != "idle"):
            bad.append((path, st, o.get("error")))
    check(not bad, f"{label}: all {len(TOUCH)} device-touching endpoints answer 409 with a plain reason", bad[:3])
    check(srv.n_requests() == r0, f"{label}: no request line was sent to the helper", (srv.n_requests(), r0))
    check(srv.audit_n() == a0, f"{label}: no request reached the (sim) camera", (srv.audit_n(), a0))


def part_b(port, log_dir):
    # ------------------------------------------------------------------ B1
    print(f"\n=== B1 blackout through server.py --sim (port {port}) ===")
    srv = Server(port, log_dir, name="B1")
    st, s = srv.call("GET", "/api/state")
    v = s.get("stream") or {}
    check(st == 200 and v.get("os") == "idle" and v.get("page") == "none" and v.get("effective") == "idle",
          "startup: OS idle, no page report, effective idle", v)
    check(all(k in v for k in ("os", "os_why", "os_age_ms", "page", "effective", "why")), "state.stream has os, os_why, os_age_ms, page, effective, why")
    st, o = srv.call("GET", "/api/status")
    check(st == 200 and o["ok"] and o.get("mode") == "off", "idle: /api/status reads the camera")
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 20})
    check(st == 200 and o["ok"] and o["mode"] == "cold-pwm", "idle: cold-on-dim passes")
    st, o = srv.call("GET", "/api/info")
    check(st == 200 and o.get("info", {}).get("version") == VERSION, f"idle: /api/info passes, helper speaks {VERSION}")
    st, s0 = srv.call("GET", "/api/state")
    check(isinstance(s0.get("regs_age_ms"), (int, float)) and s0.get("regs") and s0.get("regs_ts") and s0["helper"]["running"],
          "state: last-known regs with regs_ts and regs_age_ms", {k: s0.get(k) for k in ("regs_ts", "regs_age_ms")})

    for osv, eff in (("running", "running"), ("error", "unknown")):
        print(f"  -- sim OS state {osv}")
        check(srv.set_os(osv), f"sim OS {osv}: effective becomes {eff}")
        v = srv.view()
        check(v.get("os") == ("running" if osv == "running" else "unknown") and v.get("holder") == ("another app" if osv == "running" else "unknown"),
              f"sim OS {osv}: holder named ({v.get('holder')})", v)
        refuse_all(srv, f"OS {osv}")
        a0, r0 = srv.audit_n(), srv.n_requests()
        st1, s1 = srv.call("GET", "/api/state", quiet=True)
        time.sleep(1.2)
        st2, s2 = srv.call("GET", "/api/state", quiet=True)
        check(st2 == 200 and s2.get("regs") == s1.get("regs") and s2.get("regs_age_ms") >= s1.get("regs_age_ms") + 1000 and s2.get("regs_ts") == s1.get("regs_ts"),
              f"OS {osv}: /api/state gives the same last-known regs, age grows ({s1.get('regs_age_ms')} -> {s2.get('regs_age_ms')} ms)")
        st, o = srv.call("GET", "/api/status", quiet=True)
        check(st == 409 and o.get("regs") == s1.get("regs") and isinstance(o.get("regs_age_ms"), int),
              f"OS {osv}: blocked /api/status still returns the last-known regs with regs_age_ms")
        check(srv.n_requests() == r0 and srv.audit_n() == a0, f"OS {osv}: state and blocked status caused no helper request")
        st, o = srv.call("GET", "/api/info", quiet=True)
        check(st == 200, f"OS {osv}: /api/info (no device access) is not blocked")
        st, o = srv.call("POST", "/api/stop")
        check(st == 200 and isinstance(o, dict) and srv.audit_n() == a0, f"OS {osv}: stop is forwarded (200) and still sends nothing to the camera")
        check(srv.set_os("idle"), f"sim OS idle again: effective idle")
        st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 25})
        check(st == 200 and o["ok"], f"after OS {osv}: commands work again")

    print("  -- OS watcher stopped (SIGSTOP), then killed")
    wp = srv.watcher_pid()
    check(wp is not None, "OS watcher process found", wp)
    if wp:
        os.kill(wp, signal.SIGSTOP)
        ok = srv.wait_eff("unknown", 6)
        check(ok, "watcher silent > 2.5 s: effective unknown")
        refuse_all(srv, "watcher silent")
        os.kill(wp, signal.SIGCONT)
        check(srv.wait_eff("idle", 6), "watcher resumed: effective idle again")
        os.kill(wp, signal.SIGKILL)
        check(srv.wait_eff("unknown", 3), "watcher killed: effective unknown (fail closed)")
        t_kill = time.time()
        check(srv.wait_eff("unknown", 1) and srv.wait_eff("idle", 14), "watcher restarted by the server: effective idle again")
        wp2 = srv.watcher_pid()
        if wp2:     # kill the fresh one at once: the next start must wait until 10 s after the previous start
            t_kill = time.time()
            os.kill(wp2, signal.SIGKILL)
            check(srv.wait_eff("idle", 14), "watcher killed again right after its restart: back, effective idle")
            dt = time.time() - t_kill
            check(dt >= 7, f"watcher restart is rate-limited (at most one start per 10 s; back after {dt:.1f} s)")
            wp2 = srv.watcher_pid()
        check(wp2 is not None and wp2 != wp, "a new watcher process runs", (wp, wp2))
        st, o = srv.call("GET", "/api/info")
        check(o.get("server", {}).get("watcher_restarts", 0) >= 1, "info: watcher_restarts >= 1")
    st, o = srv.call("POST", "/api/off")
    check(st == 200 and o["ok"], "off passes with the camera idle")

    print("  -- page report: running (fresh), then stopped")
    st, o = stream(srv, "running", "start", settings={"width": 1280, "height": 720, "frameRate": 30})
    check(st == 200 and o["stream"]["page"] == "running" and o["stream"]["effective"] == "running",
          "page running (fresh): effective running at once, even before the OS shows it", o["stream"])
    check(srv.wait_os("running", 3), "sim: the page's own stream reaches the sim OS (~300 ms later)")
    refuse_all(srv, "page running")
    st, o = stream(srv, "stopped", "stop-button")
    check(srv.wait_eff("idle", 3), "page stopped: effective idle once the sim OS follows")
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 30})
    check(st == 200 and o["ok"], "after the page stopped: commands work")
    for path, body in (("/api/duty", {"duty": 99}), ("/api/cold-on-dim", {"duty": 99}), ("/api/ramp", {"from": 1, "to": 99, "ms": 100}),
                       ("/api/ramp", {"from": 1, "to": 50, "ms": 100, "step": 98}), ("/api/apply", {"cmds": [["cold-on-dim", 99]]}),
                       ("/api/apply", {"cmds": [["warm-dim", 10]]}), ("/api/apply", {"cmds": [["off"]] * 5}),
                       ("/api/apply", {"cmds": []}), ("/api/apply", {"cmds": [["off"]], "wait_ms": 20001}),
                       ("/api/sim/os-stream", {"state": "bogus"}), ("/api/stream", {"page": "x", "state": "weird"})):
        st, o = srv.call("POST", path, body)
        check(st == 400, f"{path} {json.dumps(body)[:60]}: 400")
    srv.call("POST", "/api/off")
    rc = srv.stop()
    check(rc == 0, "server SIGTERM: exit 0")
    lines = [json.loads(x) for x in open(srv.log_file)] if srv.log_file else []
    check(lines and all(isinstance(x.get("stream"), dict) and {"os", "page", "effective"} <= set(x["stream"]) for x in lines),
          f"every server log line has stream {{os, page, effective}} ({len(lines)} lines)")
    check(any(x.get("kind") == "blackout" for x in lines), "blackout refusals are logged")
    check(any(x.get("kind") == "os-stream" for x in lines), "OS stream changes are logged")
    check(any(x.get("kind") == "stream" and (x.get("settings") or {}).get("width") == 1280 for x in lines),
          "stream start logged with the track settings (1280x720)")
    n, viol = len(audit_read(srv.audit)), srv.violations()
    check(n > 0 and not viol, f"B1 audit: {n} requests reached the sim camera, {len(viol)} with the stream not idle", viol[:2])

    # ------------------------------------------------------------------ B2
    print("\n=== B2 page report variants (fresh / stale / starting lease / none) against OS idle and running ===")
    srv = Server(port, log_dir, name="B2")
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 20})
    check(st == 200 and o["ok"], "no page report + OS idle: commands pass")
    # two pages: A reports running and then goes silent (stale after 10 s); B takes a starting lease (expires after 15 s)
    stream(srv, "running", "start", page="page-a")
    check(srv.wait_eff("running", 2), "page A running (fresh)")
    t0 = time.time()
    st, o = srv.call("POST", "/api/ramp", {"from": 1, "to": 5, "ms": 100})
    check(st == 409, "page A running: ramp refused")
    st, o = stream(srv, "starting", "start", page="page-b")
    check(st == 200 and o["stream"]["page"] == "running", "page B: starting lease accepted (nothing in flight)", o.get("error"))
    print("  (pages A and B go silent; waiting for A to go stale at 10 s and B's lease to expire at 15 s)")
    time.sleep(max(0, 10.8 - (time.time() - t0)))
    v = srv.view()
    check(v.get("page") == "starting" and v.get("effective") == "running", "A stale, B's lease still held: page starting, effective running", v)
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 21})
    check(st == 409 and o.get("blackout"), "starting lease held: commands blocked (nothing sent)")
    r0 = srv.n_requests()
    srv.call("POST", "/api/cold-on-dim", {"duty": 22}, quiet=True)
    check(srv.n_requests() == r0, "starting lease held: no request line to the helper")
    time.sleep(max(0, 15.8 - (time.time() - t0)))
    v = srv.view()
    check(v.get("page") == "stale" and v.get("os") == "idle" and v.get("effective") == "idle",
          "A stale and B's lease expired, OS idle: page stale, effective idle (the OS is the authority)", v)
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 23})
    check(st == 200 and o["ok"], "stale page reports with OS idle do not block")
    check(srv.set_os("running"), "OS running (another app) with only stale page reports")
    st, o = srv.call("POST", "/api/off")
    check(st == 409 and o["stream"]["page"] == "stale" and o["stream"]["holder"] == "another app", "OS running + stale page: blocked, holder another app", o.get("stream"))
    stream(srv, "stopped", "stop-button", page="page-a")
    stream(srv, "stopped", "stop-button", page="page-b")
    st, o = srv.call("POST", "/api/off")
    check(st == 409, "page stopped but OS running (another app): still blocked")
    check(srv.set_os("idle"), "OS idle")
    st, o = srv.call("POST", "/api/off")
    check(st == 200 and o["ok"], "page stopped + OS idle: commands pass")

    print("  -- starting lease against a command in flight")
    srv.call("POST", "/api/cold-on-dim", {"duty": 20})
    res = {}
    th = threading.Thread(target=lambda: res.update(zip(("st", "o"), srv.http("POST", "/api/ramp", {"from": 1, "to": 98, "ms": 4000}))))
    th.start()
    time.sleep(0.6)
    st, o = srv.call("POST", "/api/stream", {"page": "page-c", "state": "starting", "reason": "start"})
    check(st == 409 and o.get("retry") is True and o.get("reason") == "command-in-flight", "starting refused 409 while a ramp is in flight", o)
    check(srv.view().get("page") != "starting", "refused starting does not hold a lease")
    st, o = srv.call("POST", "/api/stop")
    th.join(20)
    check(res.get("st") == 200 and (res["o"].get("ramp") or {}).get("result") in ("interrupted", "stopped"), "stop interrupts the ramp (result interrupted)",
          (res.get("o") or {}).get("ramp"))
    st, o = srv.call("POST", "/api/stream", {"page": "page-c", "state": "starting", "reason": "start"})
    check(st == 200 and o["stream"]["page"] == "starting" and o["stream"]["effective"] == "running", "starting accepted once nothing is in flight; effective running")
    stream(srv, "stopped", "start-failed", page="page-c")
    check(srv.wait_eff("idle", 3), "lease released by a stopped report")
    srv.call("POST", "/api/off")
    n, viol = srv.audit_n(), srv.violations()
    rc = srv.stop()
    check(n > 0 and not viol and rc == 0, f"B2 audit: {n} requests reached the sim camera, {len(viol)} with the stream not idle", viol[:2])

    # ------------------------------------------------------------------ B3
    print("\n=== B3 /api/apply ===")
    srv = Server(port, log_dir, name="B3")
    srv.call("POST", "/api/cold-on-dim", {"duty": 20})
    stream(srv, "running", "start", settings={"width": 1280, "height": 720})
    check(srv.wait_os("running", 3), "page video running (sim OS follows)")
    stream(srv, "stopped", "apply-stop")        # the page stops its video, then asks the server to apply
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-on-dim", 30]], "wait_ms": 8000})
    r = (o.get("results") or [{}])[0]
    check(st == 200 and o.get("ok") is True and r.get("ok") and r.get("mode") == "cold-pwm" and r.get("duty") == 30,
          "apply: page stopped -> OS idle -> cold-on-dim 30 sent -> ok", o.get("error") or r.get("error"))
    check(isinstance(o.get("waited_ms"), int) and o["waited_ms"] >= 100 and o["stream"]["effective"] == "idle",
          f"apply waited for the camera to go idle ({o.get('waited_ms')} ms)")
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-on-bright"], ["off"]], "wait_ms": 1000})
    check(st == 200 and o["ok"] and len(o["results"]) == 2 and o["results"][1].get("rest") is True, "apply with two commands: both sent in order, ends at rest")
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-bright"], ["off"]], "wait_ms": 1000})
    check(st == 200 and o["ok"] is False and len(o["results"]) == 1 and o["results"][0].get("refused"),
          "apply stops at the first not-ok command (cold-bright refused while off; the second is not sent)", o.get("results"))
    # another app keeps the camera busy: nothing is sent
    check(srv.set_os("running"), "another app starts streaming")
    a0, r0 = srv.audit_n(), srv.n_requests()
    t0 = time.time()
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-on-dim", 40]], "wait_ms": 1200})
    check(st == 409 and o.get("results") == [] and "camera still in use" in str(o.get("error")) and o.get("waited_ms", 0) >= 1000
          and time.time() - t0 < 4, "apply refused after waiting 1.2 s: 409 'camera still in use (another app?)', nothing sent", o.get("error"))
    check(srv.n_requests() == r0 and srv.audit_n() == a0, "refused apply: nothing sent to the helper, nothing reached the camera")
    # starting lease refused while an apply is waiting; the apply then succeeds when the other app stops
    res = {}
    th = threading.Thread(target=lambda: res.update(zip(("st", "o"), srv.http("POST", "/api/apply", {"cmds": [["cold-on-dim", 45]], "wait_ms": 6000}))))
    th.start()
    time.sleep(0.6)
    st, o = srv.call("POST", "/api/stream", {"page": "page-d", "state": "starting", "reason": "start"})
    check(st == 409 and o.get("reason") == "apply-in-progress", "starting refused while an apply is in progress", o)
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 50})
    check(st == 409 and srv.n_requests() == r0, "a command during the apply wait is blocked (OS running)")
    srv.set_os("idle")
    th.join(15)
    r = ((res.get("o") or {}).get("results") or [{}])[0]
    check(res.get("st") == 200 and res["o"].get("ok") and r.get("duty") == 45, "the waiting apply goes through when the other app stops", res.get("o"))
    st, o = srv.call("POST", "/api/stream", {"page": "page-d", "state": "starting", "reason": "start"})
    check(st == 200, "starting accepted again after the apply")
    stream(srv, "stopped", "start-failed", page="page-d")
    # the other app starts streaming between the commands of an apply (flip right after the first command)
    flipper_done = threading.Event()

    def flip_soon():
        time.sleep(0.12)
        srv.http("POST", "/api/sim/os-stream", {"state": "running"})
        flipper_done.set()
    threading.Thread(target=flip_soon, daemon=True).start()
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-on-dim", 20], ["cold-on-bright"], ["off"]], "wait_ms": 500})
    flipper_done.wait(3)
    print(f"      apply with a flip during it: ok={o.get('ok')} sent={len(o.get('results') or [])} error={str(o.get('error'))[:80]!r}")
    check(st in (200, 409), "apply with another app starting during it: answered (200 partial or 409)")
    srv.set_os("idle")
    srv.call("POST", "/api/off")
    n, viol = srv.audit_n(), srv.violations()
    rc = srv.stop()
    check(n > 0 and not viol and rc == 0, f"B3 audit: {n} requests reached the sim camera, {len(viol)} with the stream not idle", viol[:2])

    # ------------------------------------------------------------------ B4
    print("\n=== B4 another app toggles the stream at chosen and at random moments ===")
    outcomes = {}
    for k in (3, 8, 14, 22, 33, 48, 70, 110, 160, 240):
        srv = Server(port, log_dir, {"LIGHTLAB_SIM_STREAM_AT": f"{k}:running"}, name=f"B4-flip{k}", idle_wait=2)
        sent = []
        for method, path, body in (("GET", "/api/status", None), ("POST", "/api/cold-on-dim", {"duty": 30}),
                                   ("POST", "/api/ramp", {"from": 30, "to": 70, "ms": 300}), ("POST", "/api/duty", {"duty": 40, "how": "checked"}),
                                   ("POST", "/api/off", None)):
            st, o = srv.http(method, path, body)
            sent.append((path, st, o.get("ok"), o.get("refused"), o.get("stream_abort"), (o.get("ramp") or {}).get("result")))
        tags = []
        for p, st, ok, refused, abort, rr in sent:
            if abort or rr == "stream":
                tags.append("abort")
            elif st == 409:
                tags.append("blocked")
            elif refused:
                tags.append("refused")
        outcome = "/".join(sorted(set(tags))) or "none"
        outcomes[outcome] = outcomes.get(outcome, 0) + 1
        print(f"  flip before request {k}: {outcome}")
        srv.set_os("idle")
        st, o = srv.call("POST", "/api/off", quiet=True)
        check(st == 200 and o.get("ok"), f"flip at request {k}: after the other app stops, the helper serves again (off ok)", (st, o.get("error")))
        n, viol = srv.audit_n(), srv.violations()
        rc = srv.stop()
        check(not viol and rc == 0, f"flip at request {k}: {n} requests audited, {len(viol)} with the stream not idle", viol[:2])
    print("  flip outcomes: " + json.dumps(outcomes))

    seed = int(time.time()) % 100000
    rnd = random.Random(seed)
    print(f"  -- random toggling by another app while commands, ramps and applies run (seed {seed})")
    srv = Server(port, log_dir, name="B4-random")
    srv.call("POST", "/api/cold-on-dim", {"duty": 20}, quiet=True)
    stop_flag = threading.Event()
    flips = [0]

    def toggler():
        r = random.Random(seed + 1)
        cur = "idle"
        while not stop_flag.is_set():
            time.sleep(r.uniform(0.04, 0.35))
            cur = "running" if cur == "idle" else "idle"
            try:
                srv.http("POST", "/api/sim/os-stream", {"state": cur})
                flips[0] += 1
            except OSError:
                pass
        try:
            srv.http("POST", "/api/sim/os-stream", {"state": "idle"})
        except OSError:
            pass
    tt = threading.Thread(target=toggler)
    tt.start()
    counts = {"200": 0, "409": 0, "other": 0}
    end = time.time() + 10
    while time.time() < end:
        c = rnd.choice(["status", "dim", "duty", "ramp", "sample", "off", "apply", "bright", "pwm", "stop", "wdim", "wbright", "wpwm"])
        if c == "status":
            args = ("GET", "/api/status", None)
        elif c == "wdim":
            args = ("POST", "/api/warm-on-dim", {"duty": rnd.randint(1, 98)})
        elif c == "wbright":
            args = ("POST", rnd.choice(["/api/warm-on-bright", "/api/warm-bright", "/api/warm-off"]), None)
        elif c == "wpwm":
            args = ("POST", "/api/warm-pwm", None)
        elif c == "dim":
            args = ("POST", "/api/cold-on-dim", {"duty": rnd.randint(1, 98)})
        elif c == "duty":
            args = ("POST", "/api/duty", {"duty": rnd.randint(1, 98), "how": rnd.choice(["fast", "checked", "bracketed"])})
        elif c == "ramp":
            args = ("POST", "/api/ramp", {"from": rnd.randint(1, 98), "to": rnd.randint(1, 98), "ms": rnd.randint(50, 500)})
        elif c == "sample":
            args = ("POST", "/api/sample", {"n": rnd.randint(1, 60)})
        elif c == "off":
            args = ("POST", "/api/off", None)
        elif c == "apply":
            args = ("POST", "/api/apply", {"cmds": [[rnd.choice(["cold-on-bright", "off", "cold-pwm", "warm-off", "warm-bright", "warm-pwm"])]], "wait_ms": rnd.randint(0, 400)})
        elif c == "bright":
            args = ("POST", "/api/cold-on-bright", None)
        elif c == "pwm":
            args = ("POST", "/api/cold-pwm", None)
        else:
            args = ("POST", "/api/stop", None)
        st, o = srv.http(*args)
        counts[str(st) if str(st) in counts else "other"] += 1
        if args[0] == "POST" and args[1] == "/api/stop":
            continue
    stop_flag.set()
    tt.join(5)
    print(f"  random run: {flips[0]} flips by the other app, responses {counts}")
    check(counts["200"] > 5 and counts["409"] > 5, "random run: some commands went through and some were blocked", counts)
    srv.wait_eff("idle", 5)
    st, o = srv.call("POST", "/api/off", quiet=True)
    check(st == 200 and o.get("ok") is not None, "random run: the server and helper are still serving afterwards", (st, o.get("error")))
    n, viol = srv.audit_n(), srv.violations(tolerate_window=True)
    allv = srv.violations()
    rc = srv.stop()
    # The flips come from outside the helper, so one can land in the microseconds between the gate's query and the
    # (sim) request (audit line: gate idle, gate_age_us small, stream running). That is the residual window, counted
    # and reported separately. Any other violation (gate not idle, or gate older than 2 ms) is a gate bug.
    check(n > 0 and not viol and rc == 0,
          f"random toggling: {n} requests audited, {len(viol)} gate violations, {len(allv) - len(viol)} residual-window hits "
          f"(gate said idle <2 ms before the outside flip)", viol[:2])
    print(f"      residual-window hits: {[(a.get('gate_age_us')) for a in allv if is_window(a)]} us")

    # ------------------------------------------------------------------ B5
    print("\n=== B5 server shutdown while the sim stream is running ===")
    srv = Server(port, log_dir, name="B5")
    srv.call("POST", "/api/cold-on-dim", {"duty": 35})
    stream(srv, "running", "start")
    check(srv.wait_os("running", 3), "video running (sim OS)")
    a0 = srv.audit_n()
    rc = srv.stop()
    n = srv.audit_n()
    exits = [json.loads(x) for x in open(srv.log_file) if '"kind":"helper-exit"' in x]
    ex = exits[-1]["exit"] if exits else {}
    check(ex.get("light_left_as_is") is True and ex.get("off_ok") is None and ex.get("sel2_restored") is None,
          "helper exit line: light_left_as_is true, no off, no selector-2 restore", ex)
    check(any("returncode=11" in x or "light_left_as_is" in x for x in srv.out) and any('"returncode":11' in x for x in open(srv.log_file)),
          "helper exited with code 11 (server log) and the server printed light_left_as_is")
    check(n == a0, f"server shutdown with video running: no request reached the camera ({a0} -> {n})")
    check(rc == 0, "the server itself exits 0")

    # ------------------------------------------------------------------ old checks that still apply
    print("\n=== B6 helper death (device stops answering) and Reconnect ===")
    srv = Server(port, log_dir, {"LIGHTLAB_SIM_HANG_ON": "2050:04"}, name="B6")
    stream(srv, "stopped", "page-load")
    st, o = srv.call("POST", "/api/cold-on-bright")
    check(st == 200 and o["ok"] is False and o["error"].startswith("usb-error") and (o.get("fail") or {}).get("kind") == "usb-error",
          "cold-on-bright -> usb-error response with fail detail")
    time.sleep(0.5)
    st, s = srv.call("GET", "/api/state")
    check(s["helper"]["running"] is False and (s["helper"]["exit"] or {}).get("reason") == "usb-error", "state: helper not running, exit usb-error")
    st, o = srv.call("POST", "/api/off")
    check(st == 503, "commands answer 503 while the helper is gone")
    st, o = srv.call("POST", "/api/restart-helper")
    check(st == 503, "Reconnect before the replug fails (device still hung)")
    st, o = srv.call("POST", "/api/sim/replug")
    check(st == 200, "sim replug")
    st, o = srv.call("POST", "/api/restart-helper")
    check(st == 200 and (o.get("ready") or {}).get("block") == "cold-boot", "Reconnect after the replug: ready, block cold-boot")
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 30})
    check(st == 200 and o["refused"] and o["error"].startswith("camera was power-cycled"), "cold-on-dim refused: camera was power-cycled")
    check(o["error"].endswith("then refresh"), "the power-cycle reason arrives untruncated")
    st, o = srv.call("POST", "/api/sim/button-cycle")
    check(st == 200 and o.get("block") == "button" and o["can"]["cold-on-dim"] is None and o["can"]["cold-on-bright"] is None,
          "sim button cycle: block button, switch-ons allowed again (can)")
    # (not switching on again here: LIGHTLAB_SIM_HANG_ON is still in the server's env and re-arms in every new helper)
    st, o = srv.call("POST", "/api/off")
    check(st == 200 and o["ok"], "off after the reconnect")
    srv.stop()

    print("\n=== B7 a slow request through the server (round 13: no helper stop) ===")
    srv = Server(port, log_dir, {"LIGHTLAB_SIM_SLOW_ON": "2c8a:1e:300"}, name="B7")
    stream(srv, "stopped", "page-load")
    srv.call("POST", "/api/cold-on-dim", {"duty": 20})
    st, o = srv.call("POST", "/api/duty", {"duty": 30})
    check(st == 200 and o["error"].startswith("slow: ") and o.get("slow_abort") is True and (o.get("slow") or {}).get("completed") is True and not o.get("fail"),
          "duty 30 (300 ms, completed): 200 with slow_abort, error 'slow: ', no fail", o.get("error"))
    time.sleep(0.5)
    st, s = srv.call("GET", "/api/state")
    check(s["helper"]["running"] is True and not s["helper"]["exit"], "state: the helper is still running (no exit line, no stopped-helper panel)")
    st, o = srv.call("GET", "/api/status")
    check(st == 200 and o.get("ok") and o.get("duty") == 30, "the next command works (after the pause): duty 30")
    srv.stop()

    print("\n=== B9 warm endpoints through server.py --sim (idle, video running, settling, apply, after-video) ===")
    srv = Server(port, log_dir, REPLAY_ENV, name="B9-warm", idle_wait=8)
    stream(srv, "stopped", "page-load")
    st, o = srv.call("GET", "/api/info")
    check(st == 200 and o["info"]["version"] == "lightlab-5" and o["info"]["warm_dimming"] is True, "B9: /api/info: helper lightlab-5, warm_dimming")
    st, o = srv.call("POST", "/api/warm-on-dim", {"duty": 30})
    check(st == 200 and o["ok"] and o["mode"] == "warm-pwm" and o["channel"] == "warm" and o["duty"] == 30, "B9: idle: warm-on-dim 30 -> warm-pwm, channel warm")
    st, o = srv.call("POST", "/api/duty", {"duty": 44})
    check(st == 200 and o["ok"] and o["duty"] == 44 and [w["reg"] for w in o["writes"]] == ["2c9a"], "B9: idle: /api/duty acts on the warm channel (0x2c9a)")
    st, o = srv.call("POST", "/api/duty", {"duty": 45, "how": "bracketed"})
    check(st == 200 and o["ok"] and [w["reg"] for w in o["writes"]] == ["2c90", "2c9a", "2c90"], "B9: idle: bracketed duty on the warm channel")
    st, o = srv.call("POST", "/api/ramp", {"from": 45, "to": 50, "ms": 100})
    check(st == 200 and o["ok"] and o["ramp"]["result"] == "done" and o["channel"] == "warm", "B9: idle: /api/ramp on the warm channel")
    st, o = srv.call("POST", "/api/warm-bright")
    check(st == 200 and o["ok"] and o["mode"] == "warm-bright", "B9: idle: /api/warm-bright")
    st, o = srv.call("POST", "/api/warm-pwm")
    check(st == 200 and o["ok"] and o["mode"] == "warm-pwm", "B9: idle: /api/warm-pwm")
    st, o = srv.call("POST", "/api/warm-on-bright")
    check(st == 200 and o["ok"] and o["mode"] == "warm-bright", "B9: idle: /api/warm-on-bright from warm-pwm")
    st, o = srv.call("POST", "/api/warm-on")
    check(st == 200 and o["ok"] and o["cmd"] == "warm-on", "B9: idle: /api/warm-on (alias) still works")
    st, o = srv.call("POST", "/api/warm-off")
    check(st == 200 and o["ok"] and o["mode"] == "off", "B9: idle: /api/warm-off")
    for body in ({"duty": 0}, {"duty": 99}, {"duty": "30"}, {"duty": True}, {}):
        st, o = srv.call("POST", "/api/warm-on-dim", body, quiet=True)
        check(st == 400 and not o.get("ok"), f"B9: /api/warm-on-dim {body}: 400, nothing sent", (st, o.get("error")))
    st, o = srv.call("POST", "/api/apply", {"cmds": [["warm-on-dim", 25]], "wait_ms": 0})
    check(st == 200 and o["ok"] and o["results"][-1]["mode"] == "warm-pwm" and o["results"][-1]["duty"] == 25, "B9: apply [warm-on-dim 25] ok -> warm-pwm duty 25")
    st, o = srv.call("POST", "/api/apply", {"cmds": [["warm-pwm"], ["warm-bright"], ["warm-on-bright"], ["warm-off"], ["off"]], "wait_ms": 0}, quiet=True)
    check(st in (200, 400), "B9: apply accepts the other warm command names (warm-on-bright/warm-bright/warm-pwm/warm-off)", (st, o.get("error")))
    st, o = srv.call("POST", "/api/apply", {"cmds": [["warm-on-dim"]], "wait_ms": 0}, quiet=True)
    check(st == 400, "B9: apply warm-on-dim without a duty: 400")
    st, o = srv.call("POST", "/api/off")
    # video running (OS) and settling: every warm endpoint is a 409 and nothing is sent
    check(srv.set_os("running"), "B9: another app streams: effective running")
    refuse_all(srv, "B9 video running")
    time.sleep(0.5)
    a0, r0 = srv.audit_n(), srv.n_requests()
    check(srv.set_os("idle", wait="settling"), "B9: the app stops: effective settling")
    bad = []
    for method, path, body in TOUCH:
        st, o = srv.call(method, path, body, quiet=True)
        if not (st == 409 and o.get("refused") is True and (o.get("stream") or {}).get("effective") == "settling"):
            bad.append((path, st))
    check(not bad, "B9: during the settle every device-touching endpoint (incl. the 5 warm ones and apply) is 409 'settling'", bad[:3])
    check(srv.n_requests() == r0 and srv.audit_n() == a0, "B9: nothing reached the helper or the camera while settling")
    check(srv.wait_eff("idle", 4), "B9: idle after the settle")
    st, o = srv.call("POST", "/api/warm-on-dim", {"duty": 30})
    check(st == 200 and o["ok"], "B9: warm-on-dim works again after the settle")
    # firmware stop with the warm light on: after-video puts the warm block back to rest
    check(srv.set_os("running"), "B9: stream again (warm light on)")
    time.sleep(0.5)
    srv.call("POST", "/api/sim/os-stream", {"state": "idle"}, quiet=True)
    check(srv.wait_eff("idle", 6), "B9: idle again")
    st, o = srv.call("POST", "/api/after-video")
    wr = [f"{w['reg']} {w['pre']:02x}->{w['new']:02x}" for w in o.get("writes", [])]
    check(st == 200 and o.get("ok") and wr == ["2c93 03->00", "2c9a 1e->42"] and o.get("rest") is True, "B9: after-video: warm block back to rest (2c93 03->00, 2c9a 1e->42)", (st, wr, o.get("error")))
    rc = srv.stop()
    check(rc == 0, "B9: server exits 0")


REPLAY_ENV = {"LIGHTLAB_SIM_SETTLE_MS": "2000", "LIGHTLAB_SIM_FW_STOP": "1", "LIGHTLAB_SIM_STOP_SLOW": "420:1000"}


def in_settle(audit, idle_times, settle_ms=2000.0):
    """Audit lines that reached the camera less than settle_ms after a stream stop (idle_times: wall ms, taken just
    before the stream file was written idle, so the true stop is a little later)."""
    return [a for a in audit for t in idle_times if t <= a["t_ms"] + 1 < t + settle_ms - 5]


def part_r(tmp, port, log_dir):
    """Round 13: replay of a recorded real-camera session (2026-12-07 18:24) in simulation, with the
    emulated firmware stream-stop routine and the slow first request after a stop (420 ms within 1 s). Stream lengths
    are shortened (17 s -> 1.5 s, 44 s -> 2 s); the delays after the stops are the real ones (0.86 s, 0.537 s)."""
    print("\n=== A8 session replay 2026-12-07 18:24 (helper level, real settle 2000 ms) ===")
    sf = os.path.join(tmp, "stream-A8")
    write_stream_file(sf, "idle")
    h = Helper("A8-replay", dict(REPLAY_ENV, LIGHTLAB_SIM_STREAM=sf))
    r = h.first
    t0 = h.t_start
    print(f"      ready +{(time.time() * 1000 - t0) / 1000:.2f} s: init={r.get('init')} settle_wait_ms={r.get('settle_wait_ms')} (18:24:29: ready 0.28 s after start)")
    check(r.get("event") == "ready" and r.get("init") is True and r.get("settle_wait_ms", 0) >= 1990, "replay: startup waits a full settle period, then init", r.get("settle_wait_ms"))
    h.cmd("info")
    o, _ = h.cmd("status")
    check(o and o.get("ok") and o.get("rest") is True, "replay 18:25:38 page load: status ok, at rest")
    stops = []
    write_stream_file(sf, "running"); time.sleep(1.5)
    stops.append(time.time() * 1000); write_stream_file(sf, "idle")
    time.sleep(0.86)
    o, _ = h.cmd("status")
    check(o and o.get("ok") and o.get("settle_wait_ms", 0) >= 1000 and not o.get("slow"),
          "replay 18:26:08 (status 0.86 s after the first stream stop): waits for the settle, then reads normally", o and brief(o))
    h.cmd("info")
    h.cmd("status")
    o, _ = h.cmd("cold-on-dim 30")
    check(o and o.get("ok") and [w["reg"] for w in o["writes"]] == ["2c8a", "2c83", "2050", "2c80"], "replay 18:26:48 cold-on-dim 30: ok, the same four writes", o and brief(o))
    n_before = h.audit_n()
    write_stream_file(sf, "running"); time.sleep(2.0)
    n_during = h.audit_n()
    check(n_during == n_before, "replay 18:27:03-18:27:47 (another app streams): zero requests during the stream", (n_before, n_during))
    stops.append(time.time() * 1000); write_stream_file(sf, "idle")
    time.sleep(0.537)
    o, _ = h.cmd("status")
    print("      status 0.537 s after the stop: " + brief(o) + f" settle_wait_ms={o.get('settle_wait_ms')} slow={o.get('slow')}")
    check(o and o.get("ok") and o.get("settle_wait_ms", 0) >= 1300 and not o.get("slow") and o.get("off_ran") is False,
          "replay 18:27:48 (the read that tripped the old watchdog, 0.537 s after the stop): waits ~1.46 s, then reads without a slow request; no failure off",
          o and brief(o))
    regs = (o or {}).get("regs") or {}
    check(o and o.get("mode") == "off" and regs.get("2050") == 0 and regs.get("2c80") == 0 and regs.get("2c83") == 3 and regs.get("2c8a") == 30,
          "replay: the firmware switched the light off at the stop (2050 00, 2c80 00; 2c83 03 and 2c8a 1e kept), as in the real log", regs)
    o, _ = h.cmd("after-video")
    wr = [f"{w['reg']} {w['pre']:02x}->{w['new']:02x} rb={w['rb']:02x}" for w in (o or {}).get("writes", [])]
    print(f"      after-video: {o and o.get('msg')} writes={wr}")
    check(o and o.get("ok") and wr == ["2c83 03->00 rb=00", "2c8a 1e->42 rb=42"] and o.get("off_ran") is False and o.get("rest") is True,
          "replay: after-video puts the cold block back to rest as a normal step (2c83 03->00, 2c8a 1e->42, both read back; not a failure off)", wr)
    o, _ = h.cmd("quit")
    ex = h.exit_line()
    h.p.wait(10)
    print("      " + ex_brief(ex) + f" code={h.p.returncode}")
    check(ex.get("reason") == "quit" and ex.get("off_ok") is True and ex.get("sel2_restored") is True and h.p.returncode == 0,
          "replay 18:28:24 shutdown: exit quit, off ok, selector 2 restored (the real session: exit watchdog, sel 2 NOT restored)")
    a = audit_read(h.audit)
    check(not [x for x in a if x.get("stream") != "idle"] and not in_settle(a, stops),
          f"replay audit: {len(a)} requests, none while streaming, none within 2000 ms of either stream stop", len(in_settle(a, stops)))

    print("\n=== A8b the same moment with the settle off (as the old helper had it): the watchdog split ===")
    write_stream_file(sf, "idle")
    h = Helper("A8b-nosettle", dict(REPLAY_ENV, LIGHTLAB_SIM_STREAM=sf, LIGHTLAB_SIM_SETTLE_MS="0"))
    h.cmd("cold-on-dim 30")
    write_stream_file(sf, "running"); time.sleep(1.0); write_stream_file(sf, "idle")
    time.sleep(0.537)
    o, seen = h.cmd("status")
    sl = (o or {}).get("slow") or {}
    print("      status 0.537 s after the stop: " + (brief(o) if o else "NO RESPONSE") + f" slow={sl}")
    check(o and o.get("slow_abort") is True and sl.get("req") == "SET_CUR XU4 sel 2 = 0x2050" and sl.get("ms", 0) >= 420 and sl.get("ioreturn") == "0x00000000"
          and o.get("off_ran") is False and not o.get("fail") and not [x for x in seen if x.get("event") == "exit"],
          "settle off: the first request (SET sel 2 = 0x2050) takes 420 ms and completes: the command stops (slow), NO failure off, NO exit", sl)
    o, _ = h.cmd("after-video")
    check(o and o.get("ok") and o.get("settle_wait_ms", 0) >= 500 and [w["reg"] for w in o.get("writes", [])] == ["2c83", "2c8a"],
          "settle off: after the 1 s pause the next command (after-video) works and restores rest as a normal step", o and brief(o))
    ex, rc = h.close()
    check(rc == 0 and ex.get("sel2_restored") is True, "settle off: normal end, selector 2 restored", ex_brief(ex))

    print("\n=== A8c a camera that really stops answering after the stream stop still takes the failure path ===")
    write_stream_file(sf, "idle")
    h = Helper("A8c-probe", dict(REPLAY_ENV, LIGHTLAB_SIM_STREAM=sf, LIGHTLAB_SIM_SETTLE_MS="0"))
    n0 = (h.first.get("req") or {}).get("n", 0)
    o, _ = h.cmd("cold-on-dim 30")
    n_cmd = (o.get("req") or {}).get("n", 0)       # the command's own request count (118 in lightlab-4)
    h.close()
    write_stream_file(sf, "idle")
    h = Helper("A8c-dead", dict(REPLAY_ENV, LIGHTLAB_SIM_STREAM=sf, LIGHTLAB_SIM_FAIL_AT=str(n0 + n_cmd + 1)))
    o, _ = h.cmd("cold-on-dim 30")
    check(o and o.get("ok") and o["req"]["n"] == n_cmd and n_cmd > 100, f"A8c: cold-on-dim 30 ok ({n_cmd} requests, as in the probe run)", o and o["req"])
    write_stream_file(sf, "running"); time.sleep(1.0); write_stream_file(sf, "idle")
    time.sleep(0.537)
    o, _ = h.cmd("status")
    ex = h.exit_line()
    h.p.wait(10)
    print("      " + (brief(o) if o else "NO RESPONSE") + " | " + ex_brief(ex) + f" code={h.p.returncode}")
    check(o and str(o.get("error", "")).startswith("usb-error: ") and (o.get("fail") or {}).get("kind") == "usb-error" and o.get("off_ran") is True
          and ex.get("reason") == "usb-error" and h.p.returncode == 10 and ex.get("sel2_restored") is False,
          "dead camera after the stop (requests fail): usb-error, failure off attempted, exit 10, selector 2 not touched (the off failed)", ex_brief(ex))
    write_stream_file(sf, "idle")
    h = Helper("A8d-timeout", dict(REPLAY_ENV, LIGHTLAB_SIM_STREAM=sf, LIGHTLAB_SIM_STOP_SLOW="2500:3000"))
    h.cmd("cold-on-dim 30")
    write_stream_file(sf, "running"); time.sleep(1.0); write_stream_file(sf, "idle")
    time.sleep(0.537)
    o, _ = h.cmd("status")
    ex = h.exit_line()
    h.p.wait(10)
    f = (o or {}).get("fail") or {}
    print("      " + (brief(o) if o else "NO RESPONSE") + " | " + ex_brief(ex) + f" code={h.p.returncode}")
    check(o and f.get("ioreturn") == "0xe00002d6" and o.get("off_ran") is True and ex.get("reason") == "usb-error" and h.p.returncode == 10,
          "first request after the settle times out (USB timeout 1500 ms, the hard limit): usb-error path, failure off, exit 10", f)

    print("\n=== B8 session replay through the server (settle mirrored: effective 'settling') ===")
    srv = Server(port, log_dir, REPLAY_ENV, name="B8-replay", idle_wait=8)
    stream(srv, "stopped", "page-load")
    st, o = srv.call("GET", "/api/status")
    check(st == 200 and o.get("ok"), "B8: page-load status ok")
    st, o = srv.call("POST", "/api/cold-on-dim", {"duty": 30})
    check(st == 200 and o.get("ok") and o.get("mode") == "cold-pwm", "B8: cold-on-dim 30 ok")
    check(srv.set_os("running"), "B8: another app streams: effective running")
    time.sleep(1.5)
    a0, r0 = srv.audit_n(), srv.n_requests()
    t_idle = time.time() * 1000
    check(srv.set_os("idle", wait="settling"), "B8: the app stops: effective 'settling' (not idle)")
    st, o = srv.call("GET", "/api/status")
    check(st == 409 and o.get("refused") and "settling after video" in str(o.get("error")) and (o.get("stream") or {}).get("effective") == "settling",
          "B8: status during the settle: 409 'camera settling after video', nothing sent", o.get("error"))
    st, o = srv.call("POST", "/api/after-video")
    check(st == 409, "B8: after-video during the settle: 409 too")
    v = srv.view()
    check(v.get("effective") == "settling" and isinstance(v.get("settle_left_ms"), int) and v["settle_left_ms"] > 0 and "camera settling after video" in v.get("why", ""),
          "B8: /api/state: effective settling, settle_left_ms > 0, why 'camera settling after video'", v)
    check(srv.n_requests() == r0 and srv.audit_n() == a0, "B8: nothing reached the helper or the camera while settling")
    ok = srv.wait_eff("idle", 4)
    dt = time.time() * 1000 - t_idle
    check(ok and 1900 <= dt <= 3000, f"B8: effective idle {dt / 1000:.2f} s after the stop (settle 2.0 s)", dt)
    st, o = srv.call("POST", "/api/after-video")
    wr = [f"{w['reg']} {w['pre']:02x}->{w['new']:02x}" for w in o.get("writes", [])]
    check(st == 200 and o.get("ok") and wr == ["2c83 03->00", "2c8a 1e->42"] and o.get("rest") is True and not o.get("slow"),
          "B8: the page's automatic read after the settle (POST /api/after-video): ok, cold block back to rest, no slow request", (st, wr, o.get("error")))
    a = audit_read(srv.audit)
    check(not in_settle(a, [t_idle]), "B8: zero requests reached the camera within 2000 ms of the stream stop")
    # apply right after a stop waits through the settle
    check(srv.set_os("running"), "B8: stream again")
    time.sleep(0.5)
    t_idle2 = time.time() * 1000
    srv.call("POST", "/api/sim/os-stream", {"state": "idle"}, quiet=True)
    st, o = srv.call("POST", "/api/apply", {"cmds": [["cold-on-dim", 30]], "wait_ms": 8000})
    check(st == 200 and o.get("ok") and o.get("waited_ms", 0) >= 1800, "B8: apply right after a stop waits through the settle, then sends", (st, o.get("waited_ms"), o.get("error")))
    check(not in_settle(audit_read(srv.audit), [t_idle2]), "B8: apply sent nothing within 2000 ms of the stop")
    rc = srv.stop()
    check(rc == 0, "B8: server exits 0")
    ex = [x for x in open(srv.log_file) if '"kind":"helper-exit"' in x]
    check(ex and '"sel2_restored":true' in ex[-1] and '"off_ok":true' in ex[-1], "B8: helper exit on server stop: off ok, selector 2 restored")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", choices=("gusgu", "helper"), default="gusgu")
    ap.add_argument("--bin", "--helper", dest="bin", default=None, help="binary under test (default build/gusgu, or lightlab/bin/iokit_uvc for --target helper)")
    ap.add_argument("--part", default="all", choices=("A", "B", "R", "all"))
    ap.add_argument("--port", type=int, default=0, help="port for server.py in Part B (default: a free one; 8765 is refused)")
    ap.add_argument("--log-dir", default=DEFAULT_LOG_DIR)
    a = ap.parse_args()
    global LOG, AUDIT_DIR, TARGET, HELPER
    TARGET = a.target
    HELPER = os.path.abspath(a.bin) if a.bin else (os.path.join(REPO, "build", "gusgu") if is_gusgu() else os.path.join(REPO, "lightlab", "bin", "iokit_uvc"))
    if not os.access(HELPER, os.X_OK):
        print(f"simcheck: binary {HELPER} not found / not executable")
        return 2
    if a.port == 8765:
        print("simcheck: port 8765 is the user's live light lab server; refusing")
        return 2
    if a.port == 0:
        import socket
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            a.port = s.getsockname()[1]
        if a.port == 8765:
            a.port = 8790
    os.makedirs(a.log_dir, exist_ok=True)
    path = os.path.join(a.log_dir, time.strftime("simcheck-%Y%m%d-%H%M%S-") + TARGET + "-sim.jsonl")
    LOG = open(path, "a")
    print(f"simcheck (SIMULATION ONLY) target={TARGET} helper={HELPER} server port={a.port}\nlog: {path}")
    print("dropped for this target: 0 checks (simcheck has no enum-safe checks; the FORBID audit below is added for gusgu)")
    with tempfile.TemporaryDirectory(prefix="lightlab-simcheck-") as tmp:
        AUDIT_DIR = os.path.join(tmp, "audit")
        os.makedirs(AUDIT_DIR)
        if a.part in ("A", "all"):
            part_a(tmp)
        if a.part in ("B", "all"):
            part_b(a.port, a.log_dir)
        if a.part in ("R", "all"):
            part_r(tmp, a.port, a.log_dir)
        n_aud, viol, win = audit_stats()
        forb = []       # T6: forbidden requests over every audit file of the run (checked below, after the files are gone)
        for p_ in sorted(glob.glob(os.path.join(AUDIT_DIR, "*.jsonl"))):
            forb += [(os.path.basename(p_), x) for x in audit_read(p_)
                     if FORBID(x.get("unit"), x.get("sel")) and (x.get("unit") == 3 or x.get("req") not in ("GET_LEN", "GET_INFO"))]
        # keep the audit next to the log, so the numbers can be re-checked
        try:
            with open(path.replace(".jsonl", "-audit.jsonl"), "w") as f:
                for p in sorted(glob.glob(os.path.join(AUDIT_DIR, "*.jsonl"))):
                    for line in audit_read(p):
                        f.write(json.dumps({"file": os.path.basename(p), **line}) + "\n")
        except OSError:
            pass
    print("\n=== write audit and request audit ===")
    sent = [w for w in WRITES if w[4]]
    bad = [w for w in sent if not approved(w[1], w[2], w[3])]
    check(not bad, f"all {len(sent)} sent writes are in the approved set (22 table rows; 0x2c8a / 0x2c9a only 01..62 or the init row 00 -> 42)", bad[:5])
    approved_self_test()
    regs_written = {w[1] for w in sent}
    check({"2c93", "2c90", "2c9a"} <= regs_written, "the run exercised all three new warm registers", sorted(regs_written))
    duty_max = max((w[3] for w in sent if w[1] in DUTY_REGS), default=0)
    print(f"  highest duty written: 0x{duty_max:02x}")
    check(n_aud > 0 and not viol, f"REQUEST AUDIT over every helper process of this run: {n_aud} requests audited, {len(viol)} violations (stream not idle)", viol[:3])
    if is_gusgu():
        check(n_aud > 0 and not forb, f"FORBID AUDIT over every audit file: {n_aud} requests, {len(forb)} to XU3 or to XU4 sel 9-13/15/22 other than GET_LEN/GET_INFO", forb[:3])
    else:
        print(f"  info (helper target, not counted): FORBID audit: {len(forb)} forbidden of {n_aud} requests")
    print(f"\nAUDIT TOTAL: requests audited={n_aud} violations={len(viol)} residual-window hits (random toggling only)={len(win)}")
    print(f"TOTAL: {RESULTS['pass']} pass, {RESULTS['fail']} fail")
    LOG.close()
    return 1 if RESULTS["fail"] else 0


if __name__ == "__main__":
    sys.exit(main())
