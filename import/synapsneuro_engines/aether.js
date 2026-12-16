import { createCvShaper } from './cv_util.js';

// Eigenständige Aether-Engine im 3D-Raum mit Einzel-Engine-Audio-Feedback:
// Tiefdruck (Aurora), Strömung (Solar Wind), Schimmer/Whistler, 3D-Raum & Reflexionen,
// direkte Slider-/CV-/CVIN-/synapsBRAIN-Steuerung + Audio-Telemetrie für Feedback & Lernen.
const TWO_PI = Math.PI * 2;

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

function safe(v, fallback = 0) {
  return Number.isFinite(v) ? v : fallback;
}

function softClip(x, lim = 0.88) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 0.74;
  if (a <= k) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = a - k;
  const span = lim - k;
  return sign * (k + span * (over / (over + span * 1.05)));
}

function lpCoeff(cutoffHz, sr) {
  const f = clamp(cutoffHz, 10, sr * 0.45);
  return clamp(1.0 - Math.exp(-TWO_PI * f / sr), 0.0005, 0.95);
}

function createRng(seed = 0x4ae719b3) {
  let state = (seed >>> 0) || 0x4ae719b3;
  return {
    next01() {
      state = (state + 0x6d2b79f5) >>> 0;
      let t = Math.imul(state ^ (state >>> 15), 1 | state);
      t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    },
    nextSigned() {
      return this.next01() * 2.0 - 1.0;
    },
    range(lo, hi) {
      return lo + this.next01() * (hi - lo);
    },
  };
}

function collectParamMaps(payload = {}) {
  const maps = [];
  if (payload && typeof payload === 'object') {
    if (payload.params && typeof payload.params === 'object') maps.push(payload.params);
    if (payload.values && typeof payload.values === 'object') maps.push(payload.values);
    if (payload.nodeParams && typeof payload.nodeParams === 'object') maps.push(payload.nodeParams);
    if (payload.nodeData && typeof payload.nodeData === 'object') {
      if (payload.nodeData.params && typeof payload.nodeData.params === 'object') maps.push(payload.nodeData.params);
      maps.push(payload.nodeData);
    }
    maps.push(payload);
  }
  return maps;
}

function normKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParamValue(payload, keys) {
  const maps = collectParamMaps(payload);
  const list = Array.isArray(keys) ? keys : [keys];
  for (const m of maps) {
    for (const k of list) {
      if (k && Object.prototype.hasOwnProperty.call(m, k) && m[k] !== undefined && m[k] !== null && m[k] !== '') {
        return m[k];
      }
    }
    const low = {};
    for (const [pk, pv] of Object.entries(m)) {
      if (pv !== undefined && pv !== null && pv !== '') {
        low[normKey(pk)] = pv;
      }
    }
    for (const k of list) {
      const nk = normKey(k);
      if (nk && Object.prototype.hasOwnProperty.call(low, nk)) return low[nk];
    }
  }
  return undefined;
}

