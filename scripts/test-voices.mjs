// Scripted check of the built-in instrument, pickup voices, 1.7 rig FX, 1.8 slap,
// 1.9 wah/Leslie and the 1.10 modulation / octaver pedals.
//   node scripts/test-voices.mjs sdk/build/nam-machine.wasm
// Renders each case with DAW parameters, then reports pitch, level, brightness,
// low-end depth, ringing tail and a few feature-specific measurements. No audio
// file or host is needed.
import fs from 'fs';

const [, , wasmFile = 'sdk/build/nam-machine.wasm'] = process.argv;
const SR = 48000, BLOCK = 128;
const module = new WebAssembly.Module(fs.readFileSync(wasmFile));
const log = [];

function makeInstance() {
  const inst = new WebAssembly.Instance(module, {
    env: {
      vibe_host_log: (p, n) => log.push(Buffer.from(inst.exports.memory.buffer, p, n).toString()),
      vibe_host_request: () => {},
      vibe_host_store: () => -1,
    },
  });
  return inst;
}

const first = makeInstance();
const e = first.exports;

/* Every effect is off by default in these tests; individual checks enable one.
 * 20/22/25/28/33 are the original five, 40/45 are Echo and Body, 66 is Leslie,
 * and 73/77/81/85 are the 1.10 Tremolo / Chorus / Flanger / Octaver. */
const FX_OFF = [20, 22, 25, 28, 33, 40, 45, 66, 73, 77, 81, 85];
const P = {
  style: 48, voice: 49,
  echo_on: 40, echo_mode: 41, echo_time: 42, echo_feedback: 43, echo_mix: 44,
  body_on: 45, body_type: 46, body_mix: 47,
  slap_on: 50, slap_probability: 51, slap_level: 52, slap_tone: 53,
  wah_mode: 54, wah_voicing: 55, wah_shape: 56, wah_speed: 57, wah_res: 58,
  wah_low: 59, wah_high: 60, wah_attack: 61, wah_release: 62, wah_hold: 63,
  wah_drive: 64, wah_mix: 65,
  leslie_on: 66, leslie_speed: 67, leslie_ramp: 68, leslie_balance: 69,
  leslie_depth: 70, leslie_drive: 71, low_cpu: 72,
  tremolo_on: 73, tremolo_depth: 74, tremolo_rate: 75, tremolo_shape: 76,
  chorus_on: 77, chorus_mix: 78, chorus_rate: 79, chorus_depth: 80,
  flanger_on: 81, flanger_mix: 82, flanger_rate: 83, flanger_depth: 84,
  octave_on: 85, octave_sub: 86, octave_up: 87, octave_mix: 88,
};

function renderPair(opts = {}) {
  const x = makeInstance().exports;
  x.vibe_wasm_init(SR);
  const set = (i, v) => x.vibe_wasm_param_set(i, v);
  const seconds = opts.seconds ?? 1.0;
  const hold = opts.hold ?? 0.5;

  /* A style is a one-shot patch. Set it first, then turn everything off and
   * apply the explicit overrides, just like a config load does. */
  set(P.style, opts.style ?? 0);
  for (const i of FX_OFF) set(i, 0);
  for (const i of [4, 5, 6, 7]) set(i, 1);       // NAM/IR slots bypassed
  set(13, 0);                                    // AUTO / keys
  set(14, opts.instrument ?? 0);
  /* Voice metrics isolate the source; the bass character EQ is checked below
   * with dedicated parameter assertions, not mixed into pitch/depth windows. */
  set(9, 0); set(10, 0); set(11, 0); set(12, 1);
  set(19, opts.bassStyle ?? 0);
  set(37, opts.pickup ?? 1);
  set(38, opts.tone ?? 1);
  set(39, opts.humbucker ? 1 : 0);
  set(P.voice, opts.voice ?? 0);
  /* Slap is isolated in these tests. Cases that need it opt in explicitly so
   * the random trigger cannot make the other measurements nondeterministic. */
  set(P.slap_on, opts.slap_on ? 1 : 0);
  set(P.slap_probability, opts.slap_probability ?? 0);
  set(P.slap_level, opts.slap_level ?? 0.25);
  set(P.slap_tone, opts.slap_tone ?? 0);
  if (opts.echo_on) {
    set(P.echo_on, 1);
    set(P.echo_mode, opts.echo_mode ?? 1);
    set(P.echo_time, opts.echo_time ?? 350);
    set(P.echo_feedback, opts.echo_feedback ?? 0.35);
    set(P.echo_mix, opts.echo_mix ?? 0.25);
  }
  if (opts.body_on) {
    set(P.body_on, 1);
    set(P.body_type, opts.body_type ?? 0);
    set(P.body_mix, opts.body_mix ?? 0.20);
  }
  if (opts.wah_on) set(25, 1);
  set(26, opts.wah_sensitivity ?? 0.45);         // legacy aliases of the full engine
  set(27, opts.wah_depth ?? 0.35);
  /* Choice values are plain integers; Hz / ms / seconds are x1000 in g_fx. */
  set(P.wah_mode, opts.wah_mode ?? 2);
  set(P.wah_voicing, opts.wah_voicing ?? 0);
  set(P.wah_shape, opts.wah_shape ?? 0);
  set(P.wah_speed, opts.wah_speed ?? 2.4);
  set(P.wah_res, opts.wah_res ?? 5.5);
  set(P.wah_low, opts.wah_low ?? 330);
  set(P.wah_high, opts.wah_high ?? 3400);
  set(P.wah_attack, opts.wah_attack ?? 12);
  set(P.wah_release, opts.wah_release ?? 180);
  set(P.wah_hold, opts.wah_hold ?? 120);
  set(P.wah_drive, opts.wah_drive ?? 0.2);
  set(P.wah_mix, opts.wah_mix ?? 0.9);
  if (opts.leslie_on) set(P.leslie_on, 1);
  set(P.leslie_speed, opts.leslie_speed ?? 1);
  set(P.leslie_ramp, opts.leslie_ramp ?? 1.5);
  set(P.leslie_balance, opts.leslie_balance ?? 0.55);
  set(P.leslie_depth, opts.leslie_depth ?? 0.75);
  set(P.leslie_drive, opts.leslie_drive ?? 0.25);
  set(P.low_cpu, opts.low_cpu ? 1 : 0);
  if (opts.tremolo_on) {
    set(P.tremolo_on, 1);
    set(P.tremolo_depth, opts.tremolo_depth ?? 0.55);
    set(P.tremolo_rate, opts.tremolo_rate ?? 5.2);
    set(P.tremolo_shape, opts.tremolo_shape ?? 0);
  }
  if (opts.chorus_on) {
    set(P.chorus_on, 1);
    set(P.chorus_mix, opts.chorus_mix ?? 0.45);
    set(P.chorus_rate, opts.chorus_rate ?? 0.45);
    set(P.chorus_depth, opts.chorus_depth ?? 0.55);
  }
  if (opts.flanger_on) {
    set(P.flanger_on, 1);
    set(P.flanger_mix, opts.flanger_mix ?? 0.50);
    set(P.flanger_rate, opts.flanger_rate ?? 0.35);
    set(P.flanger_depth, opts.flanger_depth ?? 0.55);
  }
  if (opts.octave_on) {
    set(P.octave_on, 1);
    set(P.octave_sub, opts.octave_sub ?? 0.60);
    set(P.octave_up, opts.octave_up ?? 0.45);
    set(P.octave_mix, opts.octave_mix ?? 0.70);
  }
  /* CC4 / CC11 / CC1 and the hardware expression jack all move the wah pedal. */
  if (opts.midi) {
    const cc = opts.midi.cc ?? 11, value = opts.midi.value ?? 0;
    x.vibe_wasm_event(5, 0, 0, 0, 0xB0 | (cc << 8) | (value << 16));
  }
  if (opts.pedal !== undefined) x.vibe_wasm_event(6, 1, 0, opts.pedal, 0);

  // SDK IO block: input 1 at 0, output L at 256, output R at 512 floats.
  const io = x.vibe_wasm_io();
  const buf = new Float32Array(x.memory.buffer, io, 1024);
  const outL = new Float32Array(Math.round(SR * seconds));
  const outR = new Float32Array(Math.round(SR * seconds));
  const note = opts.note ?? 60;
  let off = 0, n = 0, released = false;
  x.vibe_wasm_event(9, note, 1, opts.velocity ?? 0.9, 0);
  while (off < outL.length) {
    const frames = Math.min(BLOCK, outL.length - off);
    set(13, 0);
    buf.fill(0);
    x.vibe_wasm_audio(frames, 0);
    outL.set(buf.subarray(256, 256 + frames), off);
    outR.set(buf.subarray(512, 512 + frames), off);
    off += frames;
    n += frames;
    if (!released && n >= Math.floor(SR * hold)) {
      x.vibe_wasm_event(9, note, 0, 0, 0);
      released = true;
    }
  }
  if (!released) x.vibe_wasm_event(9, note, 0, 0, 0);
  return { left: outL, right: outR };
}

