// Emulates the NAM MACHINE custom Editor uploading a .namchain.zip package.
//   node scripts/test-package.mjs sdk/build/nam-machine.wasm examples/bass/blues.namchain.zip 48000
import fs from 'fs';
import zlib from 'zlib';

const [, , wasmFile, pkgFile, rateArg = '48000'] = process.argv;
if (!wasmFile || !pkgFile) {
  console.error('usage: node scripts/test-package.mjs <firmware.wasm> <package.zip> [sample-rate]');
  process.exit(2);
}
const sr = +rateArg;
const block = 128;
const logs = [], requests = [], statuses = [];

let inst;
inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(wasmFile)), {
  env: {
    vibe_host_log: (p, n) => logs.push(Buffer.from(inst.exports.memory.buffer, p, n).toString()),
    vibe_host_request: (w) => requests.push(w),
    vibe_host_store: () => -1,
  },
});
const e = inst.exports;
const mem = () => e.memory.buffer;
const u8 = () => new Uint8Array(mem());
const dv = () => new DataView(mem());
const cstr = (p) => {
  if (!p) return '';
  const a = u8();
  let n = 0;
  while (n < 128 && a[p + n]) n++;
  return Buffer.from(mem(), p, n).toString();
};

e.vibe_wasm_init(sr);

// Sanity: a fresh instance must make sound from a note before any package work.
{
  const p0 = e.vibe_wasm_io();
  const count = e.vibe_wasm_param_count();
  const inputParam = Array.from({ length: count }, (_, i) => ({
    i, id: cstr(dv().getUint32(e.vibe_wasm_param_info(i), true)),
  })).find((p) => p.id === 'input_source');
  let peak0 = 0;
  console.log('fresh setup:', JSON.stringify({ sr, flows: e.vibe_wasm_flows(), params: count,
    input: inputParam ? e.vibe_wasm_param_value(inputParam.i) : null, io: p0 }));
  e.vibe_wasm_event(9, 60, 1, 0.9, 0);
  for (let b = 0; b < Math.round(sr * 0.4 / block); b++) {
    e.vibe_wasm_audio(block, 0);
    const io = new Float32Array(mem(), p0, 3 * block);
    for (let i = 0; i < block; i++) peak0 = Math.max(peak0, Math.abs(io[256 + i]));
    if (b === Math.round(sr * 0.25 / block)) e.vibe_wasm_event(9, 60, 0, 0, 0);
    if (b % 12 === 0) e.vibe_wasm_draw();
  }
  console.log('fresh note peak:', +peak0.toFixed(4));
}

function drainOutbox() {
  if (!e.vibe_wasm_editor_outbox) return;
  const base = e.vibe_wasm_editor_outbox();
  const d = dv(), n = d.getUint32(base, true);
  if (!n) return;
  const msg = Buffer.from(mem(), base + 4, n).toString();
  d.setUint32(base, 0, true);
  const line = msg.split('\n')[0];
  if (statuses[statuses.length - 1] !== line) statuses.push(line);
}

function pump(blocks = 1, drawEvery = 12) {
  for (let b = 0; b < blocks; b++) {
    e.vibe_wasm_audio(block, 0);
    if (b % drawEvery === 0) {
      e.vibe_wasm_draw();
      drainOutbox();
    }
  }
}

function send(bytes, blocks = 1) {
  const ptr = e.vibe_wasm_editor_inbox();
  u8().set(bytes, ptr);
  e.vibe_wasm_editor_data_in(bytes.length);
  pump(blocks);
}

function refresh() {
  send(new Uint8Array([0x20]), 2);
  return statuses[statuses.length - 1] || '';
}

const busyStatus = /loader busy|loading |parsing uploaded|uploading|clearing|slot [1-4] cleared/i;
function waitIdle(maxDraws = 240) {
  for (let i = 0; i < maxDraws; i++) {
    const s = refresh();
    if (!busyStatus.test(s || '')) return s;
    pump(12);
  }
  throw new Error('firmware stayed busy: ' + (statuses[statuses.length - 1] || 'no status'));
}

function clearAllSlots() {
  send(new Uint8Array([0x26]), 0);
  return waitIdle();
}

function le32(v) {
  const a = new Uint8Array(4);
  new DataView(a.buffer).setUint32(0, v >>> 0, true);
  return a;
}
function concat(parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let k = 0;
  for (const p of parts) { out.set(p, k); k += p.length; }
  return out;
}

