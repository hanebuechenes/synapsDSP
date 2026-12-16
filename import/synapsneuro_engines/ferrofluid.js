import { createCvShaper } from './cv_util.js';

// Mehrstimmige Liquid- & Ferrofluid-3D-Engine:
// Fließende zähe Schichten, kapillare Gleitbewegungen, magnetische Wirbel,
// zeitliche Modulatoren & 3D-Raumverteilung (ITD/ILD/Raum).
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

function softClip(x, lim = 0.86) {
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
  const safeQ = clamp(q, 0.3, 18.0);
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
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.16, depth: 0.35, maxLfoHz: 1.5 });

  let lastCvinGate = false;
  let liveCfg = {
    fieldHz: 240,
    spikeDens: 0.62,
    viscosity: 0.54,
    fluxMod: 0.58,
    glideAmt: 0.52,
    resoQ: 0.48,
    roomFb: 0.46,
    hpHz: 26,
    space: 0.64,
    stereoW: 0.82,
    level: 0.74,
  };

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const roomLen = Math.max(32768, Math.floor(sr * 1.6));
  const roomL = new Float32Array(roomLen);
  const roomR = new Float32Array(roomLen);
  let roomIdx = 0;

  const voices = [
    { ph: 0.2, ph2: 1.1, glidePh: 0.4, azPh: 0.4, elPh: 0.9, dropEnv: 0.65, lp: 0.0, lp2: 0.0, bp: makeBiquad(sr) },
    { ph: 1.7, ph2: 2.6, glidePh: 1.9, azPh: 2.2, elPh: 1.5, dropEnv: 0.75, lp: 0.0, lp2: 0.0, bp: makeBiquad(sr) },
    { ph: 3.1, ph2: 0.5, glidePh: 3.4, azPh: 3.9, elPh: 2.8, dropEnv: 0.55, lp: 0.0, lp2: 0.0, bp: makeBiquad(sr) },
    { ph: 4.6, ph2: 3.8, glidePh: 4.8, azPh: 5.1, elPh: 4.2, dropEnv: 0.65, lp: 0.0, lp2: 0.0, bp: makeBiquad(sr) },
  ];

  // Zeitliche Modulatoren für fließendes Ferrofluid (langsame Schichten + kapillare Wirbel)
  let fieldLfoSlow = rand01() * TWO_PI;
  let fieldLfoMid = rand01() * TWO_PI;
  let wobbleWalk = 0.0;
  let eventAccum = 0.0;
  let nextEventAt = 0.16;
  let spikePulse = 0.55;
  let ripplePulse = 0.60;
  let outLpL = 0.0;
  let outLpR = 0.0;
  let outHpL = 0.0;
  let outHpR = 0.0;
  let lastGateHigh = false;
  let lastFluidFlow = 0.0;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  function triggerFlux(strength = 1.0) {
    const s = clamp(strength, 0.2, 1.35);
    const vPick = Math.floor(rand01() * voices.length);
    voices[vPick].dropEnv = clamp(Math.max(voices[vPick].dropEnv * 0.45, s), 0.3, 1.0);
    spikePulse = clamp(spikePulse * 0.45 + s * 0.80, 0.15, 1.0);
    ripplePulse = clamp(ripplePulse * 0.45 + s * 0.85, 0.2, 1.0);
    nextEventAt = clamp(0.08 + rand01() * 0.45, 0.05, 0.85);
  }

  triggerFlux(0.95);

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

    const fieldHz = clamp(cfg.fieldHz, 35.0, 1800.0);
    const spikeDens = clamp(cfg.spikeDens, 0.0, 1.0);
    const viscosity = clamp(cfg.viscosity, 0.0, 1.0);
    const fluxMod = clamp(cfg.fluxMod, 0.0, 1.0);
    const space = clamp(cfg.space, 0.0, 1.0);
    const stereoW = clamp(cfg.stereoW, 0.0, 1.0);
    const level = clamp(cfg.level, 0.0, 1.0);

    // Zeitliche Modulatoren: langsame zähe Dünung + fließende kapillare Gleitwellen
    fieldLfoSlow = wrapTwoPi(fieldLfoSlow + TWO_PI * (0.06 + fluxMod * 0.28) * blockSec);
    fieldLfoMid = wrapTwoPi(fieldLfoMid + TWO_PI * (0.22 + fluxMod * 1.35 + (1.0 - viscosity) * 0.8) * blockSec);
    const slowMod = Math.sin(fieldLfoSlow);
    const midMod = Math.sin(fieldLfoMid);

    const glideAmt = clamp(cfg.glideAmt, 0.0, 1.0);
    const resoQNorm = clamp(cfg.resoQ, 0.0, 1.0);
    const roomFbNorm = clamp(cfg.roomFb, 0.0, 1.0);
    const hpHzVal = clamp(cfg.hpHz, 20.0, 240.0);

    const walkTarget = clamp(wobbleWalk + randSigned() * (0.14 + 0.42 * fluxMod) * Math.sqrt(blockSec * 10.0), -1.0, 1.0);
    wobbleWalk += (walkTarget - wobbleWalk) * clamp(1.0 - Math.exp(-blockSec / Math.max(0.025 + viscosity * 0.24, 0.015)), 0.02, 0.75);
    const fluidFlow = slowMod * 0.50 + midMod * 0.35 + wobbleWalk * 0.35;
    lastFluidFlow = fluidFlow;

    eventAccum += blockSec * (0.50 + fluxMod * 3.0 + (1.0 - viscosity) * 1.0);
    if (eventAccum >= nextEventAt) {
      eventAccum = 0.0;
      triggerFlux(0.45 + 0.60 * rand01());
    }

    // Zähigkeit: mehr Fluid-Trägheit und weiches Ineinanderfließen der Schichten
    const viscTau = 0.0005 + Math.pow(viscosity, 1.35) * 0.018;
    const viscAlpha = clamp(1.0 - Math.exp(-blockSec / Math.max(viscTau, 0.0003)), 0.01, 0.88);

    const dropTau = 0.06 + viscosity * 0.65 + (1.0 - fluxMod) * 0.18;
    const dropDecay = Math.exp(-blockSec / Math.max(dropTau, 0.04));
    const spikeDecay = Math.exp(-blockSec / Math.max(0.025 + (1.0 - viscosity) * 0.16, 0.015));

    const ratios = [0.5, 1.0, 1.5, 2.0];
    const modRatios = [1.5, 2.0, 2.5, 3.0];

    const voiceMeta = voices.map((v, idx) => {
      v.glidePh = wrapTwoPi(v.glidePh + TWO_PI * (0.12 + idx * 0.07 + fluxMod * 0.55) * blockSec);
      v.azPh = wrapTwoPi(v.azPh + TWO_PI * (0.04 + idx * 0.02 + fluxMod * 0.12) * blockSec);
      v.elPh = wrapTwoPi(v.elPh + TWO_PI * (0.03 + idx * 0.015 + fluxMod * 0.09) * blockSec);

      const az = Math.sin(v.azPh + fluidFlow * 0.25) * (0.35 + stereoW * 0.95);
      const depth = 0.5 + 0.5 * Math.cos(v.azPh);
      const elev = Math.sin(v.elPh);

      const itdSamples = Math.round(clamp(az, -1.0, 1.0) * sr * 0.0008);
      const pan = clamp(0.5 + 0.44 * clamp(az, -1.0, 1.0), 0.04, 0.96);
      const gL = Math.cos(pan * Math.PI * 0.5) * (0.58 + 0.42 * depth);
      const gR = Math.sin(pan * Math.PI * 0.5) * (0.58 + 0.42 * depth);

      // Fließendes Glissando / Kapillar-Gleiten wie im Original-Charakter
      const glideCurve = Math.sin(v.glidePh) * 0.65 + slowMod * 0.35;
      const glideFactor = Math.pow(2.0, glideCurve * (0.04 + 0.34 * glideAmt * (0.4 + 0.6 * fluxMod)) * (0.4 + 0.6 * v.dropEnv));
      const fV = clamp(fieldHz * ratios[idx] * glideFactor * (1.0 + wobbleWalk * 0.015), 24.0, 3200.0);
      const fM = clamp(fV * modRatios[idx] * (0.9 + 0.25 * midMod * fluxMod), 40.0, 6800.0);

      const bpFreq = clamp(fV * (1.4 + spikeDens * 2.2 + elev * 0.35 + fluidFlow * 0.35), 70.0, 5200.0);
      const bpQ = clamp(1.0 + viscosity * 3.2 + resoQNorm * 5.2 + spikeDens * 1.2, 0.8, 12.0);
      setBandpass(v.bp, bpFreq, bpQ);

      return {
        incV: TWO_PI * fV * invSr,
        incM: TWO_PI * fM * invSr,
        itdSamples,
        gL,
        gR,
        elev,
      };
    });

    const outLpHz = clamp(850.0 + spikeDens * 6400.0 + ripplePulse * 1400.0 + fluidFlow * 750.0, 350.0, 10500.0);
    const outLpAlpha = clamp((TWO_PI * outLpHz) / (sr + TWO_PI * outLpHz), 0.01, 0.88);
    const outHpAlpha = clamp(TWO_PI * hpHzVal * invSr, 0.0005, 0.16);

    const tapEarlyL = Math.floor(clamp(sr * (0.03 + 0.14 * space), 24, roomLen - 64));
    const tapEarlyR = Math.floor(clamp(sr * (0.055 + 0.19 * space), 24, roomLen - 64));
    const tapLateL = Math.floor(clamp(sr * (0.22 + 0.62 * space), 64, roomLen - 64));
    const tapLateR = Math.floor(clamp(sr * (0.31 + 0.78 * space), 64, roomLen - 64));

    const fb = clamp(0.12 + space * 0.28 * (0.4 + 0.6 * viscosity) + 0.28 * roomFbNorm, 0.0, 0.66);
    const wet = clamp(0.16 + space * 0.56, 0.0, 0.66);
    const dry = 1.0 - 0.15 * wet;
    // Pegel wie bei den angepassten Engines
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
      spikePulse *= spikeDecay;
      ripplePulse *= dropDecay;

      let mixV_L = 0.0;
      let mixV_R = 0.0;

      for (let vIdx = 0; vIdx < voices.length; vIdx++) {
        const v = voices[vIdx];
        const m = voiceMeta[vIdx];

        v.dropEnv *= dropDecay;
        v.ph = wrapTwoPi(v.ph + m.incV);
        v.ph2 = wrapTwoPi(v.ph2 + m.incM);

        // Flüssige FM/Phasen-Schichtung: weich, zäh und wogend
        const fmDepth = (0.35 + 0.95 * fluxMod) * (0.4 + 0.6 * v.dropEnv);
        const liquidWave = Math.sin(v.ph + Math.sin(v.ph2) * fmDepth);
        const capillary = Math.sin(v.ph2 + liquidWave * (1.1 + 0.8 * viscosity)) * (0.18 + 0.34 * fluxMod);

        // Weichere Ferrofluid-Spitzen statt scharfer Kanten
        const spikePow = 1.6 + (1.0 - viscosity) * 1.8;
        const spikeShape = Math.pow(Math.abs(Math.sin(v.ph2 * 1.5 + liquidWave * 1.4)), spikePow);
        const ferroSpike = (spikeShape * 2.0 - 1.0) * (0.08 + 0.34 * spikeDens * (0.25 + 0.75 * v.dropEnv));

        // Sehr dezente Tropfen-Impulse ohne Rausch-Kratzen
        const microHit = (rand01() < (0.00015 + Math.pow(spikeDens, 1.5) * 0.004 * (0.2 + 0.8 * spikePulse)))
          ? randSigned() * 0.25 * spikeDens * (1.0 - viscosity * 0.5)
          : 0.0;

        const rawVoice = softClip((liquidWave * 0.64 + capillary + ferroSpike + microHit) * (0.55 + 0.45 * v.dropEnv), 0.84);

        v.lp += viscAlpha * (rawVoice - v.lp);
        const viscousBody = rawVoice * (1.0 - viscosity * 0.74) + v.lp * (0.26 + viscosity * 0.74);

        const resBody = stepBiquad(v.bp, viscousBody) * (0.34 + 0.32 * spikeDens);
        const voiceOut = softClip((viscousBody * 0.74 + resBody) * (0.52 / voices.length), 0.82);

        const idxL = (roomIdx - Math.max(0, m.itdSamples) + roomLen) % roomLen;
        const idxR = (roomIdx - Math.max(0, -m.itdSamples) + roomLen) % roomLen;
        const dlyL = roomL[idxL] || 0.0;
        const dlyR = roomR[idxR] || 0.0;

        const elevBalance = 1.0 + m.elev * 0.12 * stereoW;
        mixV_L += (voiceOut * 0.72 + dlyL * 0.28) * m.gL * elevBalance;
        mixV_R += (voiceOut * 0.72 + dlyR * 0.28) * m.gR * (2.0 - elevBalance);
      }

      const rEarlyL = roomL[(roomIdx - tapEarlyL + roomLen) % roomLen] || 0.0;
      const rEarlyR = roomR[(roomIdx - tapEarlyR + roomLen) % roomLen] || 0.0;
      const rLateL = roomL[(roomIdx - tapLateL + roomLen) % roomLen] || 0.0;
      const rLateR = roomR[(roomIdx - tapLateR + roomLen) % roomLen] || 0.0;

      const hallL = rEarlyL * 0.42 + rLateL * 0.58;
      const hallR = rEarlyR * 0.42 + rLateR * 0.58;

      roomL[roomIdx] = softClip(mixV_L * 0.56 + hallR * fb * 0.7 + hallL * fb * 0.3, 0.82);
      roomR[roomIdx] = softClip(mixV_R * 0.56 + hallL * fb * 0.7 + hallR * fb * 0.3, 0.82);
      roomIdx = (roomIdx + 1) % roomLen;

      const combL = mixV_L * dry + hallL * wet;
      const combR = mixV_R * dry + hallR * wet;

      outLpL += outLpAlpha * (combL - outLpL);
      outLpR += outLpAlpha * (combR - outLpR);

      outHpL += outHpAlpha * (outLpL - outHpL);
      outHpR += outHpAlpha * (outLpR - outHpR);

      const sOutL = softClip((outLpL - outHpL * 0.35) * outGain, 0.90);
      const sOutR = softClip((outLpR - outHpR * 0.35) * outGain, 0.90);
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

  proc.connect(out || audioCtx.destination);

  return {
    update(payload = {}) {
      const params = (payload && (payload.params || payload.nodeParams || payload.values)) || payload || {};
      const now = Number.isFinite(payload.now) ? payload.now : (Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0);
      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.5;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);

      if (cvin.gate && !lastCvinGate) {
        triggerFlux(clamp(0.85 + cvin.mag * 0.30, 0.5, 1.3));
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({
        now,
        cv0: clamp(cv0 + cvin.value * 0.25, -1.5, 1.5),
        cv1: clamp(cv1 + bEn * 0.30, -1.5, 1.5),
        cv2: clamp(cv2 + bTe * 0.30, -1.5, 1.5),
        cv3: clamp(cv3 + bNo * 0.30, -1.5, 1.5),
        modAmt: clamp(modAmt * 0.45, 0.05, 0.65),
      });

      const fieldHz = clamp(
        numParam(params, ['FIELD_HZ', 'field_hz', 'fieldHz'], 35, 1800, 240) *
          Math.pow(2, clamp(cv0 * 0.32 + cvin.value * 0.14 + bNo * 0.08 + (shaped.n0 - 0.5) * 0.08 * shaped.amt, -0.55, 0.55)),
        35,
        1800
      );

      const spikeDens = clamp(
        normParam(params, ['SPIKE_DENS', 'spike_dens', 'spikeDens'], 0.62) + cv1 * 0.14 + cvin.mag * 0.10 + bTe * 0.12 + (shaped.n1 - 0.5) * 0.08 * shaped.amt,
        0.0,
        1.0
      );
      const viscosity = clamp(
        normParam(params, ['VISCOSITY', 'viscosity'], 0.54) + cv2 * 0.12 + bEn * 0.10 + (shaped.n2 - 0.5) * 0.08 * shaped.amt,
        0.0,
        1.0
      );
      const fluxMod = clamp(
        normParam(params, ['FLUX_MOD', 'flux_mod', 'fluxMod'], 0.58) + cv1 * 0.10 + bNo * 0.12 + (shaped.n2 - 0.5) * 0.08 * shaped.amt,
        0.0,
        1.0
      );

      const space = clamp(
        normParam(params, ['SPACE', 'space'], 0.64) + cv3 * 0.14 + bTe * 0.08 + (shaped.n3 - 0.5) * 0.08 * shaped.amt,
        0.0,
        1.0
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.82) + cv3 * 0.12 + bNo * 0.08,
        0.0,
        1.0
      );
      const glideAmt = clamp(
        normParam(params, ['GLIDE_AMT', 'glide_amt', 'glideAmt'], 0.52) + cv1 * 0.10 + bNo * 0.12,
        0.0,
        1.0
      );
      const resoQ = clamp(
        normParam(params, ['RESO_Q', 'reso_q', 'resoQ'], 0.48) + cv2 * 0.12 + bTe * 0.10,
        0.0,
        1.0
      );
      const roomFb = clamp(
        normParam(params, ['ROOM_FB', 'room_fb', 'roomFb'], 0.46) + cv3 * 0.10 + bNo * 0.10,
        0.0,
        1.0
      );
      const hpHz = clamp(
        numParam(params, ['HP_HZ', 'hp_hz', 'hpHz'], 20, 240, 26) * (1.0 + bTe * 0.10),
        20,
        240
      );
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0.0, 1.0);

      liveCfg = {
        fieldHz,
        spikeDens,
        viscosity,
        fluxMod,
        glideAmt,
        resoQ,
        roomFb,
        hpHz,
        space,
        stereoW,
        level,
      };

      const gate = payload.gate ?? 0;
      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerFlux(clamp(0.90 + cvin.mag * 0.25, 0.5, 1.3));
      }
      lastGateHigh = gateHigh;
    },
    getTelemetry() {
      return {
        engine: 'ferrofluid',
        ripplePulse: Number(clamp(ripplePulse, 0, 1).toFixed(4)),
        spikePulse: Number(clamp(spikePulse, 0, 1).toFixed(4)),
        fluidFlow: Number(clamp(lastFluidFlow, -1, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          fluidFlow: Number(clamp(lastFluidFlow, -1, 1).toFixed(4)),
        },
        cvOut: Number(clamp(lastFluidFlow * 0.65 + ripplePulse * 0.35, -1, 1).toFixed(4)),
        gateOut: (ripplePulse > 0.5 || spikePulse > 0.55) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'FLUX_TRG' || k === 'FLUX' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerFlux(1.1);
      }
    },
    onGate() {
      triggerFlux(1.0);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