function render(opts = {}) {
  return renderPair(opts).left;
}

function bandEnergy(signal, fromSec, toSec, cutoff) {
  const from = Math.max(0, Math.floor(SR * fromSec));
  const to = Math.min(signal.length, Math.floor(SR * toSec));
  const a = 1 - Math.exp(-2 * Math.PI * cutoff / SR);
  let lp = 0, low = 0, high = 0, energy = 0, count = 0;
  for (let i = from; i < to; i++) {
    const v = signal[i];
    lp += a * (v - lp);
    low += lp * lp;
    high += (v - lp) * (v - lp);
    energy += v * v;
    count++;
  }
  return {
    rms: Math.sqrt(energy / (count || 1)),
    bright: high / (low + high + 1e-12),
  };
}

function windowRms(signal, from, to) {
  return +bandEnergy(signal, from, to, 2000).rms.toFixed(5);
}

function windowBright(signal, from, to) {
  return +bandEnergy(signal, from, to, 2000).bright.toFixed(4);
}

/* Share of energy below 180 Hz: a thicker, deeper bass keeps more of its
 * fundamental and low mids than the same note played on the guitar. */
function lowRatio(signal, from, to) {
  const start = Math.floor(SR * from), end = Math.min(signal.length, Math.floor(SR * to));
  const a = 1 - Math.exp(-2 * Math.PI * 180 / SR);
  let lp = 0, low = 0, total = 0;
  for (let i = start; i < end; i++) {
    const v = signal[i];
    lp += a * (v - lp);
    low += lp * lp;
    total += v * v;
  }
  return +(low / (total + 1e-12)).toFixed(4);
}

/* Compare the held part of a note with the part after note-off. A longer,
 * pitch-scaled bass release keeps more energy in the 0.62-0.95 s window. */
function tailRatio(signal) {
  const early = windowRms(signal, 0.05, 0.35);
  const late = windowRms(signal, 0.62, 0.95);
  return +(late / (early + 1e-6)).toFixed(4);
}

function diffRms(a, b, from, to) {
  const start = Math.floor(SR * from), end = Math.min(a.length, b.length, Math.floor(SR * to));
  let sum = 0, n = 0;
  for (let i = start; i < end; i++) { const d = a[i] - b[i]; sum += d * d; n++; }
  return +Math.sqrt(sum / (n || 1)).toFixed(5);
}

function near(a, b, eps = 0.002) {
  return Math.abs(a - b) <= eps;
}

/* Goertzel power at one frequency, normalised by window length so amplitudes
 * roughly match the time-domain RMS. Used to prove the octaver adds its own
 * sub / upper octave instead of only reshaping the dry note. */
function toneEnergy(signal, hz, fromSec, toSec) {
  const start = Math.floor(SR * fromSec), end = Math.min(signal.length, Math.floor(SR * toSec));
  const w = 2 * Math.PI * hz / SR, c = 2 * Math.cos(w);
  let s0 = 0, s1 = 0, s2 = 0;
  for (let i = start; i < end; i++) {
    s0 = signal[i] + c * s1 - s2;
    s2 = s1;
    s1 = s0;
  }
  const power = s1 * s1 + s2 * s2 - c * s1 * s2;
  const n = end - start;
  return power / (n * n + 1e-12);
}

