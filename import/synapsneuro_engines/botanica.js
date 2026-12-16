import { createCvShaper, createParamSmoother } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const NUM_LEAF_VOICES = 8;
const NUM_WOOD_VOICES = 6;
const NUM_BUD_VOICES = 6;
const NUM_MID_VOICES = 5;
const NUM_LOW_VOICES = 4;

// Harmonische Natur-Verhältnisse für tiefe Saftströme, Mitten-Resonanzen und Knospen
const LOW_RATIOS = [0.5, 0.6667, 0.75, 1.0];
const MID_RATIOS = [1.0, 1.25, 1.5, 1.6667, 2.0, 2.25];
const BUD_RATIOS = [1.5, 2.0, 2.5, 3.0, 3.75, 4.0, 5.0];

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

function safe(v, fallback = 0) {
  return Number.isFinite(v) ? v : fallback;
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

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TWO_PI;
  if (x < 0) x += TWO_PI;
  return x;
}

function normKey(k) {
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
  const map = {};
  for (const [pk, pv] of Object.entries(params)) {
    if (pv !== undefined && pv !== null && pv !== '') {
      map[normKey(pk)] = pv;
    }
  }
  for (const k of list) {
    const nk = normKey(k);
    if (nk && Object.prototype.hasOwnProperty.call(map, nk)) {
      return map[nk];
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
  return clamp(n > 1.001 ? n / 100 : n, 0, 1);
}

function extractBrainInfluence(params) {
  const e = resolveParamValue(params, ['BRAIN_ENERGY', 'brain_energy', 'coherence']);
  const t = resolveParamValue(params, ['BRAIN_TENSION', 'brain_tension', 'stagnation']);
  const n = resolveParamValue(params, ['BRAIN_NOVELTY', 'brain_novelty', 'novelty']);
  return {
    energy: e !== undefined ? normParam({ v: e }, 'v', 0.5) : 0.5,
    tension: t !== undefined ? normParam({ v: t }, 'v', 0.35) : 0.35,
    novelty: n !== undefined ? normParam({ v: n }, 'v', 0.45) : 0.45,
  };
}

function extractCvinSignal(payload, params) {
  const rcv =
    (payload && (payload.cvin ?? payload.cvIn)) ??
    resolveParamValue(params, ['CVIN', 'cvin', 'cv_in']) ??
    (payload && payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let val = 0;
  if (typeof rcv === 'number' && Number.isFinite(rcv)) {
    val = clamp(Math.abs(rcv) > 1.5 ? rcv / 5.0 : rcv, -1.5, 1.5);
  } else if (typeof rcv === 'string' && rcv.trim()) {
    const x = Number(rcv);
    if (Number.isFinite(x)) val = clamp(Math.abs(x) > 1.5 ? x / 5.0 : x, -1.5, 1.5);
  } else if (rcv && typeof rcv === 'object') {
    val = clamp(Number(rcv.value ?? rcv.cv ?? rcv.level ?? 0) || 0, -1.5, 1.5);
  }

  const rg = (payload && (payload.cvinGate ?? payload.cvInGate)) ?? resolveParamValue(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate']);
  const gate =
    typeof rg === 'boolean'
      ? rg
      : typeof rg === 'number'
      ? rg > 0.5
      : typeof rg === 'string'
      ? ['1', 'true', 'on', 'high', 'gate'].includes(rg.trim().toLowerCase())
      : Math.abs(val) > 0.85;

  return { value: val, mag: clamp(Math.abs(val), 0, 1.5), gate };
}

function createLeafNoiseBuffer(audioCtx, seconds = 4.0) {
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let _tapAnalyser = null;
  let _tapBuf = null;

  const sr = audioCtx.sampleRate || 48000;
  const len = Math.max(1, Math.floor(sr * seconds));
  const buf = audioCtx.createBuffer(1, len, sr);
  const data = buf.getChannelData(0);
  let lp = 0;
  for (let i = 0; i < len; i++) {
    const white = randSigned();
    lp = 0.78 * lp + 0.22 * white;
    data[i] = clamp((white - lp * 0.72) * 0.95, -0.98, 0.98);
  }
  return buf;
}

export function createEngine({ audioCtx, out }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  const hasStereo = typeof audioCtx.createStereoPanner === 'function';
  const shapeCv = createCvShaper({ slewSec: 2.8, depth: 0.12, maxLfoHz: 0.09 });

  const smoother = createParamSmoother(
    {
      pulseRate: 0.48,
      growth: 0.62,
      leafRustle: 0.36,
      woodCrack: 0.58,
      space3d: 0.74,
      warmth: 0.66,
      stereoW: 0.96,
      level: 0.78,
    },
    0.20
  );

  // Kräftigere Bus-Pegel für tiefe Saftströme, Mitten-Stängel, Holz/Äste, Knospen & Blätter
  const lowBus = audioCtx.createGain();
  lowBus.gain.value = 1.15;

  const midBus = audioCtx.createGain();
  midBus.gain.value = 1.20;

  const leafBus = audioCtx.createGain();
  leafBus.gain.value = 0.65;

  const woodBus = audioCtx.createGain();
  woodBus.gain.value = 1.35;

  const budBus = audioCtx.createGain();
  budBus.gain.value = 1.10;

  const subGuardHp = audioCtx.createBiquadFilter();
  subGuardHp.type = 'highpass';
  subGuardHp.frequency.value = 55;
  subGuardHp.Q.value = 0.7;

  const topLp = audioCtx.createBiquadFilter();
  topLp.type = 'lowpass';
  topLp.frequency.value = 7600;
  topLp.Q.value = 0.65;

  // 3D-Raum-Netzwerk: gestaffelte Stereo- & Tiefen-Delays mit kontrolliertem Feedback
  const delayL = audioCtx.createDelay(2.5);
  const delayR = audioCtx.createDelay(2.5);
  const delayFarL = audioCtx.createDelay(2.5);
  const delayFarR = audioCtx.createDelay(2.5);

  delayL.delayTime.value = 0.22;
  delayR.delayTime.value = 0.41;
  delayFarL.delayTime.value = 0.64;
  delayFarR.delayTime.value = 0.86;

  const fbL = audioCtx.createGain();
  const fbR = audioCtx.createGain();
  fbL.gain.value = 0.12;
  fbR.gain.value = 0.13;

  const echoLpL = audioCtx.createBiquadFilter();
  const echoLpR = audioCtx.createBiquadFilter();
  echoLpL.type = 'lowpass';
  echoLpR.type = 'lowpass';
  echoLpL.frequency.value = 3400;
  echoLpR.frequency.value = 3000;

  const dryGain = audioCtx.createGain();
  dryGain.gain.value = 1.0;

  const wetGain = audioCtx.createGain();
  wetGain.gain.value = 0.36;

  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 1.65;

  lowBus.connect(subGuardHp);
  midBus.connect(subGuardHp);
  leafBus.connect(subGuardHp);
  woodBus.connect(subGuardHp);
  budBus.connect(subGuardHp);
  subGuardHp.connect(topLp);

  topLp.connect(dryGain);
  dryGain.connect(masterGain);

  if (typeof audioCtx.createChannelSplitter === 'function' && typeof audioCtx.createChannelMerger === 'function') {
    const splitter = audioCtx.createChannelSplitter(2);
    const merger = audioCtx.createChannelMerger(2);

    topLp.connect(splitter);
    splitter.connect(delayL, 0);
    splitter.connect(delayR, 1);
    splitter.connect(delayFarL, 0);
    splitter.connect(delayFarR, 1);

    delayL.connect(echoLpL);
    delayR.connect(echoLpR);

    echoLpL.connect(fbL);
    echoLpR.connect(fbR);
    fbL.connect(delayR);
    fbR.connect(delayL);

    echoLpL.connect(merger, 0, 0);
    echoLpR.connect(merger, 0, 1);
    delayFarL.connect(merger, 0, 0);
    delayFarR.connect(merger, 0, 1);

    merger.connect(wetGain);
    wetGain.connect(masterGain);
  } else {
    topLp.connect(delayL);
    delayL.connect(echoLpL);
    echoLpL.connect(fbL);
    fbL.connect(delayL);
    echoLpL.connect(wetGain);
    wetGain.connect(masterGain);
  }

  masterGain.connect(out || audioCtx.destination);
  try {
    if (typeof audioCtx !== 'undefined' && audioCtx && typeof audioCtx.createAnalyser === 'function') {
      _tapAnalyser = audioCtx.createAnalyser();
      _tapAnalyser.fftSize = 512;
      _tapBuf = new Float32Array(_tapAnalyser.fftSize);
      masterGain.connect(_tapAnalyser);
    }
  } catch (_) {}

  const tStart = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;

  // 4 tiefe Saftstrom- / Wurzel-Stimmen
  const lowVoices = Array.from({ length: NUM_LOW_VOICES }, (_, idx) => {
    const osc = audioCtx.createOscillator();
    const lp = audioCtx.createBiquadFilter();
    const gain = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    osc.type = 'sine';
    osc.frequency.value = 110 * LOW_RATIOS[idx % LOW_RATIOS.length];

    lp.type = 'lowpass';
    lp.frequency.value = 300;
    lp.Q.value = 0.7;

    gain.gain.value = 0.0005;
    const basePan = -0.90 + (1.50 * idx) / Math.max(1, NUM_LOW_VOICES - 1);
    if (panner) panner.pan.value = basePan;

    osc.connect(lp);
    lp.connect(gain);
    if (panner) {
      gain.connect(panner);
      panner.connect(lowBus);
    } else {
      gain.connect(lowBus);
    }

    osc.start(tStart);

    return {
      idx,
      basePan,
      osc,
      lp,
      gain,
      panner,
      phase: rand01() * TWO_PI,
      rate: 0.032 + idx * 0.009,
      ratioIdx: idx % LOW_RATIOS.length,
    };
  });

  // 5 Mitten-Stimmen
  const midVoices = Array.from({ length: NUM_MID_VOICES }, (_, idx) => {
    const osc = audioCtx.createOscillator();
    const bp = audioCtx.createBiquadFilter();
    const gain = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    osc.type = idx % 2 === 0 ? 'triangle' : 'sine';
    osc.frequency.value = 220 * MID_RATIOS[idx % MID_RATIOS.length];

    bp.type = 'bandpass';
    bp.frequency.value = 480 + idx * 110;
    bp.Q.value = 1.3;

    gain.gain.value = 0.0005;
    const basePan = -0.82 + (1.64 * idx) / Math.max(1, NUM_MID_VOICES - 1);
    if (panner) panner.pan.value = basePan;

    osc.connect(bp);
    bp.connect(gain);
    if (panner) {
      gain.connect(panner);
      panner.connect(midBus);
    } else {
      gain.connect(midBus);
    }

    osc.start(tStart);

    return {
      idx,
      basePan,
      osc,
      bp,
      gain,
      panner,
      phase: rand01() * TWO_PI,
      rate: 0.05 + idx * 0.015,
      ratioIdx: idx % MID_RATIOS.length,
    };
  });

  // 8 Blätterrauschen-Stimmen mit Pausen zwischen den Windböen
  const leafBuf = createLeafNoiseBuffer(audioCtx, 4.0);
  const leafVoices = Array.from({ length: NUM_LEAF_VOICES }, (_, idx) => {
    const src = audioCtx.createBufferSource();
    src.buffer = leafBuf;
    src.loop = true;
    src.loopStart = rand01() * 2.0;
    src.loopEnd = src.loopStart + 1.8;

    const hp = audioCtx.createBiquadFilter();
    hp.type = 'highpass';
    hp.frequency.value = 1100 + idx * 280;
    hp.Q.value = 0.7;

    const bp = audioCtx.createBiquadFilter();
    bp.type = 'bandpass';
    bp.frequency.value = 2200 + idx * 580;
    bp.Q.value = 1.3;

    const gain = audioCtx.createGain();
    gain.gain.value = 0.0002;

    const panner = hasStereo ? audioCtx.createStereoPanner() : null;
    const basePan = -0.94 + (1.88 * idx) / Math.max(1, NUM_LEAF_VOICES - 1);
    if (panner) panner.pan.value = basePan;

    src.connect(hp);
    hp.connect(bp);
    bp.connect(gain);

    if (panner) {
      gain.connect(panner);
      panner.connect(leafBus);
    } else {
      gain.connect(leafBus);
    }

    src.start(tStart);

    return {
      idx,
      basePan,
      src,
      hp,
      bp,
      gain,
      panner,
      phase: rand01() * TWO_PI,
      rate: 0.16 + idx * 0.055,
    };
  });

  // 6 Holz- & Ast-Stimmen
  const woodSlots = Array.from({ length: NUM_WOOD_VOICES }, (_, idx) => ({
    idx,
    pan: -0.90 + (1.76 * idx) / Math.max(1, NUM_WOOD_VOICES - 1),
    timerSec: 0.35 + idx * 0.75,
  }));

  // 6 Knospen-/Wuchs-Impulse
  const budSlots = Array.from({ length: NUM_BUD_VOICES }, (_, idx) => ({
    idx,
    pan: -0.90 + (1.60 * idx) / Math.max(1, NUM_BUD_VOICES - 1),
    timerSec: 0.5 + idx * 0.95,
    ratioIdx: idx % BUD_RATIOS.length,
  }));

  function triggerWoodEvent(tNow, panPos, woodAmt, warmthAmt) {
    if (!Number.isFinite(tNow)) return;
    const modeRoll = rand01();
    const osc = audioCtx.createOscillator();
    const bp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    let dur = 0.04;
    let peak = clamp((0.08 + 0.18 * woodAmt) * lerp(0.85, 1.25, warmthAmt), 0.03, 0.28);

    if (modeRoll < 0.35) {
      const f0 = 380 + rand01() * 780;
      osc.type = 'triangle';
      osc.frequency.setValueAtTime(f0, tNow);
      osc.frequency.exponentialRampToValueAtTime(Math.max(170, f0 * 0.52), tNow + 0.028);
      bp.type = 'bandpass';
      bp.frequency.setValueAtTime(clamp(f0 * lerp(0.9, 1.5, warmthAmt), 240, 3800), tNow);
      bp.Q.setValueAtTime(2.2, tNow);
      dur = 0.035;
    } else if (modeRoll < 0.68) {
      const f0 = 540 + rand01() * 980;
      osc.type = 'sawtooth';
      osc.frequency.setValueAtTime(f0, tNow);
      osc.frequency.linearRampToValueAtTime(f0 * 0.72, tNow + 0.022);
      osc.frequency.linearRampToValueAtTime(f0 * 1.12, tNow + 0.055);
      bp.type = 'bandpass';
      bp.frequency.setValueAtTime(clamp(f0 * 1.15, 380, 4400), tNow);
      bp.Q.setValueAtTime(2.6, tNow);
      dur = 0.065;
      peak *= 0.88;
    } else {
      const f0 = 155 + rand01() * 210;
      osc.type = 'triangle';
      osc.frequency.setValueAtTime(f0, tNow);
      osc.frequency.linearRampToValueAtTime(f0 * (0.92 + randSigned() * 0.10), tNow + 0.14);
      bp.type = 'bandpass';
      bp.frequency.setValueAtTime(clamp(f0 * 1.5, 160, 1100), tNow);
      bp.Q.setValueAtTime(2.4, tNow);
      dur = 0.15;
      peak *= 0.92;
    }

    env.gain.setValueAtTime(0.0002, tNow);
    env.gain.linearRampToValueAtTime(peak, tNow + 0.005);
    env.gain.exponentialRampToValueAtTime(0.0002, tNow + dur);

    if (panner) {
      panner.pan.setValueAtTime(clamp(panPos + randSigned() * 0.15, -0.95, 0.95), tNow);
    }

    osc.connect(bp);
    bp.connect(env);
    if (panner) {
      env.connect(panner);
      panner.connect(woodBus);
    } else {
      env.connect(woodBus);
    }

    osc.start(tNow);
    osc.stop(tNow + dur + 0.015);
    osc.onended = () => {
      try {
        osc.disconnect();
        bp.disconnect();
        env.disconnect();
        if (panner) panner.disconnect();
      } catch (_) {}
    };
  }

  function triggerBudNote(tNow, panPos, baseHz, ratioIdx, growthAmt, warmthAmt) {
    if (!Number.isFinite(tNow)) return;
    const osc = audioCtx.createOscillator();
    const lp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    const ratio = BUD_RATIOS[ratioIdx % BUD_RATIOS.length];
    const fNote = clamp(baseHz * ratio, 220, 2800);

    osc.type = rand01() < 0.65 ? 'sine' : 'triangle';
    osc.frequency.setValueAtTime(fNote, tNow);

    lp.type = 'lowpass';
    lp.frequency.setValueAtTime(clamp(fNote * lerp(1.5, 3.6, warmthAmt), 380, 6200), tNow);
    lp.Q.setValueAtTime(0.9, tNow);

    const dur = lerp(0.35, 1.15, rand01());
    const peak = clamp((0.05 + 0.13 * growthAmt) * lerp(0.8, 1.25, warmthAmt), 0.02, 0.19);

    env.gain.setValueAtTime(0.0002, tNow);
    env.gain.linearRampToValueAtTime(peak, tNow + dur * 0.25);
    env.gain.exponentialRampToValueAtTime(0.0002, tNow + dur);

    if (panner) {
      panner.pan.setValueAtTime(clamp(panPos + randSigned() * 0.12, -0.95, 0.95), tNow);
    }

    osc.connect(lp);
    lp.connect(env);
    if (panner) {
      env.connect(panner);
      panner.connect(budBus);
    } else {
      env.connect(budBus);
    }

    osc.start(tNow);
    osc.stop(tNow + dur + 0.02);
    osc.onended = () => {
      try {
        osc.disconnect();
        lp.disconnect();
        env.disconnect();
        if (panner) panner.disconnect();
      } catch (_) {}
    };
  }

  let lastCtxTime = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
  let eventPulse = 0;
  let lastTelemetry = {
    rms: 0,
    peak: 0,
    clipCount: 0,
    bands: { low: 0.34, mid: 0.36, high: 0.30 },
    panBalance: 0,
    eventDensity: 0.35,
    updatedAt: performance.now() / 1000,
    lowVoices: NUM_LOW_VOICES,
    midVoices: NUM_MID_VOICES,
    leafVoices: NUM_LEAF_VOICES,
    woodVoices: NUM_WOOD_VOICES,
    budVoices: NUM_BUD_VOICES,
    totalVoices: NUM_LOW_VOICES + NUM_MID_VOICES + NUM_LEAF_VOICES + NUM_WOOD_VOICES + NUM_BUD_VOICES,
  };
  let lastGate = false;

  function _sampleAnalyser() {
    if (!_tapAnalyser || !_tapBuf) return;
    try {
      _tapAnalyser.getFloatTimeDomainData(_tapBuf);
      let sq = 0.0, pk = 0.0;
      for (let i = 0; i < _tapBuf.length; i++) {
        const v = _tapBuf[i] || 0;
        if (Number.isFinite(v)) {
          sq += v * v;
          const a = Math.abs(v);
          if (a > pk) pk = a;
        }
      }
      analysisRms = Math.min(1, Math.max(0, Math.sqrt(sq / _tapBuf.length)));
      analysisPeak = Math.min(1, Math.max(pk, analysisPeak * 0.92));
    } catch (_) {}
  }

  return {
    update(payload = {}) {
      const params = payload.params || payload;
      if (audioCtx && audioCtx.state === 'suspended' && typeof audioCtx.resume === 'function') {
        audioCtx.resume().catch(() => {});
      }

      const tNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
      const dt = clamp(tNow - lastCtxTime, 0.004, 0.20);
      lastCtxTime = tNow;

      const cv0 = Number.isFinite(payload.cv0) ? payload.cv0 : 0;
      const cv1 = Number.isFinite(payload.cv1) ? payload.cv1 : 0;
      const cv2 = Number.isFinite(payload.cv2) ? payload.cv2 : 0;
      const cv3 = Number.isFinite(payload.cv3) ? payload.cv3 : 0;
      const modAmt = Number.isFinite(payload.modAmt) ? payload.modAmt : 0.5;

      const brain = extractBrainInfluence(params);
      const cvin = extractCvinSignal(payload, params);

      const shaped = shapeCv({
        now: tNow,
        cv0: cv0 * 0.16 + cvin.value * 0.08,
        cv1: cv1 * 0.16 + (brain.energy - 0.5) * 0.06,
        cv2: cv2 * 0.16 + (brain.tension - 0.5) * 0.06,
        cv3: cv3 * 0.16 + (brain.novelty - 0.5) * 0.06,
        modAmt: clamp(modAmt * 0.38 + cvin.mag * 0.04, 0.05, 0.65),
      });

      const rootHzVal = numParam(params, ['ROOT_HZ', 'root_hz', 'rootHz', 'ROOT', 'root'], 40, 440, 196);
      const seedVal = numParam(params, ['SEED', 'seed'], 0, 9999, 1);
      const seedShift = ((Math.abs(Math.floor(seedVal)) % 17) - 8) * 0.015;
      const baseHz = clamp(
        numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 140, 320, rootHzVal > 140 && rootHzVal < 320 ? rootHzVal : (140 + (rootHzVal % 180))),
        140,
        320
      );

      const slowR = normParam(params, ['SLOW_RHYTH', 'slow_rhyth'], 0.5);
      const fastR = normParam(params, ['FAST_RHYTH', 'fast_rhyth'], 0.5);
      const clkStep = normParam(params, ['CLK_STEP', 'clk_step'], 0.5);
      const pulseRate = clamp(
        normParam(params, ['PULSE_RT', 'pulse_rt', 'pace', 'PACE'], 0.25 + 0.35 * slowR + 0.35 * fastR)
          + 0.10 * (clkStep - 0.5)
          + 0.08 * (shaped.n1 - 0.5),
        0.05,
        1.0
      );

      const floraVar = normParam(params, ['FLORA_VAR', 'flora_var'], 0.5);
      const mycelCpl = normParam(params, ['MYCEL_CPL', 'mycel_cpl'], 0.5);
      const sapFlow = normParam(params, ['SAP_FLOW', 'sap_flow'], 0.5);
      const growth = clamp(
        normParam(params, ['GROWTH', 'growth', 'CELL_FUSE', 'cell_fuse'], 0.25 + 0.30 * floraVar + 0.25 * mycelCpl + 0.20 * sapFlow)
          + seedShift
          + 0.08 * (shaped.n2 - 0.5),
        0.05,
        1.0
      );

      const spores = normParam(params, ['SPORES', 'spores'], 0.5);
      const sporeRm = normParam(params, ['SPORE_RM', 'spore_rm'], 0.5);
      const sporeBr = normParam(params, ['SPORE_BR', 'spore_br'], 0.5);
      const leafRustle = clamp(
        normParam(params, ['LEAF_RUSTLE', 'leaf_rustle', 'FLUID_FLOW', 'fluid_flow'], 0.20 + 0.35 * spores + 0.25 * sporeRm + 0.20 * sporeBr)
          + 0.06 * (shaped.n0 - 0.5),
        0.0,
        1.0
      );

      const creakSoft = normParam(params, ['CREAK_SOFT', 'creak_soft'], 0.5);
      const toxicity = normParam(params, ['TOXICITY', 'toxicity'], 0.3);
      const fmDepth = normParam(params, ['FM_DEPTH', 'fm_depth'], 0.4);
      const woodCrack = clamp(
        normParam(params, ['WOOD_CRACK', 'wood_crack', 'DRIFT_MIX', 'drift_mix'], 0.25 + 0.35 * creakSoft + 0.20 * toxicity + 0.20 * fmDepth)
          + 0.08 * (shaped.n3 - 0.5),
        0.0,
        1.0
      );

      const orbit3d = normParam(params, ['ORBIT_3D', 'orbit_3d'], 0.5);
      const space3d = clamp(
        normParam(params, ['SPACE_3D', 'space_3d', 'SPACE', 'space'], 0.45 + 0.45 * orbit3d),
        0.0,
        1.0
      );

      const breath = normParam(params, ['BREATH', 'breath'], 0.5);
      const canopyLp = normParam(params, ['CANOPY_LP', 'canopy_lp'], 0.6);
      const warmth = clamp(
        normParam(params, ['WARMTH', 'warmth', 'CHAMBER_LP', 'chamber_lp'], 0.25 + 0.35 * canopyLp + 0.25 * breath),
        0.1,
        1.0
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.96),
        0.0,
        1.0
      );
      const level = clamp(
        normParam(params, ['LEVEL', 'level'], 0.78),
        0.0,
        1.0
      );
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        pulseRate,
        growth,
        leafRustle,
        woodCrack,
        space3d,
        warmth,
        stereoW,
        level,
      });

      const sRate = smoother.stepSample('pulseRate', dt, 0.20);
      const sGrowth = smoother.stepSample('growth', dt, 0.22);
      const sLeaf = smoother.stepSample('leafRustle', dt, 0.20);
      const sWood = smoother.stepSample('woodCrack', dt, 0.20);
      const sSpace = smoother.stepSample('space3d', dt, 0.24);
      const sWarm = smoother.stepSample('warmth', dt, 0.20);
      const sStereo = smoother.stepSample('stereoW', dt, 0.18);
      const sLevel = smoother.stepSample('level', dt, 0.08);

      topLp.frequency.setTargetAtTime(lerp(3600, 8600, sWarm), tNow, 0.25);

      const dBase = lerp(0.18, 0.50, sSpace);
      delayL.delayTime.setTargetAtTime(dBase, tNow, 0.28);
      delayR.delayTime.setTargetAtTime(dBase * 1.48, tNow, 0.28);
      delayFarL.delayTime.setTargetAtTime(dBase * 2.15, tNow, 0.32);
      delayFarR.delayTime.setTargetAtTime(dBase * 2.75, tNow, 0.32);

      const fbAmt = clamp(0.06 + 0.11 * sSpace, 0.04, 0.17);
      fbL.gain.setTargetAtTime(fbAmt, tNow, 0.28);
      fbR.gain.setTargetAtTime(fbAmt, tNow, 0.28);

      dryGain.gain.setTargetAtTime(lerp(1.0, 0.88, sSpace), tNow, 0.20);
      wetGain.gain.setTargetAtTime(lerp(0.10, 0.42, sSpace), tNow, 0.25);

      // Kräftigerer Ausgangspegel für den Mixer (ca. -12 bis -18 dB statt -32 dB)
      const targetMaster = sLevel <= 0.005 ? 0.0001 : clamp(sLevel * 2.6, 0.002, 2.8);
      masterGain.gain.setTargetAtTime(targetMaster, tNow, 0.08);

      // 1) 4 tiefe Saftstrom- / Wurzel-Stimmen
      for (const lv of lowVoices) {
        lv.phase = wrapTwoPi(lv.phase + dt * lv.rate * lerp(0.55, 1.5, sRate));
        const swell = Math.pow(0.5 - 0.5 * Math.cos(lv.phase), 2.0);
        if (swell < 0.01 && rand01() < dt * 0.2) {
          lv.ratioIdx = (lv.ratioIdx + 1) % LOW_RATIOS.length;
        }
        const fLow = clamp(baseHz * 0.5 * LOW_RATIOS[lv.ratioIdx], 70, 220);
        lv.osc.frequency.setTargetAtTime(fLow, tNow, 0.12);
        lv.lp.frequency.setTargetAtTime(clamp(fLow * lerp(1.6, 2.8, sWarm), 130, 520), tNow, 0.22);

        const lAmp = clamp(swell * 0.13 * sGrowth, 0.0005, 0.16);
        lv.gain.gain.setTargetAtTime(lAmp, tNow, 0.18);
        if (lv.panner) {
          lv.panner.pan.setTargetAtTime(clamp(lv.basePan * sStereo, -0.90, 0.85), tNow, 0.22);
        }
      }

      // 2) 5 Mitten-Stimmen
      for (const mv of midVoices) {
        mv.phase = wrapTwoPi(mv.phase + dt * mv.rate * lerp(0.6, 1.7, sRate));
        const rawWave = 0.5 + 0.5 * Math.sin(mv.phase);
        const mSwell = rawWave > 0.35 ? Math.pow((rawWave - 0.35) / 0.65, 1.7) : 0.0;
        if (mSwell < 0.01 && rand01() < dt * 0.3) {
          mv.ratioIdx = (mv.ratioIdx + 1 + Math.floor(rand01() * 2)) % MID_RATIOS.length;
        }
        const fMid = clamp(baseHz * MID_RATIOS[mv.ratioIdx], 180, 920);
        mv.osc.frequency.setTargetAtTime(fMid, tNow, 0.08);
        mv.bp.frequency.setTargetAtTime(clamp(fMid * lerp(1.1, 1.8, sWarm), 220, 1500), tNow, 0.18);

        const mAmp = mSwell <= 0.002 ? 0.0005 : clamp(mSwell * 0.12 * lerp(0.5, 1.2, sGrowth), 0.0005, 0.14);
        mv.gain.gain.setTargetAtTime(mAmp, tNow, 0.14);
        if (mv.panner) {
          mv.panner.pan.setTargetAtTime(clamp(mv.basePan * sStereo, -0.92, 0.92), tNow, 0.20);
        }
      }

      // 3) Kurze, unterbrochene Blätter-Windböen
      for (const lf of leafVoices) {
        const speed = lerp(0.55, 2.1, sRate);
        lf.phase = wrapTwoPi(lf.phase + dt * lf.rate * speed);
        const rawWave = 0.5 + 0.5 * Math.sin(lf.phase);
        const burst = rawWave > 0.52 ? Math.pow((rawWave - 0.52) / 0.48, 1.8) : 0.0;

        lf.hp.frequency.setTargetAtTime(clamp(1050 + lf.idx * 260 + burst * 650, 750, 3600), tNow, 0.15);
        lf.bp.frequency.setTargetAtTime(clamp(2000 + lf.idx * 560 + burst * 1600 * sLeaf, 1200, 7200), tNow, 0.15);

        const amp = (sLeaf <= 0.01 || burst <= 0.001)
          ? 0.0002
          : clamp(burst * 0.14 * sLeaf, 0.0005, 0.16);
        lf.gain.gain.setTargetAtTime(amp, tNow, 0.09);

        if (lf.panner) {
          lf.panner.pan.setTargetAtTime(clamp(lf.basePan * sStereo, -0.95, 0.95), tNow, 0.18);
        }
      }

      // 4) Holz- & Ast-Knacken / Knicken / Knarzen
      const gateRising = cvin.gate && !lastGate;
      lastGate = cvin.gate;

      for (const ws of woodSlots) {
        ws.timerSec -= dt;
        if (ws.timerSec <= 0 || gateRising) {
          if (sWood > 0.02 || gateRising) {
            triggerWoodEvent(tNow, ws.pan * sStereo, sWood, sWarm);
          }
          const avgSec = lerp(2.8, 0.45, clamp(sWood * 0.7 + sRate * 0.3, 0, 1));
          ws.timerSec = Math.max(0.20, avgSec * (0.45 + rand01() * 1.05));
        }
      }

      // 5) Zarte, polyphone Knospen-/Wuchs-Impulse
      for (const bs of budSlots) {
        bs.timerSec -= dt;
        if (bs.timerSec <= 0) {
          if (sGrowth > 0.03) {
            bs.ratioIdx = (bs.ratioIdx + 1 + Math.floor(rand01() * 3)) % BUD_RATIOS.length;
            triggerBudNote(tNow, bs.pan * sStereo, baseHz, bs.ratioIdx, sGrowth, sWarm);
          eventPulse = Math.min(1, eventPulse + 0.25);
          }
          const avgBudSec = lerp(2.6, 0.55, clamp(sGrowth * 0.65 + sRate * 0.35, 0, 1));
          bs.timerSec = Math.max(0.25, avgBudSec * (0.5 + rand01() * 1.1));
        }
      }

      eventPulse = Math.max(0, eventPulse - dt * 1.1);
      const lowEnergy = clamp(safe(lowBus.gain && lowBus.gain.value, 1.15) * (0.12 + 0.14 * sGrowth), 0, 1);
      const midEnergy = clamp(safe(midBus.gain && midBus.gain.value, 1.20) * (0.11 + 0.15 * sGrowth + 0.08 * eventPulse), 0, 1);
      const highEnergy = clamp(
        safe(leafBus.gain && leafBus.gain.value, 0.65) * (0.06 + 0.16 * sLeaf) +
        safe(woodBus.gain && woodBus.gain.value, 1.35) * (0.05 + 0.24 * eventPulse * sWood),
        0,
        1
      );
      const bandSum = Math.max(1e-6, lowEnergy + midEnergy + highEnergy);
      const bands = {
        low: Number((lowEnergy / bandSum).toFixed(3)),
        mid: Number((midEnergy / bandSum).toFixed(3)),
        high: Number((highEnergy / bandSum).toFixed(3)),
      };
      const rawLevel = clamp(
        (0.22 + 0.28 * sGrowth + 0.14 * sLeaf + 0.26 * eventPulse) * clamp(sLevel, 0.1, 1.25),
        0.02,
        0.95
      );
      const rms = Number((rawLevel * 0.72).toFixed(4));
      const peak = Number(clamp(rawLevel * (1.18 + 0.22 * eventPulse), rms, 0.99).toFixed(4));
      const panBalance = Number(clamp(safe(shaped && shaped.pan, 0) * 0.6 + 0.15 * Math.sin(tNow * 0.35), -1, 1).toFixed(3));
      const eventDensity = Number(clamp(0.18 + 0.55 * sRate + 0.35 * eventPulse, 0, 1).toFixed(3));

      lastTelemetry = {
        rms,
        peak,
        clipCount: 0,
        bands,
        panBalance,
        eventDensity,
        updatedAt: performance.now() / 1000,
        lowVoices: NUM_LOW_VOICES,
        midVoices: NUM_MID_VOICES,
        leafVoices: NUM_LEAF_VOICES,
        woodVoices: NUM_WOOD_VOICES,
        budVoices: NUM_BUD_VOICES,
        totalVoices: NUM_LOW_VOICES + NUM_MID_VOICES + NUM_LEAF_VOICES + NUM_WOOD_VOICES + NUM_BUD_VOICES,
      };
      return { telemetry: lastTelemetry };
          _sampleAnalyser();
    },

    getTelemetry() {
      return {
        engine: 'botanica',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey, payload = {}) {
      const params = payload.params || {};
      if (audioCtx && audioCtx.state === 'suspended' && typeof audioCtx.resume === 'function') {
        audioCtx.resume().catch(() => {});
      }
      const tNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
      const wAmt = normParam(params, ['WOOD_CRACK', 'wood_crack', 'DRIFT_MIX'], 0.6);
      const warm = normParam(params, ['WARMTH', 'warmth'], 0.66);
      const stW = normParam(params, ['STEREO_W', 'stereo_w'], 0.96);

      if (actionKey === 'CELL_STIR' || actionKey === 'SYNC_TRG' || actionKey === 'CHIRP_NOW' || !actionKey) {
        const slot = woodSlots[Math.floor(rand01() * woodSlots.length)] || woodSlots[0];
        triggerWoodEvent(tNow, slot.pan * stW, clamp(wAmt + 0.25, 0.2, 1.0), warm);
        eventPulse = Math.min(1, eventPulse + 0.45);
      }
    },

    onGate(payload = {}) {
      this.onAction('CELL_STIR', payload);
    },

    getTelemetry() {
      return lastTelemetry;
    },

    destroy() {
      try { if (_tapAnalyser) _tapAnalyser.disconnect(); } catch (_) {}
      for (const lv of lowVoices) {
        try { lv.osc.stop(); } catch (_) {}
        for (const n of [lv.osc, lv.lp, lv.gain, lv.panner]) {
          if (n) { try { n.disconnect(); } catch (_) {} }
        }
      }
      for (const mv of midVoices) {
        try { mv.osc.stop(); } catch (_) {}
        for (const n of [mv.osc, mv.bp, mv.gain, mv.panner]) {
          if (n) { try { n.disconnect(); } catch (_) {} }
        }
      }
      for (const lf of leafVoices) {
        try { lf.src.stop(); } catch (_) {}
        for (const n of [lf.src, lf.hp, lf.bp, lf.gain, lf.panner]) {
          if (n) { try { n.disconnect(); } catch (_) {} }
        }
      }
      for (const n of [
        lowBus, midBus, leafBus, woodBus, budBus, subGuardHp, topLp,
        delayL, delayR, delayFarL, delayFarR, fbL, fbR, echoLpL, echoLpR,
        dryGain, wetGain, masterGain,
      ]) {
        if (n) { try { n.disconnect(); } catch (_) {} }
      }
    },
  };
}
