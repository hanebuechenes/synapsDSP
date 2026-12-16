import { createCvShaper, createParamSmoother } from './cv_util.js';

// Biorhythm Engine – 12 gekoppelte Zellen, 4 Biorhythmus-Welten, Stereo-Chorus &
// Raum-Reflexionen, normalisierter Pegel sowie bidirektionale synapsBRAIN-Anbindung
// (Brain -> Engine über Parameter/CV/Events und Engine -> Brain über getTelemetry()).
const BIO_RATIOS = [0.50, 0.5625, 0.6667, 0.75, 0.875, 1.00, 1.125, 1.25, 1.3333, 1.50, 1.75, 2.00];
const CELL_RATES = [0.008, 0.011, 0.014, 0.018, 0.023, 0.029, 0.010, 0.015, 0.020, 0.026, 0.009, 0.017];
const BIO_WORLDS = ['circadian', 'ultradian', 'rem_drift', 'pulse_sync'];

function clamp(v, min, max) {
  if (!Number.isFinite(v)) return min;
  return v < min ? min : (v > max ? max : v);
}

function normalizeKey(k) {
  return String(k || '').toLowerCase().replace(/[^a-z0-9]/g, '');
}

function resolveParamValue(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  const expanded = [...list];
  for (const k of list) {
    const lk = String(k || '').toLowerCase();
    if (lk === 'feedback') expanded.push('FELDBACK', 'feldback');
    if (lk === 'feldback') expanded.push('FEEDBACK', 'feedback');
  }
  for (const k of expanded) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null && params[k] !== '') {
      return params[k];
    }
  }
  const normMap = {};
  for (const [pk, pv] of Object.entries(params)) {
    if (pv !== undefined && pv !== null && pv !== '') {
      normMap[normalizeKey(pk)] = pv;
    }
  }
  for (const k of expanded) {
    const nk = normalizeKey(k);
    if (nk && Object.prototype.hasOwnProperty.call(normMap, nk)) {
      return normMap[nk];
    }
  }
  return undefined;
}

function normParam(params, keys, fallbackNorm) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallbackNorm;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallbackNorm;
  return clamp(n > 1 ? n / 100 : n, 0, 1);
}

function numParam(params, keys, min, max, fallback) {
  const raw = resolveParamValue(params, keys);
  if (raw === undefined) return fallback;
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
}

function resolveWorld(params, fallbackIdx = 0) {
  const raw = resolveParamValue(params, ['WORLD', 'world', 'BIO_WORLD', 'bio_world', 'MODE', 'mode']);
  if (typeof raw === 'string') {
    const low = raw.trim().toLowerCase();
    const idx = BIO_WORLDS.indexOf(low);
    if (idx >= 0) { const _bioMuted = (typeof levelNorm === 'number' ? levelNorm : 0.5) <= 0.01; }
  return { index: idx, name: BIO_WORLDS[idx] };
  }
  if (raw !== undefined && Number.isFinite(Number(raw))) {
    const n = Number(raw);
    const idx = n <= 1 && n >= 0 && BIO_WORLDS.length > 1
      ? Math.min(BIO_WORLDS.length - 1, Math.floor(n * BIO_WORLDS.length))
      : ((Math.round(n) % BIO_WORLDS.length) + BIO_WORLDS.length) % BIO_WORLDS.length;
    return { index: idx, name: BIO_WORLDS[idx] };
  }
  const idx = ((fallbackIdx % BIO_WORLDS.length) + BIO_WORLDS.length) % BIO_WORLDS.length;
  return { index: idx, name: BIO_WORLDS[idx] };
}

