import { createCvShaper, createParamSmoother } from './cv_util.js';

const SD_TWO_PI = Math.PI * 2;
const OSC_COUNT = 6;
const CHORD_OFFSETS = [0, 7, -5, 12];
const RATIO_BASE = [1.0, 1.0, 1.5, 2.0, 0.5, 1.002];
const SPREAD_CENTS = [-7.0, 7.0, -4.5, 5.5, 0.0, 9.0];
const PARAM_KEYS = [
  'drone', 'detune', 'sub', 'space',
  'sweep', 'root', 'stereo', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % SD_TWO_PI;
  if (x < 0) x += SD_TWO_PI;
  return x;
}

function wrapUnitPhase(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % 1.0;
  if (x < 0) x += 1.0;
  return x;
}

function levelSoftLimit(x, ceiling) {
  if (!Number.isFinite(x)) return 0;
  const lim = Math.max(ceiling, 0.05);
  const ax = Math.abs(x);
  const knee = lim * 0.75;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = lim - knee;
  return sign * (knee + span * (over / (over + span)));
}

function findParamValue(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  for (const k of keys) {
    if (k in params && params[k] !== undefined && params[k] !== null) return params[k];
  }
  const lower = {};
  for (const [k, v] of Object.entries(params)) {
    lower[String(k).toLowerCase()] = v;
  }
  for (const k of keys) {
    const lk = String(k).toLowerCase();
    if (lk in lower && lower[lk] !== undefined && lower[lk] !== null) return lower[lk];
  }
  return undefined;
}

