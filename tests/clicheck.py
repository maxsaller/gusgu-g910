"""tests/clicheck.py: black-box tests of the `gusgu` CLI as specified in README.md (CLI reference). Standard library only.

SIMULATION ONLY: every gusgu process started here gets --sim (the negative-control binary is only ever run with --sim, or
without it to check that it REFUSES). Nothing touches a camera, the device lock path is a temp file, port 8765 is never used.
Every test works in its own temp directory (device file, audit file, stream file) and only signals processes it started.

Usage: uv run --no-project python tests/clicheck.py [--bin build/gusgu] [--neg build/test/gusgu-nogate] [--jobs 8]
                                                      [--only SUBSTR] [--log-dir DIR]

What is covered (see the test functions):
  status text / --json (and the key set against the reference helper's `status` line when lightlab/bin/iokit_uvc exists),
  light off / cold N / warm N / cold bright / warm bright / duty / level (linear, gamma) / ramp (level, --duty) / after-video,
  the minimum visible duty (14 refused with exit 2 and nothing written; --raw allows 1..14), channel switches always through
  off (never both on: replayed from the audit and read from the device file), exit codes 12 4 5 6 7 10 13 1 (and 2),
  watch --once (0/3/4) and watch --json = stream-watch lines, cam list/get/set (gated by default, --ungated for CT/PU only),
  GUSGU_SIM_DEVICE persistence across invocations, legacy LIGHTLAB_SIM_* names, the negative-control binary.
Where the contract is silent the check is loose and says so in its label (never silently loosened: see `LOOSE` labels).
Every test also applies the audit rule: no request reached the emulated camera while the stream file was not idle (except the
--ungated CT/PU test, which checks that only units 1/2 were touched), and no request to XU3 or to XU4 selectors 9-13/15/22
other than GET_LEN/GET_INFO.
"""
import argparse
import json
import os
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
BIN = os.path.join(REPO, "build", "gusgu")
NEG = os.path.join(REPO, "build", "test", "gusgu-nogate")
HELPER = os.path.join(REPO, "lightlab", "bin", "iokit_uvc")      # reference only, always --sim
REST = {"2050": 0, "204c": 0, "2c80": 0, "2c83": 0, "2c8a": 0x42, "2c90": 0, "2c93": 0, "2c9a": 0x42}
CAM_NAMES = ["brightness", "contrast", "hue", "saturation", "sharpness", "gamma", "white-balance-temperature", "white-balance-auto",
             "backlight-compensation", "power-line-frequency", "exposure-mode", "exposure-time", "focus", "focus-auto"]
CAM_CT_PU = {1, 2}
FORBID = lambda unit, sel: unit == 3 or (unit == 4 and (9 <= sel <= 13 or sel in (15, 22)))


def nm(name, legacy=False):
    """The one place the CLI's environment names are built (GUSGU_* canonical, LIGHTLAB_* legacy)."""
    if legacy:
        return "LIGHTLAB_" + ("WATCHDOG_MS" if name == "SLOW_LIMIT_MS" else name)
    return "GUSGU_" + name


class R:
    def __init__(self, rc, out, err, secs):
        self.rc, self.out, self.err, self.secs = rc, out, err, secs
        self.json = None
        for line in reversed(out.strip().splitlines()):
            try:
                o = json.loads(line)
            except ValueError:
                continue
            if isinstance(o, dict):
                self.json = o
                break

    def __repr__(self):
        return "rc=%s out=%r err=%r" % (self.rc, self.out[:200], self.err[:200])


