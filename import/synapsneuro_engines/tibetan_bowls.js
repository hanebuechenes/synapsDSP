import { createCvShaper, createParamSmoother } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const NUM_BOWLS = 8;
const MODES_PER_BOWL = 7;

const BOWL_PROFILES = [
  {
    name: 'deep_temple',
    sizeScale: 0.62,
    ratios: [1.0, 2.68, 4.92, 7.65, 10.8, 14.2, 18.5],
    dampScale: 1.40,
    splitHz: 0.35,
    overtoneMix: 0.85,
    chimeMix: 0.35,
    singGain: 0.95,
  },
  {
    name: 'forged_bronze',
    sizeScale: 1.0,
    ratios: [1.0, 2.76, 5.14, 7.92, 11.4, 15.1, 19.6],
    dampScale: 1.20,
    splitHz: 0.65,
    overtoneMix: 0.95,
    chimeMix: 0.55,
    singGain: 1.15,
  },
  {
    name: 'bright_small',
    sizeScale: 1.68,
    ratios: [1.0, 2.71, 5.05, 7.78, 11.1, 14.8, 19.2],
    dampScale: 0.90,
    splitHz: 1.15,
    overtoneMix: 0.92,
    chimeMix: 0.80,
    singGain: 1.05,
  },
  {
    name: 'quartz_crystal',
    sizeScale: 1.32,
    ratios: [1.0, 2.02, 3.48, 5.62, 8.45, 12.1, 16.4],
    dampScale: 1.55,
    splitHz: 0.22,
    overtoneMix: 0.75,
    chimeMix: 0.90,
    singGain: 1.25,
  },
  {
    name: 'himalayan_bell',
    sizeScale: 1.95,
    ratios: [1.0, 2.41, 4.38, 6.85, 9.92, 13.7, 18.1],
    dampScale: 0.78,
    splitHz: 1.45,
    overtoneMix: 0.88,
    chimeMix: 1.00,
    singGain: 0.90,
  },
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function lerp(a, b, t) {
  return a + (b - a) * t;
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TWO_PI;
  if (x < 0) x += TWO_PI;
  return x;
}

function softSat(x, lim = 0.86) {
  if (!Number.isFinite(x)) return 0;
  const ax = Math.abs(x);
  const knee = lim * 0.65;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = lim - knee;
  return sign * (knee + span * (over / (over + span * 1.15)));
}

function numParam(params, keys, min, max, fallback) {
  if (!params || typeof params !== 'object') return fallback;
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) {
    const raw = k in params ? params[k] : low[k.toLowerCase()];
    if (raw !== undefined && raw !== null && raw !== '') {
      const n = Number(raw);
      if (Number.isFinite(n)) return clamp(n, min, max);
    }
  }
  return fallback;
}

function normParam(params, keys, fallbackNorm) {
  if (!params || typeof params !== 'object') return fallbackNorm;
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) {
    const raw = k in params ? params[k] : low[k.toLowerCase()];
    if (raw !== undefined && raw !== null && raw !== '') {
      const n = Number(raw);
      if (Number.isFinite(n)) {
        return clamp(n > 1.001 ? n / 100 : n, 0, 1);
      }
    }
  }
  return fallbackNorm;
}

function resolveParam(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  for (const k of keys) if (k in params && params[k] != null && params[k] !== '') return params[k];
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) { const lk = k.toLowerCase(); if (lk in low && low[lk] != null && low[lk] !== '') return low[lk]; }
  return undefined;
}

function extractBrainInfluence(payload, params) {
  const raw = (payload && (payload.brain || payload.brainState)) || (params && (params.brain || params._brain)) ||
    (payload && payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) || null;
  const e = resolveParam(params, ['BRAIN_ENERGY', 'brain_energy', 'coherence']);
  const t = resolveParam(params, ['BRAIN_TENSION', 'brain_tension', 'stagnation']);
  const n = resolveParam(params, ['BRAIN_NOVELTY', 'brain_novelty', 'novelty']);
  const b = raw && typeof raw === 'object' ? raw : {};
  return {
    active: Boolean(raw || e !== undefined || t !== undefined || n !== undefined),
    energy: clamp(Number(b.energy ?? b.coherence ?? e ?? 0.5), 0, 1),
    tension: clamp(Number(b.tension ?? b.stagnation ?? b.flux_trend ?? t ?? 0.5), 0, 1),
    novelty: clamp(Number(b.novelty ?? b.reward ?? n ?? 0.5), 0, 1),
  };
}

