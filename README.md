# NAM CHAIN — Vibe FM firmware

NAM CHAIN is a Vibe FM firmware that chains up to **8 serial slots**. Each slot can load a `.nam` model (WaveNet or Linear) or a mono WAV impulse response (IR) from host media. No models or IRs are bundled with the firmware: put your own files on the host media and select them per slot.

## Features

- Up to 8 processing slots applied in series.
- Supported model formats: Neural Amp Modeler `.nam` (WaveNet and Linear architectures) and mono WAV impulse responses.
- Two static banks per slot with atomic publication: a bank is built and verified before it is swapped in, so the active bank is never left half-updated.
- Unsupported NAM architectures are rejected rather than silently mis-rendered.
- Parallel-audio safe: media, parsing, prewarm, and drawing never call into the audio path.

## Loading models

Put `.nam` files and mono `.wav` impulse responses on media the VIBE host can see, then press **K5** (or **MENU**) to browse. Select a source and folder, turn DATA/encoder 1 to choose a file, and press ENTER/DATA to load it into the selected slot. Files are read into a static 1 MB buffer; larger files are rejected.

## Controls

| Control | Action |
| --- | --- |
| F1–F6 | Select slot 1–6 |
| K1 | Clear the selected slot |
| K2 | Bypass / unbypass the selected slot |
| K3 / K4 | Lower / raise slot level |
| K5 | Open the media browser |
| K6 | Enable all slots |
| DATA / encoder 1 | Move through slots or media entries |
| ENTER / DATA push | Open a folder or load a highlighted file |
| RETURN | Up one folder / back to the chain view |
| MENU | Toggle chain and browser views |
| REC / STOP / PLAY | Reset levels / stop / start the chain |
| HOME | Control overview |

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

The GitHub Action (`.github/workflows/build.yml`) runs the same build and validation on `ubuntu-latest` using **Zig 0.13.0** and Node 20, and uploads `nam-chain.zip` as the `nam-chain` artifact.

## License

Apache-2.0 — see [LICENSE](LICENSE). The firmware contains an allocation-free C implementation of the supported NAM layouts; NAM Core itself is not compiled into the WASM, and no model files are bundled.
