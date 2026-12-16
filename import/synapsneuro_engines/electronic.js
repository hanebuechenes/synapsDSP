import { createCvShaper } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const NUM_VOICES = 8;
const ELEC_RATIOS = [1.0, 1.125, 1.2, 1.25, 1.3333, 1.5, 1.6, 1.6667, 1.8, 2.0, 2.25, 2.5];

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

function lerp(a, b, t) {
  return a + (b - a) * clamp(t, 0, 1);
}

function softSat(x, ceiling = 0.88) {
  if (!Number.isFinite(x)) return 0;
  const lim = Math.max(ceiling, 0.05);
  const ax = Math.abs(x);
  const knee = lim * 0.72;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = lim - knee;
  return sign * (knee + span * (over / (over + span * 1.05)));
}

function waveFold(phase, amt) {
  const drive = 1.0 + clamp(amt, 0, 1) * 5.2;
  const x = Math.sin(phase) * drive;
  return Math.sin(x * 1.25 + 0.35 * Math.sin(x * 2.1));
}

function normKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParam(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  for (const k of list) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null && params[k] !== '') {
      return params[k];
    }
  }
  const low = {};
  for (const [pk, pv] of Object.entries(params)) {
    if (pv !== undefined && pv !== null && pv !== '') {
      low[normKey(pk)] = pv;
    }
  }
  for (const k of list) {
    const nk = normKey(k);
    if (nk && Object.prototype.hasOwnProperty.call(low, nk)) {
      return low[nk];
    }
  }
  return undefined;
}

