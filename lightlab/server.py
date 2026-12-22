#!/usr/bin/env python3
"""light lab: local web server for the GUSGU G910 ring-light diagnostic page.

Standard library only. Talks to the helper (`gusgu serve`) over the line
protocol described in protocol.md and exposes a small JSON API on 127.0.0.1.

Round 12 policy (docs/stream-hang.md, section B): NO camera request of any kind while the camera's video stream
is running anywhere on the host (this page or any other app), or while that is unknown. The server asks the OS
(through a device-free `stream-watch` helper process) and refuses, with HTTP 409 and nothing sent to the helper,
every endpoint that would make the helper touch the device unless the effective state is idle. Only `stop` is
always forwarded (the helper's own gate keeps it off the device).

Usage:
    python3 lightlab/server.py [--port 8765] [--sim] [--helper PATH] [--log-dir DIR]
"""

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_HELPER = os.path.normpath(os.path.join(HERE, "..", "build", "gusgu"))
DEFAULT_LOG_DIR = os.path.join(HERE, "logs")
INDEX_HTML = os.path.join(HERE, "index.html")

HELPER_VERSION = "lightlab-5"
DUTY_MAX = 98            # 0x62; 99 equals the period register and is refused (see protocol.md)

# Stream blackout policy (why: docs/stream-hang.md, "Outcome" and section B: the camera hung twice inside one of
# our XU4 requests while a video stream was running; about 1 % of requests per stream, none in ~44,000 without one).
# Replaces the round-11 STREAM_INTERLOCK, which only refused full-brightness switch-ons.
#   Effective state is `idle` only if the OS says idle AND no fresh page report says running/starting AND no
#   starting lease is held. The OS is the authority: a stale page report never blocks when the OS says idle, a page
#   report can only make the state stricter. Anything but `idle` blocks every endpoint that would make the helper
#   touch the device (HTTP 409, nothing sent to the helper), except `stop`.
STREAM_BLACKOUT = {
    "policy": "no camera request while the video stream is running anywhere on the host, or while that is unknown",
    "doc": "docs/stream-hang.md",
    "os_silent_s": 2.5,          # the OS watcher heartbeats every 1 s; silent longer than this -> unknown
    "watch_interval_ms": 100,
    "watch_restart_min_s": 10,   # a dead watcher is restarted at most once per this many seconds (logged)
    "page_stale_s": 10,          # a "running" page report older than this is stale (page heartbeats every 3 s)
    "page_forget_s": 120,        # page entries silent for longer than this are dropped
    "lease_s": 15,               # a `starting` report holds a lease this long without a running/stopped report
    "sim_page_delay_s": 0.3,     # --sim: the page's own stream shows up in the sim "OS" this long after its report
    "apply_wait_ms_max": 20000,
    "apply_cmds_max": 4,
    # Round 13: "camera settling after video". After the OS reports the stream gone (and when the server starts: the
    # OS signal has no history), nothing is sent for this long: the camera answered its first request 0.54 s after a
    # stream stop in 420 ms (2026-12-07 18:27:48). Mirrors STREAM_SETTLE_MS in the helper (src/core.c), which enforces
    # it on its own clock too. Under --sim only, LIGHTLAB_SIM_SETTLE_MS (ms) overrides it (and reaches the helpers).
    "settle_s": 2.0,
}

READY_TIMEOUT = 10.0
DEFAULT_TIMEOUT = 15.0
MAX_BODY = 8192
MAX_TEXT = 500


# --------------------------------------------------------------------------- log

def now_iso():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


