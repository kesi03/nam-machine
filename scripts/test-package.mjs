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
const STRIDE = 256; // VIBE_MAX_BLOCK: in | out_l | out_r | in2, each 256 floats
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
    const io = new Float32Array(mem(), p0, 4 * STRIDE);
    for (let i = 0; i < block; i++) peak0 = Math.max(peak0, Math.abs(io[2 * STRIDE + i]));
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
const fail = [];
const val = (id) => { const p = byId.get(id); return p ? e.vibe_wasm_param_value(p.i) : undefined; };
const near = (a, b, eps = 0.0001) => Number.isFinite(a) && Math.abs(a - b) <= eps;

/* DAW automation indices are permanent. 20-36 are the original rig, 37-39
 * pickup, 40-53 the 1.7 / 1.8 tail, 54-72 the 1.9 wah / Leslie controls and
 * 73-88 the 1.10 modulation / octaver controls. */
const INDEX = {
  input_source: 13, string_type: 14, bass_style: 19,
  gate_on: 20, reverb_mix: 36, pickup_mode: 37, pickup_humbucker: 39,
  echo_on: 40, slap_tone: 53, wah_mode: 54, low_cpu: 72,
  tremolo_on: 73, tremolo_shape: 76, chorus_on: 77, flanger_on: 81,
  octave_on: 85, octave_mix: 88,
};
for (const [id, i] of Object.entries(INDEX)) {
  const p = byId.get(id);
  if (!p || p.i !== i) fail.push(`${id} must stay at DAW index ${i}`);
}
const FX_KEYS = [
  'gate_on', 'gate_threshold', 'comp_on', 'comp_threshold', 'comp_ratio',
  'wah_on', 'wah_sensitivity', 'wah_depth', 'delay_on', 'delay_mix',
  'delay_feedback', 'delay_time', 'delay_preset', 'reverb_on', 'reverb_room',
  'reverb_damp', 'reverb_mix', 'echo_on', 'echo_mode', 'echo_time',
  'echo_feedback', 'echo_mix', 'body_on', 'body_type', 'body_mix',
  'wah_mode', 'wah_voicing', 'wah_shape', 'wah_speed', 'wah_res',
  'wah_low', 'wah_high', 'wah_attack', 'wah_release', 'wah_hold',
  'wah_drive', 'wah_mix', 'leslie_on', 'leslie_speed', 'leslie_ramp',
  'leslie_balance', 'leslie_depth', 'leslie_drive', 'low_cpu',
  'tremolo_on', 'tremolo_depth', 'tremolo_rate', 'tremolo_shape',
  'chorus_on', 'chorus_mix', 'chorus_rate', 'chorus_depth',
  'flanger_on', 'flanger_mix', 'flanger_rate', 'flanger_depth',
  'octave_on', 'octave_sub', 'octave_up', 'octave_mix',
];
if (params.length !== 89) fail.push(`expected 89 DAW parameters, found ${params.length}`);
for (const id of FX_KEYS) if (!byId.has(id)) fail.push(`missing FX key ${id}`);
const CHOICES = {
  style_preset: ['Custom', 'Clean', 'Blues', 'Rock', 'Jazz', 'Funk', 'Country', 'Metal',
    'Acoustic', 'Jazz Double Bass', 'Rockabilly Double Bass', 'Memphis Electric Bass',
    'Motown Electric Bass', 'Rock Bass', 'Funk Bass', 'Acoustic Guitar', 'Electric Guitar',
    'Jazz Solo Octave', 'Double Bass Octave'],
  wah_mode: ['Off', 'Sweep', 'Envelope', 'Touch', 'Talk', 'Pedal'],
  wah_voicing: ['Crybaby', 'Vox', 'Bass'],
  wah_shape: ['Sine', 'Triangle', 'Saw', 'Square'],
  leslie_speed: ['Stop', 'Slow', 'Medium', 'Fast'],
  low_cpu: ['Off', 'On'],
  tremolo_shape: ['Sine', 'Triangle', 'Square'],
};
for (const [id, names] of Object.entries(CHOICES)) {
  const p = byId.get(id);
  if (!p || names.some((name, k) => (p.choices[k] || '').toLowerCase() !== name.toLowerCase()))
    fail.push(`${id} must publish choices ${names.join(' / ')}`);
}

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
   * saved controls win. Instrument presets set an EQ; explicit tone keys win.
   * No preset ever touches the four NAM/IR slots. */
  const style = cfg.style !== undefined ? cfg.style : cfg.style_preset;
  if (style !== undefined) setChoice('style_preset', style, 0);
  const styleIndex = val('style_preset');
  const legacyStyle = style === undefined || styleIndex <= 8;

  const slots = cfg.slots || [];
  for (let i = 0; i < 4; i++) {
    const s = slots[i];
    if (!s || !s.file) continue;
    setParam('slot' + (i + 1) + '_level', s.level === undefined ? 1 : s.level);
    setParam('slot' + (i + 1) + '_bypass', s.on === false || s.bypass === true ? 1 : 0);
  }
  setParam('chain_slots', cfg.chain);
  /* A preset write also loads delay time/feedback/mix; do it first so explicit
   * per-field FX values still win, just like the firmware's config loader. */
  const fx = cfg.fx || {};
  if (fx.delay_preset !== undefined) setChoice('delay_preset', fx.delay_preset, 1);
  const FX_BOOL = new Set(['gate_on', 'comp_on', 'wah_on', 'delay_on',
                           'reverb_on', 'echo_on', 'body_on', 'leslie_on',
                           'tremolo_on', 'chorus_on', 'flanger_on', 'octave_on']);
  const FX_CHOICE = new Set(['echo_mode', 'body_type', 'tremolo_shape']);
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

  /* The instrument is resolved before EQ: selecting Bass / Upright supplies
   * +18 / -9 / -14 dB, then explicit tone keys win, as in the firmware loader. */
  const selectedType = val('string_type');
  const bassInstrument = selectedType === 1 || selectedType === 4;
  const eq = cfg.tone || {};
  const bassEq = legacyStyle && bassInstrument;
  setParam('eq_bass', eq.bass !== undefined ? eq.bass : (legacyStyle ? (bassEq ? 18 : 0) : undefined));
  setParam('eq_mid', eq.mid !== undefined ? eq.mid : (legacyStyle ? (bassEq ? -9 : 0) : undefined));
  setParam('eq_treble', eq.treble !== undefined ? eq.treble : (legacyStyle ? (bassEq ? -14 : 0) : undefined));
  setParam('eq_on', eq.on !== undefined ? (asBool(eq.on) ? 1 : 0) : (legacyStyle ? 1 : undefined));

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

