import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von lorenz_rauschen.cpp ins 3D-Raum- & Atmosphären-Setup:
// Lorenz-Attraktor, chaotische Rausch-/Filter-Bewegung, Kick-Impuls & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['chaosSpd', 'noiseAmt', 'filterHz', 'rhoDrift', 'sigmaAmt', 'kickDecay', 'echoFb', 'space', 'stereoW', 'level'];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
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
      chaosSpd: 0.52,
      noiseAmt: 0.62,
      filterHz: 1450,
      rhoDrift: 0.48,
      sigmaAmt: 0.50,
      kickDecay: 0.45,
      echoFb: 0.40,
      space: 0.66,
      stereoW: 0.84,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.55));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let lx = 0.1;
  let ly = 0.0;
  let lz = 0.0;
  let kickEnv = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;

  function kickAttractor(strength = 1.0) {
    const s = clamp(strength * randRange(0.7, 1.3), 0.3, 1.5);
    lx += randSigned() * 1.8 * s;
    ly += randSigned() * 1.8 * s;
    kickEnv = clamp(Math.max(kickEnv * 0.35, s), 0.2, 1.0);
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const spdNorm = clamp(smoother.get('chaosSpd'), 0.0, 1.0);
    const noiseNorm = clamp(smoother.get('noiseAmt'), 0.0, 1.0);
    const filterHz = clamp(smoother.get('filterHz'), 220.0, 4200.0);
    const rhoNorm = clamp(smoother.get('rhoDrift'), 0.0, 1.0);
    const sigmaNorm = clamp(smoother.get('sigmaAmt'), 0.0, 1.0);
    const kickDecNorm = clamp(smoother.get('kickDecay'), 0.0, 1.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const dt = clamp((0.0012 + spdNorm * 0.0065) * (frames / 128.0), 0.0005, 0.014);
    const sigma = 6.0 + sigmaNorm * 12.0;
    const rho = 24.0 + rhoNorm * 10.0;
    const beta = 8.0 / 3.0;

    const dx = sigma * (ly - lx);
    const dy = lx * (rho - lz) - ly;
    const dz = lx * ly - beta * lz;
    lx += dx * dt;
    ly += dy * dt;
    lz += dz * dt;

    if (!Number.isFinite(lx) || !Number.isFinite(ly) || !Number.isFinite(lz) ||
        Math.abs(lx) > 35.0 || Math.abs(ly) > 35.0 || Math.abs(lz) > 60.0) {
      lx = 0.1;
      ly = 0.0;
      lz = 0.0;
    }

    const normX = clamp(0.5 + lx / 36.0, 0.0, 1.0);
    const normY = clamp(0.5 + ly / 36.0, 0.0, 1.0);
    const normZ = clamp(lz / 50.0, 0.0, 1.0);

    const lpAlphaL = clamp(TWO_PI * filterHz * (0.6 + 0.8 * normX) * invSr, 0.015, 0.82);
    const lpAlphaR = clamp(TWO_PI * filterHz * (0.6 + 0.8 * normY) * invSr, 0.015, 0.82);
    const kickDec = Math.exp(-blockSec / (0.025 + 0.14 * kickDecNorm));

    const tapL = Math.floor(clamp(sr * (0.060 + 0.18 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.098 + 0.24 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.12 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.62);
    const wet = clamp(0.16 + 0.40 * spaceNorm, 0.0, 0.58);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.25 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp((normX - 0.5) * 2.0 * (0.25 + 0.75 * stereoNorm), -1.0, 1.0);
    const elev = 1.0 + (normZ - 0.5) * 0.24 * stereoNorm;
    const itd = Math.round(az * sr * 0.0008);

    for (let i = 0; i < frames; i++) {
      kickEnv *= kickDec;

      const nL = randSigned() * (0.28 * noiseNorm + 0.14 * kickEnv) * randRange(0.85, 1.15);
      const nR = randSigned() * (0.28 * noiseNorm + 0.14 * kickEnv) * randRange(0.85, 1.15);

      lpL += lpAlphaL * (nL - lpL);
      lpR += lpAlphaR * (nR - lpR);

      const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxItdL] || 0.0) * 0.15;
      const dItdR = (echoR[idxItdR] || 0.0) * 0.15;

      const rawL = (lpL + dItdL) * elev;
      const rawR = (lpR + dItdR) * (2.0 - elev);

      const sL = rawL * (0.5 + spread * 0.5) + rawR * (0.5 - spread * 0.5);
      const sR = rawR * (0.5 + spread * 0.5) + rawL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.46 + dR * fb * 0.8 + dL * fb * 0.2, 0.68);
      echoR[echoIdx] = softClip(sR * 0.46 + dL * fb * 0.8 + dR * fb * 0.2, 0.68);
      echoIdx = (echoIdx + 1) % echoLen;

      const sOutL = softClip((sL * dry + dL * wet) * outGain, 0.90);
      const sOutR = softClip((sR * dry + dR * wet) * outGain, 0.90);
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
      if (cvin.gate && !lastCvinGate && typeof kickAttractor === 'function') {
        kickAttractor(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.4));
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
        chaosSpd: clamp(normParam(params, ['CHAOS_SPD', 'chaos_spd', 'chaosSpd'], 0.52) + 0.08 * (shaped.n1 - 0.5) + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        noiseAmt: clamp(normParam(params, ['NOISE_AMT', 'noise_amt', 'noiseAmt'], 0.62) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25, 0, 1),
        filterHz: clamp(
          numParam(params, ['FILTER_HZ', 'filter_hz', 'filterHz'], 220, 4200, 1450) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + bTe * 0.25 + cvin.value * 0.10, -0.35, 0.35)),
          220,
          4200
        ),
        rhoDrift: clamp(normParam(params, ['RHO_DRIFT', 'rho_drift', 'rhoDrift'], 0.48) + 0.08 * (shaped.n3 - 0.5) + bTe * 0.25, 0, 1),
        sigmaAmt: clamp(normParam(params, ['SIGMA_AMT', 'sigma_amt', 'sigmaAmt'], 0.50) + cv2 * 0.10 + bTe * 0.12, 0, 1),
        kickDecay: clamp(normParam(params, ['KICK_DECAY', 'kick_decay', 'kickDecay'], 0.45) + bEn * 0.10, 0, 1),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.40) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.66) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.84) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        kickAttractor(randRange(0.80, 1.2));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        kickAttractor(randRange(0.7, 1.2));
      }
    },
    getTelemetry() {
      return {
        engine: 'lorenz_rauschen',
        lx: Number(lx.toFixed(3)),
        ly: Number(ly.toFixed(3)),
        lz: Number(lz.toFixed(3)),
        kickEnv: Number(clamp(kickEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          lz: Number(lz.toFixed(3)),
        },
        cvOut: Number(clamp((lx / 20.0) * 0.7 + kickEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: kickEnv > 0.5 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'KICK_TRG' || k === 'KICK' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        kickAttractor(randRange(0.85, 1.3));
      }
    },
    onGate() {
      kickAttractor(randRange(0.8, 1.2));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
