import { createCvShaper, createParamSmoother } from './cv_util.js';

// Lebendige Glitch-, Puffer-Slice- & 3D-Raum-Engine:
// Hörbare Puffer-Ausschnitte, Stutter-Wiederholungen, Rückwärts-/Pitch-Sprünge,
// mehrstimmige Klangschichten und 3D-Raumverteilung (ITD/ILD/Space) ohne Knistern & Sirenen.
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['pitch', 'chaos', 'entangle', 'glitch', 'rate', 'tone', 'fmDepth', 'sliceLen', 'echoFb', 'space', 'level'];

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

function softClip(x, lim = 0.76) {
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

function createRng(seedInit = 137) {
  let state = ((Number(seedInit) || 137) >>> 0) * 2654435761 ^ 0x3c6ef372;
  if (state === 0) state = 0x13713713;
  function nextU32() {
    state ^= state << 13;
    state >>>= 0;
    state ^= state >>> 17;
    state >>>= 0;
    state ^= state << 5;
    state >>>= 0;
    return state;
  }
  function rand01() {
    return nextU32() / 4294967296;
  }
  function randSigned() {
    return rand01() * 2.0 - 1.0;
  }
  function randRange(lo, hi) {
    return lo + rand01() * (hi - lo);
  }
  function reseed(s) {
    state = ((Number(s) || 1) >>> 0) * 2654435761 ^ 0x3c6ef372;
    if (state === 0) state = 0x13713713;
  }
  return { rand01, randSigned, randRange, reseed };
}

function readInterp(buf, len, pos) {
  if (!buf || len <= 1) return 0.0;
  let w = pos % len;
  if (w < 0) w += len;
  const i0 = Math.floor(w) % len;
  const i1 = (i0 + 1) % len;
  const frac = w - Math.floor(w);
  return buf[i0] + frac * (buf[i1] - buf[i0]);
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
  const shapeCv = createCvShaper({ slewSec: 0.03, depth: 0.30, maxLfoHz: 1.6 });
  const rng = createRng(137);
  let activeSeed = 137;

  let lastCvinGate = false;
  let lastGateHigh = false;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let lastActiveSlices = 0;

  const smoother = createParamSmoother(
    {
      pitch: 145,
      chaos: 0.45,
      entangle: 0.50,
      glitch: 0.38,
      rate: 0.42,
      tone: 0.58,
      fmDepth: 0.48,
      sliceLen: 0.52,
      echoFb: 0.42,
      space: 0.48,
      level: 0.72,
    },
    0.012
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const ringLen = Math.max(16384, Math.floor(sr * 1.2));
  const ringL = new Float32Array(ringLen);
  const ringR = new Float32Array(ringLen);
  let writeIdx = 0;

  const echoLen = Math.max(24576, Math.floor(sr * 1.5));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  // 8 Puffer-Slices mit Stutter-, Pitch- & Rückwärts-Verhalten im 3D-Raum
  const SLICE_COUNT = 8;
  const slices = Array.from({ length: SLICE_COUNT }, () => ({
    active: false,
    pos: 0,
    len: 1024,
    rate: 1.0,
    readPos: 0,
    startPos: 0,
    stutterLen: 0,
    az: 0.0,
    el: 0.0,
    amp: 0.32,
  }));

  let chaosX = 0.14;
  let chaosY = -0.18;
  let chaosZ = 0.10;

  let phA = rng.randRange(0, TWO_PI);
  let phB = rng.randRange(0, TWO_PI);
  let phC = rng.randRange(0, TWO_PI);
  let phMod = rng.randRange(0, TWO_PI);

  let sliceTimer = 0.0;
  let nextSliceSec = 0.09;
  let pulseEnv = 0.65;

  let lpL = 0.0;
  let lpR = 0.0;
  let echoLpL = 0.0;
  let echoLpR = 0.0;

  function spawnSlice(chaosNorm, entangleNorm, glitchNorm) {
    let slot = -1;
    for (let s = 0; s < SLICE_COUNT; s++) {
      if (!slices[s].active) {
        slot = s;
        break;
      }
    }
    if (slot < 0) {
      slot = Math.floor(rng.rand01() * SLICE_COUNT) % SLICE_COUNT;
    }

    const sl = slices[slot];
    sl.active = true;
    sl.pos = 0;

    // Kurze bis mittlere Puffer-Ausschnitte (35 ms bis 220 ms) für hörbare Fragmentierung
    const sliceLenNorm = clamp(smoother.get('sliceLen'), 0.0, 1.0);
    const durSec = rng.randRange(0.030, 0.24) * (0.55 + sliceLenNorm * 1.15) * (1.15 - glitchNorm * 0.35);
    sl.len = clamp(Math.floor(durSec * sr), 220, Math.floor(ringLen * 0.6));

    // Stutter-Schleife innerhalb des Slices (wiederholt kleine Puffer-Fenster)
    sl.stutterLen = (rng.rand01() < 0.45 + 0.45 * glitchNorm)
      ? Math.floor(rng.randRange(140, 900))
      : 0;

    const pitchSteps = [0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0, 2.5];
    const ratio = pitchSteps[Math.floor(rng.rand01() * pitchSteps.length)] *
      (1.0 + rng.randSigned() * (0.02 + 0.08 * chaosNorm));
    const reverse = rng.rand01() < (0.28 + 0.35 * entangleNorm);
    sl.rate = clamp(ratio * (reverse ? -1.0 : 1.0), -2.5, 2.5);

    const maxBack = Math.max(240, ringLen - 240);
    const backOffset = 120 + Math.floor(rng.rand01() * maxBack);
    sl.startPos = (writeIdx - backOffset + ringLen) % ringLen;
    sl.readPos = sl.startPos;

    sl.az = clamp(rng.randSigned() * (0.45 + 0.55 * entangleNorm), -1.0, 1.0);
    sl.el = rng.randSigned() * 0.85;
    sl.amp = clamp((0.24 + 0.28 * glitchNorm + 0.16 * pulseEnv) * rng.randRange(0.75, 1.15), 0.15, 0.62);
  }

  function triggerPulse(strength = 0.9) {
    const s = clamp(strength, 0.2, 1.25);
    pulseEnv = clamp(Math.max(pulseEnv * 0.4, s), 0.2, 1.0);
    chaosX = clamp(chaosX + rng.randSigned() * 0.4, -2.5, 2.5);
    chaosY = clamp(chaosY + rng.randSigned() * 0.4, -2.5, 2.5);
    chaosZ = clamp(chaosZ + rng.randSigned() * 0.3, -1.0, 3.5);
    for (let k = 0; k < 2; k++) {
      spawnSlice(smoother.get('chaos'), smoother.get('entangle'), smoother.get('glitch'));
    }
    nextSliceSec = rng.randRange(0.05, 0.25);
  }

  triggerPulse(0.85);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.012);
    }

    const pitchHz = clamp(smoother.get('pitch'), 35.0, 900.0);
    const chaosNorm = clamp(smoother.get('chaos'), 0.0, 1.0);
    const entangleNorm = clamp(smoother.get('entangle'), 0.0, 1.0);
    const glitchNorm = clamp(smoother.get('glitch'), 0.0, 1.0);
    const rateNorm = clamp(smoother.get('rate'), 0.0, 1.0);
    const toneNorm = clamp(smoother.get('tone'), 0.0, 1.0);
    const fmDepthNorm = clamp(smoother.get('fmDepth'), 0.0, 1.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const spaceNorm = clamp(smoother.get('space'), 0.0, 1.0);
    const levelNorm = clamp(smoother.get('level'), 0.0, 1.0);
      if (levelNorm <= 0.005) { levelNorm = 0; }

    // Lorenz-Chaos treibt Sprünge & Raumbewegung an
    const dtChaos = (0.002 + 0.012 * chaosNorm) * blockSec * 60.0;
    const dx = 10.0 * (chaosY - chaosX);
    const dy = chaosX * (18.0 - chaosZ) - chaosY;
    const dz = chaosX * chaosY - 2.66 * chaosZ;
    chaosX = clamp(chaosX + dx * dtChaos * 0.01, -2.5, 2.5);
    chaosY = clamp(chaosY + dy * dtChaos * 0.01, -2.5, 2.5);
    chaosZ = clamp(chaosZ + dz * dtChaos * 0.01, -1.0, 3.5);

    // Regelmäßig & variiert neue Puffer-Slices erzeugen (RATE & GLITCH)
    const sliceRate = 0.5 + Math.pow(rateNorm, 1.05) * 6.5;
    sliceTimer += blockSec * sliceRate;
    if (sliceTimer >= nextSliceSec) {
      sliceTimer = 0.0;
      const count = (rng.rand01() < 0.25 + 0.5 * glitchNorm) ? 2 : 1;
      for (let c = 0; c < count; c++) {
        spawnSlice(chaosNorm, entangleNorm, glitchNorm);
      }
      nextSliceSec = rng.randRange(0.06, 0.38) / (0.6 + rateNorm * 1.1);
    }

    // Mehrere Stimmen mit harmonischen & formant-artigen Oberton-Strukturen (kein bloßer Bass-Sinus)
    const fA = clamp(pitchHz * (1.0 + chaosX * 0.02 * chaosNorm), 35.0, 2400.0);
    const fB = clamp(pitchHz * (1.5 + chaosY * 0.03 * entangleNorm), 50.0, 3600.0);
    const fC = clamp(pitchHz * 2.0, 70.0, 4400.0);
    const fMod = clamp(pitchHz * (3.0 + glitchNorm * 2.0), 100.0, 5200.0);

    const incA = TWO_PI * fA * invSr;
    const incB = TWO_PI * fB * invSr;
    const incC = TWO_PI * fC * invSr;
    const incMod = TWO_PI * fMod * invSr;

    const lpHz = clamp(650.0 + toneNorm * 7200.0 + pulseEnv * 1400.0, 320.0, 10500.0);
    const lpAlpha = clamp((TWO_PI * lpHz) / (sr + TWO_PI * lpHz), 0.02, 0.88);

    const tapL = Math.floor(clamp(sr * (0.04 + 0.36 * spaceNorm), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.075 + 0.48 * spaceNorm), 24, echoLen - 32));
    const fb = clamp(0.10 + spaceNorm * 0.24 + 0.32 * echoFbNorm, 0.0, 0.64);
    const wet = clamp(0.16 + spaceNorm * 0.52, 0.0, 0.60);
    const dry = 1.0 - 0.15 * wet;
    const gain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
      pulseEnv *= Math.exp(-invSr / 0.25);

      phA = wrapTwoPi(phA + incA);
      phB = wrapTwoPi(phB + incB);
      phC = wrapTwoPi(phC + incC);
      phMod = wrapTwoPi(phMod + incMod);

      // Obertonreicher Quellklang in den Ringpuffer (damit Slices klar nach Glitch/Fragment klingen)
      const modSig = Math.sin(phMod) * (0.15 + 0.75 * fmDepthNorm + 0.35 * glitchNorm);
      const vA = Math.sin(phA + modSig) * 0.45 + Math.sin(phA * 2.0) * (0.18 + 0.22 * entangleNorm);
      const vB = Math.sin(phB + Math.sin(phC) * 0.35 * chaosNorm) * 0.35;
      const vC = Math.sin(phC) * (0.16 + 0.22 * glitchNorm);

      const sIn = softClip((vA + vB + vC) * 0.48, 0.74);
      ringL[writeIdx] = sIn;
      ringR[writeIdx] = sIn;

      // Puffer-Slices mit Stutter, Rückwärts/Vorwärts & 3D-ITD/ILD auslesen
      let sliceL = 0.0;
      let sliceR = 0.0;

      for (let s = 0; s < SLICE_COUNT; s++) {
        const sl = slices[s];
        if (!sl.active) continue;

        const t = sl.pos / sl.len;
        if (t >= 1.0) {
          sl.active = false;
          continue;
        }

        // Glattes Ein-/Ausblenden pro Slice ohne Knack-Spitzen
        const win = 0.5 - 0.5 * Math.cos(TWO_PI * t);
        const sampleVal = readInterp(ringL, ringLen, sl.readPos) * win * sl.amp;

        const pan = clamp(0.5 + 0.44 * sl.az, 0.04, 0.96);
        const itd = Math.round(sl.az * sr * 0.0008);
        const idxL = (ringLen + ((writeIdx - Math.max(0, itd)) % ringLen)) % ringLen;
        const idxR = (ringLen + ((writeIdx - Math.max(0, -itd)) % ringLen)) % ringLen;
        const spatialTail = ringL[idxL] * win * sl.amp * 0.25;
        const spatialTailR = ringL[idxR] * win * sl.amp * 0.25;

        const elevScale = 1.0 + sl.el * 0.12;
        sliceL += (sampleVal + spatialTail) * Math.cos(pan * Math.PI * 0.5) * elevScale;
        sliceR += (sampleVal + spatialTailR) * Math.sin(pan * Math.PI * 0.5) * (2.0 - elevScale);

        sl.readPos += sl.rate;
        if (sl.stutterLen > 0 && sl.pos > 0 && (sl.pos % sl.stutterLen) === 0) {
          sl.readPos = sl.startPos;
        }
        sl.pos += 1;
      }

      writeIdx = (writeIdx + 1) % ringLen;

      // Slices & Stutter deutlich hörbar in den Signalweg mischen (weniger steifer Grund-Sinus)
      const baseMix = sIn * (0.48 - 0.28 * glitchNorm);
      const mixInL = softClip(baseMix + sliceL * (0.75 + 0.55 * glitchNorm), 0.76);
      const mixInR = softClip(baseMix + sliceR * (0.75 + 0.55 * glitchNorm), 0.76);

      lpL += lpAlpha * (mixInL - lpL);
      lpR += lpAlpha * (mixInR - lpR);

      const dL = echoL[(echoIdx - tapL + echoLen) % echoLen] || 0.0;
      const dR = echoR[(echoIdx - tapR + echoLen) % echoLen] || 0.0;

      echoLpL += 0.28 * (dL - echoLpL);
      echoLpR += 0.28 * (dR - echoLpR);

      echoL[echoIdx] = softClip(lpL * 0.48 + (0.72 * echoLpL + 0.28 * echoLpR) * fb, 0.72);
      echoR[echoIdx] = softClip(lpR * 0.48 + (0.72 * echoLpR + 0.28 * echoLpL) * fb, 0.72);
      echoIdx = (echoIdx + 1) % echoLen;

      const sOutL = softClip((lpL * dry + echoLpL * wet) * gain, 0.90);
      const sOutR = softClip((lpR * dry + echoLpR * wet) * gain, 0.90);
      outL[i] = sOutL;
      outR[i] = sOutR;

      const monoS = 0.5 * (sOutL + sOutR);
      rmsAcc += monoS * monoS;
      const absS = Math.max(Math.abs(sOutL), Math.abs(sOutR));
      if (absS > peakHold) peakHold = absS;
    }

    let activeCnt = 0;
    for (let s = 0; s < SLICE_COUNT; s++) {
      if (slices[s].active) activeCnt += 1;
    }
    lastActiveSlices = activeCnt;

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
      if (cvin.gate && !lastCvinGate) {
        triggerPulse(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.25));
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
      const seedParam = Math.round(numParam(params, ['SEED', 'seed'], 1, 9999, activeSeed));
      if (seedParam !== activeSeed) {
        activeSeed = seedParam;
        rng.reseed(activeSeed);
      }
      smoother.setTargets({
        pitch: clamp(
          numParam(params, ['PITCH', 'pitch'], 35, 900, 145) *
            Math.pow(2, clamp(effCv0 * 0.18 * shaped.amt + cvin.value * 0.10, -0.35, 0.35)),
          35,
          900
        ),
        chaos: clamp(normParam(params, ['CHAOS', 'chaos'], 0.45) + 0.08 * (shaped.n1 - 0.5) + bTe * 0.25 + cvin.mag * 0.10, 0, 1),
        entangle: clamp(normParam(params, ['ENTANGLE', 'entangle'], 0.50) + 0.08 * (shaped.n2 - 0.5) + bNo * 0.25, 0, 1),
        glitch: clamp(normParam(params, ['GLITCH', 'glitch'], 0.38) + 0.08 * (shaped.n3 - 0.5) + bTe * 0.20 + cvin.mag * 0.12, 0, 1),
        rate: clamp(normParam(params, ['RATE', 'rate'], 0.42) + bEn * 0.25, 0, 1),
        tone: clamp(normParam(params, ['TONE', 'tone'], 0.58) + bTe * 0.15, 0, 1),
        fmDepth: clamp(normParam(params, ['FM_DEPTH', 'fm_depth', 'fmDepth'], 0.48) + cv2 * 0.12 + bTe * 0.10, 0, 1),
        sliceLen: clamp(normParam(params, ['SLICE_LEN', 'slice_len', 'sliceLen'], 0.52) + cv1 * 0.10 + bNo * 0.10, 0, 1),
        echoFb: clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.42) + bNo * 0.10, 0, 1),
        space: clamp(normParam(params, ['SPACE', 'space'], 0.48) + bNo * 0.20, 0, 1),
        level: clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0, 1),
      });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerPulse(0.90);
      }
      lastGateHigh = gateHigh;

      if (Math.abs(cv1) > 0.85) {
        triggerPulse(0.85);
      }
    },
    getTelemetry() {
      return {
        engine: 'glitch',
        activeSlices: lastActiveSlices,
        pulseEnv: Number(clamp(pulseEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          activeSlices: lastActiveSlices,
        },
        cvOut: Number(clamp(Math.sin(phA) * 0.55 + pulseEnv * 0.45, -1, 1).toFixed(4)),
        gateOut: (pulseEnv > 0.5 || lastActiveSlices >= 4) ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'PULSE' || k === 'STEP_TRG' || k === 'STEP' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerPulse(0.95);
      }
    },
    onGate() {
      triggerPulse(0.85);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
