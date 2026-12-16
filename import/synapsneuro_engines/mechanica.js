import { createCvShaper, createParamSmoother } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const NUM_TICK_SLOTS = 6;
const NUM_METAL_SLOTS = 5;
const NUM_SPRING_SLOTS = 4;
const NUM_PULSE_VOICES = 3;

const TICK_RATIOS = [1.0, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0];
const METAL_RATIOS = [1.25, 1.5, 2.0, 2.6667, 3.0, 3.75, 4.5];
const PULSE_RATIOS = [1.0, 1.5, 2.0, 2.5];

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

export function createEngine({ audioCtx, out }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let _tapAnalyser = null;
  let _tapBuf = null;
  let lastCvinGate = false;
  let lastGateHigh = false;
  const hasStereo = typeof audioCtx.createStereoPanner === 'function';
  const shapeCv = createCvShaper({ slewSec: 2.5, depth: 0.12, maxLfoHz: 0.08 });

  const smoother = createParamSmoother(
    {
      tempo: 0.48,
      mechanics: 0.64,
      percussion: 0.62,
      space3d: 0.76,
      warmth: 0.65,
      stereoW: 0.96,
      level: 0.80,
    },
    0.20
  );

  // Hochpass über tiefem Brummbereich (~170 Hz), damit kein dumpfes Brummen entsteht
  const mechHp = audioCtx.createBiquadFilter();
  mechHp.type = 'highpass';
  mechHp.frequency.value = 170;
  mechHp.Q.value = 0.75;

  const topLp = audioCtx.createBiquadFilter();
  topLp.type = 'lowpass';
  topLp.frequency.value = 8200;
  topLp.Q.value = 0.65;

  const pulseBus = audioCtx.createGain();
  pulseBus.gain.value = 0.75;

  const tickBus = audioCtx.createGain();
  tickBus.gain.value = 1.25;

  const metalBus = audioCtx.createGain();
  metalBus.gain.value = 1.25;

  const springBus = audioCtx.createGain();
  springBus.gain.value = 1.15;

  // 3D-Raum-Delays
  const delayL = audioCtx.createDelay(2.5);
  const delayR = audioCtx.createDelay(2.5);
  const delayFarL = audioCtx.createDelay(2.5);
  const delayFarR = audioCtx.createDelay(2.5);

  delayL.delayTime.value = 0.21;
  delayR.delayTime.value = 0.39;
  delayFarL.delayTime.value = 0.63;
  delayFarR.delayTime.value = 0.87;

  const fbL = audioCtx.createGain();
  const fbR = audioCtx.createGain();
  fbL.gain.value = 0.10;
  fbR.gain.value = 0.11;

  const echoLpL = audioCtx.createBiquadFilter();
  const echoLpR = audioCtx.createBiquadFilter();
  echoLpL.type = 'lowpass';
  echoLpR.type = 'lowpass';
  echoLpL.frequency.value = 3600;
  echoLpR.frequency.value = 3200;

  const dryGain = audioCtx.createGain();
  dryGain.gain.value = 0.96;

  const wetGain = audioCtx.createGain();
  wetGain.gain.value = 0.34;

  const softClipper = audioCtx.createWaveShaper();
  const scSamples = new Float32Array(1024);
  for (let i = 0; i < scSamples.length; i++) {
    const x = (i / (scSamples.length - 1)) * 2 - 1;
    const lim = 0.90;
    const k = lim * 0.72;
    const a = Math.abs(x);
    if (a <= k) {
      scSamples[i] = x;
    } else {
      const sign = x >= 0 ? 1 : -1;
      const over = a - k;
      const span = lim - k;
      scSamples[i] = sign * (k + span * (over / (over + span)));
    }
  }
  softClipper.curve = scSamples;
  softClipper.oversample = '2x';

  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 1.65;

  pulseBus.connect(mechHp);
  tickBus.connect(mechHp);
  metalBus.connect(mechHp);
  springBus.connect(mechHp);
  mechHp.connect(topLp);

  topLp.connect(dryGain);
  dryGain.connect(softClipper);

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
    wetGain.connect(softClipper);
  } else {
    topLp.connect(delayL);
    delayL.connect(echoLpL);
    echoLpL.connect(fbL);
    fbL.connect(delayL);
    echoLpL.connect(wetGain);
    wetGain.connect(masterGain);
  }

  softClipper.connect(masterGain);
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

  // Sanfte, schwellende Mitten-Pulse (über 170 Hz, mit echten Pausen – kein Dauer-Brummen)
  const pulseVoices = Array.from({ length: NUM_PULSE_VOICES }, (_, idx) => {
    const osc = audioCtx.createOscillator();
    const bp = audioCtx.createBiquadFilter();
    const gain = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    osc.type = 'triangle';
    osc.frequency.value = 220 * PULSE_RATIOS[idx % PULSE_RATIOS.length];

    bp.type = 'bandpass';
    bp.frequency.value = 520 + idx * 240;
    bp.Q.value = 1.6;

    gain.gain.value = 0.0005;
    const basePan = -0.82 + (1.64 * idx) / Math.max(1, NUM_PULSE_VOICES - 1);
    if (panner) panner.pan.value = basePan;

    osc.connect(bp);
    bp.connect(gain);
    if (panner) {
      gain.connect(panner);
      panner.connect(pulseBus);
    } else {
      gain.connect(pulseBus);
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
      rate: 0.08 + idx * 0.03,
      ratioIdx: idx % PULSE_RATIOS.length,
    };
  });

  const tickSlots = Array.from({ length: NUM_TICK_SLOTS }, (_, idx) => ({
    idx,
    pan: -0.90 + (1.80 * idx) / Math.max(1, NUM_TICK_SLOTS - 1),
    timerSec: 0.15 + idx * 0.35,
    ratioIdx: idx % TICK_RATIOS.length,
    burstLeft: 0,
    burstGap: 0.10,
  }));

  const metalSlots = Array.from({ length: NUM_METAL_SLOTS }, (_, idx) => ({
    idx,
    pan: -0.84 + (1.68 * idx) / Math.max(1, NUM_METAL_SLOTS - 1),
    timerSec: 0.45 + idx * 0.75,
    ratioIdx: idx % METAL_RATIOS.length,
  }));

  const springSlots = Array.from({ length: NUM_SPRING_SLOTS }, (_, idx) => ({
    idx,
    pan: -0.90 + (1.56 * idx) / Math.max(1, NUM_SPRING_SLOTS - 1),
    timerSec: 0.75 + idx * 0.95,
    modeIdx: idx % 3,
  }));

  function triggerTickEvent(tNow, panPos, baseHz, ratioIdx, percAmt, warmthAmt, isAccent = false) {
    if (!Number.isFinite(tNow)) return;
    const osc = audioCtx.createOscillator();
    const bp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    const ratio = TICK_RATIOS[ratioIdx % TICK_RATIOS.length];
    const fStart = clamp(baseHz * ratio * (isAccent ? 1.25 : 1.0), 440, 4600);
    const fEnd = clamp(fStart * 0.68, 240, 3200);
    const dur = isAccent ? 0.042 : 0.026;
    const peak = clamp((isAccent ? 0.17 : 0.11) * (0.5 + 0.85 * percAmt) * lerp(0.85, 1.2, warmthAmt), 0.03, 0.25);

    osc.type = 'triangle';
    osc.frequency.setValueAtTime(fStart, tNow);
    osc.frequency.exponentialRampToValueAtTime(fEnd, tNow + dur);

    bp.type = 'bandpass';
    bp.frequency.setValueAtTime(clamp(fStart * lerp(1.0, 1.3, warmthAmt), 400, 5600), tNow);
    bp.Q.setValueAtTime(2.6, tNow);

    env.gain.setValueAtTime(0.0001, tNow);
    env.gain.linearRampToValueAtTime(peak, tNow + 0.0025);
    env.gain.exponentialRampToValueAtTime(0.0001, tNow + dur);

    if (panner) {
      panner.pan.setValueAtTime(clamp(panPos + randSigned() * 0.14, -0.96, 0.96), tNow);
    }

    osc.connect(bp);
    bp.connect(env);
    if (panner) {
      env.connect(panner);
      panner.connect(tickBus);
    } else {
      env.connect(tickBus);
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

  function triggerMetalEvent(tNow, panPos, baseHz, ratioIdx, mechAmt, warmthAmt) {
    if (!Number.isFinite(tNow)) return;
    const osc1 = audioCtx.createOscillator();
    const osc2 = audioCtx.createOscillator();
    const mix2 = audioCtx.createGain();
    const bp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    const ratio = METAL_RATIOS[ratioIdx % METAL_RATIOS.length];
    const f1 = clamp(baseHz * ratio, 280, 2600);
    const f2 = clamp(f1 * (1.414 + randSigned() * 0.03), 380, 4200);
    const dur = lerp(0.16, 0.36, rand01());
    const peak = clamp((0.08 + 0.15 * mechAmt) * lerp(0.85, 1.18, warmthAmt), 0.03, 0.22);

    osc1.type = 'sine';
    osc2.type = 'sine';
    osc1.frequency.setValueAtTime(f1, tNow);
    osc1.frequency.exponentialRampToValueAtTime(f1 * 0.96, tNow + dur);
    osc2.frequency.setValueAtTime(f2, tNow);
    osc2.frequency.exponentialRampToValueAtTime(f2 * 0.94, tNow + dur);

    mix2.gain.value = 0.45;

    bp.type = 'bandpass';
    bp.frequency.setValueAtTime(clamp(f1 * lerp(1.1, 1.5, warmthAmt), 340, 4200), tNow);
    bp.Q.setValueAtTime(2.1, tNow);

    env.gain.setValueAtTime(0.0001, tNow);
    env.gain.linearRampToValueAtTime(peak, tNow + 0.006);
    env.gain.exponentialRampToValueAtTime(0.0001, tNow + dur);

    if (panner) {
      panner.pan.setValueAtTime(clamp(panPos + randSigned() * 0.15, -0.96, 0.96), tNow);
    }

    osc1.connect(bp);
    osc2.connect(mix2);
    mix2.connect(bp);
    bp.connect(env);
    if (panner) {
      env.connect(panner);
      panner.connect(metalBus);
    } else {
      env.connect(metalBus);
    }

    osc1.start(tNow);
    osc2.start(tNow);
    osc1.stop(tNow + dur + 0.02);
    osc2.stop(tNow + dur + 0.02);
    osc1.onended = () => {
      try {
        osc1.disconnect();
        osc2.disconnect();
        mix2.disconnect();
        bp.disconnect();
        env.disconnect();
        if (panner) panner.disconnect();
      } catch (_) {}
    };
  }

  function triggerSpringEvent(tNow, panPos, baseHz, mechAmt, warmthAmt, modeIdx) {
    if (!Number.isFinite(tNow)) return;
    const osc = audioCtx.createOscillator();
    const bp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();
    const panner = hasStereo ? audioCtx.createStereoPanner() : null;

    const fBase = clamp(baseHz * lerp(1.2, 3.0, rand01()), 280, 2400);
    const peak = clamp((0.08 + 0.14 * mechAmt) * lerp(0.85, 1.18, warmthAmt), 0.03, 0.20);

    osc.type = modeIdx === 1 ? 'triangle' : 'sine';
    bp.type = 'bandpass';
    bp.Q.setValueAtTime(2.0, tNow);

    let dur = 0.19;
    if (modeIdx === 0) {
      osc.frequency.setValueAtTime(fBase * 0.85, tNow);
      osc.frequency.exponentialRampToValueAtTime(fBase * 1.38, tNow + 0.09);
      osc.frequency.exponentialRampToValueAtTime(fBase * 0.95, tNow + 0.18);
      bp.frequency.setValueAtTime(clamp(fBase * 1.25, 340, 3800), tNow);
      dur = 0.19;
    } else if (modeIdx === 1) {
      osc.frequency.setValueAtTime(fBase, tNow);
      osc.frequency.setValueAtTime(fBase * 1.25, tNow + 0.085);
      bp.frequency.setValueAtTime(clamp(fBase * 1.2, 340, 3800), tNow);
      dur = 0.17;
    } else {
      osc.frequency.setValueAtTime(fBase * 1.33, tNow);
      osc.frequency.setValueAtTime(fBase, tNow + 0.075);
      osc.frequency.setValueAtTime(fBase * 1.5, tNow + 0.15);
      bp.frequency.setValueAtTime(clamp(fBase * 1.3, 340, 4200), tNow);
      dur = 0.23;
    }

    env.gain.setValueAtTime(0.0001, tNow);
    env.gain.linearRampToValueAtTime(peak, tNow + 0.005);
    env.gain.exponentialRampToValueAtTime(0.0001, tNow + dur);

    if (panner) {
      panner.pan.setValueAtTime(clamp(panPos + randSigned() * 0.16, -0.96, 0.96), tNow);
    }

    osc.connect(bp);
    bp.connect(env);
    if (panner) {
      env.connect(panner);
      panner.connect(springBus);
    } else {
      env.connect(springBus);
    }

    osc.start(tNow);
    osc.stop(tNow + dur + 0.02);
    osc.onended = () => {
      try {
        osc.disconnect();
        bp.disconnect();
        env.disconnect();
        if (panner) panner.disconnect();
      } catch (_) {}
    };
  }

  let lastCtxTime = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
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
      const _p = (payload && typeof payload.params === 'object' && payload.params) || {};
      const _brain = extractBrainInfluence(payload, _p);
      const _cvin = extractCvinSignal(payload, _p);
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
        cv0: cv0 * 0.15 + cvin.value * 0.08,
        cv1: cv1 * 0.15 + (brain.energy - 0.5) * 0.06,
        cv2: cv2 * 0.15 + (brain.tension - 0.5) * 0.06,
        cv3: cv3 * 0.15 + (brain.novelty - 0.5) * 0.06,
        modAmt: clamp(modAmt * 0.36 + cvin.mag * 0.04, 0.05, 0.60),
      });

      const baseHz = clamp(
        numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 140, 320, 220),
        140,
        320
      );

      const tickBpmNorm = (numParam(params, ['TICK_BPM', 'tick_bpm', 'tickBpm'], 20, 240, 120) - 20) / 220;
      const tempo = clamp(
        normParam(params, ['TEMPO', 'tempo', 'PULSE_RT', 'pulse_rt', 'pace', 'PACE'], 0.25 + 0.65 * tickBpmNorm) + 0.08 * (shaped.n1 - 0.5),
        0.05,
        1.0
      );
      const gearNorm = (numParam(params, ['GEAR_HZ', 'gear_hz', 'gearHz'], 0.2, 40, 4.0) - 0.2) / 39.8;
      const mechanics = clamp(
        normParam(params, ['MECHANICS', 'mechanics', 'GROWTH', 'growth', 'GEAR_RATIO', 'gear_ratio'], 0.20 + 0.70 * gearNorm) + 0.08 * (shaped.n2 - 0.5),
        0.05,
        1.0
      );
      const bounceNorm = normParam(params, ['BOUNCE', 'bounce'], 0.62);
      const percussion = clamp(
        normParam(params, ['PERCUSSION', 'percussion', 'WOOD_CRACK', 'wood_crack', 'IMPULSE', 'impulse'], bounceNorm) + 0.08 * (shaped.n3 - 0.5),
        0.0,
        1.0
      );
      const space3d = clamp(
        normParam(params, ['SPACE_3D', 'space_3d', 'SPACE', 'space'], 0.76),
        0.0,
        1.0
      );
      const steamNorm = normParam(params, ['STEAM', 'steam'], 0.50);
      const warmth = clamp(
        normParam(params, ['WARMTH', 'warmth', 'CHAMBER_LP', 'chamber_lp'], 0.20 + 0.70 * steamNorm),
        0.1,
        1.0
      );
      const stereoW = clamp(
        normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.96),
        0.0,
        1.0
      );
      const level = clamp(
        normParam(params, ['LEVEL', 'level'], 0.80),
        0.0,
        1.0
      );
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({
        tempo,
        mechanics,
        percussion,
        space3d,
        warmth,
        stereoW,
        level,
      });

      const sTempo = smoother.stepSample('tempo', dt, 0.20);
      const sMech = smoother.stepSample('mechanics', dt, 0.22);
      const sPerc = smoother.stepSample('percussion', dt, 0.20);
      const sSpace = smoother.stepSample('space3d', dt, 0.24);
      const sWarm = smoother.stepSample('warmth', dt, 0.20);
      const sStereo = smoother.stepSample('stereoW', dt, 0.18);
      const sLevel = smoother.stepSample('level', dt, 0.08);

      mechHp.frequency.setTargetAtTime(lerp(165, 250, 1.0 - sWarm * 0.5), tNow, 0.20);
      topLp.frequency.setTargetAtTime(lerp(3800, 8800, sWarm), tNow, 0.25);

      const dBase = lerp(0.18, 0.48, sSpace);
      delayL.delayTime.setTargetAtTime(dBase, tNow, 0.25);
      delayR.delayTime.setTargetAtTime(dBase * 1.46, tNow, 0.25);
      delayFarL.delayTime.setTargetAtTime(dBase * 2.10, tNow, 0.30);
      delayFarR.delayTime.setTargetAtTime(dBase * 2.72, tNow, 0.30);

      const fbAmt = clamp(0.05 + 0.09 * sSpace, 0.03, 0.14);
      fbL.gain.setTargetAtTime(fbAmt, tNow, 0.25);
      fbR.gain.setTargetAtTime(fbAmt, tNow, 0.25);

      dryGain.gain.setTargetAtTime(lerp(1.0, 0.90, sSpace), tNow, 0.20);
      wetGain.gain.setTargetAtTime(lerp(0.08, 0.38, sSpace), tNow, 0.25);

      const targetMaster = sLevel <= 0.005 ? 0.0 : clamp((sLevel) <= 0.01 ? 0.0 : Math.pow(sLevel, 0.72) * 1.65, 0.0, 1.65);
      masterGain.gain.setTargetAtTime(targetMaster, tNow, 0.08);

      // Sanfte Mitten-Pulse mit Pausen (kein Dauer-Brummen)
      for (const pv of pulseVoices) {
        pv.phase = wrapTwoPi(pv.phase + dt * pv.rate * lerp(0.6, 1.7, sTempo));
        const rawWave = 0.5 + 0.5 * Math.sin(pv.phase);
        const pSwell = rawWave > 0.42 ? Math.pow((rawWave - 0.42) / 0.58, 1.6) : 0.0;
        if (pSwell < 0.01 && rand01() < dt * 0.25) {
          pv.ratioIdx = (pv.ratioIdx + 1) % PULSE_RATIOS.length;
        }
        const fPulse = clamp(baseHz * PULSE_RATIOS[pv.ratioIdx], 190, 950);
        pv.osc.frequency.setTargetAtTime(fPulse, tNow, 0.10);
        pv.bp.frequency.setTargetAtTime(clamp(fPulse * lerp(1.1, 1.6, sWarm), 240, 1650), tNow, 0.18);

        const pAmp = pSwell <= 0.002 ? 0.0005 : clamp(pSwell * 0.08 * sMech, 0.0005, 0.10);
        pv.gain.gain.setTargetAtTime(pAmp, tNow, 0.14);
        if (pv.panner) {
          pv.panner.pan.setTargetAtTime(clamp(pv.basePan * sStereo, -0.92, 0.92), tNow, 0.20);
        }
      }

      const gateRising = cvin.gate && !lastGate;
      lastGate = cvin.gate;

      for (const ts of tickSlots) {
        if (ts.burstLeft > 0) {
          ts.burstGap -= dt;
          if (ts.burstGap <= 0) {
            ts.burstLeft -= 1;
            ts.burstGap = lerp(0.075, 0.15, rand01()) * lerp(1.35, 0.65, sTempo);
            ts.ratioIdx = (ts.ratioIdx + 1) % TICK_RATIOS.length;
            triggerTickEvent(tNow, ts.pan * sStereo, baseHz, ts.ratioIdx, sPerc, sWarm, ts.burstLeft === 0);
          }
        }

        ts.timerSec -= dt;
        if (ts.timerSec <= 0 || gateRising) {
          if (sPerc > 0.02 || gateRising) {
            ts.ratioIdx = (ts.ratioIdx + 1 + Math.floor(rand01() * 2)) % TICK_RATIOS.length;
            triggerTickEvent(tNow, ts.pan * sStereo, baseHz, ts.ratioIdx, sPerc, sWarm, rand01() < 0.35);
            if (rand01() < 0.34 * sPerc) {
              ts.burstLeft = 1 + Math.floor(rand01() * 3);
              ts.burstGap = lerp(0.08, 0.15, rand01()) * lerp(1.3, 0.7, sTempo);
            }
          }
          const phrasePause = rand01() < 0.22 ? 1.6 : 1.0;
          const avgSec = lerp(2.1, 0.30, clamp(sPerc * 0.65 + sTempo * 0.35, 0, 1)) * phrasePause;
          ts.timerSec = Math.max(0.14, avgSec * (0.45 + rand01() * 1.1));
        }
      }

      for (const ms of metalSlots) {
        ms.timerSec -= dt;
        if (ms.timerSec <= 0) {
          if (sMech > 0.03) {
            ms.ratioIdx = (ms.ratioIdx + 1 + Math.floor(rand01() * 2)) % METAL_RATIOS.length;
            triggerMetalEvent(tNow, ms.pan * sStereo, baseHz, ms.ratioIdx, sMech, sWarm);
          }
          const avgMetalSec = lerp(2.8, 0.65, clamp(sMech * 0.6 + sTempo * 0.4, 0, 1));
          ms.timerSec = Math.max(0.30, avgMetalSec * (0.55 + rand01() * 1.15));
        }
      }

      for (const ss of springSlots) {
        ss.timerSec -= dt;
        if (ss.timerSec <= 0) {
          if (sMech > 0.03) {
            ss.modeIdx = (ss.modeIdx + 1) % 3;
            triggerSpringEvent(tNow, ss.pan * sStereo, baseHz, sMech, sWarm, ss.modeIdx);
          }
          const avgSpringSec = lerp(3.2, 0.80, clamp(sMech * 0.55 + sTempo * 0.45, 0, 1));
          ss.timerSec = Math.max(0.40, avgSpringSec * (0.55 + rand01() * 1.15));
        }
      }
          _sampleAnalyser();
    },

    onAction(actionKey, payload = {}) {
      const params = payload.params || {};
      if (audioCtx && audioCtx.state === 'suspended' && typeof audioCtx.resume === 'function') {
        audioCtx.resume().catch(() => {});
      }
      const tNow = Number.isFinite(audioCtx.currentTime) ? audioCtx.currentTime : 0;
      const baseHz = clamp(numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 140, 320, 220), 140, 320);
      const percAmt = normParam(params, ['PERCUSSION', 'percussion', 'WOOD_CRACK'], 0.62);
      const mechAmt = normParam(params, ['MECHANICS', 'mechanics', 'GROWTH'], 0.64);
      const warm = normParam(params, ['WARMTH', 'warmth'], 0.65);
      const stW = normParam(params, ['STEREO_W', 'stereo_w'], 0.96);

      if (actionKey === 'CELL_STIR' || actionKey === 'SYNC_TRG' || actionKey === 'CHIRP_NOW' || !actionKey) {
        const tSlot = tickSlots[Math.floor(rand01() * tickSlots.length)] || tickSlots[0];
        triggerTickEvent(tNow, tSlot.pan * stW, baseHz, tSlot.ratioIdx, clamp(percAmt + 0.2, 0.2, 1.0), warm, true);
        if (rand01() < 0.5) {
          const mSlot = metalSlots[Math.floor(rand01() * metalSlots.length)] || metalSlots[0];
          triggerMetalEvent(tNow + 0.07, mSlot.pan * stW, baseHz, mSlot.ratioIdx, mechAmt, warm);
        }
      }
    },

    onGate(payload = {}) {
      this.onAction('CELL_STIR', payload);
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

    destroy() {
      try { if (_tapAnalyser) _tapAnalyser.disconnect(); } catch (_) {}
      for (const pv of pulseVoices) {
        try { pv.osc.stop(); } catch (_) {}
        for (const n of [pv.osc, pv.bp, pv.gain, pv.panner]) {
          if (n) { try { n.disconnect(); } catch (_) {} }
        }
      }
      for (const n of [
        pulseBus, tickBus, metalBus, springBus, mechHp, topLp,
        delayL, delayR, delayFarL, delayFarR, fbL, fbR, echoLpL, echoLpR,
        dryGain, wetGain, masterGain,
      ]) {
        if (n) { try { n.disconnect(); } catch (_) {} }
      }
    },
  };
}
