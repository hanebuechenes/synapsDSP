import { createCvShaper, createParamSmoother } from './cv_util.js';

const ZETA_TWO_PI = Math.PI * 2;
const ZETA_HALF_PI = Math.PI * 0.5;
const PARTIAL_COUNT = 12;

const RIE_ZEROS = [
  14.134725, 21.022040, 25.010858, 30.424876,
  32.935062, 37.586178, 40.918719, 43.327073,
  48.005151, 49.773832, 52.970321, 56.446248
];

const PRIME_GAPS = [
  2.0, 4.0, 2.0, 4.0, 6.0, 2.0,
  6.0, 4.0, 2.0, 4.0, 6.0, 6.0
];

const PRIMES_12 = [2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37];

const PARAM_KEYS = [
  'baseHz', 'mode', 'sieve', 'spread',
  'driftHz', 'glide', 'space', 'stereoW',
  'warmth', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function clampInt(v, lo, hi) {
  const n = Math.round(Number.isFinite(v) ? v : lo);
  if (n < lo) return lo;
  if (n > hi) return hi;
  return n;
}

function zetaLerp(a, b, t) {
  return a + (b - a) * t;
}

function smoothLimit(x, ceiling) {
  if (!Number.isFinite(x)) return 0;
  const lim = Math.max(ceiling, 0.05);
  const ax = Math.abs(x);
  const knee = lim * 0.72;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = lim - knee;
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
  const shapeCv = createCvShaper({ slewSec: 0.03, depth: 0.35, maxLfoHz: 1.5 });

  let rngState = 0x5a657461 >>> 0;
  function rand01() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return rngState / 4294967296;
  }

  const phases = new Float32Array(PARTIAL_COUNT);
  const currentAmps = new Float32Array(PARTIAL_COUNT);
  const currentFreqs = new Float32Array(PARTIAL_COUNT);
  for (let i = 0; i < PARTIAL_COUNT; i++) {
    phases[i] = rand01() * ZETA_TWO_PI;
    currentAmps[i] = 0.0;
    currentFreqs[i] = 110.0;
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      baseHz: 110,
      mode: 0,
      sieve: 0.45,
      spread: 0.55,
      driftHz: 80,
      glide: 0.65,
      space: 0.42,
      stereoW: 0.85,
      warmth: 0.68,
      level: 0.65,
    },
    0.015
  );

  let lpEchoL = 0.0;
  let lpEchoR = 0.0;
  let lpFinalL = 0.0;
  let lpFinalR = 0.0;
  let lfoPhase = 0.0;
  let seedShift = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;

  const echoLen = Math.max(8192, Math.floor(sr * 0.22));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function advanceSeed() {
    seedShift = rand01() * 3.0;
    for (let i = 0; i < PARTIAL_COUNT; i++) {
      phases[i] = rand01() * ZETA_TWO_PI;
    }
  }

  function computePartialRatio(idx, modeVal, spreadNorm) {
    const i = clampInt(idx, 0, PARTIAL_COUNT - 1);
    const zetaRatio = RIE_ZEROS[i] / RIE_ZEROS[0];
    const gapRatio = 1.0 + (PRIME_GAPS[i] * 0.25) + (i * 0.17);
    const hybrid = 0.55 * zetaRatio + 0.45 * gapRatio;

    let baseRatio = 1.0;
    if (modeVal === 0) baseRatio = zetaRatio;
    else if (modeVal === 1) baseRatio = gapRatio;
    else baseRatio = hybrid;

    const spreadFactor = zetaLerp(0.75, 1.35, spreadNorm);
    const scaled = 1.0 + (Math.max(baseRatio, 0.25) - 1.0) * spreadFactor;
    return clamp(scaled + seedShift * 0.03 * (i % 5), 0.50, 16.0);
  }

  function computeSieveWeight(idx, sieveNorm, phaseMod) {
    const n = idx + 2;
    if (sieveNorm <= 0.01) {
      return 1.0;
    }

    const activePrimes = clampInt(1 + Math.floor(sieveNorm * 4.99), 1, 5);
    let sievedOut = false;
    for (let pIdx = 0; pIdx < activePrimes; pIdx++) {
      const prime = PRIMES_12[pIdx];
      if (n > prime && (n % prime) === 0) {
        sievedOut = true;
        break;
      }
    }

    const baseWeight = sievedOut ? (0.14 * (1.0 - sieveNorm)) : 1.0;
    const shimmer = 0.85 + 0.15 * Math.sin(phaseMod + n * 0.75);
    return clamp(baseWeight * shimmer, 0.0, 1.15);
  }

  let lastTelemetry = {
    engine: 'zeta',
    mode: 0,
    modeName: 'ZETA',
    lfoNorm: 0.5,
    seedShift: 0,
    baseHz: 110,
    cvOut: 0,
    gateOut: 0,
    rms: 0,
    peak: 0,
    clipCount: 0,
    bands: { low: 0.34, mid: 0.34, high: 0.32 },
    panBalance: 0,
    eventDensity: 0.25,
    updatedAt: performance.now() / 1000,
  };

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

    const baseHz = clamp(smoother.get('baseHz'), 55.0, 440.0);
    const modeVal = clampInt(smoother.get('mode'), 0, 2);
    const sieveNorm = clamp(smoother.get('sieve'), 0.0, 1.0);
    const spreadNorm = clamp(smoother.get('spread'), 0.0, 1.0);
    const driftHz = clamp(smoother.get('driftHz') * 0.001, 0.0, 0.5);
    const glideNorm = clamp(smoother.get('glide'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoW = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const warmthNorm = clamp(smoother.get('warmth'), 0.1, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    lfoPhase += ZETA_TWO_PI * (0.03 + driftHz) * blockSec;
    if (lfoPhase >= ZETA_TWO_PI) lfoPhase -= ZETA_TWO_PI;
    if (lfoPhase < 0) lfoPhase += ZETA_TWO_PI;

    const freqSmoothHz = zetaLerp(280.0, 18.0, glideNorm);
    const freqAlpha = clamp(ZETA_TWO_PI * freqSmoothHz * invSr, 0.0015, 0.25);
    const ampAlpha = clamp(ZETA_TWO_PI * 45.0 * invSr, 0.002, 0.12);

    const targetFreqs = new Float32Array(PARTIAL_COUNT);
    const targetAmps = new Float32Array(PARTIAL_COUNT);
    const panL = new Float32Array(PARTIAL_COUNT);
    const panR = new Float32Array(PARTIAL_COUNT);
    let normSum = 0.0;

    for (let k = 0; k < PARTIAL_COUNT; k++) {
      const ratio = computePartialRatio(k, modeVal, spreadNorm);
      const detune = 1.0 + Math.sin(lfoPhase * (1.0 + 0.15 * k) + k * 0.9) * (0.002 + 0.012 * driftHz * 2.0);
      targetFreqs[k] = clamp(baseHz * ratio * detune, 25.0, 4200.0);

      const sieveW = computeSieveWeight(k, sieveNorm, lfoPhase * 2.0);
      const harmonicRoll = 1.0 / (1.0 + 0.11 * k * (1.35 - 0.55 * warmthNorm));
      targetAmps[k] = sieveW * harmonicRoll;
      normSum += targetAmps[k];

      const panNorm = clamp(0.5 + ((k / (PARTIAL_COUNT - 1)) - 0.5) * stereoW, 0.04, 0.96);
      panL[k] = Math.cos(panNorm * ZETA_HALF_PI);
      panR[k] = Math.sin(panNorm * ZETA_HALF_PI);
    }

    const invNorm = normSum > 0.05 ? (1.0 / normSum) : (1.0 / PARTIAL_COUNT);

    const tapL = Math.floor(clamp(sr * (0.045 + 0.040 * spaceNorm), 32.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.065 + 0.025 * spaceNorm), 32.0, echoLen - 16));
    const echoFb = clamp(0.12 + 0.24 * spaceNorm, 0.0, 0.36);
    const echoWet = clamp(0.08 + 0.28 * spaceNorm, 0.0, 0.36);
    const dryMix = 1.0 - 0.15 * echoWet;

    const echoAlpha = clamp(ZETA_TWO_PI * (900.0 + 1100.0 * warmthNorm) * invSr, 0.015, 0.35);
    const finalAlpha = clamp(ZETA_TWO_PI * (1800.0 + 2200.0 * warmthNorm) * invSr, 0.03, 0.55);

          let rmsAcc = 0.0;
      let peakHold = 0.0;

      for (let i = 0; i < frames; i++) {
      let sumL = 0.0;
      let sumR = 0.0;

      for (let k = 0; k < PARTIAL_COUNT; k++) {
        currentFreqs[k] += freqAlpha * (targetFreqs[k] - currentFreqs[k]);
        currentAmps[k] += ampAlpha * (targetAmps[k] - currentAmps[k]);

        phases[k] += ZETA_TWO_PI * currentFreqs[k] * invSr;
        if (phases[k] >= ZETA_TWO_PI) phases[k] -= ZETA_TWO_PI;

        const s = Math.sin(phases[k]) * (currentAmps[k] * invNorm * 1.45);
        sumL += s * panL[k];
        sumR += s * panR[k];
      }

      if (frames > 0) {
        analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
        analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
      }

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;

      const dL = echoL[idxL];
      const dR = echoR[idxR];

      lpEchoL += echoAlpha * (dL - lpEchoL);
      lpEchoR += echoAlpha * (dR - lpEchoR);

      echoL[echoIdx] = smoothLimit(sumL * 0.35 + lpEchoR * echoFb, 0.52);
      echoR[echoIdx] = smoothLimit(sumR * 0.35 + lpEchoL * echoFb, 0.52);
      echoIdx = (echoIdx + 1) % echoLen;

      if (levelNorm <= 0.01) {
        outL[i] = 0.0;
        outR[i] = 0.0;
        continue;
      }

      const mixL = sumL * dryMix + lpEchoL * echoWet;
      const mixR = sumR * dryMix + lpEchoR * echoWet;

      lpFinalL += finalAlpha * (mixL - lpFinalL);
      lpFinalR += finalAlpha * (mixR - lpFinalR);

      outL[i] = smoothLimit(lpFinalL * Math.pow(levelNorm, 0.72) * 1.65, 0.90);
      outR[i] = smoothLimit(lpFinalR * Math.pow(levelNorm, 0.72) * 1.65, 0.90);
    }

    let sumSq = 0.0;
    let blkPeak = 0.0;
    let blkClips = 0;
    let sumAbsL = 0.0;
    let sumAbsR = 0.0;
    for (let i = 0; i < frames; i++) {
      const aL = Math.abs(outL[i]);
      const aR = Math.abs(outR[i]);
      if (aL >= 0.519) blkClips++;
      if (aR >= 0.519) blkClips++;
      if (aL > blkPeak) blkPeak = aL;
      if (aR > blkPeak) blkPeak = aR;
      sumAbsL += aL;
      sumAbsR += aR;
      sumSq += 0.5 * (outL[i] * outL[i] + outR[i] * outR[i]);
    }
    const blkRms = Math.sqrt(sumSq / Math.max(1, frames));
    const lfoNormNow = clamp(0.5 + 0.5 * Math.sin(lfoPhase), 0.0, 1.0);
    const lowW = clamp(0.45 * warmthNorm + 0.25 * (1.0 - spreadNorm), 0.05, 1.0);
    const midW = clamp(0.35 + 0.25 * (1.0 - sieveNorm * 0.5), 0.05, 1.0);
    const highW = clamp(0.18 + 0.45 * spreadNorm + 0.25 * sieveNorm, 0.05, 1.0);
    const wSum = Math.max(1e-6, lowW + midW + highW);
    const absSum = sumAbsL + sumAbsR;
    const panNow = absSum > 1e-6 ? clamp((sumAbsR - sumAbsL) / absSum, -1, 1) : 0;
    const densityNow = clamp(0.15 + 0.45 * sieveNorm + 0.30 * driftHz * 2.0 + 0.10 * Math.abs(seedShift % 1), 0, 1);

    lastTelemetry = {
      engine: 'zeta',
      mode: modeVal,
      modeName: modeVal === 0 ? 'ZETA' : (modeVal === 1 ? 'GAPS' : 'HYBRID'),
      lfoNorm: Number(lfoNormNow.toFixed(4)),
      seedShift: Number(seedShift.toFixed(3)),
      baseHz: Number(baseHz.toFixed(1)),
      cvOut: Number(clamp(lfoNormNow * 1.4 - 0.4, -1, 1).toFixed(4)),
      gateOut: seedShift > 1.5 ? 1 : 0,
      rms: Number(blkRms.toFixed(4)),
      peak: Number(blkPeak.toFixed(4)),
      clipCount: blkClips,
      bands: {
        low: Number((lowW / wSum).toFixed(3)),
        mid: Number((midW / wSum).toFixed(3)),
        high: Number((highW / wSum).toFixed(3)),
      },
      panBalance: Number(panNow.toFixed(3)),
      eventDensity: Number(densityNow.toFixed(3)),
      updatedAt: performance.now() / 1000,
    };
  };

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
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
      const baseHz = numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 55, 440, 110);
      const mode = clampInt(numParam(params, ['MODE', 'mode'], 0, 2, 0), 0, 2);
      const sieve = normParam(params, ['SIEVE', 'sieve'], 0.45);
      const spread = normParam(params, ['SPREAD', 'spread'], 0.55);
      const driftHz = numParam(params, ['DRIFT_HZ', 'drift_hz', 'driftHz'], 0, 500, 80);
      const glide = normParam(params, ['GLIDE', 'glide'], 0.65);
      const space = normParam(params, ['SPACE', 'space'], 0.42);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.85);
      const warmth = clamp(normParam(params, ['WARMTH', 'warmth'], 0.68) + bTe * 0.15, 0.1, 1.0);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.65) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        baseHz: clamp(baseHz * Math.pow(2, shaped.c0 * 0.5 + cvin.value * 0.10), 55, 440),
        mode,
        sieve: clamp(sieve + 0.25 * shaped.c1 + bTe * 0.25 + cvin.mag * 0.10, 0, 1),
        spread: clamp(spread + 0.25 * (shaped.n1 - 0.5) + bNo * 0.25, 0, 1),
        driftHz: clamp(driftHz + 120 * shaped.c2 + bEn * 80, 0, 500),
        glide,
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + bNo * 0.15, 0, 1),
        warmth,
        level,
      });

      const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        advanceSeed();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        advanceSeed();
      }
      lastCvTrigHigh = cvTrigHigh;
      return { telemetry: lastTelemetry };
    },
    getTelemetry() {
      return lastTelemetry;
    },
    getTelemetry() {
      return {
        engine: 'zeta',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      if (actionKey === 'RESEED' || actionKey === 'SEED' || actionKey === 'TRIG') {
        advanceSeed();
      }
    },
    onGate() {
      advanceSeed();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
