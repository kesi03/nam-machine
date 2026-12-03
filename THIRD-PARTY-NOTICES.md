# Third-party notices - nam-machine

Version 1.9.0. Original work: Copyright (c) 2026 Kester Simm, licensed under Apache-2.0
(see `LICENSE`). The firmware zip also contains the full text of the notices
below under `licenses/`, plus this file and the cheat sheet.

| Component | Licence | Notice in this repository |
| --- | --- | --- |
| TONE3000 example model and IR packages | per-tone licences | examples/README.md |
| Full wah voicings and bar-fly dual-rotor Leslie model (clean-room rewrite) | Apache-2.0 | firmware/nam-machine/wah_leslie.c; originally documented in `wah-wah/THIRD-PARTY-NOTICES.md` |
| KarPlusPlus pitch-scaled bass release concept (inspiration only, no code copied) | MIT | licenses/karplusplus/LICENSE |
| DaisySP KarplusString pitch-scaled damping concept (inspiration only, no code copied) | MIT | licenses/daisysp/LICENSE |
| VIBE FM SDK | Apache-2.0 | sdk/LICENSE and sdk/NOTICE |

The bass and upright release scaling in `firmware/nam-machine/guitar.c` was
inspired by the pitch-dependent string feedback described by Simon Weins'
KarPlusPlus (MIT, Copyright (c) 2020 Simon Weins) and is consistent with the
frequency-scaled damping in DaisySP's KarplusString (MIT, Copyright (c) 2020
Electrosmith, Corp; based on Plaits by Emilie Gillet). It is an independent,
static-memory implementation: no KarPlusPlus, DaisySP or Plaits source code is
bundled or copied.

The VIBE FM SDK is Copyright 2026 Sven Trogus (zvenson), Apache-2.0. "VIBE FM"
is a trademark of Sven Trogus; see `sdk/NOTICE` for the trademark note. Display
font glyphs in the SDK are JetBrains Mono and Archivo, SIL Open Font License 1.1.

The `sounds` value in `fmhub.json` describes every sound carried by this
repository and firmware. No other recorded audio is bundled.
