# NAM MACHINE — Vibe FM firmware

NAM MACHINE is a Vibe FM firmware that chains up to **4 serial slots**. Each slot can load a `.nam` model (WaveNet or Linear) or a mono WAV impulse response (IR) from host media. No models or IRs are bundled with the firmware: put your own files on the host media and select them per slot.

The firmware id, folder, artifacts and VIBE tile are all **nam-machine** (`https://github.com/kesi03/nam-machine`). Older `nam-chain` configs and `.namchain.zip` packages are still accepted.

Current firmware version: **1.8.1**. The signal path is Instrument (+ Upright Slap on hard notes) / Body Resonator → resonant Pickup Simulator → Gate → Compressor → Auto-Wah → pre-chain EQ → four serial NAM/IR slots → Delay → Echo → Reverb. The built-in source choice is shown as **Instrument** in both the CUSTOM and STANDARD editors; the CUSTOM page has hard-coded **Instrument**, **Bass Style**, **Pickup**, **Upright Slap**, **Style** and seven-pedal FX selectors that work even when the host omits parameter choices. The CUSTOM Editor is context-aware: **Bass Style** appears only for Bass or Upright Bass, and **Upright Slap** only for Upright Bass. The DAW parameter ids and indices stay stable: `input_source` 13, `string_type` 14, `bass_style` 19, FX 20–36, pickup 37–39, so existing automation is preserved. Echo / Body are appended at 40–47, `style_preset` is 48, `pickup_voice` is 49 and Upright Slap is 50–53 (54 parameters in total).

## Features

- Built-in playable source: `input_source` defaults to `AUTO`, so keys and pads sound small Karplus-Strong strings through the chain immediately, while incoming host audio switches the same instance into processor mode. `EXTERNAL` / `KEYS` are explicit overrides. Guitar / 12 String / Mandolin use a shaped pick-noise exciter; **Bass** and **Upright Bass** play an octave below the keys and use broad, low-passed voices with no pick click. **Bass Style** adds Thumb, 2 Finger, Slap (a rockabilly snap) and Upright (a short woody double bass). Three virtual pickup taps are read from the delay line itself — Bridge, Middle and Neck — and coloured by a four-mode **Body Resonator** (Electric / Semi-Hollow / Acoustic) and a resonant **Pickup Voice** (Single Coil / P90 / Humbucker / Hot Humbucker) before the tone control and humbucker blend. Each note mixes two slightly detuned strings through a one-pole loop filter; the source controls are **Instrument**, **Pick Position**, **Damping**, **Brightness**, **Output Level**, **Bass Style** and the pickup controls.
- Upright slap: on **Upright Bass** only, notes above velocity 100/127 can add a short filtered-noise body knock through 90, 180 and 350 Hz shell modes before pickup simulation. Probability, level and **Warm / Woody / Tight** fingerboard tone are style-aware; electric Bass is unchanged. All four controls are static-memory, real-time safe and exposed to the DAW.
- Up to 4 processing slots applied in series, with a real-time DSP guard that limits how many loaded slots may actually run.
- Supported model formats: Neural Amp Modeler `.nam` (WaveNet and Linear architectures) and mono WAV impulse responses (16/24/32-bit PCM or 32-bit float, including odd-length files with a missing RIFF pad byte).
- Runtime sample-rate conversion: a 48 kHz `.nam` model loads and plays in a 44.1 kHz session (and other rate mismatches work too); the model runs at its trained rate and its output is converted to the host rate.
- Optimized convolution, fully-connected, FIR and activation hot paths: single-slot output is bit-identical to the original implementation while using less CPU.
- Two static banks per slot with atomic publication: a bank is built and verified before it is swapped in, so the active bank is never left half-updated.
- Unsupported NAM architectures are rejected rather than silently mis-rendered.
- Parallel-audio safe: media, parsing, prewarm, and drawing never call into the audio path.
- A JSON chain config can load several slots at once, including levels and bypass state.
- Guitar-rig FX: Gate, Compressor and Auto-Wah run before a 3-band EQ (bass / middle / treble, with `EQ On` bypass); algorithmic Delay (Slapback / Analog / Tape presets), a second **Echo** line (Analogue wow or damped Tape repeats) and Reverb run after the four NAM/IR slots. The Body Resonator colours the instrument before the pickup and the NAM/IR chain. All seven effects have their own enable toggle and DAW parameters, use static memory and are parallel-audio safe; idle long buffers are skipped until a note or audible tail wakes them.
- Style presets (**Clean, Blues, Rock, Jazz, Funk, Country, Metal, Acoustic**) set the instrument, pickup voice, body, upright slap and Gate / Comp / Wah / Delay / Echo / Reverb in one patch. **Custom** leaves the rig untouched. Presets never overwrite the EQ or the four NAM/IR slots.
- Global **Panic** switches all seven effects off without changing EQ or the NAM/IR slots.
- Tone3000-inspired **TONE** page, a seven-pedal coloured **FX** page and **PICKUP** / **SLAP** / **STYLE** sections in the CUSTOM Editor. The CUSTOM Editor follows the selected Instrument: Bass Style is shown only for **Bass** and **Upright Bass**, while Upright Slap is shown only for **Upright Bass**. Style-preset changes refresh the visibility too. The STANDARD Editor has cards for every effect plus pickup, upright slap and style settings; the device has an **FX** page with six footswitches, K1 = Body, K2 = delay preset and K6 = Panic.
- Editor page with chunked file upload and live slot/status feedback, including an Upright Slap panel. Loading a new ZIP clears all four slots first.