/* Peak-to-trough ratio of short-window RMS, used to see tremolo modulation. */
function modRange(signal, fromSec, toSec, winSec) {
  const start = Math.floor(SR * fromSec), end = Math.min(signal.length, Math.floor(SR * toSec));
  const win = Math.max(1, Math.floor(SR * winSec));
  let lo = Infinity, hi = 0;
  for (let i = start; i + win <= end; i += win) {
    let sum = 0;
    for (let k = 0; k < win; k++) sum += signal[i + k] * signal[i + k];
    const r = Math.sqrt(sum / win);
    if (r < lo) lo = r;
    if (r > hi) hi = r;
  }
  return +(hi / (lo + 1e-9)).toFixed(4);
}

function metrics(signal) {
  const mean = signal.reduce((a, b) => a + b, 0) / signal.length;
  let peak = 0, rms = 0, bad = 0;
  for (const v of signal) {
    if (!Number.isFinite(v)) bad++;
    peak = Math.max(peak, Math.abs(v));
    rms += (v - mean) * (v - mean);
  }
  rms = Math.sqrt(rms / signal.length);
  const band = bandEnergy(signal.subarray(Math.floor(SR / 20)), 0, 2.0, 2000);
  // Autocorrelation on a settled window; the strongest lag is the period.
  const from = Math.floor(SR * 0.2), to = Math.floor(SR * 0.65);
  let best = -Infinity, bestLag = 0;
  for (let lag = 100; lag < 2200; lag++) {
    let sum = 0, count = 0;
    for (let i = from; i + lag < to; i += 2) {
      sum += (signal[i] - mean) * (signal[i + lag] - mean);
      count++;
    }
    if (!count) break;
    const score = sum / count;
    if (score > best) { best = score; bestLag = lag; }
  }
  return {
    peak: +peak.toFixed(4),
    rms: +rms.toFixed(5),
    bright: +band.bright.toFixed(4),
    hz: bestLag ? +(SR / bestLag).toFixed(1) : 0,
    bad,
  };
}

function styleValues(preset, before) {
  const x = makeInstance().exports;
  x.vibe_wasm_init(SR);
  /* Integer-like object keys enumerate numerically, so sort explicitly: the
   * instrument must be chosen before EQ values that are meant to override it. */
  if (before) {
    const rank = (id) => id === '14' ? 0 :
                  ['9', '10', '11', '12'].includes(id) ? 2 : 1;
    const entries = Object.entries(before).sort(
      (a, b) => rank(a[0]) - rank(b[0]) || +a[0] - +b[0]);
    for (const [id, value] of entries) x.vibe_wasm_param_set(+id, value);
  }
  x.vibe_wasm_param_set(P.style, preset);
  const ids = [9, 10, 11, 12, 14, 19, 25, 28, 33, 37, 38, 39, 40, 41, 45, 46,
               47, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62,
               63, 64, 65, 66, 67, 68, 69, 70, 71, 72,
               73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88];
  const values = {};
  for (const id of ids) values[id] = x.vibe_wasm_param_value(id);
  return values;
}

/* Device preset page is the start page: MENU x4 reaches FX, K6 is Panic. It
 * must clear all twelve effect switches (including Leslie and the 1.10 pedals)
 * and leave EQ / the NAM/IR slots alone. */
function panicValues() {
  const x = makeInstance().exports;
  x.vibe_wasm_init(SR);
  const set = (i, v) => x.vibe_wasm_param_set(i, v);
  for (const i of FX_OFF) set(i, 1);
  for (let i = 0; i < 4; i++) set(i, 1.4);
  for (let i = 4; i < 8; i++) set(i, 0);
  set(9, 3.5); set(10, -2.5); set(11, 1.5); set(12, 1);
  for (let i = 0; i < 4; i++) x.vibe_wasm_event(3, 19, 1, 0, 0); // PRESETS -> FX
  x.vibe_wasm_event(3, 15, 1, 0, 0);                             // VB_K6
  const values = {};
  for (const i of FX_OFF) values['fx' + i] = x.vibe_wasm_param_value(i);
  for (let i = 0; i < 4; i++) values['level' + i] = x.vibe_wasm_param_value(i);
  for (let i = 4; i < 8; i++) values['bypass' + i] = x.vibe_wasm_param_value(i);
  for (const i of [9, 10, 11, 12]) values['eq' + i] = x.vibe_wasm_param_value(i);
  return values;
}

const cases = {
  guitar_bridge: { instrument: 0, pickup: 0, note: 60 },
  guitar_neck: { instrument: 0, pickup: 4, note: 60 },
  bass_thumb: { instrument: 1, bassStyle: 0, note: 45 },
  bass_slap: { instrument: 1, bassStyle: 2, note: 45 },
  upright: { instrument: 4, bassStyle: 3, note: 45 },
  upright_slap: { instrument: 4, bassStyle: 2, note: 45,
    slap_on: true, slap_probability: 1, slap_level: 0.8 },
  guitar_low_note: { instrument: 0, note: 45 },
};
/* Keep the rendered voices: depth and tail look at different windows of the
 * same note, and later checks compare bass and guitar at the same pitch. */
const rendered = {};
for (const [name, opts] of Object.entries(cases)) rendered[name] = render(opts);
const out = {};
for (const [name, signal] of Object.entries(rendered)) {
  out[name] = {
    ...metrics(signal),
    depth: lowRatio(signal, 0.05, 0.45),
    tail: tailRatio(signal),
  };
}

const echoBase = { instrument: 0, pickup: 0, tone: 1, note: 72, hold: 0.08, seconds: 1.6 };
const echoOff = render(echoBase);
const echoAnalogue = render({ ...echoBase, echo_on: true, echo_mode: 0,
  echo_time: 250, echo_feedback: 0.65, echo_mix: 0.6 });
const echotape = render({ ...echoBase, echo_on: true, echo_mode: 1,
  echo_time: 250, echo_feedback: 0.65, echo_mix: 0.6 });