function uploadBytes(name, data, slot, kind) {
  const nameBytes = Buffer.from(name).subarray(0, 64);
  send(concat([new Uint8Array([0x10, slot, kind]), le32(data.length),
               new Uint8Array([nameBytes.length]), nameBytes]), 2);
  for (let off = 0; off < data.length; off += 2048) {
    const part = data.subarray(off, Math.min(off + 2048, data.length));
    send(concat([new Uint8Array([0x11]), le32(off), part]), 0);
  }
  send(new Uint8Array([0x12]), 2);
  return refresh();
}

const u16 = (v, o) => v.getUint16(o, true);
const u32 = (v, o) => v.getUint32(o, true);

function readZip(data) {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  let eocd = -1;
  for (let i = view.byteLength - 22; i >= Math.max(0, view.byteLength - 22 - 65535); i--) {
    if (u32(view, i) === 0x06054b50) { eocd = i; break; }
  }
  if (eocd < 0) throw new Error('not a ZIP file');
  const count = u16(view, eocd + 10);
  let pos = u32(view, eocd + 16);
  const files = [];
  for (let i = 0; i < count; i++) {
    if (u32(view, pos) !== 0x02014b50) throw new Error('bad ZIP central directory');
    const flags = u16(view, pos + 8), method = u16(view, pos + 10);
    const packedSize = u32(view, pos + 20), rawSize = u32(view, pos + 24);
    const nlen = u16(view, pos + 28), elen = u16(view, pos + 30), clen = u16(view, pos + 32);
    const local = u32(view, pos + 42);
    const name = Buffer.from(data.subarray(pos + 46, pos + 46 + nlen)).toString().replace(/\\/g, '/');
    if (name.endsWith('/')) { pos += 46 + nlen + elen + clen; continue; }
    if (flags & 1) throw new Error('encrypted ZIP entry: ' + name);
    const start = local + 30 + u16(view, local + 26) + u16(view, local + 28);
    const packed = data.subarray(start, start + packedSize);
    const body = method === 0 ? packed : method === 8 ? zlib.inflateRawSync(packed) : null;
    if (!body || body.length !== rawSize) throw new Error('bad ZIP entry: ' + name);
    files.push({ name, data: Buffer.from(body) });
    pos += 46 + nlen + elen + clen;
  }
  return files;
}

