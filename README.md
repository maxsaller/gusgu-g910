# gusgu: ring-light control for the GUSGU G910 webcam

`libgusgu` is a small C library, and `gusgu` a command-line tool on top of it. They switch and dim the two-channel
(cold / warm) ring light of the GUSGU G910 webcam (USB `1bcf:2cb4`, Sunplus SPCA2650 controller). They also give
access to the camera's standard UVC controls. There are no third-party dependencies.

Out of the box the camera's ring light can only be stepped through seven states with the touch button on the camera.
There is no vendor software and no documented USB control for it. This project found the controller registers that
drive the light and wraps them in a library that refuses to do anything known to be unsafe.

What you get:
- **`gusgu`**, a command-line tool: `gusgu light warm 40`, `gusgu light level cold 75`, `gusgu light ramp warm 0 100 2000`,
  `gusgu light off`, `gusgu status`.
- **`libgusgu`**, a C library with one header (`include/gusgu.h`), for building your own controller or GUI.
- **`lightlab/`**, a local web page for exploring the light by hand (duty slider, ramps, register view, live video).
- **A simulation backend** (`--sim`): an emulated camera, so everything can be tried and tested without the device.
- **Documentation of the hardware**: [docs/g910-reference.md](docs/g910-reference.md) (USB descriptors, the vendor
  extension units, the register map, what the firmware does) and [docs/stream-hang.md](docs/stream-hang.md) (why the
  safety rule below exists).

This is an independent, unofficial project. It is not affiliated with or endorsed by GUSGU or Sunplus. It was worked
out on one camera (firmware string `01.00.00`, bcdDevice 0x0822); other units may differ. It writes to undocumented
controller registers. The library is built to be conservative, but you use it at your own risk.

Status: **0.3.0, pre-release** (the API may change before 1.0).
- The library's logic is a port of a macOS prototype tool whose light control was confirmed on the real camera.
- **Linux:** `gusgu` itself has switched and dimmed the light on the real camera on a Raspberry Pi 400 (with the
  keep-awake udev rule), including the stream round trip. The Pi Zero W is untested.
- **macOS:** the library's own macOS backend has not run on the real camera yet; it is verified in simulation only.
- See "Platform status" and "Known limits".

## The safety rule (read this first)

**No control request of any kind is sent to the camera in three situations:**
- while a video stream from it is running anywhere on the host;
- while that is unknown;
- within 2 s after a stream stops (the camera is "settling").

Why: the camera hung twice, with all USB endpoints silent until a physical replug, inside one of our vendor
register requests during a 1280x720 MJPEG stream. The estimated risk is about 1 % per register access while
streaming. There was not a single failure in tens of thousands of accesses without a stream
([docs/stream-hang.md](docs/stream-hang.md)).
The first request after a stream stop once took 420 ms, which is why the settle period exists.

How the library enforces it:
- Every request passes one gate (`src/core.c`), which asks the OS before each single request.
  - macOS: the IORegistry `bAlternateSetting` of the VideoStreaming interface first; CoreMediaIO only when the
    registry says 0.
  - Linux: sysfs `bAlternateSetting`.
- The gate fails closed: an error or an ambiguous answer counts as "running".
- There is no switch to turn the gate off.
- A gate refusal is not a failure. The command simply does not run, or stops where it is, and leaves the light as is.

What this means for anything with live video:
- **Light changes need the stream stopped.** The safe sequence is:
  1. Stop video.
  2. Wait until `gusgu_light_can_apply()` returns OK. That takes 2 s after the stop.
  3. Apply the light.
  4. Start video.
- **A light set before a stream starts survives the start.**
- **Every stream stop switches the light off.** This is the firmware's own stream-stop routine, and it also resets the
  firmware's light state. The PWM mode and duty registers keep their values; `light after-video` /
  `gusgu_light_after_video()` puts them back to rest. To keep the light on across a restart of the video, re-apply it
  after the stop and before the next start.
- **After a power cycle (replug, reboot) the light controller is uninitialised** (block `cold-boot`: both PWM blocks
  and 0x2c05 read 00). Every switch-on is refused (`GUSGU_E_COLD_BOOT`, CLI exit 12) until `gusgu light init-blocks`
  (serve `init-blocks`, `gusgu_light_init_blocks()`) has written the block constants the firmware's button routine
  writes, or the ring-light button has been tapped through one full cycle back to off. init-blocks acts only on the pristine power-up state with the light off and 0x20ff = 04; it writes exactly
  0x2c81 00->04, 0x2c84 00->63, 0x2c8a 00->42, 0x2c05 00->01, 0x2c91 00->04, 0x2c94 00->63, 0x2c9a 00->42 in the
  firmware's order, reads each back, and then requires the state to read as rest with both blocks `button`. Anything
  else (partly initialised, a switch on, an unexpected value) is refused with nothing written; it never repairs.

