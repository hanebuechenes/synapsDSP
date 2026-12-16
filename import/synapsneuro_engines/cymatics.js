import { createCvShaper } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const GRID_N = 24;
const GRID_CELLS = GRID_N * GRID_N;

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

function softSat(x, ceiling = 0.88) {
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
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.25, depth: 0.25, maxLfoHz: 0.6 });

  let lastCvinGate = false;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const uCurr = new Float32Array(GRID_CELLS);
  const uPrev = new Float32Array(GRID_CELLS);

  const roomCap = Math.max(16384, Math.floor(sr * 2.5));
  const echoL = new Float32Array(roomCap);
  const echoR = new Float32Array(roomCap);
  let echoIdx = 0;

  let clkPhase = 0.0;
  let scanPhaseX = 0.3;
  let scanPhaseY = 1.7;
  let activeHitX = 0.35;
  let activeHitY = 0.40;
  let queuedImpulse = 0.0;
  let fdtdAccum = 0.0;

  let lpOutL = 0.0;
  let lpOutR = 0.0;
  let lpDeepL = 0.0;
  let lpDeepR = 0.0;
  let hpOutL = 0.0;
  let hpOutR = 0.0;

  let pickX = 0.5;
  let pickY = 0.5;
  let lastNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;

  let liveCfg = {
    hitX: 0.35,
    hitY: 0.40,
    scanSpd: 0.52,
    scanDep: 0.85,
    stiff: 0.64,
    decay: 0.84,
    pitch: 105,
    strikeR: 0.50,
    stereoW: 0.82,
    space: 0.52,
    deepRoom: 0.48,
    level: 0.70,
  };

  function excitePlate(strength = 0.85, cfg = liveCfg, jitter = true) {
    const s = clamp(strength, 0.1, 1.0);
    activeHitX = clamp(cfg.hitX + (jitter ? randSigned() * 0.08 : 0.0), 0.12, 0.88);
    activeHitY = clamp(cfg.hitY + (jitter ? randSigned() * 0.08 : 0.0), 0.12, 0.88);
    queuedImpulse = Math.max(queuedImpulse, s * 0.85);

    const cx = Math.floor(activeHitX * (GRID_N - 3)) + 1;
    const cy = Math.floor(activeHitY * (GRID_N - 3)) + 1;

    for (let dy = -1; dy <= 1; dy++) {
      for (let dx = -1; dx <= 1; dx++) {
        const x = clamp(cx + dx, 1, GRID_N - 2);
        const y = clamp(cy + dy, 1, GRID_N - 2);
        const w = (dx === 0 && dy === 0) ? 1.0 : ((dx === 0 || dy === 0) ? 0.5 : 0.25);
        const idx = y * GRID_N + x;
        uCurr[idx] = clamp(uCurr[idx] + s * 0.36 * w, -0.9, 0.9);
      }
    }
  }

  function stepPlateFdtd(stiffness, decay, hitX, hitY, impulse) {
    if (impulse > 0.0005) {
      const cx = Math.floor(clamp(hitX, 0.12, 0.88) * (GRID_N - 3)) + 1;
      const cy = Math.floor(clamp(hitY, 0.12, 0.88) * (GRID_N - 3)) + 1;
      const idx = cy * GRID_N + cx;
      uCurr[idx] = clamp(uCurr[idx] + impulse * 0.13, -0.9, 0.9);
    }

    const c2 = clamp(0.04 + stiffness * 0.205, 0.04, 0.245);
    const damp = clamp(0.945 + Math.pow(decay, 1.35) * 0.0535, 0.945, 0.9992);

    for (let y = 1; y < GRID_N - 1; y++) {
      const row = y * GRID_N;
      for (let x = 1; x < GRID_N - 1; x++) {
        const idx = row + x;
        const c = uCurr[idx];
        const lap =
          uCurr[idx - 1] +
          uCurr[idx + 1] +
          uCurr[idx - GRID_N] +
          uCurr[idx + GRID_N] -
          4.0 * c;

        const next = clamp((2.0 * c - uPrev[idx] + c2 * lap) * damp, -0.9, 0.9);
        uPrev[idx] = c;
        uCurr[idx] = next;
      }
    }

    for (let i = 0; i < GRID_N; i++) {
      uCurr[i] = 0.0;
      uCurr[(GRID_N - 1) * GRID_N + i] = 0.0;
      uCurr[i * GRID_N] = 0.0;
      uCurr[i * GRID_N + (GRID_N - 1)] = 0.0;
    }
  }

  function samplePlate(nx, ny) {
    const gx = clamp(nx, 0.08, 0.92) * (GRID_N - 1);
    const gy = clamp(ny, 0.08, 0.92) * (GRID_N - 1);
    const x0 = Math.max(0, Math.min(GRID_N - 2, Math.floor(gx)));
    const y0 = Math.max(0, Math.min(GRID_N - 2, Math.floor(gy)));
    let fx = gx - x0;
    let fy = gy - y0;
    fx = fx * fx * (3.0 - 2.0 * fx);
    fy = fy * fy * (3.0 - 2.0 * fy);

    const i00 = y0 * GRID_N + x0;
    const i10 = i00 + 1;
    const i01 = i00 + GRID_N;
    const i11 = i01 + 1;

    const top = uCurr[i00] + fx * (uCurr[i10] - uCurr[i00]);
    const bot = uCurr[i01] + fx * (uCurr[i11] - uCurr[i01]);
    return top + fy * (bot - top);
  }

  excitePlate(0.95, liveCfg, true);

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

    const hitX = clamp(cfg.hitX, 0.1, 0.9);
    const hitY = clamp(cfg.hitY, 0.1, 0.9);
    const scanSpd = clamp(cfg.scanSpd, 0.0, 1.0);
    const scanDep = clamp(cfg.scanDep, 0.0, 1.0);
    const stiff = clamp(cfg.stiff, 0.05, 0.95);
    const decay = clamp(cfg.decay, 0.05, 0.99);
    const pitchHz = clamp(cfg.pitch, 40, 440);
    const strikeRate = clamp(cfg.strikeR * 4.5, 0.0, 4.5);
    const stereoW = clamp(cfg.stereoW, 0.0, 1.0);
    const space = clamp(cfg.space, 0.0, 1.0);
    const deepRoom = clamp(cfg.deepRoom, 0.0, 1.0);

    const spdX = 0.05 + scanSpd * 2.4;
    const spdY = 0.04 + scanSpd * 2.0;
    scanPhaseX = wrapTwoPi(scanPhaseX + TWO_PI * spdX * blockSec);
    scanPhaseY = wrapTwoPi(scanPhaseY + TWO_PI * spdY * blockSec);

    const rad = 0.03 + 0.42 * scanDep;
    const targetX = clamp(hitX + rad * Math.sin(scanPhaseX), 0.1, 0.9);
    const targetY = clamp(hitY + rad * Math.cos(scanPhaseY), 0.1, 0.9);
    pickX += 0.25 * (targetX - pickX);
    pickY += 0.25 * (targetY - pickY);

    if (strikeRate > 0.02) {
      clkPhase += strikeRate * blockSec;
      if (clkPhase >= 1.0) {
        clkPhase -= 1.0;
        excitePlate(0.65 + 0.30 * rand01(), cfg, true);
      }
    }

    const stepsPerSec = clamp(pitchHz * (18.0 + stiff * 28.0), 700, 8600);
    fdtdAccum += stepsPerSec * blockSec;
    const nSteps = Math.min(20, Math.floor(fdtdAccum));
    fdtdAccum -= nSteps;

    const stepImpulse = queuedImpulse * 0.55;
    queuedImpulse *= 0.45;
    const microStir = (0.008 + 0.012 * (1.0 - decay * 0.4)) * randSigned();

    for (let s = 0; s < nSteps; s++) {
      stepPlateFdtd(stiff, decay, hitX, hitY, s === 0 ? (stepImpulse + microStir) : microStir * 0.5);
    }

    const pL = samplePlate(pickX, pickY);
    const pR = samplePlate(clamp(1.0 - pickX * 0.8, 0.1, 0.9), clamp(1.0 - pickY * 0.8, 0.1, 0.9));

    const delaySamples = Math.floor(clamp(sr * (0.025 + space * 0.19), 16, roomCap - 16));
    const deepSamples = Math.floor(clamp(sr * (0.28 + deepRoom * 1.35), 64, roomCap - 16));
    const fb = clamp((0.14 + space * 0.44) * (0.55 + 0.45 * deepRoom), 0.0, 0.62);
    const wet = clamp(space * 0.60, 0.0, 0.65);
    const dry = 1.0 - 0.18 * wet;

    const hpAlpha = clamp(TWO_PI * 65.0 * invSr, 0.001, 0.05);
    const cutHz = clamp(pitchHz * (2.5 + stiff * 11.0), 180, 8500);
    const lpAlpha = clamp((TWO_PI * cutHz) / (sr + TWO_PI * cutHz), 0.02, 0.88);

    const gainOut = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

        let rmsAcc = 0.0;
    let peakHold = 0.0;

    for (let i = 0; i < frames; i++) {
      const mid = 0.5 * (pL + pR);
      const side = 0.5 * (pL - pR) * (0.15 + 1.65 * stereoW);
      const sL = (mid + side) * 0.65;
      const sR = (mid - side) * 0.65;

      const dL = echoL[(echoIdx - delaySamples + roomCap) % roomCap] || 0.0;
      const dR = echoR[(echoIdx - delaySamples + roomCap) % roomCap] || 0.0;
      const dpL = echoL[(echoIdx - deepSamples + roomCap) % roomCap] || 0.0;
      const dpR = echoR[(echoIdx - deepSamples + roomCap) % roomCap] || 0.0;

      lpDeepL += 0.014 * (dpL - lpDeepL);
      lpDeepR += 0.014 * (dpR - lpDeepR);

      const echoMixL = dL * (1.0 - 0.5 * deepRoom) + lpDeepL * (0.5 * deepRoom);
      const echoMixR = dR * (1.0 - 0.5 * deepRoom) + lpDeepR * (0.5 * deepRoom);

      echoL[echoIdx] = softSat(sL * 0.55 + echoMixR * fb, 0.90);
      echoR[echoIdx] = softSat(sR * 0.55 + echoMixL * fb, 0.90);
      echoIdx = (echoIdx + 1) % roomCap;

      const mixL = sL * dry + echoMixL * wet;
      const mixR = sR * dry + echoMixR * wet;

      lpOutL += lpAlpha * (mixL - lpOutL);
      lpOutR += lpAlpha * (mixR - lpOutR);

      hpOutL += hpAlpha * (lpOutL - hpOutL);
      hpOutR += hpAlpha * (lpOutR - hpOutR);

      const cleanL = lpOutL - hpOutL;
      const cleanR = lpOutR - hpOutR;

      const _yL = softSat(cleanL * gainOut, 0.58);
      const _yR = softSat(cleanR * gainOut, 0.58);
      outL[i] = _yL;
      outR[i] = _yR;
      const _m = 0.5 * (_yL + _yR);
      rmsAcc += _m * _m;
      const _pk = Math.max(Math.abs(_yL), Math.abs(_yR));
      if (_pk > peakHold) peakHold = _pk;
    }

    if (frames > 0) {
      analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
      analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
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
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.25;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) {
        excitePlate(clamp(0.8 + cvin.mag * 0.25, 0.5, 1.0), liveCfg, true);
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt: clamp(modAmt * 0.35, 0, 0.35) });
      const pitchFactor = Math.pow(2, clamp(cv0 * 0.25 + cvin.value * 0.10 + bNo * 0.04, -0.45, 0.45));

      const hitX = clamp(normParam(params, ['HIT_X', 'hit_x', 'hitX'], 0.35) + bNo * 0.08, 0.05, 0.95);
      const hitY = clamp(normParam(params, ['HIT_Y', 'hit_y', 'hitY'], 0.40) + bEn * 0.08, 0.05, 0.95);
      const scanSpd = clamp(normParam(params, ['SCAN_SPD', 'scan_spd', 'scanSpd'], 0.52) + cv1 * 0.12 + bEn * 0.10, 0.0, 1.0);
      const scanDep = clamp(normParam(params, ['SCAN_DEP', 'scan_dep', 'scanDep'], 0.85) + bNo * 0.08, 0.0, 1.0);
      const stiff = clamp(normParam(params, ['STIFF', 'stiff'], 0.64) + cv2 * 0.14 + bTe * 0.10, 0.05, 0.95);
      const decay = clamp(normParam(params, ['DECAY', 'decay'], 0.84) + bEn * 0.06, 0.05, 0.99);
      const pitch = clamp(numParam(params, ['PITCH', 'pitch', 'BASE_HZ', 'baseHz'], 40, 440, 105) * pitchFactor, 35, 680);
      const strikeR = clamp(normParam(params, ['STRIKE_R', 'strike_r', 'strikeR'], 0.50) + cvin.mag * 0.08, 0.0, 1.0);
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.82) + cv3 * 0.10, 0.0, 1.0);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.52) + cv3 * 0.12 + bNo * 0.08, 0.0, 1.0);
      const deepRoom = clamp(normParam(params, ['DEEP_ROOM', 'deep_room', 'deepRoom'], 0.48) + bTe * 0.08, 0.0, 1.0);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.70), 0.0, 1.0);

      liveCfg = {
        hitX, hitY, scanSpd, scanDep, stiff, decay, pitch, strikeR, stereoW, space, deepRoom, level,
      };
      void shaped;

      if (Math.abs(cv1) > 0.85) {
        excitePlate(0.80, liveCfg, true);
      }
    },
    getTelemetry() {
      return {
        engine: 'cymatics',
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
      if (!k || k === 'STRIKE' || k === 'SYNC_TRG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT' || k === 'PULSE') {
        excitePlate(0.90, liveCfg, true);
      }
    },
    onGate() {
      excitePlate(0.80, liveCfg, true);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