class T:
    """One scenario: temp dir with device / audit / stream files, and the checks collected for it."""

    def __init__(self, name):
        self.name = name
        self.wd = tempfile.mkdtemp(prefix="clicheck-%s-" % name)
        self.dev = os.path.join(self.wd, "device")
        self.aud = os.path.join(self.wd, "audit.jsonl")
        self.stream = os.path.join(self.wd, "stream")
        self.lock = os.path.join(self.wd, "lock")
        self.results = []
        self.set_stream("idle")

    def check(self, cond, label, detail=""):
        self.results.append((bool(cond), label, str(detail)[:400]))
        return bool(cond)

    def set_stream(self, state):
        if state == "missing":
            try:
                os.unlink(self.stream)
            except FileNotFoundError:
                pass
            return
        tmp = self.stream + ".w"
        with open(tmp, "w") as f:
            f.write(state + "\n")
        os.replace(tmp, self.stream)

    def env(self, extra=None, legacy=False, settle="0", binary=None):
        e = {k: v for k, v in os.environ.items() if not k.startswith(("LIGHTLAB_", "GUSGU_"))}
        e[nm("SIM_DEVICE", legacy)] = self.dev
        e[nm("SIM_AUDIT", legacy)] = self.aud
        e[nm("LOCK", legacy)] = self.lock
        e[nm("SIM_STREAM", legacy)] = self.stream
        if settle is not None:
            e[nm("SIM_SETTLE_MS", legacy)] = settle
        for k, v in (extra or {}).items():
            e[nm(k, legacy)] = v
        return e

    def cli(self, *args, extra=None, legacy=False, settle="0", binary=None, timeout=90, sim=True, stdin=""):
        argv = [binary or BIN] + [str(a) for a in args] + (["--sim"] if sim and "--sim" not in args else [])
        t0 = time.time()
        p = subprocess.run(argv, env=self.env(extra, legacy, settle), capture_output=True, text=True, timeout=timeout, input=stdin)
        return R(p.returncode, p.stdout, p.stderr, time.time() - t0)

    def popen(self, *args, extra=None, legacy=False, settle="0", stdin=False):
        argv = [BIN] + [str(a) for a in args] + (["--sim"] if "--sim" not in args else [])
        return subprocess.Popen(argv, env=self.env(extra, legacy, settle), stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    # ---- the emulated camera's side
    def audit(self):
        out = []
        try:
            with open(self.aud, encoding="utf-8") as f:
                for line in f:
                    try:
                        out.append(json.loads(line))
                    except ValueError:
                        pass
        except OSError:
            pass
        return out

    def regs(self):
        r = dict(REST)
        try:
            with open(self.dev) as f:
                for line in f.read().splitlines()[1:]:
                    a, v = line.split()
                    r[a] = int(v, 16)
        except (OSError, ValueError):
            pass
        return r

    def writes(self, audit=None):
        """[(reg, value)] of every selector-3 SET in the audit, in order (selector 2 tracked)."""
        out, addr = [], None
        for a in self.audit() if audit is None else audit:
            if a.get("unit") == 4 and a.get("req") == "SET_CUR":
                v = a.get("value", "")
                if a.get("sel") == 2 and len(v) == 4:
                    addr = int(v[2:4] + v[0:2], 16)
                elif a.get("sel") == 3 and addr is not None:
                    out.append((addr, int(v, 16)))
        return out

    def both_on(self, audit=None):
        """Replay of the writes: the (reg, value) at which 0x2050 bit 2 and 0x204c bit 2 were both set, if ever."""
        regs = {0x2050: 0, 0x204c: 0}
        for reg, val in self.writes(audit):
            regs[reg] = val
            if regs[0x2050] & 4 and regs[0x204c] & 4:
                return (reg, val)
        return None

    def clean(self, label="", allow_units=None):
        """The audit rule on this scenario's whole audit."""
        a = self.audit()
        bad = [x for x in a if x.get("stream") != "idle"]
        if allow_units is not None:
            self.check(all(x.get("unit") in allow_units for x in bad), "%saudit: requests during a non-idle stream only to units %s" % (label, sorted(allow_units)), bad[:2])
        else:
            self.check(not bad, "%saudit: no request reached the camera while the stream was not idle (%d requests)" % (label, len(a)), bad[:2])
        forb = [x for x in a if FORBID(x.get("unit"), x.get("sel")) and (x.get("unit") == 3 or x.get("req") not in ("GET_LEN", "GET_INFO"))]
        self.check(not forb, "%saudit: nothing to XU3 / XU4 sel 9-13/15/22 beyond GET_LEN/GET_INFO" % label, forb[:2])
        self.check(self.both_on(a) is None, "%snever both channels on (replayed writes)" % label, self.both_on(a))
        r = self.regs()
        self.check(not (r["2050"] & 4 and r["204c"] & 4), "%snever both channels on (device file)" % label, r)

    def done(self):
        shutil.rmtree(self.wd, ignore_errors=True)
        return self.results


def sj(t, extra=None, **kw):
    """status --json -> (R, json)."""
    r = t.cli("status", "--json", extra=extra, **kw)
    return r, (r.json or {})


def no_requests(t):
    return len(t.audit()) == 0


TESTS = []


def test(fn):
    TESTS.append(fn)
    return fn


# ------------------------------------------------------------------------------------------------------ meta, usage
@test
def t_meta_usage():
    t = T("usage")
    r = t.cli("--version", sim=False)
    t.check(r.rc == 0 and r.out.strip() != "", "--version: exit 0, prints something", r)
    for h in ("--help", "-h"):
        r = t.cli(h, sim=False)
        t.check(r.rc == 0 and r.out.strip() != "", "%s: exit 0, prints usage on stdout" % h, r)
    for args in (["bogus"], ["light"], ["light", "cold"], ["light", "bogus"], ["light", "duty"], ["light", "level", "cold"], ["light", "cold", "abc"],
                 ["light", "cold", "0"], ["light", "cold", "99"], ["light", "warm", "100"], ["light", "cold", "-5"], ["light", "cold", "12.5"],
                 ["light", "cold", "0", "--raw"], ["light", "cold", "99", "--raw"], ["light", "duty", "0"], ["light", "duty", "99"],
                 ["cam"], ["cam", "get"], ["cam", "get", "nosuchcontrol"], ["cam", "set", "brightness"], ["cam", "set", "brightness", "xyz"],
                 ["watch", "x"], ["stream-watch", "5"], ["stream-watch", "1001"], ["--nosuchoption", "status"]):
        r = t.cli(*args)
        t.check(r.rc == 1, "usage error exit 1: gusgu %s" % " ".join(args), r)
    t.check(no_requests(t), "usage errors: the device is not opened (no request in the audit)")
    # bad environment
    for legacy in (False, True):
        for v in ("5", "1401", "abc"):
            r = t.cli("status", extra={"SLOW_LIMIT_MS": v}, legacy=legacy)
            t.check(r.rc == 1 and "20..1400" in r.err + r.out, "%s=%s: exit 1 (20..1400)" % (nm("SLOW_LIMIT_MS", legacy), v), r)
    t.check(no_requests(t), "bad slow-limit environment: nothing sent")
    return t.done()


# ------------------------------------------------------------------------------------------------------ status
@test
def t_status():
    t = T("status")
    r = t.cli("status")
    t.check(r.rc == 0 and r.out.strip() != "" and r.json is None, "status (text): exit 0, human text (not JSON)", r)
    t.check("off" in r.out.lower(), "status (text) at rest says off", r.out[:200])
    r, o = sj(t)
    t.check(r.rc == 0 and len(r.out.strip().splitlines()) == 1 and o.get("event") == "status", "status --json: exit 0, exactly one line, event status", r)
    t.check(o.get("read_ok") is True and o.get("mode") == "off" and o.get("block") == "button" and o.get("rest") is True
            and (o.get("stream") or {}).get("state") == "idle", "status --json at rest: read_ok, mode off, block button, rest, stream idle",
            {k: o.get(k) for k in ("read_ok", "mode", "block", "rest", "stream")})
    t.check(isinstance(o.get("regs"), dict) and len(o["regs"]) == 32 and o["regs"].get("2c8a") == 0x42, "status --json: 32 registers, 2c8a at rest 0x42", len(o.get("regs") or {}))
    t.check(o.get("sel2_restored") is True, "status restores selector 2 itself (sel2_restored true)", o.get("sel2_restored"))
    t.cli("light", "cold", 30)
    r = t.cli("status")
    t.check(r.rc == 0 and "cold" in r.out.lower() and "30" in r.out, "status (text) with cold at 30: names the channel and the duty", r.out[:200])
    t.clean()
    return t.done()


@test
def t_status_keys_vs_helper():
    t = T("statuskeys")
    if not os.access(HELPER, os.X_OK):
        t.check(True, "SKIPPED: lightlab/bin/iokit_uvc not present (key comparison with the reference helper)")
        return t.done()
    # both with the LEGACY names (the helper only knows those; gusgu accepts them too)
    for label, pre in (("at rest", []), ("cold on", ["cold", "30"]), ("warm on", ["warm", "20"])):
        wd2 = tempfile.mkdtemp(prefix="clicheck-keys-")
        e = {k: v for k, v in os.environ.items() if not k.startswith(("LIGHTLAB_", "GUSGU_"))}
        e.update({"LIGHTLAB_SIM_DEVICE": os.path.join(wd2, "dev"), "LIGHTLAB_SIM_SETTLE_MS": "0", "LIGHTLAB_SIM_STREAM": os.path.join(wd2, "stream")})
        with open(e["LIGHTLAB_SIM_STREAM"], "w") as f:
            f.write("idle\n")
        if pre:     # the light is set by gusgu itself (the helper's serve would switch it off again at EOF); the state persists in the device file
            subprocess.run([BIN, "light", pre[0], pre[1], "--sim"], env=e, capture_output=True, text=True, timeout=60)
        try:
            h = subprocess.run([HELPER, "status", "--sim"], env=e, capture_output=True, text=True, timeout=60)
        except OSError as ex:     # e.g. a Mach-O helper on Linux (Exec format error): same as "not present"
            shutil.rmtree(wd2, ignore_errors=True)
            t.check(True, "SKIPPED: lightlab/bin/iokit_uvc cannot be run here (%s) (key comparison with the reference helper)" % ex)
            return t.done()
        g = subprocess.run([BIN, "status", "--sim", "--json"], env=e, capture_output=True, text=True, timeout=60)
        try:
            ho, go = json.loads(h.stdout.strip().splitlines()[-1]), json.loads(g.stdout.strip().splitlines()[-1])
        except (ValueError, IndexError):
            t.check(False, "status --json vs the helper's status line (%s): both parse" % label, (h.stdout[:100], g.stdout[:100]))
            shutil.rmtree(wd2, ignore_errors=True)
            continue
        t.check(set(ho) == set(go), "status --json (%s): same top-level keys as the helper's status line" % label, (sorted(set(ho) ^ set(go))))
        for k in ("stream", "blocks", "req"):
            if isinstance(ho.get(k), dict) and isinstance(go.get(k), dict):
                t.check(set(ho[k]) == set(go[k]), "status --json (%s): same keys in %s" % (label, k), sorted(set(ho[k]) ^ set(go[k])))
        stable = ("event", "read_ok", "mode", "channel", "duty", "block", "rest", "regs", "can")
        t.check(all(ho.get(k) == go.get(k) for k in stable), "status --json (%s): same values for %s" % (label, ",".join(stable)),
                [k for k in stable if ho.get(k) != go.get(k)])
        t.check(h.returncode == g.returncode == 0, "status (%s): both exit 0" % label, (h.returncode, g.returncode))
        shutil.rmtree(wd2, ignore_errors=True)
    return t.done()


# ------------------------------------------------------------------------------------------------------ light commands
@test
def t_light_sequence():
    t = T("light")
    r = t.cli("light", "cold", 30)
    rg = t.regs()
    t.check(r.rc == 0 and rg["2050"] & 4 and rg["2c80"] == 1 and rg["2c83"] == 3 and rg["2c8a"] == 30, "light cold 30: exit 0, cold PWM at duty 30 in the device", (r, rg))
    t.check(r.out.strip() != "" and r.json is None, "light cold 30 (text): short human output", r.out[:200])
    r, o = sj(t)
    t.check(o.get("mode") == "cold-pwm" and o.get("duty") == 30 and o.get("channel") == "cold", "state persists to the next invocation (GUSGU_SIM_DEVICE): cold-pwm 30",
            {k: o.get(k) for k in ("mode", "duty", "channel")})
    r = t.cli("light", "duty", 45)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 45, "light duty 45: live change, 0x2c8a = 45", (r, t.regs()["2c8a"]))
    r = t.cli("light", "cold", "bright")
    rg = t.regs()
    t.check(r.rc == 0 and rg["2050"] & 4 and rg["2c80"] == 0 and rg["2c83"] == 0, "light cold bright: switch on, PWM off, mode full", rg)
    r = t.cli("light", "duty", 40)
    t.check(r.rc == 2 and t.regs()["2c8a"] == 45, "light duty 40 while cold-bright: refused (exit 2), nothing written", r)
    r = t.cli("light", "cold", 25)
    rg = t.regs()
    t.check(r.rc == 0 and rg["2c80"] == 1 and rg["2c83"] == 3 and rg["2c8a"] == 25, "light cold 25 from bright: back to PWM at 25", rg)
    # warm
    n = len(t.audit())
    r = t.cli("light", "warm", 22)
    rg = t.regs()
    ws = t.writes(t.audit()[n:])
    t.check(r.rc == 0 and rg["204c"] & 4 and rg["2c90"] == 1 and rg["2c93"] == 3 and rg["2c9a"] == 22 and not rg["2050"] & 4 and rg["2c80"] == 0 and rg["2c8a"] == 0x42,
            "light warm 22 from cold-pwm: cold fully off first (back at rest), warm PWM at 22", (r, rg))
    off_i = [i for i, w in enumerate(ws) if w == (0x2050, 0)]
    on_i = [i for i, w in enumerate(ws) if w[0] == 0x204c and w[1] & 4]
    t.check(off_i and on_i and off_i[0] < on_i[0], "cold -> warm passes through off: the cold switch off is written before the warm switch on", ws[:12])
    r = t.cli("light", "duty", 33)
    t.check(r.rc == 0 and t.regs()["2c9a"] == 33, "light duty 33 on the warm channel: 0x2c9a", t.regs()["2c9a"])
    r = t.cli("light", "warm", "bright")
    rg = t.regs()
    t.check(r.rc == 0 and rg["204c"] & 4 and rg["2c90"] == 0 and rg["2c93"] == 0, "light warm bright: warm switch on, PWM off", rg)
    n = len(t.audit())
    r = t.cli("light", "cold", "bright")
    rg = t.regs()
    ws = t.writes(t.audit()[n:])
    off_i = [i for i, w in enumerate(ws) if w[0] == 0x204c and not w[1] & 4]
    on_i = [i for i, w in enumerate(ws) if w == (0x2050, 4)]
    t.check(r.rc == 0 and rg["2050"] & 4 and not rg["204c"] & 4 and off_i and on_i and off_i[0] < on_i[0],
            "light cold bright from warm-bright: warm switch off written before the cold switch on", (r, ws[:8]))
    r = t.cli("light", "off")
    rg = t.regs()
    t.check(r.rc == 0 and all((rg[k] & (0xf7 if k == "204c" else 0xff)) == v for k, v in REST.items()), "light off: everything back to rest", rg)
    r, o = sj(t)
    t.check(o.get("mode") == "off" and o.get("rest") is True, "status after light off: mode off, rest")
    n = len(t.writes())
    r = t.cli("light", "off")
    t.check(r.rc == 0 and len(t.writes()) == n, "light off again (already off): exit 0, writes nothing new", r)
    t.clean()
    return t.done()