function numParam(params, keys, min, max, fallback) {
  const raw = findParamValue(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  return Number.isFinite(n) ? clamp(n, min, max) : fallback;
}

function normParam(params, keys, fallbackNorm) {
  const raw = findParamValue(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  const s = n >= 0 && n <= 1 ? n : n / 100;
  return clamp(s, 0, 1);
}

function boolParam(params, keys, fallbackBool) {
  const raw = findParamValue(params, keys);
  if (raw === undefined) return fallbackBool;
  if (typeof raw === 'boolean') return raw;
  if (typeof raw === 'number') return raw !== 0;
  const s = String(raw).trim().toLowerCase();
  if (['1', 'true', 'on', 'yes'].includes(s)) return true;
  if (['0', 'false', 'off', 'no'].includes(s)) return false;
  return fallbackBool;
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

export function createEngine({ audioCtx, out }) {
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const sr = clamp(audioCtx.sampleRate || 48000, 8000, 192000);
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.05, depth: 0.25, maxLfoHz: 0.8 });

  let rngState = 0x51a7ce93;
  function rand01() {
    rngState = (1664525 * rngState + 1013904223) >>> 0;
    return rngState / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  const oscPhase = new Float32Array(OSC_COUNT);
  const oscPaceTarget = new Float32Array(OSC_COUNT);
  const oscPaceCur = new Float32Array(OSC_COUNT);
  const oscAzimuth = new Float32Array(OSC_COUNT);
  const oscDepth = new Float32Array(OSC_COUNT);
  for (let i = 0; i < OSC_COUNT; i++) {
    oscPhase[i] = i / OSC_COUNT;
    oscPaceTarget[i] = 1.0 + randSigned() * 0.04;
    oscPaceCur[i] = oscPaceTarget[i];
    oscAzimuth[i] = ((i / (OSC_COUNT - 1)) * 2.0 - 1.0) * 0.78;
    oscDepth[i] = 0.5 + 0.5 * Math.sin(i * 1.15);
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      drone: 0.58,
      detune: 0.42,
      sub: 0.50,
      space: 0.62,
      sweep: 0.46,
      root: 0,
      stereo: 0.70,
      level: 0.65,
    },
    0.02
  );

  let clkStepOn = true;
  let chordStep = 0;
  let subPhase = 0.0;
  let subOctPhase = 0.0;
  let lfoA = 0.0;
  let lfoB = 1.4;
  let lfoC = 2.8;
  let orbitPh = 0.2;
  let randomWalkTimer = 0.0;
  let spaceDriftL = 0.0;
  let spaceDriftR = 0.0;
  let targetSpaceDriftL = randSigned() * 0.2;
  let targetSpaceDriftR = randSigned() * 0.2;

  let lp1 = 0.0;
  let lp2 = 0.0;
  let subLp = 0.0;
  let bassBodyLpL = 0.0;
  let bassBodyLpR = 0.0;
  let harmHarmLpL = 0.0;
  let harmHarmLpR = 0.0;
  let swellEnv = 0.45;
  let gateEnv = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;

  const delayLen = Math.max(24000, Math.floor(sr * 0.45));
  const delayBufL = new Float32Array(delayLen);
  const delayBufR = new Float32Array(delayLen);
  let delayIdx = 0;

  function stepChord(dir = 1) {
    chordStep = (((chordStep + dir) % 4) + 4) % 4;
  }

  function triggerPulse() {
    swellEnv = 1.0;
    gateEnv = 1.0;
    for (let o = 0; o < OSC_COUNT; o++) {
      oscPaceTarget[o] = 1.0 + randSigned() * 0.05;
    }
    targetSpaceDriftL = randSigned() * 0.25;
    targetSpaceDriftR = randSigned() * 0.25;
  }

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.02);
    }

    const droneNorm = clamp(smoother.get('drone'), 0.0, 1.0);
    const detuneNorm = clamp(smoother.get('detune'), 0.0, 1.0);
    const subNorm = clamp(smoother.get('sub'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const sweepNorm = clamp(smoother.get('sweep'), 0.0, 1.0);
    const rootSemis = Math.round(clamp(smoother.get('root'), -24.0, 24.0));
    const stereoNorm = clamp(smoother.get('stereo'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    if (lastGateHigh) {
      gateEnv += 0.04 * (1.0 - gateEnv);
    } else {
      gateEnv *= 0.997;
    }
    gateEnv = clamp(gateEnv, 0.0, 1.0);
    swellEnv = clamp(swellEnv, 0.2, 1.0);

    // Langsamer, organischer Random-Walk für Raumzeiten & sanfte Stimmen-Gangart
    randomWalkTimer += blockSec * (0.14 + sweepNorm * 0.35);
    if (randomWalkTimer >= 1.0) {
      randomWalkTimer -= 1.0;
      targetSpaceDriftL = clamp(targetSpaceDriftL + randSigned() * 0.12, -0.45, 0.45);
      targetSpaceDriftR = clamp(targetSpaceDriftR + randSigned() * 0.12, -0.45, 0.45);
      const pickOsc = Math.floor(rand01() * OSC_COUNT);
      oscPaceTarget[pickOsc] = clamp(1.0 + randSigned() * (0.03 + detuneNorm * 0.05), 0.92, 1.08);
    }

    const walkSmooth = clamp(blockSec * 0.25, 0.001, 0.08);
    spaceDriftL += (targetSpaceDriftL - spaceDriftL) * walkSmooth;
    spaceDriftR += (targetSpaceDriftR - spaceDriftR) * walkSmooth;

    for (let o = 0; o < OSC_COUNT; o++) {
      oscPaceCur[o] += (oscPaceTarget[o] - oscPaceCur[o]) * clamp(blockSec * 0.2, 0.001, 0.06);
    }

    // Sanfte, weitläufige LFOs für harmonische Schwebung und 3D-Raumbewegung
    const stepA = (SD_TWO_PI * (0.018 + sweepNorm * 0.075)) * invSr;
    const stepB = (SD_TWO_PI * (0.041 + sweepNorm * 0.16)) * invSr;
    const stepC = (SD_TWO_PI * (0.085 + sweepNorm * 0.32)) * invSr;
    const stepOrbit = (SD_TWO_PI * (0.012 + stereoNorm * 0.045)) * invSr;

    const safeChordIdx = ((chordStep % 4) + 4) % 4;
    const baseMidi = clamp(40.0 + rootSemis + CHORD_OFFSETS[safeChordIdx], 21.0, 78.0);
    const rootHz = clamp(440.0 * Math.pow(2.0, (baseMidi - 69.0) / 12.0), 30.0, 784.0);

    const oscInc = new Float32Array(OSC_COUNT);
    const oscPan = new Float32Array(OSC_COUNT);
    const oscDepthScale = new Float32Array(OSC_COUNT);

    for (let o = 0; o < OSC_COUNT; o++) {
      const cents = clamp(SPREAD_CENTS[o] * (0.15 + detuneNorm * 0.85), -35.0, 35.0);
      const hz = clamp(rootHz * RATIO_BASE[o] * Math.pow(2.0, cents / 1200.0), 24.0, 2600.0);
      oscInc[o] = hz * invSr * oscPaceCur[o];
      oscPan[o] = clamp(0.5 + oscAzimuth[o] * 0.42 * stereoNorm, 0.05, 0.95);
      oscDepthScale[o] = 0.82 + 0.18 * oscDepth[o];
    }

    // Kräftiger Sub- & Tiefbass-Fundament (Grundton-Sub + tiefere Sub-Oktave)
    const subHz = clamp(rootHz * 0.5, 24.0, 180.0);
    const subOctHz = clamp(rootHz * 0.25, 22.0, 110.0);
    const subInc = (SD_TWO_PI * subHz) * invSr;
    const subOctInc = (SD_TWO_PI * subOctHz) * invSr;

    const fb = clamp(0.14 + spaceNorm * 0.32, 0.0, 0.48);
    const wet = clamp(0.14 + spaceNorm * 0.36, 0.0, 0.52);

    // Harmonische Resonanz-Kerne auf 2. und 3. Oberton (sanft, kein Pfeifen/Rauschen)
    const harmHzL = clamp(rootHz * 2.0, 70.0, 2400.0);
    const harmHzR = clamp(rootHz * 3.0, 95.0, 3200.0);
    const harmAlphaL = clamp((SD_TWO_PI * harmHzL) / (sr + SD_TWO_PI * harmHzL), 0.002, 0.25);
    const harmAlphaR = clamp((SD_TWO_PI * harmHzR) / (sr + SD_TWO_PI * harmHzR), 0.002, 0.25);
    const bassLpAlpha = clamp((SD_TWO_PI * 165.0) / (sr + SD_TWO_PI * 165.0), 0.002, 0.12);

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    const swellDecay = 1.0 - (1.0 / (2.2 * sr));
    const maxDelay = Math.max(32, delayLen - 8);
    const minDelay = 32;

          let rmsAcc = 0.0;
      let peakHold = 0.0;

      for (let i = 0; i < frames; i++) {
      lfoA = wrapTwoPi(lfoA + stepA);
      lfoB = wrapTwoPi(lfoB + stepB);
      lfoC = wrapTwoPi(lfoC + stepC);
      orbitPh = wrapTwoPi(orbitPh + stepOrbit);

      const modA = Math.sin(lfoA);
      const modB = Math.sin(lfoB);
      const modC = Math.sin(lfoC);
      const orbitSin = Math.sin(orbitPh);
      const orbitCos = Math.cos(orbitPh);

      swellEnv *= swellDecay;
      if (swellEnv < 0.2) swellEnv = 0.2;

      let oscSumL = 0.0;
      let oscSumR = 0.0;
      const slowDetune = 1.0 + modB * 0.0018 * detuneNorm;

      for (let o = 0; o < OSC_COUNT; o++) {
        // Sanfter, ungleichmäßiger Zeitlauf ohne harte Sprünge
        const gentlePace = 1.0 + 0.025 * Math.sin(lfoA * (0.6 + o * 0.19) + o * 0.9);
        const p = wrapUnitPhase(oscPhase[o] + oscInc[o] * slowDetune * gentlePace);
        oscPhase[o] = p;

        // Warme harmonische Mischung (überwiegend Sinus + weicher Dreieck-/Saw-Anteil)
        const sine = Math.sin(SD_TWO_PI * p);
        const tri = 1.0 - 4.0 * Math.abs(Math.round(p - 0.25) - (p - 0.25));
        const saw = 2.0 * p - 1.0;
        const voiceSig = ((sine * 0.58 + tri * 0.24 + saw * 0.18) / OSC_COUNT) * oscDepthScale[o];

        // 3D-Raumbewegung: sanftes Azimuth- & Tiefe/Front-Kreisen
        const depthPan = 0.82 + 0.18 * Math.sin(orbitPh * 0.5 + o * 1.05);
        const pan = clamp(oscPan[o] + (modA * 0.14 + orbitSin * 0.16) * stereoNorm, 0.05, 0.95);
        oscSumL += voiceSig * (1.0 - pan) * depthPan;
        oscSumR += voiceSig * pan * depthPan;
      }

      if (frames > 0) {
        analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
        analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
      }

      // Kräftiger, sauberer Bass (Sub + Sub-Oktave)
      subPhase = wrapTwoPi(subPhase + subInc);
      subOctPhase = wrapTwoPi(subOctPhase + subOctInc);
      const subPower = 0.45 + subNorm * 0.95;
      const subRaw = (Math.sin(subPhase) * 0.72 + Math.sin(subOctPhase) * 0.55) * subPower;
      subLp += 0.005 * (subRaw - subLp);

      bassBodyLpL += bassLpAlpha * ((oscSumL * 0.55 + subLp * 0.85) - bassBodyLpL);
      bassBodyLpR += bassLpAlpha * ((oscSumR * 0.55 + subLp * 0.85) - bassBodyLpR);

      // Harmonischer Oberton-Resonator (schwingt weich auf Grundton-Obertönen mit)
      harmHarmLpL += harmAlphaL * (oscSumL - harmHarmLpL);
      harmHarmLpR += harmAlphaR * (oscSumR - harmHarmLpR);
      const harmResL = Math.sin(SD_TWO_PI * 0.25 + harmHarmLpL * 2.4) * harmHarmLpL * (0.28 + sweepNorm * 0.32);
      const harmResR = Math.sin(SD_TWO_PI * 0.25 + harmHarmLpR * 2.4) * harmHarmLpR * (0.28 + sweepNorm * 0.32);

      // Warmer Tiefpass – kein grelles Rauschen oder Zischen
      const cutHz = clamp(
        160.0 + droneNorm * 1250.0 + (modA * 0.5 + 0.5) * sweepNorm * 520.0 + swellEnv * 320.0 + gateEnv * 360.0,
        75.0,
        3200.0
      );
      const alpha = clamp((SD_TWO_PI * cutHz) / (sr + SD_TWO_PI * cutHz), 0.0005, 0.85);

      const coreL = oscSumL + harmResL;
      const coreR = oscSumR + harmResR;
      lp1 += alpha * (coreL - lp1);
      lp2 += alpha * (coreR - lp2);

      // Ungleichmäßige, sanft driftende 3D-Raum-Delays
      const delaySecL = clamp(
        0.055 + (0.5 + 0.45 * modC) * 0.14 + spaceDriftL * 0.07 + orbitSin * 0.02 * stereoNorm,
        0.03,
        0.40
      );
      const delaySecR = clamp(
        0.078 + (0.5 + 0.45 * Math.cos(lfoC * 0.75 + 0.9)) * 0.16 + spaceDriftR * 0.07 + orbitCos * 0.02 * stereoNorm,
        0.03,
        0.40
      );
      const dSamplesL = Math.floor(clamp(delaySecL * sr, minDelay, maxDelay));
      const dSamplesR = Math.floor(clamp(delaySecR * sr, minDelay, maxDelay));
      const readIdxL = (delayIdx - dSamplesL + delayLen) % delayLen;
      const readIdxR = (delayIdx - dSamplesR + delayLen) % delayLen;

      const delL = delayBufL[readIdxL];
      const delR = delayBufR[readIdxR];

      // Weiche Raum-Kopplung ohne Aufschaukeln
      delayBufL[delayIdx] = levelSoftLimit(lp1 * 0.75 + delR * fb + harmResR * 0.12 * spaceNorm, 0.90);
      delayBufR[delayIdx] = levelSoftLimit(lp2 * 0.75 + delL * fb + harmResL * 0.12 * spaceNorm, 0.90);
      delayIdx = (delayIdx + 1) % delayLen;

      const envScale = 0.72 + 0.28 * swellEnv;
      const mixL = (
        lp1 * (1.0 - wet * 0.35) +
        delL * wet +
        bassBodyLpL * (0.55 + subNorm * 0.65) +
        harmResL * 0.25
      ) * envScale;
      const mixR = (
        lp2 * (1.0 - wet * 0.35) +
        delR * wet +
        bassBodyLpR * (0.55 + subNorm * 0.65) +
        harmResR * 0.25
      ) * envScale;

      outL[i] = levelSoftLimit(mixL * outGain, 0.94);
      outR[i] = levelSoftLimit(mixR * outGain, 0.94);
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
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.30 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.25 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.25 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.30, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.35 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.35 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.35 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt + cvin.mag * 0.15 + (brain.active ? brain.energy * 0.12 : 0), 0.1, 1.2);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      const drone = normParam(params, ['DRONE', 'drone'], 0.58);
      const detune = normParam(params, ['DETUNE', 'detune'], 0.42);
      const sub = normParam(params, ['SUB', 'sub'], 0.50);
      const space = normParam(params, ['SPACE', 'space'], 0.62);
      const sweep = normParam(params, ['SWEEP', 'sweep'], 0.46);
      const root = clamp(Math.round(numParam(params, ['ROOT', 'root'], -12, 12, 0) + cvin.value * 2), -12, 12);
      const stereo = normParam(params, ['STEREO', 'stereo'], 0.70);
      const level = normParam(params, ['LEVEL', 'level'], 0.65);
      clkStepOn = boolParam(params, ['CLK_STEP', 'clk_step', 'clkStep'], true);

      smoother.setTargets({
        drone: clamp(drone + 0.20 * shaped.c0 + bEn * 0.20, 0, 1),
        detune: clamp(detune + 0.18 * shaped.c1 + bTe * 0.18 + cvin.mag * 0.08, 0, 1),
        sub: clamp(sub + 0.22 * (shaped.n1 - 0.5) + bEn * 0.22, 0, 1),
        space: clamp(space + 0.18 * shaped.c3 + bNo * 0.20, 0, 1),
        sweep: clamp(sweep + 0.18 * shaped.c2 + bNo * 0.20, 0, 1),
        root,
        stereo: clamp(stereo + bNo * 0.12, 0, 1),
        level: clamp(level + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        if (clkStepOn) {
          stepChord(+1);
          swellEnv = Math.max(swellEnv, 0.70);
        } else {
          triggerPulse();
        }
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerPulse();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const safeChordIdx = ((chordStep % 4) + 4) % 4;
      return {
        engine: 'spacedrone',
        chordStep: safeChordIdx,
        chordOffset: CHORD_OFFSETS[safeChordIdx],
        swellEnv: Number(clamp(swellEnv, 0, 1).toFixed(4)),
        lfoA: Number(Math.sin(lfoA).toFixed(4)),
        orbitSin: Number(Math.sin(orbitPh).toFixed(4)),
        driftL: Number(clamp(spaceDriftL, -1, 1).toFixed(4)),
        driftR: Number(clamp(spaceDriftR, -1, 1).toFixed(4)),
        cvOut: Number(clamp(Math.sin(lfoA) * 0.7 + swellEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: swellEnv > 0.65 ? 1 : 0,
          analysis: {
            rms: Number(analysisRms.toFixed(4)),
            peak: Number(analysisPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerPulse();
        stepChord(+1);
      }
    },
    onGate() {
      triggerPulse();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
