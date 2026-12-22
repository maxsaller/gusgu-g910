# lightlab protocol (`gusgu serve`)

The line protocol between `gusgu serve` and anything that drives it (lightlab/server.py, or your own controller).
Version string: **`lightlab-5`**. server.py refuses a helper that reports another version.

History: the protocol was developed on a macOS-only prototype helper (`iokit_uvc`, one C file on IOKit, not part of this
repository) and then ported into libgusgu; `gusgu serve` is that port. Where this document says "the helper" it means
the process speaking the protocol, today `build/gusgu`. Function names such as `dev_request()`, `gate_open()` and
`precheck()` are the prototype's; the same code lives in src/core.c and src/light_state.c. The environment variables
are accepted with either prefix: `GUSGU_SIM_*` / `GUSGU_SLOW_LIMIT_MS` / `GUSGU_LOCK`, or the legacy `LIGHTLAB_*`
names used below. The sections are in reverse order of protocol version; a newer section wins where they differ.

## init-blocks (added with libgusgu)
`init-blocks` (no arguments) is the software replacement for the button cycle after a power cycle. It acts only on
the pristine power-up state (block `cold-boot`, both switches off, 0x20ff = 04): it writes 0x2c81 00->04, 0x2c84
00->63, 0x2c8a 00->42, 0x2c05 00->01, 0x2c91 00->04, 0x2c94 00->63, 0x2c9a 00->42 in that order, reads each back, and
then requires the state to read as rest with both blocks `button`. Already initialised: ok, nothing written. Anything
else: refused, nothing written. These seven rows are in the write table (22 rows in total) and are accepted only
inside this command.

## Round 14 (lightlab-5) in short: warm-channel dimming
Warm dimming is first-class and always built (`LIGHTLAB_WARM_DIMMING` is gone; `info.warm_dimming` is true). Everything
else is as in lightlab-4. In short:
- **Commands**: `warm-on-dim <1..98>`, `warm-on-bright` (alias `warm-on`; `cmd` echoes the name sent), `warm-bright`,
  `warm-pwm`, `warm-off` (now: 0x204c bit 2 clear, then 0x2c90 01->00 if set). `duty`, `duty-checked`, `duty-bracketed`
  and `ramp` act on the channel that is in PWM mode (cold-pwm: 0x2c8a / 0x2c80; warm-pwm: 0x2c9a / 0x2c90) and are
  refused unless cold-pwm or warm-pwm. `cold-on-dim` / `cold-on-bright` from any warm mode, and `warm-on-*` from any cold
  mode, run the full `off` first (interlock unchanged: never both channels on).
- **Write table: 15 rows on 7 registers** (was 10 on 4). New: warm PWM mode 0x2c93 00<->03, warm PWM enable 0x2c90
  00<->01, warm duty 0x2c9a 01..62 -> 01..62 (pinned). Existing: cold switch 0x2050 00<->04; warm switch 0x204c 00->04,
  04->00, 0c->08; cold 0x2c83 00<->03, 0x2c80 00<->01, 0x2c8a 01..62 -> 01..62. 0x204c bit 3 is hardware status and never
  set deliberately; every guarded pre-read and read-back on 0x204c ignores it.
- **Order**: `warm-on-dim` from off: [0x2c9a duty if different], [0x2c93 00->03 unless 03], 0x204c 00->04 (read-back 0c
  accepted), 0x2c90 00->01. From warm-bright: duty, 0x2c93, 0x2c90. From warm-pwm: duty write only. `warm-on-bright`
  from off: [0x2c93 03->00 if needed], 0x204c 00->04; from warm-pwm: 0x2c90 01->00, 0x2c93 03->00. `warm-bright`
  (from warm-pwm): 0x2c90 01->00, 0x2c93 03->00. `warm-pwm` (from warm-bright): 0x2c93 00->03, 0x2c90 00->01.
  `off`: warm switch, warm enable, warm mode 03->00, warm duty -> 0x42; then the cold ones (each only if needed; stops
  at the first failure).
- **Refusals** (`warm-on-dim`): cold-boot; warm block not as the button leaves it (0x2c91 04, 0x2c92 00, 0x2c94 63,
  0x2c95-99 00, 0x2c9b/9c 00) or clock (0x2c05 01, 0x20ff 0e/0f); 0x2040 not 00; 0x2c9a outside 01..62; off state not as
  expected; any other mode ("send off first").
- **Fields**: `mode` now `off, cold-pwm, cold-bright, cold-other, warm-pwm, warm-bright (was warm), warm-other, both-on,
  unknown`. New `channel`: `off|cold|warm|both` (null when unknown). `duty` is the duty of the channel that is on (0x2c9a
  when `channel` is warm, else 0x2c8a). New `blocks`: `{"cold":{"mode":"off|pwm|bright|other","duty":n,"block":
  "button|cold-boot|other"},"warm":{same}}`. `block` is `cold-boot` if the cold block + 0x2c05 read the power-up state,
  `button` if both blocks and the clock are as the button leaves them, else `other`.