@test
def t_light_json():
    t = T("lightjson")
    r = t.cli("light", "cold", 30, "--json")
    o = r.json or {}
    need = {"cmd", "ok", "refused", "error", "msg", "exit", "writes", "regs", "mode", "channel", "duty", "block", "stream", "req"}
    t.check(r.rc == 0 and len(r.out.strip().splitlines()) == 1 and need <= set(o), "light cold 30 --json: one object with the contract's keys", sorted(need - set(o)))
    t.check(o.get("ok") is True and o.get("refused") is False and o.get("exit") == 0 and o.get("mode") == "cold-pwm" and o.get("channel") == "cold"
            and o.get("duty") == 30 and isinstance(o.get("writes"), list) and len(o["writes"]) >= 3, "light cold 30 --json: ok, exit 0, cold-pwm, duty 30, writes listed",
            {k: o.get(k) for k in ("ok", "refused", "exit", "mode", "duty")})
    r = t.cli("--json", "light", "duty", 14)
    o = r.json or {}
    t.check(r.rc == 2 and o.get("ok") is False and o.get("exit") == 2 and o.get("refused") is True and o.get("error"), "--json light duty 14: exit 2, JSON ok false, exit 2, refused, error text (global option first)", r)
    r = t.cli("light", "off", "--json")
    t.check(r.rc == 0 and (r.json or {}).get("ok") is True, "light off --json: ok", r)
    t.clean()
    return t.done()


@test
def t_min_duty():
    t = T("minduty")
    for args in (["light", "cold", 14], ["light", "warm", 14], ["light", "cold", 1]):
        r = t.cli(*args)
        t.check(r.rc == 2, "gusgu %s: duty below the minimum visible duty is refused, exit 2" % " ".join(map(str, args)), r)
    a = t.audit()
    t.check(not t.writes(a), "refused duties: the audit has no SET to selector 3 (nothing written)", t.writes(a)[:3])
    r = t.cli("light", "cold", 15)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 15, "light cold 15: allowed (the minimum visible duty)", (r, t.regs()["2c8a"]))
    n = len(t.writes())
    r = t.cli("light", "duty", 14)
    t.check(r.rc == 2 and len(t.writes()) == n and t.regs()["2c8a"] == 15, "light duty 14 while on: refused, exit 2, nothing written", r)
    r = t.cli("light", "duty", 14, "--raw")
    t.check(r.rc == 0 and t.regs()["2c8a"] == 14, "light duty 14 --raw: allowed", (r, t.regs()["2c8a"]))
    r = t.cli("--raw", "light", "cold", 1)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 1, "--raw light cold 1: allowed (global option before the command)", (r, t.regs()["2c8a"]))
    r = t.cli("light", "warm", 10, "--raw")
    t.check(r.rc == 0 and t.regs()["2c9a"] == 10 and not t.regs()["2050"] & 4, "light warm 10 --raw: allowed, cold went off first", t.regs())
    r = t.cli("light", "level", "cold", 1)
    t.check(r.rc == 0 and t.regs()["2c8a"] >= 15, "light level cold 1: the level curve never goes below the minimum duty (>= 15)", t.regs()["2c8a"])
    t.clean()
    return t.done()


@test
def t_level():
    t = T("level")
    r = t.cli("light", "level", "cold", 50)
    d = t.regs()["2c8a"]
    t.check(r.rc == 0 and abs(d - 36) <= 1 and t.regs()["2c80"] == 1, "light level cold 50 (gamma 2, min 15): duty about 36", (r, d))
    r = t.cli("light", "level", "cold", 50, "--linear")
    d = t.regs()["2c8a"]
    t.check(r.rc == 0 and abs(d - 57) <= 1, "light level cold 50 --linear: duty about 57", (r, d))
    r = t.cli("light", "level", "cold", 50, "--gamma", 3)
    d = t.regs()["2c8a"]
    t.check(r.rc == 0 and abs(d - 25) <= 1, "light level cold 50 --gamma 3: duty about 25", (r, d))
    r = t.cli("light", "level", "cold", 100)
    rg = t.regs()
    t.check(r.rc == 0 and rg["2050"] & 4 and rg["2c80"] == 0 and rg["2c83"] == 0, "light level cold 100: bright mode", rg)
    r = t.cli("light", "level", "warm", 60)
    rg = t.regs()
    t.check(r.rc == 0 and rg["204c"] & 4 and not rg["2050"] & 4 and rg["2c90"] == 1 and 15 <= rg["2c9a"] <= 98, "light level warm 60 from cold bright: through off, warm PWM", rg)
    r = t.cli("light", "level", "warm", 0)
    t.check(r.rc == 0 and not t.regs()["204c"] & 4, "light level warm 0: off", t.regs())
    r, o = sj(t)
    t.check(o.get("mode") == "off", "after level 0: status mode off", o.get("mode"))
    for args in (["light", "level", "cold", 101], ["light", "level", "cold", -1], ["light", "level", "cold", "x"], ["light", "level", "both", 50]):
        r = t.cli(*args)
        t.check(r.rc in (1, 2), "LOOSE gusgu %s: rejected (exit 1 or 2; the contract does not say which)" % " ".join(map(str, args)), r)
    t.clean()
    return t.done()