## Loading models

Put `.nam` files and mono `.wav` impulse responses on media the VIBE host can see, then press **K5** (or **MENU**) to browse. Select a source and folder, turn DATA/encoder 1 to choose a file, and press ENTER/DATA to load it into the selected slot. Files are read into a static 1 MB buffer; larger files are rejected.

In the plugin/browser host, dropping a `.wav` IR onto the device display loads it into the selected slot. The host only forwards audio files to firmwares, so `.nam`, `.json` and `.cfg` files are **not** delivered by drag-and-drop (they are treated as firmware installs); use the media browser or the Editor page upload for those.

## Chain config

Select any `.json`/`.cfg` file in the media browser to load an entire chain. Paths in the config are relative to the config file's folder, or start with a media source key (`usb`, `sd`, …) for an absolute media path. Each slot is built in its spare bank and published only after it parses, so the old sound keeps playing until the new one is ready.

```json
{
  "format": "nam-machine",
  "version": 1,
  "name": "Example rig",
  "style": "Blues",
  "chain": 4,
  "tone": { "on": true, "bass": 2.5, "mid": -1.5, "treble": 3.0 },
  "fx": {
    "gate_on": true, "gate_threshold": -54,
    "comp_on": true, "comp_threshold": -24, "comp_ratio": 3.0,
    "wah_on": true, "wah_sensitivity": 0.45, "wah_depth": 0.35,
    "delay_on": true, "delay_mix": 0.20, "delay_feedback": 0.25,
    "delay_time": 280, "delay_preset": 1,
    "reverb_on": true, "reverb_room": 0.45, "reverb_damp": 0.45,
    "reverb_mix": 0.18,
    "echo_on": true, "echo_mode": "Tape", "echo_time": 350,
    "echo_feedback": 0.35, "echo_mix": 0.25,
    "body_on": true, "body_type": "Semi-Hollow", "body_mix": 0.20
  },
  "guitar": {
    "type": "Guitar",
    "pick": "Middle",
    "style": "Thumb",
    "damping": 0.70,
    "brightness": 0.65,
    "level": 1.0,
    "pickup": "Bridge+Middle",
    "pickup_tone": 1.0,
    "humbucker": false,
    "voice": "P90",
    "body_on": true,
    "body_type": "Semi-Hollow",
    "body_mix": 0.20
  },
  "slap": {
    "on": true,
    "probability": 0.20,
    "level": 0.25,
    "tone": "Warm"
  },
  "slots": [
    { "file": "models/ts808.nam", "level": 1.0, "on": true },
    { "file": "models/plexi.nam", "level": 0.85, "on": true },
    { "file": "irs/greenback.wav", "level": 0.9, "on": true },
    { "file": "", "level": 1.0, "on": false }
  ]
}
```