Further rules, enforced by one table and an independent request policy below the API (`src/policy.c`):
- Only these register writes exist:

  | Channel | Switch | Mode | PWM enable | Duty |
  |---|---|---|---|---|
  | Cold | `0x2050` bit 2 | `0x2c83` 00<->03 | `0x2c80` 00<->01 | `0x2c8a` 0x01..0x62 |
  | Warm | `0x204c` bit 2 (bit 3 is hardware status, never written) | `0x2c93` 00<->03 | `0x2c90` 00<->01 | `0x2c9a` 0x01..0x62 |

- **Both channels on at once is impossible by design**, permanently (the firmware never does it, and the LED driver's
  limits are unknown). There is no
  mixed-colour API and no placeholder for one. Switching from one channel to the other always goes through off, and
  every switch-on re-reads the other channel just before it writes.
- No request of any kind reaches the camera's firmware-update selectors (extension unit 4, selectors 9-13/15/22) or
  extension unit 3.
- There is no raw control-request function in the public API.

## Quick start (macOS)

```sh
make                                   # build/libgusgu.a, build/gusgu
./build/gusgu --sim status             # simulation: no device access at all
./build/gusgu --sim light cold 40      # cold PWM at duty 40 (emulated)
./build/gusgu --sim light level warm 50
./build/gusgu --sim light ramp warm 50 100 2000
make test                              # unit tests + simulation suites (needs python3)
```

On the real camera:
- Leave out `--sim`, and only when no app is using the camera's video.
- Each one-shot command first waits the 2 s settle period, because a new process cannot know how long the camera has
  been idle.
- Only one process at a time can control the camera: there is a device lock at
  `~/Library/Caches/gusgu-g910-xu4.lock`, shared by every gusgu process.

