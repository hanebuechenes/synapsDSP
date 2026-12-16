import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von magma.cpp ins 3D-Raum- & Atmosphären-Setup:
// Zähe Lava-Faltung, Funken-/Knistern-Impulse, Plasma-Überschläge, Eruption & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['lavaSpd', 'crackle', 'plasma', 'heatLp', 'plasmaHz', 'eruptDec', 'echoFb', 'space', 'stereoW', 'level'];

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
      lavaSpd: 0.42,
      crackle: 0.55,
      plasma: 0.40,
      heatLp: 950,
      plasmaHz: 880,
      eruptDec: 0.45,
      echoFb: 0.36,
      space: 0.52,
      stereoW: 0.75,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.5));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let lavaPhase = randRange(0, TWO_PI);
  let plasmaPhase = randRange(0, TWO_PI);
  let slowPhase = randRange(0, TWO_PI);
  let crackleEnv = 0.0;
  let eruptEnv = 0.0;
  let sparkAz = randSigned() * 0.85;
  let plasmaEl = randSigned() * 0.75;

  let lpL = 0.0;
  let lpR = 0.0;

  function triggerEruption(strength = 1.0) {
    const s = clamp(strength * randRange(0.7, 1.25), 0.3, 1.35);
    eruptEnv = clamp(Math.max(eruptEnv * 0.35, s), 0.25, 1.0);
    crackleEnv = clamp(Math.max(crackleEnv * 0.35, s), 0.25, 1.0);
    sparkAz = randRange(-0.95, 0.95);
    plasmaEl = randRange(-0.85, 0.85);
  }

  triggerEruption(0.7);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const lavaNorm = clamp(smoother.get('lavaSpd'), 0.0, 1.0);
    const crackNorm = clamp(smoother.get('crackle'), 0.0, 1.0);
    const plasmaNorm = clamp(smoother.get('plasma'), 0.0, 1.0);
    const heatHz = clamp(smoother.get('heatLp'), 160.0, 3200.0);
    const plasmaHz = clamp(smoother.get('plasmaHz'), 240.0, 3600.0);
    const eruptDecNorm = clamp(smoother.get('eruptDec'), 0.0, 1.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    slowPhase = wrapTwoPi(slowPhase + TWO_PI * (0.015 + 0.06 * lavaNorm + randSigned() * 0.005) * blockSec);
    const slowDrift = Math.sin(slowPhase);

    if (rand01() < (1.5 + crackNorm * 28.0) * blockSec) {
      crackleEnv = clamp(0.45 + 0.55 * rand01(), 0.15, 1.0);
      if (rand01() < 0.35) {
        sparkAz = randRange(-0.95, 0.95);
      }
    }

    const lavaInc = TWO_PI * (42.0 + lavaNorm * 65.0 + slowDrift * 6.0) * invSr;
    const plasmaInc = TWO_PI * (plasmaHz + eruptEnv * 1600.0 + randSigned() * 40.0) * invSr;
    const crackDecay = Math.exp(-blockSec / 0.005);
    const eruptDecay = Math.exp(-blockSec / (0.10 + 0.45 * eruptDecNorm));
    const lpAlpha = clamp(TWO_PI * (heatHz * (0.7 + 0.6 * eruptEnv)) * invSr, 0.02, 0.80);

    const tapL = Math.floor(clamp(sr * (0.045 + 0.16 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.075 + 0.22 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.10 + 0.20 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.60);
    const wet = clamp(0.10 + 0.38 * spaceNorm, 0.0, 0.54);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.25 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp(sparkAz * (0.25 + 0.75 * stereoNorm), -1.0, 1.0);
    const elev = 1.0 + plasmaEl * 0.14 * stereoNorm;
    const itd = Math.round(az * sr * 0.00075);

    for (let i = 0; i < frames; i++) {
      eruptEnv *= eruptDecay;
      crackleEnv *= crackDecay;

      lavaPhase = wrapTwoPi(lavaPhase + lavaInc * (0.85 + 0.3 * eruptEnv));
      plasmaPhase = wrapTwoPi(plasmaPhase + plasmaInc);

      const rawLava = Math.sin(lavaPhase) * (1.4 + lavaNorm * 2.2);
      const lava = softClip(rawLava, 0.65) * 0.28;

      const spark = randSigned() * crackleEnv * 0.26 * crackNorm * randRange(0.75, 1.2);
      const arcGate = rand01() < (0.02 + plasmaNorm * 0.08) ? 1.0 : 0.25;
      const plasma = Math.sin(plasmaPhase) * arcGate * eruptEnv * 0.20 * plasmaNorm;

      const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxItdL] || 0.0) * 0.14;
      const dItdR = (echoR[idxItdR] || 0.0) * 0.14;

      const sL = (lava + spark * (0.5 - spread) + plasma * (0.5 + spread) + dItdL) * elev;
      const sR = (lava + spark * (0.5 + spread) + plasma * (0.5 - spread) + dItdR) * (2.0 - elev);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.46 + dR * fb * 0.8 + dL * fb * 0.2, 0.66);
      echoR[echoIdx] = softClip(sR * 0.46 + dL * fb * 0.8 + dR * fb * 0.2, 0.66);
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
      if (cvin.gate && !lastCvinGate && typeof triggerEruption === 'function') {
        triggerEruption(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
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
        lavaSpd: clamp(normParam(params, ['LAVA_SPD', 'lava_spd', 'lavaSpd'], 0.42) + 0.08 * (shaped.n1 - 0.5) + bEn * 0.25, 0, 1),
        crackle: clamp(normParam(params, ['CRACKLE', 'crackle'], 0.55) + 0.08 * (shaped.n2 - 0.5) + bTe * 0.30 + cvin.mag * 0.12, 0, 1),
        plasma: clamp(normParam(params, ['PLASMA', 'plasma'], 0.40) + 0.08 * (shaped.n3 - 0.5) + bNo * 0.25, 0, 1),
        heatLp: clamp(
          numParam(params, ['HEAT_LP', 'heat_lp', 'heatLp'], 160, 3200, 950) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + bTe * 0.25 + cvin.value * 0.10, -0.35, 0.35)),
          160,
          3200
        ),
        plasmaHz: clamp(numParam(params, ['PLASMA_HZ', 'plasma_hz', 'plasmaHz'], 240, 3600, 880) * (1.0 + bNo * 0.20), 240, 3600),
        eruptDec: clamp(normParam(params, ['ERUPT_DEC', 'erupt_dec', 'eruptDec'], 0.45) + cv2 * 0.10 + bEn * 0.10, 0, 1),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.36) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.52) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerEruption(randRange(0.80, 1.2));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        triggerEruption(randRange(0.7, 1.15));
      }
    },
    getTelemetry() {
      return {
        engine: 'magma',
        eruptEnv: Number(clamp(eruptEnv, 0, 1).toFixed(4)),
        crackleEnv: Number(clamp(crackleEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          eruptEnv: Number(clamp(eruptEnv, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(lavaPhase) * 0.55 + eruptEnv * 0.45, -1, 1).toFixed(4)),
        gateOut: (eruptEnv > 0.5 || crackleEnv > 0.65) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'ERUPT' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerEruption(randRange(0.85, 1.25));
      }
    },
    onGate() {
      triggerEruption(randRange(0.8, 1.15));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