class Log:
    """Append-only JSONL log, flushed after every entry. Every entry carries `stream` {os, page, effective}."""

    def __init__(self, directory, sim):
        os.makedirs(directory, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        self.path = os.path.join(directory, "lightlab-%s%s.jsonl" % (stamp, "-sim" if sim else ""))
        self._f = open(self.path, "a", encoding="utf-8")
        self._lock = threading.Lock()
        self.stream_fn = None   # set by App: returns {"os": .., "page": .., "effective": ..}

    def write(self, kind, **fields):
        entry = {"t": now_iso(), "kind": kind}
        try:
            entry["stream"] = self.stream_fn() if self.stream_fn else {"os": "unknown", "page": "none", "effective": "unknown"}
        except Exception:
            entry["stream"] = {"os": "unknown", "page": "none", "effective": "unknown"}
        entry.update(fields)
        line = json.dumps(entry, ensure_ascii=False, separators=(",", ":"))
        with self._lock:
            try:
                self._f.write(line + "\n")
                self._f.flush()
            except (OSError, ValueError):
                pass

    def close(self):
        with self._lock:
            try:
                self._f.close()
            except OSError:
                pass


def clean_text(value):
    """Strip control characters and cap the length (for notes and events)."""
    text = "".join(ch for ch in value if ch.isprintable())
    return text[:MAX_TEXT]


# ------------------------------------------------------------------------ OS watcher

class OsWatcher:
    """Runs `<helper> stream-watch [--sim] 100`: asks the OS whether the camera's video stream is running somewhere.

    The watcher process opens no device, takes no lock and never sends a USB request. A dead, silent (> os_silent_s)
    or unparsable watcher means state `unknown`. A dead watcher is restarted here (it is device-free); the serve
    helper is never restarted by this class."""

    def __init__(self, helper_path, sim, env, log):
        self.helper_path = helper_path
        self.sim = sim
        self.env = env
        self.log = log
        self._lock = threading.Lock()
        self._state = "unknown"
        self._why = "watcher not started"
        self._source = "none"
        self._rx = None          # monotonic time of the last good line
        self._alive = False
        self._bad = None         # reason of the latest unparsable line (cleared by the next good one)
        self._proc = None
        self._stop = threading.Event()
        self._thread = None
        self.restarts = 0
        self._idle_since = None  # monotonic time of the first idle line after a non-idle state / start / gap (settle clock)

    def start(self):
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self):
        self._stop.set()
        p = self._proc
        if p is not None:
            try:
                p.stdin.close()      # EOF on stdin ends the watcher
            except (OSError, ValueError):
                pass
            try:
                p.wait(2)
            except subprocess.TimeoutExpired:
                p.kill()
        if self._thread:
            self._thread.join(3)

    def get(self):
        """Returns dict(state, why, source, age_ms, idle_s). idle_s: how long the OS has reported idle without a break
        (None unless the state is idle); the settle clock."""
        with self._lock:
            now = time.monotonic()
            if not self._alive:
                return {"state": "unknown", "why": "OS watcher is not running (%s)" % self._why, "source": "none",
                        "age_ms": None, "idle_s": None}
            if self._rx is None:
                return {"state": "unknown", "why": "OS watcher has not answered yet", "source": "none", "age_ms": None,
                        "idle_s": None}
            age = now - self._rx
            if age > STREAM_BLACKOUT["os_silent_s"]:
                return {"state": "unknown", "why": "OS watcher silent for %.1f s" % age, "source": self._source,
                        "age_ms": int(age * 1000), "idle_s": None}
            if self._bad:
                return {"state": "unknown", "why": self._bad, "source": self._source, "age_ms": int(age * 1000),
                        "idle_s": None}
            idle_s = (now - self._idle_since) if (self._state == "idle" and self._idle_since is not None) else None
            return {"state": self._state, "why": self._why, "source": self._source, "age_ms": int(age * 1000),
                    "idle_s": idle_s}

    def _run(self):
        last_start = None
        while not self._stop.is_set():
            # Each new process that queries CoreMediaIO makes macOS send a burst of Camera-Terminal requests to the
            # camera, so a dead watcher is restarted at most once per restart_min_s (never in a tight loop), and
            # the OS state is `unknown` until it is back. The server never spawns a helper per query.
            if last_start is not None:
                wait = STREAM_BLACKOUT["watch_restart_min_s"] - (time.monotonic() - last_start)
                if wait > 0 and self._stop.wait(wait):
                    break
            last_start = time.monotonic()
            argv = [self.helper_path, "stream-watch"] + (["--sim"] if self.sim else []) + \
                [str(STREAM_BLACKOUT["watch_interval_ms"])]
            try:
                self._proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                              stderr=subprocess.PIPE, text=True, bufsize=1, env=self.env)
            except OSError as e:
                with self._lock:
                    self._alive = False
                    self._why = "cannot start: %s" % e
                self.log.write("os-stream", msg="watcher cannot start", error=str(e))
                self._stop.wait(2.0)
                continue
            proc = self._proc
            with self._lock:
                self._alive = True
                self._rx = None
                self._bad = None
                self._why = "starting"
            self.log.write("os-stream", msg="watcher started", argv=argv)
            threading.Thread(target=self._drain_err, args=(proc,), daemon=True).start()
            try:
                for raw in proc.stdout:
                    self._line(raw.strip())
            except (OSError, ValueError):
                pass
            try:
                rc = proc.wait(2)
            except subprocess.TimeoutExpired:
                proc.kill()
                rc = proc.wait()
            with self._lock:
                self._alive = False
                self._why = "exited with code %s" % rc
                self._state = "unknown"
            if self._stop.is_set():
                break
            self.restarts += 1
            self.log.write("os-stream", msg="watcher exited; restarting", returncode=rc)
            self._stop.wait(0.5)

    def _drain_err(self, proc):
        try:
            for raw in proc.stderr:
                self.log.write("os-stream", msg="watcher stderr", line=raw.rstrip("\n"))
        except (OSError, ValueError):
            pass

    def _line(self, raw):
        if not raw:
            return
        try:
            msg = json.loads(raw)
            if not isinstance(msg, dict) or msg.get("state") not in ("idle", "running", "unknown"):
                raise ValueError("no valid state")
        except ValueError:
            with self._lock:
                self._bad = "unparsable OS watcher line"
            self.log.write("os-stream", msg="unparsable watcher line", line=raw[:200])
            return
        with self._lock:
            old = (self._state, self._why)
            now = time.monotonic()
            # settle clock: restarts at the first idle line after a non-idle state, after the watcher's start (its
            # first line follows the "unknown" it starts from) and after a silent gap (a stream could have hidden in it)
            gap = self._rx is None or now - self._rx > STREAM_BLACKOUT["os_silent_s"]
            self._state = msg["state"]
            self._why = clean_text(str(msg.get("why", "")))[:160]
            self._source = clean_text(str(msg.get("source", "")))[:16]
            self._rx = now
            self._bad = None
            changed = old[0] != self._state
            if self._state != "idle":
                self._idle_since = None
            elif changed or gap or self._idle_since is None:
                self._idle_since = now
        if changed:
            self.log.write("os-stream", state=msg["state"], source=self._source, why=self._why)


# ------------------------------------------------------------------------ page reports

PAGE_ID_RE = re.compile(r"^[0-9a-z-]{1,40}$")
SETTINGS_KEYS = ("width", "height", "frameRate", "aspectRatio", "resizeMode", "facingMode", "deviceId", "label")


def clean_settings(settings):
    """Keep only the whitelisted track settings; numbers or short strings only."""
    out = {}
    if not isinstance(settings, dict):
        return out
    for k in SETTINGS_KEYS:
        v = settings.get(k)
        if type(v) in (int, float):
            if v == v and abs(v) < 1e9:   # drops NaN and absurd values
                out[k] = v
        elif isinstance(v, str):
            out[k] = clean_text(v)[:100 if k == "label" else 60]
    return out


def clean_small(v, depth=0):
    """Sanitise the page's `requested` constraints: nested dict/list of numbers, bools and short strings."""
    if depth > 3:
        return None
    if isinstance(v, bool) or v is None:
        return v
    if type(v) in (int, float):
        return v if v == v and abs(v) < 1e9 else None
    if isinstance(v, str):
        return clean_text(v)[:60]
    if isinstance(v, dict):
        return {clean_text(str(k))[:30]: clean_small(x, depth + 1) for k, x in list(v.items())[:12]}
    if isinstance(v, list):
        return [clean_small(x, depth + 1) for x in v[:8]]
    return None