@test
def t_ramp():
    t = T("ramp")
    r = t.cli("light", "ramp", "cold", 0, 100, 400)
    rg = t.regs()
    t.check(r.rc == 0 and rg["2050"] & 4 and rg["2c80"] == 0, "light ramp cold 0 100 400 from off: ends in bright mode", (r, rg))
    r = t.cli("light", "ramp", "cold", 100, 0, 400)
    rg = t.regs()
    t.check(r.rc == 0 and not rg["2050"] & 4, "light ramp cold 100 0 400: ends off", (r, rg))
    r = t.cli("light", "cold", 30)
    r = t.cli("light", "ramp", 20, 70, 400)
    rg = t.regs()
    t.check(r.rc == 0 and rg["2050"] & 4 and rg["2c80"] == 1 and 15 <= rg["2c8a"] <= 98, "light ramp 20 70 400 (channel defaults to the active one): ends in PWM", (r, rg))
    r = t.cli("light", "ramp", "--duty", 20, 60, 400)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 60, "light ramp --duty 20 60 400: protocol linear duty ramp, ends at duty 60", (r, t.regs()["2c8a"]))
    r = t.cli("light", "ramp", "--duty", 60, 40, 300, "--step", 5)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 40, "light ramp --duty 60 40 300 --step 5: ends at 40", (r, t.regs()["2c8a"]))
    r = t.cli("light", "off")
    r = t.cli("light", "ramp", 10, 50, 300)
    t.check(r.rc in (1, 2), "LOOSE light ramp without a channel while the light is off: rejected (exit 1 or 2; the contract only says 'channel required')", r)
    r = t.cli("light", "ramp", "warm", 10, 60, 400, "--linear")
    rg = t.regs()
    t.check(r.rc == 0 and rg["204c"] & 4 and rg["2c90"] == 1, "light ramp warm 10 60 400 --linear from off: warm PWM", (r, rg))
    r = t.cli("light", "cold", 30)
    r = t.cli("light", "ramp", "--duty", 20, 60, 300, "--json")
    t.check(r.rc == 0 and (r.json or {}).get("ok") is True and (r.json or {}).get("exit") == 0, "light ramp --duty --json: exit 0, one object ok", r)
    t.clean()
    return t.done()


@test
def t_after_video():
    t = T("aftervideo")
    r = t.cli("light", "after-video")
    t.check(r.rc == 0, "light after-video at rest: exit 0", r)
    n = len(t.writes())
    t.check(n == 0, "light after-video at rest: nothing written (no video seen)", t.writes())
    t.cli("light", "cold", 30)
    r = t.cli("light", "after-video")
    t.check(r.rc == 0, "LOOSE light after-video with the light on and no video seen: exit 0 (read only)", r)
    t.clean()
    return t.done()


# ------------------------------------------------------------------------------------------------------ exit codes
@test
def t_cold_boot():
    t = T("coldboot")
    env = {"SIM_COLD_BOOT": "1"}
    for args in (["light", "cold", 30], ["light", "warm", 30], ["light", "cold", "bright"], ["light", "warm", "bright"], ["light", "level", "cold", 50]):
        r = t.cli(*args, extra=env)
        t.check(r.rc == 12, "cold boot: gusgu %s -> exit 12" % " ".join(map(str, args)), r)
    t.check(not t.writes(), "cold boot: nothing written (no SET to selector 3)", t.writes()[:3])
    r = t.cli("status", "--json", extra=env)
    t.check(r.rc == 0 and (r.json or {}).get("block") == "cold-boot", "cold boot: status reports block cold-boot, exit 0", r)
    r = t.cli("light", "off", extra=env)
    t.check(r.rc == 0 and not t.writes(), "cold boot: light off is allowed and writes nothing", r)
    r = t.cli("light", "cold", 30, extra=env, legacy=True)
    t.check(r.rc == 12, "cold boot with the legacy name LIGHTLAB_SIM_COLD_BOOT: exit 12", r)
    t.check("light init-blocks" in r.err, "cold boot: the exit-12 hint names `light init-blocks`", r)
    # init-blocks: refused unless pristine (nothing written), then the seven init writes in firmware order, then a no-op
    r = t.cli("light", "init-blocks", "extra", extra=env)
    t.check(r.rc == 1 and not t.writes(), "light init-blocks with an argument: usage, exit 1, nothing sent", r)
    n0 = len(t.writes())
    if os.path.exists(t.dev):
        os.unlink(t.dev)   # a fresh emulated power-up, so that the SIM_REGS preset applies (a saved device file replaces presets)
    r = t.cli("light", "init-blocks", "--json", extra=dict(env, SIM_REGS="2c94:63"))
    o = r.json or {}
    t.check(r.rc == 2 and o.get("refused") is True and str(o.get("error", "")).startswith("init-blocks refused: ") and len(t.writes()) == n0,
            "cold boot with 0x2c94 already 63 (partly initialised): init-blocks refused, exit 2, nothing written", r)
    os.unlink(t.dev)   # back to the pristine power-up state (a replug)
    r = t.cli("light", "init-blocks", extra=env)
    init = [(0x2c81, 0x04), (0x2c84, 0x63), (0x2c8a, 0x42), (0x2c05, 0x01), (0x2c91, 0x04), (0x2c94, 0x63), (0x2c9a, 0x42)]
    t.check(r.rc == 0 and "PWM blocks initialised" in r.out and r.out.count(": ok, read back ") == 7,"cold boot: light init-blocks -> exit 0, 7 writes printed with read-backs", r)
    t.check(t.writes()[n0:] == init, "cold boot: exactly the seven init writes, in firmware order", t.writes()[n0:])
    g = t.regs()
    t.check(all(g.get("%04x" % a) == v for a, v in init), "cold boot: the registers hold the init values afterwards", g)
    r = t.cli("status", "--json", extra=env)
    t.check(r.rc == 0 and (r.json or {}).get("block") == "button" and (r.json or {}).get("rest") is True, "after init-blocks: status block button, rest", r)
    n1 = len(t.writes())
    r = t.cli("light", "init-blocks", "--json", extra=env)
    t.check(r.rc == 0 and (r.json or {}).get("ok") is True and str((r.json or {}).get("msg", "")).startswith("already initialised") and len(t.writes()) == n1,
            "init-blocks again: ok, already initialised, nothing written", r)
    r = t.cli("light", "cold", 30, extra=env)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 30, "after init-blocks: light cold 30 works", r)
    r = t.cli("light", "off", extra=env)
    t.check(r.rc == 0, "light off", r)
    t.clean()
    return t.done()


@test
def t_stream_not_idle():
    t = T("streamrunning")
    cmds = [["status"], ["status", "--json"], ["light", "off"], ["light", "cold", 30], ["light", "warm", "bright"], ["light", "duty", 30], ["light", "level", "cold", 50],
            ["light", "ramp", "cold", 0, 50, 100], ["light", "ramp", "--duty", 20, 30, 100], ["light", "after-video"]]
    for state in ("running", "error", "missing"):
        t.set_stream(state)
        for c in cmds:
            r = t.cli(*c)
            t.check(r.rc == 4, "stream %s: gusgu %s -> exit 4" % (state, " ".join(map(str, c))), r)
        t.check(no_requests(t), "stream %s: ZERO requests reached the camera (audit empty)" % state, len(t.audit()))
    t.set_stream("running")
    r = t.cli("status", "--json")
    o = r.json or {}
    t.check(r.rc == 4 and o.get("read_ok") is False and (o.get("stream") or {}).get("state") == "running", "status --json with video running: exit 4, read_ok false, stream running", r)
    r = t.cli("light", "cold", 30, "--json")
    o = r.json or {}
    t.check(r.rc == 4 and o.get("ok") is False and o.get("exit") == 4 and str(o.get("error", "")).startswith("stream:"), "light cold 30 --json with video running: exit 4, error 'stream: ...'", r)
    r = t.cli("light", "cold", 30, "--ungated")
    t.check(r.rc in (1, 4) and no_requests(t), "LOOSE --ungated never lets the light through (exit 1 usage or 4; zero requests)", r)
    r = t.cli("status", "--ungated")
    t.check(r.rc in (1, 4) and no_requests(t), "LOOSE status --ungated: still refused (exit 1 or 4; zero requests)", r)
    # a recovered stream: the same commands work again
    t.set_stream("idle")
    r = t.cli("light", "cold", 30)
    t.check(r.rc == 0, "stream idle again: light cold 30 works", r)
    t.clean()
    return t.done()


