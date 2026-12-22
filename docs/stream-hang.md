# The stream hang, and the rule that follows from it

**Short version.** The GUSGU G910 hung twice, with every USB endpoint silent until it was physically unplugged, while
it was being sent register-window requests (extension unit 4, selector 2) **during a running video stream**. The
estimated risk is about 1 % per register access while streaming. There was not one failure in tens of thousands of
accesses without a stream. So libgusgu sends the camera nothing while a stream runs, while that is unknown, or within
2 s after a stream stops, and there is no switch to turn that off.

If you write your own code against this camera's register window, apply the same rule.

This document records what happened, what the evidence does and does not show, and how the rule is implemented. The
register window itself is described in [g910-reference.md](g910-reference.md), section 5.

## What happened

Both incidents were on 2026-12-07, on macOS, with a prototype of this library driving the light from a web page that
also showed the camera's live video (1280x720 MJPEG, alternate setting 11).

| | Hang 1 | Hang 2 |
|---|---|---|
| Time into the stream | 97.8 s | 17.5 s |
| Light at the time | cold, bright mode (set by software) | cold PWM at duty 30 (set by software) |
| Last register write before the failure | 0.23 s earlier (the switch-on) | 8.2 s earlier; the failing command wrote nothing |
| What was running | the status read after a command | the status read after a command |
| Failing request | SET_CUR XU4 selector 2 (address select), about register 21 of 22 | SET_CUR XU4 selector 2 = 0x2c8b, register 14 of 22 |
| Previous request | succeeded about 5 ms earlier | succeeded about 5 ms earlier |
| Kernel message | EP0 `transaction error: 2 bytes transferred` | the same |
| Position in a burst of back-to-back requests | about 0.52 s in | about 0.40 s in |
| Then | isochronous endpoint 0x81 errors, interrupt endpoint 0x87 errors, stream stopped | the same |
| Recovery | unplug and replug | unplug and replug |

A status read at that time was 22 registers, each an address select followed by a GET, back to back.

"2 bytes transferred" on a failed 2-byte OUT request means the camera accepted the setup and data stages and then
never sent the status-stage handshake. In hang 2 the whole failing request took 0.6 ms, where a normal SET takes about
5.5 ms. So the camera was alive when it took the address and dead within about half a millisecond. The video and
status endpoints failed only after the control failure. The device stayed enumerated; it simply stopped answering
everything. After the replug it behaved normally, and it came back in the power-up state (nothing persistent was
damaged).

## What the evidence shows

**The two hangs share no single event.** One followed a switch-on by a quarter of a second; the other followed eight
seconds without any write. The light modes differ. The registers being read differ, and both had been read without
error earlier in the same streams.

**The camera died inside our traffic, not at a random moment.** Our requests occupied about 4 % of the time in the
first session and about 8.5 % in the second. A failure unrelated to them would land inside them in both sessions with
a probability of about 0.4 %. Both times it landed on the request immediately after the camera accepted the data of
an address select. In the second session the camera had just sat for 7.6 s with the light on and the stream running,
and no requests, without failing.

**A per-request rate fits.**

| Condition | Address selects | Failures |
|---|---|---|
| No stream, light off or on (button and software) | more than 40,000 (about 44,000 of them with the light on) | 0 |
| Stream running, light switched on by software | about 222 | 2 |
| Stream running, light off | about 250 | 0 |

Two failures in about 222 address selects is roughly 0.9 % each (plausible range 0.1 to 3 %), or about 20 % for one
22-register status read. Surviving 161 and 59 selects before each failure is consistent with that rate.

**What is not established:**

- *Whether the light has to be on.* The 250 light-off accesses without a failure have about a 10 % chance of happening
  at the same rate, so they prove nothing. The rule does not depend on it.
- *Whether reads alone are enough.* Both failing requests were address selects inside a read, and the second session's
  failing command wrote nothing at all. So "reads are safe" is not a usable assumption.
- *Whether bursts matter.* Both hangs came 0.4 to 0.5 s into a continuous burst, but longer bursts under the same
  conditions survived. A per-request model and a burst-load model cannot be separated with these data.
- *The mechanism.* See below.

Ruled out as far as the evidence goes: a particular register (they differ); the host operating system (its log shows
no camera traffic near either failure, and it never addresses XU4); an electrical cause such as supply sag (hang 2
was at a low duty, and far higher LED currents ran for longer without trouble); something else moving the selector-2
address (47 checks during a stream always read back the address last set).

## What the firmware decode adds

The firmware was later disassembled offline (see [g910-reference.md](g910-reference.md), section 14). The findings
narrow the question without answering it:

- The selector-2 SET handler is the smallest handler in the unit: it copies two bytes into a RAM word that nothing
  else uses. It masks no interrupts and touches no state shared with the video path. It cannot hang the camera by
  itself.
- Every control request is handled in the firmware's single cooperative main loop, not in the interrupt handler. When
  the data of a SET arrives, the interrupt handler disables the EP0 OUT interrupt source and leaves the rest to the
  main loop, which re-enables it only when it has finished the request. So **any stall of the main loop at that point
  produces exactly the observed signature**: data accepted, no status handshake, and then everything else that depends
  on the loop stops too.
