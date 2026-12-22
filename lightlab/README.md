# light lab

A local diagnostic page for the ring light of the GUSGU G910 webcam (USB 1bcf:2cb4). It lets you drive the light by
hand (target duty slider, nudges, ramps, three write methods), see the live camera image, and watch the light registers
and the write timings. It was built to find where the light drops out or flickers at low duty values, and it is the
easiest way to explore the light before you write code against the library.

Two parts: `server.py` (Python standard library only, a web server on 127.0.0.1) and a helper process that talks to
the device, by default `../build/gusgu` in its `serve` mode (protocol `lightlab-5`, see [protocol.md](protocol.md)).
`index.html` is the page.

**Status.** The page and server were developed and used on the real camera on macOS with a prototype helper
(`iokit_uvc`, not part of this repository). `gusgu serve` is the port of that helper into libgusgu and speaks the same
protocol. The server driving `gusgu` is covered by the simulation suite (`tests/simcheck.py`, part B); it has not yet
been run against the real camera in that combination. Where this document says "the helper" it means the `gusgu`
process; the "round N" labels are the development rounds in which a rule was introduced.

The rule that shapes everything here: the page and server send **no request of any kind to the camera while its video
stream runs anywhere on the host, or while that is unknown**, and none for 2 s after a stream stops. The reason is in
[../docs/stream-hang.md](../docs/stream-hang.md).

## Run

Build the tool first (`make` in the repository root), then from the repository root:

```
python3 lightlab/server.py
```

then open http://127.0.0.1:8765/ . To try the page without touching the camera:

```
python3 lightlab/server.py --sim
```

Options: `--port N` (default 8765), `--sim` (the helper emulates the registers in memory and never opens the USB
device; the OS stream state is simulated too), `--helper PATH` (default `build/gusgu` in the repository root), `--log-dir DIR`
(default `lightlab/logs/`, git-ignored). The server binds to 127.0.0.1 only and rejects other Host/Origin headers. It refuses
to run a helper whose ready line does not say `lightlab-5` .

Checks (simulation only, nothing touches the camera): `make test` in the repository root. `tests/simcheck.py` part B
drives this server over HTTP; part R replays a recorded session.

## Settling after video, slow requests (round 13)

On 2026-12-07 at 18:27:48 the page's automatic status read came 0.54 s after another app stopped its
video. Its first request took 420 ms and **completed**; the old 200 ms watchdog called that a hang, switched the light
"off", stopped the helper and left selector 2 unrestored. The camera was fine: right after a stream stops its firmware
runs its stop routine (which switches the light off) and answers slowly for a moment. So:

- **Camera settling after video.** After the OS reports the stream gone, nothing is sent to the camera for 2 s. The
  helper enforces it on its own clock (`STREAM_SETTLE_MS`; it waits before a command's first request, and every helper
  process waits 2 s after its own start because the OS signal has no history), and the server mirrors it: the
  effective state is `settling` for 2 s after the OS goes idle (and for 2 s after the server starts), every
  device-touching endpoint answers 409 "camera settling after video", and the page shows "Light controls are off: camera
  settling after video (N s to go)". `/api/apply` simply waits through it.
- **Slow is not failed.** A request that fails or does not complete within the USB timeout (1500 ms) is still a USB
  failure (failure off, helper exits, Reconnect/replug). A request that completes but took longer than 200 ms ends only
  that command: nothing more is sent in it, no failure off, the helper keeps running, the registers shown are the last
  known ones, and the next command comes after a 1 s pause. The page shows a short note, not the stopped-helper panel.