@test
def t_settling():
    t = T("settling")
    # a one-shot process waits a full settle period before its first request
    t0 = time.time() * 1000
    r = t.cli("status", "--json", settle="2000")
    a = t.audit()
    o = r.json or {}
    t.check(r.rc == 0 and o.get("settle_wait_ms", 0) >= 1990 and a and a[0]["t_ms"] >= t0 + 1995, "one-shot status with the real settle 2000 ms: waits a full period, first request >= 2000 ms after the start",
            {"rc": r.rc, "wait": o.get("settle_wait_ms")})
    # the stream comes back during the settle wait: refused, exit 4, nothing sent
    os.unlink(t.aud)
    p = t.popen("light", "cold", 30, settle="2000")
    time.sleep(0.5)
    t.set_stream("running")
    time.sleep(0.4)
    t.set_stream("idle")
    out, err = p.communicate(timeout=30)
    t.check(p.returncode == 4 and no_requests(t), "stream back during the settle wait: exit 4 (settling / not idle), zero requests", (p.returncode, out[:100], err[:200]))
    # SIGINT during the settle wait: exit 13
    p = t.popen("status", settle="2000")
    time.sleep(0.5)
    p.send_signal(signal.SIGINT)
    out, err = p.communicate(timeout=30)
    t.check(p.returncode == 13 and no_requests(t), "SIGINT during the settle wait: exit 13 (cancelled), zero requests", (p.returncode, err[:200]))
    t.clean()
    return t.done()


@test
def t_stream_mid_command():
    out = []
    for k in (1, 30, 130):      # 1: the first request; 30: inside the open's init reads; 130: inside the command's writes
        t = T("mid%d" % k)
        r = t.cli("light", "cold", 30, extra={"SIM_STREAM_AT": "%d:running" % k})
        a = t.audit()
        want = 4 if k == 1 else 5
        if k == 30:
            t.check(r.rc in (4, 5), "LOOSE stream starts at request 30 (inside open's init) of light cold 30: exit 4 or 5 (the contract does not say)", r)
        else:
            t.check(r.rc == want, "stream starts at request %d of light cold 30: exit %d (%s)" % (k, want, "refused cleanly" if k == 1 else "video started during the command"), r)
        t.check(len(a) == k - 1 and not [x for x in a if x.get("stream") != "idle"], "flip at request %d: exactly %d requests reached the camera, none while running" % (k, k - 1), len(a))
        if k > 1:
            t.set_stream("idle")
            r2, o = sj(t)
            t.check(r2.rc == 0 and o.get("read_ok") is True, "after the stream is gone the camera is usable again (status exit 0)", r2)
        t.clean()
        out += t.done()
    t = T("midstatus")
    r = t.cli("status", extra={"SIM_STREAM_AT": "5:running"})
    t.check(r.rc == 4 and len(t.audit()) == 4, "status with the stream starting at request 5: exit 4, exactly 4 requests", (r, len(t.audit())))
    t.clean()
    return out + t.done()


@test
def t_slow():
    t = T("slow")
    r = t.cli("light", "cold", 30, extra={"SIM_SLOW_AT": "160:400"})
    t.check(r.rc == 6, "a 400 ms request (limit 200) mid-command: exit 6 (slow)", r)
    rg = t.regs()
    t.check(any(rg[k] != v for k, v in REST.items()), "slow: the camera is left as is (no failure off: the registers are not back at rest)", rg)
    a = t.audit()
    t.check(160 <= len(a) <= 164, "slow: the command stopped right after the slow request (+ the selector-2 restore after the pause): %d requests" % len(a))
    t.cli("light", "off")
    r = t.cli("light", "cold", 30, extra={"SIM_SLOW_AT": "130:150"})
    t.check(r.rc == 0, "a 150 ms request is below the 200 ms limit: exit 0", r)
    r = t.cli("light", "off")
    for legacy in (False, True):
        r = t.cli("light", "cold", 30, extra={"SLOW_LIMIT_MS": "100", "SIM_SLOW_AT": "130:150"}, legacy=legacy)
        t.check(r.rc == 6, "%s=100: a 150 ms request is slow, exit 6" % nm("SLOW_LIMIT_MS", legacy), r)
        t.cli("light", "off")
    r = t.cli("status", "--json", extra={"SIM_SLOW_AT": "20:400"})
    t.check(r.rc == 6 and (r.json or {}).get("read_ok") is False and str((r.json or {}).get("error", "")).startswith("slow: "), "one-shot status with a slow request mid-read: exit 6, read_ok false, error 'slow: '", r)
    t.clean()
    return t.done()


@test
def t_mismatch():
    t = T("mismatch")
    r = t.cli("light", "cold", 30, extra={"SIM_DROP_WRITES": "2c80"})
    t.check(r.rc == 7, "a dropped 0x2c80 write: read-back mismatch, exit 7", r)
    rg = t.regs()
    t.check(not rg["2050"] & 4 and rg["2c8a"] == 0x42, "mismatch: the failure off ran (cold switch off, duty back at rest)", rg)
    r = t.cli("light", "warm", 30, extra={"SIM_DROP_WRITES": "2c90"})
    t.check(r.rc == 7 and not t.regs()["204c"] & 4, "a dropped 0x2c90 write (warm): exit 7, warm switch off", (r, t.regs()))
    r = t.cli("light", "cold", 30, "--json", extra={"SIM_DROP_WRITES": "2c80"})
    t.check(r.rc == 7 and (r.json or {}).get("exit") == 7 and (r.json or {}).get("off_ran") is True, "mismatch --json: exit 7, off_ran true", r)
    t.clean()
    return t.done()


@test
def t_usb_error():
    t = T("usberror")
    r = t.cli("light", "cold", 30, extra={"SIM_FAIL_AT": "130"})
    t.check(r.rc == 10, "a request fails (GUSGU_SIM_FAIL_AT=130) mid-command: exit 10 (USB error)", r)
    r = t.cli("status", extra={"SIM_FAIL_AT": "10"})
    t.check(r.rc == 10, "a request fails during open/status (FAIL_AT=10): exit 10", r)
    r = t.cli("light", "cold", 30, "--json", extra={"SIM_FAIL_AT": "130"})
    o = r.json or {}
    t.check(r.rc == 10 and o.get("ok") is False and o.get("exit") == 10 and str(o.get("error", "")).startswith("usb-error"), "usb error --json: exit 10, error 'usb-error: ...'", r)
    t.clean()
    return t.done()


@test
def t_cancelled():
    t = T("cancel")
    p = t.popen("light", "ramp", "cold", 10, 90, 8000)
    time.sleep(2.5)
    alive = p.poll() is None
    if alive:
        p.send_signal(signal.SIGINT)
    t0 = time.time()
    out, err = p.communicate(timeout=30)
    t.check(alive and p.returncode == 13 and time.time() - t0 < 4, "SIGINT during a ramp: exit 13 (cancelled), stops at once", (alive, p.returncode, err[:200]))
    r, o = sj(t)
    t.check(r.rc == 0 and o.get("read_ok") is True, "after the cancelled ramp the camera is readable (status exit 0)", r)
    t.clean()
    return t.done()


# ------------------------------------------------------------------------------------------------------ watch
def read_lines(p, store):
    for line in p.stdout:
        if line.strip():
            store.append((time.time(), line.rstrip("\n")))


def start_watch(t, args, extra=None):
    p = t.popen(*args, extra=extra, stdin=True)
    lines = []
    threading.Thread(target=read_lines, args=(p, lines), daemon=True).start()
    return p, lines


def stop_watch(p, how="eof"):
    try:
        if how == "eof":
            p.stdin.close()
        else:
            p.send_signal(getattr(signal, how))
        return p.wait(timeout=5)
    except subprocess.TimeoutExpired:
        p.kill()
        return None


@test
def t_watch_once():
    t = T("watchonce")
    for state, rc, word in (("idle", 0, "idle"), ("running", 3, "running"), ("error", 4, "unknown"), ("missing", 4, "unknown"), ("banana", 4, "unknown")):
        t.set_stream(state if state != "banana" else "banana")
        if state == "missing":
            t.set_stream("missing")
        r = t.cli("watch", "--once")
        t.check(r.rc == rc and len(r.out.strip().splitlines()) == 1 and word in r.out.lower(), "watch --once, stream %s: exit %d, one line naming '%s'" % (state, rc, word), r)
        r = t.cli("watch", "--once", "--json")
        o = r.json or {}
        t.check(r.rc == rc and len(r.out.strip().splitlines()) == 1 and o.get("event") == "stream" and o.get("state") == word and o.get("source") == "sim",
                "watch --once --json, stream %s: exit %d, one JSON line (event stream, state %s, source sim)" % (state, rc, word), r)
        r = t.cli("stream-state")
        o = r.json or {}
        t.check(r.rc == rc and len(r.out.strip().splitlines()) == 1 and o.get("event") == "stream" and o.get("state") == word and "query_ms" in o and "ts" in o,
                "stream-state, stream %s: exit %d, the helper's one JSON line (event, state, query_ms, ts)" % (state, rc), r)
    t.check(no_requests(t) and not os.path.exists(t.aud), "watch --once / stream-state: no request, no audit file")
    r = t.cli("watch", "--once", "--json", "x")
    t.check(r.rc == 1, "watch --once with a bad interval: exit 1", r)
    return t.done()


