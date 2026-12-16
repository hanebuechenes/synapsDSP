import { createCvShaper } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const LEVELS = 5;

const CANTOR_RATIOS = [
  0.5, 0.75, 1.0, 1.125, 1.3333, 1.5, 1.875, 2.0, 2.25, 2.6667, 3.0,
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function lerp(a, b, t) {
  return a + (b - a) * t;
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TWO_PI;
  if (x < 0) x += TWO_PI;
  return x;
}

function softClip(x, lim = 0.92) {
  if (!Number.isFinite(x)) return 0;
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

function evalCantorPos(u, depth, carveJitter) {
  let x = u - Math.floor(u);
  let active = true;
  let gapDepth = 0;
  const thirdSpan = clamp(1.0 / 3.0 - 0.04 * carveJitter, 0.22, 0.36);

  for (let d = 1; d <= depth; d++) {
    const gapStart = thirdSpan;
    const gapEnd = 1.0 - thirdSpan;
    if (x >= gapStart && x < gapEnd) {
      active = false;
      gapDepth = d;
      break;
    }
    if (x >= gapEnd) {
      x = (x - gapEnd) / thirdSpan;
    } else {
      x = x / thirdSpan;
    }
  }

  return { active, gapDepth, subFrac: x };
}

function pickRatioForLevel(level, cfg) {
  const baseIdx = clamp(Math.round(level * 2.0 + cfg.driftMix * 2.0), 0, CANTOR_RATIOS.length - 1);
  const spread = Math.max(1, Math.round(1 + cfg.driftMix * 2.5));
  const offset = Math.floor((Math.random() * 2 - 1) * spread);
  const idx = clamp(baseIdx + offset, 0, CANTOR_RATIOS.length - 1);
  return CANTOR_RATIOS[idx];
}

export function createEngine({ audioCtx, out }) {
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.65, depth: 0.12, maxLfoHz: 0.25 });

  const proc = audioCtx.createScriptProcessor(2048, 0, 2);

  let liveCfg = {
    baseHz: 146,
    gridHz: 4.0,
    depth: 4,
    timeScale: 0.72,
    driftMix: 0.68,
    gapCarve: 0.64,
    toneLp: 1650,
    stereoW: 0.92,
    space: 0.80,
    deepTail: 0.74,
    echoFb: 0.54,
    level: 0.74,
  };

  const gridPhases = new Float64Array(LEVELS);
  const smoothGate = new Float64Array(LEVELS);
  const curLevelHz = new Float64Array(LEVELS);
  const tonePhases = new Float64Array(LEVELS);
  const overPhases = new Float64Array(LEVELS);
  const vibPhases = new Float64Array(LEVELS);
  const levelRatios = new Float64Array(LEVELS);

  for (let l = 0; l < LEVELS; l++) {
    gridPhases[l] = (l * 0.19) % 1.0;
    smoothGate[l] = 0.5;
    levelRatios[l] = CANTOR_RATIOS[clamp(l * 2 + 1, 0, CANTOR_RATIOS.length - 1)];
    curLevelHz[l] = 146 * levelRatios[l];
    tonePhases[l] = l * 1.1;
    overPhases[l] = l * 0.7;
    vibPhases[l] = l * 1.3;
  }

  const roomCap = Math.max(1, Math.floor(sr * 3.2));
  const roomL = new Float32Array(roomCap);
  const roomR = new Float32Array(roomCap);
  let roomIdx = 0;

  let lpEarlyL = 0;
  let lpEarlyR = 0;
  let lpDeepL = 0;
  let lpDeepR = 0;
  let lpOutL = 0;
  let lpOutR = 0;

  let driftPhaseA = 0.3;
  let driftPhaseB = 1.7;
  let lastNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
  let lastCvinGate = false;
  let pendingSplit = false;

  const levelRateMul = [0.61803398875, 0.78615137776, 1.0, 1.27201964951, 1.61803398875];

  let telSumSq = 0;
  let telSamples = 0;
  let telPeak = 0;
  let telClips = 0;

  function snapshotTelemetry() {
    const rms = telSamples > 0 ? Math.sqrt(telSumSq / telSamples) : 0;
    const peak = telPeak;
    const clips = telClips;
    telSumSq = 0;
    telSamples = 0;
    telPeak = 0;
    telClips = 0;
    const activeVoices = Array.isArray(smoothGate)
      ? smoothGate.filter((g) => g > 0.02).length
      : 0;
    return {
      rms,
      peak,
      clipCount: clips,
      activeVoices,
      cvin: lastCvinGate ? 1 : 0,
      gridHz: liveCfg.gridHz,
      depth: liveCfg.depth,
    };
  }

  proc.onaudioprocess = (ev) => {
    let blkSumSq = 0;
    let blkPeak = 0;
    let blkClips = 0;
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;

    const cfg = liveCfg;
    const activeDepth = clamp(Math.round(cfg.depth), 1, LEVELS);

    const procDt = clamp(frames * invSr, 0.002, 0.12);
    // Sehr sanfte Mikro-Drift (kein starkes Pumpen mehr)
    driftPhaseA = wrapTwoPi(driftPhaseA + TWO_PI * (0.015 + 0.025 * cfg.driftMix) * procDt);
    driftPhaseB = wrapTwoPi(driftPhaseB + TWO_PI * (0.008 + 0.015 * cfg.driftMix) * procDt);

    const slowA = Math.sin(driftPhaseA);
    const slowB = Math.sin(driftPhaseB);

    if (pendingSplit) {
      pendingSplit = false;
      for (let l = 0; l < LEVELS; l++) {
        gridPhases[l] = (gridPhases[l] + 0.13 * (l + 1)) % 1.0;
        if (Math.random() < 0.55) {
          levelRatios[l] = pickRatioForLevel(l, cfg);
        }
      }
    }

    const pitchDrift = Math.pow(2, (0.015 * slowA + 0.010 * slowB) * cfg.driftMix);
    const rateDrift = clamp(1.0 + 0.06 * slowB * cfg.driftMix, 0.8, 1.25);
    const carveJitter = clamp(cfg.gapCarve * (0.3 + 0.4 * cfg.driftMix), 0.0, 1.0);
    const gapFloor = clamp((1.0 - cfg.gapCarve) * 0.32, 0.0, 0.32);

    const targetLevelHz = new Float64Array(LEVELS);
    const gateAlpha = new Float64Array(LEVELS);
    const uInc = new Float64Array(LEVELS);
    const lvlAmp = new Float64Array(LEVELS);

    for (let l = 0; l < LEVELS; l++) {
      const lvlRate = cfg.gridHz * (0.32 + 0.24 * l) * levelRateMul[l] * rateDrift;
      uInc[l] = clamp(lvlRate * invSr, 0.000003, 0.006);
      targetLevelHz[l] = clamp(cfg.baseHz * levelRatios[l] * pitchDrift, 45, 3200);

      const slewHz = lerp(6.0, 32.0, cfg.timeScale) / (1.0 + l * 0.20);
      gateAlpha[l] = clamp(TWO_PI * slewHz * invSr, 0.001, 0.06);
      lvlAmp[l] = (0.44 / Math.sqrt(activeDepth)) * (0.94 + 0.06 * Math.sin(driftPhaseA + l * 1.1));
    }

    const cutoffHz = clamp(cfg.toneLp * (0.95 + 0.05 * slowA), 220, 4800);
    const lpAlpha = clamp(TWO_PI * cutoffHz * invSr, 0.012, 0.78);
    const hzSlew = clamp(TWO_PI * (10.0 + 10.0 * cfg.driftMix) * invSr, 0.0005, 0.04);

    const spaceSpan = 0.2 + 1.0 * cfg.space;
    const tailSpan = 0.2 + 1.3 * cfg.deepTail;
    const tapEarlyL = Math.floor(clamp(sr * (0.10 + 0.28 * spaceSpan), 64, roomCap - 32));
    const tapEarlyR = Math.floor(clamp(sr * (0.18 + 0.34 * spaceSpan), 64, roomCap - 32));
    const tapDeepL = Math.floor(clamp(sr * (0.55 + 1.50 * tailSpan), 128, roomCap - 32));
    const tapDeepR = Math.floor(clamp(sr * (0.85 + 1.90 * tailSpan), 128, roomCap - 32));

    const fb = clamp((0.05 + 0.50 * cfg.echoFb) * (0.35 + 0.65 * cfg.space), 0.0, 0.60);
    const wet = clamp(0.05 + 0.55 * cfg.space, 0.0, 0.62);
    const dry = 1.0 - 0.15 * wet;

              let rmsAcc = 0.0;
          let peakHold = 0.0;

          for (let i = 0; i < frames; i++) {
      let sigL = 0.0;
      let sigR = 0.0;

      for (let l = 0; l < activeDepth; l++) {
        gridPhases[l] += uInc[l];
        if (gridPhases[l] >= 1.0) {
          gridPhases[l] -= 1.0;
          if (Math.random() < 0.15 + 0.30 * cfg.driftMix) {
            levelRatios[l] = pickRatioForLevel(l, cfg);
          }

          if (frames > 0) {
            analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
            analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
          }
        }

        const cPos = evalCantorPos(gridPhases[l], l + 1, carveJitter);
        const targetG = cPos.active
          ? (0.75 + 0.25 * Math.sin(cPos.subFrac * Math.PI))
          : (gapFloor * (0.5 + 0.5 * Math.abs(Math.sin(gridPhases[l] * Math.PI * 2.0))));

        smoothGate[l] += gateAlpha[l] * (targetG - smoothGate[l]);
        curLevelHz[l] += hzSlew * (targetLevelHz[l] - curLevelHz[l]);

        vibPhases[l] = wrapTwoPi(vibPhases[l] + TWO_PI * (2.0 + 0.6 * l) * invSr);
        const vib = 1.0 + Math.sin(vibPhases[l]) * (0.0008 + 0.0025 * cfg.driftMix);

        tonePhases[l] = wrapTwoPi(tonePhases[l] + TWO_PI * curLevelHz[l] * vib * invSr);
        overPhases[l] = wrapTwoPi(overPhases[l] + TWO_PI * curLevelHz[l] * 1.5 * vib * invSr);

        const overMix = clamp(0.12 + 0.20 * cfg.driftMix + 0.04 * l, 0.05, 0.42);
        const voice = Math.sin(tonePhases[l]) * (1.0 - overMix * 0.5) + Math.sin(overPhases[l]) * overMix;
        const sampleVal = voice * smoothGate[l] * lvlAmp[l];

        const pan = clamp(0.5 + ((l - (activeDepth - 1) * 0.5) * 0.24 * cfg.stereoW), 0.05, 0.95);
        sigL += sampleVal * (1.0 - pan);
        sigR += sampleVal * pan;
      }

      const eL = roomL[(roomIdx - tapEarlyL + roomCap) % roomCap] || 0.0;
      const eR = roomR[(roomIdx - tapEarlyR + roomCap) % roomCap] || 0.0;
      const dL = roomL[(roomIdx - tapDeepL + roomCap) % roomCap] || 0.0;
      const dR = roomR[(roomIdx - tapDeepR + roomCap) % roomCap] || 0.0;

      lpEarlyL += 0.025 * (eL - lpEarlyL);
      lpEarlyR += 0.025 * (eR - lpEarlyR);
      lpDeepL += 0.011 * (dL - lpDeepL);
      lpDeepR += 0.011 * (dR - lpDeepR);

      const echoMixL = lpEarlyL * (1.0 - 0.5 * cfg.deepTail) + lpDeepL * (0.5 * cfg.deepTail);
      const echoMixR = lpEarlyR * (1.0 - 0.5 * cfg.deepTail) + lpDeepR * (0.5 * cfg.deepTail);

      roomL[roomIdx] = softClip(sigL * 0.52 + echoMixR * fb * 0.78 + echoMixL * fb * 0.22, 0.90);
      roomR[roomIdx] = softClip(sigR * 0.52 + echoMixL * fb * 0.78 + echoMixR * fb * 0.22, 0.90);
      roomIdx = (roomIdx + 1) % roomCap;

      const mixL = sigL * dry + echoMixL * wet;
      const mixR = sigR * dry + echoMixR * wet;

      lpOutL += lpAlpha * (mixL - lpOutL);
      lpOutR += lpAlpha * (mixR - lpOutR);

      const gainOut = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;
      const yL = softClip(lpOutL * gainOut, 0.92);
      const yR = softClip(lpOutR * gainOut, 0.92);
      outL[i] = yL;
      outR[i] = yR;

      const m = Math.max(Math.abs(yL), Math.abs(yR));
      if (m > blkPeak) blkPeak = m;
      if (Math.abs(lpOutL * gainOut) >= 0.90 || Math.abs(lpOutR * gainOut) >= 0.90) blkClips += 1;
      blkSumSq += 0.5 * (yL * yL + yR * yR);
    }

    if (frames > 0) {
      telSumSq += blkSumSq;
      telSamples += frames;
      if (blkPeak > telPeak) telPeak = blkPeak;
      telClips += blkClips;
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
      const now = Number.isFinite(payload.now) ? payload.now : (Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0);
      lastNow = now;

      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.5;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) pendingSplit = true;
      lastCvinGate = cvin.gate;

      // Gezielte, getrennte CV- und Brain-Zuweisungen (kein wildes Pumpen)
      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;

      const shaped = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt: clamp(modAmt * 0.4, 0.05, 0.6) });

      // CV0 + CVIN: Tonhöhe / Register
      const cvPitch = clamp(cv0 * 0.25 + cvin.value * 0.15 + bNo * 0.05, -0.5, 0.5);
      const pitchFactor = Math.pow(2, cvPitch);

      // CV1 + Brain Energy: Grid-Tempo (Rastergeschwindigkeit)
      const baseGrid = numParam(params, ['GRID_HZ', 'grid_hz', 'gridHz'], 0.5, 20, 4.0);
      const gridHz = clamp(baseGrid + cv1 * 1.5 + cvin.mag * 0.8 + bEn * 0.8, 0.25, 20);

      // Parameter direkt aus Reglern, mit sauberem, gezieltem CV/Brain-Feinschliff
      const baseHz = clamp(numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 45, 600, 146) * pitchFactor, 40, 720);
      const depth = Math.round(numParam(params, ['DEPTH', 'depth'], 1, 5, 4));
      const timeScale = clamp(normParam(params, ['TIME_SCALE', 'time_scale', 'timeScale'], 0.72) + cv1 * 0.08, 0.0, 1.0);
      const driftMix = clamp(normParam(params, ['DRIFT_MIX', 'drift_mix', 'driftMix'], 0.68) + bNo * 0.08, 0.0, 1.0);

      // CV2 + Brain Tension: Lücken-Tiefe & Filter-Cutoff
      const gapCarve = clamp(normParam(params, ['GAP_CARVE', 'gap_carve', 'gapCarve'], 0.64) + cv2 * 0.12 + bTe * 0.08, 0.0, 1.0);
      const toneLp = clamp(numParam(params, ['TONE_LP', 'tone_lp', 'toneLp'], 220, 4200, 1650) * (1.0 + cv2 * 0.15 + bTe * 0.08), 220, 4200);

      // CV3 + Brain Novelty: Stereo-Breite & Raum
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.92) + cv3 * 0.12, 0.0, 1.0);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.80) + cv3 * 0.10 + bNo * 0.08, 0.0, 1.0);
      const deepTail = clamp(normParam(params, ['DEEP_TAIL', 'deep_tail', 'deepTail'], 0.74) + bTe * 0.06, 0.0, 1.0);
      const echoFb = clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.54) + bEn * 0.06, 0.0, 1.0);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.74), 0.0, 1.0);
      if (level <= 0.005) { level = 0; }

      liveCfg = {
        baseHz, gridHz, depth, timeScale, driftMix, gapCarve, toneLp, stereoW, space, deepTail, echoFb, level,
      };
      void shaped;

      if (Math.abs(cv1) > 0.82) {
        pendingSplit = true;
      }
      return {
        telemetry: snapshotTelemetry(),
      };
    },
    getTelemetry() {
      return snapshotTelemetry();
    },
    getTelemetry() {
      return {
        engine: 'cantor_gitter',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      if (actionKey === 'SPLIT_TRG' || actionKey === 'SYNC_TRG' || actionKey === 'CELL_STIR' || !actionKey) {
        pendingSplit = true;
      }
    },
    onGate() {
      pendingSplit = true;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