- **`can` keys, in order**: cold-on-dim, cold-on-bright, cold-bright, cold-pwm, warm-on-dim, warm-on-bright, warm-on,
  warm-bright, warm-pwm, duty, duty-checked, duty-bracketed, ramp, warm-off, off. The `duty` fast path re-reads 204c, 2050,
  2c80, 2c83, 2c8a, 2c90, 2c93, 2c9a.
- **`after-video`**: leftovers accepted are 0x2c83 = 03, 0x2c8a (01..62), 0x2c93 = 03, 0x2c9a (01..62); written back to
  rest (cold first, then warm). Anything else differing from rest: read only.
- **`info`**: `version` "lightlab-5", `table` 15 rows, `status_regs` adds 2c91 2c92 2c94..2c99 2c9b 2c9c, `rest` adds
  `"2c9a":66`.
- **Sim**: `LIGHTLAB_SIM_FW_STOP=1` also clears 0x2c90 bit 0 (0x2c93 and 0x2c9a stay, like 0x2c83 / 0x2c8a). New
  `LIGHTLAB_SIM_W3_TOGGLE=1`: while 0x204c bit 2 and 0x2c90 bit 0 are set, reads of 0x204c return bit 3 alternating per
  request (emulates a PWM pin level).
- **Server**: new endpoints `POST /api/warm-on-dim {"duty":1..98}`, `/api/warm-on-bright`, `/api/warm-bright`,
  `/api/warm-pwm` (plus the existing `/api/warm-on`, `/api/warm-off`), gated exactly like the cold ones; `/api/apply`
  accepts the same names.
(The sections below still describe lightlab-4 wording in places; where they differ, this section wins.)

## Round 13 (lightlab-4) in short
Why: on 2026-12-07 at 18:27:48 the first request 0.54 s after another app's stream stopped (SET_CUR XU4 sel 2 =
0x2050) took 420 ms but **completed**. The 200 ms watchdog treated it as a hang: failure off, exit "watchdog", selector 2
not restored . The camera was fine; its firmware was running its
stream-stop routine (light off). Three changes, everything else as in lightlab-3:
1. **Post-stream settle** (`STREAM_SETTLE_MS` = 2000 in iokit_uvc.c, "camera settling after video"): nothing is sent
   until the camera has been idle that long. The clock is the helper's own: its first observation of idle after it saw
   the stream not idle, and, at process start (the OS signal has no history), its first observation at all, so every
   helper process waits a full settle period before its first request. serve polls the OS every 100 ms between
   commands and between ramp/sample steps so that it sees streams that come and go while it waits for input. The gate
   treats "idle for less than the settle period" as closed (a refusal, never a failure). Before the first request of
   a command, the startup init, the shutdown off, and a one-shot `status` the helper **waits** out what
   is left (`settle_wait_ms` in the response); if the stream comes back meanwhile, the command is refused as usual.
   The server mirrors it with its own clock (effective state `settling`, see server.py `settle_s`).
2. **Slow vs failed requests.** A request that fails (IOReturn != 0, including the USB timeout of 1500 ms, the hard
   limit) is handled as before: failure off, exit `usb-error` (10). A request that **completes** but took longer than
   the slow limit (`watchdog_ms`, still 200 ms, `LIGHTLAB_WATCHDOG_MS`) is not a hang: its answer is kept, stderr gets a
   `SLOW:` line, the gate closes for the rest of that command (nothing more is sent in it: no failure off, no exit,
   the light is left as is, `regs` are last known), and the next command waits `slow_backoff_ms` (1000) from the slow
   request before its first request. Exit reason `watchdog` / code 13 are no longer produced.
3. **`after-video`**: the read once the camera has settled after its video stopped (the page sends it). The firmware
   switches the light off at every stream stop (0x2050 bit 2, 0x2c80 bit 0, 0x204c bit 2 cleared) but leaves 0x2c83
   and the duty. If the helper saw video since its last `after-video`, the light is now off, and the cold block differs
   from rest only in 0x2c83 = 03 and/or 0x2c8a (01..62, not 42), it writes 0x2c83 03->00 and 0x2c8a -> 0x42 (approved
   rows, guarded path, logged like any write) and reads the status again. Otherwise it only reads.
Plus: selector 2 is restored on every exit path that may still send (normal end after the settle; the usb-error path
when its failure off completed; a one-shot `status` stopped by a slow request, after the pause).

## The policy: stream blackout (new in lightlab-3)
**No camera request of any kind (XU3 or XU4, IN or OUT, and the standard PU/CT requests) is sent
while the camera's video stream is running anywhere on the host, or while that is unknown.** Why: the camera hung twice
(all USB endpoints silent until replug), both times inside one of our XU4 "register address select" requests (SET_CUR
XU4 selector 2) during a running video stream; about 1 % per address select while streaming, zero failures in ~44,000
address selects without a stream (docs/stream-hang.md, "Outcome" and section B). The policy is one compile-time
constant (`STREAM_BLACKOUT` in iokit_uvc.c) with no environment or runtime switch.

