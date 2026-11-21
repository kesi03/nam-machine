# NAM CHAIN — Vibe FM firmware

NAM CHAIN is a Vibe FM firmware that chains up to **8 serial slots**. Each slot can load a `.nam` model (WaveNet or Linear) or a mono WAV impulse response (IR) from host media. No models or IRs are bundled with the firmware: put your own files on the host media and select them per slot.

## Features

- Up to 8 processing slots applied in series, with a real-time DSP guard that limits how many loaded slots may actually run.
- Supported model formats: Neural Amp Modeler `.nam` (WaveNet and Linear architectures) and mono WAV impulse responses.
- Optimized convolution, fully-connected, FIR and activation hot paths: single-slot output is bit-identical to the original implementation while using less CPU.
- Two static banks per slot with atomic publication: a bank is built and verified before it is swapped in, so the active bank is never left half-updated.
- Unsupported NAM architectures are rejected rather than silently mis-rendered.
- Parallel-audio safe: media, parsing, prewarm, and drawing never call into the audio path.
- A JSON chain config can load several slots at once, including levels and bypass state.
- Post-chain tone section: 3-band EQ (bass / middle / treble), noise gate, compressor, chorus / flanger / phaser, delay and reverb — all in static memory and parallel-audio safe.
- Tone3000-inspired **TONE** page with a response curve and three bipolar dB faders, plus a separate FX rack page.
- Editor page with chunked file upload and live slot/status feedback.

## Loading models

Put `.nam` files and mono `.wav` impulse responses on media the VIBE host can see, then press **K5** (or **MENU**) to browse. Select a source and folder, turn DATA/encoder 1 to choose a file, and press ENTER/DATA to load it into the selected slot. Files are read into a static 1 MB buffer; larger files are rejected.

In the plugin/browser host, dropping a `.wav` IR onto the device display loads it into the selected slot. The host only forwards audio files to firmwares, so `.nam`, `.json` and `.cfg` files are **not** delivered by drag-and-drop (they are treated as firmware installs); use the media browser or the Editor page upload for those.

## Chain config

Select any `.json`/`.cfg` file in the media browser to load an entire chain. Paths in the config are relative to the config file's folder, or start with a media source key (`usb`, `sd`, …) for an absolute media path. Each slot is built in its spare bank and published only after it parses, so the old sound keeps playing until the new one is ready.

```json
{
  "format": "nam-chain",
  "version": 1,
  "name": "Example rig",
  "chain": 4,
  "tone": { "bass": 2.5, "mid": -1.5, "treble": 3.0 },
  "fx": {
    "on": true,
    "gate": -55,
    "comp": 0.3,
    "mod_type": 0,
    "delay_mix": 0.2,
    "delay_ms": 380,
    "delay_fb": 0.3,
    "reverb_mix": 0.15,
    "reverb_room": 0.5
  },
  "slots": [
    { "file": "models/ts808.nam", "level": 1.0, "on": true },
    { "file": "models/plexi.nam", "level": 0.85, "on": true },
    { "file": "irs/greenback.wav", "level": 0.9, "on": true },
    { "file": "", "level": 1.0, "on": false }
  ]
}
```

See [`examples/nam-chain.json`](examples/nam-chain.json). `level` is linear gain 0..2; `on: false` bypasses the slot. `bypass: true` is accepted as the inverse of `on`. Missing `slots` entries stay empty; missing `chain` means all eight slots. The optional `tone` and `fx` objects set the post-chain EQ and effects; omitted keys keep their defaults. `mod_type` is 0 = off, 1 = chorus, 2 = flanger, 3 = phaser. All effects run **after** the NAM chain and before the output.

## DSP budget and DAW input

At 48 kHz, a 128-frame block leaves **2.67 ms** for audio. One typical WaveNet costs about 1.1 ms here, a full-length IR about 1.5 ms; **one WaveNet + one IR is safe**, and two WaveNets are the practical ceiling. Eight WaveNets cannot run in real time. The firmware estimates each loaded slot's cost and stops before the next slot when its budget is exceeded. The first active slot always runs; the SLOTS page shows `DSP OK` or `DSP n/m`, and the status line reports `DSP limit: n / m slots`. The saved config keeps the requested `chain`, so lowering the budget at a higher sample rate does not rewrite your patch. Reduce `chain` or bypass slots if you need a different tone, not just a different CPU limit.

In Reason 14 (and other DAWs), the pinned VIBE SDK exposes the plugin's audio input as the **instrument sidechain**, not as a track insert effect. Route the guitar track into the instrument's sidechain input; with no sidechain, this firmware has no internal sound source and outputs silence. The SDK also cannot report firmware latency to the DAW, and an effect variant that sits directly on a track's own signal is not available at this SDK revision. Delay or reverb enabled in `fx` adds intentional latency after the chain.

