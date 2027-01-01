# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C3 firmware for a reflow oven controller: two K-type thermocouples sampled
at 1 Hz, a profile-following heater controller driving a zero-cross SSR on
IO10, the console, and a live browser chart that also edits the profile. See
`README.md` for hardware, wiring and the pin rationale.

## Commands

ESP-IDF 6.1.1, target `esp32c3` (own PCB, `HW/`). The version for the old
ESP32 / MAX6675 hardware is kept in `bckp_esp32/`. The framework is at
`F:\_Work\Programming\esp\esp-idf`; `C:\Espressif` holds only the
tools and the Python environment.

```powershell
& "F:\_Work\Programming\esp\esp-idf\export.ps1"
cd FW
idf.py build
idf.py -p COMx flash monitor
idf.py menuconfig          # sdkconfig is committed; avoid incidental churn
```

Builds must be run from `FW/`, not the repo root.

**There is no test suite, and no lint or formatter is configured.** Do not
invent commands for them. Verification is: `idf.py build` must finish with no
warnings, then flash and read the console. For hardware-level problems set
`DIAG_RAW` to 1 in `FW/main/main.c` (see below) rather than adding ad-hoc
printfs.

## Architecture

Measurements flow one way: each second the sampling loop in `app_main` reads
both converters, calls `controller_tick()` (which sets the heater), and
pushes one sample (temperatures, target, power) into a ring buffer that the
HTTP layer reads. The C3 has one core, so the loop runs at priority 6, above
the HTTP server (5). The HTTP layer never pulls data the other way; it only
sends commands (`start`/`stop`/`manual`) to the controller, which applies
them on its next tick.

```
app_main loop (1 Hz) -> controller_tick -> heater (10 ms esp_timer, IO10)
       |                     ^ commands (mutex)
       +-> sample_store (ring, mutex) -> web_server -> browser (cursor)
       +-> console, only while its "log" command runs

web_server -> fan task (Modbus RTU, UART1) -> inverter    (independent)
```

### Heater control and safety

`controller.c` runs on TC1 only. Power = feed-forward from an oven model
(defaults `MODEL_*` in `app_config.h`, fitted to constant-power runs of the oven with
the added heating elements, `FW/data/`: ~4 °C/s at full power, heat loss
quadratic in temperature, ~6 s heater lag) evaluated
the look-ahead time ahead on the profile, plus PI on the error with conditional
integration. The feed-forward is clamped to 0..1: in a cooling segment it
would otherwise go negative and cancel the PI, which left the heater off
while the oven sat well below target with the door open (seen on hardware).
A run uses a copy of the profile taken at Start; a profile not
starting at 0 s gets an implicit first point at the oven's current
temperature.

Constant temperature (`CTRL_HOLD`, `controller_hold()`) is run as a two-point profile,
a ramp of `HOLD_RAMP_CC_S` from TC1 to the target, after which `sp_at()` stays flat. It
has no time limit. `ctl.hold` marks such a session, also after Stop.

The model and PI parameters are set in the page's Settings dialog
(`GET`/`POST /api/settings`, `ctrl_params.c`) and kept in NVS (`ctl1`, namespace
`reflow`); saved values win over `MODEL_*`, `CTRL_KP` and `CTRL_TI_S`, which are only
the defaults. Integers in thousandths of the page's unit. Changing `ctrl_params_t`
needs a new NVS key. `controller_set_params()` refuses during a run or hold. The safety
limits are deliberately not editable there.

`heater.c` time-proportions in software: a 10 ms `esp_timer` (one 50 Hz
half-cycle) steps through a 1 s window, giving 1 % steps the zero-cross SSR
can reproduce. **Do not move it to LEDC.** On the ESP32,
`ledc_update_duty()` spins with interrupts disabled until the previous
update lands at the next PWM period, which at 1 Hz trips the interrupt
watchdog. That reset loop was hit on the first flash.

Two independent fail-offs:
- **Stale command:** the timer turns the heater off if `heater_set()` has not
  been called for 3 s.
- **Hung sampling task:** the task is subscribed to the task watchdog with
  **panic enabled at runtime** (`esp_task_wdt_reconfigure` in `main.c`;
  sdkconfig has it print-only), so a hang resets the chip. The external
  pull-down then holds the SSR off.

`heater_init()` is the first call in `app_main`. Keep all of these.

Safety trips (`CTRL_*`): TC1 `nan`, TC1 ≥ 280 °C, no 5 °C rise after 60 s at
≥ 95 % power, and > 30 °C below target while falling. All but the last apply
in runs, hold and manual mode. The last applies only in runs and hold, and only where
the profile is rising or holding: it detects a heater that is not heating,
and in a cooling segment being below target is normal (it falsely tripped
there when the door was opened). Trips switch the heater off and latch as
`fault` until Stop.
`controller_start()` refuses a profile within 5 °C of the cutoff.

### Temperatures are integers end-to-end — do not introduce `%f`