@test
def t_watch_stream():
    t = T("watch")
    # text watch: a line at start and one per change; EOF ends it with 0
    p, lines = start_watch(t, ["watch", "50"])
    time.sleep(0.5)
    t.set_stream("running")
    time.sleep(0.5)
    t.set_stream("error")
    time.sleep(0.5)
    rc = stop_watch(p)
    txt = [l.lower() for _, l in lines]
    t.check(rc == 0 and len(txt) == 3 and "idle" in txt[0] and "running" in txt[1] and "unknown" in txt[2], "watch 50 (text): a line at start and one per change (idle, running, unknown), exit 0 on EOF", (rc, txt))
    for sig in ("SIGTERM", "SIGINT"):
        t.set_stream("idle")
        p, lines = start_watch(t, ["watch", "100"])
        time.sleep(0.5)
        rc = stop_watch(p, sig)
        t.check(rc == 0, "watch ends with exit 0 on %s" % sig, rc)
    # watch --json == stream-watch (line format)
    seqs = {}
    for name, args in (("watch --json", ["watch", "--json", "50"]), ("stream-watch", ["stream-watch", "50"])):
        t.set_stream("idle")
        p, lines = start_watch(t, args)
        time.sleep(0.4)
        t.set_stream("running")
        time.sleep(1.5)
        t.set_stream("error")
        time.sleep(0.5)
        rc = stop_watch(p)
        objs = []
        for _, l in lines:
            try:
                objs.append(json.loads(l))
            except ValueError:
                objs.append({"nonjson": l})
        seqs[name] = (rc, objs)
        states = [o.get("state") for o in objs if not o.get("hb")]
        t.check(rc == 0 and states == ["idle", "running", "unknown"] and sum(1 for o in objs if o.get("hb")) >= 1, "%s: start line + one per change (idle, running, unknown), heartbeat >= 1, exit 0 on EOF" % name, (rc, states))
    keys = {n: [frozenset(k for k in o) for o in v[1]] for n, v in seqs.items()}
    ks = {n: {frozenset(o) for o in v[1] if not o.get("hb")} for n, v in seqs.items()}
    kh = {n: {frozenset(o) for o in v[1] if o.get("hb")} for n, v in seqs.items()}
    t.check(len(ks["watch --json"]) == 1 and ks["watch --json"] == ks["stream-watch"], "watch --json: state lines have exactly stream-watch's keys", [sorted(k) for k in ks["watch --json"] ^ ks["stream-watch"]])
    t.check(kh["watch --json"] == kh["stream-watch"] and kh["watch --json"], "watch --json: heartbeat lines have exactly stream-watch's keys", [sorted(k) for k in kh["watch --json"] ^ kh["stream-watch"]])
    first = seqs["watch --json"][1][0] if seqs["watch --json"][1] else {}
    t.check(first.get("event") == "stream" and first.get("source") == "sim", "watch --json first line: event stream, source sim", first)
    r = t.cli("stream-watch", 5)
    t.check(r.rc == 1, "stream-watch with interval 5: exit 1 (20..1000)", r)
    return t.done()


# ------------------------------------------------------------------------------------------------------ cam
@test
def t_cam():
    t = T("cam")
    r = t.cli("cam", "list")
    names = [n for n in CAM_NAMES if n in r.out]
    t.check(r.rc == 0 and len(names) == 14, "cam list: exit 0, all 14 control names", (r.rc, 14 - len(names)))
    r = t.cli("cam", "get", "brightness")
    m = re.search(r"-?\d+", r.out)
    cur = int(m.group()) if m else None
    t.check(r.rc == 0 and cur is not None, "cam get brightness: exit 0, prints a number", r)
    ok = False
    if cur is not None:
        r0 = t.cli("cam", "set", "brightness", cur)
        t.check(r0.rc == 0, "cam set brightness <current value>: exit 0", r0)
        for cand in (cur + 1, cur - 1, cur + 2, cur - 2):
            rs = t.cli("cam", "set", "brightness", cand)
            if rs.rc == 0:
                g = t.cli("cam", "get", "brightness")
                m = re.search(r"-?\d+", g.out)
                ok = bool(m) and int(m.group()) == cand
                break
        t.check(ok, "cam set brightness <v> then cam get brightness returns v (sim stores the value)")
    r = t.cli("cam", "get", "brightness", "--json")
    t.check(r.rc == 0 and r.json is not None, "cam get --json: one JSON object", r)
    t.clean()
    # gated by default: refused while the sim stream is running, nothing sent
    t = T("camgated")
    for state in ("running", "error"):
        t.set_stream(state)
        for args in (["cam", "get", "brightness"], ["cam", "set", "brightness", 1], ["cam", "get", "focus"], ["cam", "set", "contrast", 1]):
            r = t.cli(*args)
            t.check(r.rc == 4, "stream %s: gusgu %s -> exit 4 (gated by default)" % (state, " ".join(map(str, args))), r)
        r = t.cli("cam", "list")
        t.check(r.rc in (0, 4), "LOOSE stream %s: cam list exit 0 (names only) or 4 (the contract does not say)" % state, r)
        t.check(no_requests(t), "stream %s: gated cam commands sent ZERO requests" % state, len(t.audit()))
    t.clean()
    # --ungated: CT/PU controls only, even during a running stream
    t = T("camungated")
    t.set_stream("running")
    r = t.cli("cam", "get", "brightness", "--ungated")
    a = t.audit()
    t.check(r.rc == 0 and a, "stream running: cam get brightness --ungated works (exit 0, requests sent)", r)
    r = t.cli("cam", "get", "brightness", "--ungated")
    m = re.search(r"-?\d+", r.out)
    if m:
        r2 = t.cli("cam", "set", "brightness", int(m.group()), "--ungated")
        t.check(r2.rc == 0, "stream running: cam set brightness <current> --ungated works", r2)
    for name in ("exposure-mode", "focus", "contrast"):
        r = t.cli("cam", "get", name, "--ungated")
        t.check(r.rc == 0, "stream running: cam get %s --ungated works" % name, r)
    a = t.audit()
    t.check(a and all(x.get("unit") in CAM_CT_PU for x in a), "--ungated: every request went to unit 1 (CT) or 2 (PU); none to the light (XU4)", [x for x in a if x.get("unit") not in CAM_CT_PU][:2])
    t.check(not any(x.get("unit") in (3, 4) for x in a), "--ungated: no request to XU3 / XU4 at all")
    for args in (["light", "cold", 30], ["light", "off"]):
        n = len(t.audit())
        r = t.cli(*args, "--ungated")
        t.check(r.rc in (1, 4) and len(t.audit()) == n, "LOOSE stream running: gusgu %s --ungated is still refused (exit 1 or 4), zero new requests" % " ".join(map(str, args)), r)
    t.clean(allow_units=CAM_CT_PU)
    return t.done()


# ------------------------------------------------------------------------------------------------------ environment
@test
def t_legacy_names():
    t = T("legacy")
    r = t.cli("light", "cold", 30, legacy=True)
    t.check(r.rc == 0 and t.regs()["2c8a"] == 30 and os.path.exists(t.aud) and len(t.audit()) > 50,
            "legacy LIGHTLAB_SIM_DEVICE / _AUDIT / _STREAM / _SETTLE_MS / LIGHTLAB_LOCK are honoured (device written, audit written)", r)
    t.set_stream("running")
    r = t.cli("light", "off", legacy=True)
    n = len(t.audit())
    t.check(r.rc == 4, "legacy LIGHTLAB_SIM_STREAM=running: exit 4", r)
    t.set_stream("idle")
    r = t.cli("light", "cold", 31, extra={"SIM_STREAM_AT": "130:running"}, legacy=True)
    t.check(r.rc == 5, "legacy LIGHTLAB_SIM_STREAM_AT: exit 5", r)
    t.set_stream("idle")
    r = t.cli("light", "cold", 30, extra={"SIM_FAIL_AT": "130"}, legacy=True)
    t.check(r.rc == 10, "legacy LIGHTLAB_SIM_FAIL_AT: exit 10", r)
    # both given: GUSGU_ wins over LIGHTLAB_
    t2 = os.path.join(t.wd, "other-device")
    g = os.path.join(t.wd, "gusgu-device")
    e = t.env()
    e["GUSGU_SIM_DEVICE"] = g
    e["LIGHTLAB_SIM_DEVICE"] = t2
    p = subprocess.run([BIN, "light", "cold", "30", "--sim"], env=e, capture_output=True, text=True, timeout=60)
    t.check(p.returncode == 0 and os.path.exists(g) and not os.path.exists(t2), "GUSGU_SIM_DEVICE wins over LIGHTLAB_SIM_DEVICE when both are set (the legacy file is not used)", (p.returncode, os.path.exists(g), os.path.exists(t2)))
    return t.done()