See [`examples/nam-machine.json`](examples/nam-machine.json). `level` is linear gain 0..2; `on: false` bypasses the slot. `bypass: true` is accepted as the inverse of `on`. Missing `slots` entries stay empty; missing `chain` means all four slots. The older `nam-chain` / `nam-chain-config` formats and `nam-chain.json` filenames are still accepted. The optional `tone` object sets the **pre-chain** EQ, including `on: false` to bypass it. The optional `style` (or `style_preset`) is applied first: a name such as `Blues` or an index 0–8; `Custom` / 0 leaves the current rig untouched. The optional flat `fx` object then sets Gate / Comp / Auto-Wah / Delay / Echo / Reverb / Body by the same ids as the DAW parameters; booleans work for the seven enable keys, `delay_time` and `echo_time` are in ms, `comp_ratio` is 1..10, `delay_preset` is 0 = Slapback, 1 = Analog, 2 = Tape, `echo_mode` is `Analogue` / `Tape` or 0/1, `body_type` is `Electric` / `Semi-Hollow` / `Acoustic` or 0/2, and the remaining numbers are 0..1 (thresholds in dB). Old nested effect objects are still ignored. The optional `guitar` object sets the built-in source: `type` is `Guitar`, `Bass`, `12 String`, `Mandolin` or `Upright Bass`; `pick` is `Bridge`, `Middle` or `Neck` (thumb/finger placement on Bass); `style` is `Thumb`, `2 Finger`, `Slap` or `Upright`; `damping` / `brightness` are 0..1, `level` is 0..2, `pickup` is a mode name or 0..5, `pickup_tone` is 0..1 and `humbucker` is a boolean. `voice` (or `pickup_voice`) is `Single Coil`, `P90`, `Humbucker`, `Hot Humbucker` or 0..3. `body_on` / `body_type` / `body_mix` (or `body`) mirror the flat `fx` body keys and let a preset keep the whole instrument together. The optional top-level `slap` object sets the upright body-knock: `on` (or `enabled`), `probability` (or `prob`), `level` and `tone` (`Warm`, `Woody` or `Tight`, or 0..2); `probability` and `level` are 0..1. `guitar.slap`, `guitar.slap_*` and flat root `slap_*` aliases are accepted too, but a top-level `slap` object wins. Slap only fires on **Upright Bass** notes above velocity 100/127; electric Bass ignores it. Style patches set Country to `0.50 / 0.45 / Woody`, Jazz to `0.10 / 0.12 / Warm`, and other non-Custom styles to `0.20 / 0.25 / Warm`. Explicit config values are written after the style, so they win. With a non-Custom style, omitted keys inherit the preset; with `Custom` they keep the parser defaults. Older configs remain valid. Chain order is Instrument + Upright Slap / Body → Pickup → Gate / Comp / Auto-Wah → EQ → four NAM/IR slots → Delay → Echo → Reverb.

## DSP budget and DAW input

At 48 kHz, a 128-frame block leaves **2.67 ms** for audio. One typical WaveNet costs about 1.1 ms here, a full-length IR about 1.5 ms; **one WaveNet + one IR is safe**, and two WaveNets are the practical ceiling. Four WaveNets cannot run in real time. The firmware estimates each loaded slot's cost and stops before the next slot when its budget is exceeded. The first active slot always runs; the SLOTS page shows `DSP OK` or `DSP n/m`, and the status line reports `DSP limit: n / m slots`. The saved config keeps the requested `chain`, so lowering the budget at a higher sample rate does not rewrite your patch. Reduce `chain` or bypass slots if you need a different tone, not just a different CPU limit.

**Sound on first load:** `input_source` defaults to `AUTO` (value 0). Play the keys or pads and the built-in Karplus source runs through Body → Pickup → Gate → Comp → Auto-Wah → pre-chain EQ → the four NAM/IR slots → Delay → Echo → Reverb; no model or IR is needed to hear it. Two slightly detuned strings share an exciter per note. `Guitar`, `12 String` and `Mandolin` use a short, shaped pick burst. `Bass` and `Upright Bass` transpose an octave below the played keys and have no pick click: Bass offers Thumb, 2 Finger and Slap, while Upright is a short woody finger-style voice and also accepts Slap. `12 String` and `Mandolin` make the second string an octave higher, while `Guitar` and the basses use a small detune. Pick position shapes the excitation, damping sets the loop decay, brightness sets the loop filter and output level scales the source. The pickup selector reads Bridge / Middle / Neck taps directly from that same string; the voice adds a resonant peak and cable roll-off (single coil at 3.5/7 kHz, P90 at 2.8/6 kHz, humbucker at 2.2/5 kHz, hot humbucker at 2/4.5 kHz with +3 dB), the body adds four low band-pass modes, tone sweeps 500 Hz–12 kHz and the humbucker blend darkens the tapped signal. When audio appears on the host input instead, AUTO switches to that signal so the same instance works as an instrument or as a sidechain processor without a manual toggle. Notes/pads win while you play them. The built-in instrument is exposed as a menu on the plugin Editor's **INSTRUMENT** card (Guitar / Bass / 12 String / Mandolin / Upright Bass), with **Bass Style**, **Pickup**, **Pickup Voice**, **Style** and coloured FX cards alongside it; `input_source` is on the **INPUT** card. **EXTERNAL** (1) and **KEYS** (2) are explicit overrides, and the **SOURCE** button cycles the three modes. The Editor status shows the mode and the active source, e.g. `AUTO/EXTERNAL | PLAY | IN 27%`.

