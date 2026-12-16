import { createCvShaper, createParamSmoother } from './cv_util.js';

const MY_TWO_PI = Math.PI * 2;
const SCALE_RATIOS = [0.5, 0.75, 1.0, 1.125, 1.25, 1.5, 1.667, 2.0, 2.25, 2.667, 3.0];
const DX = [1, 0, -1, 0];
const DY = [0, 1, 0, -1];
const GRID_W = 16;
const GRID_H = 16;
const GRID_CELLS = GRID_W * GRID_H;
const HYPHAE_COUNT = 10;
const PLUCK_VOICES = 10;
const SPORE_VOICES = 10;
const PARAM_KEYS = [
  'moisture', 'toxicity', 'space', 'sporeRm', 'fmDepth',
  'spores', 'root', 'stereo', 'orbit3d', 'wavePulse', 'level', 'clkStep', 'seed'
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
  let x = a % MY_TWO_PI;
  if (x < 0) x += MY_TWO_PI;
  return x;
}

function softLimit(x, ceiling = 0.56) {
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
  const shapeCv = createCvShaper({ slewSec: 1.8, depth: 0.14, maxLfoHz: 0.25 });

  let lastCvinGate = false;
  const smoother = createParamSmoother(
    {
      moisture: 0.55,
      toxicity: 0.35,
      space: 0.72,
      sporeRm: 0.75,
      fmDepth: 0.52,
      spores: 0.52,
      root: 0,
      stereo: 0.88,
      orbit3d: 0.74,
      wavePulse: 0.62,
      level: 0.68,
      clkStep: 0,
      seed: 1337,
    },
    0.004
  );

  let rng = 0x13579bdf >>> 0;
  let currentSeed = 1337;

  function reseed(newSeed) {
    const s = Math.max(1, Math.min(9999, Math.round(Number(newSeed) || 1337))) >>> 0;
    currentSeed = s;
    rng = ((Math.imul(s, 2654435761) ^ 0xa5a5a5a5) >>> 0);
    if (rng === 0) rng = 0x13579bdf;
  }

  function rand01() {
    rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
    return rng / 4294967296;
  }

  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }

  const myceliumGrid = new Uint8Array(GRID_CELLS);
  const nutrientGrid = new Uint8Array(GRID_CELLS);
  const hyphaX = new Int32Array(HYPHAE_COUNT);
  const hyphaY = new Int32Array(HYPHAE_COUNT);
  const hyphaDir = new Int32Array(HYPHAE_COUNT);
  let activeNodesCount = 0;

  function seedNutrients(chaosNorm) {
    for (let i = 0; i < GRID_CELLS; i++) {
      myceliumGrid[i] = 0;
      const r = rand01();
      let nVal = 0;
      if (r < 0.28 + 0.14 * chaosNorm) {
        nVal = Math.min(255, Math.max(0, Math.floor(90 + rand01() * 165)));
      }
      nutrientGrid[i] = nVal;
    }

    activeNodesCount = 0;
    for (let h = 0; h < HYPHAE_COUNT; h++) {
      const x = Math.floor(rand01() * GRID_W) % GRID_W;
      const y = Math.floor(rand01() * GRID_H) % GRID_H;
      const d = Math.floor(rand01() * 4.0) & 3;
      hyphaX[h] = x;
      hyphaY[h] = y;
      hyphaDir[h] = d;

      const idx = y * GRID_W + x;
      if (myceliumGrid[idx] === 0) activeNodesCount++;
      myceliumGrid[idx] = 220;
    }
  }

  const plucks = Array.from({ length: PLUCK_VOICES }, (_, idx) => {
    const azInit = -1.2 + (2.4 * idx) / Math.max(1, PLUCK_VOICES - 1);
    return {
      active: false,
      carrierPhase: 0.0,
      modPhase: 0.0,
      overtonePhase: 0.0,
      subPhase: 0.0,
      orbitPhase: rand01() * MY_TWO_PI,
      orbitSpeed: 0.06 + rand01() * 0.22,
      azimuth: azInit,
      targetAzimuth: azInit,
      elevation: ((idx % 3) - 1) * 0.4,
      targetElevation: ((idx % 3) - 1) * 0.4,
      baseFreq: 123.47,
      overtoneRatio: 1.5,
      env: 0.0,
      envDecay: 0.9995,
      fmIndex: 0.5,
      overtoneMix: 0.35,
      brightness: 0.5,
      lpState: 0.0,
      pan: 0.5,
      amp: 0.1,
    };
  });

  const spores = Array.from({ length: SPORE_VOICES }, (_, idx) => {
    const azInit = -1.3 + (2.6 * idx) / Math.max(1, SPORE_VOICES - 1);
    return {
      active: false,
      phase: 0.0,
      harmPhase: 0.0,
      orbitPhase: rand01() * MY_TWO_PI,
      orbitSpeed: 0.12 + rand01() * 0.35,
      azimuth: azInit,
      elevation: ((idx % 2) === 0 ? 0.55 : -0.45),
      freq: 1200.0,
      env: 0.0,
      decay: 0.98,
      lpState: 0.0,
      pan: 0.5,
      amp: 0.05,
    };
  });

  const echoLen = Math.max(16384, Math.floor(sr * 1.35));
  const echoBufL = new Float32Array(echoLen);
  const echoBufR = new Float32Array(echoLen);
  let echoWriteIdx = 0;
  let echoLpL = 0.0;
  let echoLpR = 0.0;
  let echoHpL = 0.0;
  let echoHpR = 0.0;

  const ap1Cap = Math.max(128, Math.floor(sr * 0.023));
  const ap2Cap = Math.max(128, Math.floor(sr * 0.037));
  const ap1L = new Float32Array(ap1Cap);
  const ap1R = new Float32Array(ap1Cap);
  const ap2L = new Float32Array(ap2Cap);
  const ap2R = new Float32Array(ap2Cap);
  let ap1Idx = 0;
  let ap2Idx = 0;

  let breathPhaseSlow = rand01() * MY_TWO_PI;
  let breathPhaseMid = rand01() * MY_TWO_PI;
  let breathPhaseFast = rand01() * MY_TWO_PI;
  let networkWavePhase = rand01() * MY_TWO_PI;
  let orbitGlobalPhase = rand01() * MY_TWO_PI;
  let eventSamplesAcc = 0.0;

  // Langsame biologische / physikalische LFO-Phasen (Turgor, Osmose, Anastomose, Humus-Drift)
  let turgorPh = rand01() * MY_TWO_PI;
  let osmosisPh = rand01() * MY_TWO_PI;
  let anastomosisPh = rand01() * MY_TWO_PI;
  let humusDriftPh = rand01() * MY_TWO_PI;

  // 5 versetzte Netzwerk-LFOs für langsame, nicht-synchronisierte Mitten-/Raumbewegungen
  const netLfoPh = [
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
  ];
  const netOscPh = [
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
    rand01() * MY_TWO_PI,
  ];
  const netLp1 = [0.0, 0.0, 0.0, 0.0, 0.0];
  const netLp2 = [0.0, 0.0, 0.0, 0.0, 0.0];

  // Tiefer Kapillar-/Bodenstrom (sehr langsam, warm, ohne Schärfe)
  let capSubPhA = rand01() * MY_TWO_PI;
  let capSubPhB = rand01() * MY_TWO_PI;
  let capLpL = 0.0;
  let capLpR = 0.0;
  let microFilmLp = 0.0;
  let nextEventSec = 0.45;
  let toxBurstEnv = 0.0;

  reseed(currentSeed);
  seedNutrients(0.35);

  function scheduleNextEvent(moistureNorm, toxicityNorm, breathVal, waveVal) {
    const r = rand01();
    const minSec = 0.06;
    const maxSec = 2.60;

    const slowMacro = 0.5 + 0.5 * Math.sin(turgorPh);
    const pauseFactor = 1.15 + 1.35 * slowMacro + 0.55 * (1.0 - toxicityNorm);
    let baseSec;
    if (r < 0.20 + 0.18 * toxicityNorm) {
      baseSec = (0.28 + rand01() * (0.75 - 0.20 * moistureNorm)) * pauseFactor;
    } else if (r < 0.68) {
      baseSec = (0.85 + rand01() * (2.10 - 0.45 * moistureNorm)) * pauseFactor;
    } else {
      baseSec = (2.10 + rand01() * 3.40) * pauseFactor;
    }

    const breathMod = clamp(0.60 + 0.65 * breathVal - 0.20 * waveVal, 0.25, 1.5);
    nextEventSec = clamp(baseSec * breathMod, 0.05, 3.20);
    eventSamplesAcc = 0.0;
  }

  function triggerPluck(freqHz, fmDepth, brightness, decayRate, pan, amp, azTarget, elTarget, overtoneRatio, overtoneMix) {
    let slot = -1;
    let minEnv = 1e9;
    for (let i = 0; i < PLUCK_VOICES; i++) {
      if (!plucks[i].active) {
        slot = i;
        break;
      }
      if (plucks[i].env < minEnv) {
        minEnv = plucks[i].env;
        slot = i;
      }
    }
    if (slot < 0) return;

    const v = plucks[slot];
    v.active = true;
    v.carrierPhase = rand01() * MY_TWO_PI;
    v.modPhase = rand01() * MY_TWO_PI;
    v.overtonePhase = rand01() * MY_TWO_PI;
    v.subPhase = rand01() * MY_TWO_PI;
    v.baseFreq = clamp(freqHz, 55.0, 1650.0);
    v.overtoneRatio = clamp(overtoneRatio || 1.5, 0.5, 4.0);
    v.overtoneMix = clamp(overtoneMix ?? 0.35, 0.0, 0.9);
    v.targetAzimuth = clamp(azTarget ?? (pan * 2.0 - 1.0) * 1.4, -1.55, 1.55);
    v.targetElevation = clamp(elTarget ?? randSigned() * 0.75, -1.0, 1.0);
    v.env = 1.0;
    v.envDecay = clamp(decayRate, 0.9990, 0.99992);
    v.fmIndex = clamp(fmDepth, 0.0, 5.8);
    v.brightness = clamp(brightness, 0.15, 1.0);
    v.lpState = 0.0;
    v.pan = clamp(pan, 0.05, 0.95);
    v.amp = clamp(amp, 0.03, 0.26);
  }

  function triggerSpore(freqHz, decayRate, pan, amp, azTarget, elTarget) {
    let slot = -1;
    let minEnv = 1e9;
    for (let i = 0; i < SPORE_VOICES; i++) {
      if (!spores[i].active) {
        slot = i;
        break;
      }
      if (spores[i].env < minEnv) {
        minEnv = spores[i].env;
        slot = i;
      }
    }
    if (slot < 0) return;

    const s = spores[slot];
    s.active = true;
    s.phase = rand01() * MY_TWO_PI;
    s.harmPhase = rand01() * MY_TWO_PI;
    s.azimuth = clamp(azTarget ?? (pan * 2.0 - 1.0) * 1.45, -1.55, 1.55);
    s.elevation = clamp(elTarget ?? randSigned() * 0.85, -1.0, 1.0);
    s.freq = clamp(freqHz, 620.0, 4200.0);
    s.env = 1.0;
    s.decay = clamp(decayRate, 0.955, 0.995);
    s.lpState = 0.0;
    s.pan = clamp(pan, 0.05, 0.95);
    s.amp = clamp(amp, 0.02, 0.12);
  }

  function stepGrowth(moistureNorm, toxicityNorm, rootSemis, stereoNorm, breathVal, fmNorm, sporeNorm, orbitNorm, waveNorm) {
    const semiFactor = Math.pow(2, rootSemis / 12.0);
    const rootHz = clamp(123.47 * semiFactor, 55.0, 280.0);

    if (rand01() < 0.25 + 0.55 * moistureNorm) {
      const rIdx = Math.floor(rand01() * GRID_CELLS) % GRID_CELLS;
      nutrientGrid[rIdx] = Math.min(255, Math.floor(nutrientGrid[rIdx] + 55.0 + rand01() * 115.0));
    }

    const waveFactor = 0.85 + 0.25 * Math.sin(networkWavePhase) * waveNorm;
    const activeH = Math.min(HYPHAE_COUNT, Math.max(1, Math.floor((1 + rand01() * HYPHAE_COUNT) * waveFactor)));

    for (let h = 0; h < activeH; h++) {
      if (toxicityNorm > 0.04 && rand01() < toxicityNorm * 0.30) {
        const curIdx = hyphaY[h] * GRID_W + hyphaX[h];
        if (myceliumGrid[curIdx] > 0) {
          myceliumGrid[curIdx] = 0;
          if (activeNodesCount > 0) activeNodesCount--;
        }
        hyphaX[h] = Math.floor(rand01() * GRID_W) % GRID_W;
        hyphaY[h] = Math.floor(rand01() * GRID_H) % GRID_H;
        hyphaDir[h] = Math.floor(rand01() * 4.0) & 3;
        toxBurstEnv = Math.max(toxBurstEnv, 0.08 + rand01() * 0.16 * toxicityNorm);

        if (sporeNorm > 0.03 && rand01() < 0.30 + 0.60 * sporeNorm) {
          const sFreq = 520.0 + rand01() * 1450.0;
          const sDec = 0.960 + rand01() * 0.033;
          const azT = randSigned() * 1.48 * stereoNorm;
          const elT = randSigned() * 0.85 * orbitNorm;
          const sPan = clamp(0.5 + 0.45 * Math.sin(azT), 0.05, 0.95);
          triggerSpore(sFreq, sDec, sPan, 0.012 + rand01() * 0.025 * sporeNorm, azT, elT);
        }
      }

      if (rand01() < 0.25 + toxicityNorm * 0.55) {
        const delta = rand01() < 0.5 ? 1 : 3;
        hyphaDir[h] = (hyphaDir[h] + delta) & 3;
      }

      const nx = (hyphaX[h] + DX[hyphaDir[h]] + GRID_W) % GRID_W;
      const ny = (hyphaY[h] + DY[hyphaDir[h]] + GRID_H) % GRID_H;
      hyphaX[h] = nx;
      hyphaY[h] = ny;

      const idx = ny * GRID_W + nx;
      if (myceliumGrid[idx] === 0) {
        activeNodesCount++;
      }
      myceliumGrid[idx] = 255;

      const gridXNorm = (nx / Math.max(1, GRID_W - 1)) * 2.0 - 1.0;
      const gridYNorm = (ny / Math.max(1, GRID_H - 1)) * 2.0 - 1.0;
      const azTarget = clamp((gridXNorm * 1.35 + randSigned() * 0.35 * orbitNorm) * stereoNorm, -1.55, 1.55);
      const elTarget = clamp((gridYNorm * 0.75 + randSigned() * 0.30 * orbitNorm), -1.0, 1.0);
      const pan = clamp(0.5 + 0.46 * Math.sin(azTarget), 0.05, 0.95);

      if (nutrientGrid[idx] > 25 || rand01() < 0.22 + 0.45 * moistureNorm * breathVal) {
        const nStrength =
          nutrientGrid[idx] > 25 ? nutrientGrid[idx] / 255.0 : 0.25 + rand01() * 0.65;
        if (nutrientGrid[idx] > 25) {
          nutrientGrid[idx] = Math.floor(nutrientGrid[idx] * (0.20 + 0.35 * rand01()));
        }

        const scaleIdx = Math.floor(rand01() * SCALE_RATIOS.length) % SCALE_RATIOS.length;
        const octShift = rand01() < 0.22 ? 0.5 : rand01() > 0.80 ? 1.5 : 1.0;
        const detune = 1.0 + randSigned() * (0.012 + 0.055 * toxicityNorm);
        const freq = rootHz * SCALE_RATIOS[scaleIdx] * octShift * detune;
        const overtoneRatio = [1.5, 2.0, 2.5, 3.0, 1.3333][Math.floor(rand01() * 5)];
        const overtoneMix = clamp(0.20 + 0.55 * fmNorm + 0.20 * waveNorm, 0.1, 0.85);

        const fmDepth =
          (0.18 + rand01() * fmNorm * 4.6) * (0.4 + 0.7 * nStrength + 0.5 * toxicityNorm);
        const brightness = clamp(0.22 + rand01() * 0.75 * fmNorm + 0.20 * toxicityNorm, 0.15, 1.0);
        const decay = 0.99918 + rand01() * 0.00070;
        const amp = clamp(
          (0.06 + rand01() * 0.16 * nStrength) * (0.50 + 0.60 * breathVal),
          0.03,
          0.25
        );
        triggerPluck(freq, fmDepth, brightness, decay, pan, amp, azTarget, elTarget, overtoneRatio, overtoneMix);
      }

      if (sporeNorm > 0.03 && rand01() < 0.16 + 0.52 * sporeNorm * (0.4 + 0.8 * breathVal)) {
        const scaleIdx = Math.floor(rand01() * SCALE_RATIOS.length) % SCALE_RATIOS.length;
        const sFreq = clamp(
          rootHz * SCALE_RATIOS[scaleIdx] * (1.5 + rand01() * 2.5) + rand01() * 450.0,
          480.0,
          1950.0
        );
        const sDec = 0.958 + rand01() * 0.035;
        triggerSpore(sFreq, sDec, pan, 0.010 + rand01() * 0.024 * sporeNorm, azTarget, elTarget);
      }
    }

    for (let i = 0; i < GRID_CELLS; i++) {
      if (myceliumGrid[i] > 0) {
        const drop = Math.floor(1.0 + rand01() * (2.0 + toxicityNorm * 16.0));
        if (myceliumGrid[i] <= drop) {
          myceliumGrid[i] = 0;
          if (activeNodesCount > 0) activeNodesCount--;
        } else {
          myceliumGrid[i] -= drop;
        }
      }
    }

    if (activeNodesCount < 3) {
      seedNutrients(toxicityNorm);
    }
  }

  function triggerSporeBurst() {
    toxBurstEnv = Math.max(toxBurstEnv, 0.28);
    const mo = clamp(smoother.get('moisture'), 0.0, 1.0);
    const tx = clamp(smoother.get('toxicity'), 0.0, 1.0);
    const rt = clamp(smoother.get('root'), -12.0, 12.0);
    const st = clamp(smoother.get('stereo'), 0.0, 1.0);
    const fm = clamp(smoother.get('fmDepth'), 0.0, 1.0);
    const sp = clamp(smoother.get('spores'), 0.0, 1.0);
    const ob = clamp(smoother.get('orbit3d'), 0.0, 1.0);
    const wv = clamp(smoother.get('wavePulse'), 0.0, 1.0);
    for (let k = 0; k < 3; k++) {
      stepGrowth(mo, tx, rt, st, 0.85, fm, sp, ob, wv);
    }
  }

  let rmsAcc = 0.0;
  let peakHold = 0.0;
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
      smoother.stepSample(k, blockSec, 0.004);
    }

    const moistureNorm = clamp(smoother.get('moisture'), 0.0, 1.0);
    const toxicityNorm = clamp(smoother.get('toxicity'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const sporeRmNorm = clamp(smoother.get('sporeRm'), 0.0, 1.0);
    const fmNorm = clamp(smoother.get('fmDepth'), 0.0, 1.0);
    const sporeNorm = clamp(smoother.get('spores'), 0.0, 1.0);
    const rootSemis = clamp(smoother.get('root'), -12.0, 12.0);
    const stereoNorm = clamp(smoother.get('stereo'), 0.0, 1.0);
    const orbitNorm = clamp(smoother.get('orbit3d'), 0.0, 1.0);
    const waveNorm = clamp(smoother.get('wavePulse'), 0.0, 1.0);
    let levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }
    const nextSeed = Math.max(1, Math.min(9999, Math.round(smoother.get('seed'))));

    if (nextSeed !== currentSeed) {
      reseed(nextSeed);
      seedNutrients(toxicityNorm);
    }

    const incSlow = MY_TWO_PI * (0.045 + 0.06 * moistureNorm) * invSr;
    const incMid = MY_TWO_PI * (0.170 + 0.25 * toxicityNorm) * invSr;
    const incFast = MY_TWO_PI * (0.730 + 1.40 * toxicityNorm) * invSr;
    const incWave = MY_TWO_PI * (0.08 + 0.34 * waveNorm + 0.12 * moistureNorm) * invSr;
    const incOrbit = MY_TWO_PI * (0.05 + 0.18 * orbitNorm) * invSr;

    const toxDecay = Math.exp(-blockSec / 1.4);
    toxBurstEnv = clamp(toxBurstEnv * toxDecay, 0.0, 1.0);

    const maxTap = Math.max(8, echoLen - 8);
    const waveMod = Math.sin(networkWavePhase) * 0.04 * waveNorm;
    const tap1L = clamp(Math.floor(sr * (0.19 + 0.08 * stereoNorm + waveMod)), 512, maxTap);
    const tap1R = clamp(Math.floor(sr * (0.29 + 0.10 * stereoNorm - waveMod)), 512, maxTap);
    const tap2L = clamp(Math.floor(sr * (0.45 + 0.22 * spaceNorm + waveMod * 1.5)), 1024, maxTap);
    const tap2R = clamp(Math.floor(sr * (0.61 + 0.28 * spaceNorm - waveMod * 1.5)), 1024, maxTap);

    const echoFeedback = clamp(0.34 + spaceNorm * 0.44, 0.10, 0.78);
    const echoWet = spaceNorm * 0.68;
    const sporeEchoMul = 0.25 + sporeRmNorm * 1.50;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 6.2;
    const apGain = 0.36;

    for (let i = 0; i < frames; i++) {
      breathPhaseSlow = wrapTwoPi(breathPhaseSlow + incSlow);
      breathPhaseMid = wrapTwoPi(breathPhaseMid + incMid);
      breathPhaseFast = wrapTwoPi(breathPhaseFast + incFast);
      networkWavePhase = wrapTwoPi(networkWavePhase + incWave);
      orbitGlobalPhase = wrapTwoPi(orbitGlobalPhase + incOrbit);

      const bSlow = 0.5 + 0.5 * Math.sin(breathPhaseSlow);
      const bMid = 0.5 + 0.5 * Math.sin(breathPhaseMid);
      const bFast = 0.5 + 0.5 * Math.sin(breathPhaseFast);
      const breathVal = clamp(0.55 * bSlow + 0.30 * bMid + 0.15 * bFast, 0.0, 1.0);
      const waveVal = 0.5 + 0.5 * Math.sin(networkWavePhase);

      eventSamplesAcc += 1.0;
      if (eventSamplesAcc >= nextEventSec * sr) {
        stepGrowth(moistureNorm, toxicityNorm, rootSemis, stereoNorm, breathVal, fmNorm, sporeNorm, orbitNorm, waveNorm);
        scheduleNextEvent(moistureNorm, toxicityNorm, breathVal, waveVal);
      }

      let dryL = 0.0;
      let dryR = 0.0;
      let sporeSendL = 0.0;
      let sporeSendR = 0.0;

      for (let pIdx = 0; pIdx < PLUCK_VOICES; pIdx++) {
        const v = plucks[pIdx];
        if (!v.active) continue;

        v.orbitPhase = wrapTwoPi(v.orbitPhase + MY_TWO_PI * v.orbitSpeed * (0.25 + 1.2 * orbitNorm) * invSr);
        const azInst = v.targetAzimuth + Math.sin(v.orbitPhase + orbitGlobalPhase) * 0.35 * orbitNorm;
        const elInst = v.targetElevation + Math.cos(v.orbitPhase * 0.75 - orbitGlobalPhase * 0.5) * 0.30 * orbitNorm;
        const panInst = clamp(0.5 + 0.46 * Math.sin(azInst) * stereoNorm, 0.05, 0.95);
        const elevGain = 1.0 - 0.14 * Math.abs(elInst) * orbitNorm;

        const modSig = Math.sin(v.modPhase);
        v.modPhase = wrapTwoPi(v.modPhase + MY_TWO_PI * (v.baseFreq * 2.0) * invSr);
        v.overtonePhase = wrapTwoPi(v.overtonePhase + MY_TWO_PI * (v.baseFreq * v.overtoneRatio) * invSr);
        v.subPhase = wrapTwoPi(v.subPhase + MY_TWO_PI * (v.baseFreq * 0.5) * invSr);

        const instFreq = clamp(
          v.baseFreq * (0.68 + 0.22 * moistureNorm) + modSig * v.baseFreq * 0.14 * v.fmIndex * v.env * (0.55 + 0.45 * waveVal * waveNorm),
          36.0,
          1850.0
        );
        v.carrierPhase = wrapTwoPi(v.carrierPhase + MY_TWO_PI * instFreq * invSr);

        const coreSig = Math.sin(v.carrierPhase);
        const harmSig = Math.sin(v.overtonePhase + 0.12 * coreSig) * (v.overtoneMix * 0.16);
        const subSig = Math.sin(v.subPhase) * (0.52 + 0.30 * moistureNorm) * (1.0 - 0.20 * toxicityNorm);
        const rawVoice = (coreSig * 0.58 + harmSig + subSig) * v.env * v.amp * elevGain * 0.85;

        const lpCoeff = clamp(0.018 + 0.075 * v.brightness * v.env * (0.40 + 0.45 * moistureNorm), 0.012, 0.11);
        v.lpState += lpCoeff * (rawVoice - v.lpState);

        dryL += v.lpState * (1.0 - panInst);
        dryR += v.lpState * panInst;

        v.env *= v.envDecay;
        if (v.env < 0.0007) {
          v.active = false;
          v.env = 0.0;
        }
      }

      for (let sIdx = 0; sIdx < SPORE_VOICES; sIdx++) {
        const s = spores[sIdx];
        if (!s.active) continue;

        s.orbitPhase = wrapTwoPi(s.orbitPhase + MY_TWO_PI * s.orbitSpeed * (0.3 + 1.3 * orbitNorm) * invSr);
        const azInst = s.azimuth + Math.cos(s.orbitPhase + orbitGlobalPhase) * 0.42 * orbitNorm;
        const panInst = clamp(0.5 + 0.46 * Math.sin(azInst) * stereoNorm, 0.05, 0.95);

        s.phase = wrapTwoPi(s.phase + MY_TWO_PI * s.freq * invSr);
        s.harmPhase = wrapTwoPi(s.harmPhase + MY_TWO_PI * (s.freq * 1.498) * invSr);
        const rawSpore = (Math.sin(s.phase) * 0.75 + Math.sin(s.harmPhase) * 0.25) * s.env * s.amp;
        s.lpState += (0.025 + 0.030 * moistureNorm) * (rawSpore * 0.48 - s.lpState);

        const spL = s.lpState * (1.0 - panInst);
        const spR = s.lpState * panInst;

        dryL += spL * 0.14;
        dryR += spR * 0.14;
        sporeSendL += spL * sporeEchoMul;
        sporeSendR += spR * sporeEchoMul;

        s.env *= s.decay;
        if (s.env < 0.0008) {
          s.active = false;
          s.env = 0.0;
        }
      }

      const r1L = (echoWriteIdx - tap1L + echoLen) % echoLen;
      const r1R = (echoWriteIdx - tap1R + echoLen) % echoLen;
      const r2L = (echoWriteIdx - tap2L + echoLen) % echoLen;
      const r2R = (echoWriteIdx - tap2R + echoLen) % echoLen;

      const eL = 0.65 * (echoBufL[r1L] || 0.0) + 0.35 * (echoBufL[r2L] || 0.0);
      const eR = 0.65 * (echoBufR[r1R] || 0.0) + 0.35 * (echoBufR[r2R] || 0.0);

      const echoSoftA = clamp(0.065 + 0.065 * moistureNorm, 0.04, 0.16);
      echoLpL += echoSoftA * (eL - echoLpL);
      echoLpR += echoSoftA * (eR - echoLpR);

      echoHpL += 0.015 * (echoLpL - echoHpL);
      echoHpR += 0.015 * (echoLpR - echoHpR);

      const rawFbL = echoLpL - echoHpL;
      const rawFbR = echoLpR - echoHpR;

      const d1L = ap1L[ap1Idx];
      const d1R = ap1R[ap1Idx];
      const a1L = -apGain * rawFbL + d1L;
      const a1R = -apGain * rawFbR + d1R;
      ap1L[ap1Idx] = rawFbL + apGain * a1L;
      ap1R[ap1Idx] = rawFbR + apGain * a1R;
      ap1Idx = (ap1Idx + 1) % ap1Cap;

      const d2L = ap2L[ap2Idx];
      const d2R = ap2R[ap2Idx];
      const fbL = -apGain * a1L + d2L;
      const fbR = -apGain * a1R + d2R;
      ap2L[ap2Idx] = a1L + apGain * fbL;
      ap2R[ap2Idx] = a1R + apGain * fbR;
      ap2Idx = (ap2Idx + 1) % ap2Cap;

      // Sehr langsame LFOs für Makro-Zeiträume (Turgor, Osmose, Anastomose, Humus-Drift)
      turgorPh = wrapTwoPi(turgorPh + MY_TWO_PI * (0.014 + 0.020 * waveNorm) * invSr);
      osmosisPh = wrapTwoPi(osmosisPh + MY_TWO_PI * (0.023 + 0.028 * moistureNorm) * invSr);
      anastomosisPh = wrapTwoPi(anastomosisPh + MY_TWO_PI * (0.037 + 0.045 * fmNorm) * invSr);
      humusDriftPh = wrapTwoPi(humusDriftPh + MY_TWO_PI * (0.009 + 0.015 * orbitNorm) * invSr);

      const turgor = 0.5 + 0.5 * Math.sin(turgorPh);
      const osmosis = 0.5 + 0.5 * Math.sin(osmosisPh + 1.1);
      const anastomosis = 0.5 + 0.5 * Math.sin(anastomosisPh + 2.4);
      const humusDrift = Math.sin(humusDriftPh);

      // 1) Tiefe, langsame Kapillar-/Boden-Ebene (~33 Hz & ~49.5 Hz mit weichem Drift)
      const capBaseHz = 33.0 * (0.85 + 0.25 * (1.0 - toxicityNorm * 0.4)) + humusDrift * 2.4;
      const capHarmHz = capBaseHz * 1.5 + Math.sin(osmosisPh) * 1.3;
      capSubPhA = wrapTwoPi(capSubPhA + MY_TWO_PI * capBaseHz * invSr);
      capSubPhB = wrapTwoPi(capSubPhB + MY_TWO_PI * capHarmHz * invSr);

      const capRaw = (
        Math.sin(capSubPhA) * (0.58 + 0.22 * turgor) +
        Math.sin(capSubPhB + 0.5 * Math.sin(anastomosisPh)) * (0.24 + 0.20 * osmosis)
      ) * (0.38 + 0.26 * (0.6 * turgor + 0.4 * osmosis));

      const capAlpha = clamp(MY_TWO_PI * (105.0 + 70.0 * moistureNorm) * invSr, 0.0015, 0.045);
      const capPan = clamp(0.5 + 0.32 * Math.sin(humusDriftPh * 0.7 + orbitGlobalPhase * 0.35) * stereoNorm, 0.15, 0.85);
      capLpL += capAlpha * (capRaw * (1.0 - capPan) * 1.35 - capLpL);
      capLpR += capAlpha * (capRaw * capPan * 1.35 - capLpR);

      // 2) Zarte feuchte Mikro-Tropfen / Substrat-Regung (sehr leise und weich gefiltert)
      const dropRoll = rand01();
      const dropRaw = dropRoll < (0.00018 + 0.00065 * moistureNorm * sporeNorm)
        ? randSigned() * (0.12 + 0.14 * osmosis)
        : 0.0;
      microFilmLp += clamp(MY_TWO_PI * (240.0 + 180.0 * moistureNorm) * invSr, 0.005, 0.08) * (dropRaw - microFilmLp);

      // 3) Asynchron vernetzte Mitten-Schicht ("pilziges Geflecht" im 3D-/Stereo-Raum)
      let netL = microFilmLp * 0.35;
      let netR = microFilmLp * 0.35;
      const netRates = [0.029, 0.047, 0.073, 0.113, 0.167];
      const netPitches = [128.0, 172.0, 224.0, 286.0, 358.0];

      for (let n = 0; n < 5; n++) {
        const neighborA = Math.sin(netLfoPh[(n + 1) % 5]);
        const neighborB = Math.cos(netLfoPh[(n + 3) % 5]);
        const coupling = 1.0 + (0.18 + 0.28 * fmNorm) * (0.55 * neighborA + 0.45 * neighborB);
        const rateN = netRates[n] * (0.55 + 0.75 * orbitNorm + 0.35 * waveNorm) * coupling;
        netLfoPh[n] = wrapTwoPi(netLfoPh[n] + MY_TWO_PI * rateN * invSr);

        const envNode = Math.pow(0.5 + 0.5 * Math.sin(netLfoPh[n] + n * 1.256), 1.65);
        const driftNode = 0.5 + 0.5 * Math.sin(netLfoPh[n] * 0.5 + osmosisPh + n * 0.7);
        const freqN = clamp(
          netPitches[n] * (0.78 + 0.34 * driftNode) * (0.88 + 0.18 * neighborA),
          82.0,
          560.0
        );
        netOscPh[n] = wrapTwoPi(netOscPh[n] + MY_TWO_PI * freqN * invSr);

        // Weicher pilziger Körper: runder Grundton + sanfter Oktav-/Quinten-Schatten ohne Schärfe
        const fBody = (
          Math.sin(netOscPh[n]) * 0.76 +
          Math.sin(netOscPh[n] * 1.5 + 0.35 * neighborB) * 0.24
        ) * envNode * (0.25 + 0.55 * anastomosis);

        const cutN = clamp(freqN * (1.1 + 0.55 * driftNode * (1.0 - 0.3 * moistureNorm)), 100.0, 680.0);
        const aN = clamp(MY_TWO_PI * cutN * invSr, 0.002, 0.09);
        netLp1[n] += aN * (fBody - netLp1[n]);
        netLp2[n] += aN * (netLp1[n] - netLp2[n]);
        const vNode = netLp2[n] * 1.25;

        const azNode = ((n - 2) / 2.0) * 0.90 + Math.sin(netLfoPh[n] + orbitGlobalPhase * (0.5 + 0.18 * n)) * 0.45 * orbitNorm;
        const panNode = clamp(0.5 + 0.45 * Math.sin(azNode) * stereoNorm, 0.06, 0.94);
        netL += vNode * (1.0 - panNode);
        netR += vNode * panNode;
      }

      dryL = dryL * 0.55 + capLpL + netL * 0.48;
      dryR = dryR * 0.55 + capLpR + netR * 0.48;
      const inL = dryL + sporeSendL + (0.65 * fbL + 0.35 * fbR) * echoFeedback;
      const inR = dryR + sporeSendR + (0.65 * fbR + 0.35 * fbL) * echoFeedback;

      echoBufL[echoWriteIdx] = clamp(inL, -1.5, 1.5);
      echoBufR[echoWriteIdx] = clamp(inR, -1.5, 1.5);
      echoWriteIdx = (echoWriteIdx + 1) % echoLen;

      const mixL = dryL + fbL * echoWet;
      const mixR = dryR + fbR * echoWet;

      const sOutL = softLimit(mixL * outGain, 0.98);
      const sOutR = softLimit(mixR * outGain, 0.98);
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
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      const bEn = brain.active ? (brain.energy - 0.5) * 0.08 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.07 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.07 : 0;
      const effCv0 = clamp(cv0 * 0.25 + cvin.value * 0.08, -0.6, 0.6);
      const effCv1 = clamp(cv1 * 0.25 + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), -0.6, 0.6);
      const effCv2 = clamp(cv2 * 0.20 + (brain.active ? (brain.tension - 0.5) * 0.10 : 0), -0.6, 0.6);
      const effCv3 = clamp(cv3 * 0.20 + (brain.active ? (brain.novelty - 0.5) * 0.10 : 0), -0.6, 0.6);
      const effMod = clamp(modAmt * 0.65 + cvin.mag * 0.05 + (brain.active ? brain.energy * 0.04 : 0), 0.05, 0.85);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });
      const baseMoisture = normParam(params, ['MOISTURE', 'moisture'], 0.55);
      const baseToxicity = normParam(params, ['TOXICITY', 'toxicity'], 0.35);
      const baseSpace = normParam(params, ['SPACE', 'space'], 0.72);
      const baseSporeRm = normParam(params, ['SPORE_RM', 'spore_rm', 'sporeRm'], 0.75);
      const baseFmDepth = normParam(params, ['FM_DEPTH', 'fm_depth', 'fmDepth'], 0.52);
      const baseSpores = normParam(params, ['SPORES', 'spores'], 0.52);
      const baseRoot = numParam(params, ['ROOT', 'root'], -12, 12, 0);
      const baseStereo = normParam(params, ['STEREO', 'stereo'], 0.88);
      const baseOrbit3d = normParam(params, ['ORBIT_3D', 'orbit_3d', 'orbit3d'], 0.74);
      const baseWavePulse = normParam(params, ['WAVE_PULSE', 'wave_pulse', 'wavePulse'], 0.62);
      const baseLevel = normParam(params, ['LEVEL', 'level'], 0.68);
      const clkStepOn = numParam(params, ['CLK_STEP', 'clk_step', 'clkStep'], 0, 1, 0) !== 0;
      const baseSeed = numParam(params, ['SEED', 'seed'], 1, 9999, 1337);
      const stepFromCvin = clkStepOn && cvin.gate && !lastCvinGate;
      lastCvinGate = cvin.gate;
      smoother.setTargets({
        moisture: clamp(baseMoisture + 0.06 * shaped.c0 + bEn, 0, 1),
        toxicity: clamp(baseToxicity + 0.05 * shaped.c1 + bTe, 0, 1),
        space: clamp(baseSpace + 0.05 * shaped.c2 + bNo, 0, 1),
        sporeRm: clamp(baseSporeRm + 0.05 * shaped.c3 + bNo, 0, 1),
        fmDepth: clamp(baseFmDepth + 0.05 * (shaped.n1 - 0.5) + bTe + cvin.mag * 0.02, 0, 1),
        spores: clamp(baseSpores + 0.05 * (shaped.n2 - 0.5) + bNo, 0, 1),
        root: clamp(Math.round(baseRoot + shaped.c0 * 1.0 + cvin.value * 0.5), -12, 12),
        stereo: clamp(baseStereo + bNo * 0.04, 0, 1),
        orbit3d: clamp(baseOrbit3d + 0.05 * Math.abs(shaped.c3) + bNo, 0, 1),
        wavePulse: clamp(baseWavePulse + 0.05 * (shaped.n1 - 0.5) + bEn, 0, 1),
        level: clamp(baseLevel + (brain.active ? (brain.energy - 0.5) * 0.03 : 0), 0, 1),
        clkStep: stepFromCvin ? 1 : 0,
        seed: Math.round(baseSeed),
      });

      if (stepFromCvin && Math.abs(cv1) > 0.92) {
        const bVal = 0.5 + 0.5 * Math.sin(breathPhaseSlow);
        stepGrowth(baseMoisture, baseToxicity, baseRoot, baseStereo, bVal, baseFmDepth, baseSpores, baseOrbit3d, baseWavePulse);
      }
      if (Math.abs(cv2) > 0.985 && rand01() < 0.04) {
        triggerSporeBurst();
      }
    },
    getTelemetry() {
      const _r = Number(analysisRms || 0);
      const _p = Number(analysisPeak || 0);
      return {
        analysis: { rms: Number(_r.toFixed(4)), peak: Number(_p.toFixed(4)) },
        cvOut: Number(Math.max(-1, Math.min(1, _r * 2 - 1)).toFixed(4)),
        gateOut: _p > 0.45 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      if (actionKey === 'SPORE_BR' || actionKey === 'SPORE' || actionKey === 'TRIG') {
        triggerSporeBurst();
      }
    },
    onGate() {
      triggerSporeBurst();
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
