import { createCvShaper, createParamSmoother } from './cv_util.js';

const SPK_TWO_PI = Math.PI * 2;
const BANDS = 3;
const BAND_MUL = [0.65, 1.00, 1.65];
const PARAM_KEYS = [
  'centerHz', 'spreadRt', 'chaosMod', 'resQ',
  'space', 'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % SPK_TWO_PI;
  if (x < 0) x += SPK_TWO_PI;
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
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  const sr = clamp(audioCtx.sampleRate || 48000, 8000, 192000);
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.025, depth: 0.35, maxLfoHz: 1.5 });

  let rngState = 0x59e3c1a9 >>> 0;
  function randSigned() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return (rngState / 4294967296) * 2.0 - 1.0;
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      centerHz: 880,
      spreadRt: 0.54,
      chaosMod: 0.50,
      resQ: 0.46,
      space: 0.66,
      stereoW: 0.86,
      level: 0.72,
    },
    0.015
  );

  const bandL = new Float32Array(BANDS);
  const bandR = new Float32Array(BANDS);

  let scatterEnv = 0.0;
  let lfoPhase = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;
  let lastRms = 0.0;
  let lastPeak = 0.0;

  const echoLen = Math.max(8192, Math.floor(sr * 0.25));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerScatter() {
    scatterEnv = 1.0;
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

    const centerHz = clamp(smoother.get('centerHz'), 160.0, 2600.0);
    const spreadNorm = clamp(smoother.get('spreadRt'), 0.0, 1.0);
    const chaosNorm = clamp(smoother.get('chaosMod'), 0.0, 1.0);
    const resNorm = clamp(smoother.get('resQ'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    lfoPhase = wrapTwoPi(lfoPhase + SPK_TWO_PI * (0.08 + spreadNorm * 1.2) * blockSec);

    const alphaL = new Float32Array(BANDS);
    const alphaR = new Float32Array(BANDS);
    for (let b = 0; b < BANDS; b++) {
      const modL = 1.0 + Math.sin(lfoPhase + b * 1.9) * (0.20 + 0.35 * chaosNorm);
      const modR = 1.0 + Math.cos(lfoPhase + b * 2.3) * (0.20 + 0.35 * chaosNorm);
      const hzL = clamp(centerHz * BAND_MUL[b] * modL, 80.0, 5200.0);
      const hzR = clamp(centerHz * BAND_MUL[b] * modR, 80.0, 5200.0);
      alphaL[b] = clamp(SPK_TWO_PI * hzL * invSr * (1.0 - 0.55 * resNorm), 0.01, 0.78);
      alphaR[b] = clamp(SPK_TWO_PI * hzR * invSr * (1.0 - 0.55 * resNorm), 0.01, 0.78);
    }

    const scatDec = Math.exp(-1.0 / Math.max(0.08 * sr, 1.0));
    const tapL = Math.floor(clamp(sr * (0.060 + 0.080 * spaceNorm), 24.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.098 + 0.090 * spaceNorm), 24.0, echoLen - 16));
    const fb = clamp(0.18 + 0.34 * spaceNorm, 0.0, 0.50);
    const wet = clamp(0.16 + 0.36 * spaceNorm, 0.0, 0.50);
    const dry = 1.0 - 0.25 * wet;
    const width = 0.25 + 0.45 * stereoNorm;

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      scatterEnv *= scatDec;
      if (Math.abs(scatterEnv) < 1e-12) scatterEnv = 0.0;
      const rawNoise = randSigned() * (0.34 + 0.22 * scatterEnv);

      let sumL = 0.0;
      let sumR = 0.0;
      for (let b = 0; b < BANDS; b++) {
        bandL[b] += alphaL[b] * (rawNoise - bandL[b]);
        bandR[b] += alphaR[b] * (rawNoise - bandR[b]);
        const weight = b === 1 ? 0.42 : 0.32;
        sumL += bandL[b] * weight;
        sumR += bandR[b] * weight;
      }

      const sL = sumL * (0.5 + width * 0.5) + sumR * (0.5 - width * 0.5);
      const sR = sumR * (0.5 + width * 0.5) + sumL * (0.5 - width * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = softClip(sL * 0.45 + dR * fb, 0.65);
      echoR[echoIdx] = softClip(sR * 0.45 + dL * fb, 0.65);
      echoIdx = (echoIdx + 1) % echoLen;

      const yL = softClip((sL * dry + dL * wet) * outGain, 0.90);
      const yR = softClip((sR * dry + dR * wet) * outGain, 0.90);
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
      if (cvin.gate && !lastCvinGate && typeof triggerScatter === 'function') triggerScatter();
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
      const centerHz = numParam(params, ['CENTER_HZ', 'center_hz', 'centerHz'], 160, 2600, 880);
      const spreadRt = normParam(params, ['SPREAD_RT', 'spread_rt', 'spreadRt'], 0.54);
      const chaosMod = normParam(params, ['CHAOS_MOD', 'chaos_mod', 'chaosMod'], 0.50);
      const resQ = normParam(params, ['RES_Q', 'res_q', 'resQ'], 0.46);
      const space = normParam(params, ['SPACE', 'space'], 0.66);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        centerHz: clamp(centerHz * Math.pow(2, shaped.c0 * 0.75 + cvin.value * 0.12), 160, 2600),
        spreadRt: clamp(spreadRt + 0.25 * shaped.c1 + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        chaosMod: clamp(chaosMod + 0.25 * (shaped.n1 - 0.5) + bNo * 0.25, 0, 1),
        resQ: clamp(resQ + 0.25 * shaped.c2 + bTe * 0.25, 0, 1),
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + 0.20 * (shaped.n2 - 0.5) + bNo * 0.15, 0, 1),
        level,
      });

            const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerScatter();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerScatter();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const lfoWave = clamp(0.5 + 0.5 * Math.sin(lfoPhase), 0.0, 1.0);
      return {
        engine: 'spektral_streuung',
        lfoNorm: Number(lfoWave.toFixed(4)),
        scatterEnv: Number(clamp(scatterEnv, 0, 1).toFixed(4)),
        band1L: Number(clamp(bandL[1], -1, 1).toFixed(4)),
        band1R: Number(clamp(bandR[1], -1, 1).toFixed(4)),
        cvOut: Number(clamp(lfoWave * 1.4 - 0.4 + scatterEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: scatterEnv > 0.25 ? 1 : 0,
          analysis: {
            rms: Number(lastRms.toFixed(4)),
            peak: Number(lastPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'SCAT_TRG' || actionKey === 'SCAT' || actionKey === 'TRIG') {
        triggerScatter();
      }
    },
    onGate() {
      triggerScatter();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
