"""Scripted session against the lightlab helper (no web server). Standard library only.

Usage:
  python3 lightlab/drive.py [--sim] [--helper PATH] [--log FILE] STEP...

Each STEP is one argument:
  "<helper command>"   sent as "<id> <command>", waits for its response (e.g. "cold-on-dim 30", "warm-on-dim 30",
                       "duty 20", "warm-bright")
  "async <command>"    sent without waiting (e.g. a ramp that a later step interrupts)
  "wait"               wait for every outstanding response
  "sleep <ms>"         pause the driver
  "term" | "int"       send SIGTERM / SIGINT to the helper and wait for its exit line
  "eof"                close the helper's stdin and wait for its exit line
Prints one compact line per response / event; writes every raw stdout line (and stderr) to the log as JSONL.
Round 10: compact lines also show `block`, the commands `can` allows now, request count / slowest request, and the
`fail` / `off_fail` detail. Sim faults come from the environment (LIGHTLAB_SIM_*, see lightlab/protocol.md).
Round 12 (protocol lightlab-3): compact lines also show the stream state, `init`, stream refusals/aborts, the exit
line's `light_left_as_is` / `off_skipped` (exit code 11 = the helper left the light as is because video was running).
Sim stream state: LIGHTLAB_SIM_STREAM=<file with idle|running|error>, LIGHTLAB_SIM_STREAM_AT, LIGHTLAB_SIM_AUDIT.
Round 13 (protocol lightlab-4): also the post-stream settle wait (`settle_wait_ms`) and slow-request stops (SLOW, the
`slow` detail); `after-video` is a helper command like any other.
Round 14 (protocol lightlab-5, the current helper): warm dimming (`warm-on-dim <d>`, `warm-on-bright` / alias
`warm-on`, `warm-bright`, `warm-pwm`; `duty`/`duty-checked`/`duty-bracketed`/`ramp` act on the channel in PWM mode);
the driver forwards any command unchanged. Responses add `channel` and `blocks` (see lightlab/protocol.md); the mode
`warm` is now `warm-bright`.
Without --sim this drives the REAL camera.
"""
import argparse
import json
import os
import signal
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def can_brief(o):
    """Commands the helper says would act now (`can` value null), and the block state (round 10)."""
    if "can" not in o:
        return ""
    ok = [k for k, v in o["can"].items() if v is None]
    return f" block={o.get('block')} can=[{','.join(ok)}]"


def stream_brief(o):
    s = o.get("stream") or {}
    return f"{s.get('state')}({s.get('source')})"


def fail_brief(o):
    s = ""
    for key in ("fail", "off_fail", "slow"):
        f = o.get(key)
        if f:
            s += (f"\n    {key.upper()} {f['kind']} req#{f['req_no']} {f['req']!r} ioreturn={f['ioreturn']} {f['ms']}ms"
                  + (f" limit={f.get('limit_ms')}ms" if f.get("limit_ms") else "") + f" step={f['step']!r}")
    return s


