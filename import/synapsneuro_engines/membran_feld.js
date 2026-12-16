import { createCvShaper, createParamSmoother } from './cv_util.js';

// Membran-Feld-Engine: schwingende Membran-Modi, Spannung/Dämpfung, Impuls-Anregung,
// langsame organische Drift, Zufalls-Variationen & 3D-Raumverteilung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const MODES = 4;
const MODE_RATIOS = [1.0, 1.593, 2.135, 2.653];
const PARAM_KEYS = ['baseHz', 'tension', 'damping', 'impulse', 'bendAmt', 'lpCutoff', 'echoFb', 'space', 'stereoW', 'level'];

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

function softClip(x, lim = 0.78) {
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
  const smoother = createParamSmoother(
    {
      baseHz: 110,
      tension: 0.58,
      damping: 0.46,
      impulse: 0.64,
      bendAmt: 0.45,
      lpCutoff: 2400,
      echoFb: 0.38,
      space: 0.60,
      stereoW: 0.82,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.55));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  const modePhases = new Float32Array(MODES);
  const modeEnvs = new Float32Array(MODES);
  for (let m = 0; m < MODES; m++) {
    modePhases[m] = randRange(0, TWO_PI);
    modeEnvs[m] = 0.0;
  }

  let slowPhaseA = randRange(0, TWO_PI);
  let slowPhaseB = randRange(0, TWO_PI);
  let strikeTimer = 0.0;
  let nextStrikeSec = randRange(0.28, 0.95);
  let memAz = randSigned() * 0.85;
  let memEl = randSigned() * 0.75;

  let lpL = 0.0;
  let lpR = 0.0;

  function fireStrike(strength = 1.0) {
    const dur = 0.32;
    const s = clamp(strength * randRange(0.7, 1.25), 0.25, 1.35);
    const tailBias = clamp(dur / 0.32, 0.5, 1.5);
    for (let m = 0; m < MODES; m++) {
      const weight = (1.0 / (1.0 + m * 0.55)) * randRange(0.65, 1.2);
      modeEnvs[m] = clamp(Math.max(modeEnvs[m] * 0.3, s * weight * tailBias), 0.15, 1.0);
      modePhases[m] = randRange(0, TWO_PI);
    }
    memAz = randRange(-0.95, 0.95);
    memEl = randRange(-0.85, 0.85);
  }

  fireStrike(0.85);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const baseHz = clamp(smoother.get('baseHz'), 45.0, 660.0);
    const tensionNorm = clamp(smoother.get('tension'), 0.0, 1.0);
    const dampingNorm = clamp(smoother.get('damping'), 0.0, 1.0);
    const impulseNorm = clamp(smoother.get('impulse'), 0.0, 1.0);
    const bendAmt = clamp(smoother.get('bendAmt'), 0.0, 1.0);
    const lpCutoffHz = clamp(smoother.get('lpCutoff'), 280.0, 5200.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    slowPhaseA = wrapTwoPi(slowPhaseA + TWO_PI * (0.012 + 0.055 * tensionNorm + randSigned() * 0.004) * blockSec);
    slowPhaseB = wrapTwoPi(slowPhaseB + TWO_PI * (0.006 + 0.040 * dampingNorm + randSigned() * 0.004) * blockSec);
    const slowA = Math.sin(slowPhaseA);
    const slowB = Math.sin(slowPhaseB);

    const strikeRate = 0.35 + Math.pow(impulseNorm, 1.15) * 2.6;
    strikeTimer += blockSec * strikeRate;
    if (strikeTimer >= nextStrikeSec) {
      strikeTimer = 0.0;
      fireStrike(randRange(0.55, 1.15));
      nextStrikeSec = randRange(0.22, 1.05) / (0.65 + impulseNorm * 0.85);
    }

    const modeDecays = new Float32Array(MODES);
    const modeIncs = new Float32Array(MODES);
    const tensionScale = 0.75 + tensionNorm * 0.85 + 0.10 * slowA;
    const baseDecaySec = 0.08 + (1.0 - dampingNorm) * 0.55;

    for (let m = 0; m < MODES; m++) {
      const decSec = clamp(baseDecaySec / (1.0 + m * (0.45 + 0.55 * dampingNorm)), 0.025, 0.9);
      modeDecays[m] = Math.exp(-invSr / decSec);
      const mHz = clamp(baseHz * MODE_RATIOS[m] * tensionScale * (1.0 + 0.02 * slowB), 38.0, 4800.0);
      modeIncs[m] = TWO_PI * mHz * invSr;
    }

    const lpHz = clamp(lpCutoffHz * (0.75 + 0.35 * (1.0 - dampingNorm)) + 320.0 * slowA, 280.0, 5600.0);
    const lpAlpha = clamp(TWO_PI * lpHz * invSr, 0.02, 0.82);

    const tapL = Math.floor(clamp(sr * (0.055 + 0.18 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.088 + 0.24 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.12 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.62);
    const wet = clamp(0.14 + 0.40 * spaceNorm, 0.0, 0.58);
    const dry = 1.0 - 0.25 * wet;
    const spread = 0.2 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const az = clamp(memAz * (0.2 + stereoNorm * 0.95), -1.0, 1.0);
    const pan = clamp(0.5 + 0.45 * az, 0.03, 0.97);
    const elev = 1.0 + memEl * 0.14 * stereoNorm;
    const itd = Math.round(az * sr * 0.0008);

    let rmsAcc = 0.0;
    let peakHold = 0.0;
    if (typeof analysisRms === 'undefined') var analysisRms = 0;
    if (typeof analysisPeak === 'undefined') var analysisPeak = 0;
    for (let i = 0; i < frames; i++) {
      let memSum = 0.0;
      for (let m = 0; m < MODES; m++) {
        modeEnvs[m] *= modeDecays[m];
        const bend = 1.0 + (1.0 - modeEnvs[m]) * (0.04 + 0.22 * bendAmt * (0.4 + 0.6 * tensionNorm));
        modePhases[m] = wrapTwoPi(modePhases[m] + modeIncs[m] * bend);
        const w = (0.52 / (1.0 + m * 0.55)) * (0.45 + 0.75 * impulseNorm);
        memSum += Math.sin(modePhases[m]) * modeEnvs[m] * w;
      }

      const microTex = randSigned() * (0.015 + 0.05 * impulseNorm) * Math.max(modeEnvs[0], modeEnvs[1]);
      const core = softClip((memSum + microTex) * (1.05 + 0.55 * tensionNorm + 0.35 * impulseNorm), 0.92);

      const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
      const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
      const dItdL = (echoL[idxItdL] || 0.0) * 0.15;
      const dItdR = (echoR[idxItdR] || 0.0) * 0.15;

      const rawL = (core * Math.cos(pan * Math.PI * 0.5) + dItdL) * elev;
      const rawR = (core * Math.sin(pan * Math.PI * 0.5) + dItdR) * (2.0 - elev);

      const sL = rawL * (0.5 + spread * 0.5) + rawR * (0.5 - spread * 0.5);
      const sR = rawR * (0.5 + spread * 0.5) + rawL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.58 + dR * fb * 0.8 + dL * fb * 0.2, 0.86);
      echoR[echoIdx] = softClip(sR * 0.58 + dL * fb * 0.8 + dR * fb * 0.2, 0.86);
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

  let lastGateHigh = false;
  let gatePulseEnv = 0.0;

  return {
    update(payload = {}) {
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload || {};
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate && typeof fireStrike === 'function') {
        fireStrike(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
      }
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt + cvin.mag * 0.20 + (brain.active ? brain.energy * 0.15 : 0), 0.05, 1.25);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      smoother.setTargets({
        baseHz: clamp(
          numParam(params, ['BASE_HZ', 'base_hz', 'baseHz', 'F0', 'f0'], 45, 660, 110) *
            Math.pow(2, clamp(effCv0 * 0.25 * shaped.amt + cvin.value * 0.14, -0.45, 0.45)),
          45,
          660
        ),
        tension: clamp(normParam(params, ['TENSION', 'tension'], 0.58) + 0.16 * shaped.c1 + bTe * 0.25, 0, 1),
        damping: clamp(normParam(params, ['DAMPING', 'damping'], 0.46) + 0.16 * shaped.c2 + bEn * 0.20, 0, 1),
        impulse: clamp(normParam(params, ['IMPULSE', 'impulse'], 0.64) + 0.18 * shaped.c3 + bNo * 0.25 + cvin.mag * 0.12, 0, 1),
        bendAmt: clamp(normParam(params, ['BEND_AMT', 'bend_amt', 'bendAmt'], 0.45) + cv2 * 0.10 + bTe * 0.12, 0, 1),
        lpCutoff: clamp(numParam(params, ['LP_CUTOFF', 'lp_cutoff', 'lpCutoff'], 280, 5200, 2400) * (1.0 + bEn * 0.18), 280, 5200),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.38) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.60) + 0.14 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.82) + 0.12 * shaped.c2 + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        fireStrike(clamp(0.85 + cvin.mag * 0.30, 0.5, 1.35));
        gatePulseEnv = 1.0;
      } else {
        gatePulseEnv *= 0.92;
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        fireStrike(randRange(0.75, 1.15));
        gatePulseEnv = Math.max(gatePulseEnv, 0.85);
      }
    },
    getTelemetry() {
      const m0 = clamp(modeEnvs[0] || 0, 0, 1);
      return {
        engine: 'membran_feld',
        mode0: Number(m0.toFixed(4)),
        memAz: Number(clamp(memAz, -1, 1).toFixed(4)),
        memEl: Number(clamp(memEl, -1, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          mode0: Number(m0.toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(slowPhaseA) * 0.65 + m0 * 0.35, -1, 1).toFixed(4)),
        gateOut: (m0 > 0.45 || gatePulseEnv > 0.5) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'STRIKE' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT' || k === 'RELAY_TRG') {
        fireStrike(randRange(0.85, 1.25));
        gatePulseEnv = 1.0;
      }
    },
    onGate() {
      fireStrike(randRange(0.8, 1.15));
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