const baseName = (p) => p.split('/').pop() || p;
const findZip = (files, wanted) => {
  const target = wanted.replace(/^\.\//, '').toLowerCase();
  return files.find((f) => f.name.toLowerCase() === target) ||
         files.find((f) => baseName(f.name).toLowerCase() === baseName(target).toLowerCase());
};

const files = readZip(fs.readFileSync(pkgFile));
const mf = findZip(files, 'manifest.json');
const manifest = mf ? JSON.parse(mf.data.toString()) : null;
const cf = findZip(files, (manifest && manifest.config) || 'nam-machine.json') ||
          findZip(files, 'nam-chain.json') ||
          files.find((f) => /\.(json|cfg)$/i.test(f.name));
const cfg = cf ? JSON.parse(cf.data.toString()) : null;

const params = [];
for (let i = 0; i < e.vibe_wasm_param_count(); i++) {
  const info = e.vibe_wasm_param_info(i);
  const d = dv(), steps = d.getInt32(info + 24, true), cp = d.getUint32(info + 28, true), choices = [];
  if (cp && steps > 0) {
    for (let k = 0; k < steps && k < 128; k++) choices.push(cstr(d.getUint32(cp + 4 * k, true)));
  }
  params.push({ i, id: cstr(d.getUint32(info, true)), min: d.getFloat32(info + 8, true),
                max: d.getFloat32(info + 12, true), steps, choices });
}
const byId = new Map(params.map((p) => [p.id, p]));
const setParam = (id, value) => {
  const p = byId.get(id);
  if (!p || value === undefined || value === null) return;
  e.vibe_wasm_param_set(p.i, Math.max(p.min, Math.min(p.max, value)));
};
const setChoice = (id, value, fallback) => {
  const p = byId.get(id);
  if (!p || value === undefined || value === null) return;
  if (typeof value === 'string' && p.choices.length) {
    const k = p.choices.findIndex((c) => c.toLowerCase() === value.toLowerCase());
    setParam(id, k >= 0 ? p.min + k * (p.max - p.min) / (p.choices.length - 1) : fallback);
  } else {
    const n = Number(value);
    setParam(id, Number.isFinite(n) ? n : fallback);
  }
};

const jobs = [];
if (manifest && Array.isArray(manifest.files) && manifest.files.length) {
  for (const entry of manifest.files) {
    const found = findZip(files, entry.path);
    if (!found) throw new Error('package is missing ' + entry.path);
    jobs.push({ name: baseName(found.name), data: found.data, slot: Math.max(1, Math.min(4, entry.slot || 1)) - 1 });
  }
} else if (cfg && Array.isArray(cfg.slots)) {
  for (let i = 0; i < cfg.slots.length && i < 4; i++) {
    if (!cfg.slots[i] || !cfg.slots[i].file) continue;
    const found = findZip(files, cfg.slots[i].file);
    if (!found) throw new Error('package is missing ' + cfg.slots[i].file);
    jobs.push({ name: baseName(found.name), data: found.data, slot: i });
  }
}

console.log('package:', pkgFile, '| entries:', files.length, '| jobs:', jobs.length);
console.log('reset before package:', clearAllSlots());
for (const job of jobs) {
  const status = uploadBytes(job.name, job.data, job.slot, 0);
  console.log(`upload slot ${job.slot + 1} ${job.name} (${job.data.length} bytes): ${status}`);
}

const asBool = (v) => typeof v === 'string' ? /^(on|true|yes|1)$/i.test(v) : !!v;
const firstDefined = (obj, keys) => {
  if (!obj || typeof obj !== 'object') return undefined;
  for (const key of keys) if (obj[key] !== undefined) return obj[key];
  return undefined;
};

if (cfg) {
  /* The custom Editor applies a style before explicit values, so a package's
   * saved controls win. Presets never touch EQ or the four NAM/IR slots. */
  const style = cfg.style !== undefined ? cfg.style : cfg.style_preset;
  if (style !== undefined) setChoice('style_preset', style, 0);

  const slots = cfg.slots || [];
  for (let i = 0; i < 4; i++) {
    const s = slots[i];
    if (!s || !s.file) continue;
    setParam('slot' + (i + 1) + '_level', s.level === undefined ? 1 : s.level);
    setParam('slot' + (i + 1) + '_bypass', s.on === false || s.bypass === true ? 1 : 0);
  }
  setParam('chain_slots', cfg.chain);
  const eq = cfg.tone || {};
  setParam('eq_bass', eq.bass); setParam('eq_mid', eq.mid); setParam('eq_treble', eq.treble);
  setParam('eq_on', eq.on === undefined ? 1 : (asBool(eq.on) ? 1 : 0));

  /* A preset write also loads delay time/feedback/mix; do it first so explicit
   * per-field FX values still win, just like the firmware's config loader. */
  const fx = cfg.fx || {};
  if (fx.delay_preset !== undefined) setChoice('delay_preset', fx.delay_preset, 1);
  const FX_BOOL = new Set(['gate_on', 'comp_on', 'wah_on', 'delay_on',
                           'reverb_on', 'echo_on', 'body_on']);
  const FX_CHOICE = new Set(['echo_mode', 'body_type']);
  for (const [id, value] of Object.entries(fx)) {
    if (value === undefined || id === 'delay_preset' || !byId.has(id)) continue;
    if (FX_CHOICE.has(id)) setChoice(id, value, 0);
    else if (FX_BOOL.has(id)) setParam(id, asBool(value) ? 1 : 0);
    else setParam(id, value);
  }

  const g = cfg.guitar || {};
  setChoice('string_type', g.type, 0);
  setChoice('pick_position', g.pick, 1);
  setParam('damping', g.damping); setParam('brightness', g.brightness);
  setParam('output_level', g.level);
  setChoice('bass_style', g.style, 0);
  setChoice('pickup_mode', g.pickup, 1);
  setChoice('pickup_voice', g.voice !== undefined ? g.voice : g.pickup_voice, 0);
  setParam('pickup_tone', g.pickup_tone);
  if (g.humbucker !== undefined) setParam('pickup_humbucker', asBool(g.humbucker) ? 1 : 0);
  /* guitar.body_* mirrors the flat fx body keys and is applied afterwards. */
  if (g.body_on !== undefined || g.body !== undefined) {
    const on = g.body_on !== undefined ? g.body_on : g.body;
    setParam('body_on', asBool(on) ? 1 : 0);
  }
  if (g.body_type !== undefined) setChoice('body_type', g.body_type, 0);
  if (g.body_mix !== undefined) setParam('body_mix', g.body_mix);

  /* Slap precedence matches the parser: flat root, guitar aliases, guitar.slap,
   * then the canonical top-level slap object. */
  const applySlap = (s, flat) => {
    if (!s || typeof s !== 'object') return;
    const on = firstDefined(s, flat ? ['slap_on', 'slap_enabled'] : ['on', 'enabled']);
    if (on !== undefined) setParam('slap_on', asBool(on) ? 1 : 0);
    const probability = firstDefined(s, flat ? ['slap_probability', 'slap_prob'] : ['probability', 'prob']);
    setParam('slap_probability', probability);
    setParam('slap_level', firstDefined(s, flat ? ['slap_level'] : ['level']));
    const tone = firstDefined(s, flat ? ['slap_tone'] : ['tone']);
    if (tone !== undefined) setChoice('slap_tone', tone, 0);
  };
  applySlap(cfg, true);
  applySlap(g, true);
  applySlap(g.slap, false);
  applySlap(cfg.slap, false);
}

console.log('after config:', refresh());
for (let start = 0; start < params.length; start += 9) {
  const line = params.slice(start, start + 9)
    .map((p) => `${p.id}=${(+e.vibe_wasm_param_value(p.i)).toFixed(3)}`)
    .join(' ');
  console.log(`params ${start}-${Math.min(start + 8, params.length - 1)}: ${line}`);
}

// Measure the left output while playing a note or feeding host audio into IN 1.
const ioPtr = e.vibe_wasm_io();
function measure(label, seconds, opts = {}) {
  const { note = true, external = false, inputMask = 1, hold = false } = opts;
  const io = new Float32Array(mem(), ioPtr, 4 * block);
  let peak = 0, sum = 0, n = 0, bad = 0;
  let audioNs = 0, maxBlockNs = 0, timedBlocks = 0;
  const total = Math.round(sr * seconds / block);
  if (note) e.vibe_wasm_event(9, 60, 1, 0.9, 0);
  for (let b = 0; b < total; b++) {
    if (external) {
      for (let i = 0; i < block; i++) {
        const t = (b * block + i) / sr;
        const v = 0.25 * Math.sin(2 * Math.PI * 220 * t);
        if (inputMask & 1) io[i] = v;
        if (inputMask & 2) io[block + i] = v;
      }
    }
    const t0 = process.hrtime.bigint();
    e.vibe_wasm_audio(block, external ? inputMask : 0);
    const dt = Number(process.hrtime.bigint() - t0);
    if (b >= 12) {
      audioNs += dt;
      timedBlocks++;
      if (dt > maxBlockNs) maxBlockNs = dt;
    }
    for (let i = 0; i < block; i++) {
      const v = io[2 * block + i];
      if (!Number.isFinite(v) || Math.abs(v) > 1.0001) bad++;
      peak = Math.max(peak, Math.abs(v));
      sum += v * v;
      n++;
    }
    if (note && !hold && b === Math.round(total * 0.62)) e.vibe_wasm_event(9, 60, 0, 0, 0);
    if (b % 12 === 0) { e.vibe_wasm_draw(); drainOutbox(); }
  }
  if (note && hold) e.vibe_wasm_event(9, 60, 0, 0, 0);
  console.log(label + ':', JSON.stringify({
    peak: +peak.toFixed(4), rms: +Math.sqrt(sum / n).toFixed(4), bad,
    cpu: +(audioNs / (timedBlocks * block / sr * 1e9) * 100).toFixed(1),
    max_block_ms: +(maxBlockNs / 1e6).toFixed(2),
  }));
}

setParam('input_source', 0);
measure('note full chain', 0.8);
setParam('slot1_bypass', 1); setParam('slot2_bypass', 1);
measure('note slots bypassed', 0.6);
setParam('slot1_bypass', 0); setParam('slot2_bypass', 1);
measure('note nam only', 0.6);
setParam('slot1_bypass', 1); setParam('slot2_bypass', 0);
measure('note ir only', 0.6);
setParam('slot1_bypass', 0); setParam('slot2_bypass', 0);
setParam('input_source', 1);
measure('external IN1', 0.5, { note: false, external: true, inputMask: 1 });
measure('external IN2', 0.5, { note: false, external: true, inputMask: 2 });
measure('external IN1+IN2', 0.5, { note: false, external: true, inputMask: 3 });
console.log('after external:', refresh());
setParam('input_source', 0);
measure('auto external, no note', 0.5, { note: false, external: true, inputMask: 1 });
console.log('after auto external:', refresh());
measure('auto note with sidechain', 0.5, { note: true, external: true, inputMask: 1 });
console.log('after auto note+sidechain:', refresh());
measure('auto held note with sidechain', 2.0, { note: true, external: true, inputMask: 1, hold: true });
console.log('after auto held note+sidechain:', refresh());
measure('auto after release, sidechain', 1.0, { note: false, external: true, inputMask: 1 });
console.log('after auto release+sidechain:', refresh());
setParam('input_source', 0);
console.log('logs:', logs);
console.log('requests:', requests);