class PageTracker:
    """Per-page stream reports (running / stopped / starting) from the browser pages.

    Page reports can only make the effective state stricter: a `running` report older than page_stale_s is stale and
    is ignored while the OS says idle; a `starting` report is a lease that expires after lease_s."""

    def __init__(self, log):
        self.log = log
        self._lock = threading.RLock()
        self._pages = {}   # id -> dict(state, reason, settings, requested, seen (monotonic))

    def _live(self, now):
        return {p: e for p, e in self._pages.items() if now - e["seen"] <= STREAM_BLACKOUT["page_forget_s"]}

    def _aggregate(self, now):
        """-> (page state, why, ids running/starting). States: running, starting, stale, stopped, none."""
        pages = self._live(now)
        if not pages:
            return "none", "no page has reported", []
        stale_s, lease_s = STREAM_BLACKOUT["page_stale_s"], STREAM_BLACKOUT["lease_s"]
        run = [p for p, e in pages.items() if e["state"] == "running" and now - e["seen"] <= stale_s]
        if run:
            return "running", "page %s reports its video running" % run[0], run
        start = [p for p, e in pages.items() if e["state"] == "starting" and now - e["seen"] <= lease_s]
        if start:
            return "starting", "page %s is about to start its video (lease)" % start[0], start
        old = [p for p, e in pages.items() if e["state"] in ("running", "starting")]
        if old:
            p = old[0]
            return "stale", "page %s reported %s %d s ago and has not reported since" % (
                p, pages[p]["state"], now - pages[p]["seen"]), []
        return "stopped", "every reporting page says its video is stopped", []

    def summary(self):
        with self._lock:
            return self._aggregate(time.monotonic())

    def running_fresh(self):
        """True while a fresh page report says running (drives the sim OS state)."""
        with self._lock:
            return self._aggregate(time.monotonic())[0] == "running"

    def _prune(self, now):
        for p in [p for p, e in self._pages.items() if now - e["seen"] > STREAM_BLACKOUT["page_forget_s"]]:
            e = self._pages.pop(p)
            self.log.write("stream", msg="page forgotten (silent more than %d s)" % STREAM_BLACKOUT["page_forget_s"],
                           page=p, last_state=e["state"], last_reason=e["reason"])

    def pages_list(self):
        with self._lock:
            now = time.monotonic()
            self._prune(now)
            return [{"page": p, "state": e["state"], "reason": e["reason"], "age_s": round(now - e["seen"], 1),
                     "settings": e["settings"]} for p, e in self._pages.items()]

    def report(self, page, state, reason, settings, requested):
        with self._lock:
            now = time.monotonic()
            self._prune(now)
            before = self._aggregate(now)[0]
            old = self._pages.get(page)
            if reason == "heartbeat" and old is not None and old["state"] == state:
                settings = settings or old["settings"]       # a heartbeat may omit what the page already told us
                requested = requested if requested else old["requested"]
            self._pages[page] = {"state": state, "reason": reason, "settings": settings, "requested": requested,
                                 "seen": now}
            after = self._aggregate(now)[0]
            plain_heartbeat = (reason == "heartbeat" and old is not None and old["state"] == state
                               and old["settings"] == settings and before == after)
            if not plain_heartbeat:
                self.log.write("stream", page=page, state=state, reason=reason, settings=settings,
                               requested=requested, aggregate=after)


# ------------------------------------------------------------------------ last known registers

class LastKnown:
    """The last register values any helper line carried, with the helper's own timestamp and a running age."""

    def __init__(self):
        self._lock = threading.Lock()
        self.regs = {}
        self.regs_ts = None
        self._age_base_ms = None
        self._base_at = None
        self.fields = {}      # mode, duty, rest, block, can (the last good values)

    def ingest(self, msg):
        if not isinstance(msg, dict):
            return
        with self._lock:
            regs = msg.get("regs")
            if isinstance(regs, dict):
                if msg.get("regs_full") is True or msg.get("event") == "ready":
                    self.regs = dict(regs)
                else:
                    self.regs.update(regs)
            age = msg.get("regs_age_ms")
            if isinstance(age, (int, float)) and not isinstance(age, bool):
                self._age_base_ms = float(age)
                self._base_at = time.monotonic()
                self.regs_ts = msg.get("regs_ts")
            for k in ("mode", "duty", "rest", "block"):
                if msg.get(k) is not None:
                    self.fields[k] = msg[k]
            can = msg.get("can")
            if isinstance(can, dict) and not any(isinstance(v, str) and v.startswith("stream") for v in can.values()):
                self.fields["can"] = can

    def snapshot(self):
        with self._lock:
            age = None
            if self._age_base_ms is not None:
                age = int(self._age_base_ms + (time.monotonic() - self._base_at) * 1000)
            return dict(self.fields, regs=dict(self.regs) if self.regs else None, regs_ts=self.regs_ts,
                        regs_age_ms=age, regs_last_known=True)


# ------------------------------------------------------------------------ helper

class HelperGone(Exception):
    def __init__(self, exit_line):
        Exception.__init__(self, "helper not running")
        self.exit_line = exit_line


