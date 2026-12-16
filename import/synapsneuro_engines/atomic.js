import { createCvShaper, createParamSmoother } from './cv_util.js';

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return Math.max(lo, Math.min(hi, v));
}

function resolveParamValue(params, keys) {
  if (!params) return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  for (const k of list) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null) {
      return params[k];
    }
  }
  return undefined;
}

function numParam(params, keys, min, max, fallback) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function normParam(params, keys, fallbackNorm) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1 ? n / 100 : n, 0, 1);
}

const WORLDS = ['orbitals', 'decay', 'plasma', 'lattice'];

function resolveWorld(params, fallbackIndex = 0) {
  const raw = resolveParamValue(params, ['WORLD', 'world', 'ATOM_WORLD', 'atom_world', 'MODE', 'mode']);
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

function makeSoftDriveCurve(amount = 0.25, samples = 256) {
  const curve = new Float32Array(samples);
  const k = 1 + clamp(amount, 0, 1) * 7.5;
  const norm = Math.tanh(k);
  for (let i = 0; i < samples; i++) {
    const x = (i * 2) / (samples - 1) - 1;
    curve[i] = Math.tanh(k * x) / norm;
  }
  return curve;
}

function extractBrainInfluence(payload = {}, params = {}) {
  const src =
    payload.brain ||
    payload.brainState ||
    params.brain ||
    params._brain ||
    (payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    (payload.statusData && (payload.statusData.brain || payload.statusData.brain_state)) ||
    null;

  if (!src || typeof src !== 'object') {
    const rawEnergy = resolveParamValue(params, ['BRAIN_ENERGY', 'brain_energy', 'brainEnergy', 'coherence']);
    const energy = rawEnergy !== undefined ? normParam({ v: rawEnergy }, 'v', 0.5) : 0.5;
    return { active: false, energy, tension: 0.0, novelty: 0.0 };
  }

  const energy = clamp(Number(src.energy ?? src.activity ?? src.coherence ?? 0.5), 0, 1);
  const tension = clamp(Number(src.tension ?? src.saturation ?? src.stress ?? 0.0), 0, 1);
  const novelty = clamp(Number(src.novelty ?? src.stagnation ?? src.drift ?? 0.0), 0, 1);
  return { active: true, energy, tension, novelty };
}

function extractCvinSignal(payload = {}, params = {}) {
  const rawCvIn =
    payload.cvin ??
    payload.cvIn ??
    resolveParamValue(params, ['CVIN', 'cvin', 'cv_in', 'cvIn']) ??
    (payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let cvInVal = 0;
  let cvInGate = false;

  if (typeof rawCvIn === 'number' && Number.isFinite(rawCvIn)) {
    cvInVal = rawCvIn;
  } else if (rawCvIn && typeof rawCvIn === 'object') {
    cvInVal = Number(rawCvIn.value ?? rawCvIn.val ?? rawCvIn.cv ?? 0) || 0;
    cvInGate = Boolean(rawCvIn.gate ?? rawCvIn.trig ?? rawCvIn.trigger ?? false);
  }

  const extraGate = Boolean(
    payload.cvinGate ??
    payload.gate ??
    resolveParamValue(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate'])
  );

  const mag = clamp(Math.abs(cvInVal) > 1 ? Math.abs(cvInVal) / 5 : Math.abs(cvInVal), 0, 1);
  return { value: cvInVal, mag, gate: cvInGate || extraGate };
}

// Atomic Engine – mehrstimmige atomare Klangwelten (Orbitals, Decay, Plasma, Lattice)
// mit Stereo-Effekten, Sub-/Schalen-Stimmen, Zufallsmodulation und CVIN/Brain-Anbindung.
export function createEngine({ audioCtx, out, makeNoiseBuffer }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let _tapAnalyser = null;
  let _tapBuf = null;

  const shapeCv = createCvShaper({ slewSec: 0.45, depth: 0.65, maxLfoHz: 1.2 });
  const smoother = createParamSmoother(
    {
      flux: 0.50,
      carHz: 220,
      fmIdx: 0.45,
      decay: 0.42,
      space: 0.58,
      stereoW: 0.78,
      level: 0.72,
      chaos: 0.45,
    },
    0.10
  );

  const noiseBuf = makeNoiseBuffer(audioCtx);
  const hasStereo = typeof audioCtx.createStereoPanner === 'function';

  let rngState = 0x7F4A7C15 >>> 0;
  function reseed(seedVal) {
    const s = (Math.floor(Number(seedVal) * 2654435761) ^ 0x9E3779B9) >>> 0;
    rngState = (s || 0x7F4A7C15) >>> 0;
  }
  function nextRand() {
    rngState = (Math.imul(rngState, 1664525) + 1013904223) >>> 0;
    rngState ^= rngState >>> 15;
    rngState = Math.imul(rngState, 2246822519) >>> 0;
    rngState ^= rngState >>> 13;
    return (rngState >>> 0) / 4294967296;
  }
  function randRange(min, max) {
    return min + (max - min) * nextRand();
  }
  function randSigned() {
    return nextRand() * 2 - 1;
  }
  function pick(arr) {
    return arr[Math.floor(nextRand() * arr.length) % arr.length];
  }

  let lastSeedParam = null;
  let worldIndex = 0;
  let pulseEnv = 0.25;
  let lastCvinGate = false;

  const dryBusL = audioCtx.createGain();
  const dryBusR = audioCtx.createGain();
  dryBusL.gain.value = 0.85;
  dryBusR.gain.value = 0.85;

  const panL = hasStereo ? audioCtx.createStereoPanner() : null;
  const panR = hasStereo ? audioCtx.createStereoPanner() : null;
  if (panL) panL.pan.value = -0.82;
  if (panR) panR.pan.value = 0.82;

  // Sanfter Sättigungs- & Klangformungszweig
  const shaper = typeof audioCtx.createWaveShaper === 'function' ? audioCtx.createWaveShaper() : null;
  if (shaper) {
    shaper.curve = makeSoftDriveCurve(0.22);
    shaper.oversample = '2x';
  }
  const postFilter = audioCtx.createBiquadFilter();
  postFilter.type = 'lowpass';
  postFilter.frequency.value = 4800;
  postFilter.Q.value = 0.7;

  // Stereo-Chorus / Ensemble + Raum-Delay
  const chorusL = audioCtx.createDelay(0.15);
  const chorusR = audioCtx.createDelay(0.15);
  chorusL.delayTime.value = 0.019;
  chorusR.delayTime.value = 0.027;
  const chorusDepthL = audioCtx.createGain();
  const chorusDepthR = audioCtx.createGain();
  chorusDepthL.gain.value = 0.004;
  chorusDepthR.gain.value = 0.005;
  const chorusMix = audioCtx.createGain();
  chorusMix.gain.value = 0.24;

  const dL1 = audioCtx.createDelay(4.0);
  const dR1 = audioCtx.createDelay(4.0);
  const dL2 = audioCtx.createDelay(4.0);
  const dR2 = audioCtx.createDelay(4.0);
  dL1.delayTime.value = 0.34;
  dR1.delayTime.value = 0.61;
  dL2.delayTime.value = 0.95;
  dR2.delayTime.value = 1.29;

  const modLfoL = audioCtx.createOscillator();
  const modLfoR = audioCtx.createOscillator();
  const modGainL = audioCtx.createGain();
  const modGainR = audioCtx.createGain();
  modLfoL.type = 'sine';
  modLfoR.type = 'triangle';
  modLfoL.frequency.value = 0.053;
  modLfoR.frequency.value = 0.037;
  modGainL.gain.value = 0.014;
  modGainR.gain.value = 0.018;

  const fbLpL = audioCtx.createBiquadFilter();
  const fbLpR = audioCtx.createBiquadFilter();
  fbLpL.type = 'lowpass';
  fbLpR.type = 'lowpass';
  fbLpL.frequency.value = 2200;
  fbLpR.frequency.value = 2400;

  const fb1L = audioCtx.createGain();
  const fb1R = audioCtx.createGain();
  const fb2L = audioCtx.createGain();
  const fb2R = audioCtx.createGain();
  fb1L.gain.value = 0.36;
  fb1R.gain.value = 0.38;
  fb2L.gain.value = 0.25;
  fb2R.gain.value = 0.27;

  const wetL = audioCtx.createGain();
  const wetR = audioCtx.createGain();
  wetL.gain.value = 0.44;
  wetR.gain.value = 0.46;

  const wetPanL = hasStereo ? audioCtx.createStereoPanner() : null;
  const wetPanR = hasStereo ? audioCtx.createStereoPanner() : null;
  if (wetPanL) wetPanL.pan.value = -0.92;
  if (wetPanR) wetPanR.pan.value = 0.92;

  const compressor = typeof audioCtx.createDynamicsCompressor === 'function'
    ? audioCtx.createDynamicsCompressor()
    : null;
  if (compressor) {
    compressor.threshold.value = -14;
    compressor.knee.value = 18;
    compressor.ratio.value = 3.5;
    compressor.attack.value = 0.012;
    compressor.release.value = 0.18;
  }

  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 0.92;

  const sink = compressor || masterGain;
  if (compressor) {
    compressor.connect(masterGain);
  }
  masterGain.connect(out);
  try {
    if (typeof audioCtx !== 'undefined' && audioCtx && typeof audioCtx.createAnalyser === 'function') {
      _tapAnalyser = audioCtx.createAnalyser();
      _tapAnalyser.fftSize = 512;
      _tapBuf = new Float32Array(_tapAnalyser.fftSize);
      masterGain.connect(_tapAnalyser);
    }
  } catch (_) {}

  if (panL && panR) {
    dryBusL.connect(panL);
    dryBusR.connect(panR);
    if (shaper) {
      panL.connect(shaper);
      panR.connect(shaper);
      shaper.connect(postFilter);
    } else {
      panL.connect(postFilter);
      panR.connect(postFilter);
    }
    postFilter.connect(sink);
  } else {
    dryBusL.connect(postFilter);
    dryBusR.connect(postFilter);
    postFilter.connect(sink);
  }

  // Chorus-Abzweig
  dryBusL.connect(chorusL);
  dryBusR.connect(chorusR);
  modLfoL.connect(chorusDepthL);
  modLfoR.connect(chorusDepthR);
  chorusDepthL.connect(chorusL.delayTime);
  chorusDepthR.connect(chorusR.delayTime);
  chorusL.connect(chorusMix);
  chorusR.connect(chorusMix);
  chorusMix.connect(sink);

  // Stereo-Delay-Netzwerk
  modLfoL.connect(modGainL);
  modLfoR.connect(modGainR);
  modGainL.connect(dL2.delayTime);
  modGainR.connect(dR2.delayTime);

  dryBusL.connect(dL1);
  dryBusR.connect(dR1);
  dryBusL.connect(dL2);
  dryBusR.connect(dR2);

  dL1.connect(fbLpL);
  fbLpL.connect(fb1L);
  fb1L.connect(dR1);
  fb1L.connect(dR2);

  dR1.connect(fbLpR);
  fbLpR.connect(fb1R);
  fb1R.connect(dL1);
  fb1R.connect(dL2);

  dL2.connect(fb2L);
  fb2L.connect(dR1);
  dR2.connect(fb2R);
  fb2R.connect(dL1);

  dL1.connect(wetL);
  dL2.connect(wetL);
  dR1.connect(wetR);
  dR2.connect(wetR);

  if (wetPanL && wetPanR) {
    wetL.connect(wetPanL);
    wetR.connect(wetPanR);
    wetPanL.connect(sink);
    wetPanR.connect(sink);
  } else {
    wetL.connect(sink);
    wetR.connect(sink);
  }

  const t0 = audioCtx.currentTime;
  modLfoL.start(t0);
  modLfoR.start(t0);

  let activeVoices = 0;
  const maxVoices = 8;

  function acquireSlot() {
    if (activeVoices >= maxVoices) return false;
    activeVoices += 1;
    return true;
  }
  function releaseSlot() {
    activeVoices = Math.max(0, activeVoices - 1);
  }

  function routeVoice(node, panPos) {
    if (hasStereo && typeof audioCtx.createStereoPanner === 'function') {
      const p = audioCtx.createStereoPanner();
      p.pan.setValueAtTime(clamp(panPos, -0.96, 0.96), audioCtx.currentTime);
      node.connect(p);
      p.connect(dryBusL);
      p.connect(dryBusR);
      return () => {
        try { p.disconnect(); } catch (_) {}
      };
    }
    const gL = audioCtx.createGain();
    const gR = audioCtx.createGain();
    const norm = 0.5 + 0.5 * clamp(panPos, -1, 1);
    gL.gain.setValueAtTime(Math.max(0.05, 1.0 - norm * 0.8), audioCtx.currentTime);
    gR.gain.setValueAtTime(Math.max(0.05, 0.2 + norm * 0.8), audioCtx.currentTime);
    node.connect(gL);
    node.connect(gR);
    gL.connect(dryBusL);
    gR.connect(dryBusR);
    return () => {
      try { gL.disconnect(); gR.disconnect(); } catch (_) {}
    };
  }

  function spawnOrbitalVoice(worldName, carHz, fmNorm, decayNorm, stereoSpread, levelNorm, chaosNorm, boost = 1.0) {
    if (!acquireSlot()) return;
    const t = audioCtx.currentTime;

    const carrier = audioCtx.createOscillator();
    const subOsc = audioCtx.createOscillator();
    const mod = audioCtx.createOscillator();
    const modGain = audioCtx.createGain();
    const subGain = audioCtx.createGain();
    const lp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();

    const shellRatios = worldName === 'lattice'
      ? [1.0, 1.414, 1.732, 2.236, 2.828]
      : worldName === 'plasma'
        ? [0.5, 1.0, 1.5, 2.0]
        : [1.0, 1.25, 1.5, 2.0, 2.5];
    const ratio = pick(shellRatios);
    const detuneCents = randSigned() * (8 + chaosNorm * 32);

    const fCar = clamp(carHz * ratio * randRange(0.85, 1.18), 55, 1600);
    const modMult = worldName === 'lattice'
      ? pick([1.414, 2.236, 3.162, 1.732])
      : worldName === 'plasma'
        ? pick([0.5, 1.0, 2.0, 3.0])
        : (1.25 + randRange(-0.2, 0.5) + fmNorm * 1.4);
    const fMod = clamp(fCar * modMult, 70, 3200);

    const attack = randRange(0.012, worldName === 'plasma' ? 0.24 : 0.14);
    const release = clamp(0.18 + decayNorm * 1.55 + randRange(0.04, 0.5), 0.16, 2.4);
    const dur = attack + release;

    carrier.type = worldName === 'plasma' ? 'sawtooth' : (nextRand() < 0.65 ? 'sine' : 'triangle');
    carrier.frequency.setValueAtTime(fCar, t);
    carrier.detune.setValueAtTime(detuneCents, t);
    carrier.frequency.exponentialRampToValueAtTime(clamp(fCar * randRange(0.78, 1.16), 50, 1600), t + dur);

    subOsc.type = 'sine';
    subOsc.frequency.setValueAtTime(clamp(fCar * 0.5, 36, 800), t);
    subGain.gain.setValueAtTime(worldName === 'plasma' ? 0.45 : 0.20, t);

    mod.type = worldName === 'lattice' ? 'triangle' : 'sine';
    mod.frequency.setValueAtTime(fMod, t);
    mod.frequency.exponentialRampToValueAtTime(clamp(fMod * randRange(0.7, 1.25), 65, 3000), t + dur);

    const modAmtHz = clamp(fCar * (0.2 + fmNorm * (worldName === 'lattice' ? 3.2 : 2.1)), 12, 2000);
    modGain.gain.setValueAtTime(modAmtHz, t);
    modGain.gain.exponentialRampToValueAtTime(1.0, t + dur);

    lp.type = worldName === 'lattice' ? 'bandpass' : 'lowpass';
    lp.frequency.setValueAtTime(clamp(fCar * (1.7 + fmNorm * 2.6), 160, 3600), t);
    lp.frequency.exponentialRampToValueAtTime(clamp(fCar * 0.8 + 85, 100, 1800), t + dur);
    lp.Q.setValueAtTime(clamp((worldName === 'lattice' ? 2.2 : 0.8) + fmNorm * 1.6, 0.6, 4.0), t);

    const polyScale = 1 / Math.sqrt(Math.max(1, activeVoices));
    const peak = clamp(randRange(0.05, 0.14) * (0.45 + 0.75 * levelNorm) * boost * polyScale * 1.35, 0.008, 0.22);
    env.gain.setValueAtTime(0.0001, t);
    env.gain.linearRampToValueAtTime(peak, t + attack);
    env.gain.exponentialRampToValueAtTime(0.0001, t + dur);

    mod.connect(modGain);
    modGain.connect(carrier.frequency);
    carrier.connect(lp);
    subOsc.connect(subGain);
    subGain.connect(lp);
    lp.connect(env);

    const cleanup = routeVoice(env, randSigned() * stereoSpread);

    carrier.start(t);
    subOsc.start(t);
    mod.start(t);
    const stopAt = t + dur + 0.06;
    carrier.stop(stopAt);
    subOsc.stop(stopAt);
    mod.stop(stopAt);

    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      releaseSlot();
      cleanup();
      try {
        carrier.disconnect();
        subOsc.disconnect();
        mod.disconnect();
        modGain.disconnect();
        subGain.disconnect();
        lp.disconnect();
        env.disconnect();
      } catch (_) {}
    };
    carrier.onended = finish;
    setTimeout(finish, (dur + 0.22) * 1000);
  }

  function spawnIonizationPuff(worldName, carHz, decayNorm, stereoSpread, levelNorm, boost = 1.0) {
    if (!acquireSlot()) return;
    const t = audioCtx.currentTime;
    const src = audioCtx.createBufferSource();
    src.buffer = noiseBuf;
    src.loop = true;

    const bp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();

    const fCenter = clamp(carHz * randRange(worldName === 'decay' ? 1.4 : 1.0, 3.2), 180, 3600);
    const attack = randRange(0.008, worldName === 'plasma' ? 0.14 : 0.07);
    const release = clamp(0.12 + decayNorm * 1.0 + randRange(0.03, 0.35), 0.12, 1.6);
    const dur = attack + release;

    bp.type = 'bandpass';
    bp.frequency.setValueAtTime(fCenter, t);
    bp.frequency.exponentialRampToValueAtTime(clamp(fCenter * randRange(0.6, 1.4), 140, 3200), t + dur);
    bp.Q.setValueAtTime(clamp((worldName === 'decay' ? 1.8 : 0.85) + randRange(0.1, 1.4), 0.65, 3.2), t);

    const polyScale = 1 / Math.sqrt(Math.max(1, activeVoices));
    const peak = clamp(randRange(0.04, 0.12) * (0.45 + 0.75 * levelNorm) * boost * polyScale * 1.3, 0.008, 0.20);
    env.gain.setValueAtTime(0.0001, t);
    env.gain.linearRampToValueAtTime(peak, t + attack);
    env.gain.exponentialRampToValueAtTime(0.0001, t + dur);

    src.connect(bp);
    bp.connect(env);

    const cleanup = routeVoice(env, randSigned() * stereoSpread);

    src.start(t, randRange(0, 1.9));
    src.stop(t + dur + 0.06);

    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      releaseSlot();
      cleanup();
      try { src.disconnect(); bp.disconnect(); env.disconnect(); } catch (_) {}
    };
    src.onended = finish;
    setTimeout(finish, (dur + 0.22) * 1000);
  }

  function triggerPulseBurst(params = {}, modAmt = 0.6, boostScale = 1.15) {
    pauseTimer = 0;
    pulseEnv = 1.0;
    const world = resolveWorld(params, worldIndex);
    worldIndex = world.index;
    const carHz = numParam(params, ['CAR_HZ', 'car_hz', 'carHz'], 55, 1200, 220);
    const fmNorm = normParam(params, ['FM_IDX', 'fm_idx', 'fmIdx'], 0.45);
    const decayNorm = normParam(params, ['DECAY', 'decay'], 0.42);
    const stereoNorm = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.78);
    const chaosNorm = normParam(params, ['CHAOS', 'chaos', 'DRIFT', 'drift'], 0.45);
    const levelNorm = clamp(normParam(params, ['LEVEL', 'level'], 0.72) * (0.75 + 0.4 * modAmt), 0, 1);
    const spread = clamp(0.55 + stereoNorm * 0.43, 0.25, 0.98);

    const chordSteps = world.name === 'orbitals' ? [1.0, 1.25, 1.5] : [1.0, 1.5];
    for (const multStep of chordSteps) {
      spawnOrbitalVoice(world.name, carHz * multStep, fmNorm, decayNorm, spread, levelNorm, chaosNorm, boostScale * 0.92);
    }
    spawnIonizationPuff(world.name, carHz * 1.4, decayNorm, spread, levelNorm, boostScale * 0.9);
  }

  let lastTelemetry = {
    rms: 0,
    peak: 0,
    clipCount: 0,
    bands: { low: 0.34, mid: 0.33, high: 0.33 },
    panBalance: 0,
    eventDensity: 0,
    updatedAt: 0,
  };

  function computeTelemetry(nowSec, levelNorm, fluxNorm, fmNorm, stereoNorm, pulseVal) {
    const voiceLoad = clamp(activeVoices / Math.max(1, maxVoices), 0, 1);
    const activeFactor = clamp(voiceLoad * 0.75 + pulseVal * 0.45, 0, 1.2);
    const peak = clamp(levelNorm * activeFactor * 0.85, 0, 1.0);
    const rms = clamp(peak * (0.42 + 0.22 * activeFactor), 0, 0.95);
    const highShare = clamp(0.18 + fmNorm * 0.45 + pulseVal * 0.2, 0.05, 0.75);
    const lowShare = clamp(0.55 - highShare * 0.55, 0.1, 0.7);
    const midShare = clamp(1.0 - lowShare - highShare, 0.1, 0.75);
    const panBalance = clamp((stereoNorm - 0.5) * 0.35, -0.5, 0.5);
    const eventDensity = clamp(fluxNorm * (0.4 + 0.6 * voiceLoad), 0, 1);
    lastTelemetry = {
      rms: Number(rms.toFixed(4)),
      peak: Number(peak.toFixed(4)),
      clipCount: 0,
      bands: {
        low: Number(lowShare.toFixed(3)),
        mid: Number(midShare.toFixed(3)),
        high: Number(highShare.toFixed(3)),
      },
      panBalance: Number(panBalance.toFixed(3)),
      eventDensity: Number(eventDensity.toFixed(3)),
      updatedAt: Number.isFinite(nowSec) ? nowSec : (performance.now() / 1000),
    };
    return lastTelemetry;
  }

  let lastNow = null;
  let eventTimer = randRange(0.25, 0.85);
  let pauseTimer = 0.0;

  function _sampleAnalyser() {
    if (!_tapAnalyser || !_tapBuf) return;
    try {
      _tapAnalyser.getFloatTimeDomainData(_tapBuf);
      let sq = 0.0, pk = 0.0;
      for (let i = 0; i < _tapBuf.length; i++) {
        const v = _tapBuf[i] || 0;
        if (Number.isFinite(v)) {
          sq += v * v;
          const a = Math.abs(v);
          if (a > pk) pk = a;
        }
      }
      analysisRms = Math.min(1, Math.max(0, Math.sqrt(sq / _tapBuf.length)));
      analysisPeak = Math.min(1, Math.max(pk, analysisPeak * 0.92));
    } catch (_) {}
  }

  return {
    update(payload = {}) {
      const gate = Boolean(payload && payload.gate);
      const {
        now = audioCtx.currentTime,
        f0 = 110,
        cv0 = 0,
        cv1 = 0,
        cv2 = 0,
        cv3 = 0,
        modAmt = 0.5,
        params = {},
      } = payload;

      const dt = lastNow === null ? 0.05 : clamp(now - lastNow, 0.005, 0.25);
      lastNow = now;

      const seedRaw = resolveParamValue(params, ['RANDOM_SEED', 'random_seed', 'SEED', 'seed']);
      if (seedRaw !== undefined && seedRaw !== lastSeedParam) {
        lastSeedParam = seedRaw;
        reseed(seedRaw);
      }

      const world = resolveWorld(params, worldIndex);
      worldIndex = world.index;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);

      if (cvin.gate && !lastCvinGate) {
        triggerPulseBurst(params, clamp(modAmt + cvin.mag * 0.4, 0.2, 1.5), 1.0 + cvin.mag * 0.35);
      }
      lastCvinGate = cvin.gate;

      const effCv0 = clamp(cv0 + cvin.value * 0.45, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.5 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.5 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.5 : 0), -1.5, 1.5);

      const { c3, n0, n1, n2, n3, amt } = shapeCv({
        now,
        cv0: effCv0,
        cv1: effCv1,
        cv2: effCv2,
        cv3: effCv3,
        modAmt: clamp(modAmt + cvin.mag * 0.25 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5),
      });

      smoother.setTargets({
        flux: normParam(params, ['FLUX', 'flux'], 0.50),
        carHz: numParam(params, ['CAR_HZ', 'car_hz', 'carHz'], 55, 1200, f0 * 2.0),
        fmIdx: normParam(params, ['FM_IDX', 'fm_idx', 'fmIdx'], 0.45),
        decay: normParam(params, ['DECAY', 'decay'], 0.42),
        space: normParam(params, ['SPACE', 'space'], 0.58),
        stereoW: normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.78),
        level: normParam(params, ['LEVEL', 'level'], 0.72),
        chaos: normParam(params, ['CHAOS', 'chaos', 'DRIFT', 'drift'], 0.45),
      });
      smoother.step(dt, 0.04);

      const chaosNorm = clamp(smoother.get('chaos') + 0.25 * Math.abs(c3) + (brain.active ? brain.novelty * 0.2 : 0), 0, 1);
      const fluxNorm = clamp(smoother.get('flux') + 0.30 * n0 + chaosNorm * 0.15 * randSigned() + cvin.mag * 0.20 + (brain.active ? (brain.energy - 0.5) * 0.20 : 0), 0, 1);
      const carHz = clamp(smoother.get('carHz') * (0.82 + 0.38 * n1 + chaosNorm * 0.12 * randSigned()), 55, 1400);
      const fmNorm = clamp(smoother.get('fmIdx') + 0.30 * n2 + (brain.active ? brain.tension * 0.15 : 0), 0, 1);
      const decayNorm = clamp(smoother.get('decay') + 0.25 * n3, 0, 1);
      const spaceNorm = clamp(smoother.get('space') + 0.25 * n3 + (brain.active ? brain.novelty * 0.12 : 0), 0, 1);
      const stereoNorm = clamp(smoother.get('stereoW') + 0.20 * Math.abs(c3), 0, 1);
      const levelNorm = clamp(smoother.get('level'), 0, 1);

      pulseEnv = Math.max(0, pulseEnv * Math.exp(-dt * (1.8 + (1.0 - decayNorm) * 4.2)));

      if (shaper) {
        const driveAmt = world.name === 'plasma' ? clamp(0.35 + fmNorm * 0.45, 0.1, 0.85) : clamp(0.12 + fmNorm * 0.25, 0.05, 0.55);
        shaper.curve = makeSoftDriveCurve(driveAmt);
      }
      const busLevel = levelNorm <= 0.01 ? 0.0 : clamp(Math.pow(levelNorm, 0.72) * 1.65, 0, 0.90);
      dryBusL.gain.setTargetAtTime(busLevel, now, 0.06);
      dryBusR.gain.setTargetAtTime(busLevel, now, 0.06);
      postFilter.frequency.setTargetAtTime(clamp(1200 + levelNorm * 3800 + fmNorm * 1400 + pulseEnv * 2200, 700, 9200), now, 0.10);
      chorusMix.gain.setTargetAtTime(clamp(0.12 + stereoNorm * 0.26, 0.05, 0.42), now, 0.25);

      dL1.delayTime.setTargetAtTime(0.24 + spaceNorm * 0.54, now, 0.25);
      dR1.delayTime.setTargetAtTime(0.46 + spaceNorm * 0.76, now, 0.25);
      dL2.delayTime.setTargetAtTime(0.80 + spaceNorm * 1.00, now, 0.30);
      dR2.delayTime.setTargetAtTime(1.14 + spaceNorm * 1.30, now, 0.30);

      const fb = clamp(0.24 + spaceNorm * 0.34, 0, 0.60);
      fb1L.gain.setTargetAtTime(fb, now, 0.25);
      fb1R.gain.setTargetAtTime(fb * 1.03, now, 0.25);
      fb2L.gain.setTargetAtTime(fb * 0.70, now, 0.30);
      fb2R.gain.setTargetAtTime(fb * 0.73, now, 0.30);

      const wet = clamp(0.28 + spaceNorm * 0.36, 0, 0.65);
      wetL.gain.setTargetAtTime(wet, now, 0.25);
      wetR.gain.setTargetAtTime(wet * 1.03, now, 0.25);

      const spread = clamp(0.45 + stereoNorm * 0.52, 0.2, 0.98);
      if (panL && panR) {
        panL.pan.setTargetAtTime(clamp(-0.55 - stereoNorm * 0.42, -0.98, -0.35), now, 0.25);
        panR.pan.setTargetAtTime(clamp(0.55 + stereoNorm * 0.42, 0.35, 0.98), now, 0.25);
      }

      if (pauseTimer > 0) {
        pauseTimer = Math.max(0, pauseTimer - dt);
        return;
      }

      const rateHz = clamp((0.45 + fluxNorm * 4.4) * (0.55 + amt * 0.85), 0.3, 5.5);
      eventTimer -= dt * rateHz;
      if (eventTimer <= 0) {
        pulseEnv = Math.max(pulseEnv, 0.85);
        const r = nextRand();
        const voiceCount = world.name === 'orbitals' ? (r < 0.45 ? 2 : 1) : (r < 0.35 ? 2 : 1);

        if (r < (world.name === 'decay' ? 0.45 : 0.65)) {
          for (let v = 0; v < voiceCount; v++) {
            spawnOrbitalVoice(world.name, carHz, fmNorm, decayNorm, spread, levelNorm, chaosNorm, 0.82 + 0.32 * pulseEnv);
          }
        } else {
          spawnIonizationPuff(world.name, carHz, decayNorm, spread, levelNorm, 0.82 + 0.32 * pulseEnv);
          if (world.name === 'decay' && nextRand() < 0.55) {
            spawnOrbitalVoice(world.name, carHz * 1.5, fmNorm, decayNorm * 0.6, spread, levelNorm, chaosNorm, 0.75);
          }
        }

        const pauseProb = clamp(0.18 - chaosNorm * 0.10, 0.05, 0.22);
        if (nextRand() < pauseProb) {
          pauseTimer = randRange(0.30, 1.05);
        }
        eventTimer = randRange(0.45, 1.45);
      }
      const telemetry = computeTelemetry(now, levelNorm, fluxNorm, fmNorm, stereoNorm, pulseEnv);
      return { telemetry };
          _sampleAnalyser();
    },


    onGate(payload = {}) {
      triggerPulseBurst(payload.params || {}, payload.modAmt ?? 0.6, 1.15);
    },

    getTelemetry() {
      return {
        engine: 'atomic',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey, payload = {}) {
      if (actionKey === 'PULSE_TRG' || actionKey === 'DECAY_TRG' || actionKey === 'SYNC_TRG') {
        triggerPulseBurst(payload.params || {}, payload.modAmt ?? 0.65, 1.25);
      } else if (actionKey === 'WORLD_NEXT') {
        worldIndex = (worldIndex + 1) % WORLDS.length;
        triggerPulseBurst({ ...(payload.params || {}), WORLD: worldIndex }, payload.modAmt ?? 0.65, 1.15);
      } else if (actionKey === 'RANDOMIZE') {
        reseed(Date.now() + nextRand() * 100000);
        worldIndex = Math.floor(nextRand() * WORLDS.length);
        triggerPulseBurst({ ...(payload.params || {}), WORLD: worldIndex }, payload.modAmt ?? 0.75, 1.2);
      }
    },

    destroy() {
      try { if (_tapAnalyser) _tapAnalyser.disconnect(); } catch (_) {}
      for (const osc of [modLfoL, modLfoR]) {
        try { osc.stop(); osc.disconnect(); } catch (_) {}
      }
      const nodes = [
        dryBusL, dryBusR, panL, panR,
        shaper, postFilter,
        chorusL, chorusR, chorusDepthL, chorusDepthR, chorusMix,
        dL1, dR1, dL2, dR2,
        modGainL, modGainR,
        fbLpL, fbLpR,
        fb1L, fb1R, fb2L, fb2R, wetL, wetR,
        wetPanL, wetPanR, compressor, masterGain,
      ];
      for (const n of nodes) {
        if (n) {
          try { n.disconnect(); } catch (_) {}
        }
      }
    },
  };
}
