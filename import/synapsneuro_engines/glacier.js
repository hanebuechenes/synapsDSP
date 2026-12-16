import { createCvShaper } from './cv_util.js';

// Gletscher- & Eiswelt im 3D-Raum:
// 10 Klangarten mit unterschiedlichen Zeitabläufen, Raumreflexionen,
// sanftem Eis-Raum-Bett, Brain- & CVIN-Anbindung und kräftigem Pegel.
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

function rand01() {
  return Math.random();
}

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function randRange(lo, hi) {
  return lo + Math.random() * (hi - lo);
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

function normKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParam(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  for (const k of list) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null && params[k] !== '') {
      return params[k];
    }
  }
  const low = {};
  for (const [pk, pv] of Object.entries(params)) {
    if (pv !== undefined && pv !== null && pv !== '') {
      low[normKey(pk)] = pv;
    }
  }
  for (const k of list) {
    const nk = normKey(k);
    if (nk && Object.prototype.hasOwnProperty.call(low, nk)) {
      return low[nk];
    }
  }
  return undefined;
}

function numParam(params, keys, min, max, fallback) {
  const raw = resolveParam(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function normParam(params, keys, fallbackNorm) {
  const raw = resolveParam(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1.001 ? n / 100 : n, 0, 1);
}

function makeBiquad(sr) {
  return { b0: 1, b1: 0, b2: 0, a1: 0, a2: 0, x1: 0, x2: 0, y1: 0, y2: 0, sr };
}

function setBandpass(bq, freq, q) {

  const sr = bq.sr;
  const f = clamp(freq, 25, sr * 0.44);
  const safeQ = clamp(q, 0.4, 16.0);
  const w0 = TWO_PI * f / sr;
  const cosW = Math.cos(w0);
  const sinW = Math.sin(w0);
  const alpha = sinW / (2.0 * safeQ);
  const a0 = 1.0 + alpha;
  bq.b0 = alpha / a0;
  bq.b1 = 0.0;
  bq.b2 = -alpha / a0;
  bq.a1 = (-2.0 * cosW) / a0;
  bq.a2 = (1.0 - alpha) / a0;
}

function stepBiquad(bq, x) {
  const s = Number.isFinite(x) ? x : 0.0;
  const y = bq.b0 * s + bq.b1 * bq.x1 + bq.b2 * bq.x2 - bq.a1 * bq.y1 - bq.a2 * bq.y2;
  bq.x2 = bq.x1;
  bq.x1 = s;
  bq.y2 = bq.y1;
  bq.y1 = Number.isFinite(y) ? y : 0.0;
  return bq.y1;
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
  const sr = (audioCtx && audioCtx.sampleRate) || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.18, depth: 0.28, maxLfoHz: 1.2 });

  let lastCvinGate = false;
  let lastCv1High = false;
  let liveCfg = {
    baseHz: 196,
    drift: 0.40,
    shimmer: 0.50,
    crackAmt: 0.42,
    calveAmt: 0.48,
    frostHz: 2400,
    echoDecay: 0.55,
    chaosRate: 0.50,
    space: 0.68,
    stereoW: 0.85,
    level: 0.70,
  };

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const roomLen = Math.max(64000, Math.floor(sr * 2.5));
  const roomL = new Float32Array(roomLen);
  const roomR = new Float32Array(roomLen);
  let roomIdx = 0;

  // Sanftes, langsames Gletscher-Raum-Bett (kein Ton, nur atmende Sub-/Raum-Bewegung)
  let bedPhL = randRange(0, TWO_PI);
  let bedPhR = randRange(0, TWO_PI);
  let bedModPh = randRange(0, TWO_PI);
  const bedBpL = makeBiquad(sr);
  const bedBpR = makeBiquad(sr);

  // 10 Klangarten mit unterschiedlichen Zeitabläufen & Raumpositionen
  const specs = [
    { minWait: 2.2, maxWait: 5.5,  decay: 1.55, pan: -0.90, f0: 62,  f1: 42,  bpQ: 1.5, gain: 0.58 },
    { minWait: 2.0, maxWait: 5.0,  decay: 0.18, pan:  0.55, f0: 460, f1: 82,  bpQ: 2.5, gain: 0.62 },
    { minWait: 1.8, maxWait: 4.5,  decay: 0.95, pan: -0.35, f0: 245, f1: 66,  bpQ: 1.8, gain: 0.55 },
    { minWait: 0.55, maxWait: 1.7, decay: 0.09, pan:  0.40, f0: 360, f1: 980, bpQ: 4.8, gain: 0.44 },
    { minWait: 1.5, maxWait: 3.8,  decay: 1.15, pan:  0.75, f0: 142, f1: 122, bpQ: 2.0, gain: 0.50 },
    { minWait: 1.0, maxWait: 2.8,  decay: 0.75, pan: -0.90, f0: 820, f1: 710, bpQ: 5.5, gain: 0.44 },
    { minWait: 0.85, maxWait: 2.2, decay: 0.85, pan:  0.15, f0: 610, f1: 450, bpQ: 1.2, gain: 0.40 },
    { minWait: 2.5, maxWait: 6.0,  decay: 0.06, pan: -0.20, f0: 1580,f1: 510, bpQ: 3.8, gain: 0.46 },
    { minWait: 1.6, maxWait: 4.0,  decay: 1.05, pan:  0.85, f0: 205, f1: 156, bpQ: 2.8, gain: 0.46 },
    { minWait: 0.5, maxWait: 1.6,  decay: 0.11, pan: -0.45, f0: 540, f1: 880, bpQ: 5.0, gain: 0.42 },
  ];

  const voices = specs.map((sp, idx) => ({
    idx,
    timer: randRange(0.05, sp.maxWait * 0.35),
    env: idx < 5 ? randRange(0.55, 0.85) : randRange(0.25, 0.55),
    ph: randRange(0, TWO_PI),
    subPh: randRange(0, TWO_PI),
    pan: sp.pan,
    panTarget: sp.pan,
    burstLeft: idx === 3 || idx === 9 ? 1 : 0,
    burstGap: randRange(0.03, 0.08),
    bp: makeBiquad(sr),
  }));

  let outLpL = 0.0;
  let outLpR = 0.0;
  let outHpL = 0.0;
  let outHpR = 0.0;

  function triggerVoice(idx, strength = 0.85, panOverride = null) {
    const v = voices[idx];
    if (!v) return;
    const s = clamp(strength, 0.3, 1.35);
    v.env = clamp(Math.max(v.env * 0.35, s), 0.25, 1.0);
    v.ph = 0.0;
    v.subPh = randRange(0, TWO_PI);
    v.panTarget = panOverride !== null
      ? clamp(panOverride, -0.95, 0.95)
      : clamp(specs[idx].pan + randSigned() * 0.45, -0.95, 0.95);
    if (idx === 3 || idx === 9) {
      v.burstLeft = 1 + Math.floor(rand01() * 3);
      v.burstGap = randRange(0.025, 0.09);
    } else if (idx === 7) {
      v.burstLeft = 1 + Math.floor(rand01() * 2);
      v.burstGap = randRange(0.02, 0.065);
    }
  }

  function triggerGlacierImpulse(strength = 0.9, panOverride = null) {
    const pool = [1, 2, 8];
    const pick = pool[Math.floor(rand01() * pool.length)];
    triggerVoice(pick, strength, panOverride);
    triggerVoice(5, strength * 0.7, panOverride !== null ? -panOverride : null);
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;
    const cfg = liveCfg;

    if (cfg.level <= 0.005) {
      outL.fill(0);
      outR.fill(0);
      return;
    }

    const baseHz = clamp(cfg.baseHz, 80.0, 660.0);
    const drift = clamp(cfg.drift, 0.0, 1.0);
    const shimmer = clamp(cfg.shimmer, 0.0, 1.0);
    const crackAmt = clamp(cfg.crackAmt, 0.0, 1.0);
    const calveAmt = clamp(cfg.calveAmt, 0.0, 1.0);
    const frostHz = clamp(cfg.frostHz, 350.0, 6400.0);
    const echoDecay = clamp(cfg.echoDecay, 0.0, 1.0);
    const chaosRate = clamp(cfg.chaosRate, 0.0, 1.0);
    const space = clamp(cfg.space, 0.0, 1.0);
    const stereoW = clamp(cfg.stereoW, 0.0, 1.0);
    const level = clamp(cfg.level, 0.0, 1.0);

    const pitchScale = baseHz / 196.0;
    const rateMult = 0.8 + chaosRate * 1.25;

    // Sanftes Raum-Bett (langsame modulierende Schichten)
    bedModPh = wrapTwoPi(bedModPh + blockSec * (0.08 + drift * 0.25));
    const bedBreath = 0.5 + 0.5 * Math.sin(bedModPh);
    const fBedL = clamp(baseHz * 0.5 * (0.94 + 0.12 * bedBreath), 35.0, 420.0);
    const fBedR = clamp(baseHz * 0.75 * (0.94 + 0.12 * Math.cos(bedModPh * 0.8)), 45.0, 620.0);
    setBandpass(bedBpL, fBedL * 1.4, 1.4);
    setBandpass(bedBpR, fBedR * 1.4, 1.4);
    const incBedL = TWO_PI * fBedL * invSr;
    const incBedR = TWO_PI * fBedR * invSr;

    for (let idx = 0; idx < voices.length; idx++) {
      const v = voices[idx];
      const sp = specs[idx];

      if (v.burstLeft > 0) {
        v.burstGap -= blockSec;
        if (v.burstGap <= 0.0) {
          v.burstLeft -= 1;
          v.burstGap = randRange(0.025, 0.09);
          v.env = clamp(Math.max(v.env * 0.45, randRange(0.35, 0.85)), 0.25, 0.95);
          v.ph = 0.0;
        }
      }

      let weight = 0.75;
      if (idx === 0 || idx === 2 || idx === 4) weight = 0.50 + 0.75 * calveAmt;
      else if (idx === 1 || idx === 7 || idx === 8) weight = 0.40 + 0.85 * crackAmt;
      else if (idx === 5 || idx === 6) weight = 0.45 + 0.75 * shimmer;
      else if (idx === 3 || idx === 9) weight = 0.50 + 0.65 * (1.0 - drift * 0.2);

      v.timer -= blockSec * rateMult * (0.7 + 0.85 * weight);
      if (v.timer <= 0.0) {
        triggerVoice(idx, randRange(0.5, 1.15) * (0.6 + 0.4 * weight));
        v.timer = randRange(sp.minWait, sp.maxWait) / (0.85 + chaosRate * 0.65);
      }

      v.pan += (v.panTarget - v.pan) * clamp(1.0 - Math.exp(-blockSec * (0.35 + drift * 1.2)), 0.01, 0.5);
    }

    const decays = specs.map((sp) => Math.exp(-blockSec / Math.max(sp.decay * (0.85 + echoDecay * 0.6), 0.025)));

    const voiceMeta = voices.map((v, idx) => {
      const sp = specs[idx];
      const panEff = clamp(v.pan * (0.3 + 0.7 * stereoW), -0.98, 0.98);
      const panNorm = clamp(0.5 + 0.46 * panEff, 0.02, 0.98);
      const gL = Math.cos(panNorm * Math.PI * 0.5);
      const gR = Math.sin(panNorm * Math.PI * 0.5);
      const itd = Math.round(panEff * sr * 0.0012);

      const envShape = Math.pow(clamp(v.env, 0.0, 1.0), 0.65);
      let fCur = sp.f1 + (sp.f0 - sp.f1) * envShape;
      if (idx === 5) fCur = sp.f0 * pitchScale * (0.96 + 0.08 * Math.sin(v.subPh));
      else if (idx === 6) fCur = frostHz * (0.75 + 0.45 * Math.sin(v.subPh));
      else if (idx === 0 || idx === 2 || idx === 4 || idx === 8) {
        fCur = clamp(fCur * Math.pow(pitchScale, 0.55), 34.0, 2600.0);
      } else {
        fCur = clamp(fCur * Math.pow(pitchScale, 0.35), 48.0, 6200.0);
      }

      setBandpass(v.bp, clamp(fCur * (idx === 6 ? 1.0 : 1.4), 45.0, 7500.0), sp.bpQ);

      return {
        inc: TWO_PI * clamp(fCur, 30.0, 8000.0) * invSr,
        subInc: TWO_PI * clamp(fCur * 0.5, 20.0, 4000.0) * invSr,
        gL,
        gR,
        itd,
        gain: sp.gain,
      };
    });

    const lpHz = clamp(1600.0 + shimmer * 4200.0 + frostHz * 0.25, 750.0, 9800.0);
    const lpAlpha = clamp((TWO_PI * lpHz) / (sr + TWO_PI * lpHz), 0.02, 0.85);
    const hpAlpha = clamp(TWO_PI * 22.0 * invSr, 0.0005, 0.03);

    const tapEarlyL = Math.floor(clamp(sr * (0.05 + 0.16 * space), 36, roomLen - 64));
    const tapEarlyR = Math.floor(clamp(sr * (0.09 + 0.22 * space), 36, roomLen - 64));
    const tapMidL  = Math.floor(clamp(sr * (0.35 + 0.60 * space), 80, roomLen - 64));
    const tapMidR  = Math.floor(clamp(sr * (0.48 + 0.72 * space), 80, roomLen - 64));
    const tapLateL = Math.floor(clamp(sr * (0.95 + 1.20 * space), 120, roomLen - 64));
    const tapLateR = Math.floor(clamp(sr * (1.20 + 1.30 * space), 120, roomLen - 64));

    const fb = clamp(0.24 + echoDecay * 0.52 * (0.4 + 0.6 * space), 0.0, 0.74);
    const wet = clamp(0.24 + space * 0.54, 0.0, 0.72);
    const dry = 1.0 - 0.14 * wet;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

          let rmsAcc = 0.0;
      let peakHold = 0.0;

      for (let i = 0; i < frames; i++) {
      bedPhL = wrapTwoPi(bedPhL + incBedL);
      bedPhR = wrapTwoPi(bedPhR + incBedR);
      const bedSigL = stepBiquad(bedBpL, Math.sin(bedPhL + Math.sin(bedPhL * 0.5) * 0.6)) * (0.14 + 0.12 * bedBreath);
      const bedSigR = stepBiquad(bedBpR, Math.sin(bedPhR + Math.sin(bedPhR * 0.5) * 0.6)) * (0.14 + 0.12 * (1.0 - bedBreath));

      let sumL = bedSigL;
      let sumR = bedSigR;

      for (let idx = 0; idx < voices.length; idx++) {
        const v = voices[idx];
        const m = voiceMeta[idx];
        v.env *= decays[idx];
        if (v.env < 0.0005) continue;

        v.ph = wrapTwoPi(v.ph + m.inc);
        v.subPh = wrapTwoPi(v.subPh + m.subInc);

        const e = Math.pow(v.env, 1.15);
        let sig = 0.0;

        if (idx === 0) sig = (Math.sin(v.ph) * 0.7 + Math.sin(v.subPh) * 0.3) * e;
        else if (idx === 1) sig = Math.sin(v.ph + Math.sin(v.subPh) * 1.4) * Math.pow(v.env, 1.4);
        else if (idx === 2) sig = (Math.sin(v.ph) * 0.65 + Math.sin(v.subPh * 1.5) * 0.35) * e;
        else if (idx === 3) sig = Math.sin(v.ph + Math.sin(v.ph * 2.0) * 0.6) * Math.pow(v.env, 1.3);
        else if (idx === 4) sig = (Math.sin(v.ph) * 0.55 + Math.sin(v.ph * 1.015 + v.subPh) * 0.45) * e;
        else if (idx === 5) sig = (Math.sin(v.ph) * 0.7 + Math.sin(v.ph * 2.41) * 0.3) * Math.pow(v.env, 1.2);
        else if (idx === 6) sig = Math.sin(v.ph + Math.sin(v.subPh) * 2.2) * e * 0.65;
        else if (idx === 7) sig = Math.sin(v.ph * 1.8 + v.subPh * 3.1) * Math.pow(v.env, 1.65);
        else if (idx === 8) sig = (Math.sin(v.ph) * 0.6 + Math.sin(v.subPh * 2.0) * 0.4) * e;
        else sig = Math.sin(v.ph + Math.sin(v.ph * 1.5) * 0.5) * Math.pow(v.env, 1.35);

        const filtered = stepBiquad(v.bp, sig) * m.gain;
        const idxL = (roomIdx - Math.max(0, m.itd) + roomLen) % roomLen;
        const idxR = (roomIdx - Math.max(0, -m.itd) + roomLen) % roomLen;
        const refL = roomL[idxL] || 0.0;
        const refR = roomR[idxR] || 0.0;

        sumL += (filtered * 0.75 + refL * 0.25) * m.gL;
        sumR += (filtered * 0.75 + refR * 0.25) * m.gR;
      }

      if (frames > 0) {
        analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
        analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
      }

      const eL = roomL[(roomIdx - tapEarlyL + roomLen) % roomLen] || 0.0;
      const eR = roomR[(roomIdx - tapEarlyR + roomLen) % roomLen] || 0.0;
      const mL = roomL[(roomIdx - tapMidL  + roomLen) % roomLen] || 0.0;
      const mR = roomR[(roomIdx - tapMidR  + roomLen) % roomLen] || 0.0;
      const lL = roomL[(roomIdx - tapLateL + roomLen) % roomLen] || 0.0;
      const lR = roomR[(roomIdx - tapLateR + roomLen) % roomLen] || 0.0;

      const hallL = eL * 0.36 + mL * 0.38 + lL * 0.26;
      const hallR = eR * 0.36 + mR * 0.38 + lR * 0.26;

      roomL[roomIdx] = softClip(sumL * 0.54 + hallR * fb * 0.65 + hallL * fb * 0.35, 0.90);
      roomR[roomIdx] = softClip(sumR * 0.54 + hallL * fb * 0.65 + hallR * fb * 0.35, 0.90);
      roomIdx = (roomIdx + 1) % roomLen;

      const mixL = sumL * dry + hallL * wet;
      const mixR = sumR * dry + hallR * wet;

      outLpL += lpAlpha * (mixL - outLpL);
      outLpR += lpAlpha * (mixR - outLpR);

      outHpL += hpAlpha * (outLpL - outHpL);
      outHpR += hpAlpha * (outLpR - outHpR);

      outL[i] = softClip((outLpL - outHpL * 0.35) * outGain, 0.96);
      outR[i] = softClip((outLpR - outHpR * 0.35) * outGain, 0.96);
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
      const params = (payload && (payload.params || payload.nodeParams || payload.values)) || payload || {};
      const now = Number.isFinite(payload.now) ? payload.now : (Number.isFinite(audioCtx && audioCtx.currentTime) ? audioCtx.currentTime : 0);
      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.5;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);

      if (cvin.gate && !lastCvinGate) {
        triggerGlacierImpulse(clamp(0.8 + cvin.mag * 0.35, 0.45, 1.25), cvin.value);
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({
        now,
        cv0: clamp(cv0 + cvin.value * 0.20, -1.5, 1.5),
        cv1: clamp(cv1 + bEn * 0.25, -1.5, 1.5),
        cv2: clamp(cv2 + bTe * 0.25, -1.5, 1.5),
        cv3: clamp(cv3 + bNo * 0.25, -1.5, 1.5),
        modAmt: clamp(modAmt * 0.35, 0.05, 0.50),
      });

      const baseHz = clamp(
        numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 80, 660, 196) *
          Math.pow(2, clamp(cv0 * 0.22 + cvin.value * 0.12 + bNo * 0.06 + (shaped.n0 - 0.5) * 0.06 * shaped.amt, -0.35, 0.35)),
        80,
        660
      );
      const drift = clamp(
        normParam(params, ['DRIFT', 'drift'], 0.40) + cv1 * 0.10 + bEn * 0.10 + (shaped.n1 - 0.5) * 0.06 * shaped.amt,
        0.0,
        1.0
      );
      const shimmer = clamp(
        normParam(params, ['SHIMMER', 'shimmer'], 0.50) + bNo * 0.10 + (shaped.n2 - 0.5) * 0.06 * shaped.amt,
        0.0,
        1.0
      );
      const crackAmt = clamp(
        normParam(params, ['CRACK_AMT', 'crack_amt', 'crackAmt'], 0.42) + cv2 * 0.12 + cvin.mag * 0.14 + bTe * 0.12 + (shaped.n3 - 0.5) * 0.06 * shaped.amt,
        0.0,
        1.0
      );
      const calveAmt = clamp(
        normParam(params, ['CALVE_AMT', 'calve_amt', 'calveAmt'], 0.48) + cv2 * 0.10 + cvin.mag * 0.10 + bTe * 0.10,
        0.0,
        1.0
      );
      const frostHz = clamp(
        numParam(params, ['FROST_HZ', 'frost_hz', 'frostHz'], 350, 6400, 2400) * (1.0 + cv2 * 0.12 + bNo * 0.08),
        350,
        6400
      );
      const echoDecay = clamp(
        normParam(params, ['ECHO_DECAY', 'echo_decay', 'echoDecay'], 0.55) + cv3 * 0.10 + bEn * 0.08,
        0.0,
        1.0
      );
      const space = clamp(
        normParam(params, ['SPACE', 'space'], 0.68) + cv3 * 0.12 + bNo * 0.10,
        0.0,
        1.0
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.85) + cv3 * 0.10 + bNo * 0.08,
        0.0,
        1.0
      );
      const chaosRate = clamp(
        normParam(params, ['CHAOS_RATE', 'chaos_rate', 'chaosRate'], 0.50) + cv1 * 0.10 + bNo * 0.10,
        0.0,
        1.0
      );
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.70) + (brain.active ? bEn * 0.10 : 0), 0.0, 1.0);

      liveCfg = {
        baseHz,
        drift,
        shimmer,
        crackAmt,
        calveAmt,
        frostHz,
        echoDecay,
        chaosRate,
        space,
        stereoW,
        level,
      };

      const cv1High = Math.abs(cv1) > 0.88;
      if (cv1High && !lastCv1High) {
        triggerGlacierImpulse(randRange(0.6, 0.95), cv0 * 0.5);
      }
      lastCv1High = cv1High;
    },
    getTelemetry() {
      return {
        engine: 'glacier',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'CRACK_IMP' || k === 'CRACK' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT' || k === 'PULSE') {
        triggerGlacierImpulse(randRange(0.75, 1.15));
      }
    },
    onGate() {
      triggerGlacierImpulse(randRange(0.65, 1.05));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
