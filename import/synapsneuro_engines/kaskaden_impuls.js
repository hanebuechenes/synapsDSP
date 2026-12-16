import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von kaskaden_impuls.cpp ins 3D-Raum- & Atmosphären-Setup:
// Rückkoppelnde Impuls-Kaskaden, variierende Tonhöhen/Stärken, 3D-Ortung (ITD/ILD) & Raum-Echo.
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['feedChaos', 'popPitch', 'noiseBurst', 'decayRt', 'pitchSpread', 'burstLp', 'echoFb', 'space', 'stereoW', 'level'];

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
      feedChaos: 0.56,
      popPitch: 820,
      noiseBurst: 0.48,
      decayRt: 0.54,
      pitchSpread: 0.45,
      burstLp: 1250,
      echoFb: 0.42,
      space: 0.68,
      stereoW: 0.86,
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

  let avalanche = 0.0;
  let popL = 0.0;
  let popR = 0.0;
  let tonePhL = randRange(0, TWO_PI);
  let tonePhR = randRange(0, TWO_PI);
  let popPitchL = 820.0;
  let popPitchR = 960.0;
  let popAz = randSigned() * 0.85;
  let popEl = randSigned() * 0.75;

  let lpL = 0.0;
  let lpR = 0.0;
  let burstLpL = 0.0;
  let burstLpR = 0.0;

  function triggerAvalanche(strength = 1.0) {
    const base = clamp(smoother.get('popPitch'), 180.0, 2800.0);
    avalanche = clamp(Math.max(avalanche * 0.4, strength * randRange(0.75, 1.2)), 0.25, 1.0);
    popL = clamp(0.65 + 0.35 * rand01(), 0.2, 1.0);
    popR = clamp(0.55 + 0.45 * rand01(), 0.2, 1.0);
    popPitchL = clamp(base * randRange(0.75, 1.35), 90.0, 4200.0);
    popPitchR = clamp(base * randRange(0.85, 1.55), 90.0, 4500.0);
    popAz = randRange(-0.95, 0.95);
    popEl = randRange(-0.85, 0.85);
  }

  triggerAvalanche(0.85);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const feedNorm = clamp(smoother.get('feedChaos'), 0.0, 1.0);
    const popHz = clamp(smoother.get('popPitch'), 180.0, 2800.0);
    const burstNorm = clamp(smoother.get('noiseBurst'), 0.0, 1.0);
    const decayNorm = clamp(smoother.get('decayRt'), 0.0, 1.0);
    const pitchSpreadNorm = clamp(smoother.get('pitchSpread'), 0.0, 1.0);
    const burstLpHz = clamp(smoother.get('burstLp'), 200.0, 3200.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const avaDecay = Math.exp(-blockSec / (0.14 + 0.70 * decayNorm));
    const popDecay = Math.exp(-blockSec / (0.014 + 0.025 * decayNorm));
    const lpAlpha = clamp(TWO_PI * (1800.0 + 2600.0 * (0.4 + 0.6 * burstNorm)) * invSr, 0.02, 0.82);
    const burstAlpha = clamp(TWO_PI * clamp(burstLpHz * (0.65 + 0.7 * burstNorm), 160.0, 3600.0) * invSr, 0.01, 0.75);

    const tapL = Math.floor(clamp(sr * (0.055 + 0.16 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.095 + 0.22 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.12 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.62);
    const wet = clamp(0.16 + 0.42 * spaceNorm, 0.0, 0.58);
    const dry = 1.0 - 0.24 * wet;
    const spread = 0.25 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 3.2;

    const az = clamp(popAz * (0.2 + stereoNorm * 0.95), -1.0, 1.0);
    const pan = clamp(0.5 + 0.45 * az, 0.03, 0.97);
    const elev = 1.0 + popEl * 0.14 * stereoNorm;
    const itd = Math.round(az * sr * 0.0008);

    for (let i = 0; i < frames; i++) {
      avalanche *= avaDecay;
      popL *= popDecay;
      popR *= popDecay;

      const spawnProb = (0.00035 + 0.0045 * feedNorm) * (0.25 + 0.75 * avalanche);
      if (rand01() < spawnProb) {
        popL = clamp(0.55 + 0.45 * rand01(), 0.2, 1.0);
        popPitchL = clamp(popHz * randRange(0.75, 1.4), 90.0, 4200.0);
        avalanche = clamp(avalanche + (0.10 + 0.18 * feedNorm) * randRange(0.6, 1.2), 0.0, 1.0);
        if (rand01() < 0.45) {
          popAz = randRange(-0.95, 0.95);
          popEl = randRange(-0.85, 0.85);
        }
      }
      if (rand01() < spawnProb * 0.88) {
        popR = clamp(0.55 + 0.45 * rand01(), 0.2, 1.0);
        popPitchR = clamp(popHz * randRange(0.85, 1.55), 90.0, 4500.0);
      }

      const spreadSpan = 0.15 + 0.75 * pitchSpreadNorm;
      const fL = clamp(popPitchL * (1.0 - spreadSpan * 0.45 + 0.35 * avalanche), 75.0, 4400.0);
      const fR = clamp(popPitchR * (1.0 + spreadSpan * 0.55 + 0.38 * avalanche), 75.0, 4600.0);
      tonePhL = wrapTwoPi(tonePhL + TWO_PI * fL * invSr);
      tonePhR = wrapTwoPi(tonePhR + TWO_PI * fR * invSr);

      const nRaw = randSigned() * avalanche * (0.10 + 0.22 * burstNorm);
      burstLpL += burstAlpha * (nRaw - burstLpL);
      burstLpR += burstAlpha * (nRaw * 0.92 - burstLpR);

      const pL = Math.sin(tonePhL) * popL * 0.58 + burstLpL * 1.45;
      const pR = Math.sin(tonePhR) * popR * 0.58 + burstLpR * 1.45;

      const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxItdL] || 0.0) * 0.16;
      const dItdR = (echoR[idxItdR] || 0.0) * 0.16;

      const rawL = (pL + dItdL) * (0.55 + 0.45 * Math.cos(pan * Math.PI * 0.5) * elev);
      const rawR = (pR + dItdR) * (0.55 + 0.45 * Math.sin(pan * Math.PI * 0.5) * (2.0 - elev));

      const sL = rawL * (0.5 + spread * 0.5) + rawR * (0.5 - spread * 0.5);
      const sR = rawR * (0.5 + spread * 0.5) + rawL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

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
      if (cvin.gate && !lastCvinGate && typeof triggerAvalanche === 'function') {
        triggerAvalanche(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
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
        feedChaos: clamp(normParam(params, ['FEED_CHAOS', 'feed_chaos', 'feedChaos'], 0.56) + 0.08 * (shaped.n1 - 0.5) + bTe * 0.25 + cvin.mag * 0.10, 0, 1),
        popPitch: clamp(
          numParam(params, ['POP_PITCH', 'pop_pitch', 'popPitch'], 180, 2800, 820) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.10, -0.35, 0.35)),
          180,
          2800
        ),
        noiseBurst: clamp(normParam(params, ['NOISE_BURST', 'noise_burst', 'noiseBurst'], 0.48) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25 + cvin.mag * 0.12, 0, 1),
        decayRt: clamp(normParam(params, ['DECAY_RT', 'decay_rt', 'decayRt'], 0.54) + 0.08 * (shaped.n3 - 0.5) + bEn * 0.20, 0, 1),
        pitchSpread: clamp(normParam(params, ['PITCH_SPREAD', 'pitch_spread', 'pitchSpread'], 0.45) + cv2 * 0.10 + bNo * 0.12, 0, 1),
        burstLp: clamp(numParam(params, ['BURST_LP', 'burst_lp', 'burstLp'], 200, 3200, 1250) * (1.0 + bTe * 0.20), 200, 3200),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.42) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.68) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerAvalanche(randRange(0.80, 1.15));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        triggerAvalanche(randRange(0.75, 1.15));
      }
    },
    getTelemetry() {
      return {
        engine: 'kaskaden_impuls',
        avalanche: Number(clamp(avalanche, 0, 1).toFixed(4)),
        popPitchL: Number(popPitchL.toFixed(1)),
        popPitchR: Number(popPitchR.toFixed(1)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          avalanche: Number(clamp(avalanche, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(tonePhL) * 0.55 + avalanche * 0.45, -1, 1).toFixed(4)),
        gateOut: (avalanche > 0.55 || popL > 0.65 || popR > 0.65) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'AVALANCHE' || k === 'AVAL' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerAvalanche(randRange(0.85, 1.25));
      }
    },
    onGate() {
      triggerAvalanche(randRange(0.8, 1.15));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
