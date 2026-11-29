# nampack

`nampack.py` builds small, self-contained **NAM MACHINE packages**. A package is a
plain ZIP with:

- `manifest.json` – package metadata, slot mapping and SHA-256 hashes
- `nam-machine.json` – the firmware's normal chain config, pointing at files inside the ZIP
- `files/*.nam` – NAM models (A1 WaveNet / Linear only)
- `files/*.wav` – mono IR WAVs
- `README.txt` – human-readable summary

The Editor page can open the ZIP: it clears all four slots first, uploads each
model straight into its slot, then applies the chain, EQ and built-in string
settings. You can also `unpack` the ZIP onto host media and load
`nam-machine.json` from the media browser as usual. Legacy `nam-chain.json`
packages still load.

Only the Python standard library is needed (3.9+). Install the CLI from the
repository root to get the `nampack` command:

```sh
python -m pip install -e ./tools
nampack --help
```

From this folder the equivalent command is `python -m pip install -e .`. You
can also run the script without installing: `python tools/nampack.py --help`.
The examples below use the installed command.

## Local files

```sh
nampack pack \
  --name "Plexi + Greenback" \
  --file 1=models/plexi.nam \
  --file 2=irs/greenback.wav \
  --config examples/nam-machine.json \
  --out plexi.namchain.zip
```

`--file [SLOT=]PATH` may be repeated up to four times. Without `SLOT=`, files
are assigned to slots in order. `--config` optionally supplies the `chain`,
`tone` and `guitar` defaults; the generated `slots` list always comes from the
files you pass.

Inspect or extract a package:

```sh
nampack inspect plexi.namchain.zip
nampack unpack plexi.namchain.zip --out usb/namchain/
```

Check local files before packaging:

```sh
nampack validate models/*.nam irs/*.wav
```

The validator rejects files over 1 MB, unsupported NAM architectures (A2 is
not supported by this firmware), non-mono WAVs and malformed files.

## TONE3000

The TONE3000 commands use the documented v1 REST API. You need a TONE3000
account and either a **secret key** or an OAuth **publishable key**.

Simplest for a local command-line tool: create a secret key in your TONE3000
settings and export it:

```sh
export TONE3000_SECRET_KEY='t3k_cs_...'
```

Alternatively, use device login with your publishable key:

```sh
export TONE3000_CLIENT_ID='your-publishable-key'
nampack login
```

You can also pass it directly: `nampack login --client-id t3k_pub_...`.

`login` prints a code and URL, waits for you to approve it, then saves a token
to `~/.config/namchain/tone3000.json` with owner-only permissions. Tokens are
refreshed automatically. Override the token location with `NAMCHAIN_CONFIG`.

Find tones (`tones` is an alias for `search`):

```sh
nampack search --query "plexi" --format nam
```

List the actual downloadable files for a tone, including model URL (`files` is
an alias for `models`):

```sh
nampack models --tone 12345 --urls
nampack models \
  --tone https://www.tone3000.com/tones/some-tone-12345 \
  --architecture all --all-files
```

`--all-files` also shows formats the firmware cannot load, marked
`(unsupported)`. By default only A1/custom NAM models and WAV IRs are listed.

Download files once (`download` is an alias for `fetch`):

```sh
nampack fetch --tone 12345 --out cache/
nampack fetch \
  --tone https://www.tone3000.com/tones/some-tone-12345 \
  --out cache/
```

Keep a local library in sync. This stores files under `<out>/<tone-id>/` and
writes `library.json` with titles, source URLs, model metadata and SHA-256
hashes:

```sh
nampack sync --tone 12345 --out ~/.cache/namchain/library
nampack sync --tone 12345 --out ~/.cache/namchain/library --force
nampack sync --tone 12345 --out ~/.cache/namchain/library --prune
nampack library --out ~/.cache/namchain/library
```

Re-running `sync` skips valid cached files. `--force` re-downloads them, and
`--prune` removes files the tone no longer lists. `--limit N` caps the files per
tone. `list-synced` is an alias for `library`, and `--json` prints the raw index.

Build a package directly from a tone plus local IRs:

```sh
nampack pack \
  --name "JCM800 Rig" \
  --tone 12345 \
  --file irs/greenback.wav \
  --config examples/nam-machine.json \
  --out jcm800.namchain.zip
```

By default `--tone` requests **A1 + custom** models, which are the
architectures this firmware understands. A2-only tones cannot be used. Use
`--architecture all` only if you want to inspect what a tone contains; the
packer still validates and skips incompatible files.

## Package notes

- Each model must fit the firmware's 1 MB file buffer.
- ZIP entries are stored uncompressed by default so the Editor page does not
  need the browser's `DecompressionStream`. `--compress` is supported too.
- Package paths are validated: absolute paths and `..` are rejected.
- `inspect` prints the `manifest.json` hashes for provenance; `unpack` checks
  package paths but does not verify hashes. The Editor page validates file
  names and sizes when unpacking.
- TONE3000 model files keep their source metadata in the manifest for
  attribution. Respect each tone's license.
