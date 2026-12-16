import { createCvShaper, createParamSmoother } from './cv_util.js';

// Grobe Portierung von kryo_glas.cpp ins 3D-Raum- & Atmosphären-Setup:
// Mehrstimmige Glas-/Splitter-Resonanzen, Spannungs-Bruch, Riss-Impulse & 3D-Ortung (ITD/ILD/Space).
const TWO_PI = Math.PI * 2;
const VOICES = 6;
const MODES = 3;
const GLASS_RATIOS = [1.0, 1.842, 2.756];
const SIZE_BANK = [0.42, 0.67, 0.85, 1.0, 1.33, 1.68];
const PARAM_KEYS = ['baseHz', 'stressRt', 'shardAmt', 'ringDec', 'crackAmt', 'lpCutoff', 'echoFb', 'space', 'stereoW', 'level'];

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
      baseHz: 310,
      stressRt: 0.56,
      shardAmt: 0.62,
      ringDec: 0.68,
      crackAmt: 0.48,
      lpCutoff: 2800,
      echoFb: 0.44,
      space: 0.74,
      stereoW: 0.88,
      level: 0.74,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.65));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let stress = 0.1;
  let slowPhaseA = randRange(0, TWO_PI);
  let slowPhaseB = randRange(0, TWO_PI);
  let panPhase = randRange(0, TWO_PI);

  const voiceSizeMul = new Float32Array(VOICES);
  const voicePan = new Float32Array(VOICES);
  const voiceElev = new Float32Array(VOICES);
  const voiceEnv = new Float32Array(VOICES);
  const voicePhase = Array.from({ length: VOICES }, () => new Float32Array(MODES));

  for (let v = 0; v < VOICES; v++) {
    voiceSizeMul[v] = SIZE_BANK[v % SIZE_BANK.length];
    voicePan[v] = 0.15 + 0.70 * (v / Math.max(1, VOICES - 1));
    voiceElev[v] = randSigned() * 0.8;
    voiceEnv[v] = 0.0;
    for (let m = 0; m < MODES; m++) {
      voicePhase[v][m] = rand01() * TWO_PI;
    }
  }

  let lpL = 0.0;
  let lpR = 0.0;

  function triggerFracture(burstAll = true) {
    const count = burstAll ? VOICES : Math.min(VOICES, 1 + Math.floor(rand01() * 3.0));
    for (let k = 0; k < count; k++) {
      const v = Math.min(VOICES - 1, Math.floor(rand01() * VOICES));
      const szIdx = Math.min(SIZE_BANK.length - 1, Math.floor(rand01() * SIZE_BANK.length));
      voiceSizeMul[v] = SIZE_BANK[szIdx];
      voicePan[v] = clamp(0.06 + 0.88 * rand01(), 0.04, 0.96);
      voiceElev[v] = randRange(-0.85, 0.85);
      voiceEnv[v] = Math.max(voiceEnv[v] * 0.35, clamp(0.45 + 0.55 * rand01(), 0.2, 1.0));
      for (let m = 0; m < MODES; m++) {
        voicePhase[v][m] = rand01() * TWO_PI;
      }
    }
    stress = 0.08 + 0.12 * rand01();
  }

  triggerFracture(true);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const baseHz = clamp(smoother.get('baseHz'), 120.0, 880.0);
    const stressNorm = clamp(smoother.get('stressRt'), 0.0, 1.0);
    const shardNorm = clamp(smoother.get('shardAmt'), 0.0, 1.0);
    const ringNorm = clamp(smoother.get('ringDec'), 0.0, 1.0);
    const crackAmt = clamp(smoother.get('crackAmt'), 0.0, 1.0);
    const lpCutoffHz = clamp(smoother.get('lpCutoff'), 500.0, 5200.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    slowPhaseA = wrapTwoPi(slowPhaseA + TWO_PI * (0.011 + 0.070 * stressNorm + randSigned() * 0.005) * blockSec);
    slowPhaseB = wrapTwoPi(slowPhaseB + TWO_PI * (0.005 + 0.045 * shardNorm + randSigned() * 0.004) * blockSec);
    panPhase = wrapTwoPi(panPhase + TWO_PI * (0.022 + 0.160 * stereoNorm) * blockSec);

    const slowA = Math.sin(slowPhaseA);
    const slowB = Math.sin(slowPhaseB);
    const panDrift = 0.25 * stereoNorm * Math.sin(panPhase);

    stress = clamp(stress + blockSec * (0.05 + stressNorm * 0.42) * (0.65 + 0.45 * slowA), 0.0, 2.0);
    const threshold = 0.82 + 0.28 * (0.5 + 0.5 * slowB);
    if (stress >= threshold) {
      triggerFracture(rand01() < (0.25 + 0.45 * stressNorm));
    }

    const inc = Array.from({ length: VOICES }, () => new Float32Array(MODES));
    const vDec = new Float32Array(VOICES);

    for (let v = 0; v < VOICES; v++) {
      const sizeScale = voiceSizeMul[v] * (1.0 + 0.05 * slowA * shardNorm);
      const decSec = (0.08 + ringNorm * 0.65) * clamp(1.35 - 0.45 * voiceSizeMul[v], 0.45, 1.4);
      vDec[v] = Math.exp(-blockSec / Math.max(decSec, 0.01));

      for (let m = 0; m < MODES; m++) {
        const hz = clamp(baseHz * sizeScale * GLASS_RATIOS[m] * (1.0 + stress * 0.025), 55.0, 5800.0);
        inc[v][m] = TWO_PI * hz * invSr;
        voicePhase[v][m] = wrapTwoPi(voicePhase[v][m]);
      }
    }

    const cutHz = clamp(lpCutoffHz * (0.65 + 0.55 * (0.5 + 0.5 * slowB) * (0.35 + 0.65 * shardNorm)), 350.0, 6200.0);
    const lpAlpha = clamp(TWO_PI * cutHz * invSr, 0.02, 0.84);

    const tapL = Math.floor(clamp(sr * (0.13 + 0.22 * spaceNorm + 0.03 * slowA), 64, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.21 + 0.28 * spaceNorm - 0.03 * slowB), 64, echoLen - 32));
    const fb = clamp(0.14 + 0.22 * spaceNorm + 0.30 * echoFbNorm, 0.0, 0.64);
    const wet = clamp(0.22 + 0.40 * spaceNorm, 0.0, 0.60);
    const dry = 1.0 - 0.28 * wet;
    const spread = 0.25 + 0.45 * stereoNorm;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    const popProb = (0.00015 + 0.0032 * shardNorm * (0.3 + 0.85 * crackAmt)) * (0.3 + 0.7 * stress);
    const perSampleDec = new Float32Array(VOICES);
    for (let v = 0; v < VOICES; v++) {
      perSampleDec[v] = Math.pow(vDec[v], 1.0 / Math.max(1, frames));
    }

    for (let i = 0; i < frames; i++) {
      let sigL = 0.0;
      let sigR = 0.0;

      for (let v = 0; v < VOICES; v++) {
        voiceEnv[v] *= perSampleDec[v];

        if (voiceEnv[v] > 0.0015) {
          for (let m = 0; m < MODES; m++) {
            voicePhase[v][m] = wrapTwoPi(voicePhase[v][m] + inc[v][m]);
          }
          const mWeight1 = 0.14;
          const mWeight2 = (0.04 + 0.11 * shardNorm) / (1.0 + 0.3 * voiceSizeMul[v]);
          const mWeight3 = (0.02 + 0.08 * shardNorm) / (1.0 + 0.5 * voiceSizeMul[v]);

          const tone = (
            Math.sin(voicePhase[v][0]) * mWeight1 +
            Math.sin(voicePhase[v][1]) * mWeight2 +
            Math.sin(voicePhase[v][2]) * mWeight3
          ) * voiceEnv[v];

          const pan = clamp((voicePan[v] - 0.5) * (0.4 + 0.8 * stereoNorm) + 0.5 + panDrift, 0.04, 0.96);
          const elev = 1.0 + voiceElev[v] * 0.12 * stereoNorm;
          const itd = Math.round((pan * 2.0 - 1.0) * sr * 0.00075);
          const idxItdL = (echoIdx - Math.max(0, itd) + echoLen) % echoLen;
          const idxItdR = (echoIdx - Math.max(0, -itd) + echoLen) % echoLen;
          const echoTailL = (echoL[idxItdL] || 0.0) * 0.14;
          const echoTailR = (echoR[idxItdR] || 0.0) * 0.14;

          sigL += (tone * (1.0 - pan) + echoTailL) * elev;
          sigR += (tone * pan + echoTailR) * (2.0 - elev);
        }
      }

      if (rand01() < popProb) {
        const crack = randSigned() * (0.06 + 0.24 * crackAmt) * randRange(0.7, 1.2);
        const cPan = rand01();
        sigL += crack * (1.0 - cPan);
        sigR += crack * cPan;
        if (rand01() < 0.35) {
          const vPick = Math.min(VOICES - 1, Math.floor(rand01() * VOICES));
          voiceEnv[vPick] = Math.max(voiceEnv[vPick], clamp(0.35 + 0.45 * rand01(), 0.2, 1.0));
        }
      }

      const sL = sigL * (0.5 + spread * 0.5) + sigR * (0.5 - spread * 0.5);
      const sR = sigR * (0.5 + spread * 0.5) + sigL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL] || 0.0;
      const dR = echoR[idxR] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.52 + dR * fb * 0.82 + dL * fb * 0.18, 0.65);
      echoR[echoIdx] = softClip(sR * 0.52 + dL * fb * 0.82 + dR * fb * 0.18, 0.65);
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
      if (cvin.gate && !lastCvinGate && typeof triggerFracture === 'function') {
        triggerFracture(cvin.value >= 0);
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
        baseHz: clamp(
          numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 120, 880, 310) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.10, -0.35, 0.35)),
          120,
          880
        ),
        stressRt: clamp(normParam(params, ['STRESS_RT', 'stress_rt', 'stressRt'], 0.56) + 0.08 * (shaped.n1 - 0.5) + bTe * 0.25, 0, 1),
        shardAmt: clamp(normParam(params, ['SHARD_AMT', 'shard_amt', 'shardAmt'], 0.62) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25 + cvin.mag * 0.10, 0, 1),
        ringDec: clamp(normParam(params, ['RING_DEC', 'ring_dec', 'ringDec'], 0.68) + 0.08 * (shaped.n3 - 0.5) + bEn * 0.20, 0, 1),
        crackAmt: clamp(normParam(params, ['CRACK_AMT', 'crack_amt', 'crackAmt'], 0.48) + cv2 * 0.10 + bTe * 0.12, 0, 1),
        lpCutoff: clamp(numParam(params, ['LP_CUTOFF', 'lp_cutoff', 'lpCutoff'], 500, 5200, 2800) * (1.0 + bEn * 0.20), 500, 5200),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.44) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.74) + bNo * 0.20, 0, 1),
        stereoW: clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.88) + bNo * 0.15, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerFracture(true);
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.82) {
        triggerFracture(rand01() < 0.5);
      }
    },
    getTelemetry() {
      let maxVEnv = 0.0;
      for (let v = 0; v < VOICES; v++) {
        if (voiceEnv[v] > maxVEnv) maxVEnv = voiceEnv[v];
      }
      return {
        engine: 'kryo_glas',
        stress: Number(clamp(stress, 0, 2).toFixed(4)),
        maxVoiceEnv: Number(clamp(maxVEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          stress: Number(clamp(stress, 0, 2).toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(voicePhase[0][0]) * 0.55 + maxVEnv * 0.45, -1, 1).toFixed(4)),
        gateOut: maxVEnv > 0.5 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'CRACK_TRG' || k === 'CRACK' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerFracture(true);
      }
    },
    onGate() {
      triggerFracture(rand01() < 0.65);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
