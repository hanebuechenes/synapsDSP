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

function rand01() {
  return Math.random();
}

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function levelSoftLimit(x, ceiling = 0.86) {
  if (!Number.isFinite(x)) return 0;
  const lim = Math.max(ceiling, 0.05);
  const ax = Math.abs(x);
  const knee = lim * 0.72;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = lim - knee;
  return sign * (knee + span * (over / (over + span * 1.05)));
}

function foldWave(x, drive) {
  let v = x * (1.0 + drive * 2.4);
  let guard = 0;
  while ((v > 1.5 || v < -1.5) && guard < 8) {
    if (v > 1.5) v = 3.0 - v;
    if (v < -1.5) v = -3.0 - v;
    guard += 1;
  }
  return Math.sin(clamp(v, -1.5, 1.5) * 1.5707963);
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

  const roomCap = Math.max(16384, Math.floor(sr * 2.6));
  const echoL = new Float32Array(roomCap);
  const echoR = new Float32Array(roomCap);
  let echoIdx = 0;

  let ax = 0.1;
  let ay = -0.1;
  let az = 15.0;

  let lfsrState = 0xace1;
  let velvetAccum = 0.0;
  let geigerEnv = 0.0;
  let crackleEnv = 0.0;
  let crackleHold = 0.0;
  let burstEnv = 0.15;
  let corePhase = 0.0;
  let subPhase = 0.0;
  let driftPhase = 0.25;

  let lpL = 0.0;
  let lpR = 0.0;
  let lpEarlyL = 0.0;
  let lpEarlyR = 0.0;
  let lpDeepL = 0.0;
  let lpDeepR = 0.0;
  let resStateL = 0.0;
  let resStateR = 0.0;

  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let lastGateHigh = false;

  let prevAttract = 0;
  let pendingBurst = 0.0;
  let lastNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;

  let liveCfg = {
    attract: 0,
    noiseTp: 0,
    chaosRt: 0.48,
    noiseLv: 0.42,
    foldDrv: 0.38,
    cutoff: 0.58,
    resoFb: 0.36,
    baseHz: 95,
    space: 0.64,
    deepRoom: 0.56,
    stereoW: 0.84,
    driftSlw: 0.62,
    level: 0.72,
  };

  function resetAttractor(mode) {
    if (mode === 1) {
      ax = 0.1 + randSigned() * 0.2;
      ay = 0.0 + randSigned() * 0.2;
      az = 0.1 + rand01() * 0.2;
    } else if (mode === 2) {
      ax = 0.35 + randSigned() * 0.15;
      ay = -0.05 + randSigned() * 0.10;
      az = -0.25 + randSigned() * 0.15;
    } else {
      ax = 0.1 + randSigned() * 0.25;
      ay = -0.1 + randSigned() * 0.25;
      az = 12.0 + rand01() * 8.0;
    }
  }

  function triggerBurst(strength = 0.75) {
    const s = clamp(strength, 0.1, 1.0);
    burstEnv = Math.max(burstEnv, s);
    ax = clamp(ax + randSigned() * 0.45 * s, -30, 30);
    ay = clamp(ay + randSigned() * 0.45 * s, -35, 35);
    az = clamp(az + randSigned() * 1.0 * s, -5, 55);
    geigerEnv = Math.max(geigerEnv, 0.70 * s);
    crackleEnv = Math.max(crackleEnv, 0.60 * s);
  }

  resetAttractor(0);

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

    if (pendingBurst > 0.0) {
      triggerBurst(pendingBurst);
      pendingBurst = 0.0;
    }

    const attractMode = Math.round(clamp(cfg.attract, 0, 2));
    if (attractMode !== prevAttract) {
      prevAttract = attractMode;
      resetAttractor(attractMode);
    }

    const noiseType = Math.round(clamp(cfg.noiseTp, 0, 3));
    burstEnv *= clamp(1.0 - 1.8 * blockSec, 0.72, 0.999);

    // Ruhige Drift-Phase ohne starkes Pumpen
    driftPhase = wrapTwoPi(driftPhase + TWO_PI * (0.012 + 0.035 * cfg.driftSlw) * blockSec);
    const slowMod = Math.sin(driftPhase);

    const dt = (0.00035 + cfg.chaosRt * 0.0065) * (0.90 + 0.10 * slowMod + 0.25 * burstEnv);

    const echoTapL = Math.floor(clamp(sr * (0.060 + 0.150 * cfg.space), 32, roomCap - 16));
    const echoTapR = Math.floor(clamp(sr * (0.095 + 0.195 * cfg.space), 32, roomCap - 16));
    const deepTapL = Math.floor(clamp(sr * (0.380 + 1.050 * cfg.deepRoom), 64, roomCap - 16));
    const deepTapR = Math.floor(clamp(sr * (0.520 + 1.350 * cfg.deepRoom), 64, roomCap - 16));

    const echoFb = clamp((0.14 + 0.36 * cfg.space) * (0.65 + 0.35 * cfg.deepRoom), 0.0, 0.54);
    const echoWet = clamp(0.12 + 0.44 * cfg.space, 0.04, 0.58);
    const dry = 1.0 - 0.18 * echoWet;

    const geigerDec = Math.exp(-1.0 / Math.max(0.004 * sr, 1.0));
    const crackleDec = Math.exp(-1.0 / Math.max(0.015 * sr, 1.0));

    const cutHz = clamp(
      140 + Math.pow(cfg.cutoff, 1.35) * 4400 + 140 * slowMod,
      80,
      6500
    );
    const lpAlpha = clamp((TWO_PI * cutHz) / (sr + TWO_PI * cutHz), 0.003, 0.82);

    const resoFbGain = clamp(0.08 + cfg.resoFb * 0.42, 0.05, 0.52);
    const resoAlpha = clamp((TWO_PI * clamp(cfg.baseHz * 2.0, 60, 2400)) / (sr + TWO_PI * clamp(cfg.baseHz * 2.0, 60, 2400)), 0.004, 0.35);
    const gainOut = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    let normX = 0.0;
    let normY = 0.0;
    let normZ = 0.0;

    for (let i = 0; i < frames; i++) {
      if (attractMode === 1) {
        const a = 0.2;
        const b = 0.2;
        const c = 5.7;
        const dx = -ay - az;
        const dy = ax + a * ay;
        const dz = b + az * (ax - c);
        ax = clamp(ax + dx * dt * 7.5, -25, 25);
        ay = clamp(ay + dy * dt * 7.5, -25, 25);
        az = clamp(az + dz * dt * 7.5, -5, 35);
        normX = clamp(ax / 12.0, -1, 1);
        normY = clamp(ay / 12.0, -1, 1);
        normZ = clamp(az / 22.0, -1, 1);
      } else if (attractMode === 2) {
        const alpha = 15.6;
        const beta = 28.0;
        const m0 = -1.143;
        const m1 = -0.714;
        const hx = m1 * ax + 0.5 * (m0 - m1) * (Math.abs(ax + 1.0) - Math.abs(ax - 1.0));
        const dx = alpha * (ay - ax - hx);
        const dy = ax - ay + az;
        const dz = -beta * ay;
        ax = clamp(ax + dx * dt * 1.4, -4, 4);
        ay = clamp(ay + dy * dt * 1.4, -4, 4);
        az = clamp(az + dz * dt * 1.4, -6, 6);
        normX = clamp(ax / 2.5, -1, 1);
        normY = clamp(ay / 1.5, -1, 1);
        normZ = clamp(az / 4.0, -1, 1);
      } else {
        const sigma = 10.0;
        const rho = 28.0;
        const beta = 2.6667;
        const dx = sigma * (ay - ax);
        const dy = ax * (rho - az) - ay;
        const dz = ax * ay - beta * az;
        ax = clamp(ax + dx * dt * 3.8, -30, 30);
        ay = clamp(ay + dy * dt * 3.8, -35, 35);
        az = clamp(az + dz * dt * 3.8, -5, 55);
        normX = clamp(ax / 18.0, -1, 1);
        normY = clamp(ay / 22.0, -1, 1);
        normZ = clamp((az - 20.0) / 22.0, -1, 1);
      }

      const instHz = clamp(cfg.baseHz * (1.0 + 0.16 * normX * cfg.driftSlw + 0.015 * slowMod), 20, 2200);
      corePhase = wrapTwoPi(corePhase + TWO_PI * instHz * invSr);
      subPhase = wrapTwoPi(subPhase + TWO_PI * (instHz * 0.5) * invSr);

      const rawCore = 0.58 * Math.sin(corePhase + normY * 0.9) + 0.24 * Math.sin(subPhase) + 0.18 * normX;
      const folded = foldWave(rawCore, cfg.foldDrv + burstEnv * 0.18);

      let noiseSample = 0.0;
      if (noiseType === 0) {
        velvetAccum += (0.012 + cfg.chaosRt * 0.10) * (1.0 + 0.6 * burstEnv);
        if (velvetAccum >= 1.0) {
          velvetAccum -= 1.0;
          noiseSample = rand01() < 0.5 ? 0.72 : -0.72;
        }
      } else if (noiseType === 1) {
        const clickProb = (0.0015 + cfg.chaosRt * 0.028) * (1.0 + 1.2 * burstEnv);
        if (rand01() < clickProb) {
          geigerEnv = Math.max(geigerEnv, 0.28 + 0.55 * rand01());
        }
        geigerEnv *= geigerDec;
        noiseSample = geigerEnv * randSigned();
      } else if (noiseType === 2) {
        if (rand01() < (0.06 + cfg.chaosRt * 0.68)) {
          const bit = ((lfsrState >> 0) ^ (lfsrState >> 2) ^ (lfsrState >> 3) ^ (lfsrState >> 5)) & 1;
          lfsrState = ((lfsrState >> 1) | (bit << 15)) & 0xffff;
        }
        noiseSample = ((lfsrState & 0xff) / 127.5) - 1.0;
      } else {
        if (rand01() < (0.004 + cfg.chaosRt * 0.032) * (1.0 + burstEnv)) {
          crackleEnv = Math.max(crackleEnv, 0.20 + 0.58 * rand01());
          crackleHold = randSigned() * 0.65;
        }
        crackleEnv *= crackleDec;
        noiseSample = crackleEnv * (0.65 * crackleHold + 0.35 * randSigned());
      }

      const mixMono = folded * (1.0 - 0.45 * cfg.noiseLv) + noiseSample * (0.08 + 0.68 * cfg.noiseLv);

      const pan = clamp(0.5 + 0.42 * normY * cfg.stereoW, 0.05, 0.95);
      const inL = mixMono * (1.0 - pan) * 1.35;
      const inR = mixMono * pan * 1.35;

      const dL = echoL[(echoIdx - echoTapL + roomCap) % roomCap] || 0.0;
      const dR = echoR[(echoIdx - echoTapR + roomCap) % roomCap] || 0.0;
      const dpL = echoL[(echoIdx - deepTapL + roomCap) % roomCap] || 0.0;
      const dpR = echoR[(echoIdx - deepTapR + roomCap) % roomCap] || 0.0;

      lpEarlyL += 0.045 * (dL - lpEarlyL);
      lpEarlyR += 0.045 * (dR - lpEarlyR);
      lpDeepL += 0.012 * (dpL - lpDeepL);
      lpDeepR += 0.012 * (dpR - lpDeepR);

      const mixEchoL = lpEarlyL * (1.0 - 0.5 * cfg.deepRoom) + lpDeepL * (0.5 * cfg.deepRoom);
      const mixEchoR = lpEarlyR * (1.0 - 0.5 * cfg.deepRoom) + lpDeepR * (0.5 * cfg.deepRoom);

      echoL[echoIdx] = levelSoftLimit(inL * 0.45 + mixEchoR * echoFb, 0.68);
      echoR[echoIdx] = levelSoftLimit(inR * 0.45 + mixEchoL * echoFb, 0.68);
      echoIdx = (echoIdx + 1) % roomCap;

      resStateL += resoAlpha * (inL + resStateR * resoFbGain - resStateL);
      resStateR += resoAlpha * (inR + resStateL * resoFbGain - resStateR);
      const resMixL = resStateL * cfg.resoFb * 0.45;
      const resMixR = resStateR * cfg.resoFb * 0.45;

      const outSampleL = inL * dry + mixEchoL * echoWet + resMixL;
      const outSampleR = inR * dry + mixEchoR * echoWet + resMixR;

      lpL += lpAlpha * (outSampleL - lpL);
      lpR += lpAlpha * (outSampleR - lpR);

      const sL = levelSoftLimit(lpL * gainOut, 0.90);
      const sR = levelSoftLimit(lpR * gainOut, 0.90);
      outL[i] = sL;
      outR[i] = sR;

      const monoS = 0.5 * (sL + sR);
      rmsAcc += monoS * monoS;
      const absS = Math.max(Math.abs(sL), Math.abs(sR));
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
      lastNow = now;

      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.6;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) {
        pendingBurst = 0.75;
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt: clamp(modAmt * 0.5, 0.05, 0.8) });

      // CV0 + CVIN: Grundtonhöhe
      const pitchFactor = Math.pow(2, clamp(cv0 * 0.35 + cvin.value * 0.15 + bNo * 0.05, -0.7, 0.7));
      const baseHz = clamp(numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 28, 440, 95) * pitchFactor, 20, 620);

      // Attraktor & Rauschtyp direkt aus Parametern
      const attract = Math.round(numParam(params, ['ATTRACT', 'attract'], 0, 2, 0));
      const noiseTp = Math.round(numParam(params, ['NOISE_TP', 'noise_tp', 'noiseTp'], 0, 3, 0));

      // CV1 + Brain Energy: Chaos-Rate & Drift
      const chaosRt = clamp(normParam(params, ['CHAOS_RT', 'chaos_rt', 'chaosRt'], 0.48) + cv1 * 0.14 + cvin.mag * 0.08 + bEn * 0.10, 0.0, 1.0);
      const driftSlw = clamp(normParam(params, ['DRIFT_SLW', 'drift_slw', 'driftSlw'], 0.62) + bEn * 0.08, 0.0, 1.0);
      const noiseLv = clamp(normParam(params, ['NOISE_LV', 'noise_lv', 'noiseLv'], 0.42) + bEn * 0.08, 0.0, 1.0);

      // CV2 + Brain Tension: Wavefolder-Drive, Resonanz-Feedback & Tiefpass-Filter
      const foldDrv = clamp(normParam(params, ['FOLD_DRV', 'fold_drv', 'foldDrv'], 0.38) + cv2 * 0.14 + bTe * 0.10, 0.0, 1.0);
      const resoFb = clamp(normParam(params, ['RESO_FB', 'reso_fb', 'resoFb'], 0.36) + cv2 * 0.12 + bTe * 0.10, 0.0, 1.0);
      const cutoff = clamp(normParam(params, ['CUTOFF', 'cutoff'], 0.58) + cv2 * 0.14 + bTe * 0.10, 0.0, 1.0);

      // CV3 + Brain Novelty: Stereo-Breite & Raumtiefe
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.84) + cv3 * 0.12, 0.0, 1.0);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.64) + cv3 * 0.12 + bNo * 0.08, 0.0, 1.0);
      const deepRoom = clamp(normParam(params, ['DEEP_ROOM', 'deep_room', 'deepRoom'], 0.56) + bNo * 0.08, 0.0, 1.0);

      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0.0, 1.0);

      liveCfg = {
        attract, noiseTp, chaosRt, noiseLv, foldDrv, cutoff, resoFb, baseHz, space, deepRoom, stereoW, driftSlw, level,
      };
      void shaped;

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        pendingBurst = 0.80;
      }
      lastGateHigh = gateHigh;

      if (Math.abs(cv1) > 0.80) {
        pendingBurst = 0.75;
      }
    },
    getTelemetry() {
      const chaosMag = clamp(Math.sqrt(ax * ax + ay * ay) / 20.0, 0, 1);
      return {
        engine: 'chaos_lab',
        attract: liveCfg.attract,
        chaosMag: Number(chaosMag.toFixed(4)),
        burstEnv: Number(clamp(burstEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          spectralTilt: Number(clamp(liveCfg.cutoff * 0.7 + liveCfg.noiseLv * 0.3, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp(Math.tanh(ax * 0.08) * 0.7 + burstEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: (burstEnv > 0.45 || analysisPeak > 0.65) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'BURST' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        pendingBurst = 0.85;
      }
    },
    onGate() {
      pendingBurst = 0.75;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