class Helper:
    """One helper process: pipes, reader threads, pending requests."""

    def __init__(self, path, sim, log, env=None, on_message=None):
        self.path = path
        self.sim = sim
        self.log = log
        self.env = env
        self.on_message = on_message          # called with every parsed helper line (ready, responses)
        self.start_error = None
        self.proc = None
        self.ready_line = None
        self.exit_line = None
        self.latest_progress = None
        self.ramp_pending = 0
        self._lock = threading.Lock()        # protects the fields below and pending
        self._write_lock = threading.Lock()  # serialises stdin writes
        self._pending = {}                   # id -> [Event, response or None]
        self._next_id = 1
        self._threads = []

    # -- lifecycle

    def start(self):
        """Spawn the helper and wait for `ready`. Returns None or an error string."""
        argv = [self.path, "serve"] + (["--sim"] if self.sim else [])
        self.log.write("server", msg="starting helper", argv=argv)
        try:
            self.proc = subprocess.Popen(
                argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                text=True, bufsize=1, env=self.env)
        except OSError as e:
            self.start_error = "cannot start helper %s: %s" % (self.path, e)
            return self.start_error
        for target in (self._read_stdout, self._read_stderr):
            t = threading.Thread(target=target, daemon=True)
            t.start()
            self._threads.append(t)
        deadline = time.monotonic() + READY_TIMEOUT
        while time.monotonic() < deadline:
            if self.ready_line is not None:
                ver = self.ready_line.get("version")
                if ver != HELPER_VERSION:
                    self.kill()
                    self.ready_line = None
                    self.start_error = ("helper binary out of date (speaks %r, server needs %r): "
                                        "rebuild it with make" % (ver, HELPER_VERSION))
                    self.log.write("server", msg="helper refused", error=self.start_error)
                    return self.start_error
                return None
            if self.exit_line is not None:
                self.start_error = "helper exited before ready: %s" % json.dumps(self.exit_line)
                return self.start_error
            time.sleep(0.02)
        self.kill()
        self.start_error = "helper did not send ready within %.0f s" % READY_TIMEOUT
        return self.start_error

    def running(self):
        return self.proc is not None and self.ready_line is not None and self.exit_line is None

    def kill(self):
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.kill()
            except OSError:
                pass

    # -- reader threads

    def _read_stdout(self):
        try:
            for raw in self.proc.stdout:
                raw = raw.strip()
                if not raw:
                    continue
                try:
                    msg = json.loads(raw)
                except ValueError:
                    self.log.write("server", msg="unparsable helper stdout", line=raw)
                    continue
                if isinstance(msg, dict):
                    self._dispatch(msg)
        except (OSError, ValueError):
            pass
        if self.exit_line is None:  # EOF without an exit line
            self._set_exit({"event": "exit", "reason": "stdout-closed-without-exit-line"})

    def _read_stderr(self):
        try:
            for raw in self.proc.stderr:
                self.log.write("helper-stderr", line=raw.rstrip("\n"))
        except (OSError, ValueError):
            pass

    def _dispatch(self, msg):
        event = msg.get("event")
        if event == "ready":
            self.ready_line = msg
            if self.on_message:
                self.on_message(msg)
            self.log.write("server", msg="helper ready", ready=msg)
        elif event == "progress":
            self.latest_progress = msg
            self.log.write("progress", **{k: v for k, v in msg.items() if k != "event"})
        elif event == "exit":
            self._set_exit(msg)
        elif "id" in msg:
            if self.on_message:
                self.on_message(msg)
            with self._lock:
                slot = self._pending.pop(msg["id"], None)
            if slot is not None:
                slot[1] = msg
                slot[0].set()
            else:
                self.log.write("server", msg="response without waiter", resp=msg)

    def _set_exit(self, msg):
        self.exit_line = msg
        self.log.write("helper-exit", exit=msg)
        with self._lock:
            waiting = list(self._pending.values())
            self._pending.clear()
        for slot in waiting:  # resolve everything still waiting with an error
            slot[1] = None
            slot[0].set()

    # -- requests

    def write_line(self, line):
        """Write one line to the helper. Returns False if the pipe is gone."""
        try:
            with self._write_lock:
                self.proc.stdin.write(line + "\n")
                self.proc.stdin.flush()
            return True
        except (BrokenPipeError, OSError, ValueError):
            return False

    def send(self, cmd, args=(), timeout=DEFAULT_TIMEOUT):
        """Send one command and wait for its response. Raises HelperGone or TimeoutError."""
        if not self.running():
            raise HelperGone(self.exit_line)
        slot = [threading.Event(), None]
        with self._lock:
            req_id = self._next_id
            self._next_id += 1
            self._pending[req_id] = slot
        line = " ".join([str(req_id), cmd] + [str(int(a)) for a in args])
        is_ramp = cmd == "ramp"
        if is_ramp:
            self.latest_progress = None
            self.ramp_pending += 1
        try:
            self.log.write("request", id=req_id, line=line)
            if not self.write_line(line):
                with self._lock:
                    self._pending.pop(req_id, None)
                # give the reader a moment to see the exit line
                for _ in range(20):
                    if self.exit_line is not None:
                        break
                    time.sleep(0.05)
                raise HelperGone(self.exit_line)
            if not slot[0].wait(timeout):
                with self._lock:
                    self._pending.pop(req_id, None)
                self.log.write("server", msg="request timed out", id=req_id, timeout=timeout)
                raise TimeoutError("no response from helper within %.0f s" % timeout)
            if slot[1] is None:
                raise HelperGone(self.exit_line)
            self.log.write("response", id=req_id, resp=slot[1])
            return slot[1]
        finally:
            if is_ramp:
                self.ramp_pending -= 1

    # -- shutdown

    def shutdown(self):
        """quit -> wait 5 s -> SIGTERM -> wait 3 s -> SIGKILL. Returns the exit line or None."""
        if self.proc is None:
            return None
        if self.proc.poll() is None:
            self.log.write("server", msg="sending quit to helper")
            with self._lock:
                req_id = self._next_id
                self._next_id += 1
            self.write_line("%d quit" % req_id)
            try:
                self.proc.stdin.close()
            except (OSError, ValueError):
                pass
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.log.write("server", msg="helper still alive after quit, sending SIGTERM")
                self.proc.terminate()
                try:
                    self.proc.wait(3)
                except subprocess.TimeoutExpired:
                    self.log.write("server", msg="helper still alive after SIGTERM, sending SIGKILL")
                    self.proc.kill()
                    self.proc.wait()
        for t in self._threads:
            t.join(2)
        self.log.write("server", msg="helper exited", returncode=self.proc.returncode)
        return self.exit_line


# --------------------------------------------------------------------- HTTP API

class BadInput(Exception):
    pass


def need_int(body, key, lo, hi, default=None):
    if key not in body:
        if default is not None:
            return default
        raise BadInput("missing field '%s'" % key)
    v = body[key]
    if type(v) is not int:  # rejects bool, float, str
        raise BadInput("'%s' must be an integer" % key)
    if not lo <= v <= hi:
        raise BadInput("'%s' must be %d..%d" % (key, lo, hi))
    return v


SIMPLE_POST = {
    "/api/cold-on-bright": "cold-on-bright",
    "/api/cold-bright": "cold-bright",
    "/api/cold-pwm": "cold-pwm",
    "/api/warm-on": "warm-on",
    "/api/warm-on-bright": "warm-on-bright",
    "/api/warm-bright": "warm-bright",
    "/api/warm-pwm": "warm-pwm",
    "/api/warm-off": "warm-off",
    "/api/off": "off",
    "/api/stop": "stop",
    # round 13: the read once the camera has settled after video; may put the cold block back to rest (see protocol.md)
    "/api/after-video": "after-video",
}
DUTY_HOW = {"fast": "duty", "checked": "duty-checked", "bracketed": "duty-bracketed"}
GET_PATHS = ("/", "/api/status", "/api/info", "/api/progress", "/api/state")
SIM_POST_PATHS = ("/api/sim/button-cycle", "/api/sim/replug", "/api/sim/os-stream")
POST_PATHS = tuple(SIMPLE_POST) + (
    "/api/cold-on-dim", "/api/warm-on-dim", "/api/duty", "/api/ramp", "/api/sample", "/api/note", "/api/event", "/api/restart-helper",
    "/api/stream", "/api/apply") + SIM_POST_PATHS