### The gate
`dev_request()` is the single function through which every request passes (`req()`, `set_pu_brightness()`,
`xu4_set_addr_sel()` and `light_write()` all end there; it holds the only call to the IOKit transport and, under --sim,
to the emulated device). Before **every** request it asks the stream backend (`gate_open()` -> `stream_check()`) and
sends the request only if the answer is `idle`. Otherwise it returns the private code `IORETURN_STREAM_GATE`
(0xe3ff0002, not an IOKit value, like the watchdog's 0xe3ff0001) without sending anything. A closed gate is **not a USB
failure**: no failure off, no exit, `fail` is not set, the helper keeps serving. The gate's query happens outside the
slow limit's timed region (only the request itself is timed). The request counter `req.n` counts requests actually sent.
Since lightlab-4 the gate is also closed while the camera is settling after video (message `stream: camera settling
after video (idle for N ms of 2000 ms)`) and for the rest of a command after a slow request (`slow: ...`).

### Stream state sources
- Real (macOS): `the prototype stream_state_macos.c`. **Registry first, on every query**: the IOUSBHostInterface node with
  bInterfaceNumber 1 (the VideoStreaming interface) of the camera (matched by vendor/product and, when known, the
  device's locationID); property `bAlternateSetting` read with `IORegistryEntryCreateCFProperty` only (no plug-in, no
  device interface, no USB). Non-zero -> `running`, `source:"ioreg"`, `why:"ioreg: interface 1 bAlternateSetting=N"`, and
  **CoreMediaIO is not touched** (the one place CMIO is first used is `cmio_query()`, reached only after a registry
  reading of 0 or an unreadable/missing node; nothing at process start or in `stream_backend_init()` calls CMIO). Zero
  or unreadable -> CoreMediaIO decides: `kCMIODevicePropertyDeviceIsRunningSomewhere` ('gone') of the CMIO device whose
  DeviceUID is `0x%x%04x%04x` (locationID, vid, pid; for example `0x1200001bcf2cb4`), else whose ModelUID
  contains `VendorID_7119 ProductID_11444`; `source:"ioreg+cmio"`. Any error, no match, more than one match, an
  unexpected value -> `unknown` (fail closed, treated like running). Apple's header (CMIOHardwareDevice.h, ~line 398):
  "A UInt32 where 1 means that the CMIODevice is running in at least one process on the system and 0 means that it isn't
  running at all." Linux backend: not built; a comment in stream_state.h (sysfs `bAlternateSetting` of interface 1;
  UVCIOC_CTRL_QUERY replaces ControlRequestTO).
- Sim (`--sim`): the file named by `LIGHTLAB_SIM_STREAM` (see "Simulation"). The sim never touches CoreMediaIO or the registry.

### Real-device status of the stream check (what is and is not known)
- **Observed once, 2026-12-07 18:03:58.976 (one `stream-state` run, before the registry-first design):**
  the unified log of UVCAssistant shows our process connecting as a CoreMediaIO extension
  client (`activating connection ...`, `UVCExtensionProvider: clientConnect`), then ~24 lines at .976-.977
  `UVCDeviceControl:[CT_AE_PRIORITY_CONTROL | CT_ZOOM_ABSOLUTE | CT_ROLL_ABSOLUTE | CT_PANTILT_ABSOLUTE/RELATIVE |
  CT_IRIS_RELATIVE | CT_FOCUS_RELATIVE | CT_EXPOSURE_TIME_RELATIVE | CT_ROLL_RELATIVE] Device doesn't support GET_CUR`, i.e.
  **macOS sending Camera-Terminal GET_CUR requests to the camera on every new CMIO client connection**, and
  `clientDisconnect` at .980 when the process exited. No XU3/XU4 lines, no `Start Stream`. Nothing in the log was specific
  to the `gone` property query itself; only the connect (and its CT reads) and the disconnect were logged. The query
  returned `idle`, `cmio: DeviceIsRunningSomewhere=0 (matched by DeviceUID)`, `query_ms` 17.2 (the first call of a process,
  including the connect).
- Consequences: (1) a one-shot `stream-state` run is **not** traffic-free at the USB level: it costs one CMIO connect (CT
  GET_CUR burst by macOS) per run. (2) `stream-watch` and `serve` connect once per process and then query in-process;
  that is why the server must keep ONE long-lived `stream-watch` and never spawn a process per query. (3) The registry-first design exists so
  that a process that sees a stream in the registry never connects to CMIO at all.
- **Verified on the real device (host-side reads only, 2026-12-07, while a camera app
  started and stopped its stream): the registry signal tracks real streams.** IOUSBHostInterface@1 `bAlternateSetting` read 11 while streaming
  (720p/1080p MJPEG; `bNumEndpoints` 0 -> 1 too) and 0 when idle, back to 0 between sessions every time. Against
  UVCAssistant's `startStreamForClientID` / `[stop stream]` log lines, a 10 Hz `ioreg` poll saw every one of 9
  transitions within one sample: starts after 77-100 ms, stops after 0-90 ms. It stays a stricter-only signal: during a stream's
  start-up (client connect, probe/commit) the alternate setting is still 0, so CMIO remains the authority for idle.