The libc is **picolibc** (`CONFIG_LIBC_PICOLIBC=y`, the IDF 6 default), whose
`printf` is not guaranteed to include floating-point conversion. Every path
that renders a temperature therefore uses integer math:

- console output via `format_cc()` in `main.c` (hundredths of a degree)
- `sample_store` holds centi-degrees (`int32_t`), not floats
- the JSON API emits centi-degrees, and `index.html` divides by 100

The MAX31856 steps of 1/128 °C are rounded to 0.01 °C in `thermocouple.c`.
Reaching for `%f`, `%g` or `snprintf("%.2f")` anywhere in the
firmware will silently break output on some build configurations.

### MAX31856 driver

`thermocouple.c` uses one-shot mode: each pass reads the conversion started a
second ago with `tc_read()`, then starts the next with `tc_start()`. K type,
16 samples averaged, 50 Hz, comparator fault mode; 0.79 s at most per
conversion, both chips at the same time. SPI mode 1.

**The chip loses the last byte of every SPI write** (seen on the real board,
cause unknown). Every write therefore carries one extra register, set to the
value it already has. A single-register write does nothing.

Keep these guards:
- The configuration registers are read back with every result. A missing chip
  or one that lost power fails that check and is configured again.
- `1SHOT` still set means the temperature registers hold the *previous*
  result; it must never be passed on as new.
- Over/undervoltage suspends conversions, so there `1SHOT` stays set and the
  fault itself is the result. The chip has one bit for both.

### Fan inverter (`fan.c`)

A SUSWE inverter (`Doc/suswe.pdf`) on RS485: Modbus RTU, address 8, 9600 8N1.
The user works it by hand from the page; heater start, stop and faults do not
touch it. Register 40000 + n is parameter Pn and the number is the raw wire
address (40000 = 9C40h). P102 = speed, P103 bit 0 = run, 40180 = state,
40189 = fault number. The inverter needs P00 = 5 and P01 = 2.

- All traffic is in one task below the HTTP server; `fan_start()`/`fan_stop()`
  only queue, and the outcome comes in the `fan` object of `/api/samples`.
- A written P102 stays in the inverter's RAM only (checked by a power cycle,
  2026-12-28), so the speed variation (`vary=1`) may write it every `FAN_VARY_MS`.
  Other registers are not checked: write them only on a command, never cyclically.
- The last accepted speed is saved to NVS (`fan_pct`, namespace `reflow`) only to
  prefill the page's box. Nothing starts the fan by itself; `fan_init()` must
  come after NVS is up.
- Direction switching is the UART driver's RS485 mode, RTS inverted on IO0.
  `port_init()` makes IO0 open-drain before `uart_set_pin()`; keep that order.
- Frequencies are in 0.01 Hz (confirmed on the inverter): `FAN_FREQ_MAX` 5000 =
  50.00 Hz = 100 %.

### USB console and network settings (`console.c`, `net_config.c`)

The console takes commands (`help`, `status`, `wifi`, `ip`, `defaults`, `log`) and
is silent otherwise: `console_start()`, last in `app_main` before the loop, sets
all log levels to NONE, and `log` raises them until a key is pressed. Boot
messages before that still print. To debug, type `log` first.

- Network settings live in NVS (namespace `net`) and win over `app_config.h`,
  which only has the first-time values. They are applied live by
  `wifi_sta_apply()`. Changing `net_config_t` needs a new NVS key.
- The console polls the USB receive FIFO itself. Do not install the USB
  Serial/JTAG driver: the plain output path gives up after 50 ms when no
  terminal reads, so printing can never block the sampling loop.
- An open terminal is recognised by IN tokens on endpoint 1; the C3 has no DTR
  status. That shows the help on opening.
- Scanning and changing settings need the retries paused (`hold()`); the driver
  refuses to scan during a connection attempt.

### Board pins that must not be driven carelessly

IO0 (DERE, RS485 direction) connects directly to an optocoupler LED whose
series resistor is on the 3.3 V side. **Never drive it high**: use open-drain,
low = transmit, released = receive. IO20/IO21 are the RS485 port, so the
console must stay on USB Serial/JTAG (`sdkconfig`). IO2, IO8 and IO9 are
strapping pins.

### Fault semantics

An open thermocouple invalidates the **hot-junction reading only**; the
cold-junction sensor is inside the chip and stays valid. Unusable values
surface as `nan` on the console and JSON `null` to the browser, which breaks
the chart line rather than drawing a false drop to zero.

For the controller an invalid TC1 means **abort heating**. A probe that reads
plausibly but sits outside the oven is caught only by the no-rise check.

### The browser/firmware cursor protocol

This contract spans `web_server.c` and `index.html` and is easy to break from
either side. The client holds the absolute index of the next sample it has not
seen and sends it as `?since=`; the response carries `first` (where the server
actually resumed), `next` (the client's new cursor) and `head` (total ever
pushed). The client sends `next` back next time, so it only ever receives new
samples.