/* The shipped 1.8 packages have none of the 1.9 keys: the full wah opens in
 * Envelope / Crybaby / Sine with its legacy aliases, Leslie stays off. They also
 * lack the 1.10 keys, so all four new pedals stay off with their default tuning. */
const DEFAULTS_19 = {
  wah_mode: 2, wah_voicing: 0, wah_shape: 0, wah_speed: 2.4, wah_res: 5.5,
  wah_low: 330, wah_high: 3400, wah_attack: 12, wah_release: 180,
  wah_hold: 120, wah_drive: 0.2, wah_mix: 0.9,
  leslie_on: 0, leslie_speed: 1, leslie_ramp: 1.5, leslie_balance: 0.55,
  leslie_depth: 0.75, leslie_drive: 0.25, low_cpu: 0,
  tremolo_on: 0, tremolo_depth: 0.55, tremolo_rate: 5.2, tremolo_shape: 0,
  chorus_on: 0, chorus_mix: 0.45, chorus_rate: 0.45, chorus_depth: 0.55,
  flanger_on: 0, flanger_mix: 0.5, flanger_rate: 0.35, flanger_depth: 0.55,
  octave_on: 0, octave_sub: 0.6, octave_up: 0.45, octave_mix: 0.7,
};
for (const [id, expected] of Object.entries(DEFAULTS_19)) {
  if (!near(val(id), expected, 0.0002))
    fail.push(`legacy package: ${id} should default to ${expected}, got ${val(id)}`);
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
  const io = new Float32Array(mem(), ioPtr, 4 * STRIDE);
  let peak = 0, sum = 0, n = 0, bad = 0, lrSum = 0;
  let audioNs = 0, maxBlockNs = 0, timedBlocks = 0;
  const total = Math.round(sr * seconds / block);
  if (note) e.vibe_wasm_event(9, 60, 1, 0.9, 0);
  for (let b = 0; b < total; b++) {
    if (external) {
      for (let i = 0; i < block; i++) {
        const t = (b * block + i) / sr;
        const v = 0.25 * Math.sin(2 * Math.PI * 220 * t);
        if (inputMask & 1) io[i] = v;
        if (inputMask & 2) io[3 * STRIDE + i] = v;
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
      const l = io[STRIDE + i], r = io[2 * STRIDE + i], v = l;
      if (!Number.isFinite(v) || !Number.isFinite(r) || Math.abs(v) > 1.0001 || Math.abs(r) > 1.0001) bad++;
      peak = Math.max(peak, Math.abs(v), Math.abs(r));
      sum += v * v;
      lrSum += (l - r) * (l - r);
      n++;
    }
    if (note && !hold && b === Math.round(total * 0.62)) e.vibe_wasm_event(9, 60, 0, 0, 0);
    if (b % 12 === 0) { e.vibe_wasm_draw(); drainOutbox(); }
  }
  if (note && hold) e.vibe_wasm_event(9, 60, 0, 0, 0);
  const m = {
    peak: +peak.toFixed(4), rms: +Math.sqrt(sum / n).toFixed(4),
    stereo_diff: +Math.sqrt(lrSum / (n || 1)).toFixed(5), bad,
    cpu: +(audioNs / (timedBlocks * block / sr * 1e9) * 100).toFixed(1),
    max_block_ms: +(maxBlockNs / 1e6).toFixed(2),
  };
  console.log(label + ':', JSON.stringify(m));
  return m;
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

/* Stereo Leslie: off / Low CPU must be dual mono, Medium must differ. */
const leslieOffM = measure('leslie default off stereo', 0.8);
setParam('leslie_on', 1);
setChoice('leslie_speed', 'Medium', 2);
setParam('leslie_ramp', 0.05);
const leslieMediumM = measure('leslie medium stereo', 1.2);
setParam('low_cpu', 1);
const lowCpuM = measure('low cpu leslie bypassed', 0.8);
setParam('low_cpu', 0);
setParam('leslie_on', 0);
if (!(leslieOffM.stereo_diff < 0.00001)) fail.push('Leslie default off must be dual mono');
if (!(leslieMediumM.stereo_diff > 0.00002)) fail.push('Leslie Medium must create stereo movement');
if (!(lowCpuM.stereo_diff < 0.00001)) fail.push('Low CPU must bypass Leslie completely');

/* Uploading a 1.9 config exercises nam_config.c: choice strings, booleans,
 * scaled Hz / ms / seconds values and a style that must not patch new keys. */
const cfg19 = {
  format: 'nam-machine', version: 1, name: '1.9 config check', style: 'Rock',
  tone: { bass: 1.5, mid: -2.5, treble: 3.0, on: true },
  fx: {
    wah_mode: 'Pedal', wah_voicing: 'Vox', wah_shape: 'Saw',
    wah_speed: 4.2, wah_res: 8.0, wah_low: 400, wah_high: 5000,
    wah_attack: 25, wah_release: 300, wah_hold: 80,
    wah_drive: 0.6, wah_mix: 0.8,
    leslie_on: true, leslie_speed: 'Medium', leslie_ramp: 2.5,
    leslie_balance: 0.7, leslie_depth: 0.8, leslie_drive: 0.4,
    low_cpu: false,
  },
};
const cfg19Status = uploadBytes('config19.json', Buffer.from(JSON.stringify(cfg19)), 0, 1);
console.log('1.9 config upload:', cfg19Status, '|', waitIdle());
const CFG19 = {
  wah_mode: 5, wah_voicing: 1, wah_shape: 2, wah_speed: 4.2, wah_res: 8,
  wah_low: 400, wah_high: 5000, wah_attack: 25, wah_release: 300,
  wah_hold: 80, wah_drive: 0.6, wah_mix: 0.8,
  leslie_on: 1, leslie_speed: 2, leslie_ramp: 2.5, leslie_balance: 0.7,
  leslie_depth: 0.8, leslie_drive: 0.4, low_cpu: 0,
};
for (const [id, expected] of Object.entries(CFG19)) {
  if (!near(val(id), expected, 0.0002))
    fail.push(`1.9 config: ${id} should be ${expected}, got ${val(id)}`);
}

/* Uploading a 1.10 config exercises the appended flat keys, boolean on/off
 * strings and the new Tremolo shape choice inside nam_config.c. */
const cfg110 = {
  format: 'nam-machine', version: 1, name: '1.10 config check', style: 'Jazz',
  fx: {
    tremolo_on: true, tremolo_depth: 0.8, tremolo_rate: 6.5, tremolo_shape: 'Square',
    chorus_on: 'On', chorus_mix: 0.7, chorus_rate: 1.2, chorus_depth: 0.6,
    flanger_on: true, flanger_mix: 0.65, flanger_rate: 0.9, flanger_depth: 0.5,
    octave_on: true, octave_sub: 0.8, octave_up: 0.25, octave_mix: 0.75,
  },
};
const cfg110Status = uploadBytes('config110.json', Buffer.from(JSON.stringify(cfg110)), 0, 1);
console.log('1.10 config upload:', cfg110Status, '|', waitIdle());
const CFG110 = {
  tremolo_on: 1, tremolo_depth: 0.8, tremolo_rate: 6.5, tremolo_shape: 2,
  chorus_on: 1, chorus_mix: 0.7, chorus_rate: 1.2, chorus_depth: 0.6,
  flanger_on: 1, flanger_mix: 0.65, flanger_rate: 0.9, flanger_depth: 0.5,
  octave_on: 1, octave_sub: 0.8, octave_up: 0.25, octave_mix: 0.75,
};
for (const [id, expected] of Object.entries(CFG110)) {
  if (!near(val(id), expected, 0.0002))
    fail.push(`1.10 config: ${id} should be ${expected}, got ${val(id)}`);
}

/* A long instrument-preset name must survive config parsing, and an explicit
 * tone object must win over the preset EQ. This also exercises the enlarged
 * choice-string buffer in nam_config.c. */
const cfgInstrument = {
  format: 'nam-machine', version: 1, name: 'instrument preset config check',
  style: 'Rockabilly Double Bass',
  tone: { bass: -1.5, mid: -2.5, treble: 3.5, on: false },
};
const cfgInstrumentStatus = uploadBytes('config-instrument.json',
  Buffer.from(JSON.stringify(cfgInstrument)), 0, 1);
console.log('instrument config upload:', cfgInstrumentStatus, '|', waitIdle());
const INSTRUMENT_CFG = {
  style_preset: 10, string_type: 4, bass_style: 2,
  echo_on: 0, delay_on: 0, eq_bass: -1.5, eq_mid: -2.5,
  eq_treble: 3.5, eq_on: 0,
};
for (const [id, expected] of Object.entries(INSTRUMENT_CFG)) {
  if (!near(val(id), expected, 0.0002))
    fail.push(`instrument config: ${id} should be ${expected}, got ${val(id)}`);
}

/* Editor PANIC command 0x27 must clear all twelve FX and leave EQ / slots. */
const FX_ON_KEYS = ['gate_on', 'comp_on', 'wah_on', 'delay_on',
                    'reverb_on', 'echo_on', 'body_on', 'leslie_on',
                    'tremolo_on', 'chorus_on', 'flanger_on', 'octave_on'];
for (const id of FX_ON_KEYS) setParam(id, 1);
setParam('eq_bass', 2.5); setParam('eq_mid', -1.5); setParam('eq_treble', 3.5);
setParam('eq_on', 1);
for (let i = 1; i <= 4; i++) setParam('slot' + i + '_level', 1.3);
send(new Uint8Array([0x27]), 2);
console.log('after editor panic:', refresh());
for (const id of FX_ON_KEYS) if (val(id) !== 0) fail.push(`PANIC must switch ${id} off`);
if (!near(val('eq_bass'), 2.5) || !near(val('eq_mid'), -1.5) ||
    !near(val('eq_treble'), 3.5) || val('eq_on') !== 1)
  fail.push('PANIC must not change EQ');
for (let i = 1; i <= 4; i++)
  if (!near(val('slot' + i + '_level'), 1.3)) fail.push(`PANIC must not change slot ${i} level`);
if (!statuses.some((s) => /PANIC/i.test(s))) fail.push('PANIC should report its status');

console.log('logs:', logs);
console.log('requests:', requests);
if (fail.length) {
  console.error('FAILED: ' + fail.join('; '));
  process.exit(1);
}
console.log('PASSED: 1.10 params, legacy package defaults, stereo Leslie, Low CPU, 1.9 / 1.10 config choices, instrument and octave presets and twelve-effect Panic');
