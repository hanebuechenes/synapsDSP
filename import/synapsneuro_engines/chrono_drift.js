import { createCvShaper } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const VOICES = 3;
const BASE_RATIOS = [1.0, 1.5, 1.75];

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

function softClip(x, lim = 0.88) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 1.65;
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
  const shapeCv = createCvShaper({ slewSec: 0.45, depth: 0.25, maxLfoHz: 0.4 });

  let lastCvinGate = false;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);
  try { if (out && typeof out.connect === 'function') proc.connect(out); } catch (_) {}

  const echoLen = Math.max(16384, Math.floor(sr * 1.4));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  const phases = new Float32Array(VOICES);
  const envs = new Float32Array(VOICES);
  const voiceDrift = new Float32Array(VOICES);
  const breathPhase = new Float32Array(VOICES);

  let tonePhase = 0.0;
  let subPhase = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;
  let lpDeepL = 0.0;
  let lpDeepR = 0.0;
  let pullPulse = 0.0;
  let lastGateHigh = false;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let lastNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;

  let liveCfg = {
    tempoHz: 3.6,
    driftAmt: 0.44,
    pullLock: 0.48,
    toneHz: 220,
    decayMs: 120,
    toneLp: 2100,
    subMix: 0.42,
    echoFb: 0.45,
    space: 0.65,
    stereoW: 0.82,
    level: 0.74,
  };

  function seedOrganicState() {
    for (let v = 0; v < VOICES; v++) {
      phases[v] = v * 0.42;
      envs[v] = v === 0 ? 1.0 : 0.35;
      voiceDrift[v] = (v - 1) * 0.012;
      breathPhase[v] = v * 1.9;
    }
  }

  seedOrganicState();

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const cfg = liveCfg;

    if (cfg.level <= 0.005) {
      outL.fill(0);
      outR.fill(0);
      return;
    }

    const decSec = clamp(cfg.decayMs / 1000, 0.02, 0.80);
    const baseDecay = Math.exp(-1.0 / Math.max(decSec * sr, 1.0));
    const lpAlpha = clamp(TWO_PI * clamp(cfg.toneLp, 180, 6400) * invSr, 0.008, 0.82);

    const tapL = Math.floor(clamp(sr * (0.065 + 0.16 * cfg.space), 32, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.100 + 0.21 * cfg.space), 32, echoLen - 16));
    const deepTapL = Math.floor(clamp(sr * (0.380 + 0.72 * cfg.space), 64, echoLen - 16));
    const deepTapR = Math.floor(clamp(sr * (0.520 + 0.82 * cfg.space), 64, echoLen - 16));

    const fb = clamp(0.08 + 0.24 * cfg.space + 0.36 * cfg.echoFb, 0.0, 0.68);
    const wet = clamp(0.12 + 0.42 * cfg.space, 0.04, 0.56);
    const dry = 1.0 - 0.18 * wet;
    const spread = clamp(0.15 + 0.75 * cfg.stereoW, 0.05, 0.92);

    const breathInc = TWO_PI * (0.025 + 0.06 * cfg.driftAmt) * invSr;
    const pullStrength = (0.00018 + 0.00065 * cfg.pullLock) * (1.0 + pullPulse * 2.5);
    pullPulse = Math.max(0.0, pullPulse - frames * invSr * 2.2);

    tonePhase = wrapTwoPi(tonePhase);
    subPhase = wrapTwoPi(subPhase);
    const gainOut = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
      let envSum = 0.0;
      let envWeighted = 0.0;

      for (let v = 0; v < VOICES; v++) {
        breathPhase[v] = wrapTwoPi(breathPhase[v] + breathInc * (1.0 + v * 0.17));
        const breathWave = Math.sin(breathPhase[v]);

        const targetDrift = breathWave * cfg.driftAmt * 0.065;
        voiceDrift[v] += (targetDrift - voiceDrift[v]) * 0.0004;

        const swingOffset = Math.sin(phases[v]) * 0.10 * cfg.driftAmt;
        const ratio = BASE_RATIOS[v] * (1.0 + voiceDrift[v] + swingOffset * 0.04);
        const rateHz = clamp(cfg.tempoHz * ratio, 0.12, 42.0);

        const phaseDiff = Math.sin(phases[0] - phases[v]);
        const pull = v === 0 ? 0.0 : phaseDiff * pullStrength;

        phases[v] += TWO_PI * rateHz * invSr + pull;
        if (phases[v] >= TWO_PI) {
          phases[v] -= TWO_PI;
          envs[v] = 0.74 + 0.26 * (0.5 + 0.5 * breathWave);
        }

        const vDecay = Math.pow(baseDecay, 0.85 + v * 0.18);
        envs[v] *= vDecay;
        if (Math.abs(envs[v]) < 1e-24) envs[v] = 0.0;

        const weight = v === 0 ? 1.15 : (v === 1 ? 0.95 : 0.8);
        envSum += envs[v] * weight;
        envWeighted += envs[v] * (v - 1) * 0.12;
      }

      const normEnv = clamp(envSum / 3.0, 0.0, 1.0);
      const pitchHz = clamp(cfg.toneHz * (1.0 + envWeighted), 36, 2600);

      tonePhase += TWO_PI * pitchHz * invSr;
      if (tonePhase >= TWO_PI) tonePhase -= TWO_PI;
      subPhase += TWO_PI * (pitchHz * 0.5) * invSr;
      if (subPhase >= TWO_PI) subPhase -= TWO_PI;

      const fund = Math.sin(tonePhase);
      const harm2 = Math.sin(tonePhase * 2.0 + 0.35) * (0.16 + 0.24 * normEnv);
      const sub = Math.sin(subPhase) * (0.10 + 0.45 * cfg.subMix);
      const body = (fund + harm2 + sub) * (0.14 + 0.45 * normEnv);

      const sL = body * (0.5 - spread * 0.5) * 1.35;
      const sR = body * (0.5 + spread * 0.5) * 1.35;

      const dL = echoL[(echoIdx - tapL + echoLen) % echoLen] || 0.0;
      const dR = echoR[(echoIdx - tapR + echoLen) % echoLen] || 0.0;
      const dpL = echoL[(echoIdx - deepTapL + echoLen) % echoLen] || 0.0;
      const dpR = echoR[(echoIdx - deepTapR + echoLen) % echoLen] || 0.0;

      lpDeepL += 0.014 * (dpL - lpDeepL);
      lpDeepR += 0.014 * (dpR - lpDeepR);

      const mixEchoL = dL * 0.65 + lpDeepL * 0.35;
      const mixEchoR = dR * 0.65 + lpDeepR * 0.35;

      echoL[echoIdx] = softClip(sL * 0.45 + mixEchoR * fb, 0.72);
      echoR[echoIdx] = softClip(sR * 0.45 + mixEchoL * fb, 0.72);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * ((sL * dry + mixEchoL * wet) - lpL);
      lpR += lpAlpha * ((sR * dry + mixEchoR * wet) - lpR);

      const clipOutL = softClip(lpL * gainOut, 0.90);
      const clipOutR = softClip(lpR * gainOut, 0.90);
      outL[i] = clipOutL;
      outR[i] = clipOutR;

      const monoS = 0.5 * (clipOutL + clipOutR);
      rmsAcc += monoS * monoS;
      const absS = Math.max(Math.abs(clipOutL), Math.abs(clipOutR));
      if (absS > peakHold) peakHold = absS;
    }

    if (frames > 0) {
      analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
      analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 1);
      rmsAcc = 0.0;
      peakHold *= 0.85;
    }
  };

  seedOrganicState();

  return {
    update(payload = {}) {
      const params = (payload && (payload.params || payload.nodeParams || payload.values)) || payload || {};
      const now = Number.isFinite(payload.now) ? payload.now : (Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0);
      lastNow = now;

      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.6;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) {
        pullPulse = 1.0;
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt: clamp(modAmt * 0.5, 0.05, 0.8) });

      // CV0 + CVIN: Tonhöhe
      const pitchFactor = Math.pow(2, clamp(cv0 * 0.40 + cvin.value * 0.15 + bNo * 0.05, -0.75, 0.75));
      const toneHz = clamp(numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 55, 680, 220) * pitchFactor, 38, 1000);

      // CV1 + CVIN Mag + Brain Energy: Tempo & Drift
      const tempoHz = clamp(numParam(params, ['TEMPO_HZ', 'tempo_hz', 'tempoHz'], 0.4, 16, 3.6) + cv1 * 1.2 + cvin.mag * 0.6 + bEn * 1.0, 0.2, 22);
      const driftAmt = clamp(normParam(params, ['DRIFT_AMT', 'drift_amt', 'driftAmt'], 0.44) + bNo * 0.08, 0.0, 1.0);

      // CV2 + Brain Tension: Phasen-Lock, Decay & Filter-Cutoff
      const pullLock = clamp(normParam(params, ['PULL_LOCK', 'pull_lock', 'pullLock'], 0.48) + cv2 * 0.14 + bTe * 0.10, 0.0, 1.0);
      const decayMs = clamp(numParam(params, ['DECAY_MS', 'decay_ms', 'decayMs'], 25, 500, 120) * (1.0 + cv2 * 0.15 + bTe * 0.10), 25, 500);
      const toneLp = clamp(numParam(params, ['TONE_LP', 'tone_lp', 'toneLp'], 300, 4500, 2100) * (1.0 + cv2 * 0.18 + bTe * 0.10), 220, 5600);

      // Sub, Echo-Feedback, CV3 + Brain Novelty: Raumtiefe & Stereo-Breite
      const subMix = clamp(normParam(params, ['SUB_MIX', 'sub_mix', 'subMix'], 0.42) + bEn * 0.10, 0.0, 1.0);
      const echoFb = clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.45) + bNo * 0.10, 0.0, 1.0);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.65) + cv3 * 0.14 + bNo * 0.08, 0.0, 1.0);
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.82) + cv3 * 0.12, 0.0, 1.0);

      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0.0, 1.0);

      liveCfg = {
        tempoHz, driftAmt, pullLock, toneHz, decayMs, toneLp, subMix, echoFb, space, stereoW, level,
      };
      void shaped;

      const _rawGate = (payload && payload.gate !== undefined) ? payload.gate : (resolveParam(params, ['GATE', 'gate', 'TRG', 'trg']) ?? 0);
      const gateHigh = Number(_rawGate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        pullPulse = 1.0;
      }
      lastGateHigh = gateHigh;

      if (Math.abs(cv1) > 0.80) {
        pullPulse = 1.0;
      }
    },
    getTelemetry() {
      const e0 = clamp(envs[0] || 0, 0, 1);
      return {
        engine: 'chrono_drift',
        tempoHz: Number(liveCfg.tempoHz.toFixed(2)),
        driftL: Number(clamp(voiceDrift[0] || 0, -1, 1).toFixed(4)),
        driftR: Number(clamp(voiceDrift[2] || 0, -1, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          tempoHz: Number(liveCfg.tempoHz.toFixed(2)),
        },
        cvOut: Number(clamp(Math.sin(tonePhase) * 0.6 + e0 * 0.4, -1, 1).toFixed(4)),
        gateOut: (e0 > 0.55 || pullPulse > 0.5) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'SYNC_TRG' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        pullPulse = 1.0;
      }
    },
    onGate() {
      pullPulse = 1.0;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
