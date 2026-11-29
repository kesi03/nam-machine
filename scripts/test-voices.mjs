// Scripted check of the built-in instrument, pickup voices, 1.7 rig FX and 1.8 slap.
//   node scripts/test-voices.mjs sdk/build/nam-machine.wasm
// Renders each case with DAW parameters, then reports pitch, level, brightness
// and a few feature-specific measurements. No audio file or host is needed.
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
 * 20/22/25/28/33 are the original five, 40/45 are the new Echo and Body. */
const FX_OFF = [20, 22, 25, 28, 33, 40, 45];
const P = {
  style: 48, voice: 49,
  echo_on: 40, echo_mode: 41, echo_time: 42, echo_feedback: 43, echo_mix: 44,
  body_on: 45, body_type: 46, body_mix: 47,
  slap_on: 50, slap_probability: 51, slap_level: 52, slap_tone: 53,
};

function render(opts = {}) {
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

  // SDK IO block: input 1 at 0, output L at 256, output R at 512 floats.
  const io = x.vibe_wasm_io();
  const buf = new Float32Array(x.memory.buffer, io, 1024);
  const out = new Float32Array(Math.round(SR * seconds));
  const note = opts.note ?? 60;
  let off = 0, n = 0, released = false;
  x.vibe_wasm_event(9, note, 1, opts.velocity ?? 0.9, 0);
  while (off < out.length) {
    const frames = Math.min(BLOCK, out.length - off);
    set(13, 0);
    buf.fill(0);
    x.vibe_wasm_audio(frames, 0);
    out.set(buf.subarray(256, 256 + frames), off);
    off += frames;
    n += frames;
    if (!released && n >= Math.floor(SR * hold)) {
      x.vibe_wasm_event(9, note, 0, 0, 0);
      released = true;
    }
  }
  if (!released) x.vibe_wasm_event(9, note, 0, 0, 0);
  return out;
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

function diffRms(a, b, from, to) {
  const start = Math.floor(SR * from), end = Math.min(a.length, b.length, Math.floor(SR * to));
  let sum = 0, n = 0;
  for (let i = start; i < end; i++) { const d = a[i] - b[i]; sum += d * d; n++; }
  return +Math.sqrt(sum / (n || 1)).toFixed(5);
}

function near(a, b, eps = 0.002) {
  return Math.abs(a - b) <= eps;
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
  if (before) for (const [id, value] of Object.entries(before)) x.vibe_wasm_param_set(+id, value);
  x.vibe_wasm_param_set(P.style, preset);
  const ids = [14, 19, 28, 40, 41, 45, 49, 50, 51, 52, 53];
  const values = {};
  for (const id of ids) values[id] = x.vibe_wasm_param_value(id);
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
const out = {};
for (const [name, opts] of Object.entries(cases)) out[name] = metrics(render(opts));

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
const electricOn = render({ ...electricBase, slap_on: true, slap_probability: 1,
                            slap_level: 0.8 });
rig.slap_attack = diffRms(slapWarm, slapOff, 0, 0.04);
rig.slap_early = windowRms(slapWarm, 0, 0.03);
rig.slap_late = windowRms(slapWarm, 0.12, 0.22);
rig.slap_soft_gate = diffRms(slapSoftOn, slapSoftOff, 0, 0.04);
rig.slap_tone_diff = diffRms(slapWarm, slapTight, 0, 0.04);
rig.slap_electric_diff = diffRms(electricOn, electricOff, 0, 0.08);

const styles = {
  rock: styleValues(3),
  jazz: styleValues(4),
  country: styleValues(6),
  acoustic: styleValues(8),
  custom: styleValues(0, { 49: 2, 40: 0, 28: 0, 14: 1,
                           50: 1, 51: 0.6, 52: 0.7, 53: 2 }),
};

console.log(JSON.stringify({ voices: out, rig, pickup_voices: voices, styles }, null, 2));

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
if (!(rig.slap_electric_diff < 1e-6))
  fail.push('Slap must not affect electric Bass');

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

if (fail.length) {
  console.error('FAILED: ' + fail.join('; '));
  process.exit(1);
}
console.log('PASSED: pickup taps, bass octave, upright slap, Echo, Body, pickup voices and style presets');
