import { createCvShaper, createParamSmoother } from './cv_util.js';

const PSR_TWO_PI = Math.PI * 2;
const PARAM_KEYS = [
  'spinRt', 'subHz', 'sweepAmt', 'beamTone',
  'space', 'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % PSR_TWO_PI;
  if (x < 0) x += PSR_TWO_PI;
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
      spinRt: 0.50,
      subHz: 40,
      sweepAmt: 0.48,
      beamTone: 740,
      space: 0.66,
      stereoW: 0.80,
      level: 0.72,
    },
    0.015
  );

  let spinTimer = 0.0;
  let pulseEnv = 0.0;
  let subPhase = 0.0;
  let beamPhase = 0.0;
  let sweepPhase = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;
  let lastRms = 0.0;
  let lastPeak = 0.0;

  const echoLen = Math.max(8192, Math.floor(sr * 0.25));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerPulse() {
    pulseEnv = 1.0;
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

    const spinNorm = clamp(smoother.get('spinRt'), 0.0, 1.0);
    const subHz = clamp(smoother.get('subHz'), 26.0, 110.0);
    const sweepNorm = clamp(smoother.get('sweepAmt'), 0.0, 1.0);
    const beamHz = clamp(smoother.get('beamTone'), 180.0, 2400.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const periodSec = 0.75 - spinNorm * 0.62;
    spinTimer += blockSec;
    if (spinTimer >= periodSec) {
      spinTimer = 0.0;
      triggerPulse();
    }

    sweepPhase = wrapTwoPi(sweepPhase + PSR_TWO_PI * (0.05 + sweepNorm * 0.35) * blockSec);
    const sweepMod = 0.5 + 0.5 * Math.sin(sweepPhase);

    const subInc = PSR_TWO_PI * subHz * (1.0 + (sweepMod - 0.5) * 0.08 * sweepNorm) * invSr;
    const beamInc = PSR_TWO_PI * beamHz * (1.0 + (sweepMod - 0.5) * 0.12 * sweepNorm) * invSr;
    const pulseDecay = Math.exp(-1.0 / Math.max(0.016 * sr, 1.0));
    const lpAlpha = clamp(PSR_TWO_PI * 2600.0 * invSr, 0.02, 0.78);

    const tapL = Math.floor(clamp(sr * (0.065 + 0.075 * spaceNorm), 32.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.100 + 0.085 * spaceNorm), 32.0, echoLen - 16));
    const fb = clamp(0.18 + 0.34 * spaceNorm, 0.0, 0.50);
    const wet = clamp(0.14 + 0.36 * spaceNorm, 0.0, 0.50);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.2 + 0.45 * stereoNorm;

    subPhase = wrapTwoPi(subPhase);
    beamPhase = wrapTwoPi(beamPhase);

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      subPhase += subInc;
      if (subPhase >= PSR_TWO_PI) subPhase -= PSR_TWO_PI;
      beamPhase += beamInc;
      if (beamPhase >= PSR_TWO_PI) beamPhase -= PSR_TWO_PI;
      pulseEnv *= pulseDecay;
      if (Math.abs(pulseEnv) < 1e-12) pulseEnv = 0.0;

      const subTone = Math.sin(subPhase) * 0.30;
      const beamTone = Math.sin(beamPhase) * pulseEnv * 0.28;

      const sL = subTone * (0.5 - spread * 0.4) + beamTone * (0.5 - spread);
      const sR = subTone * (0.5 + spread * 0.4) + beamTone * (0.5 + spread);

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
      if (cvin.gate && !lastCvinGate && typeof triggerPulse === 'function') triggerPulse();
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
      const spinRt = normParam(params, ['SPIN_RT', 'spin_rt', 'spinRt'], 0.50);
      const subHz = numParam(params, ['SUB_HZ', 'sub_hz', 'subHz'], 26, 110, 40);
      const sweepAmt = normParam(params, ['SWEEP_AMT', 'sweep_amt', 'sweepAmt'], 0.48);
      const beamTone = numParam(params, ['BEAM_TONE', 'beam_tone', 'beamTone'], 180, 2400, 740);
      const space = normParam(params, ['SPACE', 'space'], 0.66);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.80);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        spinRt: clamp(spinRt + 0.30 * shaped.c0 + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        subHz: clamp(subHz * Math.pow(2, shaped.c1 * 0.5 + cvin.value * 0.10), 26, 110),
        sweepAmt: clamp(sweepAmt + 0.25 * (shaped.n1 - 0.5) + bTe * 0.25, 0, 1),
        beamTone: clamp(beamTone * Math.pow(2, shaped.c2 * 0.75 + bNo * 0.25), 180, 2400),
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + 0.20 * (shaped.n2 - 0.5) + bNo * 0.15, 0, 1),
        level,
      });

            const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerPulse();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerPulse();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const spinNorm = clamp(smoother.get('spinRt'), 0.0, 1.0);
      const periodSec = 0.75 - spinNorm * 0.62;
      return {
        engine: 'pulsar',
        spinPhaseNorm: Number(clamp(spinTimer / Math.max(periodSec, 0.01), 0, 1).toFixed(4)),
        pulseEnv: Number(clamp(pulseEnv, 0, 1).toFixed(4)),
        sweepNorm: Number(clamp(0.5 + 0.5 * Math.sin(sweepPhase), 0, 1).toFixed(4)),
        cvOut: Number(clamp(pulseEnv * 1.4 - 0.4, -1, 1).toFixed(4)),
        gateOut: pulseEnv > 0.25 ? 1 : 0,
          analysis: {
            rms: Number(lastRms.toFixed(4)),
            peak: Number(lastPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'PULSE_TRG' || actionKey === 'PULSE' || actionKey === 'TRIG') {
        triggerPulse();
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