const rig = {
  echo_off_tail: windowRms(echoOff, 0.75, 1.5),
  echo_repeat_1: windowRms(echoAnalogue, 0.22, 0.36),
  echo_repeat_2: windowRms(echoAnalogue, 0.47, 0.61),
  echo_repeat_3: windowRms(echoAnalogue, 0.72, 0.86),
  echo_tail: windowRms(echoAnalogue, 0.75, 1.5),
  echo_analogue_bright: windowBright(echoAnalogue, 0.5, 1.5),
  echo_tape_bright: windowBright(echotape, 0.5, 1.5),
};

const voiceBase = { instrument: 0, pickup: 0, tone: 1, note: 60, hold: 0.5 };
const voices = {};
for (let v = 0; v < 4; v++) voices[v] = metrics(render({ ...voiceBase, voice: v }));
const bodyOff = render({ ...voiceBase, pickup: 1, body_on: false });
const bodyAcoustic = render({ ...voiceBase, pickup: 1, body_on: true,
  body_type: 2, body_mix: 0.9 });
rig.body_off_bright = metrics(bodyOff).bright;
rig.body_acoustic_bright = metrics(bodyAcoustic).bright;
rig.body_off_rms = metrics(bodyOff).rms;
rig.body_acoustic_rms = metrics(bodyAcoustic).rms;

const slapBase = { instrument: 4, bassStyle: 3, note: 45, velocity: 0.95,
                   seconds: 0.25, hold: 0.08, pickup: 1 };
const slapOff = render(slapBase);
const slapWarm = render({ ...slapBase, slap_on: true, slap_probability: 1,
                          slap_level: 0.8, slap_tone: 0 });
const slapTight = render({ ...slapBase, slap_on: true, slap_probability: 1,
                           slap_level: 0.8, slap_tone: 2 });
const slapSoftOn = render({ ...slapBase, velocity: 0.5, slap_on: true,
                            slap_probability: 1, slap_level: 0.8 });
const slapSoftOff = render({ ...slapBase, velocity: 0.5 });
const electricBase = { instrument: 1, bassStyle: 0, note: 45, velocity: 0.95,
                       seconds: 0.2, hold: 0.08, pickup: 1 };
const electricOff = render(electricBase);
const electricArmed = render({ ...electricBase, slap_on: true,
                               slap_probability: 0, slap_level: 0.8 });
const electricOn = render({ ...electricBase, slap_on: true, slap_probability: 1,
                            slap_level: 0.8 });
rig.slap_attack = diffRms(slapWarm, slapOff, 0, 0.04);
rig.slap_early = windowRms(slapWarm, 0, 0.03);
rig.slap_late = windowRms(slapWarm, 0.12, 0.22);
rig.slap_soft_gate = diffRms(slapSoftOn, slapSoftOff, 0, 0.04);
rig.slap_tone_diff = diffRms(slapWarm, slapTight, 0, 0.04);
rig.slap_electric_gate = diffRms(electricArmed, electricOff, 0, 0.08);
rig.slap_electric_diff = diffRms(electricOn, electricOff, 0, 0.08);

/* Upright's microphone pickup has no magnetic humbucker blend to switch. */
const micPlain = render({ instrument: 4, bassStyle: 3, note: 45, pickup: 1,
                          humbucker: false, seconds: 0.3, hold: 0.08 });
const micHum = render({ instrument: 4, bassStyle: 3, note: 45, pickup: 1,
                        humbucker: true, seconds: 0.3, hold: 0.08 });
rig.upright_mic_humbucker_diff = diffRms(micPlain, micHum, 0.05, 0.25);

/* 1.9: the full wah engine keeps the legacy aliases but adds modes, voicings,
 * sweep shapes and a lean low-CPU path. Leslie is a stereo post effect. */
const wahBase = { instrument: 0, pickup: 0, tone: 1, note: 60,
                  hold: 0.5, seconds: 1.1, wah_sensitivity: 0.8,
                  wah_depth: 0.8, wah_drive: 0.4, wah_mix: 1.0 };
const wahNoFoot = render(wahBase);
const wahForcedOff = render({ ...wahBase, wah_on: true, wah_mode: 0 });
const wahModes = [];
for (let mode = 1; mode <= 5; mode++)
  wahModes.push(render({ ...wahBase, wah_on: true, wah_mode: mode }));
rig.wah_off_override = diffRms(wahForcedOff, wahNoFoot, 0.05, 1.0);
rig.wah_mode_diffs = wahModes.map((signal) => diffRms(signal, wahNoFoot, 0.05, 1.0));
rig.wah_alias_diff = diffRms(
  render({ ...wahBase, wah_on: true, wah_mode: 2, wah_sensitivity: 0.1, wah_depth: 0.1 }),
  render({ ...wahBase, wah_on: true, wah_mode: 2, wah_sensitivity: 0.95, wah_depth: 0.95 }),
  0.05, 1.0);
rig.wah_shape_diff = diffRms(
  render({ ...wahBase, wah_on: true, wah_mode: 1, wah_shape: 0 }),
  render({ ...wahBase, wah_on: true, wah_mode: 1, wah_shape: 3 }), 0.05, 1.0);
rig.wah_voicing_diff = diffRms(
  render({ ...wahBase, wah_on: true, wah_mode: 1, wah_voicing: 0 }),
  render({ ...wahBase, wah_on: true, wah_mode: 1, wah_voicing: 1 }), 0.05, 1.0);
rig.wah_low_cpu_diff = diffRms(
  render({ ...wahBase, wah_on: true, wah_mode: 1 }),
  render({ ...wahBase, wah_on: true, wah_mode: 1, low_cpu: true }), 0.05, 1.0);

