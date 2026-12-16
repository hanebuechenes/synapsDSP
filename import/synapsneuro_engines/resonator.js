import { createCvShaper, createParamSmoother } from './cv_util.js';

const RES_TWO_PI = Math.PI * 2;
const MODE_COUNT = 3;
const MODE_RATIOS = [1.000, 1.593, 2.136];
const PARAM_KEYS = [
  'pitchHz', 'bright', 'ringSec', 'detune',
  'space', 'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % RES_TWO_PI;
  if (x < 0) x += RES_TWO_PI;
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

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      pitchHz: 196,
      bright: 0.55,
      ringSec: 0.62,
      detune: 0.35,
      space: 0.60,
      stereoW: 0.80,
      level: 0.72,
    },
    0.015
  );

  const phases = new Float32Array(MODE_COUNT);
  const envs = new Float32Array(MODE_COUNT);

  let lpL = 0.0;
  let lpR = 0.0;
  let lastAvgEnergy = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;
  let lastRms = 0.0;
  let lastPeak = 0.0;

  const echoLen = Math.max(8192, Math.floor(sr * 0.25));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function pluckModes(brightOverride) {
    const brightNorm = Number.isFinite(brightOverride)
      ? clamp(brightOverride, 0, 1)
      : clamp(smoother.get('bright'), 0, 1);
    for (let m = 0; m < MODE_COUNT; m++) {
      const w = m === 0 ? 1.0 : ((0.25 + 0.75 * brightNorm) / m);
      envs[m] = Math.max(envs[m], clamp(w, 0.0, 1.0));
    }
  }

  // Initialer Anriss wie in setup()
  pluckModes(0.55);

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, frames * invSr, 0.015);
    }

    const pitchHz = clamp(smoother.get('pitchHz'), 75.0, 520.0);
    const brightNorm = clamp(smoother.get('bright'), 0.0, 1.0);
    const ringNorm = clamp(smoother.get('ringSec'), 0.0, 1.0);
    const detNorm = clamp(smoother.get('detune'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const baseDecaySec = 0.25 + ringNorm * 2.8;
    const inc = new Float32Array(MODE_COUNT);
    const dec = new Float32Array(MODE_COUNT);

    for (let m = 0; m < MODE_COUNT; m++) {
      const detMul = 1.0 + (m - 1.0) * 0.006 * detNorm;
      const hz = clamp(pitchHz * MODE_RATIOS[m] * detMul, 35.0, 5200.0);
      inc[m] = RES_TWO_PI * hz * invSr;
      dec[m] = Math.exp(-1.0 / Math.max((baseDecaySec / (1.0 + m * 0.7)) * sr, 1.0));
      phases[m] = wrapTwoPi(phases[m]);
    }

    const lpAlpha = clamp(RES_TWO_PI * (1600.0 + 2800.0 * brightNorm) * invSr, 0.02, 0.80);
    const tapL = Math.floor(clamp(sr * (0.055 + 0.065 * spaceNorm), 24.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.085 + 0.075 * spaceNorm), 24.0, echoLen - 16));
    const fb = clamp(0.18 + 0.34 * spaceNorm, 0.0, 0.50);
    const wet = clamp(0.12 + 0.36 * spaceNorm, 0.0, 0.50);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.2 + 0.45 * stereoNorm;

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let avgE = 0.0;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      let sL = 0.0;
      let sR = 0.0;
      for (let m = 0; m < MODE_COUNT; m++) {
        envs[m] *= dec[m];
        if (envs[m] < 1e-12) envs[m] = 0.0;
        phases[m] += inc[m];
        if (phases[m] >= RES_TWO_PI) phases[m] -= RES_TWO_PI;
        const tone = Math.sin(phases[m]) * envs[m] * 0.24;
        const pan = 0.5 + (m - 1.0) * spread;
        sL += tone * (1.0 - pan);
        sR += tone * pan;
        avgE += envs[m];
      }

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = softClip(sL * 0.45 + dR * fb, 0.65);
      echoR[echoIdx] = softClip(sR * 0.45 + dL * fb, 0.65);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * ((sL * dry + dL * wet) - lpL);
      lpR += lpAlpha * ((sR * dry + dR * wet) - lpR);

      const yL = softClip(lpL * outGain, 0.90);
      const yR = softClip(lpR * outGain, 0.90);
      outL[i] = yL;
      outR[i] = yR;

      const mono = 0.5 * (yL + yR);
      sumSq += mono * mono;
      const absMax = Math.max(Math.abs(yL), Math.abs(yR));
      if (absMax > peakVal) peakVal = absMax;
    }

    lastAvgEnergy = clamp(avgE / Math.max(frames * MODE_COUNT, 1), 0.0, 1.0);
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
      if (cvin.gate && !lastCvinGate && typeof pluckModes === 'function') pluckModes();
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
      const pitchHz = numParam(params, ['PITCH_HZ', 'pitch_hz', 'pitchHz'], 75, 520, 196);
      const bright = normParam(params, ['BRIGHT', 'bright'], 0.55);
      const ringSec = normParam(params, ['RING_SEC', 'ring_sec', 'ringSec'], 0.62);
      const detune = normParam(params, ['DETUNE', 'detune'], 0.35);
      const space = normParam(params, ['SPACE', 'space'], 0.60);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.80);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        pitchHz: clamp(pitchHz * Math.pow(2, shaped.c0 * 0.5 + cvin.value * 0.12), 75, 520),
        bright: clamp(bright + 0.25 * shaped.c1 + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        ringSec: clamp(ringSec + 0.25 * (shaped.n1 - 0.5) + bTe * 0.25, 0, 1),
        detune: clamp(detune + 0.25 * shaped.c2 + bNo * 0.25, 0, 1),
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + 0.20 * (shaped.n2 - 0.5) + bNo * 0.15, 0, 1),
        level,
      });

            const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        pluckModes();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        pluckModes();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      return {
        engine: 'resonator',
        mode0Env: Number(clamp(envs[0], 0, 1).toFixed(4)),
        mode1Env: Number(clamp(envs[1], 0, 1).toFixed(4)),
        mode2Env: Number(clamp(envs[2], 0, 1).toFixed(4)),
        avgEnergy: Number(lastAvgEnergy.toFixed(4)),
        cvOut: Number(clamp(lastAvgEnergy * 1.6 - 0.5, -1, 1).toFixed(4)),
        gateOut: lastAvgEnergy > 0.22 ? 1 : 0,
          analysis: {
            rms: Number(lastRms.toFixed(4)),
            peak: Number(lastPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'PLUCK' || actionKey === 'TRIG') {
        pluckModes();
      }
    },
    onGate() {
      pluckModes();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