## Editor page and uploads

The ZIP contains a custom Editor page (`nam-chain.editor/`) with every parameter, the live slot names, and two ways to move files:

- **Upload** `.nam`, `.wav`, `.json`, `.cfg` or `.namchain.zip` files from the computer. Files are sent in 2 KB messages over `window.vibe.send()` into the same 1 MB static buffer the media loader uses; a `.json`/`.cfg` file applies as a chain config, and a package uploads every model into its mapped slot and then applies the saved EQ/FX settings. No host or network access is involved. Uploaded files are loaded into RAM and are **lost on power cycle or reload** unless you persist them.
- **Load from media**: type a host media path and press **LOAD CONFIG FROM MEDIA** or **LOAD MODEL INTO SLOT**.
- **Save patch to media** (persistent alternative): press **SAVE PATCH TO MEDIA** to write the current chain/EQ/FX state as a `nam-chain` config file on writable host media (in `VIBE FM/nam-chain/`). The saved config is remembered and automatically loaded on the next startup when media becomes available. You can also set a specific autoload config path with **SET AUTOLOAD PATH**.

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
  --config examples/nam-chain.json \
  --out plexi.namchain.zip
```

`--file [SLOT=]PATH` may be repeated up to eight times. The ZIP contains `manifest.json`, `nam-chain.json`, the models under `files/`, and a `README.txt`. Drop that ZIP onto the Editor page's upload control: it uploads each `.nam`/`.wav` into its target slot and applies the `chain`, `tone` and `fx` values from the config. You can also unpack it onto host media and load `nam-chain.json` from the media browser:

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

**MENU** (or encoder A) cycles **TONE → SLOTS → FX → MEDIA**. TONE is the default page: a response curve over three bipolar BASS / MIDDLE / TREBLE faders, with a strip that opens each effect.

| Control | TONE page | FX page | SLOTS page |
| --- | --- | --- | --- |
| F1–F3 | Select bass / mid / treble | Gate / Comp / Mod | Select slot 1–3 |
| F4 | Open FX page | Delay | Select slot 4 |
| F5 | Open SLOTS page | Reverb | Select slot 5 |
| F6 | Open media browser | Back to TONE | Select slot 6 |
| K1 | Reset EQ | Reset selected effect | Clear selected slot |
| K2 | Toggle all FX | Toggle selected effect | Bypass / unbypass slot |
| K3 / K4 | Lower / raise selected band | Lower / raise the main knob | Lower / raise slot level |
| Encoders 1–3 | Bass / mid / treble | The effect's knobs | Slot / level / chain |
| Encoder A | Cycle pages | Cycle pages | Cycle pages |

Shared controls: **K5** opens the media browser, **K6** enables all slots, **LEFT / RIGHT** moves the selection, **ENTER / DATA push** opens a folder or loads a file in the browser (and switches TONE ↔ FX), **RETURN** goes back one level, **REC** resets the current page, **STOP / PLAY** stops / starts the chain, **HOME** shows the control overview.

The Editor page lists every parameter (EQ bands, gate threshold, compressor amount, delay, modulation and reverb) alongside the slot controls, so a DAW or browser can automate the whole tone section.

## Build and validate locally

Clone the pinned Vibe SDK into `sdk`:

```sh
git clone https://github.com/Vibe-FM-SDK/vibe-fm-sdk.git sdk
git -C sdk checkout 2ac234088ee5e2da4503f380f3a167d253cc75d4
```

(`sh scripts/fetch-sdk.sh` does the same clone/update idempotently.)

Build the firmware from the repository root (`build.sh` changes directory to the SDK root, so the firmware path is relative to `sdk`):

```sh
sh sdk/tools/build.sh ../firmware/nam-chain
```

Validate the resulting WASM against the firmware manifest for 5 seconds:

```sh
node sdk/tools/vibe-check.mjs sdk/build/nam-chain.wasm --manifest firmware/nam-chain/firmware.json --seconds 5
```

The GitHub Action (`.github/workflows/build.yml`) runs the same build and validation on `ubuntu-latest` using **Zig 0.13.0** and Node 24, and uploads both `nam-chain.zip` and the raw `nam-chain.wasm` as the `nam-chain` artifact.

## License

Apache-2.0 — see [LICENSE](LICENSE). The firmware contains an allocation-free C implementation of the supported NAM layouts; NAM Core itself is not compiled into the WASM, and no model files are bundled.