- **After video.** When the camera is idle and settled again the page sends `POST /api/after-video` (helper command
  `after-video`) instead of a plain status read: it reads the registers and, if the firmware switched a light off at
  the stream stop (light off, 0x2c83 still 03 and/or the duty still the user's), puts those two back to rest with the
  approved writes 0x2c83 03->00 and 0x2c8a -> 0x42, as a normal logged step. Otherwise it only reads.

## The stream blackout (round 12)

**Rule: no camera request while the video stream is running anywhere on the host (this page or any other app), or
while that is unknown.** Evidence: about 1 % of our register requests while streaming hung the camera (twice, until
replug); none in about 44,000 requests without a stream. The rule covers every command, status read, the startup read,
`sample`, ramps, the shutdown off and the stream modes. The old `STREAM_INTERLOCK` (only full-brightness switch-ons were
refused) is gone; the policy is one constant, `STREAM_BLACKOUT`, near the top of `server.py`.

**Two layers.**

1. The **helper** has a gate in its lowest request layer: before every XU request it asks the OS whether the camera's
   video is running (CoreMediaIO `DeviceIsRunningSomewhere`; no USB traffic). Not idle -> the request is not sent. This is
   the guarantee. See protocol.md.
2. The **server** asks the OS too, through a separate device-free helper process (`gusgu stream-watch 100`; in
   `--sim` `stream-watch --sim 100`), restarted by the server if it dies, at most once per 10 s and logged (every new process that
   queries CoreMediaIO makes macOS send a burst of requests to the camera; until it is back the OS state is `unknown`;
   the server never starts a helper process per query). The OS `source` (`ioreg`, `ioreg+cmio`, `cmio`, `sim`) is passed
   through and shown, not interpreted. It answers 409 for everything that would make
   the helper touch the camera, without sending anything to the helper. This keeps the helper quiet and the page honest.

**Effective state** (shown on the page and in `GET /api/state` -> `stream`):

- `idle` only if the OS says idle **and** no fresh page report says `running`/`starting` **and** no starting lease is
  held.
- `running` if the OS says running or a fresh page report says running/starting.
- `unknown` otherwise: the OS watcher is dead, silent for more than 2.5 s, unparsable, or the OS query failed. Unknown
  counts as running (fail closed).
- `settling` (round 13): the OS says idle, but for less than 2 s (since the stream stopped, the watcher came back after
  a gap, or the server started). Blocks like running; `stream.settle_left_ms` says how long is left.
- **The OS is the authority.** A page report can only make the state stricter: a stale page report (older than 10 s)
  does not block when the OS says idle; a page that says nothing does not matter.

`stream` is `{os, os_why, os_source, os_age_ms, page, page_why, pages_running, effective, holder, why}`; `page` is one of
`running`, `starting`, `stale`, `stopped`, `none`; `holder` is `this light lab page`, `another app`, `unknown` or `nobody`.

**What is refused when the state is not idle** (HTTP 409, `refused: true`, `blackout: true`, a plain-words `error`, the
`stream` view; nothing is sent to the helper; logged as kind `blackout`): `/api/status`, `cold-on-dim`, `cold-on-bright`,
`cold-pwm`, `cold-bright`, `warm-on-dim`, `warm-on-bright`, `warm-on`, `warm-bright`, `warm-pwm`, `warm-off`, `off`,
`duty` (all three write methods), `ramp`, `sample`,
`/api/sim/button-cycle`, `/api/apply`. **Always forwarded:** `/api/stop` (it must be able to interrupt a ramp; the
helper's gate keeps its own status read off the camera). Not blocked because they do no device access: `/api/info`,
`/api/state`, `/api/progress`, `/api/note`, `/api/event`, `/api/stream`, `/api/restart-helper` (the helper only opens
the IOKit plug-in at startup and, with video running, reads nothing), `/api/sim/replug`, `/api/sim/os-stream`.

**Last known registers.** `GET /api/state` never makes the helper read. It returns the last registers any helper line
carried, `regs`, with `regs_ts` (when the helper read them) and `regs_age_ms` (growing), plus `mode`, `duty`, `block`,
`can`. A blocked `/api/status` returns the same fields in its 409 body. The page shows them as "last known values, read
2 min 10 s ago".

**Page reports and the starting lease.** `POST /api/stream` `{page, state, reason, settings}` with state `running`,
`stopped` or `starting`:

- The page asks for `starting` **before** it calls `getUserMedia` and waits for the OK. It is refused with 409
  (`retry: true`, `reason: command-in-flight` or `apply-in-progress`) while a device-touching command or an apply is in
  flight; the page then sends `stop` (interrupts a ramp) and retries for up to 12 s. Accepted: a lease that holds the
  effective state at not-idle (so the server starts no command traffic) and expires after 15 s without a `running` or
  `stopped` report. The page then reports `running` before it opens the camera, heartbeats every 3 s, and reports
  `stopped` when the tracks are stopped. `sendBeacon` is used on visibility changes and page hide.
- Entries silent for more than 120 s are dropped (logged).

**Apply light change (`POST /api/apply`).** `{"cmds": [["cold-on-dim", 30]], "wait_ms": 8000}`; 1 to 4 commands from
`cold-on-dim N`, `cold-on-bright`, `cold-bright`, `cold-pwm`, `warm-on-dim N`, `warm-on-bright`, `warm-bright`,
`warm-pwm`, `warm-on`, `warm-off`, `off`; `wait_ms` 0..20000 (default
8000). The page has already stopped its video and reported `stopped`. The server waits until the effective state is
idle (bounded by `wait_ms`), refuses page `starting` leases while it runs, sends the commands in order and stops at the
first one that is not ok. Answer: `{ok, waited_ms, results: [helper responses], stream}`. If the camera is still in use
after `wait_ms` (another app?): 409, `results: []`, nothing sent. If the video starts during the apply, the helper's gate
refuses or aborts the next command and the result says so (`refused` / `stream_abort`).

**What the page does while video runs.**

- Every light control is disabled (buttons, slider, number box, nudges, write method, ramp, sampler, Refresh, sim button
  cycle), with a box in plain words naming who holds the camera (this page / another app / a light lab page / unknown)
  and why: the camera has hung twice when it was sent light requests during video. The Stop button of the ramp stays
  enabled. The controls come back by themselves when the camera is idle.
- The register panel shows the **last known** values with their age ("read 2 min 10 s ago"); it never reads while
  streaming. When the camera becomes idle again (and has settled, 2 s) the page sends `after-video` once.
- The live slider and ramp work only with video off.
- **Apply light change** (Video box, shown while this page's own video is on): choose off / cold on, dim at duty N / cold
  on, bright / warm on, dim at duty N / warm on, bright; the checkbox "restart video afterwards" is unticked by default (whether the light survives a video
  start/stop is not known yet). Steps shown live: stop the video, tell the server it is stopped, wait for the camera to
  go idle and send, result, restart (only if ticked and the apply was ok). If another app holds the camera, the apply
  sends nothing and says so. The video is never restarted after a failure. The targets are exactly the ones that work
  from OFF (cold on dim N, cold on bright, warm on dim N, warm on bright, off), because by the firmware decode the camera normally switches
  the light off itself when video stops (medium confidence). The apply flow does not use the pre-stop `can` entries
  (stale); the helper decides, and an "already ..." no-op answers ok with no writes. For the normal buttons (fresh state)
  a command whose `can` entry starts with "already" stays disabled, so a second click cannot reach the device. After a
  video stop the register readout is labelled "read before the video stopped; the camera normally switches the light
  off when video stops" until the next fresh read. Stream start does not touch the light; by the firmware decode a
  light set between stop and restart should survive the restart, but any later stop turns it off (unverified on the
  device).
- Starting the video does not read the registers (nothing may be sent). Stopping it triggers one `after-video` read when
  the server says the camera is idle again (after the 2 s settle).
- Confirmed on the device 2026-12-07 18:26-18:28 (round 13): a software-lit light (cold PWM, duty 30) stayed on through
  another app's stream start, the firmware switched it off at the stream stop, and the helper sent nothing during the
  stream.

**Honest limits.**

- A second window of a few microseconds exists between the helper's gate query and the request itself, and whether
  CoreMediaIO's flag rises before macOS starts the USB stream is not verified on the real device.
- The helper checks the IORegistry first (the VideoStreaming interface's `bAlternateSetting`; non-zero = streaming, and
  then CoreMediaIO is not asked at all). Watching another app's streams with `ioreg` (host-side only) showed it
  reading 11 while streaming and 0 when idle, following every start and stop within 0.1 s. It is a stricter-only extra
  signal: during a stream's start-up it still reads 0, so CoreMediaIO decides "idle". Every new process that queries
  CoreMediaIO makes macOS send the camera a burst of standard Camera-Terminal GET_CUR requests (its client-connect
  routine), which is why only the long-lived helper and one watcher per server connect, once each.
- Another app that starts video during one of our commands can still be caught mid-command; the helper's per-request gate
  then stops the command at the next request and answers `stream_abort`.
- Nothing in the page (rendering, `getUserMedia`, stopping and restarting tracks, the apply flow's timing) has been run in
  a browser this round; only the server and helper have been exercised, in simulation.

## Simulation: the OS stream state and fault injection

With `--sim` the server owns a stream file (`LIGHTLAB_SIM_STREAM`, created in the temp directory unless set; content `idle`,
`running` or `error`). It reads `running` if another app is simulated (`POST /api/sim/os-stream {"state":"running"}`) or
the page's own stream is running per its reports (applied about 300 ms after the report, to mimic the OS); `error`
makes the query fail (effective `unknown`). Both the serve helper and the OS watcher read it. The server also passes
`LIGHTLAB_SIM_AUDIT` (if set) to both: the emulated device then appends one line per request it receives, with the
stream state read directly from the file at that moment; any line with a state other than `idle` is a violation. The
page's "Simulation only" box has buttons for another app's video (running / idle / query error).

Other simulated faults (the server passes its environment to the helper): `LIGHTLAB_SIM_COLD_BOOT=1`,
`LIGHTLAB_SIM_FAIL_AT=N`, `LIGHTLAB_SIM_HANG_ON=<reg>:<val>[:<k>]` (e.g. `2050:04`: after that SET, k more requests
answer, then all fail), `LIGHTLAB_SIM_SLOW_ON=<reg>:<val>:<ms>`, `LIGHTLAB_SIM_SLOW_AT=<N>:<ms>`,
`LIGHTLAB_SIM_DEVICE=<file>` (persistent device: first line `hung`, `cold-boot`, or `ok` plus register lines),
`LIGHTLAB_SIM_DROP_WRITES=2c80`, and `LIGHTLAB_SIM_STREAM_AT=<k>:<state>[,...]` (flip the stream file just before the
gate check of request k; see protocol.md).

Sim-only endpoints (404 without `--sim`), also as small buttons on the page:

- `POST /api/sim/button-cycle`: the helper command `sim-button-cycle` (the user tapping the button through a full cycle
  to off; initialises the PWM block; needs mode off). Blocked like every device command while video runs.
- `POST /api/sim/replug`: 409 while the helper runs, otherwise writes `cold-boot` to the sim device file. Then Reconnect
  comes up with `block: cold-boot`. (While the sim device file says `hung`, Reconnect fails until a replug.)
- `POST /api/sim/os-stream {"state": "idle"|"running"|"error"}`: another app's video (see above).

## Duty range 1..98 (and why)

Duty values are 1..98 (0x01..0x62) everywhere: slider, number box, Cold on (dim), duty writes, ramp from/to (ramp step
1..97). 99 (0x63) equals the period register 0x2c84; the firmware never writes it (it clamps to 98), and measured at
99 the PWM output is high only about 45% of the time with a slow irregular component, while 97 and 98 are high about
98%. The server answers 400 for 99 and the helper refuses it. 98 is the top of the PWM range; 100% is **Bright mode**.

## Target duty: when the slider writes live

The slider, number box and nudges hold a **target duty**:

- In PWM mode (`cold-pwm`), with the camera idle, a change is written live with the chosen write method: at most one
  request in flight, at most one per 100 ms, the latest value wins (intermediate values are dropped).
- In any other state nothing is written; the value is only what **Cold on (dim)** will switch the light on at. Cold on
  (dim) is the only command that writes the duty while the PWM is not running (it is the first step of the firmware's
  own switch-on sequence).
- The duty commands (plain, checked, bracketed) and **Ramp** need PWM mode (cold or warm; they act on the channel that is
  in PWM mode, named in the slider's label); `ramp` does not switch the light on itself. A
  plain duty write re-reads the mode registers first (about 80 ms in total), then does a guarded write.
- While video runs none of this is available (see the blackout); use **Apply light change**.

## Camera hang, slow requests, Reconnect

- Round 13 (protocol lightlab-4): a single control request that **completes** but takes longer than `watchdog_ms`
  (default 200; env `LIGHTLAB_WATCHDOG_MS`, 20..1400) is a **slow** request, not a failure: the command stops there
  (response `ok: false`, `slow_abort: true`, `error` "slow: ...", a `slow` object with step, request, ms, limit), nothing
  more is sent in it, no off attempt, the helper keeps running, and the next command waits 1 s. The page shows a note
  ("stopped early, the camera answered slowly ...; the helper is still running"), not the stopped-helper panel. A
  request that fails, or does not complete within the USB timeout (1500 ms, the hard limit), is a USB error as before.
  (Until round 12 a slow request stopped the helper with reason `watchdog`, exit 13; that false trip on 2026-12-07
  18:27:48 is why this changed.)
- After a USB error (reason `usb-error`, exit code 10) every response and exit line names the failing step and request,
  e.g. `cold-on-bright: status read after the command (read 0x2c9a, 20 of 22)`. A closed stream gate is **not** a USB
  failure: no failure off, no exit, the helper keeps serving.
- When the helper is not running the page shows a state panel instead of dead buttons, with text by exit reason
  (`usb-error`: unplug and replug the camera, then Reconnect; `watchdog` (old helper builds only): the request completed,
  the camera is most likely fine, Reconnect, replug only if that fails; `no-device`, `busy`, `eof`/`quit`/`signal`,
  crash without an exit line;
  and, new in round 12, **exit code 11 / `light_left_as_is`: "video was running at shutdown, light left as is"**: the
  helper sent nothing, switched nothing off and restored nothing). The panel's single **Reconnect** button calls `POST
  /api/restart-helper`, then re-reads the status if the camera is idle; a failed reconnect keeps the panel with the new
  error. Nothing restarts automatically. `restart-helper` is refused (409) while the helper runs.
- **Started while video runs.** The helper's `ready` then has `init: false`, `regs: null`, every `can` entry says
  `stream: ...`, and the light state is not read ("light state not read: video running or unknown"); the first command
  after the camera is idle does the startup reads.
- **Cold-boot notice.** If the camera was power-cycled the light controller block reads all zero (`block: "cold-boot"`)
  and every switch-on is refused. The page shows: "Camera was power-cycled ... Tap the ring-light button through one full
  cycle back to off, then press Refresh." The page has no button for the software alternative yet: stop the
  server and run `gusgu light init-blocks` (confirmed on the camera under Linux), or send `init-blocks` with
  `drive.py`. `block: "other"` shows a short warning with the button advice.
- Buttons are enabled only when the helper runs, the camera is idle and its `can` table says the command would act now.
  A disabled button shows the reason as a tooltip and in a line under the buttons. The `can` table is from the last
  status or command response; the page does not poll the helper, so press Refresh after using the physical button.

## Logs

One JSONL file per server run: `lightlab/logs/lightlab-YYYYMMDD-HHMMSS.jsonl` (`-sim` before `.jsonl` in sim
mode), flushed per entry. Kinds: `server`, `request` (the command line sent), `response` (full helper JSON),
`progress`, `note`, `event` (page events such as stream start/stop), `stream` (page stream reports, except heartbeats
that change nothing), `os-stream` (OS watcher state changes, restarts), `blackout` (refusals), `apply`, `sim-stream`,
`helper-stderr`, `helper-exit`. **Every entry has a `stream` field** `{os, page, effective}` (the state at write time).
The path is shown on the page. The page's log panel has a "Copy log" button and a note field (notes go to the log file
too).

## Controls

- **Video**: camera and resolution pickers, explicit Start/Stop stream, the camera's effective state with the OS and page
  views, and the Apply light change box (while this page's video is on).
- **Cold on (dim)**: cold PWM on at the target duty. **Cold on bright**: full brightness. **PWM mode / Bright mode**:
  switch between the two while the cold channel stays on. **Off**: everything off, back to rest.
- **Target duty** slider (1..98, shown decimal and hex), number box and -5/-1/+1/+5 nudges, **Write method**: plain
  (fast, `duty`), checked (`duty-checked`), bracketed (`duty-bracketed`). See "Target duty" above.
- **Warm** (round 14, lightlab-5), same as cold: **Warm on (dim)** at the target duty, **Warm on bright**, **Warm PWM
  mode / Warm bright mode**, **Warm off** (warm switch off; mode and duty are left). One shared duty slider, nudges,
  write method and ramp; they act on the channel in PWM mode (label "Target duty (cold|warm)"). Switching channel turns
  the other one off first. The top bar shows mode, channel and a cold and a warm block (mode, duty).
- **Ramp**: from, to (1..98), duration in ms, step size (1..97); needs PWM mode. Start / Stop. Progress is polled every
  200 ms. Any other command also interrupts a ramp; the light stays at the last duty written. Starting video while a
  ramp runs sends a stop first.
- **Registers**: values as hex, yellow = changed since the previous read, orange = differs from the resting value,
  grey = read-only extras, with the age of the last read. After a plain `duty` only some registers are refreshed (the rest
  are shown as from the last full read). **Refresh** reads the status (and interrupts a running ramp).
- **Timing**: `dur_ms`, request statistics (count, slowest request) and the per-write table of the last command.
- **PWM output (read-only)**: samples 0x2c8d (n GETs, ~4.5 ms each, no writes). Bit 3 is the cold PWM output
  (measured 2026-12-07: share of samples high = duty/100 for duty 1..98, constant 1 when PWM is off). If the share
  matches the duty at a value where the light looks off, the PWM is running and the dropout is in the LED driver.

## What may be written

Only these, by the helper, with an interlock so both channels are never on at once:

- 0x2050 bit 2 (cold switch)
- 0x204c bit 2 (warm switch)
- 0x2c83 00 <-> 03
- 0x2c80 00 <-> 01
- 0x2c8a duty 1..98
- warm (round 14): 0x2c93 00 <-> 03, 0x2c90 00 <-> 01, 0x2c9a duty 1..98 (15 table rows in all; 0x204c bit 3 is hardware
  status and never written)

The server never takes a register address or raw command text from the page; it builds each helper line from a fixed
command name and validated integers. The write table grew in round 14 (warm dimming, see protocol.md).

## On exit

Ctrl-C or SIGTERM: the server sends `quit` to the helper (waits 5 s, then SIGTERM, 3 s, then SIGKILL) and stops the OS
watcher. With the camera idle the helper (after the 2 s settle, if a stream just stopped) switches the light off and
restores the selector. **With video running (or
unknown) it sends nothing**: the exit line has `light_left_as_is: true`, `off_skipped: "stream: ..."` and the exit code
is 11. The exit line is printed and logged. If the server dies hard, the helper sees EOF on stdin and does the same.

## Protocol and helper

See [protocol.md](protocol.md). The helper is `build/gusgu` (`make` in the repository root).

- `gusgu serve [--sim]`: the helper. `gusgu status [--sim] --json`: one JSON line with the light registers.
  `gusgu stream-state [--sim]` and `gusgu stream-watch [--sim] [ms]` only ask the OS and open no device.
- Device access on macOS is IOKit `ControlRequestTO` on the unopened VideoControl interface: no sudo, no seize, macOS
  keeps the camera and video keeps working. On Linux it is uvcvideo's `UVCIOC_CTRL_QUERY`.
- Writes: one function and one table (`src/policy.c`: register, allowed value before, allowed value written,
  interlock flag, name). No request is built for anything not in the table.
- Device lock: one controlling process per host (see the main README). A second `serve` exits at once with reason
  `busy`; `status` waits up to 10 s.
- Scripted sessions without the web server: `drive.py` (see its header). Without `--sim` it drives the real camera.

## What is unverified

- Everything in a browser: rendering, `getUserMedia`, stopping and restarting tracks, the apply flow's timing and
  step display, the 1 s state poll, the round-13 "settling" box and slow-request note. Only the page's script has been
  syntax-checked.
- On the real device: how early the CoreMediaIO flag rises relative to the USB stream start, that the blackout removes
  the hangs (no hang since it went in), and (round 13) whether 2 s of settle is always enough after a stream stop
  (seen: 420 ms at 0.54 s, 26 ms at 0.86 s), the helper's own 100 ms polling in serve, and `after-video`'s writes.
  Confirmed in round 13 (18:26-18:28): another app's stream start does not turn a software-lit light off, the stop
  does, and the helper sent nothing during the stream.