def brief(o):
    if o.get("event") == "progress":
        return f"  progress duty={o['duty']} step={o['step']}/{o['of']} t={o['t_ms']}ms"
    if o.get("event") in ("ready", "exit", "status"):
        regs = o.get("regs") or {}
        keys = ["2050", "204c", "2c80", "2c83", "2c8a", "2c05", "2c90"]
        rs = " ".join(f"{k}={regs[k]:02x}" for k in keys if k in regs)
        extra = f" init={o.get('init')} stream={stream_brief(o)}"
        if o.get("event") == "ready":
            extra += (f" version={o.get('version')} watchdog_ms={o.get('watchdog_ms')} settle_wait_ms={o.get('settle_wait_ms')}"
                      f" device={o.get('device')}")
            if o.get("msg"):
                extra += f" msg={o['msg']!r}"
        if o.get("event") == "exit":
            extra += f" reason={o.get('reason')} off_ok={o.get('off_ok')} sel2_restored={o.get('sel2_restored')} err={o.get('error')}"
            if o.get("light_left_as_is") or o.get("off_skipped"):
                extra += f" LIGHT_LEFT_AS_IS={o.get('light_left_as_is')} off_skipped={o.get('off_skipped')!r}"
            extra += "".join(f"\n    off-write {w['reg']} {w['pre']:02x}->{w['new']:02x} rb={w['rb']} ok={w['ok']}" for w in o.get("writes", []))
            extra += fail_brief(o)
        return f"[{o['event']}] mode={o.get('mode')} rest={o.get('rest')} {rs}{can_brief(o)}{extra}"
    req = o.get("req") or {}
    s = (f"#{o.get('id')} {o.get('cmd')}: ok={o.get('ok')} refused={o.get('refused')} dur={o.get('dur_ms')}ms "
         f"mode={o.get('mode')} rest={o.get('rest')} duty={o.get('duty')}{can_brief(o)} msg={o.get('msg')!r}"
         f" req={req.get('n')} slowest={req.get('slowest_ms')}ms stream={stream_brief(o)} regs_fresh={o.get('regs_fresh')}")
    if o.get("stream_abort"):
        s += " STREAM_ABORT"
    if o.get("slow_abort"):
        s += " SLOW_ABORT"
    if o.get("settle_wait_ms"):
        s += f" settle_wait={o['settle_wait_ms']}ms"
    if o.get("off_gated"):
        s += " OFF_GATED"
    if o.get("error"):
        s += f" ERROR={o['error']!r}"
    if o.get("off_ran"):
        s += f" OFF_RAN off_error={o.get('off_error')}"
    s += fail_brief(o)
    for w in o.get("writes", []):
        s += (f"\n    {w['reg']} {w['pre']:02x}->{w['new']:02x} rb={w['rb']} ok={w['ok']} sent={w['sent']} {w['path']}"
              f" set={w['set_ms']}ms total={w['total_ms']}ms at={w['at_ms']}ms {w['name']}" + (f" err={w.get('error')}" if w.get("error") else ""))
    if "ramp" in o:
        s += f"\n    ramp {o['ramp']}"
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sim", action="store_true")
    ap.add_argument("--helper", default=os.path.normpath(os.path.join(HERE, "..", "build", "gusgu")))
    ap.add_argument("--log", default=None)
    ap.add_argument("steps", nargs="+")
    a = ap.parse_args()
    log_path = a.log or os.path.join(HERE, "logs",
                                     time.strftime("drive-%Y%m%d-%H%M%S") + ("-sim" if a.sim else "") + ".jsonl")
    os.makedirs(os.path.dirname(os.path.abspath(log_path)), exist_ok=True)
    logf = open(log_path, "a", buffering=1)
    lock = threading.Lock()

    def log(kind, **kw):
        with lock:
            logf.write(json.dumps({"t": time.strftime("%H:%M:%S") + f".{int(time.time() * 1000) % 1000:03d}", "kind": kind, **kw}) + "\n")

    cmd = [a.helper, "serve"] + (["--sim"] if a.sim else [])
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
    pending, done, exited = set(), threading.Condition(), {"line": None}

    def rd_out():
        for line in p.stdout:
            line = line.strip()
            if not line:
                continue
            log("out", line=line)
            try:
                o = json.loads(line)
            except ValueError:
                print("NON-JSON:", line)
                continue
            print(brief(o), flush=True)
            with done:
                if o.get("event") == "exit":
                    exited["line"] = o
                if "id" in o and o.get("event") is None:
                    pending.discard(o["id"])
                done.notify_all()
        with done:
            exited.setdefault("eof", True)
            done.notify_all()

    def rd_err():
        for line in p.stderr:
            log("err", line=line.rstrip())

    threading.Thread(target=rd_out, daemon=True).start()
    threading.Thread(target=rd_err, daemon=True).start()
    nid = 0

    def wait_for(pred, timeout):
        end = time.time() + timeout
        with done:
            while not pred() and time.time() < end and p.poll() is None:
                done.wait(0.1)
            end = min(end, time.time() + 1.0)
            while not pred() and time.time() < end:   # process gone: let the reader drain briefly
                done.wait(0.1)

    def wait_exit(timeout=15):
        wait_for(lambda: exited["line"] is not None, timeout)
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            print("helper still running after its exit line?")
        print(f"helper exit code {p.returncode}")

    for st in a.steps:
        if exited["line"] is not None or (p.poll() is not None and st not in ("wait",)):
            print(f"helper gone (code {p.returncode}); skipping {st!r}")
            continue
        log("step", step=st)
        if st.startswith("sleep "):
            time.sleep(int(st.split()[1]) / 1000)
        elif st == "wait":
            wait_for(lambda: not pending, 60)
        elif st in ("term", "int"):
            print(f"--> {st.upper()} to helper pid {p.pid}", flush=True)
            p.send_signal(signal.SIGTERM if st == "term" else signal.SIGINT)
            wait_exit()
        elif st == "eof":
            print("--> close stdin", flush=True)
            p.stdin.close()
            wait_exit()
        else:
            asy = st.startswith("async ")
            c = st[6:] if asy else st
            nid += 1
            with done:
                pending.add(nid)
            print(f"--> {nid} {c}", flush=True)
            p.stdin.write(f"{nid} {c}\n")
            p.stdin.flush()
            if not asy:
                i = nid
                wait_for(lambda: i not in pending, 60)
    if p.poll() is None:
        print("--> close stdin (end of steps)", flush=True)
        try:
            p.stdin.close()
        except BrokenPipeError:
            pass
        wait_exit()
    print(f"log: {os.path.abspath(log_path)}")


if __name__ == "__main__":
    main()
