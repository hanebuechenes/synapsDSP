import { createCvShaper, createParamSmoother } from './cv_util.js';

const SC_TWO_PI = Math.PI * 2;
const PARTIAL_COUNT = 16;
const SCHUMANN_BASE_HZ = [7.83, 14.30, 20.80, 27.30, 33.80, 39.00, 45.00];
const PARAM_KEYS = [
  'schumann', 'solarKp', 'proxRf', 'voices',
  'drift', 'stereo', 'space', 'level', 'seed'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % SC_TWO_PI;
  if (x < 0) x += SC_TWO_PI;
  return x;
}

function levelSoftLimit(x, ceiling) {
  if (!Number.isFinite(x)) return 0;
  const lim = Math.max(ceiling, 0.05);
  const ax = Math.abs(x);
  const knee = lim * 0.72;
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
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  const sr = clamp(audioCtx.sampleRate || 48000, 8000, 192000);
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.03, depth: 0.35, maxLfoHz: 1.5 });

  let seedVal = 783;
  let rngState = 0x78378378 >>> 0;
  function rand01() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return rngState / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  const partials = Array.from({ length: PARTIAL_COUNT }, () => ({
    phase: 0.0,
    lfoPhase: 0.0,
    lfoRateHz: 0.05,
    ratio: 1.0,
    pan: 0.5,
    weight: 0.08,
    driftOffset: 0.0,
  }));

  function reseed(newSeed) {
    let s = Math.floor(Number(newSeed) || 1);
    if (s <= 0) s = 1;
    seedVal = s;
    rngState = (((s * 2654435761) >>> 0) ^ 0x6e3b19d5) >>> 0;
    if (rngState === 0) rngState = 0x78378378;
  }

  function configurePartials() {
    for (let i = 0; i < PARTIAL_COUNT; i++) {
      const modeIdx = i % 7;
      const baseHz = SCHUMANN_BASE_HZ[modeIdx];
      let octMul = 16.0;
      if (i >= 12) octMul = 64.0;
      else if (i >= 8) octMul = 48.0;
      else if (i >= 4) octMul = 32.0;

      const p = partials[i];
      p.phase = rand01() * SC_TWO_PI;
      p.lfoPhase = rand01() * SC_TWO_PI;
      p.lfoRateHz = 0.03 + rand01() * 0.25;
      p.ratio = (baseHz * octMul) / 125.28;
      p.pan = clamp(0.5 + randSigned() * 0.45, 0.05, 0.95);
      p.weight = i < 4
        ? (0.13 + rand01() * 0.05)
        : (i < 10 ? (0.07 + rand01() * 0.04) : (0.04 + rand01() * 0.03));
      p.driftOffset = randSigned() * 0.01;
    }
  }

  reseed(seedVal);
  configurePartials();

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      schumann: 0.55,
      solarKp: 0.32,
      proxRf: 0.20,
      voices: 10,
      drift: 0.45,
      stereo: 0.80,
      space: 0.52,
      level: 0.65,
      seed: seedVal,
    },
    0.015
  );

  let clkStepOn = true;
  let flareEnv = 0.0;
  let gateEnv = 0.0;
  let kpDrift = 0.0;
  let kpTarget = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;
  let lastRms = 0.0;
  let lastPeak = 0.0;

  const echoLen = Math.max(8192, Math.floor(sr * 0.22));
  const echoBufL = new Float32Array(echoLen);
  const echoBufR = new Float32Array(echoLen);
  let echoWriteIdx = 0;
  let echoLpL = 0.0;
  let echoLpR = 0.0;

  function triggerFlare(strength = 0.75) {
    flareEnv = clamp(Math.max(flareEnv, strength), 0.0, 1.0);
    kpTarget = randSigned() * 0.45;
  }

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.015);
    }

    const schumannNorm = clamp(smoother.get('schumann'), 0.0, 1.0);
    const kpNorm = clamp(smoother.get('solarKp') + flareEnv * 0.30, 0.0, 1.0);
    const rfNorm = clamp(smoother.get('proxRf'), 0.0, 1.0);
    const activeVoices = Math.round(clamp(smoother.get('voices'), 1.0, PARTIAL_COUNT));
    const driftNorm = clamp(smoother.get('drift'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereo'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    if (lastGateHigh) {
      gateEnv += 0.01 * (1.0 - gateEnv);
    } else {
      gateEnv *= 0.9990;
    }
    gateEnv = clamp(gateEnv, 0.0, 1.0);

    flareEnv *= Math.pow(1.0 - 1.0 / (2.5 * sr), frames);
    flareEnv = clamp(flareEnv, 0.0, 1.0);

    const targetDrift = Math.sin(partials[0].lfoPhase) * (0.25 + 0.75 * kpNorm) + kpTarget * 0.35;
    kpDrift += (targetDrift - kpDrift) * clamp(0.25 * blockSec, 0.0, 0.15);

    const baseRootHz = 95.0 + schumannNorm * 145.0;
    const voiceInc = new Float32Array(PARTIAL_COUNT);
    const voiceGainL = new Float32Array(PARTIAL_COUNT);
    const voiceGainR = new Float32Array(PARTIAL_COUNT);
    const voiceNormScale = 2.8 / (0.70 + 0.30 * activeVoices);

    for (let vIdx = 0; vIdx < activeVoices; vIdx++) {
      const p = partials[vIdx];
      p.lfoPhase = wrapTwoPi(p.lfoPhase + SC_TWO_PI * (p.lfoRateHz * (0.25 + 1.4 * driftNorm + 1.6 * rfNorm)) * blockSec);
      const lfoVal = Math.sin(p.lfoPhase);

      const highBoost = vIdx >= 8
        ? (1.0 + rfNorm * 0.45 + flareEnv * 0.15)
        : (1.0 + rfNorm * 0.08);
      const microDetune = 1.0
        + p.driftOffset * driftNorm
        + lfoVal * (0.002 + 0.012 * kpNorm + 0.014 * rfNorm)
        + kpDrift * 0.008;
      const freq = clamp(baseRootHz * p.ratio * highBoost * microDetune, 35.0, 5200.0);
      voiceInc[vIdx] = (SC_TWO_PI * freq) * invSr;

      const rfAmpMod = vIdx >= 8
        ? (0.50 + 0.55 * rfNorm + 0.15 * (0.5 + 0.5 * lfoVal))
        : (0.80 + 0.20 * schumannNorm);
      const amp = p.weight * rfAmpMod * voiceNormScale;
      const pan = clamp(0.5 + (p.pan - 0.5) * stereoNorm + lfoVal * 0.08 * stereoNorm, 0.05, 0.95);
      voiceGainL[vIdx] = amp * (1.0 - pan);
      voiceGainR[vIdx] = amp * pan;
    }

    const delayL = Math.floor(clamp(sr * (0.045 + 0.015 * stereoNorm), 128.0, echoLen - 4));
    const delayR = Math.floor(clamp(sr * (0.070 + 0.020 * stereoNorm), 128.0, echoLen - 4));
    const echoFb = clamp(0.18 + spaceNorm * 0.34, 0.05, 0.56);
    const echoWet = spaceNorm * 0.40;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      let mixL = 0.0;
      let mixR = 0.0;

      for (let vIdx = 0; vIdx < activeVoices; vIdx++) {
        const p = partials[vIdx];
        p.phase += voiceInc[vIdx];
        if (p.phase >= SC_TWO_PI) p.phase -= SC_TWO_PI;
        const s = Math.sin(p.phase);
        mixL += s * voiceGainL[vIdx];
        mixR += s * voiceGainR[vIdx];
      }

      const rIdxL = (echoWriteIdx - delayL + echoLen) % echoLen;
      const rIdxR = (echoWriteIdx - delayR + echoLen) % echoLen;

      echoLpL += 0.18 * (echoBufL[rIdxL] - echoLpL);
      echoLpR += 0.18 * (echoBufR[rIdxR] - echoLpR);

      echoBufL[echoWriteIdx] = clamp(mixL + (0.70 * echoLpL + 0.30 * echoLpR) * echoFb, -1.2, 1.2);
      echoBufR[echoWriteIdx] = clamp(mixR + (0.70 * echoLpR + 0.30 * echoLpL) * echoFb, -1.2, 1.2);
      echoWriteIdx = (echoWriteIdx + 1) % echoLen;

      const finalL = mixL + echoLpL * echoWet;
      const finalR = mixR + echoLpR * echoWet;

      const yL = levelSoftLimit(finalL * outGain, 0.90);
      const yR = levelSoftLimit(finalR * outGain, 0.90);
      outL[i] = yL;
      outR[i] = yR;

      const mono = 0.5 * (yL + yR);
      sumSq += mono * mono;
      const absMax = Math.max(Math.abs(yL), Math.abs(yR));
      if (absMax > peakVal) peakVal = absMax;
    }

    if (frames > 0) {
      lastRms = clamp(Math.sqrt(sumSq / frames), 0, 1);
      lastPeak = clamp(Math.max(peakVal, lastPeak * 0.92), 0, 0.90);
    }
  };

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt + cvin.mag * 0.20 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      const schumann = normParam(params, ['SCHUMANN', 'schumann'], 0.55);
      const solarKp = normParam(params, ['SOLAR_KP', 'solar_kp', 'solarKp'], 0.32);
      const proxRf = normParam(params, ['PROX_RF', 'prox_rf', 'proxRf'], 0.20);
      const voices = numParam(params, ['VOICES', 'voices'], 1, PARTIAL_COUNT, 10);
      const drift = normParam(params, ['DRIFT', 'drift'], 0.45);
      const stereo = normParam(params, ['STEREO', 'stereo'], 0.80);
      const space = normParam(params, ['SPACE', 'space'], 0.52);
      const level = normParam(params, ['LEVEL', 'level'], 0.65);
      clkStepOn = boolParam(params, ['CLK_STEP', 'clk_step', 'clkStep'], true);
      const nextSeed = Math.max(1, Math.min(9999, Math.round(numParam(params, ['SEED', 'seed'], 1, 9999, seedVal))));

      if (nextSeed !== seedVal) {
        reseed(nextSeed);
        configurePartials();
      }

      smoother.setTargets({
        schumann: clamp(schumann + (shaped.n0 - 0.5) * 0.4 + shaped.c0 * 0.2 + bEn * 0.20, 0, 1),
        solarKp: clamp(solarKp + shaped.c1 * 0.25 + bTe * 0.25 + cvin.mag * 0.10, 0, 1),
        proxRf: clamp(proxRf + (shaped.n1 - 0.5) * 0.4 + shaped.c2 * 0.2 + bNo * 0.25, 0, 1),
        voices,
        drift: clamp(drift + 0.20 * (shaped.n2 - 0.5), 0, 1),
        stereo,
        space: clamp(space + 0.20 * shaped.c3, 0, 1),
        level,
        seed: nextSeed,
      });

      const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerFlare(clkStepOn ? (0.45 + 0.25 * solarKp) : 0.60);
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerFlare(0.60);
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      return {
        engine: 'schumann',
        seed: seedVal,
        activeVoices: Math.round(clamp(smoother.get('voices'), 1, PARTIAL_COUNT)),
        flareEnv: Number(clamp(flareEnv, 0, 1).toFixed(4)),
        kpDrift: Number(clamp(kpDrift, -1, 1).toFixed(4)),
        cvOut: Number(clamp(Math.sin(partials[0].lfoPhase) * 0.7 + flareEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: flareEnv > 0.25 ? 1 : 0,
          analysis: {
            rms: Number(lastRms.toFixed(4)),
            peak: Number(lastPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'FLARE' || actionKey === 'TRIG') {
        triggerFlare(0.75);
      }
    },
    onGate() {
      triggerFlare(0.60);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
