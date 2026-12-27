# Reflow tuning notes

Date: 2026-12-24
Status: new profile proposed, **not tested yet**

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