# apply: command name -> (needs a duty argument)
APPLY_CMDS = {"cold-on-dim": True, "cold-on-bright": False, "cold-bright": False, "cold-pwm": False,
              "warm-on-dim": True, "warm-on-bright": False, "warm-bright": False, "warm-pwm": False,
              "warm-on": False, "warm-off": False, "off": False}


class App:
    """Shared state for the request handlers."""

    def __init__(self, helper_path, sim, log):
        self.helper_path = helper_path
        self.sim = sim
        self.log = log
        self.env = dict(os.environ)
        self.sim_device = None          # path of the sim device file (sim only)
        self._sim_device_temp = False   # we created it, so we delete it
        self.sim_stream_file = None     # path of the sim stream file (sim only; owned by this server)
        self._sim_stream_temp = False
        self._sim_override = "idle"     # another app: idle | running | error
        self._sim_applied_page = False
        self._sim_written = None
        self._sim_lock = threading.Lock()
        self._sim_stop = threading.Event()
        self._sim_thread = None
        self.settle_s = STREAM_BLACKOUT["settle_s"]
        if sim and self.env.get("LIGHTLAB_SIM_SETTLE_MS"):   # test harness only; the helpers read the same variable
            self.settle_s = float(self.env["LIGHTLAB_SIM_SETTLE_MS"]) / 1000.0
        if sim:
            self.sim_device = self.env.get("LIGHTLAB_SIM_DEVICE")
            if not self.sim_device:
                fd, self.sim_device = tempfile.mkstemp(prefix="lightlab-simdev-", suffix=".txt")
                os.close(fd)
                self._sim_device_temp = True
                self.env["LIGHTLAB_SIM_DEVICE"] = self.sim_device
            self.sim_stream_file = self.env.get("LIGHTLAB_SIM_STREAM")
            if not self.sim_stream_file:
                fd, self.sim_stream_file = tempfile.mkstemp(prefix="lightlab-simstream-", suffix=".txt")
                os.close(fd)
                self._sim_stream_temp = True
                self.env["LIGHTLAB_SIM_STREAM"] = self.sim_stream_file
            self._sim_write("idle")
        self.pages = PageTracker(log)
        self.watcher = OsWatcher(helper_path, sim, self.env, log)
        self.last = LastKnown()
        log.stream_fn = self.stream_brief
        self.helper = Helper(helper_path, sim, log, self.env, self.last.ingest)
        self._restart_lock = threading.Lock()
        self._gate = threading.Lock()     # makes "check the state, then count a command as in flight" atomic
        self.inflight = 0                 # device-touching commands currently waiting on the helper
        self.apply_active = False
        self.port = None

    # -- lifecycle

    def start_background(self):
        self.watcher.start()
        if self.sim:
            self._sim_thread = threading.Thread(target=self._sim_loop, daemon=True)
            self._sim_thread.start()

    def stop_sim_loop(self):
        self._sim_stop.set()
        if self._sim_thread:
            self._sim_thread.join(2)

    def cleanup(self):
        self.stop_sim_loop()
        self.watcher.stop()
        for path, temp in ((self.sim_device, self._sim_device_temp), (self.sim_stream_file, self._sim_stream_temp)):
            if temp and path:
                for p in (path, path + ".tmp"):
                    try:
                        os.unlink(p)
                    except OSError:
                        pass

    # -- sim stream file (the sim "OS": one of idle / running / error)

    def _sim_write(self, value):
        tmp = self.sim_stream_file + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(value + "\n")
        os.replace(tmp, self.sim_stream_file)
        self._sim_written = value

    def sim_sync(self, force=False):
        """Write the sim stream file. `force` rewrites it even if it already holds the wanted value (the helper's
        LIGHTLAB_SIM_STREAM_AT flips change the file behind our back)."""
        with self._sim_lock:
            if self._sim_override == "error":
                want = "error"
            elif self._sim_override == "running" or self._sim_applied_page:
                want = "running"
            else:
                want = "idle"
            if want != self._sim_written or force:
                try:
                    self._sim_write(want)
                except OSError as e:
                    self.log.write("server", msg="cannot write sim stream file", error=str(e))
                    return
                self.log.write("sim-stream", written=want, override=self._sim_override,
                               page_applied=self._sim_applied_page)

    def _sim_loop(self):
        last, changed = None, time.monotonic()
        while not self._sim_stop.wait(0.02):
            cur = self.pages.running_fresh()
            now = time.monotonic()
            if cur != last:
                last, changed = cur, now
            if cur != self._sim_applied_page and now - changed >= STREAM_BLACKOUT["sim_page_delay_s"]:
                with self._sim_lock:
                    self._sim_applied_page = cur
                self.sim_sync()

    def sim_os_stream(self, state):
        with self._sim_lock:
            self._sim_override = state
        self.sim_sync(force=True)
        self.log.write("server", msg="sim: another app's stream set", state=state)
        return 200, {"ok": True, "state": state, "msg": "sim OS stream override set (another app); the file is written now",
                     "stream": self.stream_view()}

    # -- effective stream state

    def settle_left_s(self, osw):
        """Seconds of the post-stream settle period still to go (0 when settled; None unless the OS says idle)."""
        if osw["state"] != "idle" or osw.get("idle_s") is None:
            return None
        return max(0.0, self.settle_s - osw["idle_s"])

    def effective(self, osw, page):
        """idle | running | unknown | settling (round 13: OS idle for less than settle_s; blocks like running)."""
        if osw["state"] == "running" or page in ("running", "starting"):
            return "running"
        if osw["state"] == "idle":
            return "settling" if self.settle_left_s(osw) else "idle"
        return "unknown"

    def stream_view(self):
        osw = self.watcher.get()
        page, page_why, page_ids = self.pages.summary()
        eff = self.effective(osw, page)
        left = self.settle_left_s(osw)
        if eff == "running":
            if page in ("running", "starting"):
                who = "this light lab page" if page == "running" else "this light lab page (starting its video)"
                why = page_why + ("; the OS also reports video running" if osw["state"] == "running" else
                                  "; the OS does not report it yet" if osw["state"] == "idle" else
                                  "; the OS state is unknown (%s)" % osw["why"])
            else:
                who = "another app"
                why = "the OS reports the camera's video running: %s" % osw["why"]
        elif eff == "unknown":
            who = "unknown"
            why = "the OS stream state is unknown: %s" % osw["why"]
        elif eff == "settling":
            who = "nobody (camera settling after video)"
            why = ("camera settling after video: the OS reports it idle for %.1f s; nothing is sent until %.1f s "
                   "(%.1f s to go)" % (osw["idle_s"], self.settle_s, left))
        else:
            who = "nobody"
            why = "the OS reports the camera idle" + ("" if page in ("none", "stopped") else
                                                      " (%s; ignored, the OS is the authority)" % page_why)
        return {"os": osw["state"], "os_why": osw["why"], "os_source": osw["source"], "os_age_ms": osw["age_ms"],
                "page": page, "page_why": page_why, "pages_running": page_ids, "effective": eff, "holder": who,
                "why": why, "settle_s": self.settle_s,
                "settle_left_ms": None if left is None else int(left * 1000)}

    def stream_brief(self):
        """The `stream` field of every log entry."""
        osw = self.watcher.get()
        page = self.pages.summary()[0]
        return {"os": osw["state"], "page": page, "effective": self.effective(osw, page)}

    def blackout_reason(self, view):
        who = view["holder"]
        if view["effective"] == "settling":
            return ("The camera is settling after video (%.1f s to go): right after a video stream stops it answers "
                    "slowly for a moment (420 ms seen 0.5 s after a stop), so nothing is sent until it has been idle "
                    "for %.0f s. Nothing was sent to the camera; try again in a moment."
                    % ((view.get("settle_left_ms") or 0) / 1000.0, self.settle_s))
        if who.startswith("this light lab page"):
            head = "Video is running in a light lab page (%s)." % who
        elif who == "another app":
            head = "Another app is using the camera's video."
        else:
            head = "It is not known whether the camera's video is running (%s)." % view["os_why"]
        return ("%s Nothing was sent to the camera: it hung twice (until replug) when it was sent light requests "
                "while video was running. Stop the video (and close the other app), then try again. "
                "See docs/stream-hang.md." % head)

    # -- payload helpers

    def stamp(self, payload):
        """Add the server's effective stream view to a helper response (the helper's own `stream` stays)."""
        if isinstance(payload, dict):
            payload["stream_view"] = self.stream_view()
        return payload

    def server_info(self):
        return {"log_file": self.log.path, "sim": self.sim, "helper_running": self.helper.running(),
                "blackout": dict({k: STREAM_BLACKOUT[k] for k in ("policy", "doc", "os_silent_s", "page_stale_s", "lease_s")},
                                 settle_s=self.settle_s),
                "watcher_restarts": self.watcher.restarts}

    def state_snapshot(self):
        h = self.helper
        snap = {"ok": True, "stream": self.stream_view(), "pages": self.pages.pages_list(),
                "helper": {"running": h.running(), "ready": h.ready_line, "exit": h.exit_line, "error": h.start_error},
                "sim": self.sim, "log_file": self.log.path, "busy": {"inflight": self.inflight, "apply": self.apply_active}}
        snap.update(self.last.snapshot())
        return snap

    def blocked(self, cmd, view, with_last=False, extra=None):
        err = "%s refused: %s" % (cmd, self.blackout_reason(view))
        self.log.write("blackout", cmd=cmd, stream_view=view, error=err)
        payload = {"ok": False, "refused": True, "blackout": True, "cmd": cmd, "error": err, "stream": view}
        if with_last:
            payload.update(self.last.snapshot())
        if extra:
            payload.update(extra)
        return 409, payload

    # -- commands

    def command(self, cmd, args=(), timeout=DEFAULT_TIMEOUT, with_last=False):
        """Run one helper command, return (http status, payload). Refused (409) unless the effective state is idle;
        `stop` is always forwarded."""
        counted = cmd != "stop"
        if counted:
            with self._gate:
                view = self.stream_view()
                if view["effective"] != "idle":
                    return self.blocked(cmd, view, with_last)
                self.inflight += 1
        try:
            return 200, self.stamp(self.helper.send(cmd, args, timeout))
        except HelperGone as e:
            return 503, self.stamp({"ok": False, "error": "helper not running", "exit": e.exit_line})
        except TimeoutError as e:
            return 504, self.stamp({"ok": False, "error": str(e)})
        finally:
            if counted:
                with self._gate:
                    self.inflight -= 1

    def page_stream_report(self, page, state, reason, settings, requested):
        """-> (status, payload). `starting` is refused while a command or an apply is in flight."""
        with self._gate:
            if state == "starting":
                if self.apply_active:
                    return 409, {"ok": False, "refused": True, "retry": True, "reason": "apply-in-progress",
                                 "error": "a light change (apply) is running; the video may not start until it is done"}
                if self.inflight:
                    return 409, {"ok": False, "refused": True, "retry": True, "reason": "command-in-flight",
                                 "error": "a light command is still running (%d in flight); "
                                          "wait for it, or send stop, then retry" % self.inflight}
            self.pages.report(page, state, reason, settings, requested)
        return 200, self.state_snapshot()

    def apply(self, cmds, wait_ms):
        """Composite light change: wait for idle (bounded), send the commands in order, stop at the first not-ok."""
        with self._gate:
            if self.apply_active or self.inflight:
                return 409, {"ok": False, "refused": True, "waited_ms": 0, "results": [],
                             "error": "a light command or another apply is still running; nothing was sent",
                             "stream": self.stream_view()}
            self.apply_active = True
        t0 = time.monotonic()
        self.log.write("apply", phase="begin", cmds=cmds, wait_ms=wait_ms)
        results = []
        try:
            view = self.stream_view()
            while view["effective"] != "idle" and (time.monotonic() - t0) * 1000 < wait_ms:
                time.sleep(0.05)
                view = self.stream_view()
            waited = int((time.monotonic() - t0) * 1000)
            if view["effective"] != "idle":
                err = ("camera still in use (another app?): %s Waited %d ms. Nothing was sent."
                       % (self.blackout_reason(view), waited))
                self.log.write("apply", phase="refused", waited_ms=waited, error=err)
                return 409, {"ok": False, "refused": True, "waited_ms": waited, "results": [], "error": err,
                             "stream": view}
            ok = True
            status = 200
            for name, args in cmds:
                st, resp = self.command(name, args)
                if st != 200:           # blocked again (video started), helper gone, timeout
                    resp = dict(resp, http_status=st)
                    status = 200 if st == 409 else st
                results.append(resp)
                if st != 200 or not resp.get("ok"):
                    ok = False
                    break
            view = self.stream_view()
            self.log.write("apply", phase="end", ok=ok, sent=len(results), of=len(cmds))
            return status, {"ok": ok, "waited_ms": waited, "results": results, "stream": view}
        finally:
            with self._gate:
                self.apply_active = False

    def restart_helper(self):
        with self._restart_lock:
            if self.helper.running():
                return 409, {"ok": False, "error": "helper is still running; restart refused"}
            if self.helper.proc is not None and self.helper.proc.poll() is None:
                return 409, {"ok": False, "error": "helper process still alive; restart refused"}
            new = Helper(self.helper_path, self.sim, self.log, self.env, self.last.ingest)
            err = new.start()
            if err:
                self.log.write("server", msg="restart failed", error=err)
                self.helper = new
                return 503, self.stamp({"ok": False, "error": err, "exit": new.exit_line})
            self.helper = new
            return 200, self.stamp({"ok": True, "msg": "helper restarted", "ready": new.ready_line})

    def sim_replug(self):
        if self.helper.running() or (self.helper.proc is not None and self.helper.proc.poll() is None):
            return 409, {"ok": False, "error": "helper is running; a replug is only simulated while it is not"}
        try:
            with open(self.sim_device, "w", encoding="utf-8") as f:
                f.write("cold-boot\n")
        except OSError as e:
            return 500, {"ok": False, "error": "cannot write sim device file: %s" % e}
        self.log.write("server", msg="sim replug", sim_device=self.sim_device)
        return 200, {"ok": True, "msg": "sim device replugged (cold-boot state); press Reconnect"}


