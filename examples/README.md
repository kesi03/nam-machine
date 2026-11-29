# Example packages

These are ready-to-open `.namchain.zip` packages for NAM MACHINE **1.8.1** and
its Editor page. The CUSTOM Editor hides Bass Style for non-bass instruments and
Upright Slap for everything except Upright Bass. Each contains a TONE3000 NAM model in slot 1 and a mono IR in
slot 2; the other two slots are empty and bypassed. Every package now carries a flat
`fx` object plus `style`, `guitar.voice`, `guitar.body_*` and a canonical
`slap` object in `nam-machine.json`, and its `manifest.json` points at that
config. Opening a package clears all four slots first, so files from a previous
rig cannot linger in slots the new package does not fill.

**Style is applied first.** It sets the instrument, pickup voice, body, upright
slap and Gate / Comp / Auto-Wah / Delay / Echo / Reverb. The explicit guitar,
body, FX and `slap` values below are then written, so they win over the preset.
EQ and the four NAM/IR slots are never replaced by a style. Old packages
containing `nam-chain.json` still load, but keep their defaults for the new
features.

The `slap` object is active only when the instrument is **Upright Bass**; hard
notes above velocity 100/127 add a short filtered-noise body knock before the
pickup. Country / Rockabilly packages carry `0.50 / 0.45 / Woody`, Jazz carries
`0.10 / 0.12 / Warm`, and the remaining packages carry `0.20 / 0.25 / Warm`
(probability / level / tone). Guitar and electric-Bass packages include the
object for style completeness but no slap is heard until the instrument is
changed to Upright Bass.

Guitar and bass are deliberately kept in separate folders. Pedal-only captures
are in [`pedals/`](pedals/README.md).

## Guitar

| Package | Model | IR | Style · voice · body | Delay / Echo | EQ B/M/T (dB) | Tone |
|---|---|---|---|---|---|---|
| `blues.namchain.zip` | Fender Blues Jr Clean | 795115-G12M-Greenback-2x12-SM57 | Blues · Single Coil · Semi-Hollow | Analog 320 ms / Tape 420 ms | +2 / -1 / +3 | [40298](https://www.tone3000.com/tones/40298) |
| `rockabilly.namchain.zip` | M160 MIDDLE - T 6, I 11, M 12 | 690242-TF-56-TWEED-PRO-1X15-C15N-57-3---Enhanced | Country · Single Coil · Semi-Hollow | off / Analogue 180 ms | +1 / +1.5 / +2.5 | [54580](https://www.tone3000.com/tones/54580) |
| `punk.namchain.zip` | 82064-JCM800-2203---P5-B5-M5-T5-MV5-G4---AZG---700 | 339991-G12-65-Rode-NT1-260321 | Rock · Hot Humbucker · Electric | off / off | +1.5 / +3 / +4 | [1071](https://www.tone3000.com/tones/1071) |
| `soul.namchain.zip` | NEW VERSION \| Fender DRRI \| Clean \| SM57 + Royer R-121 + Room \| Full Rig | 220918-DELUXE-REVERB-OXFORD---BIG---48-24 | Clean · P90 · Semi-Hollow | off / Analogue 300 ms | +2 / +0 / +2.5 | [51649](https://www.tone3000.com/tones/51649) |
| `funk.namchain.zip` | Fender Black Face Twin Reberb 65 2x12 | 220918-DELUXE-REVERB-OXFORD---BIG---48-24 | Funk · Single Coil · Electric | off / Analogue 120 ms | +1 / -2 / +3.5 | [60006](https://www.tone3000.com/tones/60006) |
| `country.namchain.zip` | DRIIcrnch_v5_g7_Mv3_t4_m7_b3_p5_PR30 | 57436-1966-Deluxe-Reverb-1x12-Jensen-P12Q---MD421---Cone-Edge | Country · Single Coil · Acoustic | Slapback 260 ms / Tape 240 ms | +0.5 / +1 / +2.5 | [6237](https://www.tone3000.com/tones/6237) |
| `ska.namchain.zip` | JazzChorus120 | 774825-P10R-UR-4x10-SM57-2.75in-0.0in | Jazz · Single Coil · Electric | off / off | +1.5 / -1 / +3 | [60709](https://www.tone3000.com/tones/60709) |
| `reggae.namchain.zip` | SLAMMIN_RIVERA_M100_2_CARLTONE_VINTAGE | 220918-DELUXE-REVERB-OXFORD---BIG---48-24 | Clean · Single Coil · Semi-Hollow | Tape 380 ms / Tape 420 ms | +2 / -0.5 / +2 | [6612](https://www.tone3000.com/tones/6612) |

## Bass

| Package | Model | IR | Style · voice · body | Delay / Echo | EQ B/M/T (dB) | Tone |
|---|---|---|---|---|---|---|
| `blues.namchain.zip` | B15 - Bass Rider | 890204-PV215-Bottom-1 | Blues · P90 · Semi-Hollow | off / off | +3 / -1 / +1 | [58684](https://www.tone3000.com/tones/58684) |
| `rockabilly.namchain.zip` | 73314-V-AMP---ROCK-CLASSIC---G3.0 | 125235-Bass-Cab-Sim-2 | Country · Single Coil · Acoustic (slap upright) | Slapback 140 ms / Analogue 160 ms | +2.5 / +0.5 / +1.5 | [2552](https://www.tone3000.com/tones/2552) |
| `punk.namchain.zip` | GK BASS .75  POS | 692921-Darkglass-DG212NE-Beta52A | Rock · Humbucker · Electric | off / off | +2.5 / +1.5 / +2 | [49399](https://www.tone3000.com/tones/49399) |
| `soul.namchain.zip` | EHX Bass Soul Food - Blend 100%, Drive 75% | 671361-PF112HLF_SM57_cap_edge_0.75inch_45deg | Clean · P90 · Semi-Hollow | off / off | +3 / -0.5 / +1.5 | [28516](https://www.tone3000.com/tones/28516) |
| `funk.namchain.zip` | MESA BASS 800D - SEND - ROUND R AND B | 692921-Darkglass-DG212NE-Beta52A | Funk · Single Coil · Electric (slap) | off / Analogue 100 ms | +2.5 / -1.5 / +2.5 | [54647](https://www.tone3000.com/tones/54647) |
| `country.namchain.zip` | AMPEG SVT-4 PRO ROCK | 890204-PV215-Bottom-1 | Country · P90 · Semi-Hollow | Slapback 180 ms / off | +3 / +0 / +1.5 | [6629](https://www.tone3000.com/tones/6629) |
| `ska.namchain.zip` | SWR MIC NAM capture | 125235-Bass-Cab-Sim-2 | Jazz · Single Coil · Electric (slap) | off / off | +2 / -0.5 / +2 | [65737](https://www.tone3000.com/tones/65737) |
| `reggae.namchain.zip` | GK MBS150 - Walking Bass | 671361-PF112HLF_SM57_cap_edge_0.75inch_45deg | Clean · P90 · Semi-Hollow | Tape 400 ms / Tape 450 ms | +4 / -1 / +1 | [44707](https://www.tone3000.com/tones/44707) |

Open a package by dropping it onto the Editor page's ZIP upload control,
or unpack it onto host media and load `nam-machine.json` from the firmware.
The Editor also has a NEXT STYLE button beside its Style selector, and the
device's FX page has six footswitches with **K1** selecting the Body pedal and
**K6** as Global Panic.

Models and IRs come from TONE3000; follow the license attached to each tone.