For guitar/IR use, leave `input_source` on `AUTO` and route the guitar track into the plugin's audio input. In Reason 14 (and other DAWs), the pinned VIBE SDK exposes that input as the **instrument sidechain**, not as a track insert effect: route the guitar track into the instrument's sidechain input. The firmware listens on both IN 1 and IN 2, so a sidechain wired to either input works, and it re-requests the audio input on startup and whenever `AUTO` or `EXTERNAL` is selected. With no notes and no sidechain audio, AUTO stays on the built-in keys source. The SDK also cannot report firmware latency to the DAW, and a true effect variant that sits directly on a track's own signal is not available at this SDK revision; the firmware therefore infers effect use from sidechain audio. IRs are trimmed of leading silence at load time to remove avoidable delay; the remaining latency is the DAW's buffer, which this SDK cannot report to the host, so mute the dry source or compensate in the DAW when monitoring.

## Editor page and uploads

The ZIP contains a custom Editor page (`nam-machine.editor/`) with an amp banner, hard-coded **Instrument**, **Bass Style**, **Pickup**, **Pickup Voice** and **Style** selectors, a seven-pedal coloured FX board (Gate / Comp / Auto-Wah / Delay / Reverb / Echo / Body) with footswitches and presets, **PANIC**, every other parameter, live slot names and two ways to move files. The **STANDARD** Editor cards also have a **PICK FOLDER** button; it opens the host's media-folder picker and then shows the media browser. STANDARD cards cannot accept direct file uploads, so `.nam`/`.wav`/`.zip` upload from the computer is only available on the **CUSTOM** page.

- **Upload** `.nam`, `.wav`, `.json`, `.cfg` or `.namchain.zip` files from the computer. Files are sent in 2 KB messages over `window.vibe.send()` into the same 1 MB static buffer the media loader uses; a `.json`/`.cfg` file applies as a chain config, and a package first clears all four slots, uploads every model into its mapped slot and then applies the saved chain, EQ, style, FX, guitar, body, pickup and slap settings. The style and delay preset are applied before explicit values, so saved settings win. The **CLEAR ALL** button does the same reset on its own. No host or network access is involved. Uploaded files are loaded into RAM and are **lost on power cycle or reload** unless you persist them.
- **Load from media**: type a host media path and press **LOAD CONFIG FROM MEDIA** or **LOAD MODEL INTO SLOT**.
- **Save patch to media** (persistent alternative): press **SAVE PATCH TO MEDIA** to write the current chain/EQ state as a `nam-machine` config file on writable host media (in `VIBE FM/nam-machine/`). The saved config is remembered and automatically loaded on the next startup when media becomes available. You can also set a specific autoload config path with **SET AUTOLOAD PATH**.

Saved configs store each slot's known host media file path. Slots that were loaded from media (or from a config on media) are restored from those files. Slots loaded only as RAM uploads have no persistent file path and are not embedded in the config, so for a fully persistent patch keep the `.nam`/`.wav` files on host media (for example with `nampack unpack`) and load/save the config from there. Loading a config from media also marks it as the last patch for autoload.

The firmware remains fully playable from the hardware layout without the Editor page. The page only sends bytes/parameters; parsing, prewarm and bank publication stay in the control flow.

## Packages and TONE3000

Use the Python CLI in [`tools/`](tools/README.md) to build a self-contained package. Install it once from the repository root:

```sh
python -m pip install -e ./tools
```

That provides the `nampack` command. You can also run the script directly as `python tools/nampack.py`.

```sh
nampack pack \
  --name "Plexi + Greenback" \
  --file 1=models/plexi.nam \
  --file 2=irs/greenback.wav \
  --config examples/nam-machine.json \
  --out plexi.namchain.zip
```

