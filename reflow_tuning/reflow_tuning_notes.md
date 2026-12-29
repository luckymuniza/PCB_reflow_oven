# Reflow tuning notes

Date: 2026-12-24
Status: new profile proposed, **not tested yet**

## Update 2026-12-28: current state (replaces the profiles and targets below)

- **Paste:** TermoPasty Easy Print Sn62Pb36Ag2, 40 g, fine powder 15-25 µm, flux REL0.
  Datasheet: heating < 3 °C/s, soak 60-90 s typical, peak 210-220 °C, 30-60 s above
  melting (max 90 s), cooling max 6 °C/s. Store at 3-7 °C, max 6 months.
- **The 14 °C offset was air against PCB**, not a sensor error. It is not constant: the PCB
  was 5 °C colder than the air at 60 s and 22 °C hotter at 185 s (one run). So TC1 goes
  on the PCB and no offset is used.
- **Setup:** lower floor, TC1 pressed on the top of the PCB, fan 50 %. An uncovered ball
  read about 4 °C lower than one under Kapton. If the ball slips off the PCB, the
  controller overheats the board; no safety trip catches this.
- **Soak:** 150-180 °C for 60 s left many unfused balls. No soak was almost OK, 20 s at
  140-150 °C was OK.

### Paste tests with the short soak and without soak (2026-12-28)

Stencil 0.12 mm, parts 0603 to 2.54 mm pitch, finest pitch 0.65 mm. TC1 on a flat area, TC2
near the through holes. Logs in `FW/data/`: `reflow_log_261228_172404.csv` (soak),
`reflow_log_261228_175432.csv` (no soak).

| | 20 s soak | no soak |
|---|---|---|
| Profile | 0/30 10/30 90/140 110/150 145/210 155/210 165/170 | 0/30 10/30 120/210 130/210 140/170 |
| TC1 from 140 to 179 °C | 37 s | 24 s |
| Peak TC1 / TC2 | 210.5 / 217.6 °C | 210.9 / 218.8 °C |
| Above 179 °C, TC1 / TC2 | 40 / 46 s | 43 / 64 s |
| Result | far fewer balls than with the long soak | not much better; larger parts better |

In the no-soak run, pads with added flux were almost free of balls.

**Conclusion:** the profile is no longer the main cause. The flux of this paste is not enough for
the oxide on the fine powder, worst on small deposits. Keep the no-soak profile and do not
raise the peak: TC2 is already near 220 °C.

Next:

- [ ] Fresh paste with 25-45 µm powder (6 g syringe, AGT-023), same stencil and profile, no
  extra flux. Clean: the 40 g cartridge is oxidised or its powder too fine for air.
- [ ] If balls remain on small pads: 0.15 mm stencil (datasheet value above 0.5 mm pitch),
  then nitrogen or argon.
- Until then: a thin film of no-clean gel flux on the small pads.
- Check that TC1 stays on the PCB: after the no-soak peak it fell up to 47 °C below TC2, from
  the door's cold air or from lost contact.

### Old Chinese paste, and the paste for the boards (2026-12-28)

One trial with an old tin-lead paste (Mechanic, more than a year old) and the long soak. No
log was saved. It melted, but the balls joined into bigger ones. The area with the bigger
parts melted last and was the worst. Likely causes, not checked: weak old flux used up in the
soak, and that area being colder.

**Decision:** the boards are assembled with the Sn62Pb36Ag2 paste. Its flux washes off with
IPA, which also removes the loose balls; the flux of the Chinese paste is very hard to remove.

- Use the no-soak profile. Do one board first and check it before the rest.
- Wash soon after cooling with a soft brush, then rinse with fresh IPA. Flush under ICs and
  0603 parts. Keep IPA out of switches, relays, buzzers and connectors, and away from the hot
  oven. Let the board dry fully before power.
- Washing removes only loose balls. Check the 0.65 mm pins under magnification, and check for
  shorts from the supply rails to GND.

### Fan: steady against varying speed (2026-12-28)

Opposite corners of the PCB, one run each, 40-185 s, same profile:

| | steady 50 % | 50 ± 10 % |
|---|---|---|
| T2 - T1, mean | 2.2 °C | 1.7 °C |
| T2 - T1, largest | 3.2 °C | 2.9 °C |

The gain is too small to be sure of: the steady run started at 23 °C, the other at 42 °C.
The controller follows the profile equally well in both.

## Update 2026-12-27: check the 14 °C offset first

The offset below was measured on 2026-12-24, before the new board (MAX31856) ran.
The new board's temperatures agree with a DMM probe, so the offset may be gone. If
it was the difference between the probe and the PCB, it still applies.

