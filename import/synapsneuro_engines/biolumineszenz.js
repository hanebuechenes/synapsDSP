import { createCvShaper } from './cv_util.js';

// Biolumineszenz-Engine im 3D-Raum – High-Quality-Ausbau mit Mehrstimmigkeit,
// vier umschaltbaren/randomisierbaren Biolumineszenz-Welten, Stereo-Effekten,
// normalisiertem Pegel und Verdrahtung auf UI, CV0-CV3, CVIN & synapsBRAIN.
const TWO_PI = Math.PI * 2;
const WORLDS = ['abyssal', 'reef', 'swarm', 'vent'];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TWO_PI;
  if (x < 0) x += TWO_PI;
  return x;
}

function safe(v, fallback = 0) {
  return Number.isFinite(v) ? v : fallback;
}

function softClip(x, lim = 0.92) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 0.78;
  if (a <= k) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = a - k;
  const span = lim - k;
  return sign * (k + span * (over / (over + span * 1.05)));
}

function lpCoeff(cutoffHz, sr) {
  const f = clamp(cutoffHz, 10, sr * 0.45);
  return clamp(1.0 - Math.exp(-TWO_PI * f / sr), 0.0005, 0.95);
}

function createRng(seed = 0x51a07b2d) {
  let state = (seed >>> 0) || 0x51a07b2d;
  return {
    reseed(s) {
      state = ((Math.floor(Number(s) * 2654435761) ^ 0x9E3779B9) >>> 0) || 0x51a07b2d;
    },
    next01() {
      state = (state + 0x6d2b79f5) >>> 0;
      let t = Math.imul(state ^ (state >>> 15), 1 | state);
      t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    },
    nextSigned() {
      return this.next01() * 2.0 - 1.0;
    },
    range(lo, hi) {
      return lo + this.next01() * (hi - lo);
    },
    pick(arr) {
      return arr[Math.floor(this.next01() * arr.length) % arr.length];
    },
  };
}

function collectParamMaps(payload = {}) {
  const maps = [];
  if (payload && typeof payload === 'object') {
    if (payload.params && typeof payload.params === 'object') maps.push(payload.params);
    if (payload.values && typeof payload.values === 'object') maps.push(payload.values);
    if (payload.nodeParams && typeof payload.nodeParams === 'object') maps.push(payload.nodeParams);
    if (payload.nodeData && typeof payload.nodeData === 'object') {
      if (payload.nodeData.params && typeof payload.nodeData.params === 'object') maps.push(payload.nodeData.params);
      maps.push(payload.nodeData);
    }
    maps.push(payload);
  }
  return maps;
}

function normKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParamValue(payload, keys) {
  const maps = collectParamMaps(payload);
  const list = Array.isArray(keys) ? keys : [keys];
  for (const m of maps) {
    for (const k of list) {
      if (k && Object.prototype.hasOwnProperty.call(m, k) && m[k] !== undefined && m[k] !== null && m[k] !== '') {
        return m[k];
      }
    }
    const low = {};
    for (const [pk, pv] of Object.entries(m)) {
      if (pv !== undefined && pv !== null && pv !== '') {
        low[normKey(pk)] = pv;
      }
    }
    for (const k of list) {
      const nk = normKey(k);
      if (nk && Object.prototype.hasOwnProperty.call(low, nk)) return low[nk];
    }
  }
  return undefined;
}

function normParam(payload, keys, fallbackNorm) {
  const raw = resolveParamValue(payload, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1.001 ? n / 100 : n, 0, 1);
}

function resolveWorld(payload, fallbackIndex = 0) {
  const raw = resolveParamValue(payload, ['WORLD', 'world', 'BIO_WORLD', 'bio_world', 'MODE', 'mode']);
  if (typeof raw === 'string') {
    const low = raw.trim().toLowerCase();
    const idx = WORLDS.indexOf(low);
    if (idx >= 0) return { index: idx, name: WORLDS[idx] };
  }
  if (raw !== undefined && Number.isFinite(Number(raw))) {
    const n = Number(raw);
    const idx = n <= 1 && n >= 0 && WORLDS.length > 1
      ? Math.min(WORLDS.length - 1, Math.floor(n * WORLDS.length))
      : ((Math.round(n) % WORLDS.length) + WORLDS.length) % WORLDS.length;
    return { index: idx, name: WORLDS[idx] };
  }
  const idx = ((fallbackIndex % WORLDS.length) + WORLDS.length) % WORLDS.length;
  return { index: idx, name: WORLDS[idx] };
}

