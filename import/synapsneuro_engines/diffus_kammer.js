import { createCvShaper } from './cv_util.js';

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

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function softClip(x, lim = 0.85) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 0.72;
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
  const shapeCv = createCvShaper({ slewSec: 0.25, depth: 0.25, maxLfoHz: 0.6 });

  let lastCvinGate = false;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(12288, Math.floor(sr * 1.1));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let diffChamberDrift = 0.0;
  let breathPhase = 0.0;
  let exciteEnv = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;
  let lpDeepL = 0.0;
  let lpDeepR = 0.0;
  let chamberResL = 0.0;
  let chamberResR = 0.0;
  let autoPingAcc = 0.0;
  let lastGateHigh = false;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  let liveCfg = {
    dampHz: 1650,
    diffuse: 0.68,
    driftRt: 0.36,
    exciteAm: 0.48,
    echoFb: 0.44,
    resoHz: 340,
    autoRate: 0.35,
    space: 0.74,
    stereoW: 0.88,
    level: 0.74,
  };

  function triggerImpulse(strength = 1.0) {
    exciteEnv = clamp(Math.max(exciteEnv, strength), 0.0, 1.0);
  }

  triggerImpulse(0.9);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const cfg = liveCfg;
    const blockSec = frames * invSr;

    if (cfg.level <= 0.005) {
      outL.fill(0);
      outR.fill(0);
      return;
    }

    diffChamberDrift = wrapTwoPi(diffChamberDrift + blockSec * (0.06 + cfg.driftRt * 0.18));
    const diffSlow = 0.5 + 0.5 * Math.sin(diffChamberDrift);

    breathPhase = wrapTwoPi(breathPhase + TWO_PI * (0.04 + cfg.driftRt * 0.28) * blockSec);
    const breathWave = 0.5 + 0.5 * Math.sin(breathPhase);

    const lpAlpha = clamp(TWO_PI * cfg.dampHz * (0.72 + 0.38 * breathWave) * invSr, 0.012, 0.82);
    const excDecay = Math.exp(-1.0 / Math.max(0.045 * sr, 1.0));

    const tapL1 = Math.floor(clamp(sr * (0.045 + 0.075 * cfg.space + 0.015 * diffSlow), 24, echoLen - 32));
    const tapL2 = Math.floor(clamp(sr * (0.088 + 0.110 * cfg.space), 24, echoLen - 32));
    const tapR1 = Math.floor(clamp(sr * (0.064 + 0.095 * cfg.space), 24, echoLen - 32));
    const tapR2 = Math.floor(clamp(sr * (0.112 + 0.130 * cfg.space + 0.015 * (1.0 - diffSlow)), 24, echoLen - 32));
    const deepTapL = Math.floor(clamp(sr * (0.340 + 0.580 * cfg.space), 64, echoLen - 32));
    const deepTapR = Math.floor(clamp(sr * (0.460 + 0.680 * cfg.space), 64, echoLen - 32));

    if (cfg.autoRate > 0.02) {
      autoPingAcc += blockSec * (0.15 + cfg.autoRate * 2.2);
      if (autoPingAcc >= 1.0) {
        autoPingAcc -= 1.0;
        triggerImpulse(clamp(0.45 + cfg.exciteAm * 0.65, 0.25, 1.0));
      }
    }

    const fb = clamp(0.10 + 0.24 * cfg.diffuse * cfg.space + 0.32 * cfg.echoFb, 0.0, 0.64);
    const resAlpha = clamp((TWO_PI * clamp(cfg.resoHz, 80, 1600)) / (sr + TWO_PI * clamp(cfg.resoHz, 80, 1600)), 0.003, 0.25);
    const wet = clamp(0.18 + 0.40 * cfg.space, 0.05, 0.58);
    const spread = clamp(0.15 + 0.72 * cfg.stereoW, 0.05, 0.92);
    const dry = 1.0 - 0.18 * wet;
    const outScale = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
      exciteEnv *= excDecay;
      if (Math.abs(exciteEnv) < 1e-24) exciteEnv = 0.0;

      const amp = 0.22 + 0.42 * exciteEnv * cfg.exciteAm;
      const rawL = randSigned() * amp;
      const rawR = randSigned() * amp;

      lpL += lpAlpha * (rawL - lpL);
      lpR += lpAlpha * (rawR - lpR);

      const iL1 = (echoIdx - tapL1 + echoLen) % echoLen;
      const iL2 = (echoIdx - tapL2 + echoLen) % echoLen;
      const iR1 = (echoIdx - tapR1 + echoLen) % echoLen;
      const iR2 = (echoIdx - tapR2 + echoLen) % echoLen;
      const iDL = (echoIdx - deepTapL + echoLen) % echoLen;
      const iDR = (echoIdx - deepTapR + echoLen) % echoLen;

      lpDeepL += 0.014 * (echoL[iDL] - lpDeepL);
      lpDeepR += 0.014 * (echoR[iDR] - lpDeepR);

      const reflL = 0.42 * (echoL[iL1] + echoR[iL2]) + 0.16 * lpDeepL;
      const reflR = 0.42 * (echoR[iR1] + echoL[iR2]) + 0.16 * lpDeepR;

      const sL = lpL * (0.5 + spread * 0.5) + lpR * (0.5 - spread * 0.5);
      const sR = lpR * (0.5 + spread * 0.5) + lpL * (0.5 - spread * 0.5);

      echoL[echoIdx] = softClip(sL * 0.48 + reflL * fb, 0.76);
      echoR[echoIdx] = softClip(sR * 0.48 + reflR * fb, 0.76);
      echoIdx = (echoIdx + 1) % echoLen;

      chamberResL += resAlpha * (reflL - chamberResL);
      chamberResR += resAlpha * (reflR - chamberResR);
      const outMixL = (sL * dry + reflL * wet + chamberResL * 0.24) * outScale;
      const outMixR = (sR * dry + reflR * wet + chamberResR * 0.24) * outScale;

      const sOutL = softClip(outMixL, 0.90);
      const sOutR = softClip(outMixR, 0.90);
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
        triggerImpulse(clamp(0.85 + cvin.mag * 0.25, 0.5, 1.0));
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt: clamp(modAmt * 0.4, 0, 0.4) });

      // CV0 + CVIN + Brain Tension: Kammer-Dämpfung (DAMP_HZ)
      const dampHz = clamp(
        numParam(params, ['DAMP_HZ', 'damp_hz', 'dampHz'], 300, 4400, 1650) *
          Math.pow(2, clamp(cv0 * 0.30 + cvin.value * 0.12 + bTe * 0.12, -0.55, 0.55)),
        300,
        4400
      );

      // CV1 + CVIN Mag + Brain Novelty: Diffusion & Impuls-Anregung
      const diffuse = clamp(normParam(params, ['DIFFUSE', 'diffuse'], 0.68) + cv1 * 0.12 + bNo * 0.10, 0.0, 1.0);
      const driftRt = clamp(normParam(params, ['DRIFT_RT', 'drift_rt', 'driftRt'], 0.36) + cv2 * 0.12 + bEn * 0.08, 0.0, 1.0);
      const exciteAm = clamp(normParam(params, ['EXCITE_AM', 'excite_am', 'exciteAm'], 0.48) + cvin.mag * 0.12 + bTe * 0.08, 0.0, 1.0);

      // Echo-Feedback, Kammer-Resonanz, Auto-Impuls & CV3 + Brain Novelty
      const echoFb = clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.44) + cv2 * 0.10 + bNo * 0.10, 0.0, 1.0);
      const resoHz = clamp(numParam(params, ['RESO_HZ', 'reso_hz', 'resoHz'], 80, 1600, 340) * Math.pow(2, clamp(cv0 * 0.25 + bTe * 0.10, -0.5, 0.5)), 80, 1600);
      const autoRate = clamp(normParam(params, ['AUTO_RATE', 'auto_rate', 'autoRate'], 0.35) + bEn * 0.12, 0.0, 1.0);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.74) + cv3 * 0.14 + bNo * 0.08, 0.0, 1.0);
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.88) + cv3 * 0.10, 0.0, 1.0);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.74) + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0.0, 1.0);

      liveCfg = {
        dampHz, diffuse, driftRt, exciteAm, echoFb, resoHz, autoRate, space, stereoW, level,
      };
      void shaped;

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerImpulse(clamp(0.85 + cvin.mag * 0.25, 0.5, 1.0));
      }
      lastGateHigh = gateHigh;

      if (Math.abs(cv1) > 0.82) {
        triggerImpulse(0.85);
      }
    },
    getTelemetry() {
      return {
        engine: 'diffus_kammer',
        exciteEnv: Number(clamp(exciteEnv, 0, 1).toFixed(4)),
        diffusion: Number(clamp(liveCfg.diffuse * liveCfg.space, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          diffusion: Number(clamp(liveCfg.diffuse * liveCfg.space, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(Math.sin(diffChamberDrift) * 0.65 + exciteEnv * 0.35, -1, 1).toFixed(4)),
        gateOut: exciteEnv > 0.45 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'PING_TRG' || k === 'PING' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerImpulse(1.0);
      }
    },
    onGate() {
      triggerImpulse(0.9);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