Two behaviours matter: a client further behind than the ring holds is silently
clamped to the oldest retained sample, and at most `MAX_PER_REQUEST` (600)
samples come back per call — a client further behind simply issues another
request, which is what `head > next` signals. `sample_store` indices are
absolute and monotonic; they are never reduced modulo the ring size outside
the store itself.

The chart shows one **session**. A session begins when a profile run starts
or manual or hold mode is entered from another state, and lasts until the next one;
Stop does not end it, so a reloaded page still shows the last run. Its device
time comes in `ctl.session_start_ms`, and that is the chart's time 0, so a
run lines up with its profile. Before any session the chart stays empty and
only the readout cards update.

The page's first request uses `since=4294967295`, which returns no samples,
only `head` and `ctl`. With a session under way it then re-reads from 0 (the
server clamps that to the oldest retained sample) and drops rows older than
the session. Without one it continues from `head`. A `head` below its cursor
means the ESP rebooted, and the page resyncs; it keeps the old chart visible
rather than clearing it.

Each sample row is `[t_ms, T1, T2, target|null, power_pm]`. Every response also
carries `tc`, the latest cold junction and fault flags of both converters (no
history), and a `ctl` object (state, power, run time, fault reason, and
`session_start_ms` on the samples' clock, described above). Commands go to `POST /api/control?cmd=start|stop|manual&power=N|hold&temp=N`;
a refusal is HTTP 409 with the reason as text.

### Reflow profile

The page edits a list of `(time s, temperature)` points and stores them through `GET`/`POST /api/profile` into NVS (`profile_store.c`,
namespace `reflow`). There are up to `PROFILE_MAX_COUNT` (20) named profiles,
one blob per slot (`p0`..`p19`: 32-byte name, then the points; this layout is
the flash format). The slot number is the `id` in the API. One profile is
always active and at least one always exists; `controller_start()` runs the
active one, and the page sends the `id` it shows so that a start is refused if
another browser has switched profiles. `POST /api/profiles?cmd=select|new|rename|delete`
answers with the same JSON as `GET /api/profile`. `profile_store` has no lock:
after init, call it only from the HTTP server task. The save POST body is plain text, one `t_s,temp_cc` line per
point; limits live in `app_config.h` (`PROFILE_*`) and are sent to the page in
the GET response. A profile is always sorted by time (stable, so equal times
keep their order): the page sorts on every edit, and `profile_store` sorts on
both save and load, so the control loop can rely on it whatever the client.

### `index.html` is compiled into the binary

It is linked via `EMBED_FILES` in `FW/main/CMakeLists.txt` and reached through
`_binary_index_html_start` / `_binary_index_html_end`. Editing the page
requires a rebuild and reflash. It must stay self-contained — no CDN, no
external fonts — because the device has no outbound internet path.

### Things that look like bugs but are deliberate

- `esp_netif_dhcpc_stop()` in `wifi_sta.c` tolerates
  `ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED` instead of being wrapped in
  `ESP_ERROR_CHECK`. The client has not necessarily started yet at that point,
  and aborting there turns a normal boot into a reset loop.
- The sampling loop uses `xTaskDelayUntil` with an absolute deadline so the
  1 s period does not drift with read time.

## Configuration surface

`FW/main/app_config.h` is the single place for tunables, the default controller
parameters and the first-time network settings (both overridden by NVS, see above) — HTTP port, `SAMPLE_HISTORY` and so on.
Prefer adding new tunables there over scattering defines. It holds the WiFi
password and is ignored by git; keep `app_config.h.example` in step with it.

`DIAG_RAW` in `main.c` appends registers 00h–0Fh of both converters to every
line of the console command `log`. A healthy chip starts with `1143`; all `00` or `ff` means it does
not answer.

## State of the work

Measurement, telemetry, profile editing and the heater controller are
written. The ESP32-C3 / MAX31856 version runs on the board, and its temperatures
agree with a DMM probe (2026-12-26). The first profile
run on it (`FW/data/test2.csv`, 215 °C peak) stayed within about 4 °C of the target
from 35 s to the end of the peak hold, peak +0.7 °C, with unchanged gains. Modbus RS485 fan control
works with the inverter (2026-12-27). The door servo is planned. The USB console and
live network settings work on the board (2026-12-27). Controller settings
saved from the page work on the board (2026-12-29); NVS is 27 % full (168 of 630 entries). Constant temperature
works on the oven (2027-01-01). The current gains come from nine constant-power runs of the 2400 W
oven and a simulation. One profile run (`FW/data/test1.csv`) confirmed them:
within 4 °C of the target up to the end of the peak hold, peak +1.5 °C. The
open-TC1 trip works on the oven (2026-12-26); the other trips are not checked yet. The ~3 °C channel mismatch of the
old MAX6675 modules is gone: the channels agree within 0.2 °C at 31 °C.