function numParam(payload, keys, min, max, fallback) {
  const raw = resolveParamValue(payload, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function normParam(payload, keys, fallbackNorm) {
  const raw = resolveParamValue(payload, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1.001 ? n / 100 : n, 0, 1);
}

function extractBrainInfluence(payload = {}) {
  const src =
    payload.brain ||
    payload.brainState ||
    resolveParamValue(payload, ['brain', '_brain']) ||
    (payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    null;

  if (!src || typeof src !== 'object') {
    const rawEnergy = resolveParamValue(payload, ['BRAIN_ENERGY', 'brain_energy', 'brainEnergy', 'coherence']);
    const energy = rawEnergy !== undefined ? normParam({ v: rawEnergy }, ['v'], 0.5) : 0.5;
    return { active: false, energy, tension: 0.0, novelty: 0.0 };
  }

  const energy = clamp(Number(src.energy ?? src.activity ?? src.coherence ?? src.mean_energy ?? 0.5), 0, 1);
  const tension = clamp(Number(src.tension ?? src.saturation ?? src.stress ?? src.arousal ?? 0.0), 0, 1);
  const novelty = clamp(Number(src.novelty ?? src.stagnation ?? src.drift ?? src.exploration ?? 0.0), 0, 1);
  const driftRate = clamp(Number(src.drift_rate ?? src.driftRate ?? src.flux_trend ?? 0.25), 0, 1);
  const warmth = clamp(Number(src.warmth ?? src.stability ?? 0.5), 0, 1);
  const hasSignal =
    src.energy !== undefined || src.activity !== undefined || src.coherence !== undefined ||
    src.tension !== undefined || src.stress !== undefined || src.novelty !== undefined ||
    src.drift !== undefined || src.drift_rate !== undefined || src.warmth !== undefined;
  return { active: Boolean(hasSignal || Object.keys(src).length > 0), energy, tension, novelty, driftRate, warmth };
}

function extractCvinSignal(payload = {}) {
  const rawCvIn =
    payload.cvin ??
    payload.cvIn ??
    resolveParamValue(payload, ['CVIN', 'cvin', 'cv_in', 'cvIn']) ??
    (payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let cvInVal = 0;
  let cvInGate = false;

  if (typeof rawCvIn === 'number' && Number.isFinite(rawCvIn)) {
    cvInVal = rawCvIn;
  } else if (typeof rawCvIn === 'string' && rawCvIn.trim()) {
    const x = Number(rawCvIn);
    if (Number.isFinite(x)) cvInVal = x;
  } else if (rawCvIn && typeof rawCvIn === 'object') {
    cvInVal = Number(rawCvIn.value ?? rawCvIn.val ?? rawCvIn.cv ?? 0) || 0;
    cvInGate = Boolean(rawCvIn.gate ?? rawCvIn.trig ?? rawCvIn.trigger ?? false);
  }

  const extraGate = Boolean(
    payload.cvinGate ??
    payload.gate ??
    resolveParamValue(payload, ['CVIN_GATE', 'cvin_gate', 'cvinGate'])
  );

  const normVal = clamp(Math.abs(cvInVal) > 1.5 ? cvInVal / 5.0 : cvInVal, -1.5, 1.5);
  const mag = clamp(Math.abs(normVal), 0, 1.5);
  return { value: normVal, mag, gate: cvInGate || extraGate || Math.abs(normVal) > 0.72 };
}

function spatial3DGains(az, el, dist, stereoW) {
  const a = clamp(az * (0.25 + 0.75 * stereoW), -1.0, 1.0);
  const e = clamp(el, -1.0, 1.0);
  const d = clamp(dist, 0.1, 1.0);
  const pan = clamp(0.5 + 0.46 * a, 0.02, 0.98);
  const atten = 1.0 / (0.65 + d * 0.75);
  const elevL = 1.0 + e * 0.12 * stereoW;
  const elevR = 1.0 - e * 0.12 * stereoW;
  return {
    gL: Math.cos(pan * Math.PI * 0.5) * atten * elevL,
    gR: Math.sin(pan * Math.PI * 0.5) * atten * elevR,
  };
}

export function createEngine({ audioCtx, out }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  const rng = createRng(0x4ae719b3);
  const shapeCv = createCvShaper({ slewSec: 0.25, depth: 0.35, maxLfoHz: 1.2 });
  const srInit = (audioCtx && audioCtx.sampleRate) || 48000;

  // Eigenständige Filter-/Schicht-Zustände (kein externes Noise-Buffer-Dependency-Problem)
  let lpSub1 = 0;
  let lpSub2 = 0;
  let lpMid = 0;
  let lpMidPrev = 0;
  let lpHi = 0;
  let lpHiPrev = 0;

  let phBreathA = rng.range(0, TWO_PI);
  let phBreathB = rng.range(0, TWO_PI);
  let surgeEnv = 0.0;
  let surgeTimer = rng.range(2.2, 6.0);
  let eventCount = 0;

  // 3D-Positionen für Aurora (tief), Solarwind (mitte) und Shimmer/Whistler (oben/fern)
  let aurAz = -0.35;
  let aurEl = -0.45;
  let aurDist = 0.65;
  let wndAz = 0.40;
  let wndEl = 0.05;
  let wndDist = 0.50;
  let shimAz = 0.20;
  let shimEl = 0.65;
  let shimDist = 0.75;

  // 3D-Raum-Reflexionspuffer
  const roomLen = Math.max(48000, Math.floor(srInit * 1.8));
  const roomL = new Float32Array(roomLen);
  const roomR = new Float32Array(roomLen);
  let roomIdx = 0;

  let lastCvinGate = false;
  let lpOutL = 0;
  let lpOutR = 0;

  // Audio-Feedback-Telemetrie (akkumuliert über Blöcke, gelesen durch Brain/Hub)
  let telSqSum = 0;
  let telPeak = 0;
  let telSamples = 0;
  let telClipCount = 0;
  let telLowAcc = 0;
  let telMidAcc = 0;
  let telHighAcc = 0;
  let telPanAcc = 0;
  let latestTelemetry = {
    rms: 0,
    peak: 0,
    clipCount: 0,
    bands: { low: 0.33, mid: 0.34, high: 0.33 },
    panBalance: 0,
    eventDensity: 0,
    updatedAt: 0,
  };

  let targetCfg = {
    auroraHz: 174,
    whistler: 0.52,
    solarWnd: 0.45,
    shimmer: 0.60,
    space: 0.70,
    stereoW: 0.85,
    level: 0.72,
  };
  let curCfg = { ...targetCfg };

  function triggerAtmosphereSurge(boost = 1.0) {
    surgeEnv = clamp(Math.max(surgeEnv, 0.95 * boost), 0, 1.35);
    eventCount += 1;
    shimAz = clamp(shimAz + rng.nextSigned() * 0.7, -0.95, 0.95);
    shimEl = clamp(shimEl + rng.nextSigned() * 0.5, -0.5, 0.9);
    shimDist = rng.range(0.25, 0.95);
    wndAz = clamp(wndAz + rng.nextSigned() * 0.4, -0.9, 0.9);
  }

  function flushTelemetry(nowSec) {
    if (telSamples <= 0) return latestTelemetry;
    const rms = Math.sqrt(telSqSum / telSamples);
    const bSum = Math.max(1e-7, telLowAcc + telMidAcc + telHighAcc);
    latestTelemetry = {
      rms: clamp(rms, 0, 1.5),
      peak: clamp(telPeak, 0, 1.5),
      clipCount: telClipCount,
      bands: {
        low: clamp(telLowAcc / bSum, 0, 1),
        mid: clamp(telMidAcc / bSum, 0, 1),
        high: clamp(telHighAcc / bSum, 0, 1),
      },
      panBalance: clamp(telPanAcc / telSamples, -1, 1),
      eventDensity: clamp(eventCount / Math.max(0.25, telSamples / srInit), 0, 20),
      updatedAt: Number.isFinite(nowSec) ? nowSec : 0,
    };
    telSqSum = 0;
    telPeak = 0;
    telSamples = 0;
    telClipCount = 0;
    telLowAcc = 0;
    telMidAcc = 0;
    telHighAcc = 0;
    telPanAcc = 0;
    eventCount = 0;
    return latestTelemetry;
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const chL = ev.outputBuffer.getChannelData(0);
    const chR = ev.outputBuffer.getChannelData(1);
    const frames = chL.length;
    const sr = (audioCtx && audioCtx.sampleRate) || srInit;
    const invSr = 1.0 / sr;
    const blockSec = frames * invSr;

    if (targetCfg.level <= 0.002 && curCfg.level <= 0.002) {
      chL.fill(0);
      chR.fill(0);
      telSamples += frames;
      return;
    }

    const alpha = clamp(1.0 - Math.exp(-blockSec / 0.01), 0.12, 0.95);
    curCfg.auroraHz += (targetCfg.auroraHz - curCfg.auroraHz) * alpha;
    curCfg.whistler += (targetCfg.whistler - curCfg.whistler) * alpha;
    curCfg.solarWnd += (targetCfg.solarWnd - curCfg.solarWnd) * alpha;
    curCfg.shimmer += (targetCfg.shimmer - curCfg.shimmer) * alpha;
    curCfg.space += (targetCfg.space - curCfg.space) * alpha;
    curCfg.stereoW += (targetCfg.stereoW - curCfg.stereoW) * alpha;
    curCfg.level += (targetCfg.level - curCfg.level) * alpha;

    const auroraHz = curCfg.auroraHz;
    const whistler = curCfg.whistler;
    const solarWnd = curCfg.solarWnd;
    const shimmer = curCfg.shimmer;
    const space = curCfg.space;
    const stereoW = curCfg.stereoW;
    const level = curCfg.level;

    // Organische, ungleichmäßige Böen / atmosphärische Regungen
    surgeTimer -= blockSec * (0.45 + solarWnd * 0.75 + shimmer * 0.5) * rng.range(0.75, 1.35);
    if (surgeTimer <= 0.0) {
      if (rng.next01() < 0.72) {
        surgeEnv = clamp(Math.max(surgeEnv, rng.range(0.35, 0.95) * (0.35 + solarWnd * 0.5 + shimmer * 0.5)), 0, 1.25);
        eventCount += 1;
      }
      wndAz = clamp(wndAz + rng.nextSigned() * 0.45, -0.9, 0.9);
      shimAz = clamp(shimAz + rng.nextSigned() * 0.55, -0.95, 0.95);
      surgeTimer = rng.range(1.6, 5.2) / (0.65 + solarWnd * 0.6);
    }

    const fScale = clamp(auroraHz / 174, 0.5, 2.5);
    const cSub = lpCoeff(clamp((75 + auroraHz * 0.25 + solarWnd * 55) * Math.sqrt(fScale), 55, 260), sr);
    const cMid = lpCoeff(clamp((280 + solarWnd * 1100 + auroraHz * 0.6) * Math.sqrt(fScale), 180, 2600), sr);
    const cHi = lpCoeff(clamp((1500 + shimmer * 2400 + whistler * 1400) * Math.sqrt(fScale), 900, 5200), sr);
    const cOut = lpCoeff(clamp(1600 + shimmer * 2200 + whistler * 1100, 750, 5400), sr);

    const tapEL = Math.floor(clamp(sr * (0.05 + space * 0.14), 32, roomLen - 64));
    const tapER = Math.floor(clamp(sr * (0.08 + space * 0.19), 32, roomLen - 64));
    const tapLL = Math.floor(clamp(sr * (0.42 + space * 0.75), 120, roomLen - 64));
    const tapLR = Math.floor(clamp(sr * (0.64 + space * 0.95), 120, roomLen - 64));

    const fb = clamp(0.15 + space * 0.30, 0.0, 0.48);
    const wet = clamp(0.15 + space * 0.35, 0.0, 0.50);
    const dry = 1.0 - 0.15 * wet;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65 * 0.18;

    const gAur = spatial3DGains(aurAz, aurEl, aurDist, stereoW);
    const gWnd = spatial3DGains(wndAz, wndEl, wndDist, stereoW);
    const gShim = spatial3DGains(shimAz, shimEl, shimDist, stereoW);

    for (let i = 0; i < frames; i++) {
      surgeEnv *= Math.exp(-invSr / 0.75);

      const rateA = 0.11 + solarWnd * 0.22;
      const rateB = 0.07 + shimmer * 0.18 + whistler * 0.10;
      phBreathA = wrapTwoPi(phBreathA + TWO_PI * rateA * invSr);
      phBreathB = wrapTwoPi(phBreathB + TWO_PI * rateB * invSr);
      const breathA = 0.5 + 0.5 * Math.sin(phBreathA + Math.sin(phBreathA * 0.5) * 0.8);
      const breathB = 0.5 + 0.5 * Math.cos(phBreathB + Math.cos(phBreathB * 0.5) * 0.7);

      const nRaw = rng.nextSigned();

      // 1. Aurora-Tiefdruck (kräftiger Grunddruck + Sub-Sinus-Stütze)
      lpSub1 += cSub * (nRaw - lpSub1);
      lpSub2 += cSub * (lpSub1 - lpSub2);
      const subPhase = (phBreathA * (1.5 + auroraHz * 0.04)) % TWO_PI;
      const subSig = (lpSub2 * 2.8 + Math.sin(subPhase) * 0.25) * (1.3 + 0.6 * breathA);

      // 2. Solarwind-Strömung
      lpMid += cMid * (nRaw - lpMid);
      const midBand = (lpMid - lpSub1) * 2.9;
      lpMidPrev = midBand;
      const wndSig = midBand * (0.45 + solarWnd * 0.75 + breathB * 0.35 + surgeEnv * 0.45);

      // 3. Whistler & Shimmer
      lpHi += cHi * (nRaw - lpHi);
      const hiBand = (nRaw - lpHi) * 1.35 + (lpHi - lpMid) * 1.05;
      const shimMod = (0.35 + 0.4 * breathA * breathB) * (whistler * 1.1 + shimmer * 1.1 + surgeEnv * 0.7);
      const shimSig = hiBand * shimMod * 0.85;

      const srcL = softClip(subSig * gAur.gL + wndSig * gWnd.gL + shimSig * gShim.gL, 0.90);
      const srcR = softClip(subSig * gAur.gR + wndSig * gWnd.gR + shimSig * gShim.gR, 0.90);

      // 4. 3D-Raum-Reflexionen
      const eL = roomL[(roomIdx - tapEL + roomLen) % roomLen] || 0;
      const eR = roomR[(roomIdx - tapER + roomLen) % roomLen] || 0;
      const lL = roomL[(roomIdx - tapLL + roomLen) % roomLen] || 0;
      const lR = roomR[(roomIdx - tapLR + roomLen) % roomLen] || 0;

      const reflL = eL * 0.42 + lL * 0.58;
      const reflR = eR * 0.42 + lR * 0.58;

      roomL[roomIdx] = softClip(srcL * 0.48 + reflR * fb * 0.65 + reflL * fb * 0.35, 0.90);
      roomR[roomIdx] = softClip(srcR * 0.48 + reflL * fb * 0.65 + reflR * fb * 0.35, 0.90);
      roomIdx = (roomIdx + 1) % roomLen;

      const mixL = srcL * dry + reflL * wet;
      const mixR = srcR * dry + reflR * wet;

      lpOutL += cOut * (mixL - lpOutL);
      lpOutR += cOut * (mixR - lpOutR);

      const yL = softClip(safe(lpOutL) * outGain, 0.90);
      const yR = softClip(safe(lpOutR) * outGain, 0.90);

      chL[i] = yL;
      chR[i] = yR;

      // Telemetrie-Akkumulation
      const mono = 0.5 * (yL + yR);
      const absL = Math.abs(yL);
      const absR = Math.abs(yR);
      const pk = absL > absR ? absL : absR;
      telSqSum += mono * mono;
      if (pk > telPeak) telPeak = pk;
      if (pk >= 0.895) telClipCount += 1;
      telSamples += 1;

      const eLow = Math.abs(subSig);
      const eMid = Math.abs(wndSig + lpMidPrev * 0.1);
      const eHigh = Math.abs(shimSig + lpHiPrev * 0.05);
      lpHiPrev = shimSig;
      telLowAcc += eLow;
      telMidAcc += eMid;
      telHighAcc += eHigh;
      const sumLR = absL + absR;
      if (sumLR > 1e-6) telPanAcc += (absR - absL) / sumLR;
    }
    if (typeof frames === 'number' && frames > 0) {
      let _sq = 0.0;
      let _pk = 0.0;
      for (let _i = 0; _i < frames; _i++) {
        const _l = (typeof outL !== 'undefined' && outL) ? outL[_i] : 0;
        const _r = (typeof outR !== 'undefined' && outR) ? outR[_i] : _l;
        const _m = 0.5 * (_l + _r);
        if (Number.isFinite(_m)) _sq += _m * _m;
        const _a = Math.max(Math.abs(_l || 0), Math.abs(_r || 0));
        if (Number.isFinite(_a) && _a > _pk) _pk = _a;
      }
      rmsAcc = _sq;
      peakHold = _pk;
      analysisRms = Math.min(1, Math.max(0, Math.sqrt(rmsAcc / frames)));
      analysisPeak = Math.min(1, Math.max(peakHold, analysisPeak * 0.92));
    }
  };

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const gate = Boolean(payload && payload.gate);
      const pObj = (payload && typeof payload === 'object') ? payload : {};
      const now = Number.isFinite(pObj.now) ? pObj.now : (Number.isFinite(audioCtx && audioCtx.currentTime) ? audioCtx.currentTime : 0);
      const cv0 = Number.isFinite(pObj.cv0) ? pObj.cv0 : 0;
      const cv1 = Number.isFinite(pObj.cv1) ? pObj.cv1 : 0;
      const cv2 = Number.isFinite(pObj.cv2) ? pObj.cv2 : 0;
      const cv3 = Number.isFinite(pObj.cv3) ? pObj.cv3 : 0;
      const modAmt = Number.isFinite(pObj.modAmt) ? pObj.modAmt : 0.5;

      const brain = extractBrainInfluence(pObj);
      const cvin = extractCvinSignal(pObj);

      if (cvin.gate && !lastCvinGate) {
        triggerAtmosphereSurge(0.85 + cvin.mag * 0.45);
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;
      const bDr = brain.active ? (brain.driftRate - 0.25) : 0;
      const bWa = brain.active ? (brain.warmth - 0.5) : 0;

      if (brain.active && (brain.tension > 0.78 || brain.novelty > 0.75)) {
        triggerAtmosphereSurge(0.75 + Math.max(brain.tension, brain.novelty) * 0.5);
      }

      const shaped = shapeCv({
        now,
        cv0: clamp(cv0 + cvin.value * 0.55 + bWa * 0.35, -1.5, 1.5),
        cv1: clamp(cv1 + bEn * 0.75, -1.5, 1.5),
        cv2: clamp(cv2 + bTe * 0.75 + bDr * 0.45, -1.5, 1.5),
        cv3: clamp(cv3 + bNo * 0.75, -1.5, 1.5),
        modAmt: clamp(modAmt * (0.75 + Math.max(0, brain.energy) * 0.45), 0.10, 1.20),
      });

      const auroraBase = numParam(pObj, ['AURORA_HZ', 'aurora_hz', 'auroraHz'], 90, 520, 174);
      const whistlerRaw = normParam(pObj, ['WHISTLER', 'whistler'], 0.52);
      const solarRaw = normParam(pObj, ['SOLAR_WND', 'solar_wnd', 'solarWnd'], 0.45);
      const shimmerRaw = normParam(pObj, ['SHIMMER', 'shimmer'], 0.60);
      const spaceRaw = normParam(pObj, ['SPACE', 'space'], 0.70);
      const stereoRaw = normParam(pObj, ['STEREO_W', 'stereo_w', 'stereoW'], 0.85);
      const levelRaw = normParam(pObj, ['LEVEL', 'level'], 0.72);

      targetCfg = {
        auroraHz: clamp(auroraBase + cv0 * 55 + cvin.value * 35 + bEn * 125 + bWa * 45 + (shaped.n0 - 0.5) * 45 * shaped.amt, 90, 520),
        whistler: clamp(whistlerRaw + cv2 * 0.16 + bTe * 0.42 + bDr * 0.22 + (shaped.n2 - 0.5) * 0.12 * shaped.amt, 0.0, 1.0),
        solarWnd: clamp(solarRaw + cv1 * 0.18 + bEn * 0.42 + bDr * 0.18 + (shaped.n1 - 0.5) * 0.12 * shaped.amt, 0.0, 1.0),
        shimmer: clamp(shimmerRaw + cv2 * 0.16 + bNo * 0.42 + bWa * 0.15 + (shaped.n2 - 0.5) * 0.12 * shaped.amt, 0.0, 1.0),
        space: clamp(spaceRaw + cv3 * 0.28 + bNo * 0.35 + bWa * 0.15, 0.0, 1.0),
        stereoW: clamp(stereoRaw + cv3 * 0.22 + bDr * 0.18, 0.0, 1.0),
        level: clamp(levelRaw + Math.abs(cvin.value) * 0.05 + bEn * 0.12, 0.0, 1.0),
      };

      const telemetry = flushTelemetry(now);
      return { telemetry };
    },

    getTelemetry() {
      return latestTelemetry;
    },

    onGate() {
      triggerAtmosphereSurge(0.95);
    },

    getTelemetry() {
      return {
        engine: 'aether',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').toUpperCase();
      if (!k || k === 'VLF_TRG' || k.includes('VLF') || k.includes('TRG') || k.includes('SURGE')) {
        triggerAtmosphereSurge(1.15);
      }
    },

    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