function extractBrainInfluence(payload = {}) {
  const src =
    payload.brain ||
    payload.brainState ||
    resolveParamValue(payload, ['brain', '_brain']) ||
    (payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    null;

  if (!src || typeof src !== 'object') {
    const rawEnergy = resolveParamValue(payload, ['BRAIN_ENERGY', 'brain_energy', 'brainEnergy', 'coherence']);
    const energy = rawEnergy !== undefined ? normParam({ v: rawEnergy }, ['v'], 0.5) : 0.5;
    return { active: false, energy, tension: 0.0, novelty: 0.0, stagnation: 0.0, coherence: 0.5, mode: '' };
  }

  const energy = clamp(Number(src.energy ?? src.activity ?? src.coherence ?? 0.5), 0, 1);
  const tension = clamp(Number(src.tension ?? src.saturation ?? src.stress ?? 0.0), 0, 1);
  const stagnation = clamp(Number(src.stagnation ?? 0.0), 0, 1);
  const novelty = clamp(Number(src.novelty ?? src.drift ?? stagnation), 0, 1);
  const coherence = clamp(Number(src.coherence ?? src.stability ?? 0.5), 0, 1);
  const mode = String(src.mode || '').toLowerCase();
  return { active: true, energy, tension, novelty, stagnation, coherence, mode };
}

function extractCvinSignal(payload = {}) {
  const rawCvIn =
    payload.cvin ??
    payload.cvIn ??
    resolveParamValue(payload, ['CVIN', 'cvin', 'cv_in', 'cvIn']) ??
    (payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let cvInVal = 0;
  let cvInGate = false;

  if (typeof rawCvIn === 'number' && Number.isFinite(rawCvIn)) {
    cvInVal = rawCvIn;
  } else if (typeof rawCvIn === 'string' && rawCvIn.trim()) {
    const x = Number(rawCvIn);
    if (Number.isFinite(x)) cvInVal = x;
  } else if (rawCvIn && typeof rawCvIn === 'object') {
    cvInVal = Number(rawCvIn.value ?? rawCvIn.val ?? rawCvIn.cv ?? 0) || 0;
    cvInGate = Boolean(rawCvIn.gate ?? rawCvIn.trig ?? rawCvIn.trigger ?? false);
  }

  const extraGate = Boolean(
    payload.cvinGate ??
    payload.gate ??
    resolveParamValue(payload, ['CVIN_GATE', 'cvin_gate', 'cvinGate'])
  );

  const normVal = clamp(Math.abs(cvInVal) > 1.5 ? cvInVal / 5.0 : cvInVal, -1.5, 1.5);
  const mag = clamp(Math.abs(normVal), 0, 1.5);
  return { value: normVal, mag, gate: cvInGate || extraGate || Math.abs(normVal) > 0.72 };
}

function spatial3DGains(az, el, dist, stereoW) {
  const a = clamp(az * (0.30 + 0.70 * stereoW), -1.0, 1.0);
  const e = clamp(el, -1.0, 1.0);
  const d = clamp(dist, 0.1, 1.0);
  const pan = clamp(0.5 + 0.48 * a, 0.02, 0.98);
  const atten = 1.0 / (0.55 + d * 0.65);
  const elevL = 1.0 + e * 0.16 * stereoW;
  const elevR = 1.0 - e * 0.16 * stereoW;
  return {
    gL: Math.cos(pan * Math.PI * 0.5) * atten * elevL,
    gR: Math.sin(pan * Math.PI * 0.5) * atten * elevR,
  };
}

export function createEngine({ audioCtx, out }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  const rng = createRng(0x51a07b2d);
  const shapeCv = createCvShaper({ slewSec: 0.28, depth: 0.35, maxLfoHz: 1.2 });
  const srInit = (audioCtx && audioCtx.sampleRate) || 48000;

  // Mehrstimmiger Pool für weiche Blasen & harmonische Biolumineszenz-Töne
  const VOICE_COUNT = 8;
  const voices = Array.from({ length: VOICE_COUNT }, () => ({
    active: false,
    age: 0,
    dur: 0.35,
    f0: 140,
    f1: 220,
    harm: 1.0,
    amp: 0.0,
    ph: 0,
    phH: 0,
    az: rng.range(-0.9, 0.9),
    el: rng.range(-0.7, 0.7),
    dist: rng.range(0.2, 0.9),
  }));

  // 3D-Reflexions- & Echo-Puffer + Stereo-Chorus-Delay
  const roomLen = Math.max(64000, Math.floor(srInit * 2.4));
  const roomL = new Float32Array(roomLen);
  const roomR = new Float32Array(roomLen);
  let roomIdx = 0;

  const chorusLen = Math.max(4096, Math.floor(srInit * 0.12));
  const chorusBufL = new Float32Array(chorusLen);
  const chorusBufR = new Float32Array(chorusLen);
  let chorusIdx = 0;

  // Organische Puls-, Harmonie- & Schimmer-Schichten
  let phDepth = rng.range(0, TWO_PI);
  let phPulseA = rng.range(0, TWO_PI);
  let phPulseB = rng.range(0, TWO_PI);
  let phChord1 = rng.range(0, TWO_PI);
  let phChord2 = rng.range(0, TWO_PI);
  let phChord3 = rng.range(0, TWO_PI);
  let phShimmer1 = rng.range(0, TWO_PI);
  let phShimmer2 = rng.range(0, TWO_PI);

  // Ungleichmäßige Rhythmus-Timer
  let bubbleTimer = rng.range(0.35, 1.4);
  let shimmerBurstEnv = 0.0;
  let shimmerBurstTimer = rng.range(1.4, 4.5);
  let pulseEnvA = 0.45;
  let pulseTimerA = rng.range(1.0, 3.2);
  let pulseEnvB = 0.35;
  let pulseTimerB = rng.range(1.8, 4.8);

  let shimmerAz = rng.range(-0.90, 0.85);
  let shimmerEl = rng.range(-0.6, 0.8);
  let shimmerDist = rng.range(0.25, 0.85);
  let pulseAz = rng.range(-0.90, 0.75);
  let pulseEl = rng.range(-0.7, 0.5);
  let pulseDist = rng.range(0.25, 0.85);

  let worldIndex = 0;
  let lastSeedParam = null;
  let lastCvinGate = false;
  let lpOutL = 0;
  let lpOutR = 0;
  let lpShimmer = 0;

  let targetCfg = {
    bias: 0.50,
    band: 0.52,
    shim: 0.48,
    shimTone: 0.50,
    pulseRate: 0.50,
    space: 0.65,
    level: 0.78,
    stereoW: 0.90,
    chaos: 0.45,
    brainEnergy: 0.50,
    brainTension: 0.0,
    brainNovelty: 0.0,
  };
  let curCfg = { ...targetCfg };

  function spawnBioVoice(worldName, boost = 1.0, freqMult = 1.0) {
    const slot = voices.find((v) => !v.active) || voices.reduce((a, c) => (c.age > a.age ? c : a), voices[0]);
    const baseLift = 0.78 + curCfg.bias * 0.65;
    const fStart = clamp(rng.range(95, 295) * baseLift * freqMult, 65, 620);
    const dir = rng.next01() < 0.75 ? rng.range(1.06, 1.42) : rng.range(0.80, 0.96);
    const fEnd = clamp(fStart * dir, 60, 740);

    const scaleSet = worldName === 'swarm'
      ? [1.0, 1.25, 1.5, 1.875, 2.0]
      : worldName === 'vent'
        ? [0.5, 1.0, 1.5, 2.0]
        : worldName === 'reef'
          ? [1.0, 1.333, 1.5, 2.0]
          : [1.0, 1.5, 2.0];

    slot.active = true;
    slot.age = 0;
    slot.dur = clamp(rng.range(0.22, 0.68) * (0.85 + curCfg.space * 0.4), 0.16, 0.95);
    slot.f0 = fStart;
    slot.f1 = fEnd;
    slot.harm = rng.pick(scaleSet);
    slot.amp = clamp(rng.range(0.08, 0.22) * boost * (0.6 + 0.6 * curCfg.band), 0.03, 0.28);
    slot.ph = rng.range(0, TWO_PI);
    slot.phH = rng.range(0, TWO_PI);
    slot.az = clamp(slot.az + rng.nextSigned() * 0.65, -0.96, 0.96);
    slot.el = clamp(slot.el + rng.nextSigned() * 0.55, -0.90, 0.85);
    slot.dist = rng.range(0.18, 0.92);
  }

  function triggerOrganicEvent(boost = 1.0) {
    const wName = WORLDS[worldIndex] || 'abyssal';
    shimmerBurstEnv = clamp(Math.max(shimmerBurstEnv, 0.9 * boost), 0, 1.3);
    pulseEnvA = clamp(Math.max(pulseEnvA, 0.85 * boost), 0, 1.25);
    pulseEnvB = clamp(Math.max(pulseEnvB, 0.75 * boost), 0, 1.25);
    shimmerAz = rng.range(-0.92, 0.92);
    shimmerEl = rng.range(-0.7, 0.8);
    shimmerDist = rng.range(0.2, 0.9);
    const chord = wName === 'swarm' ? [1.0, 1.25, 1.5] : [1.0, 1.5];
    for (const m of chord) {
      spawnBioVoice(wName, boost * 0.92, m);
    }
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const chL = ev.outputBuffer.getChannelData(0);
    const chR = ev.outputBuffer.getChannelData(1);
    const frames = chL.length;
    const sr = (audioCtx && audioCtx.sampleRate) || srInit;
    const invSr = 1.0 / sr;
    const blockSec = frames * invSr;

    if (targetCfg.level <= 0.002 && curCfg.level <= 0.002) {
      chL.fill(0);
      chR.fill(0);
      return;
    }

    const smoothAlpha = clamp(1.0 - Math.exp(-blockSec / 0.03), 0.04, 0.85);
    curCfg.bias += (targetCfg.bias - curCfg.bias) * smoothAlpha;
    curCfg.band += (targetCfg.band - curCfg.band) * smoothAlpha;
    curCfg.shim += (targetCfg.shim - curCfg.shim) * smoothAlpha;
    curCfg.shimTone += (targetCfg.shimTone - curCfg.shimTone) * smoothAlpha;
    curCfg.pulseRate += (targetCfg.pulseRate - curCfg.pulseRate) * smoothAlpha;
    curCfg.space += (targetCfg.space - curCfg.space) * smoothAlpha;
    curCfg.level += (targetCfg.level - curCfg.level) * smoothAlpha;
    curCfg.stereoW += (targetCfg.stereoW - curCfg.stereoW) * smoothAlpha;
    curCfg.chaos += (targetCfg.chaos - curCfg.chaos) * smoothAlpha;
    curCfg.brainEnergy += (targetCfg.brainEnergy - curCfg.brainEnergy) * smoothAlpha;
    curCfg.brainTension += (targetCfg.brainTension - curCfg.brainTension) * smoothAlpha;
    curCfg.brainNovelty += (targetCfg.brainNovelty - curCfg.brainNovelty) * smoothAlpha;

    const wName = WORLDS[worldIndex] || 'abyssal';
    const bias = curCfg.bias;
    const band = curCfg.band;
    const shim = curCfg.shim;
    const space = curCfg.space;
    const stereoW = curCfg.stereoW;
    const level = curCfg.level;
    const chaos = curCfg.chaos;

    // Ungleichmäßige Rhythmen mit Zufallsvariation
    const pRate = curCfg.pulseRate;
    const rhythmScale = (0.45 + pRate * 1.15 + band * 0.45 + shim * 0.35 + curCfg.brainEnergy * 0.35) * (wName === 'vent' ? 1.2 : 1.0);
    bubbleTimer -= blockSec * rhythmScale * rng.range(0.75, 1.35);
    if (bubbleTimer <= 0.0) {
      if (rng.next01() < (0.45 + band * 0.5)) {
        const count = (wName === 'swarm' || wName === 'reef') && rng.next01() < 0.4 ? 2 : 1;
        for (let k = 0; k < count; k++) {
          spawnBioVoice(wName, rng.range(0.75, 1.25), k === 0 ? 1.0 : rng.pick([1.25, 1.5, 2.0]));
        }
      }
      bubbleTimer = rng.range(0.55, 2.8) / (0.7 + band * 0.8);
    }

    shimmerBurstTimer -= blockSec * (0.55 + shim * 0.9) * rng.range(0.7, 1.4);
    if (shimmerBurstTimer <= 0.0) {
      shimmerBurstEnv = clamp(Math.max(shimmerBurstEnv, rng.range(0.45, 1.05) * (0.4 + shim * 0.8)), 0, 1.3);
      shimmerAz = clamp(shimmerAz + rng.nextSigned() * 0.55, -0.95, 0.95);
      shimmerEl = clamp(shimmerEl + rng.nextSigned() * 0.45, -0.8, 0.85);
      shimmerDist = rng.range(0.2, 0.92);
      shimmerBurstTimer = rng.range(1.5, 5.2) / (0.65 + shim * 0.8);
    }

    pulseTimerA -= blockSec * (0.5 + bias * 0.55 + band * 0.4) * rng.range(0.75, 1.3);
    if (pulseTimerA <= 0.0) {
      pulseEnvA = clamp(Math.max(pulseEnvA, rng.range(0.5, 1.1)), 0, 1.3);
      pulseAz = clamp(pulseAz + rng.nextSigned() * 0.45, -0.90, 0.88);
      pulseEl = clamp(pulseEl + rng.nextSigned() * 0.35, -0.90, 0.65);
      pulseTimerA = rng.range(1.3, 4.0);
    }

    pulseTimerB -= blockSec * (0.4 + shim * 0.6) * rng.range(0.7, 1.35);
    if (pulseTimerB <= 0.0) {
      pulseEnvB = clamp(Math.max(pulseEnvB, rng.range(0.45, 1.05)), 0, 1.3);
      pulseDist = clamp(pulseDist + rng.nextSigned() * 0.35, 0.18, 0.92);
      pulseTimerB = rng.range(1.9, 5.2);
    }

    // 3D-Raum-Reflexionen
    const tapEarlyL = Math.floor(clamp(sr * (0.042 + 0.14 * space), 32, roomLen - 64));
    const tapEarlyR = Math.floor(clamp(sr * (0.072 + 0.19 * space), 32, roomLen - 64));
    const tapMidL  = Math.floor(clamp(sr * (0.26 + 0.55 * space), 80, roomLen - 64));
    const tapMidR  = Math.floor(clamp(sr * (0.39 + 0.68 * space), 80, roomLen - 64));
    const tapLateL = Math.floor(clamp(sr * (0.82 + 0.95 * space), 120, roomLen - 64));
    const tapLateR = Math.floor(clamp(sr * (1.05 + 1.05 * space), 120, roomLen - 64));

    const fb = clamp(0.26 + space * 0.48, 0.0, 0.72);
    const wet = clamp(0.28 + space * 0.48, 0.0, 0.70);
    const dry = 1.0 - 0.12 * wet;

    // Normalisierter Ausgangspegel (~ -9 bis -12 dB Zielbereich bei normalem Level/Mixer)
    const outLpCoeff = lpCoeff(clamp(1850 + shim * 2400 + band * 1100, 850, 5600), sr);
    const shimLpCoeff = lpCoeff(clamp(820 + shim * 1650, 420, 3200), sr);
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const pulseGains = spatial3DGains(pulseAz, pulseEl, pulseDist, stereoW);
    const shimGains = spatial3DGains(shimmerAz, shimmerEl, shimmerDist, stereoW);

    const rootHz = clamp(52 + bias * 72 + (wName === 'vent' ? -8 : 0), 42, 160);
    const ratio2 = wName === 'swarm' ? 1.25 : (wName === 'reef' ? 1.333 : 1.5);
    const ratio3 = wName === 'swarm' ? 1.5 : (wName === 'vent' ? 1.75 : 2.0);

    for (let i = 0; i < frames; i++) {
      pulseEnvA *= Math.exp(-invSr / 0.72);
      pulseEnvB *= Math.exp(-invSr / 0.98);
      shimmerBurstEnv *= Math.exp(-invSr / 0.56);

      // Organisches Pulsieren + mehrstimmiger harmonischer Akkord-Teppich
      const fDepth = clamp(42 + bias * 68, 36, 130);
      phDepth = wrapTwoPi(phDepth + TWO_PI * fDepth * invSr);

      const rateA = 0.15 + bias * 0.25 + 0.08 * Math.sin(phDepth * 0.03);
      phPulseA = wrapTwoPi(phPulseA + TWO_PI * rateA * invSr);
      const breathA = 0.5 + 0.5 * Math.sin(phPulseA + Math.sin(phPulseA * 0.5) * 0.9);

      const rateB = 0.10 + band * 0.22 + 0.06 * Math.cos(phDepth * 0.02);
      phPulseB = wrapTwoPi(phPulseB + TWO_PI * rateB * invSr);
      const breathB = 0.5 + 0.5 * Math.sin(phPulseB + Math.cos(phPulseB * 0.6) * 0.8);

      const driftDetune = 1.0 + chaos * 0.008 * Math.sin(phPulseB * 0.7);
      phChord1 = wrapTwoPi(phChord1 + TWO_PI * rootHz * invSr);
      phChord2 = wrapTwoPi(phChord2 + TWO_PI * rootHz * ratio2 * driftDetune * invSr);
      phChord3 = wrapTwoPi(phChord3 + TWO_PI * rootHz * ratio3 / driftDetune * invSr);

      const chordEnv = (0.14 + 0.12 * breathA + 0.10 * breathB) * (0.55 + 0.45 * pulseEnvA + 0.30 * pulseEnvB);
      const chordL = (Math.sin(phChord1) * 0.52 + Math.sin(phChord2) * 0.32 + Math.sin(phChord3) * 0.22) * chordEnv;
      const chordR = (Math.sin(phChord1 + 0.25) * 0.48 + Math.sin(phChord2 + 0.6) * 0.34 + Math.sin(phChord3 + 1.1) * 0.24) * chordEnv;

      const pulseAmp = (0.18 + 0.14 * breathA + 0.12 * breathB) * (0.5 + 0.5 * pulseEnvA + 0.35 * pulseEnvB);
      const pulseWave = (Math.sin(phDepth) * 0.70 + Math.sin(phDepth * 1.5) * 0.30) * pulseAmp;

      // Licht-Schimmer
      const shimToneMod = (curCfg.shimTone - 0.5) * 260 + curCfg.brainTension * 90;
      const fShim1 = clamp(190 + bias * 170 + shim * 240 + shimToneMod, 130, 920);
      const fShim2 = clamp(fShim1 * 1.333 + (0.4 + shim * 1.6) * breathB, 190, 1040);
      phShimmer1 = wrapTwoPi(phShimmer1 + TWO_PI * fShim1 * invSr);
      phShimmer2 = wrapTwoPi(phShimmer2 + TWO_PI * fShim2 * invSr);

      const shimmerMod = (0.5 + 0.5 * Math.sin(phPulseA * 1.3 + phPulseB)) * (0.24 + shim * 0.55 + shimmerBurstEnv * 0.45);
      const rawShim =
        (Math.sin(phShimmer1 + Math.sin(phShimmer2) * 0.55) * 0.55 +
          Math.sin(phShimmer2 + Math.cos(phPulseB) * 0.4) * 0.45) *
        shimmerMod *
        0.32;
      lpShimmer += shimLpCoeff * (rawShim - lpShimmer);

      // Mehrstimmige 3D-Blasen- & Biolumineszenz-Stimmen
      let bubL = 0;
      let bubR = 0;
      for (let b = 0; b < VOICE_COUNT; b++) {
        const vb = voices[b];
        if (!vb.active) continue;
        vb.age += invSr;
        if (vb.age >= vb.dur) {
          vb.active = false;
          continue;
        }
        const t = vb.age / vb.dur;
        const env = Math.pow(Math.sin(Math.PI * clamp(t, 0, 1)), 1.35);
        const fCur = vb.f0 + (vb.f1 - vb.f0) * Math.pow(t, 0.82);
        vb.ph = wrapTwoPi(vb.ph + TWO_PI * fCur * invSr);
        vb.phH = wrapTwoPi(vb.phH + TWO_PI * clamp(fCur * vb.harm, 60, 1400) * invSr);
        const s = (Math.sin(vb.ph + Math.sin(vb.ph * 0.5) * 0.35) * 0.72 + Math.sin(vb.phH) * 0.32) * env * vb.amp;
        const bg = spatial3DGains(vb.az, vb.el, vb.dist, stereoW);
        bubL += s * bg.gL;
        bubR += s * bg.gR;
      }

      // 3D-Quellen im Raum zusammenführen
      const srcL = softClip(chordL * 0.85 + pulseWave * pulseGains.gL * 0.85 + lpShimmer * shimGains.gL + bubL, 0.90);
      const srcR = softClip(chordR * 0.85 + pulseWave * pulseGains.gR * 0.85 + lpShimmer * shimGains.gR + bubR, 0.90);

      // Subtiler Stereo-Chorus-Abzweig
      const cDelL = Math.floor(clamp(sr * (0.016 + 0.008 * Math.sin(phPulseA)), 16, chorusLen - 8));
      const cDelR = Math.floor(clamp(sr * (0.024 + 0.009 * Math.cos(phPulseB)), 16, chorusLen - 8));
      const chOutL = chorusBufL[(chorusIdx - cDelL + chorusLen) % chorusLen] || 0;
      const chOutR = chorusBufR[(chorusIdx - cDelR + chorusLen) % chorusLen] || 0;
      chorusBufL[chorusIdx] = softClip(srcL * 0.7 + chOutR * 0.22, 0.90);
      chorusBufR[chorusIdx] = softClip(srcR * 0.7 + chOutL * 0.22, 0.90);
      chorusIdx = (chorusIdx + 1) % chorusLen;

      // Mehrschichtige Raum-Reflexionen
      const eL = roomL[(roomIdx - tapEarlyL + roomLen) % roomLen] || 0;
      const eR = roomR[(roomIdx - tapEarlyR + roomLen) % roomLen] || 0;
      const mL = roomL[(roomIdx - tapMidL  + roomLen) % roomLen] || 0;
      const mR = roomR[(roomIdx - tapMidR  + roomLen) % roomLen] || 0;
      const lL = roomL[(roomIdx - tapLateL + roomLen) % roomLen] || 0;
      const lR = roomR[(roomIdx - tapLateR + roomLen) % roomLen] || 0;

      const reflL = eL * 0.36 + mL * 0.38 + lL * 0.26;
      const reflR = eR * 0.36 + mR * 0.38 + lR * 0.26;

      roomL[roomIdx] = softClip(srcL * 0.56 + reflR * fb * 0.65 + reflL * fb * 0.35, 0.90);
      roomR[roomIdx] = softClip(srcR * 0.56 + reflL * fb * 0.65 + reflR * fb * 0.35, 0.90);
      roomIdx = (roomIdx + 1) % roomLen;

      const cMix = 0.14 + 0.14 * stereoW;
      const mixL = srcL * dry + reflL * wet + chOutL * cMix;
      const mixR = srcR * dry + reflR * wet + chOutR * cMix;

      lpOutL += outLpCoeff * (mixL - lpOutL);
      lpOutR += outLpCoeff * (mixR - lpOutR);

      chL[i] = softClip(safe(lpOutL) * outGain, 0.94);
      chR[i] = softClip(safe(lpOutR) * outGain, 0.94);
    }
    if (typeof frames === 'number' && frames > 0) {
      let _sq = 0.0;
      let _pk = 0.0;
      for (let _i = 0; _i < frames; _i++) {
        const _l = (typeof outL !== 'undefined' && outL) ? outL[_i] : 0;
        const _r = (typeof outR !== 'undefined' && outR) ? outR[_i] : _l;
        const _m = 0.5 * (_l + _r);
        if (Number.isFinite(_m)) _sq += _m * _m;
        const _a = Math.max(Math.abs(_l || 0), Math.abs(_r || 0));
        if (Number.isFinite(_a) && _a > _pk) _pk = _a;
      }
      rmsAcc = _sq;
      peakHold = _pk;
      analysisRms = Math.min(1, Math.max(0, Math.sqrt(rmsAcc / frames)));
      analysisPeak = Math.min(1, Math.max(peakHold, analysisPeak * 0.92));
    }
  };

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const gate = Boolean(payload && payload.gate);
      const pObj = (payload && typeof payload === 'object') ? payload : {};
      const now = Number.isFinite(pObj.now) ? pObj.now : (Number.isFinite(audioCtx && audioCtx.currentTime) ? audioCtx.currentTime : 0);
      const cv0 = Number.isFinite(pObj.cv0) ? pObj.cv0 : 0;
      const cv1 = Number.isFinite(pObj.cv1) ? pObj.cv1 : 0;
      const cv2 = Number.isFinite(pObj.cv2) ? pObj.cv2 : 0;
      const cv3 = Number.isFinite(pObj.cv3) ? pObj.cv3 : 0;
      const modAmt = Number.isFinite(pObj.modAmt) ? pObj.modAmt : 0.5;

      const seedRaw = resolveParamValue(pObj, ['RANDOM_SEED', 'random_seed', 'SEED', 'seed']);
      if (seedRaw !== undefined && seedRaw !== lastSeedParam) {
        lastSeedParam = seedRaw;
        rng.reseed(seedRaw);
      }

      const w = resolveWorld(pObj, worldIndex);
      worldIndex = w.index;

      const brain = extractBrainInfluence(pObj);
      const cvin = extractCvinSignal(pObj);

      if (cvin.gate && !lastCvinGate) {
        triggerOrganicEvent(0.9 + cvin.mag * 0.35);
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({
        now,
        cv0: clamp(cv0 + cvin.value * 0.22, -1.5, 1.5),
        cv1: clamp(cv1 + bEn * 0.25, -1.5, 1.5),
        cv2: clamp(cv2 + bTe * 0.25, -1.5, 1.5),
        cv3: clamp(cv3 + bNo * 0.25, -1.5, 1.5),
        modAmt: clamp(modAmt * 0.35, 0.05, 0.55),
      });

      const biasRaw = normParam(pObj, ['CV0_BIAS', 'cv0_bias', 'cv0Bias', 'bias'], 0.50);
      const bandRaw = normParam(pObj, ['CV1_BAND', 'cv1_band', 'cv1Band', 'band'], 0.52);
      const shimRaw = normParam(pObj, ['CV2_SHIM', 'cv2_shim', 'cv2Shim', 'shim'], 0.48);
      const shimToneRaw = normParam(pObj, ['SHIM_TONE', 'shim_tone', 'shimTone'], 0.50);
      const pulseRateRaw = normParam(pObj, ['PULSE_RATE', 'pulse_rate', 'pulseRate'], 0.50);
      const spaceRaw = normParam(pObj, ['SPACE', 'space'], 0.65);
      const levelRaw = normParam(pObj, ['LEVEL', 'level'], 0.78);
      const stereoRaw = normParam(pObj, ['STEREO_W', 'stereo_w', 'stereoW'], 0.90);
      const chaosRaw = normParam(pObj, ['CHAOS', 'chaos', 'DRIFT', 'drift'], 0.45);

      const modeBoost = brain.mode === 'chaotic' ? 0.18 : (brain.mode === 'kinetic' ? 0.10 : 0.0);

      targetCfg = {
        bias: clamp(biasRaw + cv0 * 0.12 + cvin.value * 0.08 + bEn * 0.10 + (shaped.n0 - 0.5) * 0.07 * shaped.amt, 0.0, 1.0),
        band: clamp(bandRaw + cv1 * 0.10 + bTe * 0.12 + (shaped.n1 - 0.5) * 0.07 * shaped.amt, 0.0, 1.0),
        shim: clamp(shimRaw + cv2 * 0.12 + bNo * 0.12 + (shaped.n2 - 0.5) * 0.07 * shaped.amt, 0.0, 1.0),
        shimTone: clamp(shimToneRaw + cv2 * 0.10 + bTe * 0.12 + (shaped.n1 - 0.5) * 0.05 * shaped.amt, 0.0, 1.0),
        pulseRate: clamp(pulseRateRaw + cv0 * 0.12 + bEn * 0.16 + modeBoost * 0.6, 0.0, 1.0),
        space: clamp(spaceRaw + cv3 * 0.12 + bNo * 0.12 + brain.stagnation * 0.08, 0.0, 1.0),
        level: clamp(levelRaw + (brain.active ? bEn * 0.06 : 0), 0.0, 1.0),
        stereoW: clamp(stereoRaw + cv3 * 0.08 + bNo * 0.06, 0.0, 1.0),
        chaos: clamp(chaosRaw + Math.abs(shaped.c3) * 0.25 + (brain.active ? brain.novelty * 0.22 + brain.stagnation * 0.10 : 0) + modeBoost, 0.0, 1.0),
        brainEnergy: brain.energy,
        brainTension: brain.tension,
        brainNovelty: brain.novelty,
      };
    },
    getTelemetry() {
      return {
        engine: 'biolumineszenz',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey, payload = {}) {
      const k = String(actionKey || '').toLowerCase();
      const evInt = clamp(Number(payload?.brainEvent?.intensity ?? payload?.modAmt ?? 1.0) || 1.0, 0.25, 1.4);
      if (k === 'lum_flash' || k === 'flash_trg' || k === 'sync_trg' || k === 'pulse' || k === 'fill' || !k) {
        triggerOrganicEvent(0.95 * evInt);
      } else if (k === 'swell') {
        pulseEnvA = clamp(Math.max(pulseEnvA, 0.9 * evInt), 0, 1.3);
        pulseEnvB = clamp(Math.max(pulseEnvB, 0.85 * evInt), 0, 1.3);
        shimmerBurstEnv = clamp(Math.max(shimmerBurstEnv, 0.75 * evInt), 0, 1.3);
        spawnBioVoice(WORLDS[worldIndex] || 'abyssal', 0.95 * evInt, 1.0);
      } else if (k === 'shift' || k === 'world_next') {
        worldIndex = (worldIndex + 1) % WORLDS.length;
        triggerOrganicEvent(1.0 * evInt);
      } else if (k === 'randomize') {
        rng.reseed(Date.now() + rng.next01() * 100000);
        worldIndex = Math.floor(rng.next01() * WORLDS.length);
        triggerOrganicEvent(1.1 * evInt);
      }
    },
    onGate() {
      triggerOrganicEvent(0.95);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