- Not verified on the real device: the helper's own registry code path (it has only been build-checked; the
  observation above used `ioreg`); whether CMIO's flag rises before macOS starts the USB stream
  (a window of unknown size at stream start); the `running` branch of the CMIO query (no stream was allowed); the real
  per-query latency after the first call. Successful control transfers are not logged by macOS, so a clean log is
  supporting evidence, not proof of "no USB traffic".
- Residual windows (stated, not modelled): the microseconds between the gate's query and the request; a stream that
  starts in that window cannot be seen.

## Process
- Start: `<bin> serve` (real device) or `<bin> serve --sim` (no device access at all: registers are emulated in memory,
  same parser, same checks, ~3.8 ms per emulated request).
- One-shot read: `<bin> status [--sim]` prints one JSON line (`"event":"status"`, regs/mode/rest/duty/block/can,
  `device`, `stream`, `req`, `sel2_restored`). Read-only. Stream not idle: one line with `read_ok:false`, `refused:true`,
  `error:"stream: ..."` and exit 4, before the lock and the open.
- stdin: one command per line (ASCII, at most 200 characters, `\n`-terminated).
- stdout: one JSON object per line (no pretty-printing). Flushed after every line. **Every line** (`ready`, responses,
  `progress`, `exit`) carries `"stream":{"state":"idle|running|unknown","source":"ioreg|ioreg+cmio|sim|none","why":"...",
  "checked":"HH:MM:SS.mmm","settle_left_ms":N|null}`: the latest stream check (`settle_left_ms`: null while not idle,
  else what is left of the post-stream settle period, 0 = settled; lightlab-4).
- stderr: free-text diagnostics (one line per USB write, every failed request, watchdog trips, stream state changes, sim notes). Log it.
- The helper opens the device once at start and keeps it. No sudo, no seize; macOS keeps the camera.
- Device lock: before opening the device the helper takes an exclusive lock on `~/Library/Caches/gusgu-g910-xu4.lock`
  (`LIGHTLAB_LOCK` overrides); if another process holds it, it prints an `exit` line with reason `busy` and exits 9
  without touching the device. `status` waits up to 10 s for it. (Not taken in --sim. Not taken by the stream modes.)
- Environment: `LIGHTLAB_WATCHDOG_MS` = slow-request limit in ms, 20..1400 (default 200); anything else makes the
  helper refuse to start (exit 1). `LIGHTLAB_SIM_*`: see "Simulation" below (ignored without --sim).

### Startup (`ready`)
The helper opens the device (IOKit plug-in only; no request), then checks the stream.
- **Idle**: (lightlab-4) it first waits a full settle period (`settle_wait_ms` ~2000 in `ready`; the process has no
  history), then as before: GET_LEN check of XU4 selectors 2/3/14/22, selector-2 save, full status read; `ready` has
  `"init":true`. `ready` also carries `settle_ms` (2000) and `slow_backoff_ms` (1000). A slow request during this init
  defers it like a closed gate (`init:false`, `msg` says so); the first command does it after the pause.
- **Not idle (running or unknown)**: **nothing at all is sent** (no GET_LEN check, no selector-2 read, no status).
  `ready` has `"init":false,"sel2_orig":null,"regs":null,"regs_full":false,"mode":"unknown","rest":false,"duty":null,
  "block":"unknown"`, every `can` entry = `"stream: <why>"`, `"msg":"light state not read: video running or unknown"`.
  The first later command that finds the gate open does the **deferred init** first (GET_LEN check, selector-2 save, full
  status read) and its response has `"init":true`. (`init` is on every response and on `exit`.) A gate closure during
  the startup init is not an error either: the startup is simply deferred.

### Shutdown
On `quit`, EOF on stdin, SIGINT, SIGTERM or SIGHUP the helper first waits out any settle period / slow-request pause
(lightlab-4), then checks the stream.
- **Idle**: switches the light off (same as `off`; not subject to the slow limit), restores XU4 selector 2 to 0x2000, prints
  one `exit` line, exits 0. If the driving process dies, the helper sees EOF and does the same.