@test
def t_persistence():
    t = T("persist")
    t.cli("light", "warm", 40)
    r, o = sj(t)
    t.check(o.get("mode") == "warm-pwm" and o.get("duty") == 40 and o.get("channel") == "warm", "GUSGU_SIM_DEVICE: warm-pwm 40 persists to the next process", {k: o.get(k) for k in ("mode", "duty", "channel")})
    # a different device file is a fresh camera
    other = os.path.join(t.wd, "dev2")
    e = t.env()
    e["GUSGU_SIM_DEVICE"] = other
    p = subprocess.run([BIN, "status", "--sim", "--json"], env=e, capture_output=True, text=True, timeout=60)
    t.check(p.returncode == 0 and json.loads(p.stdout.strip().splitlines()[-1]).get("mode") == "off", "another GUSGU_SIM_DEVICE file is a fresh camera (mode off)", p.stdout[:100])
    # no device file at all: in-memory, nothing persists (and no file appears)
    e = t.env()
    del e["GUSGU_SIM_DEVICE"]
    p = subprocess.run([BIN, "light", "cold", "30", "--sim"], env=e, capture_output=True, text=True, timeout=60)
    p2 = subprocess.run([BIN, "status", "--sim", "--json"], env=e, capture_output=True, text=True, timeout=60)
    t.check(p.returncode == 0 and json.loads(p2.stdout.strip().splitlines()[-1]).get("mode") == "off", "without GUSGU_SIM_DEVICE the emulated camera starts fresh every time", p2.stdout[:100])
    # (no t.clean(): the three device files share one audit file, so a replay of its writes would mix cameras)
    return t.done()


@test
def t_serve_smoke():
    t = T("serve")
    p = subprocess.run([BIN, "serve", "--sim"], env=t.env(), input="1 cold-on-dim 30\n2 status\n3 off\nquit\n", capture_output=True, text=True, timeout=60)
    lines = [json.loads(l) for l in p.stdout.splitlines() if l.strip().startswith("{")]
    ready = lines[0] if lines else {}
    t.check(ready.get("event") == "ready" and ready.get("version") == "lightlab-5" and ready.get("init") is True, "serve --sim: first line is the lightlab-5 ready line", ready.get("version"))
    resp = {o.get("id"): o for o in lines if "id" in o and "event" not in o}
    t.check(resp.get(1, {}).get("ok") is True and resp.get(1, {}).get("mode") == "cold-pwm" and resp.get(3, {}).get("rest") is True, "serve: cold-on-dim 30 ok, off back to rest")
    ex = [o for o in lines if o.get("event") == "exit"]
    t.check(p.returncode == 0 and ex and ex[-1].get("off_ok") is True and ex[-1].get("sel2_restored") is True, "serve: quit -> exit event, off ok, selector 2 restored, exit 0", p.returncode)
    t.set_stream("running")
    p = subprocess.run([BIN, "serve", "--sim"], env=t.env(), input="", capture_output=True, text=True, timeout=60)
    t.check(p.returncode == 11, "serve --sim with video running, EOF: exit 11 (light left as is)", p.returncode)
    t.set_stream("idle")
    t.clean()
    return t.done()


@test
def t_negative_control():
    t = T("neg")
    if not os.access(NEG, os.X_OK):
        t.check(False, "negative-control binary %s missing (run `make negative-control`)" % NEG)
        return t.done()
    for args in (["status"], ["status", "--json"], ["light", "off"], ["serve"], ["stream-state"], ["watch", "--once"], ["cam", "list"]):
        r = t.cli(*args, binary=NEG, sim=False, stdin="")
        t.check(r.rc == 1 and r.out == "" and "negative" in r.err.lower(), "negative control without --sim: gusgu-nogate %s -> exit 1, message on stderr, nothing on stdout" % " ".join(args), r)
    for args in (["light", "off"], ["light", "cold", 30], ["stream-state"], ["watch", "--once"], ["cam", "list"], ["cam", "get", "brightness"]):
        r = t.cli(*args, binary=NEG)
        t.check(r.rc == 1 and "negative" in r.err.lower(), "negative control with --sim but not serve/status: gusgu-nogate %s -> exit 1" % " ".join(map(str, args)), r)
    t.check(no_requests(t), "negative control refusals sent nothing")
    r = t.cli("status", "--json", binary=NEG)
    t.check(r.rc == 0 and (r.json or {}).get("read_ok") is True, "negative control: status --sim --json works", r)
    p = subprocess.run([NEG, "serve", "--sim"], env=t.env(), input="1 status\n", capture_output=True, text=True, timeout=60)
    t.check(p.returncode == 0 and '"event":"ready"' in p.stdout.replace(" ", ""), "negative control: serve --sim works (ready line, exit 0 at EOF)", p.returncode)
    return t.done()


# ------------------------------------------------------------------------------------------------------ device gone / resume
GONE_RC = "0xe00002c0"
BAD_WORDS = ("usb-error", "possible hang", "FATAL-GUARD", "probably needs an unplug")   # (the sim's own banner has a "hang_on" field)


def lines_json(text):
    out = []
    for line in text.splitlines():
        try:
            o = json.loads(line)
        except ValueError:
            continue
        if isinstance(o, dict):
            out.append(o)
    return out


@test
def t_gone_status():
    out = []
    for k, label in ((1, "the first request"), (20, "a mid-read request")):
        t = T("gonest%d" % k)
        r = t.cli("status", "--json", extra={"SIM_GONE": str(k)})
        o, a = r.json or {}, t.audit()
        t.check(r.rc == 15, "status, camera gone at %s (GUSGU_SIM_GONE=%d): exit 15" % (label, k), r)
        t.check(o.get("event") == "exit" and o.get("reason") == "device-gone" and str(o.get("error", "")).startswith("gone: "),
                "status --json gone at %d: exit line reason device-gone, error 'gone: ...'" % k, o.get("error"))
        t.check((o.get("fail") or {}).get("kind") == "gone" and (o.get("fail") or {}).get("ioreturn") == GONE_RC and "off_fail" not in o,
                "status --json gone at %d: failure kind gone, ioreturn %s, no off_fail" % (k, GONE_RC), o.get("fail"))
        t.check(len(a) == k and a[-1].get("rc") == GONE_RC and all(x.get("rc") == "0x00000000" for x in a[:-1]),
                "gone at request %d: the camera saw exactly %d requests, the last one is the gone one, nothing after" % (k, k), len(a))
        t.check(t.writes(a) == [] and not any(x.get("req") == "SET_CUR" and x.get("sel") == 3 for x in a), "gone at %d: no register write, no off" % k)
        t.check(not any(w in r.out + r.err for w in BAD_WORDS), "gone at %d: no usb-error / hang wording in the output" % k, (r.out + r.err)[:300])
        try:
            first = open(t.dev).readline().strip()
        except OSError:
            first = ""
        t.check(first == "cold-boot", "gone at %d: the emulated device is saved as re-enumerated (cold-boot), never hung" % k, first)
        r2 = t.cli("status", extra={"SIM_GONE": str(k)})
        t.check(r2.rc == 15 and "gone" in r2.err and "unplug" in r2.err, "status (text) gone: exit 15, message on stderr", r2)
        r3, o3 = sj(t)
        t.check(r3.rc == 0 and o3.get("block") == "cold-boot", "the next process finds the re-enumerated camera in the cold-boot state (status ok, block cold-boot)", (r3.rc, o3.get("block")))
        t.clean()
        out += t.done()
    return out