`--file [SLOT=]PATH` may be repeated up to four times. The ZIP contains `manifest.json` (pointing at `nam-machine.json`), the config, the models under `files/`, and a `README.txt`. Drop that ZIP onto the Editor page's upload control: it clears all four slots, uploads each `.nam`/`.wav` into its target slot and applies the `chain`, `tone`, `style`, flat `fx`, `guitar`, body, pickup and `slap` values from the config. The style is applied first; explicit body, voice, FX and slap values then override it. Slots the package does not fill stay empty and bypassed. Legacy packages that contain `nam-chain.json` load too. You can also unpack a package onto host media and load its config from the media browser:

```sh
nampack inspect plexi.namchain.zip
nampack unpack plexi.namchain.zip --out usb/namchain/
```

`nampack` can search TONE3000, list the files in a tone, download them, and keep a local library in sync.

### TONE3000 authentication

For direct API commands, create a secret key in your TONE3000 settings and set it as a Bearer credential:

```sh
export TONE3000_SECRET_KEY='t3k_cs_...'
```

Alternatively, use device login with your publishable key. `nampack login` prints a code and an activation URL, waits for you to approve it, then saves a refreshable token locally:

```sh
export TONE3000_CLIENT_ID='t3k_pub_...'
nampack login
```

You can also pass the publishable key directly with `nampack login --client-id t3k_pub_...`. The secret key is server-only: do not commit it or embed it in firmware. See [`tools/README.md`](tools/README.md) for the full CLI reference.

Then:

```sh
nampack search --query "plexi" --format nam
nampack models --tone 12345 --urls
nampack sync --tone 12345 --out ~/.cache/namchain/library
nampack library --out ~/.cache/namchain/library
nampack pack --name "JCM800 Rig" --tone 12345 \
  --file irs/greenback.wav --out jcm800.namchain.zip
```

`sync` downloads only missing or invalid files, records source URLs and SHA-256 hashes in `library.json`, and supports `--force` / `--prune`. `fetch` is the one-shot download command. A2 and other unsupported formats are skipped unless you explicitly list them with `models --all-files`.

This firmware supports A1 WaveNet / Linear NAM models and custom models, **not A2**. `nampack` defaults to A1 + custom and validates every file before packaging: models must be valid supported `.nam` JSON, IRs must be mono RIFF/WAVE, and each file must fit the firmware's 1 MB buffer. Respect the license attached to each TONE3000 tone. See [`tools/README.md`](tools/README.md) for the full CLI reference.

## Pages and controls

**MENU** (or encoder A) cycles **TONE → SOURCE → SLOTS → FX → MEDIA**. TONE is the default page: a response curve over three bipolar BASS / MIDDLE / TREBLE faders and an EQ on/off strip. SOURCE shows the six built-in string settings; SLOTS is the four-slot chain; FX is a seven-pedal board (six F-key pedals plus Body on K1); MEDIA is the host file browser.

| Control | TONE page | SOURCE page | SLOTS page | FX page |
| --- | --- | --- | --- | --- |
| F1–F3 | Select bass / mid / treble | Select type / pick / damping | Select slot 1–3 | Select Gate / Comp / Wah |
| F4 | Toggle EQ on / off | Select brightness | Select slot 4 | Select Delay |
| F5 | Open SOURCE page | Select output level | Back to TONE | Select Reverb |
| F6 | Open media browser | Open SLOTS page | Open media browser | Select Echo / Panic with K6 |
| K1 | Reset EQ bands | Reset string settings | Clear selected slot | Select Body pedal |
| K2 | Toggle EQ on / off | Cycle string type | Bypass / unbypass slot | Next delay preset |
| K3 / K4 | Lower / raise selected band | Lower / raise selected value | Lower / raise slot level | Lower / raise selected control |
| Encoders 1–3 | Bass / mid / treble | Type / pick / damping (F6 = style) | Slot / level / chain | Selected pedal controls |
| Encoder A | Cycle pages | Cycle pages | Cycle pages | Cycle pages |

Shared controls: **K5** opens the media browser, **K6** enables all slots except on the FX page where it is Panic, **LEFT / RIGHT** moves the selection, **ENTER / DATA push** toggles EQ on the TONE page, toggles the selected pedal on the FX page and opens a folder or loads a file in the browser, **Encoder B** toggles the selected pedal on the FX page, **RETURN** goes back one level, **REC** resets the current page, **STOP / PLAY** stops / starts the chain, **HOME** shows the control overview. With the default `input_source = AUTO`, **keys and pads pluck the built-in strings** through the whole rig, and incoming host audio is processed automatically (use `EXTERNAL` / `KEYS` in the Editor to force one).