const pedalBase = { ...wahBase, wah_on: true, wah_mode: 5, wah_attack: 4 };
const pedalLow = render({ ...pedalBase, pedal: 0 });
const pedalHigh = render({ ...pedalBase, pedal: 1 });
const ccHigh = [4, 11, 1].map((cc) => render({ ...pedalBase, midi: { cc, value: 127 } }));
rig.wah_pedal_diff = diffRms(pedalLow, pedalHigh, 0.05, 1.0);
rig.wah_cc4_diff = diffRms(pedalLow, ccHigh[0], 0.05, 1.0);
rig.wah_cc11_diff = diffRms(pedalLow, ccHigh[1], 0.05, 1.0);
rig.wah_cc1_diff = diffRms(pedalLow, ccHigh[2], 0.05, 1.0);
rig.wah_cc_matches_jack = ccHigh.map((signal) => diffRms(signal, pedalHigh, 0.05, 1.0));

const lesBase = { instrument: 0, pickup: 0, tone: 1, note: 60,
                  hold: 0.35, seconds: 2.2, leslie_ramp: 0.05 };
const lesOff = renderPair(lesBase);
const lesStop = renderPair({ ...lesBase, leslie_on: true, leslie_speed: 0 });
const lesMedium = renderPair({ ...lesBase, leslie_on: true, leslie_speed: 2 });
const lesFast = renderPair({ ...lesBase, leslie_on: true, leslie_speed: 3 });
const lesLowCpu = renderPair({ ...lesBase, leslie_on: true, leslie_speed: 2, low_cpu: true });
rig.leslie_off_lr_diff = diffRms(lesOff.left, lesOff.right, 0.1, 2.0);
rig.leslie_stereo_spread = diffRms(lesMedium.left, lesMedium.right, 0.2, 1.8);
rig.leslie_low_cpu_lr_diff = diffRms(lesLowCpu.left, lesLowCpu.right, 0.1, 2.0);
rig.leslie_stop_vs_medium = diffRms(lesStop.left, lesMedium.left, 0.3, 1.8);
rig.leslie_medium_vs_fast = diffRms(lesMedium.left, lesFast.left, 0.3, 1.8);

/* 1.10: Tremolo, Chorus and Flanger are mono and run before Delay / Echo /
 * Reverb. The octaver is first so its tracker sees the unmodulated note. */
const modBase = { instrument: 0, pickup: 0, tone: 1, note: 60,
                  hold: 0.6, seconds: 1.2 };
const modOff = render(modBase);
const tremOn = render({ ...modBase, tremolo_on: true, tremolo_depth: 0.85,
                        tremolo_rate: 4.0 });
const tremSlow = render({ ...modBase, tremolo_on: true, tremolo_depth: 0.85,
                          tremolo_rate: 1.0 });
const tremSquare = render({ ...modBase, tremolo_on: true, tremolo_depth: 0.85,
                            tremolo_rate: 4.0, tremolo_shape: 2 });
const tremZero = render({ ...modBase, tremolo_on: true, tremolo_depth: 0,
                          tremolo_rate: 4.0 });
rig.tremolo_on_diff = diffRms(modOff, tremOn, 0.1, 1.05);
rig.tremolo_rate_diff = diffRms(tremOn, tremSlow, 0.1, 1.05);
rig.tremolo_shape_diff = diffRms(tremOn, tremSquare, 0.1, 1.05);
rig.tremolo_zero_diff = diffRms(modOff, tremZero, 0.1, 1.05);
rig.tremolo_off_range = modRange(modOff, 0.1, 0.55, 0.02);
rig.tremolo_on_range = modRange(tremOn, 0.1, 0.55, 0.02);

const chorusOn = render({ ...modBase, chorus_on: true, chorus_mix: 0.8,
                          chorus_rate: 0.45, chorus_depth: 0.7 });
const chorusShallow = render({ ...modBase, chorus_on: true, chorus_mix: 0.8,
                               chorus_rate: 0.45, chorus_depth: 0.1 });
const chorusFast = render({ ...modBase, chorus_on: true, chorus_mix: 0.8,
                            chorus_rate: 2.0, chorus_depth: 0.7 });
rig.chorus_on_diff = diffRms(modOff, chorusOn, 0.15, 1.05);
rig.chorus_depth_diff = diffRms(chorusOn, chorusShallow, 0.15, 1.05);
rig.chorus_rate_diff = diffRms(chorusOn, chorusFast, 0.15, 1.05);

const flangerOn = render({ ...modBase, flanger_on: true, flanger_mix: 0.8,
                           flanger_rate: 0.35, flanger_depth: 0.7 });
const flangerShallow = render({ ...modBase, flanger_on: true, flanger_mix: 0.8,
                                flanger_rate: 0.35, flanger_depth: 0.1 });
const flangerFast = render({ ...modBase, flanger_on: true, flanger_mix: 0.8,
                             flanger_rate: 3.0, flanger_depth: 0.7 });
rig.flanger_on_diff = diffRms(modOff, flangerOn, 0.15, 1.05);
rig.flanger_depth_diff = diffRms(flangerOn, flangerShallow, 0.15, 1.05);
rig.flanger_rate_diff = diffRms(flangerOn, flangerFast, 0.15, 1.05);

const octBase = { ...modBase, hold: 0.8, seconds: 1.4 };
const octOff = render(octBase);
const octPitch = metrics(octOff).hz;
const octSub = render({ ...octBase, octave_on: true, octave_sub: 0.9,
                        octave_up: 0, octave_mix: 1.0 });
const octUp = render({ ...octBase, octave_on: true, octave_sub: 0,
                       octave_up: 0.9, octave_mix: 1.0 });
const octZero = render({ ...octBase, octave_on: true, octave_sub: 0.9,
                         octave_up: 0.9, octave_mix: 0 });
rig.octave_pitch = octPitch;
rig.octave_sub_diff = diffRms(octOff, octSub, 0.2, 0.85);
rig.octave_up_diff = diffRms(octOff, octUp, 0.2, 0.85);
rig.octave_sub_vs_up = diffRms(octSub, octUp, 0.2, 0.85);
rig.octave_zero_diff = diffRms(octOff, octZero, 0.2, 0.85);
rig.octave_sub_tone = +(toneEnergy(octSub, octPitch / 2, 0.2, 0.85) /
                        (toneEnergy(octOff, octPitch / 2, 0.2, 0.85) + 1e-12)).toFixed(3);
