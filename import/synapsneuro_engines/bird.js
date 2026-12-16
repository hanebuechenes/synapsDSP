import { createCvShaper, createParamSmoother } from './cv_util.js';

// Bird Engine – 13 Vogelarten/Modi, zwei Stimmen, Syrinx & Raum-Echo,
// 4 Klangwelten ('canopy_dawn', 'mist_valley', 'flock_thermal', 'deep_forest'),
// voller bidirektionaler synapsBRAIN-Integration, CV-In/CV-Out-Modulation,
// Audio-Out-Abgriff und normalisiertem Ausgangspegel.
const SPECIES_COUNT = 13;
const SCALE_POOL = [1.0, 1.125, 1.25, 0.8889, 1.3333, 0.9439];
const BIRD_WORLDS = ['canopy_dawn', 'mist_valley', 'flock_thermal', 'deep_forest'];

const MODE_MELODIC = 0;
const MODE_HOLLOW = 1;
const MODE_THROATY_FM = 2;
const MODE_WOOD_TOCK = 3;
const MODE_WARBLE = 4;
const MODE_CANOPY_CALL = 5;

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function lerp(a, b, t) {
  return a + (b - a) * t;
}

function rand01() {
  return Math.random();
}

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function softClip(x, ceiling = 0.88) {
  if (!Number.isFinite(x)) return 0;
  const ax = Math.abs(x);
  const knee = ceiling * 0.62;
  if (ax <= knee) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = ceiling - knee;
  return sign * (knee + span * (over / (over + span * 0.85)));
}

function normalizeKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParamValue(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  for (const k of list) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null && params[k] !== '') {
      return params[k];
    }
  }
  const normMap = {};
  for (const [k, v] of Object.entries(params)) {
    if (v !== undefined && v !== null && v !== '') {
      normMap[normalizeKey(k)] = v;
    }
  }
  for (const k of list) {
    const nk = normalizeKey(k);
    if (nk && Object.prototype.hasOwnProperty.call(normMap, nk)) {
      return normMap[nk];
    }
  }
  return undefined;
}

function numParam(params, keys, min, max, fallback) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function normParam(params, keys, fallbackNorm) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1 ? n / 100 : n, 0, 1);
}

function resolveWorld(params, fallbackIdx = 0) {
  const raw = resolveParamValue(params, ['WORLD', 'world', 'BIRD_WORLD', 'bird_world', 'MODE', 'mode']);
  if (typeof raw === 'string') {
    const low = raw.trim().toLowerCase();
    const idx = BIRD_WORLDS.indexOf(low);
    if (idx >= 0) return { index: idx, name: BIRD_WORLDS[idx] };
  }
  if (raw !== undefined && Number.isFinite(Number(raw))) {
    const n = Number(raw);
    const idx = n <= 1 && n >= 0 && BIRD_WORLDS.length > 1
      ? Math.min(BIRD_WORLDS.length - 1, Math.floor(n * BIRD_WORLDS.length))
      : ((Math.round(n) % BIRD_WORLDS.length) + BIRD_WORLDS.length) % BIRD_WORLDS.length;
    return { index: idx, name: BIRD_WORLDS[idx] };
  }
  const idx = ((fallbackIdx % BIRD_WORLDS.length) + BIRD_WORLDS.length) % BIRD_WORLDS.length;
  return { index: idx, name: BIRD_WORLDS[idx] };
}