The Editor exposes every parameter so a DAW or browser can automate the whole rig. Permanent indices are unchanged: `input_source` **13**, `string_type` **14**, `bass_style` **19**; the original FX are **20–36** (`gate_on`, `gate_threshold`, `comp_on`, `comp_threshold`, `comp_ratio`, `wah_on`, `wah_sensitivity`, `wah_depth`, `delay_on`, `delay_mix`, `delay_feedback`, `delay_time`, `delay_preset`, `reverb_on`, `reverb_room`, `reverb_damp`, `reverb_mix`); pickup controls are **37–39** (`pickup_mode`, `pickup_tone`, `pickup_humbucker`). Appended in 1.7.0: `echo_on` **40**, `echo_mode` **41** (0 = Analogue, 1 = Tape), `echo_time` **42**, `echo_feedback` **43**, `echo_mix` **44**, `body_on` **45**, `body_type` **46** (0 = Electric, 1 = Semi-Hollow, 2 = Acoustic), `body_mix` **47**, `style_preset` **48** (0 = Custom, 1 = Clean, 2 = Blues, 3 = Rock, 4 = Jazz, 5 = Funk, 6 = Country, 7 = Metal, 8 = Acoustic) and `pickup_voice` **49** (0 = Single Coil, 1 = P90, 2 = Humbucker, 3 = Hot Humbucker). Appended in 1.8.0: `slap_on` **50** (toggle), `slap_probability` **51** (0..1), `slap_level` **52** (0..1) and `slap_tone` **53** (0 = Warm, 1 = Woody, 2 = Tight). `bass_style` is 0 = Thumb, 1 = 2 Finger, 2 = Slap, 3 = Upright; `pickup_mode` is 0 = Bridge, 1 = Bridge+Middle, 2 = Middle, 3 = Middle+Neck, 4 = Neck, 5 = All 3. No earlier index has ever been renumbered.

## Build and validate locally

From the repository root, `sh scripts/build.sh` builds the firmware, packs `sdk/build/nam-machine.zip` and runs `vibe-check`. It also works on Windows: it maps `python3` to the real Python (the Microsoft Store stub cannot pack the ZIP) and sets `HOME` for `vibe-check`, without modifying the SDK.

A scripted check of the built-in source is in [`scripts/test-notes.json`](scripts/test-notes.json):

```sh
mkdir -p /tmp/nam-machine-test
node sdk/tools/wasmtest.mjs sdk/build/nam-machine.wasm scripts/test-notes.json /tmp/nam-machine-test
```

It should report a non-zero `peak` / `rms` and `"nan": 0`.

A scripted check of the pickup taps, bass octave, slap and upright voices is in [`scripts/test-voices.mjs`](scripts/test-voices.mjs):

```sh
node scripts/test-voices.mjs sdk/build/nam-machine.wasm
```

It renders each voice with FX and NAM/IR slots bypassed and checks that the neck tap is darker than the bridge, the basses play an octave below the same guitar note, and slap is brighter than thumb. It also checks Echo repeats and Tape darkening, Body resonance, pickup voices, upright slap (velocity gate, decay, Warm/Tight tone and electric-Bass isolation) and style-preset patches including slap defaults.

Clone the pinned Vibe SDK into `sdk`:

```sh
git clone https://github.com/Vibe-FM-SDK/vibe-fm-sdk.git sdk
git -C sdk checkout 2ac234088ee5e2da4503f380f3a167d253cc75d4
```

(`sh scripts/fetch-sdk.sh` does the same clone/update idempotently.)

Build the firmware from the repository root (`build.sh` changes directory to the SDK root, so the firmware path is relative to `sdk`):

```sh
sh sdk/tools/build.sh ../firmware/nam-machine
```

Validate the resulting WASM against the firmware manifest for 5 seconds:

```sh
node sdk/tools/vibe-check.mjs sdk/build/nam-machine.wasm --manifest firmware/nam-machine/firmware.json --seconds 5
```

The GitHub Action (`.github/workflows/build.yml`) runs the same build and validation on `ubuntu-latest` using **Zig 0.13.0** and Node 24, and uploads both `nam-machine.zip` and the raw `nam-machine.wasm` as the `nam-machine` artifact.

## License

Apache-2.0 — see [LICENSE](LICENSE). The firmware contains an allocation-free C implementation of the supported NAM layouts; NAM Core itself is not compiled into the WASM, and no model files are bundled.