rig.octave_up_tone = +(toneEnergy(octUp, octPitch * 2, 0.2, 0.85) /
                       (toneEnergy(octOff, octPitch * 2, 0.2, 0.85) + 1e-12)).toFixed(3);

const panic = panicValues();
const customBefore = { 49: 2, 40: 0, 28: 0, 14: 1,
                       9: 3.5, 10: -2.5, 11: 1.5, 12: 1,
                       50: 1, 51: 0.6, 52: 0.7, 53: 2,
                       54: 1, 55: 2, 56: 3, 57: 5, 58: 9, 59: 500,
                       60: 5000, 61: 30, 62: 400, 63: 250, 64: 0.7,
                       65: 0.8, 66: 1, 67: 3, 68: 0.2, 69: 0.8,
                       70: 0.9, 71: 0.8, 72: 1,
                       73: 1, 74: 0.8, 75: 6, 76: 2,
                       77: 1, 78: 0.7, 79: 1.2, 80: 0.6,
                       81: 1, 82: 0.6, 83: 0.9, 84: 0.5,
                       85: 1, 86: 0.8, 87: 0.3, 88: 0.5 };
const styles = {
  rock: styleValues(3),
  legacyEq: styleValues(3, { 9: 4, 10: -2, 11: 3, 12: 1 }),
  jazz: styleValues(4),
  country: styleValues(6),
  acoustic: styleValues(8),
  custom: styleValues(0, customBefore),
  jazzDouble: styleValues(9),
  rockabillyDouble: styleValues(10),
  memphis: styleValues(11),
  motown: styleValues(12),
  rockBass: styleValues(13),
  funkBass: styleValues(14),
  acousticGuitar: styleValues(15),
  electricGuitar: styleValues(16),
  jazzSolo: styleValues(17),
  doubleBassOctave: styleValues(18),
};

console.log(JSON.stringify({ voices: out, rig, pickup_voices: voices, styles, panic }, null, 2));

const fail = [];
if (!(out.guitar_neck.bright < out.guitar_bridge.bright))
  fail.push('neck pickup should be darker than bridge');
if (!(out.bass_thumb.hz > out.guitar_low_note.hz * 0.4 &&
      out.bass_thumb.hz < out.guitar_low_note.hz * 0.6))
  fail.push('bass should play about an octave below guitar');
if (!(out.upright.hz > out.guitar_low_note.hz * 0.4 &&
      out.upright.hz < out.guitar_low_note.hz * 0.6))
  fail.push('upright bass should play about an octave below guitar');
if (!(out.bass_slap.bright > out.bass_thumb.bright))
  fail.push('slap bass should be brighter than thumb bass');
if (!(out.bass_thumb.depth > out.guitar_low_note.depth * 3.5 &&
      out.upright.depth > out.guitar_low_note.depth * 2.8))
  fail.push('Electric bass should carry a fuller three-string low end, and upright a clearly deeper one, than guitar');
if (!(out.bass_thumb.tail > out.guitar_low_note.tail * 2.5 &&
      out.upright.tail > out.guitar_low_note.tail * 2.5))
  fail.push('Bass and upright notes should ring longer than guitar instead of sounding staccato');
if (!(out.upright.tail > out.bass_thumb.tail * 1.12))
  fail.push('Double bass notes should sustain longer than electric bass notes');
if (!(rig.upright_mic_humbucker_diff < 1e-5))
  fail.push('Upright microphone pickup should ignore the magnetic humbucker blend');
if (Object.values(out).some((m) => m.bad || m.peak <= 0))
  fail.push('non-finite or silent output');

if (!(rig.echo_tail > rig.echo_off_tail * 4 + 1e-5))
  fail.push('Echo repeats should keep a tail audible after the note stops');
if (!(rig.echo_repeat_1 > rig.echo_off_tail &&
      rig.echo_repeat_2 > rig.echo_off_tail &&
      rig.echo_repeat_3 > rig.echo_off_tail))
  fail.push('Echo should produce successive repeats at the delay time');
if (!(rig.echo_tape_bright < rig.echo_analogue_bright - 0.002))
  fail.push('Tape Echo should be darker than Analogue Echo');

if (!(Math.abs(rig.body_acoustic_bright - rig.body_off_bright) > 0.002 ||
      Math.abs(rig.body_acoustic_rms - rig.body_off_rms) > rig.body_off_rms * 0.03))
  fail.push('Body Resonator should audibly colour the instrument');

if (!(rig.slap_attack > 0.001))
  fail.push('Upright slap should add a measurable transient on a hard note');
if (!(rig.slap_early > rig.slap_late * 1.5))
  fail.push('Upright slap burst should decay quickly');
if (!(rig.slap_soft_gate < 1e-6))
  fail.push('Soft notes below velocity 100/127 must not trigger slap');
if (!(rig.slap_tone_diff > 0.0002))
  fail.push('Warm and Tight slap tones should differ');
if (!(rig.slap_electric_gate < 1e-6))
  fail.push('Slap probability 0 must gate electric slap off');
if (!(rig.slap_electric_diff > 0.00002))
  fail.push('Funk-style electric slap should add a measurable pop');

if (Object.values(voices).some((m) => m.bad || m.peak <= 0))
  fail.push('a pickup voice is silent or non-finite');
if (!(voices[3].rms > voices[0].rms * 1.01 || voices[3].bright < voices[0].bright - 0.002))
  fail.push('Hot Humbucker voice should differ from Single Coil');

if (!(styles.rock[49] === 2 && styles.rock[28] === 1 &&
      styles.rock[40] === 1 && styles.rock[41] === 1 && styles.rock[45] === 1))
  fail.push('Rock preset should patch voice, body, Delay and Tape Echo');
if (!(styles.acoustic[14] === 2 && styles.acoustic[28] === 1 &&
      styles.acoustic[40] === 1 && styles.acoustic[41] === 1))
  fail.push('Acoustic preset should patch 12 String and Tape Echo');
if (!(near(styles.legacyEq[9], 4) && near(styles.legacyEq[10], -2) &&
      near(styles.legacyEq[11], 3) && styles.legacyEq[12] === 1))
  fail.push('Legacy style presets must leave EQ untouched');
