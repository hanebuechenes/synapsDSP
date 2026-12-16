import { createCvShaper, createParamSmoother } from './cv_util.js';

const STCH_TWO_PI = Math.PI * 2;
const PARAM_KEYS = [
  'density', 'dropHz', 'canopyLp', 'chaosJit',
  'roomSize', 'stereoW', 'level'
];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % STCH_TWO_PI;
  if (x < 0) x += STCH_TWO_PI;
  return x;
}

function softClip(x, lim) {
  if (!Number.isFinite(x)) return 0;
  const ceiling = Math.max(lim, 0.05);
  const ax = Math.abs(x);
  const knee = ceiling * 0.72;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = ceiling - knee;
  return sign * (knee + span * (over / (over + span)));
}

function satWave(x, drive = 1.35) {
  const d = Math.max(0.5, drive);
  const norm = Math.tanh(d);
  return norm > 1e-6 ? Math.tanh(x * d) / norm : x;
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
  const shapeCv = createCvShaper({ slewSec: 0.035, depth: 0.4, maxLfoHz: 1.2 });

  let rngState = 0x57c419b3 >>> 0;
  function rand01() {
    rngState = (rngState * 1664525 + 1013904223) >>> 0;
    return rngState / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      density: 0.58,
      dropHz: 1180,
      canopyLp: 2400,
      chaosJit: 0.52,
      roomSize: 0.68,
      stereoW: 0.86,
      level: 0.72,
    },
    0.02
  );

  // Haupt-Tropfen (mit Pitch-Chirp beim Aufprall) + feine Mikro-Spritzer
  let envL = 0.0;
  let envR = 0.0;
  let microEnvL = 0.0;
  let microEnvR = 0.0;
  let phL = 0.0;
  let phR = 0.0;
  let microPhL = 0.0;
  let microPhR = 0.0;
  let pitchStartL = 960.0;
  let pitchStartR = 1280.0;
  let microPitchL = 2400.0;
  let microPitchR = 2900.0;
  let burstEnv = 0.0;

  // Organische Drift-Phasen & Blätterdach-Filterzustand
  let driftPhaseA = 0.37;
  let driftPhaseB = 1.91;
  let canopyLpL = 0.0;
  let canopyLpR = 0.0;
  let bedLpL = 0.0;
  let bedLpR = 0.0;
  let lastGateHigh = false;
  let lastCvTrigHigh = false;

  const echoLen = Math.max(12288, Math.floor(sr * 0.32));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  function triggerSquall() {
    burstEnv = Math.min(1.0, burstEnv + 0.85);
    envL = Math.max(envL, 0.92);
    envR = Math.max(envR, 0.82);
    microEnvL = Math.max(microEnvL, 0.75);
    microEnvR = Math.max(microEnvR, 0.70);
  }

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockDt = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockDt, 0.02);
    }

    // Langsame organische Wetter-/Gust-Drift (vermeidet starre Zufallsteppiche)
    driftPhaseA = wrapTwoPi(driftPhaseA + blockDt * 0.14);
    driftPhaseB = wrapTwoPi(driftPhaseB + blockDt * 0.22652); // ~0.14 * phi
    const gustA = 0.5 + 0.5 * Math.sin(driftPhaseA);
    const gustB = 0.5 + 0.5 * Math.cos(driftPhaseB);

    const densNorm = clamp(smoother.get('density') * (0.82 + 0.36 * gustA), 0.0, 1.0);
    const dropHz = clamp(smoother.get('dropHz') * (0.88 + 0.24 * gustB), 200.0, 3600.0);
    const canopyLpHz = clamp(smoother.get('canopyLp') * (0.80 + 0.45 * gustA), 350.0, 5600.0);
    const jitNorm = clamp(smoother.get('chaosJit'), 0.0, 1.0);
    const roomNorm = clamp(smoother.get('roomSize') * (0.85 + 0.30 * gustB), 0.0, 1.0);
    const stereoNorm = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    const dropProbL = (0.0004 + 0.0068 * densNorm) * (1.0 + 0.9 * burstEnv);
    const dropProbR = dropProbL * (0.91 + 0.08 * gustB);
    const microProbL = dropProbL * (1.45 + 1.1 * jitNorm);
    const microProbR = dropProbR * (1.55 + 1.1 * (1.0 - jitNorm));

    const decL = Math.exp(-1.0 / Math.max((0.011 + 0.012 * roomNorm) * sr, 1.0));
    const decR = Math.exp(-1.0 / Math.max((0.014 + 0.013 * roomNorm) * sr, 1.0));
    const microDec = Math.exp(-1.0 / Math.max(0.0045 * sr, 1.0));
    const burstDec = Math.exp(-1.0 / Math.max(0.28 * sr, 1.0));

    const lpAlpha = clamp(STCH_TWO_PI * canopyLpHz * invSr, 0.015, 0.85);
    const bedAlpha = clamp(STCH_TWO_PI * (520 + 1350 * densNorm + 450 * gustA) * invSr, 0.01, 0.65);

    const tapL = Math.floor(clamp(sr * (0.058 + 0.125 * roomNorm), 24.0, echoLen - 16));
    const tapR = Math.floor(clamp(sr * (0.098 + 0.145 * roomNorm), 24.0, echoLen - 16));
    const fb = clamp(0.18 + 0.36 * roomNorm, 0.0, 0.54);
    const wet = clamp(0.16 + 0.38 * roomNorm, 0.0, 0.54);
    const dry = 1.0 - 0.22 * wet;
    const spread = 0.25 + 0.50 * stereoNorm;
    const bedAmp = (0.025 + 0.065 * densNorm) * (0.75 + 0.45 * gustA);

    phL = wrapTwoPi(phL);
    phR = wrapTwoPi(phR);
    microPhL = wrapTwoPi(microPhL);
    microPhR = wrapTwoPi(microPhR);

          let rmsAcc = 0.0;
      let peakHold = 0.0;

      const _g = levelNorm <= 0.01 ? 0.0 : Math.pow(levelNorm, 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
        const _lvl = clamp(typeof levelNorm !== 'undefined' ? levelNorm : (typeof level !== 'undefined' ? level : (typeof cfg !== 'undefined' && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1);
        const _g = _lvl <= 0.01 ? 0.0 : Math.pow(_lvl, 0.72) * 1.65;
      burstEnv *= burstDec;
      if (burstEnv < 1e-12) burstEnv = 0.0;
      envL *= decL;
      if (envL < 1e-12) envL = 0.0;
      envR *= decR;
      if (envR < 1e-12) envR = 0.0;
      microEnvL *= microDec;
      if (microEnvL < 1e-12) microEnvL = 0.0;
      microEnvR *= microDec;
      if (microEnvR < 1e-12) microEnvR = 0.0;

      if (rand01() < dropProbL) {
        envL = clamp(0.65 + 0.35 * rand01(), 0.0, 1.0);
        pitchStartL = clamp(dropHz * (1.0 + randSigned() * 0.52 * jitNorm), 130.0, 5200.0);
      }

      if (frames > 0) {
        analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
        analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
      }
      if (rand01() < dropProbR) {
        envR = clamp(0.65 + 0.35 * rand01(), 0.0, 1.0);
        pitchStartR = clamp(dropHz * (1.14 + randSigned() * 0.52 * jitNorm), 130.0, 5200.0);
      }
      if (rand01() < microProbL) {
        microEnvL = clamp(0.35 + 0.55 * rand01(), 0.0, 0.9);
        microPitchL = clamp(dropHz * (2.1 + rand01() * 1.8 * (0.4 + jitNorm)), 500.0, 8200.0);
      }
      if (rand01() < microProbR) {
        microEnvR = clamp(0.35 + 0.55 * rand01(), 0.0, 0.9);
        microPitchR = clamp(dropHz * (2.3 + rand01() * 1.8 * (0.4 + jitNorm)), 500.0, 8200.0);
      }

      // Tropfen-Aufprall mit leichtem Pitch-Glide nach unten (organischer als fester Sinus)
      const instPitchL = pitchStartL * (0.72 + 0.28 * envL);
      const instPitchR = pitchStartR * (0.72 + 0.28 * envR);

      phL += STCH_TWO_PI * instPitchL * invSr;
      if (phL >= STCH_TWO_PI) phL -= STCH_TWO_PI;
      phR += STCH_TWO_PI * instPitchR * invSr;
      if (phR >= STCH_TWO_PI) phR -= STCH_TWO_PI;

      microPhL += STCH_TWO_PI * microPitchL * invSr;
      if (microPhL >= STCH_TWO_PI) microPhL -= STCH_TWO_PI;
      microPhR += STCH_TWO_PI * microPitchR * invSr;
      if (microPhR >= STCH_TWO_PI) microPhR -= STCH_TWO_PI;

      const rawNoise = randSigned() * bedAmp;
      bedLpL += bedAlpha * (rawNoise - bedLpL);
      bedLpR += bedAlpha * (rawNoise * (0.85 + 0.3 * gustB) - bedLpR);

      const mainDropL = Math.sin(phL) * envL * envL * 0.22;
      const mainDropR = Math.sin(phR) * envR * envR * 0.22;
      const splashL = Math.sin(microPhL) * microEnvL * 0.09;
      const splashR = Math.sin(microPhR) * microEnvR * 0.09;

      const dropSigL = satWave(mainDropL + splashL, 1.2) + bedLpL * (0.55 - spread * 0.35);
      const dropSigR = satWave(mainDropR + splashR, 1.2) + bedLpR * (0.55 + spread * 0.35);

      const sL = dropSigL * (0.5 + spread * 0.5) + dropSigR * (0.5 - spread * 0.5);
      const sR = dropSigR * (0.5 + spread * 0.5) + dropSigL * (0.5 - spread * 0.5);

      const idxL = (echoIdx - tapL + echoLen) % echoLen;
      const idxR = (echoIdx - tapR + echoLen) % echoLen;
      const dL = echoL[idxL];
      const dR = echoR[idxR];

      echoL[echoIdx] = softClip(sL * 0.42 + dR * fb * 0.92, 0.62);
      echoR[echoIdx] = softClip(sR * 0.42 + dL * fb * 0.92, 0.62);
      echoIdx = (echoIdx + 1) % echoLen;

      canopyLpL += lpAlpha * ((sL * dry + dL * wet) - canopyLpL);
      canopyLpR += lpAlpha * ((sR * dry + dR * wet) - canopyLpR);

      const _yL = softClip(canopyLpL * _g, 0.90);
      const _yR = softClip(canopyLpR * _g, 0.90);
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
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate && typeof triggerSquall === 'function') triggerSquall();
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
      const density = normParam(params, ['DENSITY', 'density'], 0.58);
      const dropHz = numParam(params, ['DROP_HZ', 'drop_hz', 'dropHz'], 240, 3200, 1180);
      const canopyLp = numParam(params, ['CANOPY_LP', 'canopy_lp', 'canopyLp'], 400, 4600, 2400);
      const chaosJit = normParam(params, ['CHAOS_Jit', 'CHAOS_JIT', 'chaos_jit', 'chaosJit'], 0.52);
      const roomSize = normParam(params, ['ROOM_SIZE', 'room_size', 'roomSize'], 0.68);
      const stereoW = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        density: clamp(density + 0.25 * shaped.c0 + bEn * 0.25 + cvin.mag * 0.10, 0, 1),
        dropHz: clamp(dropHz * Math.pow(2, shaped.c1 * 0.75 + cvin.value * 0.12), 240, 3200),
        canopyLp: clamp(canopyLp * Math.pow(2, shaped.c2 * 0.75 + bTe * 0.25), 400, 4600),
        chaosJit: clamp(chaosJit + 0.25 * (shaped.n1 - 0.5) + bNo * 0.25, 0, 1),
        roomSize: clamp(roomSize + 0.20 * shaped.c3 + bNo * 0.20, 0, 1),
        stereoW: clamp(stereoW + 0.20 * (shaped.n2 - 0.5) + bNo * 0.15, 0, 1),
        level,
      });

            const gateHigh = Number(gate) > 0.5;
      if (gateHigh && !lastGateHigh) {
        triggerSquall();
      }
      lastGateHigh = gateHigh;

      const cvTrigHigh = Math.abs(cv2) > 0.82;
      if (cvTrigHigh && !lastCvTrigHigh) {
        triggerSquall();
      }
      lastCvTrigHigh = cvTrigHigh;
    },
    getTelemetry() {
      const dropEnvAvg = clamp(0.5 * (envL + envR), 0.0, 1.0);
      return {
        engine: 'stochastik_regen',
        dropEnvAvg: Number(dropEnvAvg.toFixed(4)),
        burstEnv: Number(clamp(burstEnv, 0, 1).toFixed(4)),
        pitchL: Number(pitchStartL.toFixed(1)),
        pitchR: Number(pitchStartR.toFixed(1)),
        cvOut: Number(clamp(dropEnvAvg * 1.4 - 0.4 + burstEnv * 0.3, -1, 1).toFixed(4)),
        gateOut: burstEnv > 0.25 || dropEnvAvg > 0.65 ? 1 : 0,
          analysis: {
            rms: Number(analysisRms.toFixed(4)),
            peak: Number(analysisPeak.toFixed(4)),
          },
      };
    },
    onAction(actionKey) {
      if (actionKey === 'SQUALL' || actionKey === 'TRIG') {
        triggerSquall();
      }
    },
    onGate() {
      triggerSquall();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