function extractCvinSignal(payload, params) {
  const rcv = (payload && (payload.cvin ?? payload.cvIn)) ?? resolveParam(params, ['CVIN', 'cvin', 'cv_in']) ??
    (payload && payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));
  let val = 0;
  if (typeof rcv === 'number' && Number.isFinite(rcv)) val = clamp(Math.abs(rcv) > 1.5 ? rcv / 5.0 : rcv, -1.5, 1.5);
  else if (typeof rcv === 'string' && rcv.trim()) { const x = Number(rcv); if (Number.isFinite(x)) val = clamp(Math.abs(x) > 1.5 ? x / 5.0 : x, -1.5, 1.5); }
  else if (rcv && typeof rcv === 'object') val = clamp(Number(rcv.value ?? rcv.cv ?? rcv.level ?? 0) || 0, -1.5, 1.5);
  const rg = (payload && (payload.cvinGate ?? payload.cvInGate)) ?? resolveParam(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate']);
  const gate = typeof rg === 'boolean' ? rg : typeof rg === 'number' ? rg > 0.5 :
    typeof rg === 'string' ? ['1', 'true', 'on', 'high', 'gate'].includes(rg.trim().toLowerCase()) : Math.abs(val) > 0.72;
  return { value: val, mag: clamp(Math.abs(val), 0, 1.5), gate };
}

function createBowl(idx) {
  const profileIdx = idx % BOWL_PROFILES.length;
  const azInit = -1.25 + (2.50 * idx) / Math.max(1, NUM_BOWLS - 1);
  const elInit = ((idx % 3) - 1) * 0.42;
  const phasesA = new Float32Array(MODES_PER_BOWL);
  const phasesB = new Float32Array(MODES_PER_BOWL);
  const ampsA = new Float32Array(MODES_PER_BOWL);
  const ampsB = new Float32Array(MODES_PER_BOWL);
  const freqsA = new Float32Array(MODES_PER_BOWL);
  const freqsB = new Float32Array(MODES_PER_BOWL);
  const targetFreqsA = new Float32Array(MODES_PER_BOWL);
  const targetFreqsB = new Float32Array(MODES_PER_BOWL);

  for (let m = 0; m < MODES_PER_BOWL; m++) {
    phasesA[m] = Math.random() * TWO_PI;
    phasesB[m] = Math.random() * TWO_PI;
    ampsA[m] = 0.0;
    ampsB[m] = 0.0;
    freqsA[m] = 160 * (m + 1);
    freqsB[m] = 160.4 * (m + 1);
    targetFreqsA[m] = freqsA[m];
    targetFreqsB[m] = freqsB[m];
  }

  return {
    idx,
    profileIdx,
    pot: Math.random() * 0.85,
    rateMul: 0.35 + Math.random() * 0.95,
    baseHz: 144 + idx * 32,
    targetBaseHz: 144 + idx * 32,
    thetaStrike: Math.random() * TWO_PI,
    rubAngle: Math.random() * TWO_PI,
    rubSpeed: (0.45 + Math.random() * 0.95) * (idx % 2 === 0 ? 1 : -1),
    stickAccum: Math.random() * 0.6,
    singModeIdx: idx % MODES_PER_BOWL,
    spinPhase: Math.random() * TWO_PI,
    spinRate: (0.04 + Math.random() * 0.14) * (idx % 2 === 0 ? 1 : -1),
    orbitPhase: Math.random() * TWO_PI,
    orbitSpeed: 0.05 + Math.random() * 0.16,
    azimuth: azInit,
    targetAzimuth: azInit,
    elevation: elInit,
    targetElevation: elInit,
    pan: clamp(Math.sin(azInit), -0.95, 0.95),
    targetPan: clamp(Math.sin(azInit), -0.95, 0.95),
    rubNoiseLp: 0.0,
    chimeEnv: 0.0,
    chimeFreq: 1320,
    chimePhase: Math.random() * TWO_PI,
    chimeSubPhase: Math.random() * TWO_PI,
    phasesA,
    phasesB,
    ampsA,
    ampsB,
    freqsA,
    freqsB,
    targetFreqsA,
    targetFreqsB,
  };
}