function numParam(params, keys, min, max, fallback) {
  const raw = resolveParam(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function normParam(params, keys, fallbackNorm) {
  const raw = resolveParam(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1.001 ? n / 100 : n, 0, 1);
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

function createVoice(idx) {
  return {
    idx,
    role: idx % 5,
    phase: Math.random() * TWO_PI,
    subPhase: Math.random() * TWO_PI,
    modPhase: Math.random() * TWO_PI,
    vibPhase: Math.random() * TWO_PI,
    vibRate: 2.2 + idx * 0.75 + Math.random() * 1.4,
    orbitPhase: Math.random() * TWO_PI,
    orbitSpeed: 0.14 + idx * 0.055 + Math.random() * 0.08,
    stepMul: [0.5, 1.0, 0.75, 1.5, 2.0, 1.25, 0.66, 1.75][idx % 8],
    pot: Math.random(),
    freqHz: 130.81,
    targetFreqHz: 130.81,
    env: idx < 3 ? 0.35 : 0.0,
    targetPeak: 0.12,
    attackSec: 0.01,
    releaseSec: 0.45,
    ageSec: 0.0,
    pan: ((idx / (NUM_VOICES - 1)) * 2.0 - 1.0) * 0.75,
    targetPan: ((idx / (NUM_VOICES - 1)) * 2.0 - 1.0) * 0.75,
    azimuth: 0.0,
    targetAzimuth: 0.0,
    elevation: 0.0,
    targetElevation: 0.0,
    lp1: 0.0,
    lp2: 0.0,
  };
}

export function createEngine({ audioCtx, out }) {
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.25, depth: 0.25, maxLfoHz: 0.8 });

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const roomCap = Math.max(32768, Math.floor(sr * 3.0));
  const roomL = new Float32Array(roomCap);
  const roomR = new Float32Array(roomCap);
  let roomIdx = 0;

  const ap1Cap = Math.max(128, Math.floor(sr * 0.023));
  const ap2Cap = Math.max(128, Math.floor(sr * 0.037));
  const ap1L = new Float32Array(ap1Cap);
  const ap1R = new Float32Array(ap1Cap);
  const ap2L = new Float32Array(ap2Cap);
  const ap2R = new Float32Array(ap2Cap);
  let ap1Idx = 0;
  let ap2Idx = 0;

  let lpEarlyL = 0;
  let lpEarlyR = 0;
  let lpDeepL = 0;
  let lpDeepR = 0;
  let lpOutL = 0;
  let lpOutR = 0;
  let hpOutL = 0;
  let hpOutR = 0;

  let seqPhase = Math.random() * TWO_PI;
  let breathPhase = Math.random() * TWO_PI;
  let orbitGlobalPhase = Math.random() * TWO_PI;
  let fastLfo = Math.random() * TWO_PI;
  let wobblePhase = Math.random() * TWO_PI;
  let wobbleVal = 0.0;
  let pendingPulse = false;
  let lastCvinGate = false;

  const voices = Array.from({ length: NUM_VOICES }, (_, i) => createVoice(i));

  let liveCfg = {
    rootHz: 130.81,
    rateHz: 2.6,
    foldAmt: 0.48,
    chaosVar: 0.65,
    breathAmt: 0.55,
    orbitAmt: 0.72,
    cutoffHz: 2100,
    decayScale: 1.0,
    stereoW: 0.88,
    space: 0.72,
    feedback: 0.46,
    level: 0.72,
  };

  function exciteVoice(v, cfg, burstMode) {
    const basePick = ELEC_RATIOS[(v.idx * 3 + Math.floor(Math.random() * 6)) % ELEC_RATIOS.length];
    const wildPick = ELEC_RATIOS[Math.floor(Math.random() * ELEC_RATIOS.length)];
    const ratio = lerp(basePick, wildPick, Math.random() * (0.22 + 0.70 * cfg.chaosVar));

    let roleMult = 1.0;
    if (v.role === 1) roleMult = 0.5;
    else if (v.role === 2) roleMult = 1.25;
    else if (v.role === 3) roleMult = 2.0;
    else if (v.role === 4) roleMult = 1.5;

    const wobShift = wobbleVal * (0.015 + 0.065 * cfg.chaosVar);
    const microDetune = 1.0 + (Math.random() * 2.0 - 1.0) * (0.003 + 0.025 * cfg.chaosVar) + wobShift;
    v.targetFreqHz = clamp(cfg.rootHz * ratio * roleMult * microDetune, 38, 3200);
    if (v.env < 0.015) {
      v.freqHz = v.targetFreqHz;
    }

    const dScale = clamp(cfg.decayScale, 0.35, 2.2);
    if (burstMode) {
      v.attackSec = lerp(0.005, 0.03, Math.random());
      v.releaseSec = lerp(0.16, 0.65, Math.random() * (0.35 + 0.65 * cfg.space)) * dScale;
      v.targetPeak = lerp(0.14, 0.28, Math.random());
    } else if (v.role === 1) {
      v.attackSec = lerp(0.012, 0.07, Math.random());
      v.releaseSec = lerp(0.35, 1.25, Math.random() * (0.4 + 0.6 * cfg.space)) * dScale;
      v.targetPeak = lerp(0.16, 0.30, Math.random());
    } else if (v.role === 2) {
      v.attackSec = lerp(0.10, 0.40, Math.random());
      v.releaseSec = lerp(0.80, 2.20, Math.random() * (0.4 + 0.6 * cfg.space)) * dScale;
      v.targetPeak = lerp(0.11, 0.24, Math.random());
    } else {
      v.attackSec = lerp(0.006, 0.05, Math.random());
      v.releaseSec = lerp(0.18, 0.95, Math.random() * (0.3 + 0.7 * cfg.chaosVar)) * dScale;
      v.targetPeak = lerp(0.11, 0.24, Math.random());
    }

    const spread = ((v.idx / Math.max(1, NUM_VOICES - 1)) * 2.0 - 1.0) * (Math.PI * 0.46);
    const jitterAz = (Math.random() * 2.0 - 1.0) * 0.55 * cfg.orbitAmt;
    v.targetAzimuth = clamp((spread + jitterAz) * cfg.stereoW, -1.55, 1.55);
    v.targetElevation = clamp(((Math.random() * 2.0 - 1.0) * 0.85) * cfg.orbitAmt, -1.0, 1.0);
    v.ageSec = 0.0;
  }

  function triggerElectronicBurst(cfg) {
    const count = 2 + Math.floor(Math.random() * 2);
    for (let k = 0; k < count; k++) {
      const idx = Math.floor(Math.random() * NUM_VOICES);
      exciteVoice(voices[idx], cfg, false);
    }
  }

  function advanceBlock(blockSec, cfg) {
    if (pendingPulse) {
      pendingPulse = false;
      triggerElectronicBurst(cfg);
    }

    const tempo = clamp(cfg.rateHz, 0.2, 16.0);
    const breathHz = 0.05 + 0.18 * cfg.breathAmt + 0.06 * cfg.chaosVar;
    const orbitHz = 0.08 + 0.28 * cfg.orbitAmt;

    seqPhase = wrapTwoPi(seqPhase + TWO_PI * tempo * blockSec);
    breathPhase = wrapTwoPi(breathPhase + TWO_PI * breathHz * blockSec);
    orbitGlobalPhase = wrapTwoPi(orbitGlobalPhase + TWO_PI * orbitHz * blockSec);
    fastLfo = wrapTwoPi(fastLfo + TWO_PI * (0.45 + 3.2 * cfg.chaosVar) * blockSec);

    // Random Wobble: organischer Tape/Pitch/Filter-Wobble mit random Walk
    const wobHz = 1.4 + 6.5 * cfg.chaosVar + 2.5 * cfg.breathAmt;
    wobblePhase = wrapTwoPi(wobblePhase + TWO_PI * wobHz * blockSec);
    const randWalk = (Math.random() * 2.0 - 1.0) * (0.12 + 0.45 * cfg.chaosVar);
    const wobTarget = clamp(Math.sin(wobblePhase) * 0.65 + Math.cos(wobblePhase * 1.73) * 0.35 + randWalk, -1.2, 1.2);
    wobbleVal += Math.min(0.6, blockSec * (8.0 + 18.0 * cfg.chaosVar)) * (wobTarget - wobbleVal);

    const breathNorm = 0.5 + 0.5 * Math.sin(breathPhase);
    const fastNorm = 0.5 + 0.5 * Math.sin(fastLfo);

    for (let i = 0; i < NUM_VOICES; i++) {
      const v = voices[i];
      const prev = voices[(i + NUM_VOICES - 1) % NUM_VOICES];

      v.orbitPhase = wrapTwoPi(v.orbitPhase + TWO_PI * v.orbitSpeed * (0.3 + 1.5 * cfg.orbitAmt) * blockSec);
      const localAz = v.targetAzimuth + Math.sin(v.orbitPhase + orbitGlobalPhase) * 0.45 * cfg.orbitAmt;
      const localEl = v.targetElevation + Math.cos(v.orbitPhase * 0.73 - orbitGlobalPhase * 0.5) * 0.35 * cfg.orbitAmt;
      v.azimuth += Math.min(0.35, blockSec * 5.0) * (localAz - v.azimuth);
      v.elevation += Math.min(0.35, blockSec * 5.0) * (localEl - v.elevation);
      v.targetPan = clamp(Math.sin(v.azimuth) * (0.55 + 0.45 * cfg.stereoW), -0.95, 0.95);

      const prob = clamp((0.22 + 0.65 * cfg.chaosVar) * (0.4 + 0.8 * fastNorm), 0.1, 0.96);
      const stepRate = tempo * v.stepMul * (0.35 + 0.55 * breathNorm) * prob;
      const coupledBoost = prev.pot * (0.06 + 0.42 * cfg.chaosVar);
      v.pot += (stepRate + coupledBoost) * blockSec;

      if (Math.random() < blockSec * (0.25 + 1.3 * cfg.chaosVar)) {
        v.stepMul = clamp(v.stepMul * (0.76 + Math.random() * 0.52), 0.3, 2.5);
      }

      if (v.pot >= 1.0) {
        v.pot = Math.random() * 0.15;
        exciteVoice(v, cfg, false);
      }
    }
  }

  function renderVoiceSample(v, cfg, breathMod) {
    v.ageSec += invSr;

    const fSlew = clamp(TWO_PI * (18.0 + 24.0 * cfg.chaosVar) * invSr, 0.0008, 0.055);
    v.freqHz += fSlew * (v.targetFreqHz - v.freqHz);
    v.pan += 0.003 * (v.targetPan - v.pan);

    let envTarget = 0.0;
    if (v.ageSec < v.attackSec) {
      const p = clamp(v.ageSec / Math.max(v.attackSec, 0.003), 0.0, 1.0);
      envTarget = v.targetPeak * (p * p * (3.0 - 2.0 * p));
    } else {
      const rel = Math.max(0.0, v.ageSec - v.attackSec);
      const effRel = Math.max(0.04, v.releaseSec * (0.75 + 0.5 * breathMod * cfg.breathAmt));
      envTarget = v.targetPeak * Math.exp(-rel / effRel);
    }

    const eSlew = clamp(TWO_PI * 160.0 * invSr, 0.005, 0.14);
    v.env += eSlew * (envTarget - v.env);
    if (v.env < 0.000015 && v.ageSec > v.attackSec + v.releaseSec * 3.0) {
      v.env = 0.0;
      return [0.0, 0.0];
    }

    v.vibPhase = wrapTwoPi(v.vibPhase + TWO_PI * v.vibRate * invSr);
    const wobPitch = wobbleVal * (0.004 + 0.022 * cfg.chaosVar + 0.010 * cfg.breathAmt);
    const vib = 1.0 + Math.sin(v.vibPhase) * (0.002 + 0.008 * cfg.chaosVar) + wobPitch;
    const instHz = clamp(v.freqHz * vib, 35, 3600);

    v.phase = wrapTwoPi(v.phase + TWO_PI * instHz * invSr);
    v.subPhase = wrapTwoPi(v.subPhase + TWO_PI * (instHz * 0.5) * invSr);
    const modRatio = v.role === 2 ? 1.5 : (v.role === 3 ? 2.8284 : 2.0);
    v.modPhase = wrapTwoPi(v.modPhase + TWO_PI * (instHz * modRatio) * invSr);

    const dynFold = clamp(cfg.foldAmt * (0.5 + 0.5 * breathMod * cfg.breathAmt + 0.25 * Math.sin(v.modPhase)), 0.0, 1.0);
    let sample = 0.0;

    if (v.role === 0) {
      const decayMod = Math.exp(-v.ageSec * 3.2);
      sample = waveFold(v.phase + 0.45 * decayMod * Math.sin(v.modPhase), dynFold * 0.85);
    } else if (v.role === 1) {
      const acidEnv = Math.exp(-v.ageSec * 4.5);
      sample = Math.sin(v.phase) * 0.65 + Math.sin(v.subPhase) * 0.35 + waveFold(v.phase * 1.0 + acidEnv * 1.4, dynFold * 0.65) * 0.35;
    } else if (v.role === 2) {
      const s1 = Math.sin(v.phase);
      const s2 = Math.sin(wrapTwoPi(v.phase * 1.498 + 0.45)) * 0.55;
      const s3 = waveFold(v.modPhase, dynFold * 0.55) * 0.28;
      sample = (s1 + s2 + s3) * 0.62;
    } else if (v.role === 3) {
      sample = waveFold(v.phase + 0.65 * Math.sin(v.modPhase), dynFold * 0.92) * 0.74;
    } else {
      const s1 = waveFold(v.phase, dynFold * 0.75);
      const s2 = Math.sin(wrapTwoPi(v.phase * 1.25 + 0.8)) * 0.48;
      sample = (s1 + s2) * 0.66;
    }

    const wobCut = 1.0 + wobbleVal * (0.12 + 0.35 * cfg.chaosVar);
    const breathCut = cfg.cutoffHz * (0.65 + 0.70 * breathMod * cfg.breathAmt) * wobCut;
    const cutHz = clamp(instHz * lerp(1.8, 5.2, dynFold), 220, clamp(breathCut, 240, 9000));
    const lpA = clamp(TWO_PI * cutHz * invSr, 0.01, 0.65);
    v.lp1 += lpA * (sample * v.env - v.lp1);
    v.lp2 += lpA * (v.lp1 - v.lp2);

    const elevAtten = 1.0 - 0.14 * Math.abs(v.elevation) * cfg.orbitAmt;
    const val = v.lp2 * elevAtten;
    const angle = (v.pan * 0.5 + 0.5) * 1.5707963;
    return [val * Math.cos(angle), val * Math.sin(angle)];
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const cfg = liveCfg;
    const blockSec = frames * invSr;

    if (cfg.level <= 0.005) {
      outL.fill(0);
      outR.fill(0);
      return;
    }

    advanceBlock(blockSec, cfg);

    const breathMod = 0.5 + 0.5 * Math.sin(breathPhase);
    const spaceSpan = 0.35 + 0.95 * cfg.space + 0.20 * cfg.orbitAmt * Math.cos(orbitGlobalPhase);
    const tapEarlyL = Math.floor(clamp(sr * (0.07 + 0.17 * spaceSpan), 32, roomCap - 16));
    const tapEarlyR = Math.floor(clamp(sr * (0.11 + 0.23 * spaceSpan), 32, roomCap - 16));
    const tapDeepL = Math.floor(clamp(sr * (0.34 + 1.05 * spaceSpan), 64, roomCap - 16));
    const tapDeepR = Math.floor(clamp(sr * (0.48 + 1.35 * spaceSpan), 64, roomCap - 16));

    const fb = clamp(cfg.feedback * lerp(0.22, 0.58, cfg.space), 0.0, 0.58);
    const wet = clamp(cfg.space * 0.54, 0.06, 0.58);
    const dry = 1.0 - 0.16 * wet;
    const outAlpha = clamp(TWO_PI * cfg.cutoffHz * (0.8 + 0.4 * breathMod * cfg.breathAmt) * invSr, 0.02, 0.78);
    const hpAlpha = clamp(TWO_PI * 28.0 * invSr, 0.0005, 0.02);
    const apGain = 0.38;
    const gainOut = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    let rmsAcc = 0.0;
    let peakHold = 0.0;

    for (let i = 0; i < frames; i++) {
      let sumL = 0.0;
      let sumR = 0.0;

      for (let vIdx = 0; vIdx < NUM_VOICES; vIdx++) {
        const [vL, vR] = renderVoiceSample(voices[vIdx], cfg, breathMod);
        sumL += vL;
        sumR += vR;
      }

      const mid = 0.5 * (sumL + sumR);
      const side = 0.5 * (sumL - sumR) * cfg.stereoW;
      const dryL = mid + side;
      const dryR = mid - side;

      const eL = roomL[(roomIdx - tapEarlyL + roomCap) % roomCap] || 0.0;
      const eR = roomR[(roomIdx - tapEarlyR + roomCap) % roomCap] || 0.0;
      const dL = roomL[(roomIdx - tapDeepL + roomCap) % roomCap] || 0.0;
      const dR = roomR[(roomIdx - tapDeepR + roomCap) % roomCap] || 0.0;

      lpEarlyL += 0.036 * (eL - lpEarlyL);
      lpEarlyR += 0.036 * (eR - lpEarlyR);
      lpDeepL += 0.013 * (dL - lpDeepL);
      lpDeepR += 0.013 * (dR - lpDeepR);

      const rawDiffL = lpEarlyL * 0.54 + lpDeepL * 0.46;
      const rawDiffR = lpEarlyR * 0.54 + lpDeepR * 0.46;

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

      roomL[roomIdx] = softSat(dryL * 0.50 + echoR * fb, 0.78);
      roomR[roomIdx] = softSat(dryR * 0.50 + echoL * fb, 0.78);
      roomIdx = (roomIdx + 1) % roomCap;

      const mixL = dryL * dry + echoL * wet;
      const mixR = dryR * dry + echoR * wet;

      lpOutL += outAlpha * (mixL - lpOutL);
      lpOutR += outAlpha * (mixR - lpOutR);
      hpOutL += hpAlpha * (lpOutL - hpOutL);
      hpOutR += hpAlpha * (lpOutR - hpOutR);

      const sOutL = softSat((lpOutL - hpOutL) * gainOut, 0.90);
      const sOutR = softSat((lpOutR - hpOutR) * gainOut, 0.90);
      outL[i] = sOutL;
      outR[i] = sOutR;

      const monoS = 0.5 * (sOutL + sOutR);
      rmsAcc += monoS * monoS;
      const absS = Math.max(Math.abs(sOutL), Math.abs(sOutR));
      if (absS > peakHold) peakHold = absS;
    }

    if (frames > 0) {
      analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
      analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 1);
    }
  };

  proc.connect(out || audioCtx.destination);
  triggerElectronicBurst(liveCfg);

  return {
    update(payload = {}) {
      const params = (payload && (payload.params || payload.nodeParams || payload.values)) || payload || {};
      const now = Number.isFinite(payload.now) ? payload.now : (Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0);

      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.65;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) pendingPulse = true;
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      // CV0 + CVIN: Grundtonhöhe
      const pitchFactor = Math.pow(2, clamp(cv0 * 0.45 + cvin.value * 0.16 + bNo * 0.05, -0.80, 0.80));
      const baseRoot = numParam(params, ['ROOT_HZ', 'BASE_HZ', 'FREQ_HZ', 'PITCH'], 45, 520, 130.81);
      const rootHz = clamp(baseRoot * pitchFactor, 40, 760);

      // CV1 + CVIN Mag + Brain Energy: Tempo / Rate
      const tempoNorm = resolveParam(params, ['TEMPO']);
      const tempoMapped = tempoNorm !== undefined ? (0.35 + normParam(params, ['TEMPO'], 0.55) * 11.5) : null;
      const rateHz = clamp(
        (tempoMapped ?? numParam(params, ['RATE_HZ', 'GRID_HZ', 'TEMPO_HZ', 'FAST_RHYTH'], 0.3, 14, 2.6)) +
          cv1 * 1.4 +
          cvin.mag * 0.9 +
          bEn * 1.2,
        0.2,
        16
      );

      // CV2 + Brain Tension & Novelty: Wavefold, Chaos/Wobble, Breath & Decay
      const foldAmt = clamp(
        normParam(params, ['FOLD_AMT', 'FOLD', 'WAVEFOLD', 'DRIVE', 'TIMBRE'], 0.48) + cv2 * 0.14 + bNo * 0.08,
        0.0,
        1.0
      );
      const chaosVar = clamp(
        normParam(params, ['CHAOS_VAR', 'CHAOS', 'DRIFT_MIX', 'FLORA_VAR', 'PROB'], 0.65) + cv2 * 0.12 + bNo * 0.10,
        0.0,
        1.0
      );
      const breathAmt = clamp(
        normParam(params, ['BREATH', 'BREATHE', 'LFO_AMT', 'EXCITE_AM'], 0.55) + bEn * 0.08,
        0.0,
        1.0
      );
      const cutoffHz = clamp(
        numParam(params, ['CUTOFF_HZ', 'CUTOFF', 'TONE_LP', 'CANOPY_LP', 'FILTER_HZ'], 220, 4500, 2100) *
          (1.0 + cv2 * 0.16 + bEn * 0.10 - bTe * 0.08),
        220,
        4500
      );
      const decayScale = clamp(
        0.35 + normParam(params, ['DECAY', 'DECAY_MS'], 0.45) * 1.65,
        0.35,
        2.2
      );

      // CV3 + Brain Novelty & Tension: 3D-Orbit, Stereo-Breite, Raum & Echo-Feedback
      const orbitAmt = clamp(
        normParam(params, ['ORBIT_3D', 'ORBIT', 'SPATIAL_3D', 'DRIFT_RT'], 0.72) + cv3 * 0.12 + bNo * 0.08,
        0.0,
        1.0
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'WIDTH', 'PAN_W'], 0.88) + cv3 * 0.10,
        0.0,
        1.0
      );
      const space = clamp(
        normParam(params, ['SPACE', 'ROOM_SPACE', 'REVERB'], 0.72) + cv3 * 0.14 + bTe * 0.08,
        0.0,
        1.0
      );
      const feedback = clamp(
        normParam(params, ['ECHO_FB', 'FEEDBACK', 'REVERB_FB'], 0.46) + cv3 * 0.10 + bTe * 0.08,
        0.0,
        1.0
      );
      const level = clamp(
        normParam(params, ['LEVEL', 'GAIN', 'VOL'], 0.72),
        0.0,
        1.0
      );

      liveCfg = {
        rootHz, rateHz, foldAmt, chaosVar, breathAmt, orbitAmt,
        cutoffHz, decayScale, stereoW, space, feedback, level
      };
      void shapeCv({ now, cv0, cv1, cv2, cv3, modAmt });

      void cv1;
    },
    getTelemetry() {
      return {
        engine: 'electronic',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.35 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      if (actionKey === 'PULSE_TRG' || actionKey === 'SPORE_TRG' || actionKey === 'SPLIT_TRG' || actionKey === 'STEP_TRG') {
        pendingPulse = true;
      }
    },
    onGate() {
      pendingPulse = true;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