- **Not idle**: no off, no selector-2 restore, nothing sent. The `exit` line has `"off_ok":null,"sel2_restored":null,
  "light_left_as_is":true,"off_skipped":"stream: <why>"`; **exit code 11**. If the gate closes in the middle of the
  shutdown: it stops there, same fields (`writes` lists what was already written; `off_skipped` says "off stopped"); if
  only the final status read / restore are cut off after a completed off: `off_ok:true`, `sel2_restored:null`,
  `light_left_as_is:false`. Exit 11 either way. (`quit` as a command: its response says "quitting; light left as is
  (stream: ...)" and carries no writes in that case.)
- The failure off (after a usb-error / watchdog) goes through the same gate: see Failure policy.

## Request line
`<id> <command> [args...]`
- `id`: decimal integer 1..2147483647, chosen by the client, echoed in the response. (A line without a numeric first
  token is accepted with id 0, for manual testing.)
- Arguments are decimal integers. **Duty values are 1..98** (register values 0x01..0x62). 99 (0x63) equals the period
  register: the PWM output is then high only ~45-48 % with a slow irregular component, visibly darker than 98
  (seen on the light, 2026-12-07); the firmware itself clamps to 0x62. 100 % is bright mode (`cold-on-bright`).

| Command | Args | Needs | What it does |
|---|---|---|---|
| `status` | - | - | Reads the light registers. No writes. |
| `info` | - | - | Version, sim flag, limits, watchdog, the write table, the `can` command list, `stream_policy`, `stream_backend`. **No device access** (works while video runs). |
| `cold-on-dim` | `<duty>` | off, cold-bright, cold-pwm or warm | Cold PWM at duty. **The only command that writes the duty while the PWM is not running**: it writes 0x2c8a first, as the firmware's own switch-on does, so the light comes on at exactly that duty. From off: duty, 0x2c83 00->03 (skipped if 03), 0x2050 00->04, 0x2c80 00->01. From cold-bright: duty, 0x2c83 00->03, 0x2c80 00->01. From cold-pwm: duty write only. From warm: full `off` first. A failure after the duty write runs the failure off, which puts 0x2c8a back to 0x42. |
| `cold-on-bright` | - | off, cold-pwm or warm | Cold full brightness. From off: [0x2c83 03->00 if needed], 0x2050 00->04. From cold-pwm: 0x2c80 01->00, 0x2c83 03->00. From warm: off first. |
| `cold-bright` | - | cold-pwm | 0x2c80 01->00, 0x2c83 03->00 (switch stays on). |
| `cold-pwm` | - | cold-bright | 0x2c83 00->03, 0x2c80 00->01 at the current duty. |
| `duty` | `<n>` | cold-pwm | Live duty change. Re-reads 0x204c, 0x2050, 0x2c80, 0x2c83 and 0x2c8a, refuses unless cold-pwm, then one guarded write of 0x2c8a. About 16 requests (~80 ms on the device). Partial `regs`, `regs_full: false`. |
| `duty-checked` | `<n>` | cold-pwm | Full status read, guarded write of 0x2c8a, full status after. |
| `duty-bracketed` | `<n>` | cold-pwm | 0x2c80 01->00, guarded duty write, 0x2c80 00->01 (PWM off for ~70-100 ms). Full status after. |
| `warm-on-dim` | `<duty>` | off, warm-bright, warm-pwm or cold | (lightlab-5) Warm PWM at duty; see "Round 14". |
| `warm-on-bright` / `warm-on` | - | off, warm-pwm or cold | (lightlab-5) Warm full brightness (alias `warm-on`). Cold on -> full `off` first. From off: 0x204c 00->04 (reads back 0c). |
| `warm-bright` | - | warm-pwm | (lightlab-5) 0x2c90 01->00, 0x2c93 03->00. |
| `warm-pwm` | - | warm-bright | (lightlab-5) 0x2c93 00->03, 0x2c90 00->01 at the current warm duty. |
| `warm-off` | - | - | 0x204c bit 2 clear (04->00 or 0c->08), then 0x2c90 01->00 if set. "already off" if nothing to do. |
| `off` | - | - | Everything off and back to rest: warm bit 2 clear; cold 0x2050 04->00, 0x2c80 01->00, 0x2c83 03->00 (each only if needed, in that order; stops at the first failure); then 0x2c8a -> 0x42 if different and inside 01..62. |
| `ramp` | `<from> <to> <ms> [step]` | cold-pwm | Cold duty ramp (from/to 1..98, ms 0..600000, step 1..97). Writes `from` first if the duty differs, then from+step .. to on an absolute schedule, one selector-3 SET per step (pinned), read-back every 5th step. **Any new request line interrupts it** (its response, result `interrupted`, comes first). **Stream starts: it stops at the next step, result `stream`, light stays at the last duty written.** |
| `stop` | - | - | Answers with a full status read; used to interrupt a ramp/sample. Still interrupts while the gate is closed; its own status read is then refused. |
| `sample` | `<n>` | - | Read-only: n GETs (1..5000) of 0x2c8d with selector 2 pinned there. Interrupted by a new line. Stream starts: stops at once, `sample.result` `stream`, samples so far kept. |
| `sim-button-cycle` | - | --sim, off | Sim only: sets the emulated PWM blocks as a button cycle to off leaves them. Refused on the real device. |
| `after-video` | - | - | (lightlab-4) The read once the camera has settled after video. Full status read. If the helper saw video since its last `after-video`, the light is off and the cold block differs from rest only in 0x2c83 = 03 and/or 0x2c8a (01..62, not 42): writes 0x2c83 03->00, 0x2c8a -> 0x42 (guarded, normal failure policy for a mismatch), then a second full read. Otherwise no write; `msg` says why ("no video seen ...", "light is cold-pwm (not off) ...", "already at rest", "not the stream-stop pattern"). `msg` also says when the firmware switched a light off at the stream stop ("it was cold-pwm, duty 30"). |
| `quit` | - | - | Off (only if the stream is idle); its own response; then the shutdown above. |

"Needs" is enforced by one precondition function per command (`precheck()` in the C source), also reported as `can`.
Switch-ons are refused in the cold-boot state; `cold-on-dim` / `cold-pwm` need the PWM block as the button leaves it; duty
commands need the active channel's duty register inside 01..62; `cold-on-bright` needs 0x2c05 01; `warm-on-*` need the
warm block as the button leaves it, 0x2040 00, 0x2c05 01 (lightlab-5; lightlab-4 `warm-on` needed 0x2c90 00, 0x2c93 00, 0x2040 00, 0x2c05 01).
Interlock: every write that can switch a channel on re-reads the other channel's switch just before its SET and refuses
if it is on. **The write table (`WRITE_TABLE`, the only route to a register write) has 15 rows since lightlab-5** (10 before):
0x2050 00<->04; 0x204c 00->04, 04->00, 0c->08 (bit 3 never written); 0x2c83 00<->03; 0x2c80 00<->01; 0x2c8a from 01..62 to
01..62; and, new, 0x2c93 00<->03; 0x2c90 00<->01; 0x2c9a from 01..62 to 01..62. No new SET path of any kind.

## Response line (one per request, same order as requests)
```
{"id":7,"cmd":"cold-on-dim","ok":true,"refused":false,"error":null,"msg":"cold PWM on at duty 30 (from off)",
 "ts":"15:40:01.123","dur_ms":212.4,"off_ran":false,"stream_abort":false,"init":true,
 "stream":{"state":"idle","source":"ioreg+cmio","why":"...","checked":"15:40:01.120"},
 "regs_fresh":true,"regs_ts":"15:40:01.122","regs_age_ms":1,
 "req":{"n":118,"slowest_ms":5.61,"slowest":"SET_CUR XU4 sel 3 = 0x1e (reg 0x2c8a)"},
 "writes":[{"reg":"2c8a","name":"cold duty","pre":66,"new":30,"rb":30,"ok":true,"sent":true,"path":"guarded",
            "set_ms":4.21,"total_ms":38.9,"at_ms":0.2}, ...],
 "regs":{"2050":4,"204c":0,"2c80":1,...},"regs_full":true,"mode":"cold-pwm","rest":false,"duty":30,
 "block":"button","can":{"cold-on-dim":null,...,"off":null}}
```
- `ok`, `refused`, `error`, `off_ran`, `off_error`, `req`, `fail`/`off_fail`, `writes[]`, `regs`, `mode`, `rest`, `duty`,
  `block`, `can`, `info`, `ramp`, `sample`: as in lightlab-2 (see the tables above and "Failure policy"). `req.n` now counts requests **sent**.
- **New in lightlab-3:**
  - `stream`: the latest stream check (above). While it is not idle, every `can` entry is `"stream: <why>"`.
  - `init`: false until the first command after a deferred startup has done its init.
  - `regs_fresh`: true if `regs` were read by this command; false for "last known values" (gate responses) or no regs.
  - `regs_ts` (wall clock HH:MM:SS.mmm of the last FULL read, or null) and `regs_age_ms` (its age when the response was
    made, or null): every response, so a client can show "last known values, N s old".
  - `stream_abort`: true when the gate closed after the command had already sent some requests.
  - `off_gated`: true when the failure off was refused by the gate (see Failure policy).
  - `sample.result`: `done|interrupted|stream|usb-error|refused`; `ramp.result` also gains `stream`.
- **New in lightlab-4:**
  - `settle_wait_ms`: how long this command waited (settle after video, or the pause after a slow request) before its
    first request. Also in `ready` and the one-shot `status` line.
  - `slow_abort`: true when a slow request (completed) ended the command early. Then `ok:false`, `refused:false`,
    `off_ran:false`, `error` starts `slow: `, `regs` are last known (`regs_fresh:false`), and
    `slow:{"kind":"slow","step":..,"req":..,"req_no":..,"ioreturn":"0x00000000","ms":..,"limit_ms":200,"completed":true,
    "backoff_ms":1000}`. A slow request that was the command's last one leaves `ok` as it was but still carries `slow`.
  - `sample.result` / `ramp.result` gain `slow`.
- **Gate closed before the command's first request**: `"ok":false,"refused":true,"error":"stream: <why>; no camera
  request sent"`, `writes:[]`, `regs` = last known (or null), `regs_fresh:false`, `req.n` 0. Nothing was written.
- **Gate closes during a command** (after some requests): the command stops at once: `"ok":false,"refused":false,
  "error":"stream: video started during the command after <n> requests; light left as is","stream_abort":true,
  "off_ran":false`, `writes` = the writes made so far, `regs` = last known, `regs_fresh:false`. No failure off, no further
  request, no exit. (A flip that only cuts off the status read after the command also reports this; the writes were made.)
- `ok`: the command reached its target with every read-back as expected (an "already ..." no-op is ok).
- `error`: null or a short text. Starts with `stream: ` for gate refusals (video running/unknown, or the camera settling
  after video), `usb-error: ` after a failed request, `slow: ` after a slow request that completed (lightlab-4; the old
  `watchdog: ` is gone).
- `writes[]`: every write this command attempted (`sent:false` = refused before any SET; a gate-refused SET shows `error` "SET: IOReturn 0xe3ff0002").
- `regs`: integers keyed by 4-digit hex. Full set: 2050, 204c, 2c80..2c8c, 2c05, 2c8d, 2c90, 2c93, 2c9a, 20ff, 2040.
- `mode`: `off`, `cold-pwm`, `cold-bright`, `cold-other`, `warm-pwm`, `warm-bright`, `warm-other`, `both-on`, `unknown`
  (lightlab-5; `warm` was renamed `warm-bright`). `channel`, `blocks`: see "Round 14". `block`: `button`, `cold-boot`, `other`, `unknown`.
- `info` adds `"info":{"version":"lightlab-5","sim":..,"duty_min":1,"duty_max":98,"duty_rest":66,"warm_dimming":true,
  "watchdog_ms":200,"can_cmds":[...],"table":[...],"stream_backend":"ioreg+cmio|sim","stream_policy":"<one sentence; see docs/stream-hang.md>",
  "status_regs":[...],"rest":{...}}`.
- `sample` adds `"sample":{"result":..,"reg":"2c8d","n":500,"ms":..,"reselect":false,"values":{..},"bit_frac":[..],"bit3_seq":".."}`.
- `ramp` adds `"ramp":{"result":"done|interrupted|signal|mismatch|usb-error|refused|stream","from":..,"to":..,"step":..,"ms":..,"n":..,"sent":..,"last":..,...}`.

## Other stdout lines
- Start: `{"event":"ready","version":"lightlab-5","sim":false,"init":true,"sel2_orig":"2000","pid":1234,"watchdog_ms":200,"ts":..,
  "device":{...},"stream":{...},"regs_fresh":true,"regs_ts":..,"regs_age_ms":..,"req":{...},"regs":{...},"mode":..,"can":{...}}`
  (the not-idle shape is under "Startup"). If the device cannot be opened or does not answer at startup: an `exit` line
  with reason `no-device`, `usb-error` or `watchdog`.
- Ramp progress (at each read-back): `{"id":12,"event":"progress","duty":40,"step":15,"of":60,"t_ms":503.2,"stream":{...}}`.
- End: `{"event":"exit","reason":"eof|quit|signal|usb-error|no-device|busy","off_ok":true|false|null,"sel2_restored":true|false|null,
  "light_left_as_is":false,"off_skipped":null,"init":true,"ts":..,"stream":{...},"req":{...},"writes":[...],"regs":{...}}`.
  Exit codes: 0 eof/quit/signal with off and selector-2 restore confirmed; **11 shutdown with the stream not idle (no off,
  no restore) or cut off by the gate**; 10 usb-error (or off/restore not confirmed); 9 busy; 7/8 startup failures;
  1 usage. 13 (watchdog) is no longer produced since lightlab-4. On the usb-error path `sel2_restored` is true when the
  failure off completed and the restore worked (lightlab-4), false otherwise. (For `status`: 11 = read or restore failed,
  also after a slow request; 4 = stream not idle.)

## Failure policy
- Argument or precondition problem before any write: `refused: true`, nothing written.
- A pre-read or read-back mismatch: one failure off (`off_ran: true`), `ok: false`; the helper keeps serving.
- Any failed USB request (IOReturn != 0, not the gate; this includes a request that does not complete within the USB
  timeout of 1500 ms, the hard limit): one failure off attempt, then the response (`error` starting `usb-error: `,
  `fail`), then (lightlab-4) a selector-2 restore if the failure off completed, then an `exit` line with reason
  `usb-error`; exit 10. No retries. After a usb-error the camera probably needs an unplug/replug.
- **Slow request (lightlab-4; was the watchdog)**: a single control request that completes but took longer than
  `watchdog_ms` (default 200 ms) is NOT a failure: its answer is kept, the command stops at its next request (`slow: `,
  `slow_abort`, `slow{...}`, no `fail`), no failure off, no exit; the next command waits 1000 ms from the slow request.
  The failure off and the shutdown are not subject to the slow limit. The gate's own query is not part of the timed
  region. Evidence and threshold: normal requests 5-6 ms without a stream (26 ms the slowest, 0.86 s after a stream
  stop); 420 ms once 0.54 s after a stream stop (completed); 133 ms once during a stream start (requests during streams
  are no longer sent). The "390 ms" of older logs were whole 44-request status reads, not single requests.
- **The failure off goes through the gate**: if the stream is not idle at that moment the off is NOT sent: the response has
  `off_ran:false,"off_gated":true,"off_error":"stream: ...; failure off not sent"`, the exit line `light_left_as_is:true,
  off_ok:null,off_skipped:"stream: ..."`, and the exit code stays that of the failure (10 / 13).
- The client must not restart the helper automatically (a user-initiated Reconnect is fine).

## Stream modes (same binary, not part of `serve`)
- `stream-state [--sim]`: no device open, no lock, no request. One line `{"event":"stream","state":"idle|running|unknown",
  "source":..,"why":..,"query_ms":..,"ts":..}`; exit 0 idle, 3 running, 4 unknown. (One CMIO connect per run when the
  registry does not show a stream; see "Real-device status".)
- `stream-watch [--sim] [interval_ms]` (20..1000, default 100): one such line at start, one on every change of state or
  reason, and a heartbeat (`"hb":true`) every 1000 ms; leaves on EOF on stdin or SIGINT/TERM/HUP. Opens no device, takes no
  lock. One CMIO connection for its whole life.
- The prototype helper also had raw enumeration, register-read and flash-read modes. They are deliberately not part of
  `gusgu`: the library has no raw register or control-request access.

## Simulation (`--sim` only; environment of the helper)
- `LIGHTLAB_SIM_FAIL_AT=N`: request N and every later one (counted at the emulated device) fail with 0xe00002ed.
- `LIGHTLAB_SIM_DROP_WRITES=<reg hex>`: selector-3 SETs to that register are ignored (read-back mismatch).
- `LIGHTLAB_SIM_HANG_ON=<reg>:<val>[:k]`: after a selector-3 SET of val to reg, k more requests answer (default 40), then none.
- `LIGHTLAB_SIM_SLOW_ON=<reg>:<val>:<ms>`, `LIGHTLAB_SIM_SLOW_AT=<N>:<ms>`: slow requests. A delay at or above the
  request's 1500 ms completion timeout makes the request fail with kIOReturnTimeout (0xe00002d6) after 1500 ms
  (lightlab-4: a real transfer cannot complete later than its timeout).
- `LIGHTLAB_SIM_FW_STOP=1` (lightlab-4): the emulated firmware's stream-stop routine: when the stream goes running ->
  idle, 0x2050 bit 2, 0x2c80 bit 0 and 0x204c bits 2/3 clear; 0x2c83 and 0x2c8a stay (as on the device, 18:27:48).
- `LIGHTLAB_SIM_W3_TOGGLE=1` (lightlab-5): see "Round 14". `FW_STOP` also clears 0x2c90 bit 0 since lightlab-5.
- `LIGHTLAB_SIM_STOP_SLOW=<ms>[:<window>]` (lightlab-4): the first request the emulated camera receives within
  `window` ms (default 1000) of a stream stop takes `ms` (the stop is timed from the stream file's mtime).
- `LIGHTLAB_SIM_SETTLE_MS=<ms>` (lightlab-4, 0..10000, sim only): replaces the 2000 ms settle period (the test harness
  sets 0 for its round-12 scenarios; the settle scenarios use the real value). server.py --sim reads it too.
- `LIGHTLAB_SIM_COLD_BOOT=1`; `LIGHTLAB_SIM_DEVICE=<file>`: emulated device state across helper processes (as before).
- **`LIGHTLAB_SIM_STREAM=<file>`**: the stream state: first token `idle`, `running` or `error` (the query fails ->
  `unknown`). Variable unset: `idle` (in memory). Set but the file is missing/unreadable/unparsable: `unknown`.
- **`LIGHTLAB_SIM_STREAM_AT=<trigger>:<state>[,...]`**: deterministic flips; state is `idle|running|error|missing`
  (`missing` deletes the file). Each trigger fires once per process, written into the stream file (memory if unset):
  `<k>` just before the gate check of request **attempt** k (1-based; a refused attempt counts too, so k = the process's
  request number while the gate is open); `c<n>` at the start of the n-th request line; `s` at the start of the
  shutdown; `f` at the start of the failure off; `r<k>` before ramp step k is written (during the sleeps between
  steps); `m<k>` before sample iteration k (0-based).
- **`LIGHTLAB_SIM_AUDIT=<file>`**: the emulated device (what "reached the camera") appends one JSON line per request it
  receives: `{"t_ms":..,"pid":..,"dir":"in|out","req":"GET_CUR|SET_CUR|GET_LEN|GET_INFO|...","unit":4,"sel":2,
  "value":"<hex>","stream":"idle|running|unknown","gate":"idle|running|unknown|none","gate_age_us":..,"rc":"0x.."}`.
  `stream` is read DIRECTLY from the stream file at that moment, independently of the gate. **Audit rule: zero lines with
  `stream` != `idle`.** (`gate`/`gate_age_us` = what the gate last saw and how long ago: only for classifying the
  residual window under asynchronous toggling.)
- Negative control: `-DLIGHTLAB_TEST_NO_GATE=1` removes the gate (and the shutdown's early check); the binary refuses to
  run without `--sim` and is never installed (`make negative-control` builds `build/test/gusgu-nogate` with `-DGUSGU_TEST_NO_GATE=1`).
- Checks (sim only): `make test` runs tests/gatecheck.py (gate, audit, sweeps of stream flips over every request of
  each command, startup/shutdown/failure paths, stream modes, async toggling, negative control), tests/simcheck.py
  (`gusgu serve` and lightlab/server.py) and tests/clicheck.py.
