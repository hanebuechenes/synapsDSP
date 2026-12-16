import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von mandel_orbit.cpp ins 3D-Raum- & Atmosphären-Setup:
// Komplexe Orbit-Trajektorien, Oberton-Schimmer, Escape-Funken & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['baseHz', 'orbitSpd', 'cSpace', 'fractHarm', 'escapeDec', 'lpCutoff', 'echoFb', 'space', 'stereoW', 'level'];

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

function rand01() {
  return Math.random();
}

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function randRange(lo, hi) {
  return lo + Math.random() * (hi - lo);
}

function softClip(x, lim = 0.75) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 0.72;
  if (a <= k) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = a - k;
  const span = lim - k;
  return sign * (k + span * (over / (over + span)));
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
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.03, depth: 0.30, maxLfoHz: 1.5 });

  let lastCvinGate = false;
  let lastGateHigh = false;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const smoother = createParamSmoother(
    {
      baseHz: 130,
      orbitSpd: 0.52,
      cSpace: 0.62,
      fractHarm: 0.68,
      escapeDec: 0.45,
      lpCutoff: 2200,
      echoFb: 0.44,
      space: 0.72,
      stereoW: 0.86,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.65));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let zx = 0.12;
  let zy = 0.06;
  let cx = -0.74;
  let cy = 0.18;

  let phL = randRange(0, TWO_PI);
  let phR = randRange(0, TWO_PI);
  let harmPhL = randRange(0, TWO_PI);
  let harmPhR = randRange(0, TWO_PI);
  let slowPhaseA = randRange(0, TWO_PI);
  let slowPhaseB = randRange(0, TWO_PI);

  let escapeEnv = 0.0;
  let sparkAz = randSigned() * 0.85;
  let sparkEl = randSigned() * 0.75;
  let lpL = 0.0;
  let lpR = 0.0;

  function stepOrbitSeed(strength = 1.0) {
    cx = -0.82 + 0.75 * rand01() + 0.18 * randSigned();
    cy = -0.45 + 0.90 * rand01() + 0.15 * randSigned();
    zx = cx * 0.45 + randSigned() * 0.12;
    zy = cy * 0.45 + randSigned() * 0.12;
    escapeEnv = clamp(Math.max(escapeEnv * 0.35, strength * randRange(0.75, 1.25)), 0.25, 1.0);
    sparkAz = randRange(-0.95, 0.95);
    sparkEl = randRange(-0.85, 0.85);
  }

  stepOrbitSeed(0.75);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const baseHz = clamp(smoother.get('baseHz'), 65.0, 440.0);
    const spdNorm = clamp(smoother.get('orbitSpd'), 0.0, 1.0);
    const cSpaceNorm = clamp(smoother.get('cSpace'), 0.0, 1.0);
    const harmNorm = clamp(smoother.get('fractHarm'), 0.0, 1.0);
    const escapeDecNorm = clamp(smoother.get('escapeDec'), 0.0, 1.0);
    const lpCutoffHz = clamp(smoother.get('lpCutoff'), 350.0, 4600.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    slowPhaseA = wrapTwoPi(slowPhaseA + TWO_PI * (0.010 + 0.065 * cSpaceNorm + randSigned() * 0.004) * blockSec);
    slowPhaseB = wrapTwoPi(slowPhaseB + TWO_PI * (0.0045 + 0.038 * spdNorm + randSigned() * 0.004) * blockSec);
    const slowA = Math.sin(slowPhaseA);
    const slowB = Math.sin(slowPhaseB);

    cx = -0.80 + cSpaceNorm * 0.95 + 0.22 * slowA;
    cy = -0.35 + cSpaceNorm * 0.75 + 0.22 * slowB;

    const steps = 1 + Math.floor(spdNorm * 3.0);
    let mag2 = zx * zx + zy * zy;
    for (let s = 0; s < steps; s++) {
      let nx = zx * zx - zy * zy + cx;
      let ny = 2.0 * zx * zy + cy;
      mag2 = nx * nx + ny * ny;
      if (!Number.isFinite(mag2) || mag2 > 3.6) {
        nx = cx * 0.45 + randSigned() * 0.08;
        ny = cy * 0.45 + randSigned() * 0.08;
        mag2 = nx * nx + ny * ny;
        escapeEnv = Math.max(escapeEnv, 0.85);
        sparkAz = randRange(-0.95, 0.95);
        sparkEl = randRange(-0.85, 0.85);
      }
      zx = clamp(nx, -2.5, 2.5);
      zy = clamp(ny, -2.5, 2.5);
    }

    const radNorm = clamp(Math.sqrt(Math.max(mag2, 0.0)) * 0.55, 0.0, 1.0);
    const freqL = clamp(baseHz * (1.0 + zx * 0.42 + 0.04 * slowA), 40.0, 2200.0);
    const freqR = clamp(baseHz * (1.0 + zy * 0.42 - 0.04 * slowB), 40.0, 2200.0);

    const incL = TWO_PI * freqL * invSr;
    const incR = TWO_PI * freqR * invSr;
    const harmIncL = TWO_PI * clamp(freqL * (1.5 + 1.25 * radNorm), 80.0, 4400.0) * invSr;
    const harmIncR = TWO_PI * clamp(freqR * (2.0 + 1.50 * (1.0 - radNorm)), 80.0, 4400.0) * invSr;

    const escDecay = Math.exp(-blockSec / (0.05 + 0.32 * escapeDecNorm));
    const lpAlpha = clamp(TWO_PI * clamp(lpCutoffHz * (0.55 + 0.75 * radNorm), 220.0, 5600.0) * invSr, 0.015, 0.82);

    const tapL = Math.floor(clamp(sr * (0.13 + 0.22 * spaceNorm + 0.03 * slowA), 64, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.21 + 0.28 * spaceNorm - 0.03 * slowB), 64, echoLen - 32));
    const fb = clamp(0.14 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.64);
    const wet = clamp(0.22 + 0.42 * spaceNorm, 0.0, 0.62);
    const dry = 1.0 - 0.30 * wet;
    const spread = 0.25 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp(sparkAz * (0.25 + 0.75 * stereoNorm), -1.0, 1.0);
    const elev = 1.0 + sparkEl * 0.14 * stereoNorm;
    const itd = Math.round(az * sr * 0.0008);

    for (let i = 0; i < frames; i++) {
      phL = wrapTwoPi(phL + incL);
      phR = wrapTwoPi(phR + incR);
      harmPhL = wrapTwoPi(harmPhL + harmIncL);
      harmPhR = wrapTwoPi(harmPhR + harmIncR);
      escapeEnv *= escDecay;

      const bodyL = Math.sin(phL) * 0.16 + Math.sin(phL * 2.0) * (0.10 * harmNorm);
      const bodyR = Math.sin(phR) * 0.16 + Math.sin(phR * 2.0) * (0.10 * harmNorm);

      const orbitShimmL = Math.sin(harmPhL) * (0.06 + 0.14 * harmNorm) * (0.4 + 0.6 * radNorm);
      const orbitShimmR = Math.sin(harmPhR) * (0.06 + 0.14 * harmNorm) * (0.4 + 0.6 * (1.0 - radNorm));

      const spark = rand01() < (0.0003 + 0.0025 * escapeEnv * harmNorm)
        ? randSigned() * 0.14 * escapeEnv * randRange(0.75, 1.25)
        : 0.0;

      const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxItdL] || 0.0) * 0.14;
      const dItdR = (echoR[idxItdR] || 0.0) * 0.14;

      const rawL = (bodyL + orbitShimmL + spark + dItdL) * elev;
      const rawR = (bodyR + orbitShimmR - spark * 0.7 + dItdR) * (2.0 - elev);

      const sL = rawL * (0.5 + spread * 0.5) + rawR * (0.5 - spread * 0.5);
      const sR = rawR * (0.5 + spread * 0.5) + rawL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.55 + dR * fb * 0.8 + dL * fb * 0.2, 0.66);
      echoR[echoIdx] = softClip(sR * 0.55 + dL * fb * 0.8 + dR * fb * 0.2, 0.66);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * (sL * dry + dL * wet - lpL);
      lpR += lpAlpha * (sR * dry + dR * wet - lpR);

      const sOutL = softClip(lpL * outGain, 0.90);
      const sOutR = softClip(lpR * outGain, 0.90);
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
      rmsAcc = 0.0;
      peakHold *= 0.85;
    }
  };

  proc.connect(out);

  return {
    update(payload = {}) {
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate && typeof stepOrbitSeed === 'function') {
        stepOrbitSeed(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
      }
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp((modAmt + cvin.mag * 0.15 + (brain.active ? brain.energy * 0.10 : 0)) * 0.25, 0, 0.35);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      smoother.setTargets({
        baseHz: clamp(
          numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 65, 440, 130) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.12, -0.35, 0.35)),
          65,
          440
        ),
        orbitSpd: clamp(normParam(params, ['ORBIT_SPD', 'orbit_spd', 'orbitSpd'], 0.52) + 0.08 * (shaped.n1 - 0.5) + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        cSpace: clamp(normParam(params, ['C_SPACE', 'c_space', 'cSpace'], 0.62) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25, 0, 1),
        fractHarm: clamp(normParam(params, ['FRACT_HARM', 'fract_harm', 'fractHarm'], 0.68) + 0.08 * (shaped.n3 - 0.5) + bTe * 0.25, 0, 1),
        escapeDec: clamp(normParam(params, ['ESCAPE_DEC', 'escape_dec', 'escapeDec'], 0.45) + cv2 * 0.10 + bTe * 0.10, 0, 1),
        lpCutoff: clamp(numParam(params, ['LP_CUTOFF', 'lp_cutoff', 'lpCutoff'], 350, 4600, 2200) * (1.0 + bEn * 0.20), 350, 4600),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.44) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.72) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        stepOrbitSeed(randRange(0.80, 1.2));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        stepOrbitSeed(randRange(0.75, 1.15));
      }
    },
    getTelemetry() {
      return {
        engine: 'mandel_orbit',
        zx: Number(zx.toFixed(4)),
        zy: Number(zy.toFixed(4)),
        escapeEnv: Number(clamp(escapeEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          escapeEnv: Number(clamp(escapeEnv, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(zx * 0.55 + escapeEnv * 0.45, -1, 1).toFixed(4)),
        gateOut: escapeEnv > 0.5 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'ORBIT_TRG' || k === 'ORBIT' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        stepOrbitSeed(randRange(0.85, 1.25));
      }
    },
    onGate() {
      stepOrbitSeed(randRange(0.8, 1.15));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
