import { createCvShaper, createParamSmoother } from './cv_util.js';

const TEC_TWO_PI = Math.PI * 2;
const PARAM_KEYS = [
  'driftRt', 'plateHz', 'magmaBl', 'screeLp',
  'space', 'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TEC_TWO_PI;
  if (x < 0) x += TEC_TWO_PI;
  return x;
}

function softClip(x, lim) {
  if (!Number.isFinite(x)) return 0;
  const ceiling = Math.max(lim, 0.05);
  const ax = Math.abs(x);
  const knee = ceiling * 0.75;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = ceiling - knee;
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
  const sr = clamp(audioCtx.sampleRate || 48000, 8000, 192000);
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.025, depth: 0.35, maxLfoHz: 1.5 });

  let rngState = 0x54656331 >>> 0;
  function rand01() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return rngState / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      driftRt: 0.45,
      plateHz: 38,
      magmaBl: 0.50,
      screeLp: 420,
      space: 0.62,
      stereoW: 0.75,
      level: 0.72,
    },
    0.015
  );

  let stress = 0.25;
  let quakeEnv = 0.0;
  let platePhase = 0.0;
  let magmaPhase = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;

  const echoLen = Math.max(8192, Math.floor(sr * 0.25));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerQuake() {
    quakeEnv = 1.0;
    stress = 0.05;
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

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

    const driftNorm = clamp(smoother.get('driftRt'), 0.0, 1.0);
    const plateHz = clamp(smoother.get('plateHz'), 26.0, 90.0);
    const magmaNorm = clamp(smoother.get('magmaBl'), 0.0, 1.0);
    const screeHz = clamp(smoother.get('screeLp'), 120.0, 1400.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    stress = clamp(stress + (0.04 + driftNorm * 0.28) * blockSec, 0.0, 1.2);
    if (stress >= 1.0) {
      triggerQuake();
    }

    const plateInc = TEC_TWO_PI * plateHz * invSr;
    const magmaInc = TEC_TWO_PI * (3.0 + magmaNorm * 12.0) * invSr;
    const quakeDecay = Math.exp(-1.0 / Math.max(0.55 * sr, 1.0));
    const lpAlpha = clamp(TEC_TWO_PI * screeHz * invSr, 0.01, 0.65);

    const tapL = Math.floor(clamp(sr * (0.070 + 0.080 * spaceNorm), 32.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.105 + 0.090 * spaceNorm), 32.0, echoLen - 16));
    const fb = clamp(0.18 + 0.34 * spaceNorm, 0.0, 0.50);
    const wet = clamp(0.14 + 0.36 * spaceNorm, 0.0, 0.50);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.2 + 0.45 * stereoNorm;

    platePhase = wrapTwoPi(platePhase);
    magmaPhase = wrapTwoPi(magmaPhase);

        let rmsAcc = 0.0;
    let peakHold = 0.0;

    for (let i = 0; i < frames; i++) {
      quakeEnv *= quakeDecay;
      if (Math.abs(quakeEnv) < 1e-12) quakeEnv = 0.0;

      magmaPhase += magmaInc;
      if (magmaPhase >= TEC_TWO_PI) magmaPhase -= TEC_TWO_PI;
      const bubble = 0.5 + 0.5 * Math.sin(magmaPhase);

      const slip = (stress > 0.75 && rand01() < 0.015) ? 0.18 : 0.0;
      platePhase += plateInc + slip;
      if (platePhase >= TEC_TWO_PI) platePhase -= TEC_TWO_PI;

      const drone = Math.sin(platePhase) * (0.24 + 0.16 * stress);
      const magma = Math.sin(platePhase * 0.5 + bubble * 2.2) * bubble * 0.22 * magmaNorm;
      const scree = randSigned() * quakeEnv * 0.32;

      const sL = drone * (0.5 - spread * 0.5) + magma * 0.5 + scree * (0.5 - spread);
      const sR = drone * (0.5 + spread * 0.5) + magma * 0.5 + scree * (0.5 + spread);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = softClip(sL * 0.45 + dR * fb, 0.65);
      echoR[echoIdx] = softClip(sR * 0.45 + dL * fb, 0.65);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * ((sL * dry + dL * wet) - lpL);
      lpR += lpAlpha * ((sR * dry + dR * wet) - lpR);

      const _yL = softClip(lpL * (levelNorm <= 0.01 ? 0.0 : Math.pow(levelNorm, 0.72) * 1.65), 0.90);
      const _yR = softClip(lpR * (levelNorm <= 0.01 ? 0.0 : Math.pow(levelNorm, 0.72) * 1.65), 0.90);
      outL[i] = _yL;
      outR[i] = _yR;
      const _m = 0.5 * (_yL + _yR);
      rmsAcc += _m * _m;
      const _pk = Math.max(Math.abs(_yL), Math.abs(_yR));
      if (_pk > peakHold) peakHold = _pk;
    }

    if (frames > 0) {
      analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
      analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
    }
  };

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate && typeof triggerQuake === 'function') triggerQuake();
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
      const driftRt = normParam(params, ['DRIFT_RT', 'drift_rt', 'driftRt'], 0.45);
      const plateHz = numParam(params, ['PLATE_HZ', 'plate_hz', 'plateHz'], 26, 90, 38);
      const magmaBl = normParam(params, ['MAGMA_BL', 'magma_bl', 'magmaBl'], 0.50);
      const screeLp = numParam(params, ['SCREE_LP', 'scree_lp', 'screeLp'], 120, 1400, 420);
      const space = normParam(params, ['SPACE', 'space'], 0.62);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        driftRt: clamp(driftRt + 0.25 * shaped.c0 + bEn * 0.25, 0, 1),
        plateHz: clamp(plateHz * Math.pow(2, shaped.c1 * 0.5 + cvin.value * 0.12), 26, 90),
        magmaBl: clamp(magmaBl + 0.25 * (shaped.n1 - 0.5) + bTe * 0.30 + cvin.mag * 0.10, 0, 1),
        screeLp: clamp(screeLp * Math.pow(2, shaped.c2 * 0.75 + bTe * 0.25), 120, 1400),
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + 0.20 * (shaped.n2 - 0.5) + bNo * 0.15, 0, 1),
        level,
      });

            const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerQuake();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerQuake();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      return {
        engine: 'tectonic',
        stress: Number(clamp(stress, 0, 1).toFixed(4)),
        quakeEnv: Number(clamp(quakeEnv, 0, 1).toFixed(4)),
        plateHz: Number(smoother.get('plateHz').toFixed(1)),
        cvOut: Number(clamp(stress * 1.4 - 0.4 + quakeEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: quakeEnv > 0.25 ? 1 : 0,
          analysis: {
            rms: Number(analysisRms.toFixed(4)),
            peak: Number(analysisPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'QUAKE_TRG' || actionKey === 'QUAKE' || actionKey === 'TRIG') {
        triggerQuake();
      }
    },
    onGate() {
      triggerQuake();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