if (!(styles.rock[50] === 1 && near(styles.rock[51], 0.2) &&
      near(styles.rock[52], 0.25) && styles.rock[53] === 0))
  fail.push('Rock preset should set the default Warm slap');
if (!(near(styles.jazz[51], 0.1) && near(styles.jazz[52], 0.12)))
  fail.push('Jazz preset should use a rare, low slap');
if (!(near(styles.country[51], 0.5) && near(styles.country[52], 0.45) &&
      styles.country[53] === 1))
  fail.push('Country preset should use a frequent, Woody slap');
if (!(styles.custom[14] === 1 && styles.custom[28] === 0 &&
      styles.custom[40] === 0 && styles.custom[49] === 2 &&
      styles.custom[50] === 1 && near(styles.custom[51], 0.6) &&
      near(styles.custom[52], 0.7) && styles.custom[53] === 2))
  fail.push('Custom must leave the rig untouched');
for (const [id, value] of Object.entries(customBefore)) {
  if (!near(styles.custom[id], value, 0.0001))
    fail.push(`Custom must leave parameter ${id} untouched (${styles.custom[id]} != ${value})`);
}

/* Instrument-first presets: character, FX and a tailored EQ. Bass presets
 * deliberately have no Delay or Echo, and all presets leave the 1.9 engine. */
const eqIs = (s, bass, mid, treble) =>
  near(s[9], bass) && near(s[10], mid) && near(s[11], treble) && s[12] === 1;
const BASS_EQ = [18, -9, -14];
const instrumentEqValues = (type) => {
  const x = makeInstance().exports;
  x.vibe_wasm_init(SR);
  x.vibe_wasm_param_set(P.style, 0);
  x.vibe_wasm_param_set(14, type);
  const values = {};
  for (const id of [9, 10, 11, 12]) values[id] = x.vibe_wasm_param_value(id);
  return values;
};
const bassPresets = {
  'Jazz Double Bass': styles.jazzDouble, 'Rockabilly Double Bass': styles.rockabillyDouble,
  'Memphis Electric Bass': styles.memphis, 'Motown Electric Bass': styles.motown,
  'Rock Bass': styles.rockBass, 'Funk Bass': styles.funkBass,
};
for (const [name, s] of Object.entries(bassPresets)) {
  if (!(s[14] === 1 || s[14] === 4))
    fail.push(`${name} must select a bass instrument`);
  if (!(s[40] === 0 && s[28] === 0))
    fail.push(`${name} must leave Echo and Delay off`);
  if (!(eqIs(s, ...BASS_EQ)))
    fail.push(`${name} must use the deep bass EQ +18 / -9 / -14 dB`);
}
for (const [name, type] of [['Bass', 1], ['Upright Bass', 4]]) {
  if (!(eqIs(instrumentEqValues(type), ...BASS_EQ)))
    fail.push(`Selecting ${name} must apply the deep bass EQ`);
}
if (!(styles.jazzDouble[14] === 4 && styles.jazzDouble[19] === 3 &&
      styles.jazzDouble[45] === 1 && styles.jazzDouble[46] === 2 &&
      styles.jazzDouble[50] === 1 && near(styles.jazzDouble[51], 0.1) &&
      eqIs(styles.jazzDouble, ...BASS_EQ)))
  fail.push('Jazz Double Bass must be a woody upright with a rare warm slap');
if (!(styles.rockabillyDouble[14] === 4 && styles.rockabillyDouble[19] === 2 &&
      styles.rockabillyDouble[46] === 2 && near(styles.rockabillyDouble[51], 0.52) &&
      styles.rockabillyDouble[53] === 1 && eqIs(styles.rockabillyDouble, ...BASS_EQ)))
  fail.push('Rockabilly Double Bass must be a slap-forward acoustic upright');
if (!(styles.memphis[14] === 1 && styles.memphis[19] === 1 &&
      styles.memphis[37] === 4 && styles.memphis[49] === 2 &&
      styles.memphis[50] === 0 && eqIs(styles.memphis, ...BASS_EQ)))
  fail.push('Memphis Electric Bass must be a round neck-pickup finger bass');
if (!(styles.motown[14] === 1 && styles.motown[19] === 0 &&
      styles.motown[37] === 3 && styles.motown[39] === 0 &&
      styles.motown[50] === 0 && eqIs(styles.motown, ...BASS_EQ)))
  fail.push('Motown Electric Bass must be a round thump with tight compression');
/* The humbucker blend is reported in thousandths (raw 1 -> 0.001), which is
 * enough to turn the DSP switch on without changing the unit test's scale. */
if (!(styles.rockBass[14] === 1 && styles.rockBass[37] === 1 &&
      styles.rockBass[49] === 3 && styles.rockBass[39] > 0 &&
      eqIs(styles.rockBass, ...BASS_EQ)))
  fail.push('Rock Bass must use a hot bridge/middle voice');
if (!(styles.funkBass[14] === 1 && styles.funkBass[50] === 1 &&
      near(styles.funkBass[51], 0.3) && near(styles.funkBass[52], 0.62) &&
      styles.funkBass[53] === 2 && styles.funkBass[25] === 1 &&
      eqIs(styles.funkBass, ...BASS_EQ)))
  fail.push('Funk Bass must pop occasionally with a tight electric snap');
if (!(styles.acousticGuitar[14] === 0 && styles.acousticGuitar[46] === 2 &&
      styles.acousticGuitar[33] === 1 && eqIs(styles.acousticGuitar, 2, 1, 1)))
  fail.push('Acoustic Guitar preset must use a woody body and room');
if (!(styles.electricGuitar[14] === 0 && styles.electricGuitar[28] === 1 &&
      styles.electricGuitar[49] === 3 && eqIs(styles.electricGuitar, 1, 1, 0)))
  fail.push('Electric Guitar preset must set a hot voice and Analog Delay');

/* 1.10 octave presets: Jazz Solo doubles the lead an octave up; Double Bass
 * adds a strong sub octave for walking lines. Other presets switch it off but
 * keep the tuned SUB / UP / MIX values. */