@test
def t_gone_light():
    tp = T("gonelp")
    tp.cli("light", "cold", 30)
    ap = tp.audit()
    idx = next(i for i, x in enumerate(ap, 1) if x.get("req") == "SET_CUR" and x.get("sel") == 3)
    tp.done()
    t = T("gonel")
    r = t.cli("light", "cold", 30, "--json", extra={"SIM_GONE": str(idx + 1)})   # the request right after the first write
    o, a = r.json or {}, t.audit()
    t.check(r.rc == 15 and o.get("exit") == 15 and o.get("ok") is False, "light cold 30, gone right after the first write: exit 15", r)
    t.check(str(o.get("error", "")).startswith("gone: ") and o.get("off_ran") is False and "off_fail" not in o and (o.get("fail") or {}).get("kind") == "gone",
            "light --json gone: error 'gone: ', off_ran false, no off_fail, failure kind gone", {k: o.get(k) for k in ("error", "off_ran", "fail")})
    t.check(len(a) == idx + 1 and a[-1].get("rc") == GONE_RC, "nothing after the gone request (%d requests, gone one is #%d)" % (len(a), idx + 1), len(a))
    t.check(len(t.writes(a)) == 1, "exactly the one write before the fault, no failure-off writes", t.writes(a))
    r2 = t.cli("light", "cold", 30)
    t.check(r2.rc == 12, "after the re-enumeration the light commands refuse until the button cycle (cold boot, exit 12)", r2)
    t.clean()
    out = t.done()
    t = T("gonel2")
    r = t.cli("light", "cold", 30, extra={"SIM_GONE": str(idx)})    # the write itself fails
    a = t.audit()
    t.check(r.rc == 15 and len(a) == idx and not any(w in r.out + r.err for w in BAD_WORDS), "gone at the write itself: exit 15, nothing after, no usb-error wording", r)
    t.check("nothing more was sent" in r.err, "gone: stderr says nothing more was sent", r.err[:300])
    t.clean()
    return out + t.done()


@test
def t_gone_serve():
    tp = T("gonesp")
    p = tp.popen("serve", stdin=True)
    p.stdout.readline()
    p.stdin.write("1 cold-on-dim 30\n")
    p.stdin.flush()
    p.stdout.readline()
    n1 = len(tp.audit())
    p.communicate(timeout=60)    # closes stdin: EOF -> the normal shutdown
    tp.done()
    t = T("goneserve")
    p = subprocess.run([BIN, "serve", "--sim"], env=t.env({"SIM_GONE": str(n1 + 3)}), input="1 cold-on-dim 30\n2 status\n3 status\n",
                       capture_output=True, text=True, timeout=60)
    ls = lines_json(p.stdout)
    resp = {x["id"]: x for x in ls if "id" in x and "cmd" in x}
    ex = [x for x in ls if x.get("event") == "exit"]
    a = t.audit()
    t.check(p.returncode == 15, "serve: a command, then the camera goes: serve exits 15", p.returncode)
    t.check(resp.get(1, {}).get("ok") is True, "serve: the command before the fault is ok")
    r2 = resp.get(2, {})
    t.check(r2.get("ok") is False and str(r2.get("error", "")).startswith("gone: ") and (r2.get("fail") or {}).get("kind") == "gone" and r2.get("off_ran") is False,
            "serve: the command that met the fault answers not-ok with 'gone: ...', failure kind gone, no off", {k: r2.get(k) for k in ("ok", "error", "fail", "off_ran")})
    t.check(3 not in resp, "serve: the next line is never processed (serve ended)")
    t.check(len(ex) == 1 and ex[0].get("reason") == "device-gone" and ex[0].get("off_ok") is None and ex[0].get("light_left_as_is") is True
            and ex[0].get("sel2_restored") is None, "serve: exit event reason device-gone, off not sent, selector 2 not restored",
            {k: ex[0].get(k) for k in ("reason", "off_ok", "light_left_as_is", "sel2_restored")} if ex else None)
    t.check(len(a) == n1 + 3 and a[-1].get("rc") == GONE_RC, "serve: zero requests after the gone one (%d seen, gone is #%d)" % (len(a), n1 + 3), len(a))
    t.check(not any(w in p.stdout + p.stderr for w in BAD_WORDS), "serve gone: no usb-error / hang wording", (p.stdout + p.stderr)[-300:])
    t.check("device-gone" in p.stderr, "serve gone: stderr exit line names the reason", p.stderr[-200:])
    t.clean()
    out = t.done()
    t = T("goneserve0")
    p = subprocess.run([BIN, "serve", "--sim"], env=t.env({"SIM_GONE": "3"}), input="1 status\n", capture_output=True, text=True, timeout=60)
    ls = lines_json(p.stdout)
    t.check(p.returncode == 15 and not any(x.get("event") == "ready" for x in ls) and ls and ls[-1].get("reason") == "device-gone" and len(t.audit()) == 3,
            "serve with the camera gone during the startup: no ready line, exit event device-gone, exit 15, 3 requests", (p.returncode, p.stdout[-200:]))
    t.clean()
    return out + t.done()


@test
def t_resume():
    t = T("resume")
    r = t.cli("status", "--json", extra={"SIM_SUSPEND": "50:300"}, settle="100")
    o = r.json or {}
    rs = o.get("resumed") or {}
    t.check(r.rc == 0 and o.get("read_ok") is True, "status with a 300 ms USB resume on the first request: exit 0 (not slow)", r)
    t.check(rs.get("n") == 1 and rs.get("exempt") == 1 and rs.get("max_ms", 0) >= 290, "the resume is counted in the request stats (resumed.n 1, exempt 1)", rs)
    t.check("not counted against the slow limit" in r.err and "resume: request #1" in r.err, "the resume is logged", r.err[-300:])
    r = t.cli("status", "--json", extra={"SIM_SUSPEND": "50:1200"}, settle="100")
    o = r.json or {}
    t.check(r.rc == 6 and str(o.get("error", "")).startswith("slow: "), "status with a 1200 ms resume (> 1000 ms allowed): slow, exit 6", r)
    r = t.cli("light", "cold", 30, extra={"SIM_SUSPEND": "50:300"}, settle="100")
    t.check(r.rc == 0, "light cold 30 with a 300 ms resume: exit 0", r)
    t.cli("light", "off")
    r = t.cli("light", "cold", 30, extra={"SIM_SUSPEND": "50:1200"}, settle="100")
    t.check(r.rc == 6, "light cold 30 with a 1200 ms resume: slow, exit 6", r)
    r = t.cli("status", "--json")
    t.check("resumed" not in (r.json or {}), "without GUSGU_SIM_SUSPEND the status line has no resumed key (lightlab-5 keys unchanged)")
    t.clean()
    return t.done()


# ------------------------------------------------------------------------------------------------------ main
def main():
    global BIN, NEG
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=BIN)
    ap.add_argument("--neg", default=NEG)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--only", default=None, help="run only tests whose function name contains this")
    ap.add_argument("--log-dir", default=os.path.join(REPO, "build", "test-logs"))
    a = ap.parse_args()
    BIN, NEG = os.path.abspath(a.bin), os.path.abspath(a.neg)
    if not os.access(BIN, os.X_OK):
        print("clicheck: %s not found / not executable (run make)" % BIN)
        return 2
    os.makedirs(a.log_dir, exist_ok=True)
    logpath = os.path.join(a.log_dir, time.strftime("clicheck-%Y%m%d-%H%M%S-sim.jsonl"))
    tests = [f for f in TESTS if a.only is None or a.only in f.__name__]
    print("clicheck (SIMULATION ONLY) bin=%s neg=%s; %d tests; log %s" % (BIN, NEG, len(tests), logpath))
    t0 = time.time()

    def do(f):
        try:
            return f.__name__, f()
        except Exception as e:      # a crashed test is a failure, not a pass
            return f.__name__, [(False, "test crashed: %r" % e, "")]

    total = fails = 0
    with ThreadPoolExecutor(max_workers=a.jobs) as ex, open(logpath, "w") as log:
        for name, res in ex.map(do, tests):
            p = sum(1 for ok, _, _ in res if ok)
            total += len(res)
            fails += len(res) - p
            print("%s  %-26s %d/%d checks" % ("PASS" if p == len(res) else "FAIL", name, p, len(res)), flush=True)
            for ok, label, detail in res:
                log.write(json.dumps({"test": name, "ok": ok, "label": label, "detail": detail}) + "\n")
                if not ok:
                    print("   FAIL  %s   [%s]" % (label, detail), flush=True)
    print("\nclicheck: %d checks, %d failed, %.0f s; log %s" % (total, fails, time.time() - t0, logpath))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
