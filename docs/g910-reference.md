# GUSGU G910 webcam: hardware and protocol reference

Everything found out about the camera while writing libgusgu: USB identity, the UVC units, the vendor register window,
the ring-light registers, what the firmware does on its own, and the platform notes for macOS and Linux. It is meant
for anyone who wants to control this camera from their own code, port the library, or check whether a sibling camera
on the same Sunplus controller behaves the same way.

How to read it:

- **Measured** means read from the real device (one unit, firmware string `01.00.00`, bcdDevice 0x0822).
- **Decoded** means read from the bytes of the firmware image, offline. Offsets are flash offsets.
- **Inferred** means reasoning from those two; a confidence is given where it matters.
- Dates are when something was measured (2026-12-07 on macOS, 2026-12-20 on Linux).

Other firmware revisions, or other cameras with the same USB ID, may differ. Nothing here comes from the vendor.

Read [stream-hang.md](stream-hang.md) before sending this camera any vendor request of your own: register access
during a video stream hung it twice.

## Contents

1. [Device identity](#1-device-identity)
2. [Interfaces and video formats](#2-interfaces-and-video-formats)
3. [UVC topology and standard controls](#3-uvc-topology-and-standard-controls)
4. [Extension units](#4-extension-units)
5. [The register window (XU4 selectors 2 and 3)](#5-the-register-window-xu4-selectors-2-and-3)
6. [Ring-light registers](#6-ring-light-registers)
7. [What the firmware does with the light](#7-what-the-firmware-does-with-the-light)
8. [Software control sequences](#8-software-control-sequences)
9. [Power-up state and init-blocks](#9-power-up-state-and-init-blocks)
10. [Duty range, timing and brightness](#10-duty-range-timing-and-brightness)
11. [Things never to touch](#11-things-never-to-touch)
12. [macOS notes](#12-macos-notes)
13. [Linux notes](#13-linux-notes)
14. [Firmware notes](#14-firmware-notes)
15. [Open questions](#15-open-questions)

## 1. Device identity

| Field | Value |
|---|---|
| VID:PID | `1bcf:2cb4` (1bcf is Sunplus Innovation Technology) |
| bcdUSB / bcdDevice | 2.00 / 0x0822 |
| Device class | 0xEF / 0x02 / 0x01 (composite with interface associations), one configuration |
| iManufacturer | `GG-240822-K` |
| iProduct | `GUSGU G910 WEBCAM` |
| iSerial | `01.00.00` (looks like a firmware version, not a unique serial) |
| Speed | USB 2.0 high speed |
| Power | bus-powered, bMaxPower 500 mA |
| Controller | Sunplus SPCA2650 (string in the firmware image) |
| Device descriptor | `12 01 00 02 ef 02 01 40 cf 1b b4 2c 22 08 01 02 03 01` |
| Config | wTotalLength 1434, 4 interfaces |

The firmware also carries string descriptors 5 to 10 that nothing references: `Sensor_Communication_Test`,
`Serial_Flash_Checking_Test`, `Register_Test`, `Controller_Test`, `Luminance_000`, `Blink_LED_Test`. They are plain
strings; no code path uses them for anything but GET_DESCRIPTOR (decoded).

Because the serial is not unique, two G910s on one host cannot be told apart by descriptor. libgusgu supports one
camera per host.

## 2. Interfaces and video formats

| IF | Class | Endpoints |
|---|---|---|
| 0 | 0x0E/0x01 UVC VideoControl (UVC 1.00, 48 MHz clock) | 0x87 IN interrupt, 16 bytes, bInterval 8 (status) |
| 1 | 0x0E/0x02 UVC VideoStreaming | 0x81 IN isochronous, alternate settings 1 to 11 |
| 2 | 0x01/0x01 UAC AudioControl: stereo microphone, feature unit (mute, volume) | none |
| 3 | 0x01/0x02 UAC AudioStreaming, 16-bit stereo, 8 to 48 kHz | 0x86 IN isochronous, alternate settings 1 to 8 |

There is no HID interface. The touch button on the camera is handled entirely inside the firmware and is not reported
to the host in any way that was found.

Video formats (identical on macOS and Linux):

| Size | MJPEG | YUY2 |
|---|---|---|
| 2560x1440 | 30 fps | 1 fps |
| 1920x1080 | 30 fps | 5 fps |
| 1600x1200 | 30 fps | 3 fps |
| 1280x960 | 30 fps | 5 fps |
| 1280x720 | 30 fps | 10 fps |
| 960x720 | 30 fps | 10 fps |
| 800x600 | 30 fps | 20 fps |
| 640x480 | 30 fps | 30 fps |
| 320x240 | 30 fps | 30 fps |

MJPEG is offered at 30 fps only. Under Linux uvcvideo the camera always ends up on alternate setting 11
(wMaxPacketSize 0x13fc, 3 x 1020 bytes per microframe) at every MJPEG size tested, and macOS used alternate setting 11
for 720p and 1080p MJPEG too.

Measured MJPEG bitrates at 30 fps for one indoor scene (they depend on the scene): 640x480 about 9 Mbit/s, 1280x720
about 24 Mbit/s, 1920x1080 about 53 Mbit/s, 2560x1440 about 94 Mbit/s.

## 3. UVC topology and standard controls

`Camera Terminal 1 -> Processing Unit 2 -> Extension Unit 3 -> Extension Unit 4 -> Output Terminal 5 (USB streaming)`

| Unit | ID | Descriptor |
|---|---|---|
| Camera Terminal | 1 | bmControls `7e fb 02` |
| Processing Unit | 2 | bmControls `7f 15`, wMaxMultiplier 16384 |
| Extension Unit | 3 | GUID `{0fb885c3-68c2-4547-90f7-8f47579d95fc}`, 5 controls, bmControls `1f 00 00 00` |
| Extension Unit | 4 | GUID `{63610682-5070-49ab-b8cc-b3855e8d221d}`, 25 controls, bmControls `ff ff 77 07` |
| Output Terminal | 5 | type 0x0101 |

The Camera Terminal advertises a generic template (zoom, pan/tilt, roll, iris, relative exposure and focus), but the
camera has none of that. Ten of its fourteen advertised selectors stall on GET_INFO (selectors 3, 5, 7, 10, 11, 13, 14,
15, 16, 18). Linux uvcvideo notices and disables them at probe ("UVC non compliance: permanently disabling control
...").

The controls that answer, with the values measured at defaults:

| Control | Unit/sel | Len | GET_INFO | Min | Max | Default | Notes |
|---|---|---|---|---|---|---|---|
| Auto-exposure mode | 1/2 | 1 | 0x03 | - | - | 8 | RES 9: manual (1) and aperture priority (8) |
| Exposure time, absolute | 1/4 | 4 | 0x0f | 3 | 2047 | 166 | units of 100 µs; disabled while AE is automatic |
| Focus, absolute | 1/6 | 2 | 0x03 | 0 | 1023 | 0 | |
| Focus, auto | 1/8 | 1 | 0x03 | - | - | 0 | reads 1 in practice: continuous autofocus is on after power-up |
| Backlight compensation | 2/1 | 2 | 0x03 | 0 | 1 | 0 | |
| Brightness | 2/2 | 2 | 0x03 | -64 | 64 | 0 | |
| Contrast | 2/3 | 2 | 0x03 | 0 | 95 | 0 | |
| Power-line frequency | 2/5 | 1 | 0x03 | 0 | 2 | 1 | 1 = 50 Hz |
| Hue | 2/6 | 2 | 0x03 | -2000 | 2000 | 0 | |
| Saturation | 2/7 | 2 | 0x03 | 0 | 100 | 32 | |
| Sharpness | 2/8 | 2 | 0x03 | 1 | 7 | 1 | |
| Gamma | 2/9 | 2 | 0x03 | 100 | 300 | 100 | |
| White balance temperature | 2/10 | 2 | 0x0f | 2800 | 6500 | 4600 | disabled while WB is automatic |
| White balance, auto | 2/11 | 1 | 0x03 | - | - | 1 | |

GET_INFO bits: 0x01 GET, 0x02 SET, 0x04 disabled due to automatic mode, 0x08 autoupdate. There is no gain control. The
standard controls do not answer GET_LEN; the lengths are the UVC specification's. GET_MIN and GET_MAX stall on the
three boolean/bitmap controls.

These are the 14 controls behind `gusgu cam` (macOS backend). Under Linux use the V4L2 controls instead; the kernel
exposes the same set.

## 4. Extension units

Neither extension unit contains a "light" control. No selector's value changes with the light, under the button or
under software (measured: full snapshots in every light state were identical). The light is reached only through the
register window in XU4.

### XU3 `{0fb885c3-68c2-4547-90f7-8f47579d95fc}`

| Sel | Len | INFO | Current | Min | Max | What the firmware does on SET (decoded) |
|---|---|---|---|---|---|---|
| 1 | 9 | 0x03 | `28 10 01 00 1f 00 00 00 ff` | same | same | constant blob |
| 2 | 1 | 0x03 | 01 | 00 | 06 | stores the value; if video is streaming and the value is 2..6, runs warm-off. Nothing else. |
| 3 | 1 | 0x03 | 01 | 01 | 04 | stores the value; the handler is an empty stub |
| 4 | 2 | 0x03 | `08 00` | `04 00` | `08 00` | stores the value; the handler is an empty stub |
| 5 | - | stall | advertised, but GET_INFO stalls | | | |

libgusgu never sends anything to XU3.

### XU4 `{63610682-5070-49ab-b8cc-b3855e8d221d}`

This is the Sunplus vendor unit. Its firmware-update selectors match what the open-source firmware updater fwupd uses
for Sunplus cameras, which is also where the register-window mechanism of selectors 2 and 3 is documented.

| Sel | Len | INFO | Current at rest | What it is (decoded unless marked) |
|---|---|---|---|---|
| 1 | 1 | 0x01 | 01 | read-only |
| **2** | 2 | 0x03 | `00 20` | **register address**, 16-bit little-endian (resets to 0x2000) |
| **3** | 1 | 0x0b | 00 | **register value** at the address in selector 2: GET reads, SET writes |
| 4 | 2 | 0x03 | `00 00` | sensor register address (inferred) |
| 5 | 2 | 0x0b | `00 00` | sensor I2C write / read (inferred) |
| 6 | 1 | 0x03 | 01 | stores a flag; handler is a bare return |
| 7 | 1 | 0x03 | 01 | index 1..13 |
| 8 | 1 | 0x03 | 03 | stores a byte into a RAM table indexed by selector 7 |
| 9 | 1 | 0x03 | 00 | firmware-update path |
| 10 | 1024 | 0x03 | zeros | firmware-update path (data buffer) |
| 11 | 1 | 0x01 | 00 | firmware-update path (read-only) |
| 12 | 1 | 0x03 | 00 | firmware-update path |
| 13 | 4 | 0x03 | zeros | firmware-update path (24-bit value) |
| 14 | 4 | 0x03 | zeros | 24-bit serial-flash address |
| 15 | 1024 | 0x03 | flash contents | flash read buffer |
| 16 | 1 | 0x03 | 00 | 0..3, two sensor-related flag bits |
| 17 | 2 | 0x01 | `01 00` | read-only |
| 18 | 5 | 0x03 | `08 08 4c 55 ff` | writes ISP registers 0x235d, 0x2364-0x2366 |
| 19 | 11 | 0x03 | `00 00 00 00 1e 00 1e 00 04 04 00` | writes ISP registers 0x2353-0x235f |
| 21 | 1 | 0x03 | 00 | flag |
| 22 | 64 | 0x03 | flash contents | flash read setup |
| 23 | 3 | 0x03 | zeros | acknowledged only |
| 25 | 1 | 0x03 | 00 | sensor-bus mode for selectors 4/5 (inferred) |
| 26 | 4 | 0x03 | zeros | 32-bit pointer |
| 27 | 4 | 0x03 | zeros | writes 4 bytes to the address held by selector 26 |

Selectors 20, 24 and 28 to 32 stall; those are exactly the bits bmControls leaves clear.

libgusgu uses selectors 2 and 3 only. Its request policy refuses every request to selectors 9 to 13, 15 and 22 (the
firmware-update path) and everything on XU3, below the public API, so no caller can reach them through the library.

## 5. The register window (XU4 selectors 2 and 3)

All light control goes through two standard UVC class requests on the VideoControl interface, unit 4:

```
select address:  SET_CUR  unit 4, selector 2, 2 bytes   = register address, little-endian
read:            GET_CUR  unit 4, selector 3, 1 byte    -> value
write:           SET_CUR  unit 4, selector 3, 1 byte    = value
```

On the wire (control transfer to interface 0): bmRequestType 0x21 (SET) or 0xA1 (GET), bRequest 0x01 (SET_CUR) or
0x81 (GET_CUR), wValue = selector << 8, wIndex = (unit << 8) | interface = 0x0400, wLength as above.

Measured behaviour:

- A selector-3 SET or GET does not move the address. The address stays where selector 2 put it, so a series of writes
  to one register (a dimming ramp) needs one address select and then one SET per step.
- GET_CUR of selector 2 returns the address last set. libgusgu uses that to confirm the address before every write
  and restores 0x2000 when it is done.
- Timing without a video stream (macOS, IOKit): one request 4 to 6 ms. A register read (address select + GET) about
  10 to 11 ms. A fully guarded write (pre-read, address check, SET, address check, read-back) about 40 ms. A pinned duty
  SET alone: median 4.2 ms, maximum 4.6 ms over 196 writes. Under Linux a request takes about 5.4 ms, plus about 70 ms
  when it has to wake the camera from USB autosuspend.
- GET_LEN: selector 2 answers 2, selector 3 answers 1. GET_INFO: 0x03 and 0x0b. The same on macOS and Linux.

**The window is a raw pointer into the controller's data space** (decoded: the selector-3 handlers are
`MOV @WR4,R7` / the read equivalent, with the address taken from the word selector 2 wrote). That has three
consequences:

1. Addresses below 0x2000 are the firmware's own RAM: its event flags, its light-state variable, its stack. A write
   there corrupts the running firmware. Never leave selector 2 pointing below 0x2000 and then write.
2. Some registers have read side effects. 0x2500 is the EP0 FIFO: reading it pops a byte.
3. The register banks 0x25xx, 0x26xx, 0x27xx and 0x33xx read as 00 through the window even though the firmware uses
   them, so a read-back cannot verify a write there.

That is why libgusgu has a fixed table of allowed (register, value before, value after) rows and no raw register
function.

## 6. Ring-light registers

The ring has two LED channels, cold white and warm white. Each has an on/off switch bit and its own PWM block.

| Register | Cold | Warm | Meaning | Confidence |
|---|---|---|---|---|
| Channel switch | 0x2050 bit 2 | 0x204c bit 2 | 1 = channel on | confirmed on the device |
| Hardware status | - | 0x204c bit 3 | follows the warm switch by itself; under warm PWM it toggles with the pin level | measured; never write it |
| PWM enable | 0x2c80 bit 0 | 0x2c90 bit 0 | 1 = PWM running | confirmed |
| Constant | 0x2c81 = 04 | 0x2c91 = 04 | written by the firmware, meaning unknown (clock or mode) | low |
| Prescaler | 0x2c82 = 00 | 0x2c92 = 00 | prescaler - 1; 0 = none | medium |
| Mode | 0x2c83 | 0x2c93 | 03 = PWM, 00 = full on, 01 = "0 %" idle | 00 and 03 confirmed; bits not individually known |
| Period | 0x2c84..86 = 63 00 00 | 0x2c94..96 | period - 1, 24-bit little-endian; 0x63 = 100 counts | high |
| Pulse start | 0x2c87..89 = 00 | 0x2c97..99 | always 0 | medium-high |
| Pulse end (duty) | 0x2c8a..8c | 0x2c9a..9c | duty in counts, 24-bit LE; only the low byte is used; larger = brighter | confirmed |
| PWM output | 0x2c8d bit 3 | (0x2c9d) | read-only pin level of the cold PWM output | measured |
| Clock select | 0x2c05 = 01 | (shared) | 01 normally; the firmware writes 05 when 0x20ff reads 0e or 0f | medium-low |
| - | 0x20ff | | sensor clock configuration; reads 04 on this unit | read-only for us |
| - | 0x2040 | | bits 5/6 are cleared by the firmware's setup; always reads 00 | read-only for us |

0x2c8d bit 3, sampled repeatedly, is high for a share of samples equal to duty/100 for duties 1 to 98, and constantly 1
with the PWM off. That makes it a way to check that the PWM is really running at a duty where the light looks off.

The three brightness modes of a channel:

| Mode | Switch | Mode register | PWM enable | Duty register |
|---|---|---|---|---|
| off | 0 | 00 | 0 | 0x42 at rest |
| PWM (dimmed) | 1 | 03 | 1 | 0x01..0x62 |
| bright (100 %) | 1 | 00 | 0 | unchanged |

The states the button produces, as read from the device:

| Register | Off | Cold dim | Cold medium | Cold bright | Warm dim | Warm medium | Warm bright |
|---|---|---|---|---|---|---|---|
| 0x2050 | 00 | 04 | 04 | 04 | 00 | 00 | 00 |
| 0x204c | 00 | 00 | 00 | 00 | 04 | 0c | 0c |
| 0x2c80 | 00 | 01 | 01 | 00 | 00 | 00 | 00 |
| 0x2c83 | 03 | 03 | 03 | 00 | 00 | 00 | 00 |
| 0x2c8a | 42 | 21 | 42 | 42 | 42 | 42 | 42 |
| 0x2c90 | 00 | 00 | 00 | 00 | 01 | 01 | 00 |
| 0x2c93 | 00 | 00 | 00 | 00 | 03 | 03 | 00 |
| 0x2c9a | 42 | 42 | 42 | 42 | 21 | 42 | 42 |

(In this recording the off state still held 0x2c83 = 03 from an earlier cold PWM state: the firmware's off routines do
not reset the mode register. After a full button cycle, and after a software off, it reads 00.) The button's dim is duty 0x21 = 33, its medium is 0x42 = 66.

**Rest state**, which libgusgu returns to on every `off`: 0x2050 00, 0x204c 00, 0x2c80 00, 0x2c81 04, 0x2c82 00,
0x2c83 00, 0x2c84 63, 0x2c85..89 00, 0x2c8a 42, 0x2c8b/8c 00, 0x2c05 01, 0x2c90 00, 0x2c93 00, 0x2c9a 42.

Several other registers wander on their own between identical reads and are not light registers (0x20fa, 0x20fc).

## 7. What the firmware does with the light

All decoded from the firmware image and, where noted, confirmed on the device.

**The button** is a seven-state counter in firmware RAM (xdata 0x09d9): off, cold dim, cold medium, cold bright, warm
dim, warm medium, warm bright, and back to off. Each tap calls fixed routines:

| State | Calls |
|---|---|
| cold dim / medium / bright | `cold_setlevel(period 100, duty 33 / 66 / 100)`, then `warm_off` |
| warm dim / medium / bright | `cold_off`, then `warm_setlevel(100, 33 / 66 / 100)` |
| off | `cold_off`, `warm_off` |

Routines at flash 0x138c4 (cold_setlevel), 0x13c15 (warm_setlevel), 0x13ab6 (cold_off), 0x13d9f (warm_off); the button
handler is at 0x1916e.

`cold_setlevel(P, D %, prescaler S)` writes, in this order (warm is the same on 0x2c9x / 0x204c, differences noted):

| # | Write | Value for the button |
|---|---|---|
| 0 | (warm only) 0x2040 &= ~0x40 | |
| 1 | 0x2c80 &= ~01 (PWM off) | |
| 2a | if D = 0: 0x2c83 = 01, switch on, return | |
| 2b | if D = 100: 0x2c83 = 00, switch on, 0x2c05, return | bright |
| 3 | 0x2c81 = 04 | 04 |
| 4 | 0x2c82 = 00, or S - 1 | 00 |
| 5 | 0x2c83 = 03 (01, warm 05, with a prescaler) | 03 |
| 6 | 0x2c84..86 = P - 1 | 63 00 00 |
| 7 | 0x2c87..89 = 0 | 00 00 00 |
| 8 | 0x2c8a..8c = P * D / 100, clamped below the period | 21 or 42 |
| 9 | 0x2c80 = 00 | |
| 10 | 0x2050 \|= 04 (warm: 0x204c \|= 04) | switch on |
| 11 | (cold only) 0x2c05 = 05 if 0x20ff is 0e/0f, else 01 | 01 |
| 12 | 0x2c80 \|= 01 (PWM on) | |

`cold_off`: 0x3304 &= ~01; 0x2050 &= ~04; 0x2c80 &= ~01. `warm_off`: 0x204c &= ~04; 0x2c90 &= ~01. Neither touches the
mode or duty registers.

This model reproduces every recorded register state exactly.

**No USB request reaches these routines.** The light routines have no callers other than the button handler, the
stream-stop routine below, and two "warm off only" paths (XU3 selector 2 while streaming, and a vendor request
bRequest 0x78, wValue 1, wIndex 6). There is no native "light on" or "set level" control anywhere in the firmware;
that is why the register window is the only route (decoded, high confidence: exhaustive search for every 16- and 24-bit
form of the routine addresses).

**Every stream stop switches the light off.** Setting interface 1 to alternate setting 0 runs a shared stop routine
(flash 0x10511): cold_off, warm_off, light state := 0. The same routine runs on an audio-stream stop and on the
firmware's own stream-restart watchdog. Confirmed on the device: a light lit by the button went off at every stream
stop, did not come back when the stream restarted, and the next full button cycle took the normal seven taps (so the
state variable was reset, not just the outputs). A light lit by software behaves the same. The routine leaves the mode
register (03) and the duty as they were, which is what `gusgu light after-video` tidies up.

**A stream start does not touch the light.** Confirmed on the device: a software-lit light (cold PWM, duty 30) stayed
on through a stream start.

**The stream watchdog.** While streaming, the firmware's main loop compares two pairs of registers (0x27e4/0x27e1 and
0x27e3/0x27e0); on a mismatch it runs the stop routine and restarts the stream. So a firmware-internal stream restart
also switches the light off mid-stream. Not observed on the device, decoded only.

**The button after a software write.** The firmware's state variable does not know about software writes. From its
own "off" the next tap runs cold_setlevel(100, 33) and then warm_off, which rewrites the whole cold block and switches
a software-lit warm channel off. So the button always recovers a sane state (decoded, high confidence; a tap after a
software on/off round trip was confirmed to behave normally).

## 8. Software control sequences

These are the sequences libgusgu uses. Every one consists only of values the firmware itself writes to the same
registers, in the firmware's order, and every write is checked: read the register (it must hold the expected "before"
value), confirm selector 2, write, confirm selector 2, read back.

| Goal | From | Writes, in order (cold; warm uses 0x2c9a / 0x2c93 / 0x204c / 0x2c90) |
|---|---|---|
| PWM at duty N | off | [0x2c8a = N if different], 0x2c83 00 -> 03, 0x2050 00 -> 04, 0x2c80 00 -> 01 |
| PWM at duty N | bright | 0x2c8a = N, 0x2c83 00 -> 03, 0x2c80 00 -> 01 |
| change duty | PWM | 0x2c8a = N (live; the light follows at once) |
| bright | off | [0x2c83 03 -> 00 if needed], 0x2050 00 -> 04 |
| bright | PWM | 0x2c80 01 -> 00, 0x2c83 03 -> 00 |
| off | anything | switch off (cold 0x2050 04 -> 00; warm 0x204c 04 -> 00 or 0c -> 08), PWM enable 01 -> 00, mode 03 -> 00, duty -> 0x42 |

Points that matter:

- **Order.** Mode first, then the switch, then the PWM enable. Switching on first, with the mode at 00 and the PWM off,
  flashes full brightness.
- **Write the duty before switching on**, as the firmware does, so the light comes on at the wanted level.
- **Warm off clears bit 2 only.** With the warm channel on, 0x204c reads 0c (bit 3 is hardware status). Write 08, not
  00; the register then reads 00 within one read. Never set bit 3.
- **One channel at a time.** The firmware never has both channels on (every button state switches the other one off),
  and the LED driver and power budget for both at once are unknown. libgusgu re-reads the other channel's switch just
  before every switch-on, refuses if it is on, and has no mixed-colour function. This is a permanent design decision.
- **Preconditions.** A switch-on is refused unless the PWM block holds the values the button leaves there (0x2c81 04,
  0x2c82 00, period 63 00 00, start 00, duty high bytes 00, clock 0x2c05 01, 0x20ff not 0e/0f, 0x2040 00). If the block
  is in some other state the library reads and refuses; it never repairs.
- **Failure handling.** A read-back mismatch triggers one "failure off" and stops. A failed or timed-out USB request
  triggers one failure-off attempt and then nothing more: after that the camera probably needs a replug.
- **Recovery ladder** if the light ends up in an odd state: `gusgu light off`; tap the button through a full cycle;
  start and stop a video stream (the firmware's stop routine switches both channels off); unplug and replug. Nothing in
  the light path touches flash, so a replug always returns the power-up state.

## 9. Power-up state and init-blocks

After a power cycle (replug or host reboot) the PWM blocks are not initialised: 0x2c81, 0x2c84, 0x2c8a, 0x2c91, 0x2c94,
0x2c9a and 0x2c05 all read 00. The firmware only fills them in the first time the button runs a setlevel routine.
Switching a channel on in that state with a zero period would not give a usable PWM, so libgusgu refuses every
switch-on (`GUSGU_E_COLD_BOOT`, CLI exit 12, state `block: cold-boot`).

Two ways out:

1. Tap the ring-light button through one full cycle back to off (seven taps).
2. `gusgu light init-blocks` / `gusgu_light_init_blocks()`. From exactly the pristine power-up state, with both
   switches off and 0x20ff = 04, it writes the constants the firmware's routines write, in their order:

   | Register | Before -> after |
   |---|---|
   | 0x2c81 | 00 -> 04 |
   | 0x2c84 | 00 -> 63 |
   | 0x2c8a | 00 -> 42 |
   | 0x2c05 | 00 -> 01 |
   | 0x2c91 | 00 -> 04 |
   | 0x2c94 | 00 -> 63 |
   | 0x2c9a | 00 -> 42 |

   Each is read back, and afterwards the state must read as rest. It never writes a switch, enable or mode register,
   so the light cannot come on during the init. Anything other than the pristine state (partly initialised, a switch
   on, an unexpected value) is refused with nothing written.

Confirmed on the device under Linux (2026-12-20): from the real power-up state after a reboot, the seven writes read
back, all 32 status registers then equalled the button-cycled rest state, and cold 50 %, cold bright, warm 50 % and off
then worked with no button press. One register differs between the two states and is not written: 0x2c8d reads 1a
before and 5a after.

## 10. Duty range, timing and brightness

- **Usable duty: 1 to 98** (0x01..0x62). The period is 100 counts (register value 0x63).
- **99 is wrong.** Duty 0x63 equals the period register. Measured: the PWM output is then high only about 45 to 48 % of
  the time with a slow irregular component, visibly darker than 98. The firmware itself clamps to 0x62.
- **100 % is a different mode:** switch on, PWM off ("bright").
- **Low duties drop out.** Below roughly duty 10 to 15 the light is off or flickers, on both channels. The PWM output
  bit still toggles correctly there (share of high samples = duty/100), so the dropout is in the LED driver, not in the
  register path. libgusgu's default minimum duty of 15 is an estimate made by eye, not a measurement.
- **Ramps.** A linear sweep of the duty from 1 to 98 in steps of 1 over 3 s was run on the device with one SET per step
  (pinned address): 198 writes, no failed request, schedule lateness at most 5 ms. Achievable rate: about 240 steps/s
  SET-only, about 160 steps/s with a read-back every fifth step. Perceived brightness is far from linear in the duty;
  the library's level API applies a curve (gamma 2.0 by default, provisional).
- **PWM frequency:** not measured.

## 11. Things never to touch

- **Any vendor request while a video stream runs**, or within 2 s after it stops. See [stream-hang.md](stream-hang.md).
- **XU4 selectors 9 to 13, 15 and 22:** the firmware-update and flash path. A wrong write there can leave the camera
  unusable.
- **XU4 selectors 26/27:** a second raw write window (4 bytes to a 24-bit address).
- **XU4 selectors 4, 5, 25:** the sensor bus. They run the same serial engine the streaming code uses, through
  busy-wait loops without a timeout.
- **Register window addresses below 0x2000** (firmware RAM), the soft-reset registers 0x2030 to 0x2034, the download
  state register 0x2501, and FIFO registers such as 0x2500.
- **0x204c bit 3**, and any PWM register other than the ones in section 8.
- **The firmware's uncalled PWM "setup" routines** (0x13727 cold, 0x13b09 warm). They write registers that cannot be
  read back (0x2770/0x3770, 0x3304/0x3305, 0x2050 bit 1). The button never runs them; neither should you.

## 12. macOS notes

- **Control route.** `IOUSBInterfaceInterface942::ControlRequestTO` on pipe 0 of interface 0, obtained through an IOKit
  plug-in for the interface service, **without opening the interface**. It works while Apple's UVCAssistant owns the
  camera, needs no sudo and no entitlement, and does not disturb video in other apps.
- **Routes that do not work.** libusb: every interface-recipient request is refused with "Access denied" (device
  requests work). `USBInterfaceOpen` without seize: `0xe00002c5` (exclusive access). Seizing the interface was not tried: it
  would take the camera away from every app.
- **CoreMediaIO** exposes 38 standard control objects for this camera and nothing vendor-specific. Some of its values
  are cached or synthetic; the IOKit values are the device's.
- **Is a stream running?** Two sources, used in this order:
  1. IORegistry: the `bAlternateSetting` property of the camera's IOUSBHostInterface with bInterfaceNumber 1. Non-zero
     means streaming. Reading it sends nothing to the device. Measured against the system log: it followed nine stream
     starts and stops within 0.1 s each. During a stream's start-up it still reads 0.
  2. CoreMediaIO `kCMIODevicePropertyDeviceIsRunningSomewhere`, asked only when the registry reads 0. Note that the
     first CoreMediaIO query of a process connects it as a camera client, and macOS then sends the camera a burst of
     standard Camera Terminal GET_CUR requests. So a long-lived process should connect once, not once per query.
- **Error codes seen.** `0xe000404f` pipe stalled (unsupported selector or request); `0xe00002c0` / `0xe00002d9` no
  such device (unplugged; not a hang); a timeout or "transaction error" on EP0 while the device is still enumerated is
  the hang signature.
- **Status of the code.** The light control in this document was first done on macOS with a prototype tool. The
  library's own macOS backend is a port of that tool and has so far been verified in simulation only.

## 13. Linux notes

Measured on a Raspberry Pi 400, Debian 13 (aarch64), kernel 6.18, in-tree uvcvideo 1.1.1.

- **The camera needs no quirks.** uvcvideo binds interfaces 0 and 1, snd-usb-audio binds the microphone. The capture
  node is the one with sysfs `index` 0; a second node carries UVC metadata.
- **Control route.** `UVCIOC_CTRL_QUERY` on the capture node, with `unit = 4`, `selector`, `query` = the UVC request
  code, `size`, `data`. The user needs read-write access to the node (the `video` group); no root, no detaching of the
  kernel driver.
  - uvcvideo sends GET_LEN and GET_INFO itself the first time a selector is used after the driver binds, and after a
    stall it reads the request-error-code control. Both happen inside the one ioctl.
  - uvcvideo uses its own fixed control timeout (5 s). A hung camera blocks the ioctl that long.
  - ENODEV / ESHUTDOWN mean the camera was unplugged, not that it hung.
- **Is a stream running?** sysfs `bAlternateSetting` of the VideoStreaming interface (class 0e, subclass 02) of the
  1bcf:2cb4 device. It reads ` 0` idle (with a leading space; compare as an integer) and `11` while streaming, for any
  process streaming through uvcvideo, and returns to 0 within a second of the stop. It does not show a stream that is
  set up but not yet started, and it cannot see a userspace (libusb) stream.
- **Runtime power management.** Opening the node does not wake the camera. Each control ioctl resumes it, and it
  suspends again 2 s after the last one. A resume adds about 70 ms (68 to 83 ms) to that request. Registers read the
  same across a suspend/resume.
- **USB autosuspend breaks the light. Install the udev rule.** While the camera is suspended the touch button does
  nothing, and a lit light (button or software) goes dark; the registers keep their values, and waking the camera
  relights it. `udev/99-gusgu-g910.rules` sets `power/control=on` for this device only. It has two rules on purpose:
  the device's add event, and every driver bind on its interfaces, because uvcvideo's probe calls
  `usb_enable_autosuspend()` and at boot that probe runs after the add event.
- **dmesg noise that is harmless.** uvcvideo "permanently disabling control" lines for the pan/tilt/zoom controls the
  camera advertises but lacks; snd-usb-audio "cannot get freq at ep 0x86" and "Unlikely big volume range".
- **With a streamer.** µStreamer with `--format MJPEG --encoder HW` passes the camera's own JPEGs through without
  re-encoding and costs a few percent of one core at any size. To change the light: stop the stream, wait 2 s, apply
  the light, start the stream. The light survives the start; the next stop switches it off again.
- **Not tested:** ARMv6 boards (Pi Zero W), 32-bit userland on a 64-bit kernel, the camera on a dwc2 OTG port
  (high-bandwidth isochronous is the first thing to check there).

## 14. Firmware notes

For anyone who wants to look further. The flash is a 512 KiB SPI chip; the image analysed has sha256
`bddad963c0eff871a7b7861bf3799cc05083bff90acaba354500368573c3a109`. The image itself is the vendor's copyrighted code
and is not distributed here.

- **CPU: Intel MCS-251 (80C251) in source mode**, not a plain 8051. A stock 8051 disassembler produces garbage: the
  most frequent opcodes are `7e` / `7a` (MOV with a mode byte), `9a 81 hh ll` / `8a 81 hh ll` are ECALL / EJMP to
  0x81hhll, `aa` is ERET. Code address 0x80xxxx / 0x81xxxx maps to flash offset 0x0xxxx / 0x1xxxx. Words in memory are
  big-endian; USB data is byte-swapped by hand.
- **Register access idiom:** `7e X4 hh ll` loads a pointer register with the address, `7e X9 b0` reads and
  `7a X9 b0` writes through it. Searching for `7e ?4 2c 8a` style patterns finds every use of a register.
- **Memory map:** RAM 0x0000-0x17ff (cleared at reset; stack from 0x09e3 upward), memory-mapped registers from 0x2000.
- **Structure:** one cooperative main loop handles every USB request, the stream management, the sensor I2C, the stream
  watchdog and the button. One interrupt handler (INT0) only acknowledges hardware flags and sets event bits for the
  main loop. A SET request's status stage completes only when the main loop gets to it.
- **Useful RAM:** 0x09d9 light state (0 to 6), 0x09d8 button latch, 0x0591 video streaming flag, 0x00f5 the selector-2
  address, 0x094f / 0x0942 / 0x0940 event words.
- **Entry points:** XU4 GET 0x068d1, XU4 SET 0x07d0e (selector 2 at 0x07dad, selector 3 at 0x07dc3), XU3 SET 0x15408,
  SET_INTERFACE handler 0x145c5 (stream start and stop), stop routine 0x10511, button handler 0x1916e, main loop
  0x19101, INT0 handler 0x19d13.
- **Known firmware bugs (decoded):** two event dispatchers clear a bit by writing back a stale copy of the event word,
  which can lose an event raised by the interrupt handler in between (on a bus reset, and on an audio stream stop).
  Neither involves EP0, so they do not explain the stream hang.

## 15. Open questions

- What exactly hangs the camera when the register window is used during a stream ([stream-hang.md](stream-hang.md)).
- Whether 2 s after a stream stop is always enough before the first request (two data points: one request took 420 ms
  at 0.54 s after a stop, 26 ms at 0.86 s).
- Whether the standard (non-vendor) controls are really safe during a stream. Other software uses them that way all the
  time, and one GET-only enumeration during a stream was fine, but that is thin evidence for this firmware.
- The exact low-duty threshold per channel, the PWM frequency, and a brightness curve that looks even.
- Whether other G910 units and firmware revisions match. If yours reports a different bcdDevice or serial string,
  compare `gusgu status --json` at rest with section 6 before trusting any of this.
