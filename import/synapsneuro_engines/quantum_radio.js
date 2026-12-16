import { createCvShaper, createParamSmoother } from './cv_util.js';

const QR_TWO_PI = Math.PI * 2;
const NUMBER_NOTES_HZ = [
  392.00, 440.00, 349.23, 293.66,
  392.00, 523.25, 440.00, 196.00
];
const PARAM_KEYS = [
  'tuning', 'fading', 'cwRtty', 'ssbVox',
  'staticAmt', 'numStn', 'bandBw', 'space',
  'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % QR_TWO_PI;
  if (x < 0) x += QR_TWO_PI;
  return x;
}

function levelSoftLimit(x, ceiling) {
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
      tuning: 0.36,
      fading: 0.54,
      cwRtty: 0.46,
      ssbVox: 0.40,
      staticAmt: 0.38,
      numStn: 0.44,
      bandBw: 0.58,
      space: 0.48,
      stereoW: 0.75,
      level: 0.65,
    },
    0.015
  );

  let rngState = 0x51a79c3d >>> 0;
  function rand01() {
    rngState = (1664525 * rngState + 1013904223) >>> 0;
    return rngState / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  let fadePhaseA = 0.3;
  let fadePhaseB = 2.1;
  let cwPhase = 0.0;
  let cwEnv = 0.0;
  let cwTimer = 0.05;
  let cwBurstsLeft = 3;

  let rttyPhase = 0.0;
  let rttyTimer = 0.02;
  let rttyBit = 0;

  let ssbPhase = 0.0;
  let ssbFormLp = 0.0;
  let ssbEnv = 0.25;

  let numPhase = 0.0;
  let numEnv = 0.35;
  let numTimer = 0.12;
  let numStepIdx = 0;
  let pingEnv = 0.20;

  let lastQsbFade = 1.0;
  let lastStationPeak = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;
  let lastRms = 0.0;
  let lastPeak = 0.0;

  let lpL = 0.0;
  let lpR = 0.0;

  const echoLen = Math.max(8192, Math.floor(sr * 0.22));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerSignalPing(strength = 0.80) {
    const s = clamp(strength, 0.1, 1.0);
    pingEnv = Math.max(pingEnv, s);
    cwBurstsLeft = 3 + Math.floor(rand01() * 5.0);
    cwTimer = 0.01;
    numEnv = Math.max(numEnv, 0.70 * s);
    ssbEnv = Math.max(ssbEnv, 0.65 * s);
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

    const tuneNorm = clamp(smoother.get('tuning'), 0.0, 1.0);
    const fadeNorm = clamp(smoother.get('fading'), 0.0, 1.0);
    const cwNorm = clamp(smoother.get('cwRtty'), 0.0, 1.0);
    const ssbNorm = clamp(smoother.get('ssbVox'), 0.0, 1.0);
    const staticNorm = clamp(smoother.get('staticAmt'), 0.0, 1.0);
    const numNorm = clamp(smoother.get('numStn'), 0.0, 1.0);
    const bwNorm = clamp(smoother.get('bandBw'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const virtualFreqMhz = 3.5 + tuneNorm * 15.0;
    const stationPeak = Math.pow(0.5 + 0.5 * Math.cos(tuneNorm * 37.69911), 4.0);
    lastStationPeak = stationPeak;

    fadePhaseA = wrapTwoPi(fadePhaseA + QR_TWO_PI * (0.08 + fadeNorm * 0.65) * blockSec);
    fadePhaseB = wrapTwoPi(fadePhaseB + QR_TWO_PI * (0.19 + fadeNorm * 1.15) * blockSec);

    const qsbFade = clamp(
      1.0 - fadeNorm * (0.45 - 0.25 * Math.sin(fadePhaseA) - 0.20 * Math.cos(fadePhaseB)),
      0.15,
      1.15
    );
    lastQsbFade = qsbFade;

    cwTimer -= blockSec;
    if (cwTimer <= 0.0) {
      if (cwBurstsLeft > 0) {
        cwEnv = 0.85;
        cwTimer = 0.045 + rand01() * 0.13;
        cwBurstsLeft--;
      } else {
        cwEnv *= 0.25;
        cwTimer = 0.22 + rand01() * (0.75 * (1.0 - cwNorm * 0.6));
        if (rand01() < (0.25 + cwNorm * 0.65)) {
          cwBurstsLeft = 2 + Math.floor(rand01() * 5.0);
        }
      }
    }

    rttyTimer -= blockSec;
    if (rttyTimer <= 0.0) {
      rttyTimer = 0.022 + (1.0 - tuneNorm) * 0.012;
      rttyBit = rand01() < 0.5 ? 1 : 0;
    }

    ssbEnv += (0.5 + 0.5 * Math.sin(fadePhaseB * 2.3 + tuneNorm * 12.0) - ssbEnv) * clamp(8.0 * blockSec, 0.0, 0.4);
    ssbEnv = clamp(ssbEnv * (0.45 + 0.55 * stationPeak), 0.0, 1.0);

    numTimer -= blockSec;
    if (numTimer <= 0.0) {
      numTimer = 0.28 + (1.0 - cwNorm) * 0.14;
      numStepIdx = (numStepIdx + 1) % 8;
      numEnv = 0.85 * (0.45 + 0.55 * stationPeak);
    }

    pingEnv *= clamp(1.0 - 2.2 * blockSec, 0.70, 0.9995);
    if (Math.abs(pingEnv) < 1e-12) pingEnv = 0.0;

    const cwHz = 560.0 + ((virtualFreqMhz * 97.0) % 420.0);
    const rttyHz = rttyBit !== 0 ? 1120.0 : 950.0;
    const numHz = NUMBER_NOTES_HZ[numStepIdx] * (0.94 + 0.12 * stationPeak);

    const bwHz = clamp(350.0 + bwNorm * 3800.0, 220.0, 6500.0);
    const lpAlpha = clamp((QR_TWO_PI * bwHz) / (sr + QR_TWO_PI * bwHz), 0.005, 0.85);

    const echoTapL = Math.floor(clamp(sr * (0.045 + 0.055 * spaceNorm), 32.0, echoLen - 16));
    const echoTapR = Math.floor(clamp(sr * (0.070 + 0.065 * spaceNorm), 32.0, echoLen - 16));
    const echoFb = clamp(0.12 + 0.30 * spaceNorm, 0.0, 0.45);
    const echoWet = clamp(0.08 + 0.34 * spaceNorm, 0.0, 0.45);
    const dry = 1.0 - 0.25 * echoWet;

    const cwDec = Math.exp(-1.0 / Math.max(0.035 * sr, 1.0));
    const numDec = Math.exp(-1.0 / Math.max(0.220 * sr, 1.0));
    const pingBoost = 1.0 + pingEnv * 0.65;
    const pan = clamp(0.5 + 0.42 * Math.sin(fadePhaseA) * stereoNorm, 0.05, 0.95);
    const panL = (1.0 - pan) * 1.35;
    const panR = pan * 1.35;

    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
    let sumSq = 0.0;
    let peakVal = 0.0;

    for (let i = 0; i < frames; i++) {
      const white = randSigned();
      const crackle = rand01() < (0.0012 + staticNorm * 0.008) ? (randSigned() * 0.9) : 0.0;
      const sigStatic = (white * 0.25 + crackle) * (0.12 + 0.88 * staticNorm);

      cwPhase += QR_TWO_PI * cwHz * invSr;
      if (cwPhase >= QR_TWO_PI) cwPhase -= QR_TWO_PI;
      cwEnv *= cwDec;

      rttyPhase += QR_TWO_PI * rttyHz * invSr;
      if (rttyPhase >= QR_TWO_PI) rttyPhase -= QR_TWO_PI;

      const sigCwRtty = (Math.sin(cwPhase) * cwEnv * 0.45 + Math.sin(rttyPhase) * 0.16) * cwNorm;

      ssbPhase += QR_TWO_PI * (115.0 + 45.0 * Math.sin(fadePhaseA * 3.0)) * invSr;
      if (ssbPhase >= QR_TWO_PI) ssbPhase -= QR_TWO_PI;
      const voxPulse = ssbPhase < 0.35 ? (white * 0.85) : (white * 0.12);
      const formantHz = 480.0 + 620.0 * (0.5 + 0.5 * Math.sin(fadePhaseB * 1.7));
      const fAlpha = clamp((QR_TWO_PI * formantHz) / (sr + QR_TWO_PI * formantHz), 0.005, 0.6);
      ssbFormLp += fAlpha * (voxPulse - ssbFormLp);
      const sigSsb = (voxPulse - ssbFormLp * 0.65) * ssbEnv * ssbNorm * 0.75;

      numPhase += QR_TWO_PI * numHz * invSr;
      if (numPhase >= QR_TWO_PI) numPhase -= QR_TWO_PI;
      numEnv *= numDec;
      const gongHarm = Math.sin(numPhase * 2.0) * 0.25 + Math.sin(numPhase * 2.76) * 0.12;
      const sigNum = (Math.sin(numPhase) * 0.75 + gongHarm) * numEnv * numNorm * 0.32;

      const mono = (sigStatic + (sigCwRtty + sigSsb + sigNum) * qsbFade * pingBoost) * 0.85;
      const inL = mono * panL;
      const inR = mono * panR;

      const idxL = (echoIdx - echoTapL + echoLen) % echoLen;
      const idxR = (echoIdx - echoTapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = levelSoftLimit(inL * 0.45 + dR * echoFb, 0.65);
      echoR[echoIdx] = levelSoftLimit(inR * 0.45 + dL * echoFb, 0.65);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * ((inL * dry + dL * echoWet) - lpL);
      lpR += lpAlpha * ((inR * dry + dR * echoWet) - lpR);

      const yL = levelSoftLimit(lpL * outGain, 0.90);
      const yR = levelSoftLimit(lpR * outGain, 0.90);
      outL[i] = yL;
      outR[i] = yR;

      const monoOut = 0.5 * (yL + yR);
      sumSq += monoOut * monoOut;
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
      const tuning = normParam(params, ['TUNING', 'tuning'], 0.36);
      const fading = normParam(params, ['FADING', 'fading'], 0.54);
      const cwRtty = normParam(params, ['CW_RTTY', 'cw_rtty', 'cwRtty'], 0.46);
      const ssbVox = normParam(params, ['SSB_VOX', 'ssb_vox', 'ssbVox'], 0.40);
      const staticAmt = normParam(params, ['STATIC', 'static', 'staticAmt'], 0.38);
      const numStn = normParam(params, ['NUM_STN', 'num_stn', 'numStn'], 0.44);
      const bandBw = normParam(params, ['BAND_BW', 'band_bw', 'bandBw'], 0.58);
      const space = normParam(params, ['SPACE', 'space'], 0.48);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.65) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        tuning: clamp(tuning + 0.30 * shaped.c0 + bNo * 0.25 + cvin.value * 0.10, 0, 1),
        fading: clamp(fading + 0.25 * shaped.c1 + bEn * 0.20, 0, 1),
        cwRtty: clamp(cwRtty + 0.25 * (shaped.n1 - 0.5) + bTe * 0.25, 0, 1),
        ssbVox: clamp(ssbVox + 0.25 * shaped.c2 + bNo * 0.20, 0, 1),
        staticAmt: clamp(staticAmt + 0.20 * (shaped.n2 - 0.5) + bTe * 0.25 + cvin.mag * 0.10, 0, 1),
        numStn: clamp(numStn + 0.25 * shaped.c3 + bNo * 0.25, 0, 1),
        bandBw: clamp(bandBw + 0.20 * shaped.c2 + bTe * 0.20, 0, 1),
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + bNo * 0.15, 0, 1),
        level,
      });

      const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerSignalPing(0.80);
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerSignalPing(0.80);
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const tuneNorm = clamp(smoother.get('tuning'), 0.0, 1.0);
      const freqMhz = 3.5 + tuneNorm * 15.0;
      return {
        engine: 'quantum_radio',
        freqMhz: Number(freqMhz.toFixed(2)),
        stationPeak: Number(clamp(lastStationPeak, 0, 1).toFixed(4)),
        qsbFade: Number(clamp(lastQsbFade, 0, 1.15).toFixed(4)),
        numStep: numStepIdx,
        pingEnv: Number(clamp(pingEnv, 0, 1).toFixed(4)),
        cvOut: Number(clamp(lastStationPeak * 1.4 - 0.4, -1, 1).toFixed(4)),
        gateOut: pingEnv > 0.25 || lastStationPeak > 0.75 ? 1 : 0,
          analysis: {
            rms: Number(lastRms.toFixed(4)),
            peak: Number(lastPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'PING' || actionKey === 'TRIG') {
        triggerSignalPing(0.85);
      }
    },
    onGate() {
      triggerSignalPing(0.80);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