if (!(styles.jazzSolo[14] === 0 && styles.jazzSolo[37] === 4 &&
      styles.jazzSolo[49] === 2 && styles.jazzSolo[46] === 1 &&
      styles.jazzSolo[28] === 0 && styles.jazzSolo[40] === 0 &&
      styles.jazzSolo[85] === 1 && near(styles.jazzSolo[86], 0.15) &&
      near(styles.jazzSolo[87], 0.70) && near(styles.jazzSolo[88], 0.60) &&
      eqIs(styles.jazzSolo, 2, 1, -1)))
  fail.push('Jazz Solo Octave must be a neck-humbucker semi-hollow lead with a clean upper octave');
if (!(styles.doubleBassOctave[14] === 4 && styles.doubleBassOctave[19] === 3 &&
      styles.doubleBassOctave[46] === 2 && styles.doubleBassOctave[85] === 1 &&
      near(styles.doubleBassOctave[86], 0.70) &&
      near(styles.doubleBassOctave[87], 0) &&
      near(styles.doubleBassOctave[88], 0.65) &&
      eqIs(styles.doubleBassOctave, ...BASS_EQ)))
  fail.push('Double Bass Octave must be an upright with a strong sub octave');
if (!(styles.rock[85] === 0 && styles.jazzDouble[85] === 0 &&
      styles.acousticGuitar[85] === 0))
  fail.push('Non-octave presets must switch the Octaver off');

if (!(rig.wah_off_override < 1e-5))
  fail.push('wah_mode Off must switch the wah off even when wah_on is set');
if (!(rig.wah_mode_diffs.every((d) => d > 0.00002)))
  fail.push('Sweep, Envelope, Touch, Talk and Pedal wah modes must all change the sound');
if (!(rig.wah_alias_diff > 0.00005))
  fail.push('legacy wah_sensitivity / wah_depth must still control the full engine');
if (!(rig.wah_shape_diff > 0.00002))
  fail.push('Sine and Square sweep shapes must differ');
if (!(rig.wah_voicing_diff > 0.00002))
  fail.push('Crybaby and Vox wah voicings must differ');
if (!(rig.wah_low_cpu_diff > 0.00002))
  fail.push('Low CPU must switch to the lean wah path');
if (!(rig.wah_pedal_diff > 0.00002 && rig.wah_cc4_diff > 0.00002 &&
      rig.wah_cc11_diff > 0.00002 && rig.wah_cc1_diff > 0.00002))
  fail.push('expression jack and MIDI CC4 / CC11 / CC1 must move Pedal wah');
if (!(rig.wah_cc_matches_jack.every((d) => d < 1e-5)))
  fail.push('CC4 / CC11 / CC1 at 127 must match the expression jack at full travel');

if (!(rig.leslie_off_lr_diff < 1e-5))
  fail.push('Leslie off must keep the output dual mono');
if (!(rig.leslie_stereo_spread > 0.00002))
  fail.push('Leslie must produce a stereo difference');
if (!(rig.leslie_low_cpu_lr_diff < 1e-5))
  fail.push('Low CPU must bypass the Leslie completely');
if (!(rig.leslie_stop_vs_medium > 0.00002))
  fail.push('Leslie Stop and Medium rotor speeds must differ');
if (!(rig.leslie_medium_vs_fast > 0.00002))
  fail.push('Leslie Medium and Fast rotor speeds must differ');

if (!(rig.tremolo_zero_diff < 1e-5))
  fail.push('Tremolo depth 0 must be transparent');
if (!(rig.tremolo_on_diff > 0.00002 &&
      rig.tremolo_on_range > rig.tremolo_off_range * 1.4))
  fail.push('Tremolo must modulate the amplitude');
if (!(rig.tremolo_rate_diff > 0.00002))
  fail.push('Tremolo rate must change the modulation');
if (!(rig.tremolo_shape_diff > 0.00002))
  fail.push('Sine and Square tremolo shapes must differ');

if (!(rig.chorus_on_diff > 0.00002 && rig.chorus_depth_diff > 0.00002 &&
      rig.chorus_rate_diff > 0.00002))
  fail.push('Chorus mix, depth and rate must all change the sound');

if (!(rig.flanger_on_diff > 0.00002 && rig.flanger_depth_diff > 0.00002 &&
      rig.flanger_rate_diff > 0.00002))
  fail.push('Flanger mix, depth and rate must all change the sound');

if (!(rig.octave_zero_diff < 1e-5))
  fail.push('Octaver mix 0 must be transparent');
if (!(rig.octave_sub_diff > 0.00002 && rig.octave_up_diff > 0.00002 &&
      rig.octave_sub_vs_up > 0.00002))
  fail.push('Octaver SUB and UP voices must each change the sound and differ');
if (!(rig.octave_sub_tone > 1.5))
  fail.push(`Octaver SUB must add energy at half the fundamental (${rig.octave_sub_tone})`);
if (!(rig.octave_up_tone > 1.1))
  fail.push(`Octaver UP must add energy at twice the fundamental (${rig.octave_up_tone})`);

if (!(FX_OFF.every((i) => panic['fx' + i] === 0)))
  fail.push('Panic must switch all twelve FX off, including Leslie and the 1.10 pedals');
if (!(near(panic.level0, 1.4) && near(panic.level1, 1.4) &&
      near(panic.level2, 1.4) && near(panic.level3, 1.4) &&
      [4, 5, 6, 7].every((i) => panic['bypass' + i] === 0)))
  fail.push('Panic must leave the NAM/IR slots untouched');
if (!(near(panic.eq9, 3.5) && near(panic.eq10, -2.5) &&
      near(panic.eq11, 1.5) && panic.eq12 === 1))
  fail.push('Panic must leave the EQ untouched');

if (fail.length) {
  console.error('FAILED: ' + fail.join('; '));
  process.exit(1);
}
console.log('PASSED: pickup taps, bass octave, three-string electric depth, tail, electric and upright slap, Echo, Body, pickup voices, wah, Leslie, Tremolo, Chorus, Flanger, Octaver, 12-effect Panic, legacy and 19 style presets');