function extractBrainInfluence(payload, params) {
  const rawBrain =
    (payload && (payload.brain || payload.brainState)) ||
    (params && (params.brain || params._brain)) ||
    (payload && payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    (payload && payload.statusData && (payload.statusData.brain || payload.statusData.brain_state)) ||
    null;

  const rawEnergy = resolveParamValue(params, ['BRAIN_ENERGY', 'brain_energy', 'brainEnergy', 'coherence']);
  const rawTension = resolveParamValue(params, ['BRAIN_TENSION', 'brain_tension', 'brainTension', 'stagnation']);
  const rawNovelty = resolveParamValue(params, ['BRAIN_NOVELTY', 'brain_novelty', 'brainNovelty', 'novelty']);

  const bObj = rawBrain && typeof rawBrain === 'object' ? rawBrain : {};
  const energy = clamp(Number(bObj.energy ?? bObj.activity ?? bObj.coherence ?? rawEnergy ?? 0.5), 0, 1);
  const tension = clamp(Number(bObj.tension ?? bObj.saturation ?? bObj.stress ?? rawTension ?? 0.5), 0, 1);
  const stagnation = clamp(Number(bObj.stagnation ?? 0.0), 0, 1);
  const novelty = clamp(Number(bObj.novelty ?? bObj.drift ?? stagnation ?? rawNovelty ?? 0.5), 0, 1);
  const coherence = clamp(Number(bObj.coherence ?? bObj.stability ?? 0.5), 0, 1);
  const mode = String(bObj.mode || '').toLowerCase();

  const active = Boolean(
    rawBrain ||
    rawEnergy !== undefined ||
    rawTension !== undefined ||
    rawNovelty !== undefined
  );

  return { active, energy, tension, novelty, stagnation, coherence, mode };
}

function extractCvinSignal(payload, params) {
  const rawCv =
    (payload && (payload.cvin ?? payload.cvIn)) ??
    resolveParamValue(params, ['CVIN', 'cvin', 'cv_in', 'cvIn']) ??
    (payload && payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let value = 0;
  if (typeof rawCv === 'number' && Number.isFinite(rawCv)) {
    value = rawCv > 1.5 || rawCv < -1.5 ? clamp(rawCv / 5.0, -1.5, 1.5) : clamp(rawCv, -1.5, 1.5);
  } else if (typeof rawCv === 'string' && rawCv.trim() !== '') {
    const parsed = Number(rawCv);
    if (Number.isFinite(parsed)) {
      value = parsed > 1.5 || parsed < -1.5 ? clamp(parsed / 5.0, -1.5, 1.5) : clamp(parsed, -1.5, 1.5);
    }
  } else if (rawCv && typeof rawCv === 'object') {
    const v = Number(rawCv.value ?? rawCv.cv ?? rawCv.level ?? 0);
    if (Number.isFinite(v)) value = clamp(v, -1.5, 1.5);
  }

  const rawGate =
    (payload && (payload.cvinGate ?? payload.cvInGate)) ??
    resolveParamValue(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate']) ??
    (payload && payload.nodeData && (payload.nodeData.cvin_gate ?? payload.nodeData.gate));

  const gate =
    typeof rawGate === 'boolean'
      ? rawGate
      : typeof rawGate === 'number'
        ? rawGate > 0.5
        : typeof rawGate === 'string'
          ? ['1', 'true', 'on', 'high', 'gate'].includes(rawGate.trim().toLowerCase())
          : Math.abs(value) > 0.72;

  return {
    value,
    mag: clamp(Math.abs(value), 0, 1.5),
    gate,
  };
}

function createVoice(idx) {
  return {
    idx,
    active: false,
    species: idx === 0 ? 0 : 1,
    mode: MODE_MELODIC,
    syllablesLeft: 0,
    stepIdx: 0,
    groupRemaining: 1,
    gapTimerSec: 0.02,
    sylElapsedSec: 1.0,
    sylDurationSec: 0.14,
    sylAttackSec: 0.02,
    sylReleaseSec: 0.05,
    startFreqHz: 980,
    midFreqHz: 1020,
    endFreqHz: 920,
    currentFreqHz: 980,
    scoopHz: 0,
    hookPeakPos: 0.35,
    hookBendHz: 0,
    tailDropHz: -15,
    pitchCurveExp: 1.0,
    breathArch: 0.6,
    modRateHz: 5.5,
    modDepthHz: 2.0,
    fmRatio: 0.6667,
    fmIndex: 0.0,
    harmMix: 0.10,
    syrinxDrive: 0.12,
    formantTrack: 1.25,
    formCutHz: 1650,
    currentCutHz: 1400,
    amp: 0.25,
    currentAmp: 0.0,
    dist: idx === 0 ? 0.15 : 0.65,
    panCenter: idx === 0 ? 0.25 : 0.75,
    panDrift: 0.0,
    panL: idx === 0 ? 0.92 : 0.38,
    panR: idx === 0 ? 0.38 : 0.92,
    motifBaseHz: 980,
    motifRatioA: 1.125,
    motifRatioB: 1.25,
    motifRatioC: 0.8889,
    phaseMain: rand01() * Math.PI * 2,
    phaseHarm2: rand01() * Math.PI * 2,
    phaseMod: rand01() * Math.PI * 2,
    phaseFm: rand01() * Math.PI * 2,
    lpForm1: 0,
    lpForm2: 0,
    syrinxPrev: 0,
  };
}

export function createEngine({ audioCtx, out }) {
  let lastGateHigh = false;
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.08, depth: 0.55, maxLfoHz: 2.5 });

  const smoother = createParamSmoother(
    {
      wildness: 0.76,
      pace: 0.62,
      spaceSec: 3.0,
      lowPitch: 540,
      highPitch: 2400,
      roomSize: 0.58,
      depthExt: 0.52,
      stereoW: 0.94,
      syrinxNl: 0.26,
      formant: 0.68,
      warmth: 0.64,
      level: 0.85,
    },
    0.05
  );

  // Audio-Out-Bus + Tap-Gain für sauberen Ausgangsabgriff & Telemetrie
  const engineOutBus = audioCtx.createGain();
  engineOutBus.gain.value = 1.0;

  const tapGain = audioCtx.createGain();
  tapGain.gain.value = 1.0;

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoCap = Math.max(8192, Math.floor(sr * 1.45));
  const echoL = new Float32Array(echoCap);
  const echoR = new Float32Array(echoCap);
  let echoIdx = 0;

  let lpEchoL = 0;
  let lpEchoR = 0;
  let lpFarEchoL = 0;
  let lpFarEchoR = 0;
  let lpFinalL = 0;
  let lpFinalR = 0;

  const voiceA = createVoice(0);
  const voiceB = createVoice(1);

  let pauseTimerSec = 0.15;
  let pendingReply = false;
  let replySpecies = 0;
  let replyBaseHz = 1120;
  let replyPanNorm = 0.25;
  let ambiencePhase = 0.1;
  let pendingManualChirp = false;
  let worldIndex = 0;
  let lastNow = audioCtx.currentTime;
  let lastCvinGate = false;

  // Audio-Out-Abgriff-Zustand (pro Block aktualisiert)
  let tapSumSq = 0;
  let tapSampleCount = 0;
  let tapPeak = 0;
  let tapClipCount = 0;
  let lastCvinMag = 0;
  let lastCvinGateState = false;
  let lastBrainMod = 0;

  let liveCfg = {
    world: BIRD_WORLDS[0],
    wildness: 0.76,
    pace: 0.62,
    spaceSec: 3.0,
    lowPitch: 540,
    highPitch: 2400,
    roomSize: 0.58,
    depthExt: 0.52,
    stereoW: 0.94,
    syrinxNl: 0.26,
    formant: 0.68,
    warmth: 0.64,
    level: 0.85,
  };

  let lastTelemetry = {
    rms: 0.16,
    peak: 0.28,
    clipCount: 0,
    world: BIRD_WORLDS[0],
    activeVoices: 1,
    speciesA: 0,
    speciesB: 1,
    meanDist: 0.35,
    cvinMag: 0,
    cvinGate: false,
    brainMod: 0,
  };

  function pickNextSpecies(avoidSpecies, wildness) {
    let sp = Math.floor(rand01() * SPECIES_COUNT);
    if (sp >= SPECIES_COUNT) sp = SPECIES_COUNT - 1;
    if (sp === avoidSpecies && wildness > 0.15) {
      sp = (sp + 1 + Math.floor(rand01() * (SPECIES_COUNT - 1))) % SPECIES_COUNT;
    }
    return sp;
  }

  function isVoiceBusy(v) {
    return v.active && (v.syllablesLeft > 0 || v.sylElapsedSec < v.sylDurationSec);
  }

  function applyNearFarSeparation(wildness) {
    const aBusy = isVoiceBusy(voiceA);
    const bBusy = isVoiceBusy(voiceB);

    if (aBusy && bBusy) {
      const nearDist = clamp(0.05 + 0.14 * rand01(), 0.04, 0.20);
      const farDist = clamp(0.58 + 0.28 * rand01() * (0.5 + 0.5 * wildness), 0.54, 0.86);
      if (rand01() < 0.5) {
        voiceA.dist = nearDist;
        voiceB.dist = farDist;
      } else {
        voiceA.dist = farDist;
        voiceB.dist = nearDist;
      }
    } else if (aBusy) {
      voiceA.dist = voiceA.species === 12
        ? clamp(0.52 + 0.28 * rand01(), 0.48, 0.82)
        : clamp(0.05 + 0.72 * Math.pow(rand01(), 0.82) * (0.35 + 0.65 * wildness), 0.04, 0.80);
    } else if (bBusy) {
      voiceB.dist = voiceB.species === 12
        ? clamp(0.52 + 0.28 * rand01(), 0.48, 0.82)
        : clamp(0.05 + 0.72 * Math.pow(rand01(), 0.82) * (0.35 + 0.65 * wildness), 0.04, 0.80);
    }
  }

  function startPhrase(v, forceReply, forcedSpecies, forcedBaseHz, forcedPanNorm, wildness, lowPitchHz, highPitchHz, stereoW) {
    const lo = Math.min(lowPitchHz, highPitchHz);
    let hi = Math.max(lowPitchHz, highPitchHz);
    if (hi - lo < 260) hi = lo + 260;
    let hiSafe = Math.min(hi, 2400);
    if (hiSafe - lo < 220) hiSafe = lo + 220;

    const nextSpecies = forceReply ? forcedSpecies : pickNextSpecies(v.species, wildness);
    const rA = SCALE_POOL[Math.floor(rand01() * SCALE_POOL.length)];
    const rB = SCALE_POOL[Math.floor(rand01() * SCALE_POOL.length)];
    const rC = SCALE_POOL[Math.floor(rand01() * SCALE_POOL.length)];

    const prevFreq = clamp(v.currentFreqHz, 320, 2400);

    v.active = true;
    v.species = nextSpecies;
    v.stepIdx = 0;
    v.gapTimerSec = 0.01 + 0.025 * rand01() * (0.35 + 0.65 * wildness);
    v.sylElapsedSec = v.sylDurationSec;
    v.breathArch = 0.35 + 0.65 * rand01();
    v.hookPeakPos = 0.18 + 0.52 * rand01();
    v.hookBendHz = 0.0;
    v.tailDropHz = 0.0;
    v.syrinxPrev = 0.0;
    v.currentAmp = 0.0;
    v.currentFreqHz = prevFreq;
    v.fmRatio = 0.6667;
    v.fmIndex = 0.0;
    v.syrinxDrive = 0.12;
    v.formantTrack = 1.20;

    v.motifBaseHz = forceReply
      ? clamp(forcedBaseHz * (0.84 + 0.36 * rand01()), lo, hiSafe)
      : lerp(lo + 60, hiSafe, Math.pow(rand01(), 0.78));
    v.motifRatioA = rA;
    v.motifRatioB = rB;
    v.motifRatioC = rC;

    switch (nextSpecies) {
      case 0:  v.mode = MODE_MELODIC;     v.syllablesLeft = 2 + Math.floor(rand01() * (3.5 + 3.0 * wildness)); break;
      case 1:  v.mode = MODE_MELODIC;     v.syllablesLeft = 2 + Math.floor(rand01() * (2.5 + 2.5 * wildness)); break;
      case 2:  v.mode = MODE_MELODIC;     v.syllablesLeft = 3 + Math.floor(rand01() * (3.5 + 3.0 * wildness)); break;
      case 3:  v.mode = MODE_HOLLOW;      v.syllablesLeft = 1 + Math.floor(rand01() * (2.0 + 1.5 * wildness)); break;
      case 4:  v.mode = MODE_MELODIC;     v.syllablesLeft = 2 + Math.floor(rand01() * (3.0 + 3.0 * wildness)); break;
      case 5:  v.mode = MODE_MELODIC;     v.syllablesLeft = 1 + Math.floor(rand01() * (2.5 + 2.5 * wildness)); break;
      case 6:  v.mode = MODE_MELODIC;     v.syllablesLeft = 2 + Math.floor(rand01() * (3.0 + 2.5 * wildness)); break;
      case 7:  v.mode = MODE_MELODIC;     v.syllablesLeft = 3 + Math.floor(rand01() * (3.0 + 2.5 * wildness)); break;
      case 8:  v.mode = MODE_HOLLOW;      v.syllablesLeft = 1 + Math.floor(rand01() * (2.0 + 1.5 * wildness)); break;
      case 9:  v.mode = MODE_THROATY_FM;  v.syllablesLeft = 1 + Math.floor(rand01() * (2.0 + 2.0 * wildness)); break;
      case 10: v.mode = MODE_WOOD_TOCK;   v.syllablesLeft = 2 + Math.floor(rand01() * (3.0 + 3.0 * wildness)); break;
      case 11: v.mode = MODE_WARBLE;      v.syllablesLeft = 2 + Math.floor(rand01() * (3.5 + 3.0 * wildness)); break;
      default: v.mode = MODE_CANOPY_CALL; v.syllablesLeft = 1 + Math.floor(rand01() * (1.5 + 1.5 * wildness)); break;
    }

    if (v.syllablesLeft < 1) v.syllablesLeft = 1;
    v.groupRemaining = 1 + Math.floor(rand01() * (2.0 + 2.5 * wildness));

    let panNorm = forcedPanNorm;
    if (!forceReply) {
      const sideSign = rand01() < 0.5 ? -1.0 : 1.0;
      const spread = (0.16 + 0.34 * rand01()) * stereoW;
      panNorm = clamp(0.5 + sideSign * spread + randSigned() * 0.10 * wildness, 0.03, 0.97);
    }

    v.panCenter = panNorm;
    v.panDrift = randSigned() * (0.04 + 0.09 * wildness) * stereoW;
    const effPan = clamp(v.panCenter, 0.03, 0.97);
    v.panL = Math.cos(effPan * 1.5707963);
    v.panR = Math.sin(effPan * 1.5707963);

    applyNearFarSeparation(wildness);

    if (!forceReply && rand01() < (0.45 + 0.32 * wildness)) {
      pendingReply = true;
      replySpecies = pickNextSpecies(nextSpecies, wildness);
      replyBaseHz = clamp(v.motifBaseHz * (0.82 + 0.42 * rand01()), lo, hiSafe);
      replyPanNorm = clamp(1.0 - panNorm + randSigned() * 0.18 * stereoW, 0.05, 0.95);
    }
  }

  function stepVoiceSyllable(v, wildness, lowPitchHz, highPitchHz) {
    const lo = Math.min(lowPitchHz, highPitchHz);
    let hi = Math.max(lowPitchHz, highPitchHz);
    if (hi - lo < 260) hi = lo + 260;
    let hiSafe = Math.min(hi, 2400);
    if (hiSafe - lo < 220) hiSafe = lo + 220;

    const rA = rand01();
    const rB = rand01();
    const rC = rand01();
    const rD = rand01();
    const jitter = 1.0 + randSigned() * (0.015 + 0.045 * wildness);

    let ratio = 1.0;
    if (v.stepIdx === 1) ratio = v.motifRatioA;
    else if (v.stepIdx === 2) ratio = v.motifRatioB;
    else if (v.stepIdx >= 3) ratio = rC < 0.5 ? v.motifRatioC : v.motifRatioA;

    v.pitchCurveExp = 0.65 + 0.60 * rD;
    v.breathArch = 0.35 + 0.65 * rC;
    v.hookPeakPos = 0.20 + 0.50 * rA;
    v.hookBendHz = randSigned() * (14.0 + 36.0 * rB * (0.4 + 0.6 * wildness));
    v.tailDropHz = -10.0 - 32.0 * rC;
    v.fmRatio = 0.6667;
    v.fmIndex = 0.0;
    v.syrinxDrive = 0.08 + 0.14 * rB * (0.4 + 0.6 * wildness);
    v.formantTrack = 1.12 + 0.34 * rA;

    const durScale = 0.72 + 0.68 * rA;
    const f = clamp(v.motifBaseHz * ratio * jitter, lo, hiSafe);

    switch (v.species) {
      case 0: {
        v.sylDurationSec = (0.10 + 0.16 * rB) * durScale;
        v.sylAttackSec = 0.016 + 0.016 * rB;
        v.sylReleaseSec = 0.048 + 0.055 * rA;
        v.scoopHz = rB < 0.55 ? (18.0 + 18.0 * rC) : -14.0 * rC;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * (1.02 + 0.08 * rA), lo, hiSafe);
        v.endFreqHz = clamp(f * (0.88 + 0.12 * rB), lo, hiSafe);
        v.modRateHz = 4.8 + 3.0 * rA;
        v.modDepthHz = 1.2 + 2.4 * wildness * rB;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1620 + 420 * rA;
        v.gapTimerSec = (0.050 + 0.15 * rB) * (0.68 + 0.50 * rC * wildness);
        break;
      }
      case 1: {
        const secondTone = (v.stepIdx % 2) === 1;
        v.sylDurationSec = (secondTone ? (0.11 + 0.10 * rB) : (0.058 + 0.050 * rB)) * durScale;
        v.sylAttackSec = 0.014 + 0.008 * rB;
        v.sylReleaseSec = secondTone ? (0.046 + 0.036 * rA) : (0.024 + 0.018 * rA);
        v.scoopHz = rC < 0.4 ? -16.0 : 18.0;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * (secondTone ? 0.99 : 1.06), lo, hiSafe);
        v.endFreqHz = clamp(f * (secondTone ? (0.93 + 0.06 * rB) : (0.98 + 0.06 * rB)), lo, hiSafe);
        v.modRateHz = 5.2 + 2.4 * rB;
        v.modDepthHz = 1.2 + 2.2 * wildness;
        v.harmMix = 0.11 + 0.04 * wildness;
        v.formCutHz = 1720 + 380 * rB;
        v.gapTimerSec = secondTone ? (0.08 + 0.14 * rA) : (0.045 + 0.070 * rB);
        break;
      }
      case 2: {
        v.sylDurationSec = (0.052 + 0.068 * rB) * durScale;
        v.sylAttackSec = 0.013 + 0.008 * rB;
        v.sylReleaseSec = 0.024 + 0.024 * rA;
        v.scoopHz = rB < 0.5 ? (18.0 + 16.0 * rC) : -15.0 * rC;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * (1.03 + 0.08 * rB), lo, hiSafe);
        v.endFreqHz = clamp(f * (0.91 + 0.13 * rB), lo, hiSafe);
        v.modRateHz = 6.0 + 2.8 * rA;
        v.modDepthHz = 1.4 + 2.5 * wildness * rB;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1820 + 380 * rA;
        v.gapTimerSec = (0.042 + 0.11 * rB) * (0.70 + 0.45 * rA * wildness);
        break;
      }
      case 3: {
        const fh = clamp(f, 440, 960);
        v.sylDurationSec = (0.15 + 0.16 * rB) * durScale;
        v.sylAttackSec = 0.034 + 0.016 * rB;
        v.sylReleaseSec = 0.068 + 0.055 * rA;
        v.scoopHz = 12.0 + 10.0 * rC;
        v.startFreqHz = fh;
        v.midFreqHz = clamp(fh * 1.03, 440, 1000);
        v.endFreqHz = clamp(fh * (0.93 + 0.07 * rB), 440, 1020);
        v.modRateHz = 6.0 + 2.4 * rA;
        v.modDepthHz = 1.2 + 1.8 * wildness;
        v.harmMix = 0.11 + 0.04 * wildness;
        v.formCutHz = 1320 + 320 * rA;
        v.gapTimerSec = 0.09 + 0.16 * rB;
        break;
      }
      case 4: {
        v.sylDurationSec = (0.070 + 0.092 * rB) * durScale;
        v.sylAttackSec = 0.014 + 0.008 * rB;
        v.sylReleaseSec = 0.030 + 0.032 * rA;
        v.scoopHz = rA < 0.5 ? 20.0 : -16.0;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * (1.03 + 0.08 * rC), lo, hiSafe);
        v.endFreqHz = clamp(f * (0.90 + 0.14 * rB), lo, hiSafe);
        v.modRateHz = 5.8 + 2.6 * rB;
        v.modDepthHz = 1.5 + 2.4 * wildness * rA;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1780 + 380 * rB;
        v.gapTimerSec = 0.048 + 0.120 * rC;
        break;
      }
      case 5: {
        v.sylDurationSec = (0.14 + 0.15 * rB) * durScale;
        v.sylAttackSec = 0.025 + 0.016 * rB;
        v.sylReleaseSec = 0.066 + 0.055 * rA;
        v.scoopHz = 15.0 * rC;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * 1.03, lo, hiSafe);
        v.endFreqHz = clamp(f * (0.89 + 0.09 * rB), lo, hiSafe);
        v.modRateHz = 4.6 + 2.0 * rA;
        v.modDepthHz = 1.1 + 1.9 * wildness;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1580 + 360 * rA;
        v.gapTimerSec = 0.09 + 0.16 * rB;
        break;
      }
      case 6: {
        const pairStep = (v.stepIdx % 2) === 1;
        const fp = clamp(v.motifBaseHz * (pairStep ? v.motifRatioA : 1.0) * jitter, lo, hiSafe);
        v.sylDurationSec = (0.064 + 0.056 * rB) * durScale;
        v.sylAttackSec = 0.013 + 0.008 * rB;
        v.sylReleaseSec = 0.026 + 0.022 * rA;
        v.scoopHz = 18.0 * rB;
        v.startFreqHz = fp;
        v.midFreqHz = clamp(fp * 1.05, lo, hiSafe);
        v.endFreqHz = clamp(fp * (0.98 + 0.06 * rC), lo, hiSafe);
        v.modRateHz = 5.4 + 2.4 * rA;
        v.modDepthHz = 1.2 + 1.9 * wildness;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1840 + 360 * rB;
        v.gapTimerSec = pairStep ? (0.09 + 0.14 * rA) : (0.045 + 0.055 * rB);
        break;
      }
      case 7: {
        const stepScale = Math.pow(v.motifRatioA, v.stepIdx);
        const fs = clamp(v.motifBaseHz * stepScale * jitter, lo, hiSafe);
        v.sylDurationSec = (0.072 + 0.070 * rB) * durScale;
        v.sylAttackSec = 0.014 + 0.008 * rB;
        v.sylReleaseSec = 0.030 + 0.028 * rA;
        v.scoopHz = -14.0 * rC;
        v.startFreqHz = fs;
        v.midFreqHz = clamp(fs * 1.02, lo, hiSafe);
        v.endFreqHz = clamp(fs * (0.91 + 0.07 * rB), lo, hiSafe);
        v.modRateHz = 5.2 + 2.2 * rA;
        v.modDepthHz = 1.3 + 2.0 * wildness;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1720 + 360 * rA;
        v.gapTimerSec = 0.048 + 0.088 * rB;
        break;
      }
      case 8: {
        const fh = clamp(f, 430, 980);
        v.sylDurationSec = (0.16 + 0.16 * rB) * durScale;
        v.sylAttackSec = 0.034 + 0.016 * rB;
        v.sylReleaseSec = 0.072 + 0.058 * rA;
        v.scoopHz = -14.0 * rB;
        v.startFreqHz = fh;
        v.midFreqHz = clamp(fh * 1.01, 430, 1020);
        v.endFreqHz = clamp(fh * (0.89 + 0.08 * rC), 430, 1040);
        v.modRateHz = 4.2 + 1.6 * rA;
        v.modDepthHz = 1.1 + 1.6 * wildness;
        v.harmMix = 0.11 + 0.04 * wildness;
        v.formCutHz = 1360 + 320 * rA;
        v.gapTimerSec = 0.10 + 0.17 * rB;
        break;
      }
      case 9: {
        const fmBase = clamp(f, 460, 1020);
        v.sylDurationSec = (0.10 + 0.11 * rB) * durScale;
        v.sylAttackSec = 0.018 + 0.010 * rB;
        v.sylReleaseSec = 0.046 + 0.036 * rA;
        v.scoopHz = -14.0 * rC;
        v.startFreqHz = fmBase;
        v.midFreqHz = clamp(fmBase * 1.01, 440, 1060);
        v.endFreqHz = clamp(fmBase * (0.88 + 0.09 * rB), 430, 1080);
        v.modRateHz = 8.5 + 3.5 * rA;
        v.modDepthHz = 4.5 + 4.5 * rB;
        v.fmRatio = rC < 0.5 ? 0.6667 : 0.75;
        v.fmIndex = 0.16 + 0.10 * rB;
        v.harmMix = 0.11 + 0.04 * wildness;
        v.formCutHz = 1380 + 340 * rA;
        v.gapTimerSec = 0.080 + 0.13 * rC;
        break;
      }
      case 10: {
        const ft = clamp(f, 640, 1550);
        v.sylDurationSec = (0.036 + 0.024 * rB) * durScale;
        v.sylAttackSec = 0.009 + 0.005 * rB;
        v.sylReleaseSec = 0.022 + 0.014 * rB;
        v.scoopHz = -18.0;
        v.startFreqHz = ft;
        v.midFreqHz = clamp(ft * 0.94, 540, 1450);
        v.endFreqHz = clamp(ft * 0.82, 480, 1320);
        v.modRateHz = 2.0;
        v.modDepthHz = 0.0;
        v.harmMix = 0.09;
        v.formCutHz = 1560 + 340 * rA;
        v.gapTimerSec = 0.046 + 0.085 * rB;
        break;
      }
      case 11: {
        v.sylDurationSec = (0.095 + 0.100 * rB) * durScale;
        v.sylAttackSec = 0.018 + 0.010 * rB;
        v.sylReleaseSec = 0.044 + 0.034 * rA;
        v.scoopHz = 16.0 * rC;
        v.startFreqHz = f;
        v.midFreqHz = clamp(f * 1.05, lo, hiSafe);
        v.endFreqHz = clamp(f * (0.92 + 0.10 * rB), lo, hiSafe);
        v.modRateHz = 10.5 + 3.5 * rA;
        v.modDepthHz = 8.0 + 7.5 * rB * wildness;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1720 + 360 * rB;
        v.gapTimerSec = 0.060 + 0.110 * rC;
        break;
      }
      default: {
        const fc = clamp(f, 600, 1700);
        v.sylDurationSec = (0.24 + 0.22 * rB) * durScale;
        v.sylAttackSec = 0.052 + 0.025 * rB;
        v.sylReleaseSec = 0.110 + 0.080 * rC;
        v.scoopHz = rB < 0.5 ? (18.0 * rD) : (-16.0 * rD);
        v.startFreqHz = fc;
        v.midFreqHz = clamp(fc * (1.03 + 0.05 * rA), 560, 1780);
        const glideDir = rC < 0.65 ? (0.87 + 0.07 * rD) : (1.06 + 0.06 * rD);
        v.endFreqHz = clamp(fc * glideDir, 520, 1850);
        v.modRateHz = 3.4 + 1.8 * rA;
        v.modDepthHz = 1.4 + 2.2 * wildness * rB;
        v.harmMix = 0.10 + 0.04 * wildness;
        v.formCutHz = 1520 + 360 * rA;
        v.gapTimerSec = 0.12 + 0.18 * rB;
        break;
      }
    }

    v.stepIdx += 1;
    v.groupRemaining -= 1;
    if (v.groupRemaining <= 0) {
      v.groupRemaining = 1 + Math.floor(rand01() * (2.0 + 2.5 * wildness));
      v.gapTimerSec *= (1.20 + 0.60 * rand01());
    } else {
      v.gapTimerSec *= (0.45 + 0.34 * rand01());
    }

    if (v.sylDurationSec < 0.032) v.sylDurationSec = 0.032;
    if (v.sylAttackSec + v.sylReleaseSec > v.sylDurationSec * 0.85) {
      v.sylAttackSec = v.sylDurationSec * 0.28;
      v.sylReleaseSec = v.sylDurationSec * 0.50;
    }

    v.sylElapsedSec = 0.0;

    const nearBoost = lerp(1.18, 0.42, v.dist);
    let modeTrim = 0.96;
    if (v.mode === MODE_THROATY_FM) modeTrim = 0.78;
    else if (v.mode === MODE_CANOPY_CALL) modeTrim = 0.76;
    else if (v.mode === MODE_WOOD_TOCK) modeTrim = 0.84;

    const dynRand = 0.82 + 0.42 * rand01() * (0.35 + 0.65 * wildness);
    v.amp = clamp(0.46 * nearBoost * modeTrim * dynRand, 0.12, 0.62);
  }

  function scheduleNextEvent(forceImmediate, cfg) {
    const wild = cfg.wildness;
    const pace = cfg.pace;
    const spaceSec = cfg.spaceSec;
    const lo = Math.min(cfg.lowPitch, cfg.highPitch);
    let hi = Math.max(cfg.lowPitch, cfg.highPitch);
    if (hi - lo < 260) hi = lo + 260;

    if (forceImmediate) {
      pauseTimerSec = 0.0;
      startPhrase(voiceA, false, 0, 980, 0.25, wild, lo, hi, cfg.stereoW);
      stepVoiceSyllable(voiceA, wild, lo, hi);
      return;
    }

    if (pendingReply) {
      pendingReply = false;
      pauseTimerSec = clamp((0.16 + 0.52 * rand01()) * (1.15 - 0.62 * pace), 0.14, 2.0);
      const target = (!voiceA.active || voiceA.syllablesLeft <= 0) ? voiceA : voiceB;
      startPhrase(target, true, replySpecies, replyBaseHz, replyPanNorm, wild, lo, hi, cfg.stereoW);
      applyNearFarSeparation(wild);
      return;
    }

    const scaledSpace = 0.28 + (spaceSec - 1.0) * 0.42;
    const paceFactor = 1.18 - 0.68 * pace;
    const dynJitter = 0.30 + 1.15 * rand01();
    pauseTimerSec = clamp(scaledSpace * paceFactor * dynJitter, 0.18, 8.5);

    const primary = (!voiceA.active || voiceA.syllablesLeft <= 0) ? voiceA : voiceB;
    startPhrase(primary, false, 0, 980, 0.25, wild, lo, hi, cfg.stereoW);

    const secondBusy = isVoiceBusy(voiceB);
    if (!secondBusy && wild > 0.18 && rand01() < (0.30 + 0.40 * wild)) {
      const otherPan = voiceA.panL > voiceA.panR ? (0.70 + 0.22 * rand01()) : (0.08 + 0.22 * rand01());
      startPhrase(voiceB, false, 0, 980, otherPan, wild, lo, hi, cfg.stereoW);
      voiceB.gapTimerSec = 0.08 + 0.22 * rand01();
      applyNearFarSeparation(wild);
    }
  }

  function renderVoiceSample(v, cfg) {
    const ampSmoothAlpha = clamp(Math.PI * 2 * 180 * invSr, 0.005, 0.12);
    if (!v.active || v.sylElapsedSec >= v.sylDurationSec) {
      v.currentAmp += ampSmoothAlpha * (0.0 - v.currentAmp);
      v.syrinxPrev *= 0.80;
      if (Math.abs(v.currentAmp) < 0.00005) {
        v.currentAmp = 0.0;
        return 0.0;
      }
      v.phaseMain += Math.PI * 2 * clamp(v.currentFreqHz, 320, 2200) * invSr;
      if (v.phaseMain >= Math.PI * 2) v.phaseMain -= Math.PI * 2;
      return Math.sin(v.phaseMain) * v.currentAmp * 0.14;
    }

    const safeDur = Math.max(v.sylDurationSec, 0.008);
    const pos = clamp(v.sylElapsedSec / safeDur, 0.0, 1.0);
    let env = 1.0;

    if (v.sylElapsedSec < v.sylAttackSec) {
      const aPos = clamp(v.sylElapsedSec / Math.max(v.sylAttackSec, 0.001), 0.0, 1.0);
      env = aPos * aPos * (3.0 - 2.0 * aPos);
    } else if (v.sylElapsedSec > (safeDur - v.sylReleaseSec)) {
      const rPos = clamp((safeDur - v.sylElapsedSec) / Math.max(v.sylReleaseSec, 0.001), 0.0, 1.0);
      env = rPos * rPos * (3.0 - 2.0 * rPos);
    }

    const breathEnv = lerp(1.0, 0.78 + 0.22 * Math.sin(pos * Math.PI), v.breathArch);
    const targetEffEnv = env * breathEnv * v.amp;
    v.currentAmp += ampSmoothAlpha * (targetEffEnv - v.currentAmp);
    const effAmp = v.currentAmp;

    const driftPan = clamp(v.panCenter + v.panDrift * Math.sin(pos * Math.PI), 0.03, 0.97);
    const targetPanL = Math.cos(driftPan * 1.5707963);
    const targetPanR = Math.sin(driftPan * 1.5707963);
    v.panL += 0.005 * (targetPanL - v.panL);
    v.panR += 0.005 * (targetPanR - v.panR);

    const archPos = pos < v.hookPeakPos
      ? (pos / Math.max(v.hookPeakPos, 0.05))
      : (1.0 - (pos - v.hookPeakPos) / Math.max(1.0 - v.hookPeakPos, 0.05));
    const hookContour = v.hookBendHz * Math.sin(clamp(archPos, 0.0, 1.0) * Math.PI);
    const tailContour = v.tailDropHz * Math.pow(pos, 2.2);
    const scoopCurve = Math.sin(clamp(pos, 0.0, 1.0) * Math.PI) * Math.exp(-pos * 3.2);

    const twoStageBase = pos < 0.5
      ? lerp(v.startFreqHz, v.midFreqHz, Math.pow(pos * 2.0, v.pitchCurveExp))
      : lerp(v.midFreqHz, v.endFreqHz, Math.pow((pos - 0.5) * 2.0, v.pitchCurveExp));

    const targetFreqHz = twoStageBase + v.scoopHz * scoopCurve + hookContour + tailContour;
    const freqSmoothAlpha = clamp(Math.PI * 2 * 240 * invSr, 0.01, 0.18);
    v.currentFreqHz += freqSmoothAlpha * (targetFreqHz - v.currentFreqHz);

    v.phaseMod += Math.PI * 2 * clamp(v.modRateHz, 0.5, 28.0) * invSr;
    if (v.phaseMod >= Math.PI * 2) v.phaseMod -= Math.PI * 2;
    const vibratoHz = Math.sin(v.phaseMod) * v.modDepthHz * (0.35 + 0.65 * Math.sin(pos * Math.PI));

    let fmPhaseMod = 0.0;
    if (v.fmIndex > 0.001) {
      const fmFreqHz = clamp(v.currentFreqHz * v.fmRatio, 120, 4200);
      v.phaseFm += Math.PI * 2 * fmFreqHz * invSr;
      if (v.phaseFm >= Math.PI * 2) v.phaseFm -= Math.PI * 2;
      fmPhaseMod = Math.sin(v.phaseFm) * v.fmIndex * (0.4 + 0.6 * Math.sin(pos * Math.PI));
    }

    const instFreqHz = clamp(v.currentFreqHz + vibratoHz, 220, 3200);
    v.phaseMain += Math.PI * 2 * instFreqHz * invSr;
    if (v.phaseMain >= Math.PI * 2) v.phaseMain -= Math.PI * 2;

    const harmFreqHz = clamp(instFreqHz * 2.0, 440, 4800);
    v.phaseHarm2 += Math.PI * 2 * harmFreqHz * invSr;
    if (v.phaseHarm2 >= Math.PI * 2) v.phaseHarm2 -= Math.PI * 2;

    const fundSample = Math.sin(v.phaseMain + fmPhaseMod);
    const harm2Sample = Math.sin(v.phaseHarm2 + fmPhaseMod * 0.5) * 0.55;
    let rawVoice = fundSample + harm2Sample * v.harmMix;

    const nlAmount = clamp(cfg.syrinxNl * 0.75 + v.syrinxDrive * 0.55, 0.0, 0.95);
    if (nlAmount > 0.01) {
      const diff = rawVoice - v.syrinxPrev;
      v.syrinxPrev = rawVoice;
      const asym = rawVoice + nlAmount * 0.35 * (rawVoice * rawVoice) + nlAmount * 0.25 * diff;
      rawVoice = softClip(asym, 0.92);
    }

    const targetCutHz = clamp(
      lerp(v.formCutHz * 0.65, v.formCutHz * 1.45, cfg.formant) * lerp(1.0, v.formantTrack, 0.5),
      450,
      4600
    );
    v.currentCutHz += 0.02 * (targetCutHz - v.currentCutHz);
    const formAlpha = clamp(Math.PI * 2 * v.currentCutHz * invSr, 0.02, 0.75);
    v.lpForm1 += formAlpha * (rawVoice - v.lpForm1);
    v.lpForm2 += formAlpha * (v.lpForm1 - v.lpForm2);

    const airAtten = lerp(1.0, 0.42, v.dist * (0.5 + 0.5 * cfg.depthExt));
    return v.lpForm2 * effAmp * airAtten * 1.25;
  }

  function advanceVoiceClock(v, dtBlock, cfg) {
    if (!v.active) return;

    if (v.sylElapsedSec < v.sylDurationSec) {
      v.sylElapsedSec += dtBlock;
      if (v.sylElapsedSec >= v.sylDurationSec) {
        v.sylElapsedSec = v.sylDurationSec;
        if (v.syllablesLeft <= 0) {
          v.active = false;
        }
      }
      return;
    }

    if (v.syllablesLeft > 0) {
      v.gapTimerSec -= dtBlock;
      if (v.gapTimerSec <= 0.0) {
        v.syllablesLeft -= 1;
        stepVoiceSyllable(v, cfg.wildness, cfg.lowPitch, cfg.highPitch);
      }
    } else {
      v.active = false;
    }
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const dtBlock = frames * invSr;
    const cfg = liveCfg;

    if (pendingManualChirp) {
      pendingManualChirp = false;
      scheduleNextEvent(true, cfg);
    } else {
      advanceVoiceClock(voiceA, dtBlock, cfg);
      advanceVoiceClock(voiceB, dtBlock, cfg);

      if (!isVoiceBusy(voiceA) && !isVoiceBusy(voiceB)) {
        pauseTimerSec -= dtBlock;
        if (pauseTimerSec <= 0.0) {
          scheduleNextEvent(false, cfg);
        }
      }
    }

    const baseDelaySec = clamp(0.06 + cfg.roomSize * 0.42, 0.05, 0.55);
    const farDelaySec = clamp(baseDelaySec * (1.45 + cfg.depthExt * 0.85), 0.12, 1.15);
    const dNearSamp = clamp(Math.floor(baseDelaySec * sr), 64, echoCap - 8);
    const dFarSamp = clamp(Math.floor(farDelaySec * sr), 128, echoCap - 8);

    const fbGain = clamp(0.18 + cfg.roomSize * 0.44 + cfg.depthExt * 0.12, 0.10, 0.72);
    const wetGain = clamp(0.16 + cfg.roomSize * 0.42 + cfg.depthExt * 0.14, 0.10, 0.72);

    const echoToneAlpha = clamp(Math.PI * 2 * (950 + 1350 * cfg.warmth) * invSr, 0.02, 0.35);
    const finalToneAlpha = clamp(Math.PI * 2 * (1800 + 2600 * cfg.warmth) * invSr, 0.05, 0.55);
    const effLevel = cfg.level <= 0.01 ? 0.0 : Math.pow(clamp(cfg.level, 0, 1), 0.72) * 1.65;

    let blkSumSq = 0;
    let blkPeak = 0;
    let blkClips = 0;

        let rmsAcc = 0.0;
    let peakHold = 0.0;

    for (let i = 0; i < frames; i++) {
      const sA = renderVoiceSample(voiceA, cfg);
      const sB = renderVoiceSample(voiceB, cfg);

      const dryL = sA * voiceA.panL + sB * voiceB.panL;
      const dryR = sA * voiceA.panR + sB * voiceB.panR;

      const idxNearL = (echoIdx - dNearSamp + echoCap) % echoCap;
      const idxNearR = (echoIdx - dNearSamp + echoCap) % echoCap;
      const idxFarL = (echoIdx - dFarSamp + echoCap) % echoCap;
      const idxFarR = (echoIdx - dFarSamp + echoCap) % echoCap;

      const tapNearL = echoL[idxNearL];
      const tapNearR = echoR[idxNearR];
      const tapFarL = echoL[idxFarL];
      const tapFarR = echoR[idxFarR];

      lpEchoL += echoToneAlpha * (tapNearL - lpEchoL);
      lpEchoR += echoToneAlpha * (tapNearR - lpEchoR);
      lpFarEchoL += echoToneAlpha * (tapFarL - lpFarEchoL);
      lpFarEchoR += echoToneAlpha * (tapFarR - lpFarEchoR);

      const mixEchoL = lpEchoL * 0.62 + lpFarEchoL * 0.38;
      const mixEchoR = lpEchoR * 0.62 + lpFarEchoR * 0.38;

      echoL[echoIdx] = softClip(dryL * 0.72 + mixEchoR * fbGain, 0.85);
      echoR[echoIdx] = softClip(dryR * 0.72 + mixEchoL * fbGain, 0.85);
      echoIdx = (echoIdx + 1) % echoCap;

      const midL = dryL + mixEchoL * wetGain;
      const midR = dryR + mixEchoR * wetGain;

      const mid = 0.5 * (midL + midR);
      const side = 0.5 * (midL - midR) * cfg.stereoW;

      lpFinalL += finalToneAlpha * ((mid + side) - lpFinalL);
      lpFinalR += finalToneAlpha * ((mid - side) - lpFinalR);

      const rawY1 = lpFinalL * effLevel;
      const rawY2 = lpFinalR * effLevel;
      if (Math.abs(rawY1) >= 0.88 || Math.abs(rawY2) >= 0.88) blkClips += 1;

      const y1 = softClip(rawY1, 0.96);
      const y2 = softClip(rawY2, 0.96);

      const _yL = y1;
      const _yR = y2;
      outL[i] = _yL;
      outR[i] = _yR;
      const _m = 0.5 * (_yL + _yR);
      rmsAcc += _m * _m;
      const _pk = Math.max(Math.abs(_yL), Math.abs(_yR));
      if (_pk > peakHold) peakHold = _pk;

      const m = Math.max(Math.abs(y1), Math.abs(y2));
      if (m > blkPeak) blkPeak = m;
      blkSumSq += 0.5 * (y1 * y1 + y2 * y2);
    }

    if (frames > 0) {
      analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
      analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
    }

    tapSumSq += blkSumSq;
    tapSampleCount += frames;
    if (blkPeak > tapPeak) tapPeak = blkPeak;
    tapClipCount += blkClips;
  };

  proc.connect(engineOutBus);
  engineOutBus.connect(tapGain);
  tapGain.connect(out);

  scheduleNextEvent(true, liveCfg);

  function buildTelemetry() {
    const measuredRms = tapSampleCount > 0 ? Math.sqrt(tapSumSq / tapSampleCount) : 0.14;
    const measuredPeak = tapPeak;
    const clips = tapClipCount;

    tapSumSq = 0;
    tapSampleCount = 0;
    tapPeak = 0;
    tapClipCount = 0;

    const aBusy = isVoiceBusy(voiceA);
    const bBusy = isVoiceBusy(voiceB);
    const activeVoices = (aBusy ? 1 : 0) + (bBusy ? 1 : 0);
    const meanDist = activeVoices === 2
      ? 0.5 * (voiceA.dist + voiceB.dist)
      : (aBusy ? voiceA.dist : (bBusy ? voiceB.dist : 0.45));

    lastTelemetry = {
      rms: Number(clamp(measuredRms, 0, 0.95).toFixed(4)),
      peak: Number(clamp(measuredPeak, 0, 1.0).toFixed(4)),
      clipCount: clips,
      world: BIRD_WORLDS[worldIndex] || BIRD_WORLDS[0],
      activeVoices,
      speciesA: voiceA.species,
      speciesB: voiceB.species,
      meanDist: Number(clamp(meanDist, 0, 1).toFixed(3)),
      cvinMag: Number(clamp(lastCvinMag, 0, 1.5).toFixed(3)),
      cvinGate: Boolean(lastCvinGateState),
      brainMod: Number(clamp(lastBrainMod, -1, 1).toFixed(3)),
    };
    return lastTelemetry;
  }

  return {
    getTelemetry() {
      const _r = Number(analysisRms || 0);
      const _p = Number(analysisPeak || 0);
      return {
        analysis: { rms: Number(_r.toFixed(4)), peak: Number(_p.toFixed(4)) },
        cvOut: Number(Math.max(-1, Math.min(1, _r * 2 - 1)).toFixed(4)),
        gateOut: _p > 0.45 ? 1 : 0,
      };
    },

    update(payload = {}) {
      const now = Number.isFinite(payload.now) ? payload.now : audioCtx.currentTime;
      const { f0 = 110, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, modAmt = 0.65, params = {} } = payload;
      const dt = Math.max(0.001, Math.min(0.25, now - lastNow));
      lastNow = now;

      const world = resolveWorld(params, worldIndex);
      worldIndex = world.index;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      lastCvinMag = cvin.mag;
      lastCvinGateState = cvin.gate;

      if (cvin.gate && !lastCvinGate) {
        pendingManualChirp = true;
      }
      lastCvinGate = cvin.gate;

      const brainEnergyBoost = brain.active ? (brain.energy - 0.5) * 0.36 : 0;
      const brainTensionBoost = brain.active ? (brain.tension - 0.5) * 0.32 : 0;
      const brainNoveltyBoost = brain.active ? ((brain.novelty + brain.stagnation * 0.5) - 0.5) * 0.34 : 0;
      const modeShift = brain.mode === 'chaotic' ? 0.14 : (brain.mode === 'kinetic' ? 0.08 : 0);

      lastBrainMod = clamp(
        (brain.active ? (brain.energy - 0.5) * 0.6 + (brain.novelty - 0.5) * 0.4 : 0) + cvin.value * 0.25,
        -1,
        1
      );

      const effCv0 = clamp(cv0 + cvin.value * 0.35 + lastBrainMod * 0.22, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effModAmt = clamp(modAmt + cvin.mag * 0.25 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5);

      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effModAmt });
      const pitchShift = Math.pow(2, clamp(effCv0 * 0.45 * (0.3 + shaped.amt) + cvin.value * 0.15 + lastBrainMod * 0.12, -0.8, 0.8));

      const worldPaceMod = world.name === 'flock_thermal' ? 0.10 : (world.name === 'mist_valley' ? -0.06 : 0);
      const worldRoomMod = world.name === 'mist_valley' ? 0.12 : (world.name === 'deep_forest' ? 0.08 : 0);
      const worldWarmMod = world.name === 'deep_forest' ? 0.10 : (world.name === 'canopy_dawn' ? 0.05 : 0);

      const wildness = clamp(normParam(params, ['WILDNESS', 'wildness'], 0.76) + 0.22 * (shaped.n1 - 0.5) + brainNoveltyBoost * 0.5 + modeShift, 0.0, 1.0);
      const pace = clamp(normParam(params, ['PACE', 'pace'], 0.62) + 0.22 * (shaped.n2 - 0.5) + brainEnergyBoost * 0.5 + worldPaceMod, 0.0, 1.0);
      const spaceSec = clamp(numParam(params, ['SPACE_T', 'space_t', 'spaceT'], 1, 20, 3) * (1.0 - brainTensionBoost * 0.22), 1, 20);
      const lowPitch = clamp(numParam(params, ['LOW_PITCH', 'low_pitch', 'lowPitch'], 320, 1200, 540) * pitchShift * (1.0 + (f0 - 110) * 0.0005), 220, 1400);
      const highPitch = clamp(numParam(params, ['HIGH_PITCH', 'high_pitch', 'highPitch'], 900, 3000, 2400) * pitchShift, 700, 3200);
      const roomSize = clamp(normParam(params, ['ROOM_SIZE', 'room_size', 'roomSize'], 0.58) + 0.22 * (shaped.n3 - 0.5) + brainTensionBoost * 0.3 + worldRoomMod, 0.0, 1.0);
      const depthExt = clamp(normParam(params, ['DEPTH_EXT', 'depth_ext', 'depthExt'], 0.52) + 0.20 * (shaped.n3 - 0.5) + cvin.mag * 0.15, 0.0, 1.0);
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.94) + 0.15 * Math.abs(shaped.c3) + brainNoveltyBoost * 0.2, 0.0, 1.0);
      const syrinxNl = clamp(normParam(params, ['SYRINX_NL', 'syrinx_nl', 'syrinxNl'], 0.26) + 0.20 * (shaped.n2 - 0.5) + brainTensionBoost * 0.35 + cvin.mag * 0.12, 0.0, 1.0);
      const formant = clamp(normParam(params, ['FORMANT', 'formant'], 0.68) + 0.20 * (shaped.n0 - 0.5) + brainEnergyBoost * 0.25, 0.0, 1.0);
      const warmth = clamp(normParam(params, ['WARMTH', 'warmth'], 0.64) + 0.15 * (shaped.n0 - 0.5) - brainTensionBoost * 0.2 + worldWarmMod, 0.1, 1.0);

      const rawLevel = normParam(params, ['LEVEL', 'level'], 0.85);
      const level = rawLevel <= 0.001
        ? 0.0
        : clamp(rawLevel + (brain.active ? (brain.energy - 0.5) * 0.10 : 0), 0.0, 1.0);

      smoother.setTargets({
        wildness,
        pace,
        spaceSec,
        lowPitch,
        highPitch,
        roomSize,
        depthExt,
        stereoW,
        syrinxNl,
        formant,
        warmth,
        level,
      });

      const changedKeyNorm = String(payload.changedKey || '').toLowerCase().replace(/[^a-z0-9]/g, '');
      const immediate = Boolean(changedKeyNorm);
      if (immediate) {
        smoother.step(10.0);
      } else {
        smoother.step(dt);
      }
      liveCfg = {
        world: world.name,
        wildness: immediate ? wildness : smoother.get('wildness'),
        pace: immediate ? pace : smoother.get('pace'),
        spaceSec: immediate ? spaceSec : smoother.get('spaceSec'),
        lowPitch: immediate ? lowPitch : smoother.get('lowPitch'),
        highPitch: immediate ? highPitch : smoother.get('highPitch'),
        roomSize: immediate ? roomSize : smoother.get('roomSize'),
        depthExt: immediate ? depthExt : smoother.get('depthExt'),
        stereoW: immediate ? stereoW : smoother.get('stereoW'),
        syrinxNl: immediate ? syrinxNl : smoother.get('syrinxNl'),
        formant: immediate ? formant : smoother.get('formant'),
        warmth: immediate ? warmth : smoother.get('warmth'),
        level: immediate ? level : smoother.get('level'),
      };

      ambiencePhase += Math.PI * 2 * (0.04 + 0.06 * liveCfg.pace) * dt;
      if (ambiencePhase >= Math.PI * 2) ambiencePhase -= Math.PI * 2;

      const telemetry = buildTelemetry();
      return {
        telemetry,
        activeVoices: telemetry.activeVoices,
          analysis: {
            rms: Number(analysisRms.toFixed(4)),
            peak: Number(analysisPeak.toFixed(4)),
          },
      };
    },

    onAction(actionKey, payload = {}) {
      const k = String(actionKey || '').toLowerCase();
      if (k === 'flock_shift' || k === 'world_next' || k === 'shift') {
        worldIndex = (worldIndex + 1) % BIRD_WORLDS.length;
        liveCfg.world = BIRD_WORLDS[worldIndex];
        pendingManualChirp = true;
        return;
      }
      if (k === 'chirp_now' || k === 'fill' || k === 'swell' || k === 'pulse' || k === '') {
        pendingManualChirp = true;
      }
    },

    onGate() {
      pendingManualChirp = true;
    },

    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
      for (const n of [engineOutBus, tapGain]) {
        if (n) {
          try { n.disconnect(); } catch (_) {}
        }
      }
    },
  };
}