def parse_apply(body):
    cmds = body.get("cmds")
    if not isinstance(cmds, list) or not 1 <= len(cmds) <= STREAM_BLACKOUT["apply_cmds_max"]:
        raise BadInput("'cmds' must be a list of 1..%d commands" % STREAM_BLACKOUT["apply_cmds_max"])
    out = []
    for c in cmds:
        if not isinstance(c, list) or not c or not isinstance(c[0], str) or c[0] not in APPLY_CMDS:
            raise BadInput("each command must be [name, ...] with name one of: " + ", ".join(sorted(APPLY_CMDS)))
        if APPLY_CMDS[c[0]]:
            if len(c) != 2 or type(c[1]) is not int or not 1 <= c[1] <= DUTY_MAX:
                raise BadInput("%s needs one integer duty 1..%d" % (c[0], DUTY_MAX))
            out.append((c[0], [c[1]]))
        else:
            if len(c) != 1:
                raise BadInput("%s takes no argument" % c[0])
            out.append((c[0], []))
    wait_ms = need_int(body, "wait_ms", 0, STREAM_BLACKOUT["apply_wait_ms_max"], default=8000)
    return out, wait_ms


def make_handler(app):
    class Handler(BaseHTTPRequestHandler):
        server_version = "lightlab"
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):  # silence default stderr access log
            pass

        # -- plumbing

        def reply(self, status, payload, content_type="application/json; charset=utf-8", raw=None):
            body = raw if raw is not None else json.dumps(payload).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def fail(self, status, msg):
            self.reply(status, {"ok": False, "error": msg})

        def host_ok(self):
            """Only accept our own host names (guards against DNS rebinding) and same-origin POSTs."""
            allowed = ("127.0.0.1:%d" % app.port, "localhost:%d" % app.port)
            if self.headers.get("Host", "") not in allowed:
                return False
            origin = self.headers.get("Origin")
            if origin is not None and origin not in ("http://" + a for a in allowed):
                return False
            return True

        def read_body(self):
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                raise BadInput("bad Content-Length")
            if length > MAX_BODY:
                raise BadInput("body too large")
            if length == 0:
                return {}
            try:
                body = json.loads(self.rfile.read(length).decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                raise BadInput("body is not valid JSON")
            if not isinstance(body, dict):
                raise BadInput("body must be a JSON object")
            return body

        # -- routing

        def do_GET(self):
            self.route("GET")

        def do_POST(self):
            self.route("POST")

        def route(self, method):
            path = self.path.split("?", 1)[0]
            try:
                if not self.host_ok():
                    return self.fail(403, "forbidden host or origin")
                if path not in GET_PATHS and path not in POST_PATHS:
                    return self.fail(404, "not found")
                if path in SIM_POST_PATHS and not app.sim:
                    return self.fail(404, "not found")
                if (method == "GET") != (path in GET_PATHS):
                    return self.fail(405, "method not allowed")
                if method == "GET":
                    return self.get(path)
                return self.post(path)
            except BadInput as e:
                self.fail(400, str(e))
            except (BrokenPipeError, ConnectionResetError):
                pass
            except Exception as e:  # keep the server alive; report the bug
                app.log.write("server", msg="handler error", path=path, error=repr(e))
                try:
                    self.fail(500, "internal error: %r" % e)
                except OSError:
                    pass

        def get(self, path):
            if path == "/":
                try:
                    with open(INDEX_HTML, "rb") as f:
                        html = f.read()
                except OSError:
                    return self.fail(404, "index.html not found")
                return self.reply(200, None, "text/html; charset=utf-8", raw=html)
            if path == "/api/state":     # never makes the helper read: last known values with their age
                return self.reply(200, app.state_snapshot())
            if path == "/api/progress":
                h = app.helper
                return self.reply(200, {"ok": True, "ramp_pending": h.ramp_pending > 0,
                                        "progress": h.latest_progress,
                                        "helper_running": h.running()})
            if path == "/api/status":
                return self.reply(*app.command("status", with_last=True))
            # info: no device access, so it is not subject to the blackout
            try:
                status, payload = 200, app.stamp(app.helper.send("info"))
            except HelperGone as e:
                status, payload = 503, app.stamp({"ok": False, "error": "helper not running", "exit": e.exit_line})
            except TimeoutError as e:
                status, payload = 504, app.stamp({"ok": False, "error": str(e)})
            if isinstance(payload, dict):
                payload = dict(payload, server=app.server_info())
            self.reply(status, payload)

        def post(self, path):
            body = self.read_body()
            if path in SIMPLE_POST:
                return self.reply(*app.command(SIMPLE_POST[path]))
            if path == "/api/cold-on-dim":
                duty = need_int(body, "duty", 1, DUTY_MAX)
                return self.reply(*app.command("cold-on-dim", [duty]))
            if path == "/api/warm-on-dim":
                duty = need_int(body, "duty", 1, DUTY_MAX)
                return self.reply(*app.command("warm-on-dim", [duty]))
            if path == "/api/duty":
                duty = need_int(body, "duty", 1, DUTY_MAX)
                how = body.get("how", "fast")
                if not isinstance(how, str) or how not in DUTY_HOW:
                    raise BadInput("'how' must be one of fast, checked, bracketed")
                return self.reply(*app.command(DUTY_HOW[how], [duty]))
            if path == "/api/ramp":
                start = need_int(body, "from", 1, DUTY_MAX)
                end = need_int(body, "to", 1, DUTY_MAX)
                ms = need_int(body, "ms", 0, 600000)
                step = need_int(body, "step", 1, DUTY_MAX - 1, default=1)
                return self.reply(*app.command("ramp", [start, end, ms, step], ms / 1000.0 + 15.0))
            if path == "/api/sample":   # read-only: n GETs of 0x2c8d (bit 3 = cold PWM output), ~4.5 ms each
                n = need_int(body, "n", 1, 5000, default=500)
                return self.reply(*app.command("sample", [n], n * 0.006 + 15.0))
            if path in ("/api/note", "/api/event"):
                text = body.get("text")
                if not isinstance(text, str):
                    raise BadInput("'text' must be a string")
                kind = "note" if path == "/api/note" else "event"
                app.log.write(kind, text=clean_text(text))
                return self.reply(200, {"ok": True})
            if path == "/api/restart-helper":
                return self.reply(*app.restart_helper())
            if path == "/api/stream":
                page = body.get("page")
                if not isinstance(page, str) or not PAGE_ID_RE.match(page):
                    raise BadInput("'page' must be 1..40 characters of [0-9a-z-]")
                state = body.get("state")
                if state not in ("running", "stopped", "starting"):
                    raise BadInput("'state' must be running, stopped or starting")
                reason = body.get("reason", "")
                if not isinstance(reason, str):
                    raise BadInput("'reason' must be a string")
                return self.reply(*app.page_stream_report(
                    page, state, clean_text(reason)[:40], clean_settings(body.get("settings")),
                    clean_small(body.get("requested"))))
            if path == "/api/apply":
                cmds, wait_ms = parse_apply(body)
                return self.reply(*app.apply(cmds, wait_ms))
            if path == "/api/sim/button-cycle":
                return self.reply(*app.command("sim-button-cycle"))
            if path == "/api/sim/replug":
                return self.reply(*app.sim_replug())
            if path == "/api/sim/os-stream":
                state = body.get("state")
                if state not in ("idle", "running", "error"):
                    raise BadInput("'state' must be idle, running or error")
                return self.reply(*app.sim_os_stream(state))
            self.fail(404, "not found")

    return Handler


# -------------------------------------------------------------------------- main

def describe_exit(line):
    if not line:
        return "no exit line received"
    s = "reason=%s off_ok=%s rest=%s mode=%s" % (line.get("reason"), line.get("off_ok"), line.get("rest"), line.get("mode"))
    if line.get("light_left_as_is"):
        s += " light_left_as_is=true (%s)" % line.get("off_skipped")
    return s


def main():
    ap = argparse.ArgumentParser(description="light lab web server (ring light diagnostics)")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--sim", action="store_true", help="run the helper in simulation (no USB device access)")
    ap.add_argument("--helper", default=DEFAULT_HELPER, help="path of the helper binary (default build/gusgu)")
    ap.add_argument("--log-dir", default=DEFAULT_LOG_DIR)
    args = ap.parse_args()

    log = Log(args.log_dir, args.sim)
    app = App(args.helper, args.sim, log)
    app.port = args.port
    log.write("server", msg="starting", port=args.port, sim=args.sim, helper=args.helper)

    # Bind first, so a taken port fails before any helper is spawned.
    try:
        httpd = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(app))
    except OSError as e:
        print("error: cannot listen on 127.0.0.1:%d: %s" % (args.port, e), file=sys.stderr)
        log.write("server", msg="bind failed", error=str(e))
        app.cleanup()
        return 1
    httpd.daemon_threads = True

    app.start_background()          # OS watcher (device-free) and, in --sim, the sim stream file writer
    err = app.helper.start()
    if err:
        print("error: " + err, file=sys.stderr)
        log.write("server", msg="helper start failed", error=err)
        app.helper.shutdown()
        httpd.server_close()
        app.cleanup()
        return 1

    def on_signal(signum, frame):
        # First signal ends serve_forever; later ones must not interrupt the shutdown.
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        raise KeyboardInterrupt()

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)
    print("light lab: http://127.0.0.1:%d/  (%s)" % (args.port, "SIM, no device access" if args.sim else "REAL DEVICE"))
    print("log: " + log.path)
    sys.stdout.flush()

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    signal.signal(signal.SIGINT, signal.SIG_IGN)  # finish the shutdown even if more signals arrive
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    print("\nshutting down ...")
    log.write("server", msg="shutdown requested")
    httpd.server_close()
    app.stop_sim_loop()             # freeze the sim stream file: the helper decides on its shutdown off by it
    exit_line = app.helper.shutdown()
    print("helper exit: " + describe_exit(exit_line))
    log.write("server", msg="server stopped")
    app.cleanup()
    log.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