function extractBrainInfluence(payload = {}, params = {}) {
  const src =
    payload.brain ||
    payload.brainState ||
    params.brain ||
    params._brain ||
    (payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    (payload.statusData && (payload.statusData.brain || payload.statusData.brain_state)) ||
    null;

  if (!src || typeof src !== 'object') {
    const rawEnergy = resolveParamValue(params, ['BRAIN_ENERGY', 'brain_energy', 'brainEnergy', 'coherence']);
    const energy = rawEnergy !== undefined ? normParam({ v: rawEnergy }, 'v', 0.5) : 0.5;
    return { active: false, energy, tension: 0.0, novelty: 0.0, stagnation: 0.0, coherence: 0.5, mode: '' };
  }

  const energy = clamp(Number(src.energy ?? src.activity ?? src.coherence ?? 0.5), 0, 1);
  const tension = clamp(Number(src.tension ?? src.saturation ?? src.stress ?? 0.0), 0, 1);
  const stagnation = clamp(Number(src.stagnation ?? 0.0), 0, 1);
  const novelty = clamp(Number(src.novelty ?? src.drift ?? stagnation), 0, 1);
  const coherence = clamp(Number(src.coherence ?? src.stability ?? 0.5), 0, 1);
  const mode = String(src.mode || '').toLowerCase();
  return { active: true, energy, tension, novelty, stagnation, coherence, mode };
}

function extractCvinSignal(payload = {}, params = {}) {
  const rawCvIn =
    payload.cvin ??
    payload.cvIn ??
    resolveParamValue(params, ['CVIN', 'cvin', 'cv_in', 'cvIn']) ??
    (payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));

  let cvInVal = 0;
  let cvInGate = false;

  if (typeof rawCvIn === 'number' && Number.isFinite(rawCvIn)) {
    cvInVal = rawCvIn;
  } else if (rawCvIn && typeof rawCvIn === 'object') {
    cvInVal = Number(rawCvIn.value ?? rawCvIn.val ?? rawCvIn.cv ?? 0) || 0;
    cvInGate = Boolean(rawCvIn.gate ?? rawCvIn.trig ?? rawCvIn.trigger ?? false);
  }

  const extraGate = Boolean(
    payload.cvinGate ??
    payload.gate ??
    resolveParamValue(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate'])
  );

  const mag = clamp(Math.abs(cvInVal) > 1 ? Math.abs(cvInVal) / 5 : Math.abs(cvInVal), 0, 1);
  return { value: cvInVal, mag, gate: cvInGate || extraGate };
}

function softClip(x, lim = 0.90) {
  if (!Number.isFinite(x)) return 0;
  const a = Math.abs(x);
  const k = lim * 0.76;
  if (a <= k) return x;
  const sign = x >= 0 ? 1 : -1;
  const over = a - k;
  const span = lim - k;
  return sign * (k + span * (over / (over + span)));
}

export function createEngine({ audioCtx, out, makeNoiseBuffer }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let lastGateHigh = false;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let _tapAnalyser = null;
  let _tapBuf = null;

  const shapeCv = createCvShaper({ slewSec: 2.2, depth: 0.22, maxLfoHz: 0.28 });

  const smoother = createParamSmoother(
    {
      rootHz: 88,
      breathRate: 0.07,
      breathAmp: 0.34,
      subAmp: 0.22,
      fluidAmp: 0.16,
      cellBusAmp: 0.38,
      chamberCut: 860,
      fluidFreq: 480,
      chorusMix: 0.24,
      masterPan: 0,
      wetMix: 0.40,
      feedback: 0.34,
      delayL: 0.25,
      delayR: 0.38,
      level: 0.80,
    },
    0.05
  );

  const hasStereo = typeof audioCtx.createStereoPanner === 'function';
  const noiseBuf = typeof makeNoiseBuffer === 'function' ? makeNoiseBuffer(audioCtx) : null;

  const bodyOscA = audioCtx.createOscillator();
  const bodyOscB = audioCtx.createOscillator();
  const subOsc = audioCtx.createOscillator();
  bodyOscA.type = 'sine';
  bodyOscB.type = 'triangle';
  subOsc.type = 'sine';
  bodyOscA.frequency.value = 88;
  bodyOscB.frequency.value = 88.9;
  subOsc.frequency.value = 44;

  const breathLfo = audioCtx.createOscillator();
  breathLfo.type = 'sine';
  breathLfo.frequency.value = 0.07;

  const breathLfoGain = audioCtx.createGain();
  breathLfoGain.gain.value = 0.15;

  const breathGain = audioCtx.createGain();
  breathGain.gain.value = 0.32;

  const subGain = audioCtx.createGain();
  subGain.gain.value = 0.22;

  let fluidSrc = null;
  let fluidFilter = null;
  let fluidLfo = null;
  let fluidLfoGain = null;
  let fluidGain = null;

  if (noiseBuf) {
    fluidSrc = audioCtx.createBufferSource();
    fluidSrc.buffer = noiseBuf;
    fluidSrc.loop = true;

    fluidFilter = audioCtx.createBiquadFilter();
    fluidFilter.type = 'bandpass';
    fluidFilter.frequency.value = 480;
    fluidFilter.Q.value = 1.7;

    fluidLfo = audioCtx.createOscillator();
    fluidLfo.type = 'sine';
    fluidLfo.frequency.value = 0.08;

    fluidLfoGain = audioCtx.createGain();
    fluidLfoGain.gain.value = 210;

    fluidGain = audioCtx.createGain();
    fluidGain.gain.value = 0.16;

    fluidLfo.connect(fluidLfoGain);
    fluidLfoGain.connect(fluidFilter.frequency);
    fluidSrc.connect(fluidFilter);
    fluidFilter.connect(fluidGain);
  }

  const NUM_CELLS = 12;
  const cells = Array.from({ length: NUM_CELLS }, (_, idx) => {
    const osc = audioCtx.createOscillator();
    osc.type = idx % 2 === 0 ? 'sine' : 'triangle';

    const filter = audioCtx.createBiquadFilter();
    filter.type = 'lowpass';
    filter.frequency.value = 580 + idx * 70;
    filter.Q.value = 1.1 + (idx % 3) * 0.35;

    const gain = audioCtx.createGain();
    gain.gain.value = 0.0005;

    const panner = hasStereo ? audioCtx.createStereoPanner() : null;
    const initPan = -0.90 + (1.70 * idx) / (NUM_CELLS - 1);
    if (panner) panner.pan.value = initPan;

    osc.connect(filter);
    filter.connect(gain);
    if (panner) gain.connect(panner);

    return {
      idx,
      osc,
      filter,
      gain,
      panner,
      ratio: BIO_RATIOS[idx % BIO_RATIOS.length],
      pan: initPan,
      phase: Math.random(),
      baseRate: CELL_RATES[idx % CELL_RATES.length],
      rateMod: 1.0,
      vitality: 0.45 + 0.1 * (idx % 4),
      quietStreak: 0,
    };
  });

  const cellBus = audioCtx.createGain();
  cellBus.gain.value = 0.38;
  for (const c of cells) {
    if (c.panner) c.panner.connect(cellBus);
    else c.gain.connect(cellBus);
  }

  const chamberFilter = audioCtx.createBiquadFilter();
  chamberFilter.type = 'lowpass';
  chamberFilter.frequency.value = 860;
  chamberFilter.Q.value = 1.05;

  const chorusDelay = audioCtx.createDelay(0.12);
  chorusDelay.delayTime.value = 0.022;
  const chorusLfo = audioCtx.createOscillator();
  chorusLfo.type = 'sine';
  chorusLfo.frequency.value = 0.13;
  const chorusDepth = audioCtx.createGain();
  chorusDepth.gain.value = 0.005;
  const chorusGain = audioCtx.createGain();
  chorusGain.gain.value = 0.24;

  const masterPan = hasStereo ? audioCtx.createStereoPanner() : null;
  if (masterPan) masterPan.pan.value = 0;

  const delayL = audioCtx.createDelay(1.5);
  const delayR = audioCtx.createDelay(1.5);
  delayL.delayTime.value = 0.25;
  delayR.delayTime.value = 0.38;

  const echoLpL = audioCtx.createBiquadFilter();
  const echoLpR = audioCtx.createBiquadFilter();
  echoLpL.type = 'lowpass';
  echoLpR.type = 'lowpass';
  echoLpL.frequency.value = 960;
  echoLpR.frequency.value = 860;

  const fbL = audioCtx.createGain();
  const fbR = audioCtx.createGain();
  fbL.gain.value = 0.30;
  fbR.gain.value = 0.30;

  const wetGain = audioCtx.createGain();
  wetGain.gain.value = 0.40;

  const dryGain = audioCtx.createGain();
  dryGain.gain.value = 0.90;

  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 0.95;

  breathLfo.connect(breathLfoGain);
  breathLfoGain.connect(breathGain.gain);

  bodyOscA.connect(breathGain);
  bodyOscB.connect(breathGain);
  subOsc.connect(subGain);

  const mixBus = audioCtx.createGain();
  breathGain.connect(mixBus);
  subGain.connect(mixBus);
  cellBus.connect(mixBus);
  if (fluidGain) fluidGain.connect(mixBus);

  mixBus.connect(chamberFilter);
  chamberFilter.connect(dryGain);
  chamberFilter.connect(delayL);
  chamberFilter.connect(delayR);

  chorusLfo.connect(chorusDepth);
  chorusDepth.connect(chorusDelay.delayTime);
  chamberFilter.connect(chorusDelay);
  chorusDelay.connect(chorusGain);

  delayL.connect(echoLpL);
  delayR.connect(echoLpR);
  echoLpL.connect(fbR);
  echoLpR.connect(fbL);
  fbL.connect(delayL);
  fbR.connect(delayR);

  echoLpL.connect(wetGain);
  echoLpR.connect(wetGain);

  if (masterPan) {
    dryGain.connect(masterPan);
    wetGain.connect(masterPan);
    chorusGain.connect(masterPan);
    masterPan.connect(masterGain);
  } else {
    dryGain.connect(masterGain);
    wetGain.connect(masterGain);
    chorusGain.connect(masterGain);
  }
  masterGain.connect(out);
  try {
    if (typeof audioCtx !== 'undefined' && audioCtx && typeof audioCtx.createAnalyser === 'function') {
      _tapAnalyser = audioCtx.createAnalyser();
      _tapAnalyser.fftSize = 512;
      _tapBuf = new Float32Array(_tapAnalyser.fftSize);
      masterGain.connect(_tapAnalyser);
    }
  } catch (_) {}

  const t0 = audioCtx.currentTime;
  bodyOscA.start(t0);
  bodyOscB.start(t0);
  subOsc.start(t0);
  breathLfo.start(t0);
  chorusLfo.start(t0);
  if (fluidSrc) fluidSrc.start(t0, Math.random() * 3.0);
  if (fluidLfo) fluidLfo.start(t0);
  for (const c of cells) c.osc.start(t0);

  let breathCycle = Math.random() * Math.PI * 2;
  let driftCycle = Math.random() * Math.PI * 2;
  let tideCycle = Math.random() * Math.PI * 2;
  let restCycle = Math.random() * Math.PI * 2;
  let lastNow = t0;
  let pulseIdx = 0;
  let lastCvinGate = false;
  let worldIndex = 0;
  let activeCellCount = 0;
  let lastTelemetry = {
    rms: 0.14,
    peak: 0.24,
    clipCount: 0,
    world: BIO_WORLDS[0],
    bioPhase: 0.5,
    bioActivity: 0.45,
    bioCoherence: 0.5,
  };

  function blendCellOrganic(cell, now, intensity, driftNorm, fuseNorm, rootHz, breathEnv, stereoNorm, worldName) {
    const restFloor = worldName === 'pulse_sync' ? 0.68 : (worldName === 'circadian' ? 0.38 : 0.48);
    const restGate = restFloor + (1.0 - restFloor) * (0.5 + 0.5 * Math.sin(restCycle + cell.idx * 0.7));
    if (Math.random() > (0.34 + 0.46 * intensity) * restGate) {
      cell.quietStreak = Math.min(4, cell.quietStreak + 1);
      cell.gain.gain.setTargetAtTime(0.0005, now, 0.35 + 0.25 * cell.quietStreak);
      return;
    }
    cell.quietStreak = 0;
    activeCellCount = Math.min(NUM_CELLS, activeCellCount + 1);

    if (Math.random() < 0.35 + 0.45 * driftNorm) {
      const step = Math.floor(Math.random() * 5) - 2;
      const curIdx = BIO_RATIOS.indexOf(cell.ratio);
      const nextIdx = clamp((curIdx >= 0 ? curIdx : 5) + step, 0, BIO_RATIOS.length - 1);
      cell.ratio = BIO_RATIOS[nextIdx];
    }

    const baseSpread = -0.90 + (1.70 * cell.idx) / (NUM_CELLS - 1);
    if (Math.random() < 0.30 + 0.40 * driftNorm) {
      cell.pan = clamp(baseSpread * stereoNorm + (Math.random() - 0.5) * 0.45 * stereoNorm, -0.9, 0.9);
    } else {
      cell.pan = clamp(baseSpread * stereoNorm, -0.9, 0.9);
    }

    const prevCell = cells[(cell.idx - 1 + NUM_CELLS) % NUM_CELLS];
    const nextCell = cells[(cell.idx + 1) % NUM_CELLS];
    const couplingShift = (Math.random() - 0.5) * 0.18 * (0.25 + fuseNorm);
    prevCell.rateMod = clamp(prevCell.rateMod + couplingShift, 0.55, 1.45);
    nextCell.rateMod = clamp(nextCell.rateMod - couplingShift * 0.8, 0.55, 1.45);
    if (Math.random() < 0.15 + 0.55 * fuseNorm) {
      nextCell.ratio = cell.ratio;
    }

    const freq = clamp(
      rootHz * cell.ratio * (1.0 + (Math.random() - 0.5) * 0.025 * driftNorm),
      34,
      1150
    );
    cell.osc.frequency.setTargetAtTime(freq, now, 0.18 + 0.14 * fuseNorm);
    cell.filter.frequency.setTargetAtTime(
      clamp(freq * (1.6 + 1.9 * breathEnv), 170, 2400),
      now,
      0.22
    );

    if (cell.panner) {
      cell.panner.pan.setTargetAtTime(cell.pan, now, 0.28);
    }

    const peak = clamp((0.08 + 0.20 * intensity) * (0.55 + 0.45 * breathEnv) * cell.vitality, 0.025, 0.26);
    const attackSec = 0.32 + 0.60 * (1.0 - intensity * 0.35) + Math.random() * 0.45;
    const holdAndReleaseSec = 1.40 + 2.80 * Math.random();

    const g = cell.gain.gain;
    g.cancelScheduledValues(now);
    g.setValueAtTime(Math.max(0.0005, g.value), now);
    g.linearRampToValueAtTime(peak, now + attackSec);
    g.exponentialRampToValueAtTime(0.0005, now + attackSec + holdAndReleaseSec);
  }

  function triggerBreathSwell(ctx, baseFreq, cv1, cv2, boost = 1.0) {
    const t = ctx.currentTime;
    const ratio = BIO_RATIOS[pulseIdx % BIO_RATIOS.length];
    pulseIdx += 1;

    const hzStart = clamp(baseFreq * ratio * (1.0 + 0.15 * (cv2 || 0)), 36, 720);
    const hzEnd = clamp(hzStart * (0.92 + 0.16 * Math.random()), 32, 860);

    const osc = ctx.createOscillator();
    const lp = ctx.createBiquadFilter();
    const env = ctx.createGain();

    osc.type = 'sine';
    osc.frequency.setValueAtTime(hzStart, t);
    osc.frequency.exponentialRampToValueAtTime(hzEnd, t + 1.4);

    lp.type = 'lowpass';
    lp.frequency.setValueAtTime(clamp(hzStart * 2.4, 190, 1800), t);
    lp.Q.value = 1.2;

    const dur = 1.8;
    const peak = softClip((0.08 + Math.abs(cv1 || 0) * 0.08) * boost, 0.24);

    env.gain.setValueAtTime(0.0005, t);
    env.gain.linearRampToValueAtTime(peak, t + 0.45);
    env.gain.exponentialRampToValueAtTime(0.0005, t + dur);

    osc.connect(lp);
    lp.connect(env);
    env.connect(masterGain);

    osc.start(t);
    osc.stop(t + dur + 0.05);
  }

  for (let i = 0; i < NUM_CELLS; i++) {
    blendCellOrganic(cells[i], t0 + i * 0.08, 0.48, 0.6, 0.65, 88, 0.6, 0.86, BIO_WORLDS[0]);
  }

  function buildTelemetry(levelNorm, breathEnv, tideEnv, rhythmNorm, fuseNorm) {
    const _muted = (typeof levelNorm === 'number' ? levelNorm : 0.5) <= 0.01;
    const activity = clamp(0.25 + 0.55 * rhythmNorm * (0.5 + 0.5 * tideEnv), 0, 1);
    const coherence = clamp(0.35 + 0.55 * fuseNorm * (0.5 + 0.5 * breathEnv), 0, 1);
    const rms = clamp(levelNorm * (0.14 + 0.12 * activity), 0.01, 0.45);
    const peak = clamp(rms * 1.75, 0.02, 0.85);
    lastTelemetry = {
      rms,
      peak,
      clipCount: 0,
      world: BIO_WORLDS[worldIndex] || BIO_WORLDS[0],
      bioPhase: Number(((breathCycle % (Math.PI * 2)) / (Math.PI * 2)).toFixed(3)),
      bioActivity: Number(activity.toFixed(3)),
      bioCoherence: Number(coherence.toFixed(3)),
    };
    return _muted ? { ...lastTelemetry, rms: 0, peak: 0, analysis: { rms: 0, peak: 0 } } : lastTelemetry;
  }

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
      const gate = Boolean(payload && payload.gate);
      const {
        now = audioCtx.currentTime,
        f0 = 88,
        cv0 = 0,
        cv1 = 0,
        cv2 = 0,
        cv3 = 0,
        modAmt = 0.6,
        params = {},
      } = payload;

      const dt = Math.max(0.001, Math.min(0.25, now - lastNow));
      lastNow = now;
      activeCellCount = 0;

      const world = resolveWorld(params, worldIndex);
      worldIndex = world.index;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);

      const baseFromParam = numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 36, 240, Number.isFinite(f0) ? f0 : 88);

      if (cvin.gate && !lastCvinGate) {
        triggerBreathSwell(audioCtx, baseFromParam, cv1 * 0.25 + cvin.value * 0.08, cv2 * 0.25, 0.40 + cvin.mag * 0.14);
      }
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) : 0;
      const bTe = brain.active ? (brain.tension - 0.5) : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) : 0;
      const modeBoost = brain.mode === 'chaotic' ? 0.15 : (brain.mode === 'kinetic' ? 0.08 : 0.0);

      const effCv0 = clamp(cv0 * 0.25 + cvin.value * 0.08 + bEn * 0.08, -0.90, 0.65);
      const effCv1 = clamp(cv1 * 0.25 + bEn * 0.12, -0.90, 0.65);
      const effCv2 = clamp(cv2 * 0.20 + bTe * 0.12, -0.90, 0.65);
      const effCv3 = clamp(cv3 * 0.20 + bNo * 0.12, -0.90, 0.65);

      const shaped = shapeCv({
        now,
        cv0: effCv0,
        cv1: effCv1,
        cv2: effCv2,
        cv3: effCv3,
        modAmt: clamp(modAmt * 0.62 + cvin.mag * 0.06 + (brain.active ? brain.energy * 0.05 : 0), 0.05, 0.90),
      });

      const chaosNorm = clamp(normParam(params, ['CHAOS', 'chaos', 'DRIFT', 'drift'], 0.45) + (brain.active ? brain.novelty * 0.14 + brain.stagnation * 0.08 : 0) + modeBoost, 0, 1);
      const breathNorm = clamp(normParam(params, ['BREATH_RT', 'breath_rt', 'breathRt'], 0.55) + 0.06 * (shaped.n0 - 0.5) + bEn * 0.06, 0, 1);
      const rhythmNorm = clamp(
        normParam(params, ['PULSE_RT', 'pulse_rt', 'pulseRt'], 0.48) +
          0.06 * (shaped.n1 - 0.5) +
          cvin.mag * 0.03 +
          bEn * 0.08 +
          (world.name === 'ultradian' ? 0.08 : 0),
        0,
        1
      );
      const fuseNorm = clamp(
        normParam(params, ['CELL_FUSE', 'cell_fuse', 'cellFuse'], 0.65) +
          0.05 * (shaped.n2 - 0.5) +
          (brain.active ? (brain.coherence - 0.5) * 0.08 : 0) +
          (world.name === 'pulse_sync' ? 0.12 : 0),
        0,
        1
      );
      const driftNorm = clamp(
        normParam(params, ['DRIFT_MIX', 'drift_mix', 'driftMix'], 0.60) +
          0.05 * (shaped.n2 - 0.5) +
          chaosNorm * 0.12,
        0,
        1
      );
      const subNorm = clamp(normParam(params, ['SUB_DEPTH', 'sub_depth', 'subDepth'], 0.56) + 0.05 * (shaped.n0 - 0.5) + (world.name === 'circadian' ? 0.08 : 0), 0, 1);
      const fluidNorm = clamp(normParam(params, ['FLUID_FLOW', 'fluid_flow', 'fluidFlow'], 0.48) + 0.05 * (shaped.n3 - 0.5), 0, 1);
      const cutBase = clamp(
        numParam(params, ['CHAMBER_LP', 'chamber_lp', 'chamberLp'], 180, 2200, 860) *
          (1.0 + bTe * 0.10),
        160,
        2400
      );
      const chorusNorm = clamp(normParam(params, ['CHORUS_MIX', 'chorus_mix', 'chorusMix'], 0.35) + (world.name === 'rem_drift' ? 0.12 : 0), 0, 1);
      const stereoNorm = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86) + 0.04 * Math.abs(shaped.c3), 0, 1);
      const spaceNorm = clamp(normParam(params, ['SPACE', 'space'], 0.64) + 0.05 * (shaped.n3 - 0.5) + (world.name === 'rem_drift' ? 0.10 : 0), 0, 1);
      const fbNorm = clamp(normParam(params, ['FEEDBACK', 'feedback'], 0.40) + 0.05 * (shaped.n3 - 0.5), 0, 1);
      const rawLevel = normParam(params, ['LEVEL', 'level'], 0.80);
      const levelNorm = rawLevel <= 0.001
        ? 0.0
        : clamp(rawLevel + (brain.active ? bEn * 0.04 : 0), 0, 1);

      breathCycle += dt * (0.03 + 0.09 * breathNorm);
      driftCycle += dt * (0.012 + 0.045 * driftNorm);
      tideCycle += dt * (0.007 + 0.028 * rhythmNorm);
      restCycle += dt * (0.015 + 0.04 * driftNorm);

      const breathEnv = 0.5 + 0.5 * Math.sin(breathCycle);
      const tideEnv = 0.5 + 0.5 * Math.sin(tideCycle);
      const driftWave = Math.sin(driftCycle);

      const pitchFactor = Math.pow(2, clamp(effCv0 * 0.5 * (0.3 + shaped.amt), -0.8, 0.8));
      const targetRoot = clamp(baseFromParam * pitchFactor * (1.0 + 0.025 * driftWave * driftNorm), 34, 260);
      const targetBreathRate = clamp(0.035 + 0.15 * breathNorm * (0.5 + 0.7 * breathEnv), 0.025, 0.34);
      const targetCut = clamp(cutBase * (0.58 + 0.75 * breathEnv) + 280 * tideEnv * driftNorm, 160, 2400);

      smoother.setTargets({
        rootHz: targetRoot,
        breathRate: targetBreathRate,
        breathAmp: 0.18 + 0.24 * breathNorm * (0.45 + 0.75 * breathEnv),
        subAmp: 0.04 + 0.22 * subNorm * (0.45 + 0.65 * tideEnv),
        fluidAmp: 0.03 + 0.20 * fluidNorm * (0.4 + 0.7 * breathEnv),
        cellBusAmp: 0.16 + 0.20 * rhythmNorm * (0.5 + 0.55 * tideEnv),
        chamberCut: targetCut,
        fluidFreq: clamp(280 + 840 * breathEnv + 340 * driftNorm, 150, 1900),
        chorusMix: clamp(0.06 + 0.24 * chorusNorm, 0.02, 0.32),
        masterPan: clamp((effCv3 * 0.55 + 0.25 * driftWave * driftNorm) * stereoNorm, -0.90, 0.85),
        wetMix: clamp(0.10 + 0.34 * spaceNorm, 0.04, 0.44),
        feedback: clamp(0.08 + 0.46 * fbNorm, 0.04, 0.56),
        delayL: clamp(0.18 + 0.42 * spaceNorm, 0.08, 1.0),
        delayR: clamp(0.28 + 0.52 * spaceNorm, 0.10, 1.2),
        level: levelNorm,
      });

      const sRoot = smoother.get('rootHz');
      bodyOscA.frequency.setTargetAtTime(sRoot, now, 0.14);
      bodyOscB.frequency.setTargetAtTime(clamp(sRoot * (1.01 + 0.015 * driftNorm), 34, 270), now, 0.16);
      subOsc.frequency.setTargetAtTime(clamp(sRoot * 0.5, 18, 130), now, 0.16);

      breathLfo.frequency.setTargetAtTime(smoother.get('breathRate'), now, 0.18);
      breathLfoGain.gain.setTargetAtTime(0.05 + 0.15 * breathNorm, now, 0.18);
      breathGain.gain.setTargetAtTime(smoother.get('breathAmp'), now, 0.14);
      subGain.gain.setTargetAtTime(smoother.get('subAmp'), now, 0.14);

      if (fluidFilter && fluidGain && fluidLfo && fluidLfoGain) {
        fluidFilter.frequency.setTargetAtTime(smoother.get('fluidFreq'), now, 0.16);
        fluidLfo.frequency.setTargetAtTime(clamp(0.04 + 0.16 * driftNorm, 0.025, 0.45), now, 0.20);
        fluidLfoGain.gain.setTargetAtTime(110 + 240 * driftNorm, now, 0.18);
        fluidGain.gain.setTargetAtTime(smoother.get('fluidAmp'), now, 0.14);
      }

      const globalTempo = (0.05 + 0.26 * rhythmNorm) * (0.55 + 0.45 * tideEnv);
      for (const c of cells) {
        const effRate = clamp(c.baseRate * c.rateMod * globalTempo, 0.002, 0.14);
        c.phase += effRate * dt;
        if (c.phase >= 1.0) {
          c.phase -= Math.floor(c.phase);
          blendCellOrganic(c, now, rhythmNorm, driftNorm, fuseNorm, sRoot, breathEnv, stereoNorm, world.name);
        }
      }

      cellBus.gain.setTargetAtTime(smoother.get('cellBusAmp'), now, 0.14);
      chamberFilter.frequency.setTargetAtTime(smoother.get('chamberCut'), now, 0.12);
      chorusGain.gain.setTargetAtTime(smoother.get('chorusMix'), now, 0.18);

      if (masterPan) {
        masterPan.pan.setTargetAtTime(smoother.get('masterPan'), now, 0.18);
      }

      delayL.delayTime.setTargetAtTime(smoother.get('delayL'), now, 0.20);
      delayR.delayTime.setTargetAtTime(smoother.get('delayR'), now, 0.20);

      const fb = smoother.get('feedback');
      fbL.gain.setTargetAtTime(fb * 0.85, now, 0.20);
      fbR.gain.setTargetAtTime(fb * 0.85, now, 0.20);
      wetGain.gain.setTargetAtTime(smoother.get('wetMix'), now, 0.20);
      dryGain.gain.setTargetAtTime(1.0 - 0.15 * spaceNorm, now, 0.14);
      const targetMaster = levelNorm <= 0.001 ? 0.0001 : (levelNorm * 0.78);
      if (payload.changedKey && String(payload.changedKey).toUpperCase() === 'LEVEL') {
        masterGain.gain.cancelScheduledValues(now);
        masterGain.gain.setValueAtTime(Math.max(0.0001, masterGain.gain.value || 0.0001), now);
        masterGain.gain.linearRampToValueAtTime(targetMaster, now + 0.025);
      } else {
        const _bioGain = levelNorm <= 0.01 ? 0.0 : Math.pow(levelNorm, 0.72) * 1.65;
              masterGain.gain.setTargetAtTime(clamp(_bioGain * 0.60, 0, 1.65), now, 0.05);
      }

      if (Math.abs(effCv1) > 0.94 || Math.abs(effCv2) > 0.95) {
        triggerBreathSwell(audioCtx, sRoot, effCv1 * 0.35, effCv2 * 0.35, 0.38 + 0.12 * shaped.amt);
      }

      const telemetry = buildTelemetry(levelNorm, breathEnv, tideEnv, rhythmNorm, fuseNorm);
      return {
        analysis: {
          rms: Number((lastTelemetry && lastTelemetry.rms || 0).toFixed(4)),
          peak: Number((lastTelemetry && lastTelemetry.peak || 0).toFixed(4)),
        },
        telemetry,
        activeCells: activeCellCount,
      };
    },

    onAction(actionKey, payload = {}) {
      const ctx = payload.audioCtx || audioCtx;
      const f0 = payload.f0 ?? 88;
      const cv1 = payload.cv1 ?? 0;
      const cv2 = payload.cv2 ?? 0;
      const modAmt = payload.modAmt ?? 0.6;
      const params = payload.params || {};
      const k = String(actionKey || '').toLowerCase();
      const evInt = clamp(Number(payload?.brainEvent?.intensity ?? modAmt) || 0.75, 0.25, 1.4);

      if (k === 'world_next' || k === 'shift') {
        worldIndex = (worldIndex + 1) % BIO_WORLDS.length;
        triggerBreathSwell(ctx, f0, cv1, cv2, 0.85 * evInt);
        return;
      }

      if (k === 'cell_stir' || k === 'sync_trg' || k === 'fill') {
        const now = ctx.currentTime;
        const baseHz = numParam(params, ['BASE_HZ', 'base_hz', 'baseHz'], 36, 240, Number.isFinite(f0) ? f0 : 88);
        const rhythmNorm = normParam(params, ['PULSE_RT', 'pulse_rt', 'pulseRt'], 0.48);
        const driftNorm = normParam(params, ['DRIFT_MIX', 'drift_mix', 'driftMix'], 0.60);
        const fuseNorm = normParam(params, ['CELL_FUSE', 'cell_fuse', 'cellFuse'], 0.65);
        const stereoNorm = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.86);
        for (let i = 0; i < NUM_CELLS; i++) {
          blendCellOrganic(cells[i], now + i * 0.04, Math.max(0.40, rhythmNorm), driftNorm, fuseNorm, baseHz, 0.68, stereoNorm, BIO_WORLDS[worldIndex]);
        }
        return;
      }
      triggerBreathSwell(ctx, f0, cv1, cv2, (0.8 + 0.25 * modAmt) * evInt);
    },

    onGate(payload = {}) {
      const ctx = payload.audioCtx || audioCtx;
      const f0 = payload.f0 ?? 88;
      const cv1 = payload.cv1 ?? 0;
      const cv2 = payload.cv2 ?? 0;
      const modAmt = payload.modAmt ?? 0.6;
      triggerBreathSwell(ctx, f0, cv1, cv2, 0.8 + 0.25 * modAmt);
    },

    destroy() {
      try { if (_tapAnalyser) _tapAnalyser.disconnect(); } catch (_) {}
      for (const s of [bodyOscA, bodyOscB, subOsc, breathLfo, chorusLfo, fluidSrc, fluidLfo, ...cells.map(c => c.osc)]) {
        if (!s) continue;
        try { s.stop(); s.disconnect(); } catch (_) {}
      }
      for (const n of [
        breathLfoGain, breathGain, subGain, fluidFilter, fluidLfoGain, fluidGain,
        ...cells.flatMap(c => [c.filter, c.gain, c.panner]),
        cellBus, mixBus, chamberFilter, chorusDelay, chorusDepth, chorusGain,
        delayL, delayR, echoLpL, echoLpR, fbL, fbR, wetGain, dryGain, masterPan, masterGain,
      ]) {
        if (n) { try { n.disconnect(); } catch (_) {} }
      }
    },
  };
}
