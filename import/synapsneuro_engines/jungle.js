import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von jungle.cpp ins 3D-Raum- & Atmosphären-Setup:
// Organische Impulse, Zufallsvariation, feuchter Raumklang & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['rate', 'chirp', 'pitchHz', 'humidity', 'sweepAmt', 'ambientLp', 'echoFb', 'space', 'stereoW', 'level'];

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
      rate: 0.50,
      chirp: 0.55,
      pitchHz: 1100,
      humidity: 0.45,
      sweepAmt: 0.45,
      ambientLp: 680,
      echoFb: 0.38,
      space: 0.50,
      stereoW: 0.80,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.4));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let pulseTimer = 0.0;
  let nextInterval = randRange(0.25, 0.95);
  let chirpPhase = randRange(0, TWO_PI);
  let chirpEnv = 0.0;
  let chirpHz = 1100.0;
  let chirpAz = randSigned() * 0.8;
  let chirpEl = randSigned() * 0.7;
  let ambPhase = randRange(0, TWO_PI);

  let lpL = 0.0;
  let lpR = 0.0;
  let humLpL = 0.0;
  let humLpR = 0.0;

  function triggerPulse(strength = 1.0) {
    const base = clamp(smoother.get('pitchHz'), 250.0, 2800.0);
    chirpEnv = clamp(Math.max(chirpEnv * 0.3, strength * randRange(0.65, 1.15)), 0.2, 1.0);
    chirpHz = clamp(base * randRange(0.65, 1.55), 180.0, 4600.0);
    chirpAz = randRange(-0.95, 0.95);
    chirpEl = randRange(-0.8, 0.8);
    chirpPhase = 0.0;
  }

  triggerPulse(0.75);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const rateNorm = clamp(smoother.get('rate'), 0.0, 1.0);
    const chirpNorm = clamp(smoother.get('chirp'), 0.0, 1.0);
    const pitchHz = clamp(smoother.get('pitchHz'), 250.0, 2800.0);
    const humNorm = clamp(smoother.get('humidity'), 0.0, 1.0);
    const sweepAmt = clamp(smoother.get('sweepAmt'), 0.0, 1.0);
    const ambientLpHz = clamp(smoother.get('ambientLp'), 160.0, 2400.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const rateScale = 0.3 + Math.pow(rateNorm, 1.1) * 2.8;
    pulseTimer += blockSec * rateScale;
    if (pulseTimer >= nextInterval) {
      pulseTimer = 0.0;
      if (rand01() < (0.35 + 0.65 * chirpNorm)) {
        triggerPulse(randRange(0.55, 1.15));
      }
      nextInterval = randRange(0.20, 1.15) / (0.65 + rateNorm * 0.85);
    }

    ambPhase = wrapTwoPi(ambPhase + TWO_PI * (0.04 + 0.14 * humNorm) * blockSec);
    const decay = Math.exp(-blockSec / randRange(0.04, 0.095));
    const lpAlpha = clamp(TWO_PI * (1400.0 + 2600.0 * humNorm) * invSr, 0.02, 0.78);
    const humAlpha = clamp(TWO_PI * clamp(ambientLpHz * (0.6 + 0.8 * humNorm), 120.0, 3200.0) * invSr, 0.005, 0.50);

    const tapL = Math.floor(clamp(sr * (0.045 + 0.18 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.075 + 0.24 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.10 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.62);
    const wet = clamp(0.12 + 0.42 * spaceNorm, 0.0, 0.58);
    const dry = 1.0 - 0.22 * wet;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp(chirpAz * (0.2 + stereoNorm * 0.95), -1.0, 1.0);
    const pan = clamp(0.5 + 0.45 * az, 0.03, 0.97);
    const elev = 1.0 + chirpEl * 0.14 * stereoNorm;
    const gL = Math.cos(pan * Math.PI * 0.5) * elev;
    const gR = Math.sin(pan * Math.PI * 0.5) * (2.0 - elev);
    const itd = Math.round(az * sr * 0.0008);

    for (let i = 0; i < frames; i++) {
      chirpEnv *= decay;
      const instHz = clamp(chirpHz * (1.0 + (1.0 - chirpEnv) * (0.15 + 0.75 * sweepAmt) + randSigned() * 0.01), 120.0, 5200.0);
      chirpPhase = wrapTwoPi(chirpPhase + TWO_PI * instHz * invSr);

      const tone = Math.sin(chirpPhase) * chirpEnv * (0.16 + 0.32 * chirpNorm);
      const mistRaw = randSigned() * (0.02 + 0.08 * humNorm) * (0.6 + 0.4 * Math.sin(ambPhase));
      humLpL += humAlpha * (mistRaw - humLpL);
      humLpR += humAlpha * (-mistRaw * 0.85 - humLpR);

      const idxL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxL] || 0.0) * 0.18;
      const dItdR = (echoR[idxR] || 0.0) * 0.18;

      const sL = (tone + dItdL) * gL + humLpL;
      const sR = (tone + dItdR) * gR + humLpR;

      const dL = echoL[(echoIdx - tapL + echoLen) % echoLen] || 0.0;
      const dR = echoR[(echoIdx - tapR + echoLen) % echoLen] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.46 + dR * fb * 0.8 + dL * fb * 0.2, 0.68);
      echoR[echoIdx] = softClip(sR * 0.46 + dL * fb * 0.8 + dR * fb * 0.2, 0.68);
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
      if (cvin.gate && !lastCvinGate) triggerPulse(clamp(0.85 + cvin.mag * 0.35, 0.4, 1.35));
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt * 0.25 + cvin.mag * 0.12 + (brain.active ? brain.energy * 0.08 : 0), 0, 0.45);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      smoother.setTargets({
        rate: clamp(normParam(params, ['RATE', 'rate'], 0.50) + 0.08 * (shaped.n1 - 0.5) + bEn * 0.25, 0, 1),
        chirp: clamp(normParam(params, ['CHIRP', 'chirp'], 0.55) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25, 0, 1),
        pitchHz: clamp(
          numParam(params, ['PITCH_HZ', 'pitch_hz', 'pitchHz'], 250, 2800, 1100) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.12, -0.35, 0.35)),
          250,
          2800
        ),
        humidity: clamp(normParam(params, ['HUMIDITY', 'humidity'], 0.45) + 0.08 * (shaped.n3 - 0.5) + bTe * 0.25, 0, 1),
        sweepAmt: clamp(normParam(params, ['SWEEP_AMT', 'sweep_amt', 'sweepAmt'], 0.45) + cv2 * 0.12 + bNo * 0.10, 0, 1),
        ambientLp: clamp(numParam(params, ['AMBIENT_LP', 'ambient_lp', 'ambientLp'], 160, 2400, 680) * (1.0 + bTe * 0.20), 160, 2400),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.38) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.50) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.80) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerPulse(randRange(0.80, 1.15));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) triggerPulse(randRange(0.7, 1.1));
    },
    getTelemetry() {
      return {
        engine: 'jungle',
        chirpEnv: Number(clamp(chirpEnv, 0, 1).toFixed(4)),
        chirpHz: Number(chirpHz.toFixed(1)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          chirpHz: Number(chirpHz.toFixed(1)),
        },
        cvOut: Number(clamp(Math.sin(ambPhase) * 0.55 + chirpEnv * 0.45, -1, 1).toFixed(4)),
        gateOut: chirpEnv > 0.5 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'PULSE_TRG' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerPulse(randRange(0.85, 1.2));
      }
    },
    onGate() {
      triggerPulse(randRange(0.8, 1.1));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
