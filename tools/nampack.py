#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""nampack - build and inspect NAM MACHINE packages.

A package is a plain ZIP containing:

    manifest.json      package metadata and file hashes
    nam-machine.json   the firmware chain config, using paths inside the ZIP
    files/*.nam        NAM models (A1 WaveNet / Linear only)
    files/*.wav        mono IR WAVs
    README.txt         human-readable notes

The Editor page can unpack a package and upload each model into its slot, then
apply the chain, EQ and built-in string settings. Packages can also be unpacked onto host media,
where the firmware's media browser loads nam-machine.json normally. Legacy
nam-chain.json configs and packages are still accepted.

TONE3000 commands use the documented v1 REST API. A token can come from
--token, TONE3000_TOKEN, TONE3000_ACCESS_TOKEN, TONE3000_SECRET_KEY, or from
`nampack login` (saved under ~/.config/namchain/tone3000.json).

Examples:
    nampack pack --name "Plexi + Greenback" \
        --tone 12345 --file irs/greenback.wav --out plexi.namchain.zip

    nampack fetch --tone https://www.tone3000.com/tones/foo-12345 \
        --out cache/

    nampack unpack plexi.namchain.zip --out usb/namchain/

    nampack models --tone 12345 --urls
    nampack sync --tone 12345 --out ~/.cache/namchain/library
    nampack library --out ~/.cache/namchain/library
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

API = os.environ.get("TONE3000_API", "https://www.tone3000.com/api/v1").rstrip("/")
MAX_FILE = 1024 * 1024
SUPPORTED_ARCH = {"WaveNet", "Linear"}
CONFIG_DIR = Path(os.environ.get("NAMCHAIN_CONFIG", Path.home() / ".config" / "namchain"))
TOKEN_FILE = CONFIG_DIR / "tone3000.json"
LIBRARY_DIR = Path(
    os.environ.get("NAMCHAIN_LIBRARY", Path.home() / ".cache" / "namchain" / "library")
)
USER_AGENT = "namchain-nampack/1.0"


class PackError(Exception):
    pass


def info(msg: str) -> None:
    print(msg, file=sys.stderr)


def slugify(text: str, limit: int = 60) -> str:
    text = re.sub(r"[^\w.-]+", "-", str(text), flags=re.UNICODE).strip("-.")
    return (text or "model")[:limit]


def safe_rel(path: str) -> str:
    path = str(path).replace("\\", "/").strip()
    if not path or path.startswith("/") or re.match(r"^[A-Za-z]:", path):
        raise PackError(f"unsafe package path: {path!r}")
    parts = []
    for part in path.split("/"):
        if not part or part == ".":
            continue
        if part == "..":
            raise PackError(f"unsafe package path: {path!r}")
        parts.append(part)
    if not parts:
        raise PackError("empty package path")
    return "/".join(parts)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        raise PackError(f"cannot read {path}: {exc}") from exc


def write_json(path: Path, obj: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


# ---------------------------------------------------------------------------
# validation
# ---------------------------------------------------------------------------

def validate_nam(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) > MAX_FILE:
        raise PackError(f"{path.name}: {len(data)} bytes exceeds the firmware's 1 MB limit")
    try:
        doc = json.loads(data.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise PackError(f"{path.name}: not valid .nam JSON: {exc}") from exc
    arch = doc.get("architecture")
    if arch not in SUPPORTED_ARCH:
        raise PackError(
            f"{path.name}: architecture {arch!r} is not supported (need WaveNet or Linear)"
        )
    if not isinstance(doc.get("config"), dict) or not isinstance(doc.get("weights"), list):
        raise PackError(f"{path.name}: missing config or weights")
    version = str(doc.get("version", ""))
    if version.startswith("2"):
        raise PackError(f"{path.name}: NAM A2 is not supported by this firmware")
    meta = doc.get("metadata") or {}
    return {
        "title": str(meta.get("name") or path.stem),
        "architecture": arch,
        "version": version,
        "weights": len(doc["weights"]),
        "size": len(data),
    }


def validate_wav(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) > MAX_FILE:
        raise PackError(f"{path.name}: {len(data)} bytes exceeds the firmware's 1 MB limit")
    if len(data) < 12 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise PackError(f"{path.name}: not a RIFF/WAVE file")
    end = min(len(data), struct.unpack_from("<I", data, 4)[0] + 8)
    pos, fmt, have_data = 12, None, False
    while pos + 8 <= end:
        cid = data[pos:pos + 4]
        size = struct.unpack_from("<I", data, pos + 4)[0]
        body = pos + 8
        if body + size > end:
            break
        if cid == b"data" and size > 0:
            have_data = True
        if cid == b"fmt " and size >= 16:
            tag, channels, rate = struct.unpack_from("<HHI", data, body)
            bits = struct.unpack_from("<H", data, body + 14)[0]
            if tag == 0xFFFE and size >= 40:
                tag = struct.unpack_from("<I", data, body + 24)[0]
                bits = struct.unpack_from("<H", data, body + 18)[0]
            fmt = (tag, channels, rate, bits)
            if channels != 1:
                raise PackError(f"{path.name}: IR must be mono, got {channels} channels")
            if not ((tag == 1 and bits in (16, 24, 32)) or (tag == 3 and bits == 32)):
                raise PackError(f"{path.name}: unsupported WAV format {tag}/{bits}-bit")
        pos = body + size + (size & 1)
    if not fmt:
        raise PackError(f"{path.name}: no fmt chunk")
    if not have_data:
        raise PackError(f"{path.name}: no data chunk")
    return {
        "title": path.stem,
        "format": "wav",
        "sample_rate": fmt[2],
        "bits": fmt[3],
        "size": len(data),
    }


def validate_file(path: Path) -> dict:
    if not path.is_file():
        raise PackError(f"not a file: {path}")
    suffix = path.suffix.lower()
    if suffix == ".nam":
        return validate_nam(path)
    if suffix == ".wav":
        return validate_wav(path)
    raise PackError(f"{path.name}: expected .nam or .wav")


# ---------------------------------------------------------------------------
# TONE3000 API
# ---------------------------------------------------------------------------

def load_saved_token() -> dict | None:
    try:
        return json.loads(TOKEN_FILE.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None


def save_token(data: dict) -> None:
    if "expires_at" not in data and data.get("expires_in"):
        data["expires_at"] = time.time() + float(data["expires_in"])
    CONFIG_DIR.mkdir(parents=True, exist_ok=True)
    TOKEN_FILE.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    try:
        TOKEN_FILE.chmod(0o600)
    except OSError:
        pass


def post_form(path: str, fields: dict, token: str | None = None) -> dict:
    body = urllib.parse.urlencode(fields).encode("utf-8")
    headers = {"User-Agent": USER_AGENT, "Content-Type": "application/x-www-form-urlencoded"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(API + path, data=body, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            return json.loads(res.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", "replace")
        raise PackError(f"TONE3000 {path} failed ({exc.code}): {detail[:400]}") from exc
    except urllib.error.URLError as exc:
        raise PackError(f"cannot reach TONE3000: {exc}") from exc


def api_get(path: str, token: str, params: dict | None = None) -> dict:
    url = API + path
    if params:
        url += "?" + urllib.parse.urlencode({k: v for k, v in params.items() if v is not None})
    req = urllib.request.Request(
        url, headers={"Authorization": f"Bearer {token}", "User-Agent": USER_AGENT}, method="GET"
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            return json.loads(res.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", "replace")
        raise PackError(f"TONE3000 {path} failed ({exc.code}): {detail[:400]}") from exc
    except urllib.error.URLError as exc:
        raise PackError(f"cannot reach TONE3000: {exc}") from exc


def absolute_url(url: str) -> str:
    """Accept absolute model URLs and URLs relative to the API origin."""
    if not url:
        raise PackError("model has no download URL")
    parts = urllib.parse.urlsplit(url)
    if parts.scheme and parts.netloc:
        return url
    base = urllib.parse.urlsplit(API)
    origin = f"{base.scheme}://{base.netloc}"
    return origin + url if url.startswith("/") else API.rstrip("/") + "/" + url


def download_url(url: str, token: str, dest: Path) -> None:
    url = absolute_url(url)
    req = urllib.request.Request(
        url, headers={"Authorization": f"Bearer {token}", "User-Agent": USER_AGENT}, method="GET"
    )
    try:
        with urllib.request.urlopen(req, timeout=90) as res, dest.open("wb") as out:
            while True:
                chunk = res.read(65536)
                if not chunk:
                    break
                out.write(chunk)
    except urllib.error.HTTPError as exc:
        raise PackError(f"model download failed ({exc.code}): {exc.reason}") from exc
    except urllib.error.URLError as exc:
        raise PackError(f"cannot download model: {exc}") from exc


def resolve_token(args) -> str:
    token = (
        getattr(args, "token", None)
        or os.environ.get("TONE3000_TOKEN")
        or os.environ.get("TONE3000_ACCESS_TOKEN")
        or os.environ.get("TONE3000_SECRET_KEY")
    )
    if token:
        return token
    saved = load_saved_token()
    if saved:
        expires = float(saved.get("expires_at", 0))
        if expires and time.time() < expires - 60 and saved.get("access_token"):
            return saved["access_token"]
        client_id = saved.get("client_id") or getattr(args, "client_id", None)
        if saved.get("refresh_token") and client_id:
            try:
                fresh = post_form(
                    "/oauth/token",
                    {
                        "grant_type": "refresh_token",
                        "refresh_token": saved["refresh_token"],
                        "client_id": client_id,
                    },
                )
                fresh.setdefault("client_id", client_id)
                save_token(fresh)
                return fresh["access_token"]
            except PackError as exc:
                info(f"token refresh failed: {exc}")
    raise PackError(
        "no TONE3000 token; run `nampack login`, or set TONE3000_TOKEN "
        "(an access token or secret key)"
    )


def tone_id(value: str) -> int:
    value = str(value).strip()
    if value.isdigit():
        return int(value)
    match = re.search(r"/tones/[^/?#]*?(\d+)(?:[/?#]|$)", value)
    if not match:
        match = re.search(r"[?&]tone_id=(\d+)", value)
    if match:
        return int(match.group(1))
    raise PackError(f"cannot find a tone id in {value!r}")


def model_extension(model: dict, tone: dict) -> str:
    fmt = str(tone.get("format") or "").lower()
    suffix = Path(urllib.parse.urlparse(str(model.get("model_url", ""))).path).suffix.lower()
    if suffix:
        return suffix
    if fmt == "ir":
        return ".wav"
    return ".nam"


def architectures_for(args) -> list[str]:
    """The architecture filter used for a TONE3000 tone's model list."""
    arch = getattr(args, "architecture", "a1")
    if arch == "a1":
        return ["1", "custom"]
    if arch == "all":
        return ["1", "2", "custom"]
    return [arch]


def tone_models(tid: int, token: str, architectures: list[str]) -> tuple[dict, list[dict]]:
    """Fetch a tone and its models, de-duplicated across architecture queries."""
    tone = api_get(f"/tones/{tid}", token)
    models: list[dict] = []
    for arch in architectures:
        result = api_get(
            "/models", token, {"tone_id": tid, "page_size": 300, "architecture": arch}
        )
        models.extend(result.get("data", []))
    seen: set = set()
    unique = []
    for model in models:
        mid = model.get("id")
        if mid in seen:
            continue
        seen.add(mid)
        unique.append(model)
    return tone, unique


def compatible_extension(model: dict, tone: dict, args, mid) -> str | None:
    """Return .nam/.wav for firmware-compatible files, else None."""
    ext = model_extension(model, tone)
    if ext not in (".nam", ".wav"):
        return None
    arch = model.get("architecture_version")
    if ext == ".nam" and getattr(args, "architecture", "a1") == "a1" and str(arch) not in (
        "None", "1", "custom", ""
    ):
        return None
    return ext


def download_file(url: str, token: str, dest: Path) -> None:
    """Download to a temporary file so a failed transfer never leaves a partial cache file."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_name(dest.name + ".part")
    try:
        info(f"downloading {dest.name}")
        download_url(url, token, tmp)
        tmp.replace(dest)
    finally:
        if tmp.exists():
            tmp.unlink()


def fetch_tone(args, tid: int, token: str, out: Path) -> list[dict]:
    out.mkdir(parents=True, exist_ok=True)
    tone, models = tone_models(tid, token, architectures_for(args))
    title = tone.get("title") or f"tone-{tid}"
    entries = []
    for model in models:
        if getattr(args, "limit", None) and len(entries) >= args.limit:
            break
        mid = model.get("id")
        ext = compatible_extension(model, tone, args, mid)
        if not ext:
            continue
        arch_version = model.get("architecture_version")
        name = slugify(model.get("name") or f"model-{mid}")
        dest = out / f"{mid}-{name}{ext}"
        if not dest.exists():
            download_file(str(model.get("model_url") or ""), token, dest)
        try:
            meta = validate_file(dest)
        except PackError as exc:
            info(f"skipping {dest.name}: {exc}")
            continue
        entries.append(
            {
                "path": dest,
                "title": meta.get("title") or model.get("name") or f"model-{mid}",
                "model_id": mid,
                "architecture": arch_version,
                "content_hash": model.get("content_hash"),
                "kind": "nam" if ext == ".nam" else "wav",
            }
        )
    if not entries:
        raise PackError(f"no firmware-compatible models found for tone {tid} ({title})")
    return entries


# ---------------------------------------------------------------------------
# package building
# ---------------------------------------------------------------------------

def parse_file_arg(value: str, index: int) -> tuple[int | None, Path]:
    slot = None
    text = value
    match = re.match(r"^(\d+)\s*=\s*(.+)$", value)
    if match:
        slot = int(match.group(1))
        text = match.group(2)
    if slot is not None and not (1 <= slot <= 8):
        raise PackError(f"slot must be 1..8: {value}")
    return slot, Path(text).expanduser()


def collect_entries(args, token: str | None) -> list[dict]:
    entries: list[dict] = []
    used_slots = set()

    if getattr(args, "tone", None):
        if not token:
            raise PackError("a TONE3000 token is needed for --tone")
        cache = Path(args.cache).expanduser()
        for raw in args.tone:
            tid = tone_id(raw)
            fetched = fetch_tone(args, tid, token, cache / str(tid))
            for entry in fetched:
                entry["source"] = {
                    "type": "tone3000",
                    "tone_id": tid,
                    "model_id": entry.get("model_id"),
                    "url": f"https://www.tone3000.com/tones/{tid}",
                }
                entries.append(entry)

    for raw in getattr(args, "file", []) or []:
        fixed_slot, path = parse_file_arg(raw, len(entries) + 1)
        if fixed_slot is not None:
            if fixed_slot in used_slots:
                raise PackError(f"slot {fixed_slot} used more than once")
            used_slots.add(fixed_slot)
        meta = validate_file(path)
        entries.append(
            {
                "path": path,
                "title": meta.get("title") or path.stem,
                "kind": "nam" if path.suffix.lower() == ".nam" else "wav",
                "slot": fixed_slot,
            }
        )

    if not entries:
        raise PackError("nothing to package: use --file and/or --tone")

    next_slot = 1
    for entry in entries:
        if entry.get("slot") is None:
            while next_slot in used_slots:
                next_slot += 1
            entry["slot"] = next_slot
            used_slots.add(next_slot)
    if len(entries) > 4:
        raise PackError(f"{len(entries)} files given, but the firmware has only 4 slots")
    if max(e["slot"] for e in entries) > 4:
        raise PackError("slot number above 4")
    return entries


def build_config(args, entries: list[dict], sources: list[dict]) -> dict:
    cfg = {
        "format": "nam-machine",
        "version": 1,
        "name": args.name or "NAM Machine Package",
        "chain": args.chain or max(e["slot"] for e in entries),
    }
    if args.config:
        base = json.loads(read_text(Path(args.config).expanduser()))
        for key in ("name", "chain", "tone", "guitar"):
            if key in base:
                cfg[key] = base[key]
        if args.name:
            cfg["name"] = args.name
        if args.chain:
            cfg["chain"] = args.chain
    if sources:
        cfg["source"] = sources[0] if len(sources) == 1 else sources

    slots = [
        {"file": "", "level": 1.0, "on": False} for _ in range(4)
    ]
    for entry in entries:
        src = Path(entry["path"])
        suffix = src.suffix.lower()
        base = slugify(Path(entry["title"]).stem or src.stem)
        rel = f"files/{base}{suffix}"
        used = 2
        while any(s["file"] == rel for s in slots):
            rel = f"files/{base}-{used}{suffix}"
            used += 1
        entry["rel"] = rel
        slots[entry["slot"] - 1] = {
            "file": rel,
            "level": 1.0,
            "on": True,
            "title": entry["title"],
        }
    cfg["slots"] = slots
    return cfg


def build_manifest(args, cfg: dict, entries: list[dict], digests: dict[str, str]) -> dict:
    files = []
    for entry in entries:
        files.append(
            {
                "path": entry["rel"],
                "slot": entry["slot"],
                "kind": entry["kind"],
                "title": entry["title"],
                "sha256": digests[entry["rel"]],
                "source": entry.get("source"),
                "model_id": entry.get("model_id"),
                "architecture": entry.get("architecture"),
                "content_hash": entry.get("content_hash"),
            }
        )
    return {
        "format": "nam-machine-package",
        "version": 1,
        "name": cfg["name"],
        "chain": cfg["chain"],
        "config": "nam-machine.json",
        "files": files,
        "source": cfg.get("source"),
        "firmware": "nam-machine",
    }


def cmd_pack(args) -> None:
    token = resolve_token(args) if (args.tone or getattr(args, "search", None)) else None
    entries = collect_entries(args, token)
    sources = [e["source"] for e in entries if e.get("source")]
    cfg = build_config(args, entries, sources)

    seen_rel = set()
    payloads: dict[str, bytes] = {}
    digests: dict[str, str] = {}
    for entry in entries:
        rel = safe_rel(entry["rel"])
        if rel in seen_rel:
            raise PackError(f"duplicate package path: {rel}")
        seen_rel.add(rel)
        data = Path(entry["path"]).read_bytes()
        if len(data) > MAX_FILE:
            raise PackError(f"{rel}: over 1 MB")
        payloads[rel] = data
        digests[rel] = sha256_bytes(data)

    manifest = build_manifest(args, cfg, entries, digests)
    out = Path(args.out).expanduser()
    out.parent.mkdir(parents=True, exist_ok=True)
    compression = zipfile.ZIP_DEFLATED if args.compress else zipfile.ZIP_STORED
    with zipfile.ZipFile(out, "w", compression=compression, compresslevel=6) as zf:
        zf.writestr("manifest.json", json.dumps(manifest, indent=2) + "\n")
        zf.writestr("nam-machine.json", json.dumps(cfg, indent=2) + "\n")
        for rel, data in payloads.items():
            zf.writestr(rel, data)
        lines = [
            cfg["name"],
            "",
            "Open this ZIP in the NAM MACHINE Editor page, or unpack it onto host media.",
            "",
        ]
        for entry in entries:
            source = entry.get("source")
            origin = f" (TONE3000 tone {source['tone_id']})" if source else ""
            lines.append(f"slot {entry['slot']}: {entry['title']} -> {entry['rel']}{origin}")
        zf.writestr("README.txt", "\n".join(lines) + "\n")
    print(out)
    info(f"packed {len(entries)} file(s), {out.stat().st_size} bytes")


def cmd_fetch(args) -> None:
    token = resolve_token(args)
    for raw in args.tone:
        tid = tone_id(raw)
        entries = fetch_tone(args, tid, token, Path(args.out).expanduser())
        info(f"tone {tid}: {len(entries)} compatible file(s)")
        for entry in entries:
            print(f"{entry['path']}")


def cmd_search(args) -> None:
    token = resolve_token(args)
    result = api_get(
        "/tones/search",
        token,
        {
            "query": args.query or None,
            "page": args.page,
            "page_size": min(args.page_size, 25),
            "format": args.format,
            "architecture": "1" if args.a1_only else None,
        },
    )
    for tone in result.get("data", []):
        print(f"{tone.get('id')}\t{tone.get('format')}\t{tone.get('title')}")
        if args.verbose:
            print(f"    {tone.get('url')}")


def cmd_models(args) -> None:
    token = resolve_token(args)
    for raw in args.tone:
        tid = tone_id(raw)
        tone, models = tone_models(tid, token, architectures_for(args))
        title = tone.get("title") or f"tone-{tid}"
        print(f"tone {tid}: {title} [{tone.get('format') or '?'}]")
        print("ID\tKIND\tARCH\tSIZE\tNAME")
        shown = 0
        for model in models:
            if getattr(args, "limit", None) and shown >= args.limit:
                break
            mid = model.get("id")
            ext = compatible_extension(model, tone, args, mid)
            if not ext and not args.all_files:
                continue
            kind = model_extension(model, tone).lstrip(".") or "?"
            arch = str(model.get("architecture_version") or "-")
            size = str(model.get("size") or "-")
            name = str(model.get("name") or f"model-{mid}")
            suffix = "" if ext else " (unsupported)"
            print(f"{mid}\t{kind}\t{arch}\t{size}\t{name}{suffix}")
            if args.urls:
                print(f"    {model.get('model_url') or ''}")
            shown += 1
        info(f"tone {tid}: {shown} file(s)")


def load_library(root: Path) -> dict:
    path = root / "library.json"
    try:
        doc = json.loads(path.read_text(encoding="utf-8"))
        if doc.get("format") != "namchain-library":
            raise ValueError("not a nampack library")
        doc.setdefault("tones", {})
        return doc
    except (OSError, ValueError, AttributeError):
        return {"format": "namchain-library", "version": 1, "tones": {}}


def save_library(root: Path, index: dict) -> None:
    root.mkdir(parents=True, exist_ok=True)
    index["synced_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    write_json(root / "library.json", index)


def cmd_sync(args) -> None:
    token = resolve_token(args)
    root = Path(args.out).expanduser()
    index = load_library(root)
    total = downloaded = 0

    for raw in args.tone:
        tid = tone_id(raw)
        tone, models = tone_models(tid, token, architectures_for(args))
        title = tone.get("title") or f"tone-{tid}"
        files: list[dict] = []

        for model in models:
            if getattr(args, "limit", None) and len(files) >= args.limit:
                break
            mid = model.get("id")
            ext = compatible_extension(model, tone, args, mid)
            if not ext:
                continue
            name = slugify(model.get("name") or f"model-{mid}")
            rel = f"{tid}/{mid}-{name}{ext}"
            dest = root / rel
            need = args.force or not dest.exists()
            if not need:
                try:
                    validate_file(dest)
                except PackError as exc:
                    info(f"re-downloading invalid cached file {rel}: {exc}")
                    need = True
            if need:
                download_file(str(model.get("model_url") or ""), token, dest)
                downloaded += 1
            meta = validate_file(dest)
            files.append(
                {
                    "path": rel,
                    "kind": "nam" if ext == ".nam" else "wav",
                    "title": meta.get("title") or model.get("name") or f"model-{mid}",
                    "model_id": mid,
                    "architecture": model.get("architecture_version"),
                    "content_hash": model.get("content_hash"),
                    "sha256": sha256_bytes(dest.read_bytes()),
                    "size": dest.stat().st_size,
                    "source_url": model.get("model_url"),
                }
            )

        if not files:
            raise PackError(f"no firmware-compatible models found for tone {tid} ({title})")
        if args.prune:
            previous = index.get("tones", {}).get(str(tid), {}).get("files", [])
            keep = {entry["path"] for entry in files}
            for entry in previous:
                rel = safe_rel(str(entry.get("path", "")))
                if rel in keep:
                    continue
                stale = root / rel
                if stale.exists():
                    info(f"removing stale {rel}")
                    stale.unlink()
        index.setdefault("tones", {})[str(tid)] = {
            "id": tid,
            "title": title,
            "url": tone.get("url") or f"https://www.tone3000.com/tones/{tid}",
            "format": tone.get("format"),
            "files": files,
        }
        total += len(files)
        info(f"tone {tid}: {len(files)} file(s) synced")

    save_library(root, index)
    print(f"library: {root}")
    print(f"synced {total} file(s), downloaded {downloaded}")


def cmd_library(args) -> None:
    root = Path(args.out).expanduser()
    index = load_library(root)
    if args.json:
        print(json.dumps(index, indent=2, ensure_ascii=False))
        return
    tones = index.get("tones", {})
    if not tones:
        info(f"no synced tones in {root}; run `nampack sync --tone ID` first")
        return
    print(f"library: {root}")
    for tid, tone in sorted(
        tones.items(), key=lambda kv: int(kv[0]) if str(kv[0]).isdigit() else 0
    ):
        files = tone.get("files", [])
        print(f"tone {tid}: {tone.get('title') or '?'} ({len(files)} file(s))")
        for entry in files:
            print(
                f"  {entry.get('path')}\t{entry.get('kind')}\t"
                f"{entry.get('architecture') or '-'}\t{str(entry.get('sha256'))[:12]}"
            )


def cmd_login(args) -> None:
    client_id = args.client_id or os.environ.get("TONE3000_CLIENT_ID")
    if not client_id:
        raise PackError("login needs --client-id or TONE3000_CLIENT_ID (publishable key)")
    device = post_form(
        "/oauth/device_authorization", {"client_id": client_id, "scope": "read"}
    )
    print("Open:", device.get("verification_uri_complete") or device.get("verification_uri"))
    print("Code:", device.get("user_code"))
    interval = int(device.get("interval", 5))
    deadline = time.time() + int(device.get("expires_in", 600))
    while time.time() < deadline:
        time.sleep(interval)
        try:
            tokens = post_form(
                "/oauth/token",
                {
                    "grant_type": "urn:ietf:params:oauth:grant-type:device_code",
                    "device_code": device["device_code"],
                    "client_id": client_id,
                },
            )
        except PackError as exc:
            if "authorization_pending" in str(exc):
                continue
            if "slow_down" in str(exc):
                interval += 5
                continue
            raise
        tokens.setdefault("client_id", client_id)
        save_token(tokens)
        print(f"token saved to {TOKEN_FILE}")
        return
    raise PackError("device login timed out")


def zip_members(zf: zipfile.ZipFile) -> list[str]:
    return [n for n in zf.namelist() if not n.endswith("/")]


def find_member(names: list[str], wanted: str) -> str | None:
    for name in names:
        if safe_rel(name) == wanted:
            return name
    return None


def cmd_inspect(args) -> None:
    package = Path(args.package).expanduser()
    with zipfile.ZipFile(package) as zf:
        names = zip_members(zf)
        manifest_name = find_member(names, "manifest.json")
        manifest = json.loads(zf.read(manifest_name)) if manifest_name else {}
        print(f"package: {package}")
        print(f"format:  {manifest.get('format', 'unknown')}")
        print(f"name:    {manifest.get('name', '?')}")
        print(f"config:  {manifest.get('config', 'nam-machine.json')}")
        print("files:")
        for entry in manifest.get("files", []):
            print(
                f"  slot {entry.get('slot')}: {entry.get('path')} "
                f"({entry.get('kind')}, sha256 {str(entry.get('sha256'))[:12]})"
            )
        if not manifest.get("files"):
            for name in names:
                if name.lower().endswith((".nam", ".wav")):
                    print(f"  {name}")


def cmd_unpack(args) -> None:
    package = Path(args.package).expanduser()
    out = Path(args.out).expanduser()
    out.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(package) as zf:
        for name in zip_members(zf):
            rel = safe_rel(name)
            if not args.force and (out / rel).exists():
                raise PackError(f"refusing to overwrite {out / rel} (use --force)")
            dest = out / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(zf.read(name))
            info(f"wrote {dest}")
    info(f"unpacked to {out}")


def cmd_validate(args) -> None:
    ok = True
    for raw in args.files:
        path = Path(raw).expanduser()
        try:
            meta = validate_file(path)
            print(f"OK {path}: {meta}")
        except PackError as exc:
            ok = False
            print(f"BAD {path}: {exc}")
    if not ok:
        raise PackError("one or more files are not compatible")


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="nampack", description=__doc__.splitlines()[0])
    sub = p.add_subparsers(dest="cmd", required=True)

    q = sub.add_parser("pack", help="build a .namchain.zip package")
    q.add_argument("--name", help="rig name")
    q.add_argument("--out", required=True, help="output .namchain.zip")
    q.add_argument("--file", action="append", default=[], metavar="[SLOT=]PATH",
                   help="local .nam/.wav; repeat up to 4 times")
    q.add_argument("--tone", action="append", default=[], metavar="ID_OR_URL",
                   help="TONE3000 tone id or URL; repeatable")
    q.add_argument("--config", help="base nam-machine.json (legacy nam-chain.json accepted) for EQ/string/chain defaults")
    q.add_argument("--chain", type=int, choices=range(1, 5), help="number of active slots")
    q.add_argument("--cache", default=str(Path.home() / ".cache" / "namchain"),
                   help="download cache for TONE3000 models")
    q.add_argument("--architecture", choices=("a1", "1", "2", "custom", "all"), default="a1",
                   help="TONE3000 model architecture (default: a1 = 1 + custom)")
    q.add_argument("--limit", type=int, help="max models per tone")
    q.add_argument("--token", help="TONE3000 access token or secret key")
    q.add_argument("--client-id", help="publishable key used to refresh a saved token")
    q.add_argument("--compress", action="store_true",
                   help="deflate entries (Editor supports this; stored is the default)")
    q.set_defaults(func=cmd_pack)

    q = sub.add_parser("fetch", aliases=["download"], help="download compatible TONE3000 models")
    q.add_argument("--tone", action="append", required=True, metavar="ID_OR_URL")
    q.add_argument("--out", required=True, help="download directory")
    q.add_argument("--architecture", choices=("a1", "1", "2", "custom", "all"), default="a1")
    q.add_argument("--limit", type=int)
    q.add_argument("--token")
    q.add_argument("--client-id")
    q.set_defaults(func=cmd_fetch)

    q = sub.add_parser("search", aliases=["tones"], help="search the TONE3000 catalog")
    q.add_argument("--query", default="")
    q.add_argument("--format", choices=("nam", "ir"), help="filter by format")
    q.add_argument("--a1-only", action="store_true", help="only tones with A1 models")
    q.add_argument("--page", type=int, default=1)
    q.add_argument("--page-size", type=int, default=25)
    q.add_argument("--verbose", action="store_true")
    q.add_argument("--token")
    q.add_argument("--client-id")
    q.set_defaults(func=cmd_search)

    q = sub.add_parser("models", aliases=["files"],
                       help="list downloadable files for one or more TONE3000 tones")
    q.add_argument("--tone", action="append", required=True, metavar="ID_OR_URL")
    q.add_argument("--architecture", choices=("a1", "1", "2", "custom", "all"), default="a1")
    q.add_argument("--limit", type=int)
    q.add_argument("--all-files", action="store_true",
                   help="also show formats the firmware cannot load")
    q.add_argument("--urls", action="store_true", help="print each model_url")
    q.add_argument("--token")
    q.add_argument("--client-id")
    q.set_defaults(func=cmd_models)

    q = sub.add_parser("sync", help="download and index compatible TONE3000 files")
    q.add_argument("--tone", action="append", required=True, metavar="ID_OR_URL")
    q.add_argument("--out", default=str(LIBRARY_DIR), help="library directory")
    q.add_argument("--architecture", choices=("a1", "1", "2", "custom", "all"), default="a1")
    q.add_argument("--limit", type=int)
    q.add_argument("--force", action="store_true", help="re-download files already in the library")
    q.add_argument("--prune", action="store_true", help="remove files no longer listed by a tone")
    q.add_argument("--token")
    q.add_argument("--client-id")
    q.set_defaults(func=cmd_sync)

    q = sub.add_parser("library", aliases=["list-synced"], help="list locally synced files")
    q.add_argument("--out", default=str(LIBRARY_DIR), help="library directory")
    q.add_argument("--json", action="store_true", help="print the library index as JSON")
    q.set_defaults(func=cmd_library)

    q = sub.add_parser("login", help="device-code login; saves a token locally")
    q.add_argument("--client-id", help="TONE3000 publishable key")
    q.set_defaults(func=cmd_login)

    q = sub.add_parser("inspect", help="show a package's contents")
    q.add_argument("package")
    q.set_defaults(func=cmd_inspect)

    q = sub.add_parser("unpack", help="extract a package onto host media")
    q.add_argument("package")
    q.add_argument("--out", required=True)
    q.add_argument("--force", action="store_true")
    q.set_defaults(func=cmd_unpack)

    q = sub.add_parser("validate", help="check local .nam/.wav compatibility")
    q.add_argument("files", nargs="+")
    q.set_defaults(func=cmd_validate)
    return p


def main() -> int:
    args = build_parser().parse_args()
    try:
        args.func(args)
        return 0
    except PackError as exc:
        print(f"nampack: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("interrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
