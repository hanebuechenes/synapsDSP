import { createCvShaper, createParamSmoother } from './cv_util.js';

const SOL_TWO_PI = Math.PI * 2;
const PLANET_COUNT = 9;
const BASE_FREQ_HZ = [
  126.22, // 0: Sonne
  141.27, // 1: Merkur
  221.23, // 2: Venus
  136.10, // 3: Erde
  144.72, // 4: Mars
  183.58, // 5: Jupiter
  147.85, // 6: Saturn
  207.36, // 7: Uranus
  211.44  // 8: Neptun
];
const ORBIT_RADIUS = [0.15, 0.28, 0.40, 0.52, 0.65, 0.82, 1.00, 1.18, 1.35];
const ORBIT_RATE = [0.020, 0.160, 0.115, 0.090, 0.068, 0.042, 0.029, 0.019, 0.013];
const PARAM_KEYS = [
  'warpSpd', 'doppler', 'focus', 'proxim',
  'stormJup', 'ringSat', 'trans', 'space',
  'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % SOL_TWO_PI;
  if (x < 0) x += SOL_TWO_PI;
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
  const sr = clamp(audioCtx.sampleRate || 48000, 8000, 192000);
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.03, depth: 0.35, maxLfoHz: 1.5 });

  let rngState = 0x50144157 >>> 0;
  function rand01() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return rngState / 4294967296;
  }

  const phases = new Float32Array(PLANET_COUNT);
  const orbitAngles = new Float32Array(PLANET_COUNT);
  const smoothGains = new Float32Array(PLANET_COUNT);
  const smoothPans = new Float32Array(PLANET_COUNT);

  for (let p = 0; p < PLANET_COUNT; p++) {
    phases[p] = rand01() * SOL_TWO_PI;
    orbitAngles[p] = p * 0.72;
    smoothGains[p] = (p === 0 || p === 3) ? 0.5 : 0.15;
    smoothPans[p] = 0.5;
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      warpSpd: 0.45,
      doppler: 0.40,
      focus: 0,
      proxim: 0.65,
      stormJup: 0.45,
      ringSat: 0.50,
      trans: 0,
      space: 0.58,
      stereoW: 0.85,
      level: 0.65,
    },
    0.015
  );

  let shipPhase = 0.25;
  let jupiterStorm = 0.0;
  let stormEnv = 0.0;
  let ringPhase = 0.0;
  let lpL = 0.0;
  let lpR = 0.0;
  let closestPlanetIdx = 0;
  let closestDistVal = 1.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;

  const echoLen = Math.max(8192, Math.floor(sr * 0.22));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerWarpJump() {
    shipPhase = wrapTwoPi(shipPhase + 0.65 + rand01() * 0.85);
    for (let p = 0; p < PLANET_COUNT; p++) {
      orbitAngles[p] = wrapTwoPi(orbitAngles[p] + 0.22 * (0.5 + rand01()));
    }
    stormEnv = Math.max(stormEnv, 0.75);
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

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

    const warpNorm = clamp(smoother.get('warpSpd'), 0.0, 1.0);
    const dopplerNorm = clamp(smoother.get('doppler'), 0.0, 1.0);
    const focusIdx = Math.round(clamp(smoother.get('focus'), 0.0, PLANET_COUNT));
    const proximNorm = clamp(smoother.get('proxim'), 0.0, 1.0);
    const stormNorm = clamp(smoother.get('stormJup'), 0.0, 1.0);
    const ringNorm = clamp(smoother.get('ringSat'), 0.0, 1.0);
    const transSemis = clamp(smoother.get('trans'), -24.0, 24.0);
    const pitchScale = Math.pow(2.0, transSemis / 12.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const warpRate = 0.015 + warpNorm * 0.24;
    shipPhase = wrapTwoPi(shipPhase + SOL_TWO_PI * warpRate * blockSec);

    const shipR = 0.10 + 1.25 * (0.5 + 0.5 * Math.sin(shipPhase * 0.5));
    const shipX = shipR * Math.cos(shipPhase);
    const shipY = shipR * 0.78 * Math.sin(shipPhase);

    if (rand01() < (0.012 + stormNorm * 0.045) * blockSec * 60.0) {
      stormEnv = Math.max(stormEnv, 0.25 + 0.75 * rand01());
    }
    stormEnv *= clamp(1.0 - (1.8 - stormNorm * 0.9) * blockSec, 0.80, 0.9995);
    if (Math.abs(stormEnv) < 1e-12) stormEnv = 0.0;

    ringPhase = wrapTwoPi(ringPhase + SOL_TWO_PI * (0.22 + ringNorm * 1.45) * blockSec);
    const ringMod = Math.sin(ringPhase);

    const targetFreqs = new Float32Array(PLANET_COUNT);
    const targetGains = new Float32Array(PLANET_COUNT);
    const targetPans = new Float32Array(PLANET_COUNT);

    let closestDist = 999.0;
    let closestPlanet = 0;
    let weightSum = 0.0;

    const tx = -Math.sin(shipPhase);
    const ty = 0.78 * Math.cos(shipPhase);

    for (let p = 0; p < PLANET_COUNT; p++) {
      orbitAngles[p] = wrapTwoPi(orbitAngles[p] + SOL_TWO_PI * ORBIT_RATE[p] * (0.15 + warpNorm * 2.5) * blockSec);

      const px = ORBIT_RADIUS[p] * Math.cos(orbitAngles[p]);
      const py = ORBIT_RADIUS[p] * Math.sin(orbitAngles[p]);

      const dx = px - shipX;
      const dy = py - shipY;
      const dist = Math.hypot(dx, dy) || 1.0;

      const invDist = 1.0 / Math.max(dist, 0.08);
      const nx = dx * invDist;
      const ny = dy * invDist;

      const radialVel = (nx * tx + ny * ty) * (0.2 + warpNorm * 1.5);
      const dopplerRatio = clamp(1.0 - radialVel * 0.035 * dopplerNorm, 0.92, 1.08);

      targetFreqs[p] = clamp(BASE_FREQ_HZ[p] * pitchScale * dopplerRatio, 36.0, 1800.0);

      const crossDir = tx * ny - ty * nx;
      targetPans[p] = clamp(0.5 + crossDir * 0.48 * stereoNorm, 0.05, 0.95);

      const proxBase = clamp(1.0 / (1.0 + dist * (1.2 + proximNorm * 2.2)), 0.0, 1.0);
      const proxCurve = proxBase > 0.0 ? Math.pow(proxBase, 0.7 + proximNorm) : 0.0;
      let focusWeight = 1.0;
      if (focusIdx >= 1 && focusIdx <= PLANET_COUNT) {
        focusWeight = p === (focusIdx - 1) ? 1.0 : 0.08;
      }

      const w = proxCurve * focusWeight;
      targetGains[p] = w;
      weightSum += w;

      if (dist < closestDist) {
        closestDist = dist;
        closestPlanet = p;
      }
    }

    closestPlanetIdx = closestPlanet;
    closestDistVal = closestDist;

    const invWeight = weightSum > 0.05 ? (1.0 / weightSum) : (1.0 / PLANET_COUNT);
    const smoothAlpha = clamp(12.0 * blockSec, 0.005, 0.35);

    const phaseInc = new Float32Array(PLANET_COUNT);
    const voiceGainL = new Float32Array(PLANET_COUNT);
    const voiceGainR = new Float32Array(PLANET_COUNT);

    jupiterStorm = wrapTwoPi(jupiterStorm);
    for (let p = 0; p < PLANET_COUNT; p++) {
      smoothGains[p] += smoothAlpha * ((targetGains[p] * invWeight * 1.2) - smoothGains[p]);
      smoothPans[p] += smoothAlpha * (targetPans[p] - smoothPans[p]);

      const amp = smoothGains[p] * 0.68;
      voiceGainL[p] = amp * (1.0 - smoothPans[p]);
      voiceGainR[p] = amp * smoothPans[p];
      phaseInc[p] = (SOL_TWO_PI * targetFreqs[p]) * invSr;
      phases[p] = wrapTwoPi(phases[p]);
    }

    const echoTapL = Math.floor(clamp(sr * (0.055 + 0.055 * spaceNorm), 32.0, echoLen - 16));
    const echoTapR = Math.floor(clamp(sr * (0.080 + 0.060 * spaceNorm), 32.0, echoLen - 16));
    const echoFb = clamp(0.10 + 0.24 * spaceNorm, 0.0, 0.36);
    const echoWet = clamp(0.08 + 0.28 * spaceNorm, 0.0, 0.36);
    const dry = 1.0 - 0.20 * echoWet;
    const lpAlpha = clamp(SOL_TWO_PI * (1400.0 + 2200.0 * (1.0 - spaceNorm * 0.4)) * invSr, 0.02, 0.65);

    const stormInc = SOL_TWO_PI * (3.5 + stormNorm * 19.0) * invSr;
    const stormAmp = (0.5 + 0.5 * stormEnv) * stormNorm;
    const satMod = 1.0 + 0.22 * ringMod * ringNorm;

            let rmsAcc = 0.0;
        let peakHold = 0.0;

        for (let i = 0; i < frames; i++) {
      jupiterStorm += stormInc;
      const stormWave = Math.sin(jupiterStorm) * stormAmp;

      let mixL = 0.0;
      let mixR = 0.0;

      for (let p = 0; p < PLANET_COUNT; p++) {
        phases[p] += phaseInc[p];
        if (phases[p] >= SOL_TWO_PI) phases[p] -= SOL_TWO_PI;

        let phaseVal = phases[p];
        if (p === 5) {
          phaseVal += stormWave * 1.4;
        }

        if (frames > 0) {
          analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
          analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
        }

        let core = Math.sin(phaseVal);
        if (p === 6) {
          core *= satMod;
        }

        mixL += core * voiceGainL[p];
        mixR += core * voiceGainR[p];
      }

      const idxL = (echoIdx - echoTapL + echoLen) % echoLen;
      const idxR = (echoIdx - echoTapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = levelSoftLimit(mixL * 0.35 + dR * echoFb, 0.42);
      echoR[echoIdx] = levelSoftLimit(mixR * 0.35 + dL * echoFb, 0.42);
      echoIdx = (echoIdx + 1) % echoLen;

      lpL += lpAlpha * ((mixL * dry + dL * echoWet) - lpL);
      lpR += lpAlpha * ((mixR * dry + dR * echoWet) - lpR);

      outL[i] = levelSoftLimit(levelNorm <= 0.01 ? 0.0 : lpL * Math.pow(levelNorm, 0.72) * 1.65, 0.90);
      outR[i] = levelSoftLimit(levelNorm <= 0.01 ? 0.0 : lpR * Math.pow(levelNorm, 0.72) * 1.65, 0.90);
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
      const warpSpd = normParam(params, ['WARP_SPD', 'warp_spd', 'warpSpd'], 0.45);
      const doppler = normParam(params, ['DOPPLER', 'doppler'], 0.40);
      const focus = numParam(params, ['FOCUS', 'focus'], 0, PLANET_COUNT, 0);
      const proxim = normParam(params, ['PROXIM', 'proxim'], 0.65);
      const stormJup = normParam(params, ['STORM_JUP', 'storm_jup', 'stormJup'], 0.45);
      const ringSat = normParam(params, ['RING_SAT', 'ring_sat', 'ringSat'], 0.50);
      const trans = numParam(params, ['TRANS', 'trans'], -12, 12, 0);
      const space = normParam(params, ['SPACE', 'space'], 0.58);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.85);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.65) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        warpSpd: clamp(warpSpd + 0.30 * shaped.c0 + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        doppler: clamp(doppler + 0.25 * shaped.c1 + bNo * 0.25 + cvin.value * 0.10, 0, 1),
        focus,
        proxim: clamp(proxim + 0.25 * (shaped.n1 - 0.5) + bEn * 0.20, 0, 1),
        stormJup: clamp(stormJup + 0.25 * shaped.c2 + bTe * 0.25, 0, 1),
        ringSat: clamp(ringSat + 0.20 * (shaped.n2 - 0.5) + bNo * 0.20, 0, 1),
        trans,
        space: clamp(space + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + bNo * 0.15, 0, 1),
        level,
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerWarpJump();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerWarpJump();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const proxNorm = clamp(1.0 / (1.0 + closestDistVal), 0.0, 1.0);
      return {
        engine: 'solaris',
        closestPlanet: closestPlanetIdx,
        closestDist: Number(closestDistVal.toFixed(4)),
        shipPhase: Number(shipPhase.toFixed(4)),
        stormEnv: Number(clamp(stormEnv, 0, 1).toFixed(4)),
        cvOut: Number(clamp(proxNorm * 1.6 - 0.5, -1, 1).toFixed(4)),
        gateOut: stormEnv > 0.35 || proxNorm > 0.78 ? 1 : 0,
          analysis: {
            rms: Number(analysisRms.toFixed(4)),
            peak: Number(analysisPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (k === 'WARP_JMP' || k === 'WARP' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT' || k === 'PULSE') {
        triggerWarpJump();
      }
    },
    onGate() {
      triggerWarpJump();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