1. Fix the TC1 tip to a scrap PCB with Kapton, with a small dot of paste next to it.
2. Run a profile and note the displayed temperature when the paste melts.
3. Melts at about 179 °C: the display is right, use the profile here. Melts at about
   165 °C: the offset is still there, use "New, to test" below.

Same profile without the offset (**not tested yet**):

```
0    30
10   30
80   124
150  154
190  214
200  214
230  154
290  64
```

- Keep the fan at 60 % (the controller gains were confirmed there) and change one
  thing at a time. Download the CSV after every run.
- With TC1 on the PCB the controller follows the board, which heats more slowly than
  the air: do the first run without good parts.
- `FW/data/test2.csv` (2026-12-26, peak 215 °C) followed its profile within about 4 °C
  after the first 35 s.
- Open: is the new solder another paste? Alloy or datasheet needed for peak and time
  above melting.

## Problem

- After reflow, the solder surface is covered with loose paste balls (looks like weld slag). They can be removed freely.
- The solder underneath is bumpy and not very shiny.
- Reflow was done in open air, no shielding gas.

## Known facts

- Paste: marked Sn63Pb36Ag2, probably Sn62Pb36Ag2 (63+36+2 = 101 %). Melting point about 179 °C.
- Paste expiry: 2027-04-05.
- The paste solders nicely with a soldering iron, so it melts well when heated quickly.
- Melting was seen at a displayed 165 °C (at 160 s), so the display reads about 14 °C low at that point. Needs calibration.
- The measured temperature follows the curve within 5 °C, except during cooling.
- Cooling is manual, by opening the door.

## Diagnosis (most likely, not confirmed)

Graping: the flux is used up before the solder melts, the powder on the surface oxidizes and cannot merge.

Main suspect is the old soak: displayed 150-165 °C is really about 164-179 °C, so the paste sat just below melting for 60 s. Open air may contribute, but tin-lead paste normally reflows well in air.

## Profiles (displayed temperatures)

### Old

| Time (s) | Temp (°C) |
|---|---|
| 0 | 30 |
| 10 | 30 |
| 100 | 150 |
| 160 | 165 |
| 175 | 205 |
| 185 | 205 |
| 195 | 180 |
| 225 | 25 |

### New, to test

```
0    30
10   30
80   110
150  140
190  200
200  200
230  140
290  50
```

The 14 °C offset is already included. Expected real values:

- Soak about 124-154 °C
- Peak about 214 °C
- About 50 s above melting

After calibration, recalculate these setpoints, otherwise the offset is applied twice.

### Target for Sn62Pb36Ag2 (real PCB temperature, paste datasheet takes priority)

| Phase | Target |
|---|---|
| Ramp | 1-2 °C/s up to ~120 °C |
| Soak | 120-160 °C for 60-90 s |
| Ramp to peak | 1-2 °C/s |
| Above 179 °C | 45-75 s |
| Peak | 205-220 °C |
| Cooling | 2-3 °C/s, max 4 °C/s |

## Manual cooling

1. At the end of the peak (200 s), heater off and open the door a few cm.
2. Do not bump or move the board until the display is below ~150 °C.
3. Below ~150 °C open the door fully; a small fan is fine.
4. Keep the total time above a displayed 165 °C under about 90 s.

## Next steps

- [ ] Fix the thermocouple firmly to a scrap PCB (Kapton) and calibrate. The 14 °C offset is from one point only and may differ at peak.
- [ ] Run the new profile on a scrap board with fresh paste; change nothing else.
- [ ] If balls remain, dot test: small paste dot on ceramic or bare FR4, heat quickly to ~210 °C.
  - One shiny ball with clear flux: paste is good, keep tuning the profile.
  - Many loose grains: paste is oxidized or dried out, replace it.
- [ ] If the dot test is clean but the oven still grapes, try inert gas.

## Repairing affected boards

Add gel flux, reheat to ~210-220 °C until the solder flows smooth, clean with IPA. Remove all loose balls (short circuit risk). They contain lead: wipe up wet, do not blow them off, wash hands.

## Shielding gas

- Argon works instead of nitrogen. Use pure argon (4.6 or better), not MIG mixes with CO2 or O2.
- Argon is heavier than air: feed at the bottom, vent at the top. It transfers heat less well, so re-check the profile.
- Target under 1000 ppm O2 at the board (1000 ppm = 0.1 % O2 = 99.9 % N2). Supply about 99.99 % gas, because the oven leaks.
- Purge first, then hold a low, gentle flow.
- For occasional use, buy a cylinder. At home, nitrogen can be generated with a PSA unit; membranes are marginal on purity.
- Safety: both gases are odorless asphyxiants. Ventilate and use an O2 monitor.