- That main loop also runs the stream management, the sensor I2C and several hardware poll loops that have no
  timeout (for example a busy-wait on the serial engine at 0x2c25, and one on 0x2310 after a streaming-related
  request). While streaming, it also runs a watchdog that can restart the video pipeline.

The best available reading (inferred, medium confidence at most): the hang is a main-loop stall or a USB-core level
fault that coincides with servicing a vendor request while the streaming code is busy, not a logic error in the
register-window handler. Proving it would need a view inside the chip, for example its debug UART.

A related observation: during one stream start-up, a request that normally takes 5 ms took 133 ms. Control requests
and stream work visibly compete.

## The second finding: slow right after a stream stops

Once, the first request 0.54 s after another application stopped its stream took 420 ms, and completed correctly.
0.86 s after a stop, a request took 26 ms. Right after a stream stop the firmware is busy with its stop routine (which
also switches the ring light off).

Two consequences:

- A watchdog that treats "slower than 200 ms" as a hang is wrong here. libgusgu distinguishes a request that **fails
  or times out** (possible hang: stop, report, expect a replug) from one that **completes slowly** (stop the current
  command, keep the result, wait a second, carry on).
- Nothing is sent for 2 s after a stream stops. The 2 s figure has margin over the two data points but is not proven
  to be always enough.

## The rule

**No control request of any kind is sent to the camera**

- while a video stream from it is running anywhere on the host, in any process;
- while that cannot be determined;
- within 2 s after a stream stops.

This covers reads as well as writes, the status read at start-up, and the "switch the light off" at shutdown. If the
stream is running when a controlling process exits, the light is left as it is.

The standard UVC controls (brightness, focus and so on) are not vendor requests and are used during streaming by
ordinary camera software. libgusgu still holds them to the same gate by default, because the mechanism is unknown;
`GUSGU_OPEN_CAMERA_UNGATED` / `--ungated` lets them through at the caller's choice. The light never bypasses the gate.

## How libgusgu implements it

- **One choke point.** Every request the library can send passes through one function (`gusgu__request()` in
  `src/core.c`). Before each single request it asks the operating system whether the camera is streaming.
  - macOS: the IORegistry `bAlternateSetting` of the VideoStreaming interface, then CoreMediaIO's
    "device is running somewhere" property if the registry reads 0.
  - Linux: sysfs `bAlternateSetting` of the VideoStreaming interface.
  Neither query sends anything to the camera.
- **Fail closed.** An error, a missing node or an ambiguous answer counts as "streaming".
- **Settle clock.** The library tracks when it last saw the stream not idle. A new process cannot know how long the
  camera has been idle, so it waits a full 2 s before its first request.
- **A refusal is not a failure.** A command that meets a closed gate before its first request does nothing and says so.
  A command that is interrupted by a stream starting stops at its next request and leaves the light as it is. No
  "failure off" is attempted, because that would be more requests.
- **No way around it.** There is no option, environment variable or build flag for a production binary that removes
  the gate. The test suite builds a simulation-only binary without it, as a negative control, to prove that the tests
  would notice if the gate were missing.
- **Verified in simulation.** The emulated camera writes an audit line for every request it receives, together with
  the stream state read independently at that instant. The suites flip the stream state before every individual
  request of every command and require zero audited requests outside "idle" (tens of thousands of requests per run).

The remaining window is the few microseconds between the gate's query and the request. A stream that starts exactly
then cannot be seen. On macOS there is also an unmeasured interval at stream start between an application asking for
the camera and the operating system reporting it as running.

## What this means for applications

- **Changing the light during live video costs a gap in the video.** Stop the stream, wait until
  `gusgu_light_can_apply()` returns OK (2 s after the stop), apply the light, start the stream. Count on 3 to 4 s.
- **There is no live dimming slider while video runs.** Dimming and ramps work with the stream stopped.
- **The firmware switches the light off at every stream stop** and does not touch it at a stream start. So the light
  has to be applied in the gap, after the stop and before the next start, and it then stays on for that stream.
- **The physical button works at any time.** It runs entirely inside the firmware and sends nothing over USB. (It was
  only exercised for short periods during streams, so this is "no problem seen", not a guarantee.)
- **Since the rule went in, the camera has not hung again**, on macOS or on Linux.

## If your camera does hang

The signature is a control request that times out or fails with a transaction error while the device is still
enumerated, after which video stops too. Software cannot recover it; libgusgu reports `GUSGU_E_DEVICE_GONE` (CLI exit
10) and sends nothing more. Unplug the camera and plug it in again. It comes back in the power-up state: run
`gusgu light init-blocks` (or tap the button through one full cycle) before switching the light on.

An unplug is reported differently (`GUSGU_E_DISCONNECTED`, exit 15: the operating system says "no such device" at
once) and is not a hang.

## What would settle the open questions

None of this has been done, because each step risks another hang and needs someone at the camera to replug it:

1. Address selects only, widely spaced, during a stream with the light off: separates "any vendor request" from
   "light on" and from "bursts".
2. The same with the light lit by the button rather than by software.
3. Watching the controller's debug UART (if it is populated) across a hang, to see where the main loop stops.

If you run such experiments, a report of the outcome would be very welcome.