Raspberry Pi (Linux): run `make` on the Pi (built and sim-tested natively on a Pi 400, Debian 13, gcc 14.2), or
cross-compile with `make CC=arm-linux-gnueabihf-gcc UNAME_S=Linux`. The test suites need Python 3 (standard library only; `make test PYTHON=...` selects the interpreter). The device lock is `/run/lock/gusgu-g910-xu4.lock` for every process on the host (a
system service and an SSH session exclude each other without any setting; created 0644 and opened read-only if it
belongs to another user, flock needs no write access); if `/run/lock` is not a writable directory the fallback is
`/tmp/gusgu-g910-xu4.lock`. `GUSGU_LOCK` overrides it (then every gusgu process on the host must use the same value). On Linux, install the
keep-awake udev rule `udev/99-gusgu-g910.rules` as `/etc/udev/rules.d/99-gusgu-g910.rules` (then
`sudo udevadm control --reload-rules`; it applies from the next plug-in, or at once via `udevadm trigger --action=add`
on the camera's USB device). It acts on the device's add event and again after every driver bind on its interfaces,
because uvcvideo's probe switches autosuspend back on (at boot it binds after the add event); without it, USB
autosuspend makes the touch button dead and blanks a
lit light while no stream runs. See "Platform status".

## CLI reference

`gusgu [--sim] [--json] [--raw] [--ungated] <command> [args]`. Options may come before or after the command. Also
`-h`/`--help` and `--version`.
- `--json` prints one JSON object per line.
- Diagnostics go to stderr.

| Command | What it does |
|---|---|
| `status` | Reads the light state. `--json` prints the light lab helper's `status` line. |
| `light off` | Everything off and back to rest. |
| `light cold <duty>` / `light warm <duty>` | That channel on in PWM at duty 15..98. Duties 1..14 need `--raw` (see "Brightness"). The other channel is switched off first. |
| `light cold bright` / `light warm bright` | That channel at full brightness. |
| `light duty <n>` | Live duty change on the channel that is in PWM mode. |
| `light level cold\|warm <pct>` | Brightness level 0..100 %. 0 = off, 100 = bright mode; in between, PWM through the curve. Options: `--linear`, `--gamma G`. |
| `light ramp [cold\|warm] <from%> <to%> <ms>` | Level ramp (default curve gamma 2.0; `--linear`). Without a channel it uses the active one; it is a usage error when the light is off. |
| `light ramp --duty [--step n] <from> <to> <ms>` | The light lab's linear duty ramp, on the channel in PWM mode. |
| `light after-video` | The read after video stopped. Puts back to rest the mode/duty registers the firmware's stream-stop routine left. |
| `light init-blocks` | After a power cycle (block `cold-boot`): initialise the PWM blocks in software (see "The safety rule"); prints every write with its read-back. Exit 0 (also when already initialised: nothing written), 2 refused (not the pristine power-up state: nothing written), 7 a write did not read back (stopped there; no failure off, the light stays off). |
| `cam list` | The 14 standard controls: name, unit/selector and, with a camera, the current value and range. |
| `cam get <name>` / `cam set <name> <value>` | One standard control (brightness, contrast, hue, saturation, sharpness, gamma, white-balance-temperature, white-balance-auto, backlight-compensation, power-line-frequency, exposure-mode, exposure-time, focus, focus-auto). Gated like the light unless `--ungated`. |
| `watch [--once] [interval_ms]` | Stream state only (no lock, no request): a line at start and on every change. `--json` uses the helper's `stream-watch` lines. Stops on EOF of stdin or Ctrl-C. |
| `serve` | The light lab line protocol lightlab-5 on stdin/stdout (`lightlab/protocol.md`). |
| `stream-state`, `stream-watch [ms]` | Compatibility aliases for the light lab server (the helper's JSON modes). |

Environment:
- `GUSGU_SLOW_LIMIT_MS` is the slow-request limit, 20..1400 ms (default 200). The legacy `LIGHTLAB_WATCHDOG_MS` is
  also accepted.
- `GUSGU_LOCK` overrides the lock path (defaults: macOS `~/Library/Caches/gusgu-g910-xu4.lock`, Linux
  `/run/lock/gusgu-g910-xu4.lock`, fallback `/tmp/gusgu-g910-xu4.lock`).
- `GUSGU_SIM_*` configures the emulated camera; see "Simulation". The legacy `LIGHTLAB_*` names are also accepted.

Exit codes (one-shot commands):

| Code | Meaning |
|---|---|
| 0 | success (`watch --once` / `stream-state`: idle) |
| 1 | usage error |
| 2 | refused: the light state does not allow it, or the duty is below the minimum without `--raw`; nothing written |
| 3 | `watch --once` / `stream-state`: stream running |
| 4 | video running or unknown, or camera settling: nothing sent (`watch --once` / `stream-state`: unknown) |
| 5 | video started during the command: it stopped there, light left as is |
| 6 | a request was slow (completed): the command stopped; the camera is most likely fine, retry after 1 s |
| 7 | read-back mismatch: the light was switched off (failure off) |
| 8 | camera not found or cannot be opened |
| 9 | busy: another process holds the device lock |
| 10 | USB error: a request failed or timed out (possible hang; failure off attempted); the camera probably needs a replug |
| 12 | cold boot: run `gusgu light init-blocks`, or tap the ring-light button through one full cycle back to off |
| 13 | cancelled (Ctrl-C during a ramp or the settle wait) |
| 14 | internal error: the request policy refused a request (a library bug; nothing was sent) |
| 15 | camera unplugged or re-enumerated: the OS answered "no such device" at once (macOS 0xe00002c0 / 0xe00002d9, Linux ENODEV / ESHUTDOWN). Nothing more is sent (no failure off, no selector-2 restore). Not a hang. `--json` error text starts with "gone: " |

`serve` keeps the protocol's exit codes:
- 0: normal end, off and selector restore confirmed;
- 1: usage;
- 7 / 8: startup failures;
- 15: the camera was gone during startup or a command: the exit line has reason `device-gone` (`off_ok` null,
  `light_left_as_is` true); nothing more was sent. `lightlab/server.py` only logs the code, so it handles this as any
  other helper exit;
- 9: busy;
- 10: USB error, or off / restore not confirmed;
- 11: shutdown with the stream not idle (light left as is).

## Brightness: minimum duty, levels, curve

- The PWM duty range of the hardware is 1..98. Duty 99 equals the period register and is darker, so it is excluded.
  100 % is "bright" mode (switch on, PWM off).
- **Minimum visible duty: 15 by default, for both channels** (`GUSGU_MIN_VISIBLE_DUTY`, per channel in
  `gusgu_open_opts.min_duty`).
  - This is an **estimate from watching the light**: below roughly 10-15 it drops out or flickers. It is not a
    measured value.
  - The register path is fine at duty 1: the PWM still toggles there, so the dropout is in the LED driver.
  - `--raw` / `GUSGU_OPEN_RAW_DUTY` re-opens 1..98 for exploring the threshold. The light lab's `serve` uses it.
- **Levels 0..100 %:**
  - 0 = off.
  - 100 = bright mode.
  - In between, duty = min + (98 - min) * (pct/100)^gamma.
  - The gamma is 2.0 by default; linear is also available.
  - **The curve shape and exponent are provisional.** They were chosen without measurements and should be tuned by
    eye on the real light.
- **Level ramps** (`gusgu_light_ramp`, `light ramp`):
  - They bring the channel to the start level, then make one duty write per changed duty on an absolute schedule in
    level space.
  - They end in bright mode at 100 % or switch off at 0 %.
  - They take a cancellation hook.
- The light lab's duty ramp (`ramp` in the protocol) stays linear in duty.

## Library overview

Everything is in `include/gusgu.h`, which is the only installed header. A minimal program:

```c
#include <gusgu.h>
gusgu_open_opts o; gusgu_open_opts_init(&o);          /* backend AUTO; GUSGU_BACKEND_SIM for tests */
o.lock_wait_s = 10;
gusgu_dev *d; char err[160];
if (gusgu_open(&d, &o, err, sizeof err) != GUSGU_OK) { /* GUSGU_E_NOT_FOUND / _BUSY ... */ }
static gusgu_result res;                               /* ~25 KB: allocate once, reuse */
gusgu_gate_info gi;
if (gusgu_light_can_apply(d, &gi) != GUSGU_OK) puts(gi.why);   /* "video running ...", "camera settling ..." */
int rc = gusgu_light_set_level(d, GUSGU_WARM, 40.0, NULL, &res);
if (rc == GUSGU_E_COLD_BOOT && gusgu_light_init_blocks(d, &res) == GUSGU_OK)   /* after a power cycle */
    rc = gusgu_light_set_level(d, GUSGU_WARM, 40.0, NULL, &res);
int restored; gusgu_restore_sel2(d, NULL, &restored);  /* tidy end of a short-lived process */
gusgu_close(d);                                        /* sends nothing; the light stays as set */
```

| Area | Functions |
|---|---|
| Open / close | `gusgu_open` (backend AUTO / MACOS / LINUX / SIM; flags `GUSGU_OPEN_MONITOR` for stream state only, `GUSGU_OPEN_RAW_DUTY`, `GUSGU_OPEN_CAMERA_UNGATED`; lock wait; slow limit; per-channel min duty; log callback), `gusgu_close`, `gusgu_device` |
| Device gone | `gusgu_is_gone(d)`: 1 once a request met "no such device" (`GUSGU_E_DISCONNECTED`, -14; from then on nothing is sent through the handle). `gusgu_reopen(&d, err, n)`: same options, completely fresh state (settle clock included), device lock kept throughout; a replugged camera is in the cold-boot state and needs `gusgu_light_init_blocks()` (or the button cycle). `GUSGU_E_DEVICE_GONE` (-8) now means only "a request failed or timed out (possible hang)". |
| USB runtime resume | Linux suspends an idle camera 2 s after the last request. A GET that completes within 1000 ms after a runtime resume is not slow (stats `resumed`, `resumed_max_ms`, `resumed_exempt`; JSON key `resumed` only when non-zero); SET_CUR keeps the strict slow limit. |
| Stream and gate | `gusgu_stream_check` / `_poll` / `_last`, `gusgu_light_can_apply` (OK, STREAMING, SETTLING or SLOW, with a plain reason), `gusgu_wait_settled` |
| Light (friendly) | `gusgu_light_status`, `_off`, `_on(ch, duty \| GUSGU_BRIGHT)`, `_set_duty`, `_set_bright`, `_set_level`, `_ramp`, `_after_video`, `gusgu_light_check(state, cmd)` (would this command act? The `can` map) |
| Session (controllers) | `gusgu_startup`, `gusgu_exec(cmd, args)` (one light lab command with its full semantics), `gusgu_quit`, `gusgu_shutdown`, `gusgu_status_once`, `gusgu_restore_sel2`, `gusgu_last_state` |
| Curve | `gusgu_level_to_duty`, `gusgu_duty_to_level` |
| Camera controls | `gusgu_cam_get` / `_set` / `_range_get`, `gusgu_cam_describe`, `gusgu_cam_from_name` |
| Power-up init | `gusgu_light_init_blocks(d, &res)` (command `GUSGU_CMD_INIT_BLOCKS`, protocol `init-blocks`): from the cold-boot state only; `GUSGU_OK` with `res.noop` if already initialised; `GUSGU_E_REFUSED` with nothing written otherwise |
| Tables | `gusgu_write_table` (the 22 allowed writes: 15 light rows and 7 init-blocks rows, `GUSGU_WF_INIT`, accepted only inside init-blocks), `gusgu_status_regs`, `gusgu_rest_regs`, `gusgu_duty_fresh_regs` |

Error codes (`gusgu_err`), and what a GUI does with each:

| Code | Meaning | What a GUI does |
|---|---|---|
| `GUSGU_E_STREAMING` | Video is running or its state is unknown | Ask the user to stop video first |
| `GUSGU_E_SETTLING` | The camera is settling after video | Retry after `settle_left_ms` |
| `GUSGU_E_SLOW` | A request completed slowly | Retry after 1 s |
| `GUSGU_E_COLD_BOOT` | The light controller is uninitialised after a power cycle | Run `gusgu_light_init_blocks()` (camera idle); if that is refused, tell the user to tap the button through one full cycle |
| `GUSGU_E_DEVICE_GONE` | A request failed or timed out | Reconnect after a replug |
| `GUSGU_E_MISMATCH` | A read-back differed | Show it; the light was switched off |
| `GUSGU_E_REFUSED` / `GUSGU_E_INVALID` | Wrong state or a bad argument | Fix the input |
| `GUSGU_E_BUSY` | The device lock is held | Another controller is running |
| `GUSGU_E_CANCELLED` | The caller's hook stopped it | Nothing to do |
| `GUSGU_E_INTERNAL` | The request policy refused a request | Report it as a library bug |

Every command also fills a `gusgu_result`: the writes made, request counts, failure / slow detail, the state read,
and ramp info.

A handle is not thread-safe. Use one handle per camera, from one thread. Long-running callers call
`gusgu_stream_poll()` while idle, so the settle clock sees every stream.

The standard camera controls (`cam`) go through the same gate by default, for these reasons:
- They are standard UVC requests, not vendor ones.
- They were seen to work during a stream once (a GET-only enumeration), which is thin evidence.
- The hang mechanism is unknown.

`GUSGU_OPEN_CAMERA_UNGATED` / `--ungated` lets them through during video at the caller's risk. The light never
bypasses the gate.

## Platform status

| Platform | Backend | Status |
|---|---|---|
| macOS | IOKit `ControlRequestTO` on the unopened VideoControl interface (no sudo, no seize; macOS keeps the camera). Stream state: IORegistry first, CoreMediaIO only when the registry reads 0, inside the open handle. | Builds clean. The logic is the prototype's, whose light control was confirmed on the camera. **The `gusgu` binary and the library's macOS backend have not run on the camera yet.** |
| Linux (Raspberry Pi 400 confirmed; Pi Zero W untested) | uvcvideo `UVCIOC_CTRL_QUERY` on the capture node only (sysfs `index` 0 of the 1bcf:2cb4 device; extension unit only). Stream state: sysfs `bAlternateSetting` of the VideoStreaming interface(s). | Builds clean natively on a Pi 400 (Debian 13 aarch64, kernel 6.18, gcc 14.2); unit tests, `tests/linux-shim/lin_selftest.c` and all sim suites pass there. **Confirmed on the camera on the Pi 400** (2026-12-20, watched on the light): `status`, cold/warm PWM and bright via `serve`, off, and the stream round trip with `after-video`, with the keep-awake udev rule below. **`init-blocks` confirmed on the camera** (2026-12-20, watched on the light): from the real power-up state after a reboot it wrote the seven init values, each read back, the state then read rest with both blocks `button` (all 32 status registers equal to the button-cycled rest, 0x2c8d 1a -> 5a), and cold 50 %, cold bright, warm 50 % and off then appeared in order with no button press. Not run on the camera: ramps, a real unplug (gone/reopen), long sessions. Pi Zero W (ARMv6): not built or tested. Camera controls: `GUSGU_E_UNSUPPORTED` (use V4L2 controls or µStreamer's options). See [docs/g910-reference.md](docs/g910-reference.md), "Linux notes". |
| Simulation | Emulated camera (registers, firmware stream-stop routine, fault injection, request audit) | Tested: unit tests and the ported light lab suites (see "Tests"). |

Linux notes (from the kernel source review and the camera runs on the Pi 400, 2026-12-20):
- uvcvideo applies its own control timeout (5 s, fixed), not a per-request one; a hang blocks the ioctl that long.
- XU4 selectors 2 and 3 are reachable (bmControls `ff ff 77 07`); entity id 4 confirmed. Measured: sel 2 GET_LEN 2 /
  GET_INFO 0x03, sel 3 GET_LEN 1 / GET_INFO 0x0b, the same as macOS.
- uvcvideo itself sends GET_LEN + GET_INFO the first time a selector is used (once per driver binding), and after a
  stall a GET_CUR of the request-error-code control. Both happen inside the one ioctl the gate approved.
- **Runtime PM is per ioctl (kernel 6.18):** opening the node does not wake the camera; each control ioctl resumes it,
  and it suspends again 2 s after the last one, even with the node held open. Measured: a resume adds about 70 ms to
  the first request (68-83 ms); later requests take about 5.4 ms. Registers read identically across a suspend/resume;
  no reset-resume was seen.
- **Keep the camera out of USB autosuspend** (confirmed 2026-12-20): while suspended, the touch button does nothing
  and a lit light (button or software) goes dark; the registers are kept, and waking the camera relights it. Use
  `udev/99-gusgu-g910.rules`, installed as `/etc/udev/rules.d/99-gusgu-g910.rules`; it sets
  `power/control=on` for 1bcf:2cb4 only, on the device's add event and after every driver bind on its interfaces.
  The add rule alone did not hold at boot: uvcvideo's probe calls `usb_enable_autosuspend()` (power/control back to
  `auto`), and at boot that probe runs after the add event (reproduced without a reboot by an unbind, a synthetic add
  and a bind, 2026-12-20).
- Light writes, `serve` sequences and the stream round trip (light survives the start, firmware off at the stop,
  after-video tidy-up) have been run on the camera on the Pi 400, watched on the light (2026-12-20).
- `bAlternateSetting` shows any process's stream through uvcvideo, but not a stream that is set up and not yet
  started (it read 0 at once when µStreamer stopped).
- A libusb userspace stream is invisible.
- Device permissions: the user needs read-write access to the capture node (the `video` group).
- With µStreamer, the light needs the stream stopped:
  1. STREAMOFF.
  2. Wait 2 s.
  3. Apply the light.
  4. Start the stream again.

## Light lab

`lightlab/` is a browser-based diagnostic page with a small local server (Python standard library, 127.0.0.1 only). It
drives `gusgu serve` over the line protocol described in `lightlab/protocol.md`:

```sh
make
python3 lightlab/server.py --sim     # emulated camera; leave out --sim for the real one
```

Then open http://127.0.0.1:8765/ . See `lightlab/README.md`. The server driving `gusgu` is covered by the simulation
suite; on the real camera the page has so far only been used with the macOS prototype helper.

## Simulation

`--sim` / `GUSGU_BACKEND_SIM` emulates the camera without any device access. It is configured through the
environment; the legacy `LIGHTLAB_` prefix also works. Details are in `lightlab/protocol.md`, section "Simulation".

| Variable | Effect |
|---|---|
| `GUSGU_SIM_DEVICE=<file>` | Keeps the emulated registers across processes |
| `GUSGU_SIM_STREAM=<file>` | The OS stream state: `idle`, `running` or `error` |
| `GUSGU_SIM_STREAM_AT=<trigger>:<state>,...` | Deterministic stream flips |
| `GUSGU_SIM_AUDIT=<file>` | One JSON line per request the emulated camera receives |
| `GUSGU_SIM_SETTLE_MS` | Overrides the settle period (test harness) |
| `GUSGU_SIM_COLD_BOOT=1` | Starts in the power-up (cold-boot) state |
| `GUSGU_SIM_FAIL_AT` | Requests fail from this point (as if unplugged) |
| `GUSGU_SIM_DROP_WRITES` | Writes to this register are ignored (read-back mismatch) |
| `GUSGU_SIM_HANG_ON` | The emulated camera stops answering after a given write |
| `GUSGU_SIM_SLOW_ON` / `GUSGU_SIM_SLOW_AT` | Slow requests |
| `GUSGU_SIM_STOP_SLOW` | Slow first request after a stream stop |
| `GUSGU_SIM_FW_STOP=1` | The firmware's stream-stop routine switches the light off |
| `GUSGU_SIM_W3_TOGGLE=1` | `0x204c` bit 3 toggles under warm PWM |
| `GUSGU_SIM_REGS` | Register presets |
| `GUSGU_SIM_GONE=<n>` | From the n-th request on, every request fails at once with 0xe00002c0 (camera gone). The next sim open in the same process is the re-enumerated camera (cold-boot state); it does not fire again |
| `GUSGU_SIM_SUSPEND=<idle_ms>:<resume_ms>` | A request after idle_ms without a request takes resume_ms longer and counts as resumed (USB runtime resume) |

## Tests

```sh
make test-unit   # tests/unit: request policy exhaustive, write table, curve
make test-sim    # tests/gatecheck.py (stream gate + negative control), tests/simcheck.py (scenarios + audit), tests/clicheck.py
```

Everything runs `--sim` only. The negative control `make negative-control` builds `build/test/gusgu-nogate`: the stream
gate removed, simulation only, never installed. `gatecheck` must catch it. On Linux, `make test` also runs
`linux-selftest` (the backend against a mocked ioctl and a fake sysfs tree; no device).

Last full run of this tree (2026-12-21, macOS, clang):

| Suite | Result |
|---|---|
| build | 0 warnings |
| test_curve / test_policy / test_gone / test_init / test_lock | 1,267,430 / 1,181,779 / 130 / 277 / 17 checks, 0 failed |
| gatecheck | 10,043 checks, 0 failed (the negative control is caught) |
| simcheck | 516 pass, 0 fail; audit 40,452 requests, 0 violations |
| clicheck | 392 checks, 0 failed |

The same suites, plus `lin_selftest` (296 checks), passed natively on a Raspberry Pi 400 (gcc 14.2, system python3)
during development (2026-12-20).

## Known limits

- One camera per host (one device lock per host).
- No live dimming during video. Every light change needs the stream stopped, which means a video gap of about 2 s or
  more per change.
- The minimum visible duty (15) and the curve (gamma 2.0) are provisional estimates.
- After a replug the light needs `light init-blocks` (or a button cycle) before software can switch it on; init-blocks
  refuses a partly initialised controller (then only the button cycle or a replug helps).
- The firmware switches the light off at every stream stop. Re-apply the light between stop and start to keep it on
  across a restart.
- Both channels on at once is not supported, and will not be.
- The standard camera controls are gated during video by default, and Linux has none in 0.1.
- No shared library or pkg-config file yet; static library only.
- macOS: the library's macOS backend is verified in simulation only; only the prototype helper has run on the camera.
- Linux needs the keep-awake udev rule (USB autosuspend disables the button and blanks the light). Ramps, a real
  unplug and long sessions are not yet run on the Pi camera; the Pi Zero W is untested.

## Open questions

- Is the gate's 2 s settle always enough after a stream stop? There are two data points: 420 ms at 0.54 s, 26 ms at
  0.86 s.
- Is the light-on state necessary for the hang? Not established. The rule does not depend on it.
- Are standard (CT/PU) requests during a stream really safe? There is one GET-only observation.
- Linux:
  - Ramps, the gone/reopen path (a real unplug) and long sessions on the Pi camera: not run yet.
  - How do the Pi Zero W timings compare?
- Where exactly is the low-duty threshold per channel? Which curve looks even?

## Repository layout

```
include/gusgu.h        public API
src/                   library: core.c (gate, choke point), regs.c (register access, the only write builder),
                       light*.c (state, commands, session, curve), policy.c (write table, request policy),
                       camera.c, transport_{macos,linux,sim}.c, util.c; private headers transport.h, internal.h, core.h
cli/                   the gusgu tool (serve, watch, light, cam, status)
tests/                 gatecheck.py, simcheck.py, clicheck.py, unit/*.c, linux-shim/
lightlab/              diagnostic web UI (server.py, index.html, drive.py) and the serve protocol (protocol.md)
docs/                  g910-reference.md (hardware, registers, firmware), stream-hang.md (the safety rule's evidence)
udev/                  the keep-awake rule for Linux
```