export function createEngine({ audioCtx, out, makeNoiseBuffer }) {
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let lastRms = 0;
  let lastPeak = 0;
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.28, depth: 0.55, maxLfoHz: 1.5 });

  const smoother = createParamSmoother(
    {
      rootHz: 144,
      strikeRate: 0.80,
      sustainSec: 4.8,
      beatingAmt: 0.62,
      floraVar: 0.70,
      breathAmt: 0.60,
      orbitAmt: 0.75,
      chimeMix: 0.55,
      malletSoft: 0.52,
      singMix: 0.45,
      toneLp: 3200,
      stereoW: 0.92,
      roomSpace: 0.84,
      reverbFb: 0.56,
      level: 0.72,
    },
    0.12
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const roomCap = Math.max(73728, Math.floor(sr * 4.5));
  const roomL = new Float32Array(roomCap);
  const roomR = new Float32Array(roomCap);
  let roomIdx = 0;

  const ap1Cap = Math.max(128, Math.floor(sr * 0.029));
  const ap2Cap = Math.max(128, Math.floor(sr * 0.043));
  const ap1L = new Float32Array(ap1Cap);
  const ap1R = new Float32Array(ap1Cap);
  const ap2L = new Float32Array(ap2Cap);
  const ap2R = new Float32Array(ap2Cap);
  let ap1Idx = 0;
  let ap2Idx = 0;

  let lpEarlyL = 0;
  let lpEarlyR = 0;
  let lpMidL = 0;
  let lpMidR = 0;
  let lpDeepL = 0;
  let lpDeepR = 0;
  let lpOutL = 0;
  let lpOutR = 0;

  let chorusPhase = Math.random() * TWO_PI;
  let breathPhase = Math.random() * TWO_PI;
  let orbitGlobalPhase = Math.random() * TWO_PI;
  let malletLp = 0;
  let pendingStrike = false;
  let lastNow = audioCtx.currentTime;
  let lastCvinGate = false;

  const bowls = Array.from({ length: NUM_BOWLS }, (_, i) => createBowl(i));

  let liveCfg = {
    rootHz: 144,
    strikeRate: 0.80,
    sustainSec: 4.8,
    beatingAmt: 0.62,
    floraVar: 0.70,
    breathAmt: 0.60,
    orbitAmt: 0.75,
    chimeMix: 0.55,
    malletSoft: 0.52,
    singMix: 0.45,
    toneLp: 3200,
    stereoW: 0.92,
    roomSpace: 0.84,
    reverbFb: 0.56,
    level: 0.72,
  };

  function updateBowlModeTargets(bowl, cfg) {
    const prof = BOWL_PROFILES[bowl.profileIdx % BOWL_PROFILES.length];
    const spreadJitter = 1.0 + (Math.random() * 2.0 - 1.0) * (0.01 + 0.04 * cfg.floraVar);
    bowl.targetBaseHz = clamp(cfg.rootHz * prof.sizeScale * spreadJitter, 55, 1200);
    if (bowl.ampsA[0] < 0.0005 && cfg.singMix < 0.05) {
      bowl.baseHz = bowl.targetBaseHz;
    }

    for (let m = 0; m < MODES_PER_BOWL; m++) {
      const ratio = prof.ratios[m] * (1.0 + (Math.random() - 0.5) * 0.014 * cfg.floraVar);
      const fCenter = clamp(bowl.targetBaseHz * ratio, 55, 7600);
      const beatDiffHz =
        prof.splitHz *
        (0.35 + 1.65 * cfg.beatingAmt) *
        (0.5 + 0.35 * m) *
        (0.7 + 0.6 * Math.random());
      bowl.targetFreqsA[m] = clamp(fCenter - 0.5 * beatDiffHz, 50, 8200);
      bowl.targetFreqsB[m] = clamp(fCenter + 0.5 * beatDiffHz, 50, 8200);
    }
  }

  function exciteBowl(bowl, cfg, energyBoost = 1.0) {
    if (Math.random() < 0.28 + 0.45 * cfg.floraVar) {
      bowl.profileIdx = (bowl.profileIdx + 1 + Math.floor(Math.random() * 2)) % BOWL_PROFILES.length;
    }
    const prof = BOWL_PROFILES[bowl.profileIdx % BOWL_PROFILES.length];
    updateBowlModeTargets(bowl, cfg);

    bowl.thetaStrike = Math.random() * TWO_PI;
    bowl.singModeIdx = Math.random() < 0.62 ? 0 : (1 + Math.floor(Math.random() * 3));

    const spread = ((bowl.idx / Math.max(1, NUM_BOWLS - 1)) * 2.0 - 1.0) * (Math.PI * 0.45);
    const jitterAz = (Math.random() - 0.5) * 0.55 * cfg.orbitAmt;
    bowl.targetAzimuth = clamp((spread + jitterAz) * cfg.stereoW, -1.55, 1.55);
    bowl.targetElevation = clamp(((Math.random() * 2.0 - 1.0) * 0.85) * cfg.orbitAmt, -1.0, 1.0);

    const hardness = clamp(1.0 - 0.65 * cfg.malletSoft, 0.2, 1.0);
    const strikeAmp = (0.08 + 0.10 * Math.random()) * energyBoost;

    for (let m = 0; m < MODES_PER_BOWL; m++) {
      const nOrder = m + 2;
      const modeWeightA = Math.abs(Math.cos(nOrder * bowl.thetaStrike));
      const modeWeightB = Math.abs(Math.sin(nOrder * bowl.thetaStrike));
      const modeDecay = Math.pow(hardness, m * 0.48) / (1.0 + m * 0.52);
      const rndPulse = 0.65 + 0.65 * Math.random();
      bowl.ampsA[m] = Math.max(bowl.ampsA[m] * 0.45, strikeAmp * modeDecay * (0.35 + 0.65 * modeWeightA) * rndPulse);
      bowl.ampsB[m] = Math.max(bowl.ampsB[m] * 0.45, strikeAmp * modeDecay * (0.35 + 0.65 * modeWeightB) * rndPulse);
    }

    // Feines Chime-/Glöckchen-Oberton-Transiente bei Anschlag
    if (cfg.chimeMix > 0.03 && Math.random() < (0.35 + 0.60 * cfg.chimeMix)) {
      const chimeHarm = [4.0, 5.5, 6.75, 8.0, 10.5][Math.floor(Math.random() * 5)];
      bowl.chimeFreq = clamp(bowl.targetBaseHz * chimeHarm * (1.0 + (Math.random() - 0.5) * 0.02), 480, 9200);
      bowl.chimeEnv = Math.max(bowl.chimeEnv, (0.025 + 0.045 * Math.random()) * cfg.chimeMix * prof.chimeMix * energyBoost);
    }

    malletLp = Math.max(malletLp, (0.04 + 0.06 * Math.random()) * hardness * energyBoost);
  }

  function triggerBowlEnsemble(cfg) {
    const count = 2 + Math.floor(Math.random() * 3);
    for (let k = 0; k < count; k++) {
      const idx = Math.floor(Math.random() * NUM_BOWLS);
      exciteBowl(bowls[idx], cfg, 1.15);
      bowls[idx].pot = 0.0;
    }
  }

  function advanceBlock(blockSec, cfg) {
    if (pendingStrike) {
      pendingStrike = false;
      triggerBowlEnsemble(cfg);
    }

    const breathHz = 0.025 + 0.10 * cfg.breathAmt + 0.05 * cfg.floraVar;
    const orbitHz = 0.04 + 0.16 * cfg.orbitAmt;
    breathPhase = wrapTwoPi(breathPhase + TWO_PI * breathHz * blockSec);
    orbitGlobalPhase = wrapTwoPi(orbitGlobalPhase + TWO_PI * orbitHz * blockSec);
    const breath = 0.5 + 0.5 * Math.sin(breathPhase);

    for (let b = 0; b < NUM_BOWLS; b++) {
      const bowl = bowls[b];
      const prev = bowls[(b + NUM_BOWLS - 1) % NUM_BOWLS];

      bowl.orbitPhase = wrapTwoPi(bowl.orbitPhase + TWO_PI * bowl.orbitSpeed * (0.25 + 1.2 * cfg.orbitAmt) * blockSec);
      const localAz = bowl.targetAzimuth + Math.sin(bowl.orbitPhase + orbitGlobalPhase) * 0.36 * cfg.orbitAmt;
      const localEl = bowl.targetElevation + Math.cos(bowl.orbitPhase * 0.71 - orbitGlobalPhase * 0.5) * 0.32 * cfg.orbitAmt;
      bowl.azimuth += Math.min(0.20, blockSec * 2.5) * (localAz - bowl.azimuth);
      bowl.elevation += Math.min(0.20, blockSec * 2.5) * (localEl - bowl.elevation);
      bowl.targetPan = clamp(Math.sin(bowl.azimuth) * (0.55 + 0.45 * cfg.stereoW), -0.95, 0.95);

      const rubAngularVel = bowl.rubSpeed * (0.35 + 1.15 * cfg.singMix) * (0.7 + 0.6 * breath);
      bowl.rubAngle = wrapTwoPi(bowl.rubAngle + TWO_PI * rubAngularVel * blockSec);

      if (cfg.singMix > 0.02 && Math.random() < blockSec * (0.18 + 0.55 * cfg.floraVar)) {
        bowl.singModeIdx = Math.random() < 0.68 ? 0 : (1 + Math.floor(Math.random() * 3));
        updateBowlModeTargets(bowl, cfg);
      }

      const rate = clamp(cfg.strikeRate, 0.05, 6.0) * bowl.rateMul * (0.4 + 0.8 * breath);
      const cpl = prev.pot * (0.04 + 0.28 * cfg.beatingAmt);
      bowl.pot += (rate * 0.35 + cpl) * blockSec;

      if (Math.random() < blockSec * (0.15 + 0.65 * cfg.floraVar)) {
        bowl.rateMul = clamp(bowl.rateMul * (0.82 + Math.random() * 0.36), 0.25, 1.85);
      }

      if (bowl.pot >= 1.0) {
        bowl.pot = Math.random() * 0.15;
        exciteBowl(bowl, cfg, 0.95);
      }
    }
  }

  function renderBowlSample(bowl, cfg, decayMulArr, noiseSample, breathMod) {
    const prof = BOWL_PROFILES[bowl.profileIdx % BOWL_PROFILES.length];
    bowl.baseHz += (bowl.targetBaseHz - bowl.baseHz) * clamp(TWO_PI * 6.0 * invSr, 0.0002, 0.01);
    bowl.pan += (bowl.targetPan - bowl.pan) * 0.0014;
    bowl.spinPhase = wrapTwoPi(bowl.spinPhase + TWO_PI * bowl.spinRate * (0.35 + 0.85 * cfg.beatingAmt) * invSr);

    let rubSound = 0.0;
    if (cfg.singMix > 0.005) {
      const slipRate = (1.6 + 3.4 * cfg.singMix) * (0.7 + 0.6 * Math.sin(bowl.rubAngle));
      bowl.stickAccum += slipRate * invSr;
      let slipTrigger = 0.0;
      if (bowl.stickAccum >= 1.0) {
        bowl.stickAccum -= 1.0;
        slipTrigger = 0.55 + 0.45 * Math.random();
      }

      const rAlpha = clamp(TWO_PI * lerp(280, 1500, 1.0 - cfg.malletSoft) * invSr, 0.005, 0.25);
      bowl.rubNoiseLp += rAlpha * (noiseSample - bowl.rubNoiseLp);
      rubSound = bowl.rubNoiseLp * 0.032 * cfg.singMix;

      const mSing = bowl.singModeIdx % MODES_PER_BOWL;
      const nOrder = mSing + 2;
      const wA = Math.abs(Math.cos(nOrder * bowl.rubAngle));
      const wB = Math.abs(Math.sin(nOrder * bowl.rubAngle));
      const singDrive = cfg.singMix * prof.singGain * (0.00045 + slipTrigger * 0.0014) * (0.5 + 0.5 * cfg.floraVar);

      bowl.ampsA[mSing] = clamp(bowl.ampsA[mSing] + singDrive * (0.25 + 0.75 * wA), 0.0, 0.16);
      bowl.ampsB[mSing] = clamp(bowl.ampsB[mSing] + singDrive * (0.25 + 0.75 * wB), 0.0, 0.16);

      if (cfg.singMix > 0.42 && mSing === 0) {
        bowl.ampsA[1] = clamp(bowl.ampsA[1] + singDrive * 0.22 * wA, 0.0, 0.08);
      }
    }

    let sumA = 0.0;
    let sumB = 0.0;

    for (let m = 0; m < MODES_PER_BOWL; m++) {
      if (bowl.ampsA[m] < 1e-6 && bowl.ampsB[m] < 1e-6) continue;

      const fSlew = clamp(TWO_PI * 4.0 * invSr, 0.0001, 0.008);
      bowl.freqsA[m] += fSlew * (bowl.targetFreqsA[m] - bowl.freqsA[m]);
      bowl.freqsB[m] += fSlew * (bowl.targetFreqsB[m] - bowl.freqsB[m]);

      bowl.phasesA[m] = wrapTwoPi(bowl.phasesA[m] + TWO_PI * bowl.freqsA[m] * invSr);
      bowl.phasesB[m] = wrapTwoPi(bowl.phasesB[m] + TWO_PI * bowl.freqsB[m] * invSr);

      const isSingingMode = cfg.singMix > 0.01 && m === bowl.singModeIdx;
      const breathDecayScale = 1.0 + 0.25 * (breathMod - 0.5) * cfg.breathAmt;
      const dStep = Math.pow(isSingingMode ? Math.pow(decayMulArr[m], 1.0 - 0.55 * cfg.singMix) : decayMulArr[m], 1.0 / Math.max(0.5, breathDecayScale));
      bowl.ampsA[m] *= dStep;
      bowl.ampsB[m] *= dStep;

      const mGain = m === 0 ? 1.0 : (m >= 4 ? prof.overtoneMix * (0.45 + 0.75 * cfg.chimeMix) : prof.overtoneMix);
      sumA += Math.sin(bowl.phasesA[m]) * bowl.ampsA[m] * mGain;
      sumB += Math.sin(bowl.phasesB[m]) * bowl.ampsB[m] * mGain;
    }

    // Feines Chime-/Glöckchen-Oberton-Abklingen
    let chimeOut = 0.0;
    if (bowl.chimeEnv > 1e-6) {
      bowl.chimeEnv *= Math.exp(-invSr / (0.28 + 0.65 * cfg.chimeMix));
      bowl.chimePhase = wrapTwoPi(bowl.chimePhase + TWO_PI * bowl.chimeFreq * invSr);
      bowl.chimeSubPhase = wrapTwoPi(bowl.chimeSubPhase + TWO_PI * (bowl.chimeFreq * 1.503) * invSr);
      chimeOut = (Math.sin(bowl.chimePhase) * 0.72 + Math.sin(bowl.chimeSubPhase) * 0.28) * bowl.chimeEnv;
    }

    const elevAtten = 1.0 - 0.14 * Math.abs(bowl.elevation) * cfg.orbitAmt;
    const rotPan = clamp(bowl.pan + 0.28 * cfg.stereoW * Math.sin(bowl.spinPhase), -0.95, 0.95);
    const angle = (rotPan * 0.5 + 0.5) * 1.5707963;
    const mono = (sumA + sumB * (0.55 + 0.45 * Math.cos(bowl.spinPhase)) + rubSound + chimeOut) * elevAtten;
    return [mono * Math.cos(angle) * 0.85 + sumA * 0.15, mono * Math.sin(angle) * 0.85 + sumB * 0.15];
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const cfg = liveCfg;
    if (!cfg || !Number.isFinite(cfg.level) || cfg.level <= 0.005) {
      outL.fill(0);
      outR.fill(0);
      lastRms = 0.0;
      lastPeak = 0.0;
      return;
    }
    const blockSec = frames * invSr;

    advanceBlock(blockSec, cfg);

    const breathMod = 0.5 + 0.5 * Math.sin(breathPhase);
    chorusPhase = wrapTwoPi(chorusPhase + TWO_PI * (0.07 + 0.16 * cfg.floraVar) * blockSec);
    const modSamples = Math.sin(chorusPhase) * sr * 0.007 * cfg.roomSpace;

    const spaceSpan = 0.45 + 0.95 * cfg.roomSpace + 0.18 * cfg.orbitAmt * Math.cos(orbitGlobalPhase);
    const tapEarlyL = Math.floor(clamp(sr * (0.14 + 0.18 * spaceSpan) + modSamples, 64, roomCap - 32));
    const tapEarlyR = Math.floor(clamp(sr * (0.21 + 0.24 * spaceSpan) - modSamples, 64, roomCap - 32));
    const tapMidL = Math.floor(clamp(sr * (0.58 + 0.72 * spaceSpan) + modSamples * 1.4, 128, roomCap - 32));
    const tapMidR = Math.floor(clamp(sr * (0.79 + 0.94 * spaceSpan) - modSamples * 1.4, 128, roomCap - 32));
    const tapDeepL = Math.floor(clamp(sr * (1.45 + 1.65 * spaceSpan), 256, roomCap - 32));
    const tapDeepR = Math.floor(clamp(sr * (1.88 + 1.95 * spaceSpan), 256, roomCap - 32));

    const fb = clamp(cfg.reverbFb * lerp(0.25, 0.58, cfg.roomSpace), 0.0, 0.58);
    const wet = clamp(0.24 + 0.44 * cfg.roomSpace, 0.08, 0.62);
    const dry = 1.0 - 0.18 * wet;
    const effToneLp = cfg.toneLp * (0.72 + 0.55 * breathMod * cfg.breathAmt);
    const outAlpha = clamp(TWO_PI * effToneLp * invSr, 0.015, 0.72);
    const apGain = 0.36;

    const decayMulArr = new Float32Array(MODES_PER_BOWL);
    for (let m = 0; m < MODES_PER_BOWL; m++) {
      const tau = clamp(cfg.sustainSec / (1.0 + m * 0.48), 0.45, 16.0);
      decayMulArr[m] = Math.exp(-invSr / Math.max(tau, 0.05));
    }

    const nChan = (typeof noiseBuf !== 'undefined' && noiseBuf) ? noiseBuf.getChannelData(0) : null;

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      const rawN = nChan ? nChan[(i + roomIdx) % nChan.length] : (Math.random() * 2.0 - 1.0);
      let sumL = 0.0;
      let sumR = 0.0;

      for (let b = 0; b < NUM_BOWLS; b++) {
        const [bL, bR] = renderBowlSample(bowls[b], cfg, decayMulArr, rawN, breathMod);
        sumL += bL;
        sumR += bR;
      }

      if (malletLp > 1e-6) {
        malletLp *= Math.exp(-invSr / 0.035);
        const imp = rawN * malletLp;
        sumL += imp * 0.7;
        sumR += imp * 0.7;
      }

      const mid = 0.5 * (sumL + sumR);
      const side = 0.5 * (sumL - sumR) * cfg.stereoW;
      const dryL = mid + side;
      const dryR = mid - side;

      const eL = roomL[(roomIdx - tapEarlyL + roomCap) % roomCap] || 0.0;
      const eR = roomR[(roomIdx - tapEarlyR + roomCap) % roomCap] || 0.0;
      const mL = roomL[(roomIdx - tapMidL + roomCap) % roomCap] || 0.0;
      const mR = roomR[(roomIdx - tapMidR + roomCap) % roomCap] || 0.0;
      const dL = roomL[(roomIdx - tapDeepL + roomCap) % roomCap] || 0.0;
      const dR = roomR[(roomIdx - tapDeepR + roomCap) % roomCap] || 0.0;

      lpEarlyL += 0.030 * (eL - lpEarlyL);
      lpEarlyR += 0.030 * (eR - lpEarlyR);
      lpMidL += 0.016 * (mL - lpMidL);
      lpMidR += 0.016 * (mR - lpMidR);
      lpDeepL += 0.007 * (dL - lpDeepL);
      lpDeepR += 0.007 * (dR - lpDeepR);

      const rawDiffL = lpEarlyL * 0.42 + lpMidL * 0.34 + lpDeepL * 0.24;
      const rawDiffR = lpEarlyR * 0.42 + lpMidR * 0.34 + lpDeepR * 0.24;

      const d1L = ap1L[ap1Idx];
      const d1R = ap1R[ap1Idx];
      const a1L = -apGain * rawDiffL + d1L;
      const a1R = -apGain * rawDiffR + d1R;
      ap1L[ap1Idx] = rawDiffL + apGain * a1L;
      ap1R[ap1Idx] = rawDiffR + apGain * a1R;
      ap1Idx = (ap1Idx + 1) % ap1Cap;

      const d2L = ap2L[ap2Idx];
      const d2R = ap2R[ap2Idx];
      const echoL = -apGain * a1L + d2L;
      const echoR = -apGain * a1R + d2R;
      ap2L[ap2Idx] = a1L + apGain * echoL;
      ap2R[ap2Idx] = a1R + apGain * echoR;
      ap2Idx = (ap2Idx + 1) % ap2Cap;

      roomL[roomIdx] = softSat(dryL * 0.48 + echoR * fb * 0.78 + echoL * fb * 0.22, 0.78);
      roomR[roomIdx] = softSat(dryR * 0.48 + echoL * fb * 0.78 + echoR * fb * 0.22, 0.78);
      roomIdx = (roomIdx + 1) % roomCap;

      const mixL = dryL * dry + echoL * wet;
      const mixR = dryR * dry + echoR * wet;

      lpOutL += outAlpha * (mixL - lpOutL);
      lpOutR += outAlpha * (mixR - lpOutR);

      const lvl = clamp(cfg.level, 0, 1);
      const outGain = lvl <= 0.01 ? 0.0 : Math.pow(lvl, 0.72) * 1.65;
      const yL = softSat(lpOutL * outGain, 0.90);
      const yR = softSat(lpOutR * outGain, 0.90);
      outL[i] = yL;
      outR[i] = yR;
      const monoOut = 0.5 * (yL + yR);
      sumSq += monoOut * monoOut;
      const absMax = Math.max(Math.abs(yL), Math.abs(yR));
      if (absMax > peakVal) peakVal = absMax;
    }

    if (frames > 0) {
      lastRms = clamp(Math.sqrt(sumSq / frames), 0, 1);
      lastPeak = clamp(Math.max(peakVal, lastPeak * 0.92), 0, 0.90);
    }
  };

  proc.connect(out);
  triggerBowlEnsemble(liveCfg);

  return {
    update(payload = {}) {
      const { now, f0 = 144, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, modAmt = 0.65, params = {} } = payload;
      const dt = Math.max(0.001, Math.min(0.25, now - lastNow));
      lastNow = now;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) pendingStrike = true;
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;

      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt + cvin.mag * 0.25 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });

      const transSemi = numParam(params, ['TRANS', 'ROOT'], -24, 24, 0);
      const pitchFactor = Math.pow(2, transSemi / 12.0 + clamp(effCv0 * 0.50 * (0.3 + shaped.amt) + cvin.value * 0.15, -0.85, 0.85));
      const baseRoot = numParam(params, ['ROOT_HZ', 'BASE_HZ', 'FREQ_HZ'], 55, 660, Number.isFinite(f0) ? f0 : 144);
      const rootHz = clamp(baseRoot * pitchFactor, 50, 960);

      const strikeRate = clamp(
        numParam(params, ['STRIKE_RATE', 'RATE_HZ', 'GRID_HZ', 'TEMPO_HZ'], 0.05, 5.0, 0.80) +
          0.65 * (shaped.n1 - 0.5) +
          bEn * 0.85 +
          cvin.mag * 0.5,
        0.05,
        6.0
      );
      const decayNorm = resolveParam(params, ['DECAY']);
      const decayMapped = decayNorm !== undefined ? (0.8 + normParam(params, ['DECAY'], 0.76) * 11.2) : null;
      const sustainSec = clamp(
        (decayMapped ?? numParam(params, ['SUSTAIN_SEC', 'DECAY_SEC', 'TIME_SCALE'], 0.8, 12.0, 4.8)) *
          (1.0 + 0.35 * (shaped.n0 - 0.5) + bTe * 0.25),
        0.5,
        16.0
      );
      const beatingAmt = clamp(
        normParam(params, ['BEATING_AMT', 'BEAT_DRF', 'BEAT', 'MYCEL_CPL', 'CHAOS_VAR'], 0.62) +
          0.22 * (shaped.n2 - 0.5) +
          bNo * 0.25,
        0.0,
        1.0
      );
      const floraVar = clamp(
        normParam(params, ['FLORA_VAR', 'DRIFT_MIX', 'CHAOS_VAR'], 0.70) +
          0.22 * (shaped.n2 - 0.5) +
          bNo * 0.28,
        0.0,
        1.0
      );
      const breathAmt = clamp(
        normParam(params, ['BREATH', 'BREATHE', 'LFO_AMT'], 0.60) +
          0.20 * (shaped.n1 - 0.5) +
          bEn * 0.20,
        0.0,
        1.0
      );
      const orbitAmt = clamp(
        normParam(params, ['ORBIT_3D', 'ORBIT', 'SPATIAL_3D'], 0.75) +
          0.20 * Math.abs(shaped.c3) +
          bNo * 0.20,
        0.0,
        1.0
      );
      const chimeMix = clamp(
        normParam(params, ['CHIME_MIX', 'CHIMES', 'OVERTONE', 'BELL_MIX'], 0.55) +
          0.22 * (shaped.n2 - 0.5) +
          bNo * 0.22,
        0.0,
        1.0
      );
      const malletSoft = clamp(
        normParam(params, ['MALLET_SOFT', 'MALLET', 'SOFTNESS', 'SAP_FLOW'], 0.52) +
          0.18 * (shaped.n1 - 0.5) -
          bTe * 0.15,
        0.0,
        1.0
      );
      const singMix = clamp(
        normParam(params, ['SING_MIX', 'RIM_RUB', 'RUB_MIX', 'FRICTION', 'BOW_MIX'], 0.45) +
          0.25 * (shaped.n0 - 0.5) +
          bEn * 0.22 +
          cvin.value * 0.18,
        0.0,
        1.0
      );
      const toneLp = clamp(
        numParam(params, ['TONE_LP', 'CANOPY_LP', 'CUTOFF_HZ'], 350, 6800, 3200) *
          (1.0 + bEn * 0.22 - bTe * 0.15),
        280,
        7200
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'WIDTH'], 0.92) + 0.15 * Math.abs(shaped.c3) + bNo * 0.18,
        0.0,
        1.0
      );
      const roomSpace = clamp(
        normParam(params, ['ROOM_SPACE', 'SPACE'], 0.84) + 0.20 * (shaped.n3 - 0.5) + bTe * 0.20,
        0.0,
        1.0
      );
      const reverbFb = clamp(
        normParam(params, ['REVERB_FB', 'ECHO_FB', 'FEEDBACK'], 0.56) + 0.18 * (shaped.n3 - 0.5) + bTe * 0.18,
        0.0,
        1.0
      );
      const level = clamp(
        normParam(params, ['LEVEL', 'GAIN'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0),
        0.0,
        1.0
      );

      const rawLevel = normParam(params, ['LEVEL', 'level', 'GAIN', 'gain'], 0.72);
      const effLevel = rawLevel <= 0.005 ? 0.0 : clamp(rawLevel + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0.0, 1.0);

      smoother.setTargets({
        rootHz, strikeRate, sustainSec, beatingAmt, floraVar, breathAmt, orbitAmt, chimeMix,
        malletSoft, singMix, toneLp, stereoW, roomSpace, reverbFb, level: effLevel,
      });
      if (typeof smoother.step === 'function') {
        smoother.step(clamp(dt || 0.05, 0.005, 0.25), 0.05);
      }

      liveCfg = {
        rootHz: smoother.get('rootHz'),
        strikeRate: smoother.get('strikeRate'),
        sustainSec: smoother.get('sustainSec'),
        beatingAmt: smoother.get('beatingAmt'),
        floraVar: smoother.get('floraVar'),
        breathAmt: smoother.get('breathAmt'),
        orbitAmt: smoother.get('orbitAmt'),
        chimeMix: smoother.get('chimeMix'),
        malletSoft: smoother.get('malletSoft'),
        singMix: smoother.get('singMix'),
        toneLp: smoother.get('toneLp'),
        stereoW: smoother.get('stereoW'),
        roomSpace: smoother.get('roomSpace'),
        reverbFb: smoother.get('reverbFb'),
        level: rawLevel <= 0.005 ? 0.0 : smoother.get('level'),
      };

      if (Math.abs(cv1) > 0.80) {
        pendingStrike = true;
      }
      void dt;
    },
    getTelemetry() {
      return {
        engine: 'tibetan_bowls',
        cvOut: Number(clamp((lastRms * 2.0 - 0.5), -1, 1).toFixed(4)),
        gateOut: lastPeak > 0.22 ? 1 : 0,
        analysis: {
          rms: Number(lastRms.toFixed(4)),
          peak: Number(lastPeak.toFixed(4)),
        },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'STRIKE_TRG' || actionKey === 'STRIKE' || actionKey === 'SPORE_TRG' || actionKey === 'SPLIT_TRG' || actionKey === 'PULSE_TRG') {
        pendingStrike = true;
      }
    },
    onGate() {
      pendingStrike = true;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
