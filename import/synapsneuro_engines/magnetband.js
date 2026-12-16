import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von magnetband.cpp ins 3D-Raum- & Atmosphären-Setup:
// Wow & Flutter, Bandsättigung, Splice-Impulse, Band-Loop-Echo & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['toneHz', 'wowFlt', 'satDrive', 'hissLp', 'hissAmt', 'flutterSpd', 'loopFb', 'loopSp', 'stereoW', 'level'];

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
      toneHz: 130,
      wowFlt: 0.48,
      satDrive: 0.52,
      hissLp: 2100,
      hissAmt: 0.42,
      flutterSpd: 0.46,
      loopFb: 0.40,
      loopSp: 0.62,
      stereoW: 0.75,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const tapeLen = Math.max(24576, Math.floor(sr * 1.5));
  const tapeL = new Float32Array(tapeLen);
  const tapeR = new Float32Array(tapeLen);
  let tapeIdx = 0;

  let wowPhase = randRange(0, TWO_PI);
  let flutterPhase = randRange(0, TWO_PI);
  let dronePhase = randRange(0, TWO_PI);
  let slowPhase = randRange(0, TWO_PI);
  let spliceEnv = 0.0;
  let spliceAz = randSigned() * 0.8;
  let spliceEl = randSigned() * 0.7;

  let lpL = 0.0;
  let lpR = 0.0;

  function triggerSplice(strength = 1.0) {
    spliceEnv = clamp(Math.max(spliceEnv * 0.35, strength * randRange(0.7, 1.25)), 0.25, 1.0);
    spliceAz = randRange(-0.95, 0.95);
    spliceEl = randRange(-0.8, 0.8);
  }

  triggerSplice(0.65);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const toneHz = clamp(smoother.get('toneHz'), 65.0, 440.0);
    const wowNorm = clamp(smoother.get('wowFlt'), 0.0, 1.0);
    const satNorm = clamp(smoother.get('satDrive'), 0.0, 1.0);
    const hissLpHz = clamp(smoother.get('hissLp'), 400.0, 4200.0);
    const hissAmt = clamp(smoother.get('hissAmt'), 0.0, 1.0);
    const flutterSpd = clamp(smoother.get('flutterSpd'), 0.0, 1.0);
    const loopFbNorm = clamp(smoother.get('loopFb'), 0.0, 1.0);
    const loopNorm = clamp(smoother.get('loopSp'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    slowPhase = wrapTwoPi(slowPhase + TWO_PI * (0.012 + 0.05 * wowNorm + randSigned() * 0.004) * blockSec);
    wowPhase = wrapTwoPi(wowPhase + TWO_PI * (0.4 + wowNorm * 2.2) * blockSec);
    flutterPhase = wrapTwoPi(flutterPhase + TWO_PI * (4.0 + flutterSpd * 24.0) * blockSec);

    const slowDrift = Math.sin(slowPhase);
    const wowMod = Math.sin(wowPhase) * (0.016 * wowNorm);
    const fltMod = Math.sin(flutterPhase) * (0.008 * (0.4 + 0.8 * flutterSpd) * wowNorm);

    const inc = TWO_PI * toneHz * (1.0 + wowMod + fltMod + 0.006 * slowDrift) * invSr;
    const spliceDecay = Math.exp(-blockSec / 0.014);
    const lpAlpha = clamp(TWO_PI * (hissLpHz * (0.85 + 0.3 * slowDrift)) * invSr, 0.02, 0.80);

    const tapL = Math.floor(clamp(sr * (0.055 + 0.18 * loopNorm), 24, tapeLen - 32));
    const tapR = Math.floor(clamp(sr * (0.088 + 0.24 * loopNorm), 24, tapeLen - 32));
    const fb = clamp(0.12 + 0.20 * loopNorm + 0.30 * loopFbNorm, 0.0, 0.62);
    const wet = clamp(0.14 + 0.40 * loopNorm, 0.0, 0.56);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.2 + 0.45 * stereoNorm;
    const driveGain = 1.0 + satNorm * 2.4;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp(spliceAz * (0.2 + stereoNorm * 0.95), -1.0, 1.0);
    const elev = 1.0 + spliceEl * 0.12 * stereoNorm;
    const itd = Math.round(az * sr * 0.00075);

    for (let i = 0; i < frames; i++) {
      dronePhase = wrapTwoPi(dronePhase + inc);
      spliceEnv *= spliceDecay;

      const raw = Math.sin(dronePhase) * 0.34 + randSigned() * (0.015 + 0.075 * hissAmt) * (0.4 + 0.6 * satNorm) * randRange(0.75, 1.25);
      const tapeSig = softClip(raw * driveGain, 0.65) * 0.35;
      const splice = randSigned() * spliceEnv * 0.25 * randRange(0.7, 1.2);

      const idxItdL = (tapeIdx - Math.max(0, itd) + tapeLen) % tapeLen;
      const idxItdR = (tapeIdx - Math.max(0, -itd) + tapeLen) % tapeLen;
      const dItdL = (tapeL[idxItdL] || 0.0) * 0.14;
      const dItdR = (tapeR[idxItdR] || 0.0) * 0.14;

      const sL = ((tapeSig + splice) * (0.5 - spread * 0.5) + dItdL) * elev;
      const sR = ((tapeSig + splice) * (0.5 + spread * 0.5) + dItdR) * (2.0 - elev);

      const idxL = (tapeIdx - tapL + tapeLen) % tapeLen;
      const idxR = (tapeIdx - tapR + tapeLen) % tapeLen;
      const dL = tapeL[idxL] || 0.0;
      const dR = tapeR[idxR] || 0.0;

      tapeL[tapeIdx] = softClip(sL * 0.46 + dR * fb * 0.8 + dL * fb * 0.2, 0.66);
      tapeR[tapeIdx] = softClip(sR * 0.46 + dL * fb * 0.8 + dR * fb * 0.2, 0.66);
      tapeIdx = (tapeIdx + 1) % tapeLen;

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
      if (cvin.gate && !lastCvinGate && typeof triggerSplice === 'function') {
        triggerSplice(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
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
        toneHz: clamp(
          numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 65, 440, 130) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.10, -0.35, 0.35)),
          65,
          440
        ),
        wowFlt: clamp(normParam(params, ['WOW_FLT', 'wow_flt', 'wowFlt'], 0.48) + 0.08 * (shaped.n1 - 0.5) + bNo * 0.25 + cvin.mag * 0.10, 0, 1),
        satDrive: clamp(normParam(params, ['SAT_DRIVE', 'sat_drive', 'satDrive'], 0.52) + 0.08 * (shaped.n2 - 0.5) + bTe * 0.25, 0, 1),
        hissLp: clamp(numParam(params, ['HISS_LP', 'hiss_lp', 'hissLp'], 400, 4200, 2100) * (1.0 + 0.2 * (shaped.n3 - 0.5) + bTe * 0.20), 400, 4200),
        hissAmt: clamp(normParam(params, ['HISS_AMT', 'hiss_amt', 'hissAmt'], 0.42) + cv2 * 0.10 + bNo * 0.10, 0, 1),
        flutterSpd: clamp(normParam(params, ['FLUTTER_SPD', 'flutter_spd', 'flutterSpd'], 0.46) + bTe * 0.12, 0, 1),
        loopFb: clamp(normParam(params, ['LOOP_FB', 'loop_fb', 'loopFb'], 0.40) + bNo * 0.10, 0, 1),
        loopSp: clamp(normParam(params, ['LOOP_SP', 'loop_sp', 'loopSp'], 0.62) + bEn * 0.25, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerSplice(randRange(0.80, 1.15));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        triggerSplice(randRange(0.7, 1.15));
      }
    },
    getTelemetry() {
      return {
        engine: 'magnetband',
        spliceEnv: Number(clamp(spliceEnv, 0, 1).toFixed(4)),
        wowPhase: Number(wowPhase.toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          spliceEnv: Number(clamp(spliceEnv, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(wowPhase) * 0.6 + spliceEnv * 0.4, -1, 1).toFixed(4)),
        gateOut: spliceEnv > 0.5 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'SPLICE' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerSplice(randRange(0.85, 1.25));
      }
    },
    onGate() {
      triggerSplice(randRange(0.8, 1.15));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
