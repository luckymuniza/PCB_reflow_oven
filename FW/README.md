# PCB Reflow Oven Control

ESP32-C3 firmware for a reflow oven: two-channel K-type thermocouple
measurement, a profile-following heater controller driving a zero-cross SSR,
and a browser interface over WiFi for the live chart, profile editing and run
control.

**Status:** measurement, telemetry, profile editing and heater control are
built. The control settings were recalculated for the oven with the added
heating elements, from nine constant-power runs plus a simulation, and confirmed
in a first profile run (peak 1.5 °C over a 230 °C target). That was on the old
ESP32 / MAX6675 hardware; the version for the ESP32-C3 board with MAX31856 runs
on the board, its temperatures agree with a DMM probe, and its first profile run
peaked 0.7 °C over a 215 °C target. Of the safety trips, only open TC1 has been tested. See [Roadmap](#roadmap).

---

## Hardware

| | |
|---|---|
| Board | own PCB, KiCad files in `HW/` |
| MCU | ESP32-C3-WROOM-02U (external antenna) |
| Converters | 2 × **MAX31856** on one SPI bus (`Doc/MAX31856.pdf`) |
| Sensors | 2 × K-type thermocouple: TC1 mid-oven (controls), TC2 near the door |
| Heater | 2400 W: the original 800 W plus 2 × 800 W added in December 2026 (~4 °C/s at full power), one SSR |
| SSR | zero-cross type, driven by the N-MOSFET Q1 |
| Mains | 50 Hz |
| Toolchain | ESP-IDF 6.1.1, target `esp32c3` |

The version for the old hardware (ESP32, MAX6675) is in `bckp_esp32/`.

### Wiring

| Pin | Signal | Used for |
|---|---|---|
| IO0 | DERE | RS485 direction, 1 = receive, 0 = transmit; **never drive it high**, see below |
| IO1 | PWM | door servo, not used yet |
| IO2, IO3 | AUX1, AUX2 | not used yet |
| IO4 | SDI | SPI data to both MAX31856 |
| IO5 | SDO | SPI data from both MAX31856 |
| IO6 | CS1 | converter 1 (TC1) |
| IO7 | SCK | SPI clock |
| IO8 | CS2 | converter 2 (TC2) |
| IO9 | BOOT | button |
| IO10 | SSR | heater, high = on |
| IO18, IO19 | D−, D+ | native USB: console and flashing |
| IO20, IO21 | RX, TX | Modbus RS485, fan inverter |

**IO0 (DERE) must be an open-drain output**: low =
transmit, released = receive. It connects directly to the LED of the
optocoupler U6, and the series resistor R15 is on the 3.3 V side, so a pin
driven high would feed the LED with nothing to limit the current.

#### Thermocouple converters

Each MAX31856 is set to K type, one-shot conversion, 16 samples averaged,
50 Hz filter, internal cold junction and comparator fault mode (a fault clears
by itself). Both are started together every second and read a second later. A
conversion takes 0.77 s (0.79 s at most), so a reading is the average over
most of the past second. The open-circuit test runs with every conversion.

Thermocouple wiring notes: 10 nF across T+/T− at the chip, twisted leads kept
away from heater and mains wiring, and no grounding of the probe tip to the
oven chassis unless the probe has an isolated junction — ground loops there
show up as tens of degrees of noise. Any extension must be **K-type or type-KX
compensating cable, never copper**: copper moves the cold junction away from
the terminal block, which the converter compensates for incorrectly.

#### Fan inverter

SUSWE 750 W inverter (`Doc/suswe.pdf`) on J8: `/A` to A+, `/B` to B−. Modbus RTU,
9600 baud, 8N1, address 8. Set on the inverter's panel:

| Parameter | Value | Meaning |
|---|---|---|
| P00 | 5 | frequency from RS485 (factory: 1, potentiometer) |
| P01 | 2 | start / stop from RS485 (factory: 0, panel) |
| P100 | 8 | address (factory value) |
| P101 | 3 | 9600 baud (factory value) |

When the inverter comes online while the console command `log` runs, it shows `inverter online: P00=.. P01=..
P03=..` and warns if P00 or P01 is wrong. P03 is the maximum frequency
in 0.01 Hz, normally 5000. `FAN_FREQ_MAX` in `app_config.h` is what 100 % sends, in
the same unit.

#### Heater output

| Signal | ESP32-C3 | Notes |
|---|---|---|
| SSR drive | **IO10** | high = heater on; Q1 pulls the SSR input to ground |
| Pull-down | R11, IO10 → GND | 10 kΩ, **required**, see below |

**The pull-down is required, not optional.** During reset, while flashing,
and before the firmware configures the pin, IO10 floats; without the
resistor, noise could switch the SSR on with nothing in control. Every
firmware fail-off (see [Safety](#safety)) ends with the pin released and
relies on this resistor to hold the heater off.

The firmware is not a substitute for a hardware cutoff. If the oven has its
own thermal fuse or thermostat, keep it in series with the elements; if not,
add one. It is the only protection if the SSR fails shorted, which is how
SSRs usually fail: then nothing in software can switch the heater off.

---

## Build and flash

ESP-IDF 6.1.1 is expected. On this machine the framework is at
`F:\_Work\Programming\esp\esp-idf` (tools in `C:\Espressif`):

```powershell
& "F:\_Work\Programming\esp\esp-idf\export.ps1"
cd FW
idf.py -p COMx flash monitor
```

The board is flashed and monitored over its own USB connector. If flashing does
not start, hold BOOT, press and release RESET, then release BOOT. The console is set to
USB in `sdkconfig`, because the UART pins belong to the RS485 port.

Current footprint: 1014 KB of the 1.5 MB app partition (32 % free).

---

## Setting up the network

Connect USB, open the board's COM port in a terminal (PuTTY or similar, any baud
rate) and the list of commands appears. If it does not, press Enter or type `help`.

| Command | Does |
|---|---|
| `status` | shows the network, the connection, the address of the web page and how full the settings storage (NVS) is |
| `wifi` | lists the visible networks; enter a number, or type the name of a hidden one, then the password |
| `ip` | DHCP, or a fixed address with subnet mask, gateway and DNS |
| `defaults` | returns to the settings built into the firmware |
| `log` | shows live measurements and messages until a key is pressed |
| `help`, `h`, `?` | the list of commands |

Enter keeps the value shown in brackets, Esc cancels without changing anything.
Changes are saved in flash and used at once, without a restart; a running profile
continues. With DHCP, `status` shows the address the router assigned.

---

## Using the oven

Browse to the device's address (the console command `status` shows it).

1. **Enter the profile** in the Profile panel: type a time (s) and a
   temperature (°C) and press *Add point*, or edit cells in the table
   directly. Points are kept sorted by time. Click a point in the chart or a
   row in the table to select it, then *Delete selected* to remove it.
2. **Save to ESP** stores the profile in flash. It survives reboots and is
   loaded when the page opens. *Load from ESP* discards unsaved edits.
3. **Start profile** asks for confirmation, saves any unsaved edits first,
   and starts the run. The ESP runs the profile on its own; closing the page
   or losing WiFi does not stop it.
4. **Stop** switches the heater off at any time, and acknowledges a fault.
5. **Download CSV** after the run, before pressing Start again (a new start
   clears the chart).

**Several profiles.** The ESP stores up to 20 named profiles. The box next to
*Profile* shows the active one, which is also the one *Start profile* runs;
choosing another loads it into the table. Below *Load* / *Save* is a name
field, which shows the active profile's name:

- **Copy Profile** makes a new profile from what the table shows. Unsaved edits
  go into the copy; the original stays as last saved.
- **New Profile** makes an empty one.
- **Rename** gives the active profile the name in the field.
- **Delete Profile** deletes the active profile. The last one cannot be deleted.

With an empty name field, Copy adds a number to the copied name and New uses
`Profile 1`, `Profile 2`, ... A name that is already used is refused, so change
or clear the field first. Names can be 31 bytes long (accented letters take 2).

**Zoom.** Type a number of seconds into *X window* and the chart shows only the newest
part of that length and follows it. Scroll with the bar below the chart, the mouse
wheel over it, or by dragging it; the chart then stays there. *End* goes back to the
newest sample and follows it again. An empty field shows everything.

**Manual power** holds a fixed power (0–100 %) with the same safety checks.
It is meant for tests, such as a step response for tuning.

**Constant temperature.** Tick the box below *Manual power* and the field above it
takes a temperature (whole °C, up to 275) instead of a power. *Heat and hold*
raises the target at 2 °C/s (`HOLD_RAMP_CC_S`) from the oven's temperature and keeps it
**until Stop; there is no time limit**. Press it again with another value to change the
temperature. Control is on TC1 with the same controller and safety checks as a profile,
so opening the door can trip "far below target and falling".

**Fan.** Type a speed (0–100 %) below *Manual power* and press *Start fan*; press it
again to apply a new speed while the fan runs. *Stop fan* stops it. The line below
shows what the inverter reports. The fan is fully manual: starting or stopping the
oven, a fault, or a restart of the ESP does not change it. The last speed the
inverter accepted is kept in flash and filled into the box when the page opens;
the fan still starts only with *Start fan*.

With *vary fan speed* ticked when *Start fan* is pressed, the speed swings by ±10 %
around the set value, for example 40 % ↔ 60 %, with a new value every 3 s
(`FAN_VARY_PCT`, `FAN_VARY_MS`). To end it, untick the box and press *Start fan*
again, or stop the fan. The inverter's ramps P09 and P10 must be at most about
10 s. Each change writes P102, which the inverter keeps only in RAM (checked by switching
it off and on), so this does not wear its flash.

**Settings** (button at the top) opens the controller parameters, for tuning after a
change of the oven: heating rate, two heat losses, room temperature, look-ahead, Kp
and Ti. They are saved in flash and used from the next run; during a run a change is
refused. *Fill in defaults* and *Save to ESP* returns to the values in
`app_config.h`. The safety limits are not there, they change only with the firmware.

**Profile semantics.** Time 0 is the moment you press Start. Between points
the target is a straight line; after the last point the heater turns off. A
profile that does not start at 0 s ramps from the oven's temperature at
Start. A run uses the profile as it was at Start; editing the table during a
run does not change it.

**The cooling phase.** With the door closed the oven cools at about 1 °C/s
near 245 °C, slower than a typical cooling slope, so it stays above the
target with the heater off. If it drops below the target, the heater adds
heat to follow the profile. Opening the door therefore fights the
controller: with the door wide open, even full power cannot hold the cooling
line. Either keep the door closed and let the profile set the cooling rate,
or end the profile at or just after the peak and open the door once the run
reports *finished*.

---

## Configuration

Everything you are expected to change is in `FW/main/app_config.h`.

### Network

These are the values used until something is set on the USB console
([above](#setting-up-the-network)). After that, changing them has no effect until
the console command `defaults`.

```c
#define WIFI_SSID           "YOUR_SSID"
#define WIFI_PASSWORD       "YOUR_PASSWORD"

#define WIFI_USE_STATIC_IP  1            /* 0 = DHCP */
#define WIFI_STATIC_IP      "192.168.1.50"
#define WIFI_STATIC_NETMASK "255.255.255.0"
#define WIFI_STATIC_GATEWAY "192.168.1.1"
#define WIFI_STATIC_DNS     "192.168.1.1"

#define HTTP_PORT           80
#define SAMPLE_HISTORY      2048         /* ~34 min at 1 Hz, ~48 kB RAM */
```

Choose a static address **outside the router's DHCP pool**, or the router may
eventually lease it to something else; the resulting address conflict looks
like random dropouts.

`SAMPLE_HISTORY` is how much the ESP itself remembers; see
[Data retention](#data-retention).

### Profile limits

```c
#define PROFILE_MAX_COUNT   20
#define PROFILE_MAX_POINTS  32
#define PROFILE_TEMP_MIN_C  (-20)
#define PROFILE_TEMP_MAX_C  500
#define PROFILE_MAX_TIME_S  36000
```

The firmware rejects a profile outside these limits, and the page reads them
back, so its input checks and Y-axis limits always match. Independently,
Start refuses any profile that comes within `CTRL_SAFETY_MARGIN_C` (5 °C) of
the safety cutoff.

### Controller and safety

```c
#define MODEL_HEAT_GAIN     4.1f        /* C/s at 100 % power */
#define MODEL_LOSS_K1       0.0021f
#define MODEL_LOSS_K2       0.0000064f
#define MODEL_AMBIENT_C     20.0f
#define MODEL_LEAD_S        10          /* feed-forward look-ahead */
#define CTRL_KP             0.025f      /* 2.5 % power per C of error */
#define CTRL_TI_S           80.0f       /* integral time */

#define CTRL_SAFETY_MAX_C       280
#define CTRL_NORISE_WINDOW_S    60
#define CTRL_NORISE_MIN_C       5
#define CTRL_DEVIATION_C        30
```

`MODEL_*`, `CTRL_KP` and `CTRL_TI_S` are only the defaults: values saved with the
page's *Settings* button win over them.

See [How the controller works](#how-the-controller-works) for what these mean
and where the numbers come from.

### Diagnostics — `FW/main/main.c`

```c
#define DIAG_RAW            0    /* 1 = print the converter registers */
```

With this set, every line of the console command `log` ends with registers 00h–0Fh of both converters
in hex. A healthy one starts with `1143` (the configuration) and the last byte
is the fault status. All `00` or all `ff` means the chip does not answer.

---

## How the controller works

### The oven model

Fitted to nine constant-power runs of the oven with the added heating
elements, from about 30 °C at 10 % and 30–100 % power
(`FW/data/reflow_log (1..9).csv`). The parts with the door open were not used.

| | |
|---|---|
| heating at full power | ~4.3 °C/s at 150 °C, ~3.9 °C/s at 200 °C, ~3.2 °C/s at 250 °C |
| heating at 50 % power | ~2.0 °C/s at 100 °C, ~1.5 °C/s at 150 °C, ~1.2 °C/s at 240 °C |
| heater lag | ~6 s in total |
| after switch-off at 280 °C | peaks within 1–2 s, 1–3 °C higher |
| natural cooling, door closed | ~0.9 °C/s at 245 °C, ~0.7 °C/s at 210 °C |

The logs fit a model with two thermal masses, the oven and the walls, which
soak up heat with a time constant of ~40 s. With `d = T − 20 °C`: gain
5.3 °C/s, loss `0.00273·d + 8.3e-6·d²`, typical error 0.7–3.5 °C per run.

The firmware model has one mass: `dT/dt = 4.1 · power − loss(T)`, with
`loss = K1·d + K2·d²`. Its gain and losses are the fitted ones divided by 1.3,
which accounts for the walls during a ramp and leaves the holding power
`loss / gain` unchanged: about 9 % at 150 °C and 20 % at 250 °C. These holding
powers are estimates, since no run was long enough to settle.

The older logs (`FW/P100_F60.csv`, `FW/P50_F60.csv`, `FW/delays.csv`) are from
the oven before the added elements and no longer apply.

### Each second

1. The target is read from the profile at the current run time.
2. **Feed-forward:** the model gives the power needed to follow the profile's
   slope over the next `MODEL_LEAD_S` (10 s), at the temperature it is
   heading for. Looking ahead compensates for the element lag. It is clamped
   to 0–100 %: in a cooling segment it would otherwise go negative and
   cancel the correction below.
3. **PI correction** on the TC1 error (2.5 % per °C, 80 s integral time), with
   the integral frozen while the output is saturated in the direction the
   error pushes.
4. The sum, clamped to 0–100 %, goes to the heater.

In simulation against the two-mass model this tracks typical profiles
(peaks of 215–245 °C) within about 4–6 °C up to the peak and hits the peak
within about 1 °C. With gain, lag or loss 20–40 % off, the peak stays within
about 2 °C.

The first profile run on this oven (`FW/data/test1.csv`, 230 °C peak) stayed
within 4 °C of the target from 20 s to the end of the peak hold, about 1–1.6 °C
rms per segment, and peaked at 231.5 °C using at most 52 % power. The holds
needed about 3 % more power than the model gives, which the PI part supplied.

The first run on the ESP32-C3 board (`FW/data/test2.csv`, 215 °C peak) used the
same gains. It lagged up to 6.8 °C in the first 30 s, then stayed within about
4 °C to the end of the peak hold, peaking at 215.7 °C with at most 72 % power. The
largest later error was 4 °C behind at the end of the 2.7 °C/s ramp to the peak.
The fan ran at 60 %; another speed changes the heating and may need other gains.

### Heater output

Time-proportioning in software: a 10 ms timer (one mains half-cycle at
50 Hz) steps through a 1 s window and holds IO10 high for the first part of
it. The zero-cross SSR switches whole half-cycles, so power has 1 % steps.

This deliberately does not use the ESP32's LEDC PWM. On the original ESP32,
`ledc_update_duty()` waits with interrupts disabled until the previous
update takes effect at the next PWM period; with a 1 s period that trips the
interrupt watchdog and resets the chip on boot.

### Safety

Any of these switches the heater off, shows a red banner on the page, and
latches until **Stop**:

| Trip | Applies in | Catches |
|---|---|---|
| TC1 reads `nan` | runs, manual | open or faulted probe, converter not answering |
| TC1 ≥ 280 °C | runs, manual | runaway |
| < 5 °C rise after 60 s at ≥ 95 % power | runs, manual | probe out of the oven, heater not heating |
| > 30 °C below target and falling | runs, rising or holding segments only | heater not heating |

The "below target" check is skipped in cooling segments, where being below
target is normal (for example with the door open).

Two further fail-offs do not depend on the control loop running:

- **Stale command:** the heater timer switches the output off if the
  controller has not updated it for 3 s.
- **Hung firmware:** the sampling task is watched by the task watchdog with
  panic enabled (set at runtime in `main.c`; `sdkconfig` has it print-only),
  so a hang resets the chip and the pull-down holds the SSR off.

In a run, a reversed probe reads falling temperatures while the oven heats, so the
no-rise or below-target check catches it. Only TC1 is used for control and
safety; TC2 is displayed and logged.

---

## Output

### Serial console

The console is quiet until the command `log`, which prints one line per second:

```
# time[s] T1[C] T1cold[C] T2[C] T2cold[C] SP[C] P[%]
   3.253    21.27    24.31    21.52    24.45      nan   0.0
   4.253    21.28    24.31    21.50    24.45      nan   0.0
```

Time is seconds since boot with millisecond resolution. `T1cold` and `T2cold`
are the cold junctions, measured inside the converters. `SP` is the
controller's target (`nan` outside a run) and `P` the heater power. A faulted
or unreadable channel prints `nan` so the column layout stays parseable, with
the reason logged alongside via `ESP_LOGW`. Controller events (start, finish,
faults) are logged with the `ctrl` tag.

Temperatures are formatted with **integer math, not `%f`**. ESP-IDF 6 uses
picolibc, whose `printf` is not guaranteed to include floating-point
conversion. The converter's 1/128 °C steps are rounded to 0.01 °C, far below
its noise.

### Web interface

- **Cards:** both temperatures, their difference, the target and the heater
  power, updated every second whether or not a run is going.
- **Sensor cards:** the cold-junction temperature is shown in small type after
  the temperature. The two flags are dimmed when fine and red when active:
  **OPEN** = thermocouple broken or not connected, **OV/UV** = input voltage
  below 0 V or above 3.3 V (the chip has one bit for both, so they cannot be
  told apart). A converter that does not answer shows *no response*.
- **Chart:** temperatures, the target (solid purple), the profile (dashed
  purple, editable) and heater power (grey area, right-hand 0–100 % axis).
  It records a **session**: it stays empty until *Start profile* or *Manual
  power*, and time 0 is that moment, so a run lines up with its profile. The
  session stays on the chart after the run ends, until the next start.
- **Axis fields:** Y min / Y max (−20 to 500 °C) and X window (seconds); empty
  means automatic.
- **Theme** (top right) switches between auto, light and dark; auto follows the
  system. Each browser remembers its own choice.
- **Pause** stops polling; **Download CSV** exports the session as
  `time_s, T1_C, T2_C, target_C, power_pct`. The file starts with the run's
  profile (name and points) in lines beginning with `#`. If the profile was changed
  since the run and its points are no longer known, a `#` line says so. The file is
  named after the PC's time at the download, `reflow_log_yyMMdd_hhmmss.csv`.

The page is self-contained — no CDN, no external fonts — because the ESP32
cannot proxy outside requests. It is served from flash via `EMBED_FILES`, so
changing it needs a rebuild and reflash.

### Data retention

| Where | Holds | Lost when |
|---|---|---|
| browser | the current session, up to 20,000 samples (~5.5 h, ~700 KB of CSV) | the page is reloaded or closed, or a new session starts |
| ESP RAM | the last `SAMPLE_HISTORY` samples (2048, ~34 min) | the ESP reboots |
| ESP flash | the saved profiles (up to 10, ~350 bytes each) and the last fan speed | — |

Reloading the page mid-run recovers what the ESP still holds of the session,
at most the last ~34 minutes. If the page is paused or disconnected for
longer than that, the missing stretch is lost and the chart has a gap. For a
normal run of a few minutes, keep the page open and download the CSV when it
finishes.

### HTTP API

```
GET /api/samples?since=<cursor>
```

```json
{
  "head": 1240,
  "first": 1200,
  "period_ms": 1000,
  "chip": "MAX31856",
  "tc": [{"cj": 2431, "open": 0, "ovuv": 0},
         {"cj": null, "open": 0, "ovuv": 0, "error": "no response"}],
  "ctl": {"state": "running", "power": 412, "run_s": 95, "duration_s": 300,
          "session_start_ms": 1105210},
  "fan": {"state": "running", "speed": 60, "vary": 10, "saved": 60, "fault": 0, "busy": false},
  "samples": [[1200345, 15125, 14950, 15000, 412], [1201345, 15150, null, 15030, 405]],
  "next": 1240
}
```

Each sample is `[t_ms, T1, T2, target, power]`. Temperatures are **integer
centi-degrees**, or `null` for a faulted channel (or, for the target, when no
run is active); power is per mille. Keeping integers on the wire keeps float
formatting out of the firmware entirely.

`tc` is the latest state of the two converters: cold junction in centi-degrees
(or `null`) and the fault flags. It has no history.

`fan.vary` is the swing in % around `speed`, 0 for a steady fan.
`fan.state` is `stopped`, `running` or `offline`, `fault` the inverter's fault
number (0 = none), `speed` the last speed it accepted since the ESP started, `saved` the one kept in
flash (absent if there is none).
Fan commands are only queued: `busy` is true until they are sent, and `error`
says why the last one failed.

`ctl.state` is `idle`, `manual`, `running`, `hold`, `done` or `fault`; `ctl.hold` is the
constant temperature in centi-degrees (only for such a session, also after Stop); a fault adds
`"reason"`. `session_start_ms` is on the same clock as `t_ms`.

The client passes back the `next` value it last received as its `since`
cursor, so it receives only new samples. A client that falls further behind
than the ring buffer holds is silently clamped to the oldest sample still
kept, and `first` tells it where it actually resumed. At most 600 samples are
returned per request; a client further behind issues another request.

```
POST /api/fan?cmd=start&speed=<0..100>[&vary=1]
POST /api/fan?cmd=stop
GET  /api/settings          controller parameters: value, default and limits
POST /api/settings          body: "key=value" lines; refused during a run
GET  /api/profile           active profile, list of all profiles, and the limits
POST /api/profile?id=N      save points; body: one "t_s,temp_cc" line per point
POST /api/profiles?cmd=select&id=N
POST /api/profiles?cmd=new             body: name line, then points (or none)
POST /api/profiles?cmd=rename&id=N     body: the new name
POST /api/profiles?cmd=delete&id=N
POST /api/control?cmd=start&id=N       refused if N is not the active profile
POST /api/control?cmd=stop
POST /api/control?cmd=manual&power=<0..100>
POST /api/control?cmd=hold&temp=<whole C>
```

Settings are integers in thousandths of the unit shown on the page
(`gain=4100` is 4.1 °C/s).

A refused command answers `409` with the reason as plain text (for example
`clear the fault with Stop first`).

---

## Source layout

```
FW/main/
  app_config.h       first-time network settings, history, profile limits, controller tuning  <- edit this
  main.c             pins, sampling loop, console, watchdog
  thermocouple.c/.h  MAX31856 driver: configuration, one-shot conversions, faults
  sample_store.c/.h  thread-safe ring buffer of samples
  controller.c/.h    profile runner, feed-forward + PI, safety trips
  ctrl_params.c/.h   controller parameters in NVS flash, defaults and limits
  fan.c/.h           fan inverter, Modbus RTU over RS485
  heater.c/.h        software time-proportioned SSR output, stale-command fail-off
  profile_store.c/.h named profiles in NVS flash, kept sorted by time
  wifi_sta.c/.h      station mode, static IP, auto-reconnect
  net_config.c/.h    network settings in NVS flash
  console.c/.h       commands on the USB serial port
  web_server.c/.h    HTTP server: samples, profile, control, settings
  index.html         the web interface, embedded into the binary
```

---

## Known issues and open items

- **Controller tuning is confirmed by two runs only** (`FW/data/test1.csv` on the
  old board, `FW/data/test2.csv` on the new one).
  More logged runs, with different profiles and loads, would show whether to
  adjust look-ahead, Kp and Ti (*Settings* on the page).
- **Only the open-TC1 safety trip has been tested on this oven.** Over-temperature,
  no-rise and below-target have not.
- **No calibration.** No per-channel offset or gain correction is applied.
  Two-point calibration (ice slurry at 0 °C, boiling water at 100 °C adjusted
  for altitude) would be the way in. Note that an offset measured at room
  temperature does not necessarily hold at 250 °C.
- **No TC1/TC2 cross-check.** A TC1 probe that falls out of the oven while
  reading plausibly is caught only by the no-rise trip, after up to 60 s at
  full power. Comparing against TC2 could catch it sooner.
- **Timebase is device uptime**, not wall-clock time; there is no RTC or
  SNTP. Fine for a reflow profile, less so for long-term logging.
- **WiFi credentials live in `app_config.h`**, which `.gitignore` keeps out of
  the repo; `app_config.h.example` is the template.
- **No OTA updates.** They would need a two-slot partition table and the flash
  size in `sdkconfig` raised from 2 MB to the module's real size.

---

## Roadmap

Done:

1. Two-channel measurement, console log, live web chart.
2. Profile editing in the browser, up to 20 named profiles in flash.
3. Heater / SSR output and profile-following control (feed-forward + PI).
4. Safety trips, stale-command fail-off, panicking task watchdog.
5. Fan control through the inverter (Modbus RTU over RS485).
6. Network setup on the USB console.
7. Controller parameters editable on the page.
8. Constant temperature without a profile.

Next:

1. Test the remaining safety trips.
2. Door servo.
3. Tune the controller from logged runs.
4. Optional: TC1/TC2 plausibility check; a second SSR for
   independent top/bottom elements if tuning shows the need.
