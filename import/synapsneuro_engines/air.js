import { createCvShaper, createParamSmoother } from './cv_util.js';

const TWO_PI = Math.PI * 2;

function clamp(v, lo, hi) {
  if (!Number.isFinite(v)) return lo;
  return Math.max(lo, Math.min(hi, v));
}

function wrapTwoPi(a) {
  if (!Number.isFinite(a)) return 0;
  let x = a % TWO_PI;
  if (x < 0) x += TWO_PI;
  return x;
}

function resolveParamValue(params, keys) {
  if (!params) return undefined;
  const list = Array.isArray(keys) ? keys : [keys];
  for (const k of list) {
    if (k && Object.prototype.hasOwnProperty.call(params, k) && params[k] !== undefined && params[k] !== null) {
      return params[k];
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
    return { active: false, energy, tension: 0.0, novelty: 0.0 };
  }

  const energy = clamp(Number(src.energy ?? src.activity ?? src.coherence ?? 0.5), 0, 1);
  const tension = clamp(Number(src.tension ?? src.saturation ?? src.stress ?? 0.0), 0, 1);
  const novelty = clamp(Number(src.novelty ?? src.stagnation ?? src.drift ?? 0.0), 0, 1);
  return { active: true, energy, tension, novelty };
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

// Air Engine – kontinuierlicher Windteppich + organische Böen, weites Stereo-Echo & Pausen
export function createEngine({ audioCtx, out, makeNoiseBuffer }) {
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;
  let _tapAnalyser = null;
  let _tapBuf = null;

  const shapeCv = createCvShaper({ slewSec: 0.65, depth: 0.55, maxLfoHz: 0.8 });
  const smoother = createParamSmoother(
    {
      windSpd: 0.45,
      gustAmt: 0.50,
      reso: 0.40,
      toneHz: 495,
      space: 0.55,
      stereoW: 0.75,
      level: 0.70,
    },
    0.14
  );

  const noiseBuf = makeNoiseBuffer(audioCtx);
  const hasStereo = typeof audioCtx.createStereoPanner === 'function';

  let rngState = 0x4A11B03D >>> 0;
  function nextRand() {
    rngState = (Math.imul(rngState, 1664525) + 1013904223) >>> 0;
    rngState ^= rngState >>> 15;
    rngState = Math.imul(rngState, 2246822519) >>> 0;
    rngState ^= rngState >>> 13;
    return (rngState >>> 0) / 4294967296;
  }
  function randRange(min, max) {
    return min + (max - min) * nextRand();
  }
  function randSigned() {
    return nextRand() * 2 - 1;
  }

  let gustPhase = 0.0;
  let gustEnv = 0.35;
  let airDriftPhase = 0.25;
  let lastCvinGate = false;

  // Kontinuierlicher Windteppich (breites, weiches Rauschen – kein Pfeifen)
  const bedSrcL = audioCtx.createBufferSource();
  const bedSrcR = audioCtx.createBufferSource();
  bedSrcL.buffer = noiseBuf;
  bedSrcR.buffer = noiseBuf;
  bedSrcL.loop = true;
  bedSrcR.loop = true;

  const bedFilterL = audioCtx.createBiquadFilter();
  const bedFilterR = audioCtx.createBiquadFilter();
  bedFilterL.type = 'lowpass';
  bedFilterR.type = 'lowpass';
  bedFilterL.frequency.value = 520;
  bedFilterR.frequency.value = 640;
  bedFilterL.Q.value = 0.75;
  bedFilterR.Q.value = 0.85;

  const bedHpL = audioCtx.createBiquadFilter();
  const bedHpR = audioCtx.createBiquadFilter();
  bedHpL.type = 'highpass';
  bedHpR.type = 'highpass';
  bedHpL.frequency.value = 85;
  bedHpR.frequency.value = 95;

  const bedGainL = audioCtx.createGain();
  const bedGainR = audioCtx.createGain();
  bedGainL.gain.value = 0.48;
  bedGainR.gain.value = 0.48;

  // Weites Stereo-Bus- & Echo-Netz
  const dryBusL = audioCtx.createGain();
  const dryBusR = audioCtx.createGain();
  dryBusL.gain.value = 0.90;
  dryBusR.gain.value = 0.90;

  const panL = hasStereo ? audioCtx.createStereoPanner() : null;
  const panR = hasStereo ? audioCtx.createStereoPanner() : null;
  if (panL) panL.pan.value = -0.82;
  if (panR) panR.pan.value = 0.82;

  const dL1 = audioCtx.createDelay(4.0);
  const dR1 = audioCtx.createDelay(4.0);
  const dL2 = audioCtx.createDelay(4.0);
  const dR2 = audioCtx.createDelay(4.0);
  dL1.delayTime.value = 0.36;
  dR1.delayTime.value = 0.64;
  dL2.delayTime.value = 0.98;
  dR2.delayTime.value = 1.32;

  const modLfoL = audioCtx.createOscillator();
  const modLfoR = audioCtx.createOscillator();
  const modGainL = audioCtx.createGain();
  const modGainR = audioCtx.createGain();
  modLfoL.type = 'sine';
  modLfoR.type = 'sine';
  modLfoL.frequency.value = 0.045;
  modLfoR.frequency.value = 0.031;
  modGainL.gain.value = 0.014;
  modGainR.gain.value = 0.018;

  const fbLpL = audioCtx.createBiquadFilter();
  const fbLpR = audioCtx.createBiquadFilter();
  fbLpL.type = 'lowpass';
  fbLpR.type = 'lowpass';
  fbLpL.frequency.value = 1850;
  fbLpR.frequency.value = 2050;

  const fb1L = audioCtx.createGain();
  const fb1R = audioCtx.createGain();
  const fb2L = audioCtx.createGain();
  const fb2R = audioCtx.createGain();
  fb1L.gain.value = 0.35;
  fb1R.gain.value = 0.37;
  fb2L.gain.value = 0.24;
  fb2R.gain.value = 0.26;

  const wetL = audioCtx.createGain();
  const wetR = audioCtx.createGain();
  wetL.gain.value = 0.65;
  wetR.gain.value = 0.68;

  const wetPanL = hasStereo ? audioCtx.createStereoPanner() : null;
  const wetPanR = hasStereo ? audioCtx.createStereoPanner() : null;
  if (wetPanL) wetPanL.pan.value = -0.90;
  if (wetPanR) wetPanR.pan.value = 0.90;

  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 0.95;

  bedSrcL.connect(bedFilterL);
  bedFilterL.connect(bedHpL);
  bedHpL.connect(bedGainL);
  bedGainL.connect(dryBusL);

  bedSrcR.connect(bedFilterR);
  bedFilterR.connect(bedHpR);
  bedHpR.connect(bedGainR);
  bedGainR.connect(dryBusR);

  if (panL && panR) {
    dryBusL.connect(panL);
    dryBusR.connect(panR);
    panL.connect(masterGain);
    panR.connect(masterGain);
  } else {
    dryBusL.connect(masterGain);
    dryBusR.connect(masterGain);
  }

  modLfoL.connect(modGainL);
  modLfoR.connect(modGainR);
  modGainL.connect(dL2.delayTime);
  modGainR.connect(dR2.delayTime);

  dryBusL.connect(dL1);
  dryBusR.connect(dR1);
  dryBusL.connect(dL2);
  dryBusR.connect(dR2);

  dL1.connect(fbLpL);
  fbLpL.connect(fb1L);
  fb1L.connect(dR1);
  fb1L.connect(dR2);

  dR1.connect(fbLpR);
  fbLpR.connect(fb1R);
  fb1R.connect(dL1);
  fb1R.connect(dL2);

  dL2.connect(fb2L);
  fb2L.connect(dR1);
  dR2.connect(fb2R);
  fb2R.connect(dL1);

  dL1.connect(wetL);
  dL2.connect(wetL);
  dR1.connect(wetR);
  dR2.connect(wetR);

  if (wetPanL && wetPanR) {
    wetL.connect(wetPanL);
    wetR.connect(wetPanR);
    wetPanL.connect(masterGain);
    wetPanR.connect(masterGain);
  } else {
    wetL.connect(masterGain);
    wetR.connect(masterGain);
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
  bedSrcL.start(t0, 0.2);
  bedSrcR.start(t0, 1.1);
  modLfoL.start(t0);
  modLfoR.start(t0);

  let activeVoices = 0;
  const maxVoices = 3;

  function acquireSlot() {
    if (activeVoices >= maxVoices) return false;
    activeVoices += 1;
    return true;
  }
  function releaseSlot() {
    activeVoices = Math.max(0, activeVoices - 1);
  }

  function routeVoice(node, panPos) {
    if (hasStereo && typeof audioCtx.createStereoPanner === 'function') {
      const p = audioCtx.createStereoPanner();
      p.pan.setValueAtTime(clamp(panPos, -0.96, 0.96), audioCtx.currentTime);
      node.connect(p);
      p.connect(dryBusL);
      p.connect(dryBusR);
      return () => {
        try { p.disconnect(); } catch (_) {}
      };
    }
    const gL = audioCtx.createGain();
    const gR = audioCtx.createGain();
    const norm = 0.5 + 0.5 * clamp(panPos, -1, 1);
    gL.gain.setValueAtTime(Math.max(0.05, 1.0 - norm * 0.8), audioCtx.currentTime);
    gR.gain.setValueAtTime(Math.max(0.05, 0.2 + norm * 0.8), audioCtx.currentTime);
    node.connect(gL);
    node.connect(gR);
    gL.connect(dryBusL);
    gR.connect(dryBusR);
    return () => {
      try { gL.disconnect(); gR.disconnect(); } catch (_) {}
    };
  }

  function spawnGustBurst(toneHz, gustNorm, resoNorm, stereoSpread, levelNorm, boost = 1.0) {
    if (!acquireSlot()) return;
    const t = audioCtx.currentTime;
    const src = audioCtx.createBufferSource();
    src.buffer = noiseBuf;
    src.loop = true;

    const bp = audioCtx.createBiquadFilter();
    const lp = audioCtx.createBiquadFilter();
    const env = audioCtx.createGain();

    const fStart = clamp(toneHz * randRange(0.55, 1.45) * (0.8 + 0.45 * gustNorm), 120, 2200);
    const fEnd = clamp(fStart * randRange(0.6, 1.5), 100, 2200);
    const attack = randRange(0.28, 0.85);
    const release = randRange(0.95, 2.25);
    const dur = attack + release;

    bp.type = 'bandpass';
    bp.frequency.setValueAtTime(fStart, t);
    bp.frequency.exponentialRampToValueAtTime(fEnd, t + dur);
    bp.Q.setValueAtTime(clamp(0.65 + resoNorm * 1.85, 0.6, 2.6), t);

    lp.type = 'lowpass';
    lp.frequency.setValueAtTime(clamp(fStart * 2.2, 260, 2800), t);
    lp.frequency.exponentialRampToValueAtTime(clamp(fEnd * 1.8, 200, 2400), t + dur);

    const peak = clamp(randRange(0.08, 0.18) * (0.5 + 0.7 * levelNorm) * boost, 0.01, 0.26);
    env.gain.setValueAtTime(0.0001, t);
    env.gain.linearRampToValueAtTime(peak, t + attack);
    env.gain.exponentialRampToValueAtTime(0.0001, t + dur);

    src.connect(bp);
    bp.connect(lp);
    lp.connect(env);

    const cleanup = routeVoice(env, randSigned() * stereoSpread);

    src.start(t, randRange(0, 1.9));
    src.stop(t + dur + 0.06);

    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      releaseSlot();
      cleanup();
      try { src.disconnect(); bp.disconnect(); lp.disconnect(); env.disconnect(); } catch (_) {}
    };
    src.onended = finish;
    setTimeout(finish, (dur + 0.2) * 1000);
  }

  let lastNow = null;
  let eventTimer = randRange(0.5, 1.3);
  let pauseTimer = 0.0;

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
      const gate = Boolean(payload && payload.gate);
      const {
        now = audioCtx.currentTime,
        f0 = 110,
        cv0 = 0,
        cv1 = 0,
        cv2 = 0,
        cv3 = 0,
        modAmt = 0.5,
        params = {},
      } = payload;

      const dt = lastNow === null ? 0.05 : clamp(now - lastNow, 0.005, 0.25);
      lastNow = now;

      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);

      if (cvin.gate && !lastCvinGate) {
        pauseTimer = 0;
        gustEnv = Math.max(gustEnv, 0.95);
        spawnGustBurst(
          numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 120, 2200, f0 * 4.5),
          normParam(params, ['GUST_AMT', 'gust_amt', 'gustAmt'], 0.50),
          normParam(params, ['RESO', 'reso'], 0.40),
          0.75,
          normParam(params, ['LEVEL', 'level'], 0.70),
          0.9 + cvin.mag * 0.5
        );
      }
      lastCvinGate = cvin.gate;

      const effCv0 = clamp(cv0 + cvin.value * 0.45, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.tension - 0.5) * 0.5 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.novelty - 0.5) * 0.5 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.energy - 0.5) * 0.5 : 0), -1.5, 1.5);

      const { c3, n0, n1, n2, n3, amt } = shapeCv({
        now,
        cv0: effCv0,
        cv1: effCv1,
        cv2: effCv2,
        cv3: effCv3,
        modAmt: clamp(modAmt + cvin.mag * 0.25 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5),
      });

      smoother.setTargets({
        windSpd: normParam(params, ['WIND_SPD', 'wind_spd', 'windSpd'], 0.45),
        gustAmt: normParam(params, ['GUST_AMT', 'gust_amt', 'gustAmt'], 0.50),
        reso: normParam(params, ['RESO', 'reso'], 0.40),
        toneHz: numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 120, 2200, f0 * 4.5),
        space: normParam(params, ['SPACE', 'space'], 0.55),
        stereoW: normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75),
        level: normParam(params, ['LEVEL', 'level'], 0.70),
      });

      smoother.step(dt, 0.08);
      const windNorm = clamp(smoother.get('windSpd') + 0.30 * n0 + cvin.mag * 0.20, 0, 1);
      const gustImpNorm = normParam(params, ['GUST_IMP', 'gust_imp', 'gustImp'], 0.0);
      if (gustImpNorm > 0.05) {
        gustEnv = Math.max(gustEnv, clamp(0.35 + gustImpNorm * 0.65, 0.2, 1.0));
      }
      const gustNorm = clamp(smoother.get('gustAmt') + 0.30 * n1 + (brain.active ? brain.tension * 0.15 : 0), 0, 1);
      const resoNorm = clamp(smoother.get('reso') + 0.25 * n2, 0, 1);
      const toneHz = clamp(smoother.get('toneHz') * (0.85 + 0.35 * n2), 120, 2200);
      const spaceNorm = clamp(smoother.get('space') + 0.30 * n3 + (brain.active ? brain.novelty * 0.12 : 0), 0, 1);
      const stereoNorm = clamp(smoother.get('stereoW') + 0.20 * Math.abs(c3), 0, 1);
      const levelNorm = clamp(smoother.get('level'), 0, 1);
    const _airGain = levelNorm <= 0.01 ? 0.0 : Math.pow(levelNorm, 0.72) * 1.65;

      gustPhase = wrapTwoPi(gustPhase + TWO_PI * (0.09 + windNorm * 0.55) * dt);
      airDriftPhase = wrapTwoPi(airDriftPhase + TWO_PI * (0.035 + gustNorm * 0.12) * dt);
      const airSlow = 0.5 + 0.5 * Math.sin(airDriftPhase);
      const gustMod = 0.5 + 0.5 * Math.sin(gustPhase);
      gustEnv = Math.max(0, gustEnv * Math.exp(-dt * 1.15));

      const bedCutoffL = clamp(toneHz * (0.55 + 0.65 * gustMod * gustNorm + 0.22 * airSlow + 0.3 * gustEnv), 160, 2200);
      const bedCutoffR = clamp(toneHz * (0.65 + 0.65 * (0.5 + 0.5 * Math.cos(gustPhase * 0.8)) * gustNorm + 0.3 * gustEnv), 180, 2400);
      bedFilterL.frequency.setTargetAtTime(bedCutoffL, now, 0.2);
      bedFilterR.frequency.setTargetAtTime(bedCutoffR, now, 0.2);

      const bedVol = clamp((0.12 + windNorm * 0.58 + gustMod * gustNorm * 0.16) * (0.15 + 1.15 * levelNorm), 0.01, 0.78);
      bedGainL.gain.setTargetAtTime(bedVol, now, 0.2);
      bedGainR.gain.setTargetAtTime(bedVol * (0.9 + 0.2 * stereoNorm), now, 0.2);

      dL1.delayTime.setTargetAtTime(0.30 + spaceNorm * 0.55 + 0.02 * Math.sin(gustPhase), now, 0.25);
      dR1.delayTime.setTargetAtTime(0.54 + spaceNorm * 0.78 - 0.02 * Math.sin(gustPhase * 0.7), now, 0.25);
      dL2.delayTime.setTargetAtTime(0.86 + spaceNorm * 1.05, now, 0.30);
      dR2.delayTime.setTargetAtTime(1.22 + spaceNorm * 1.35, now, 0.30);

      const fb = clamp(0.24 + spaceNorm * 0.32, 0, 0.58);
      fb1L.gain.setTargetAtTime(fb, now, 0.25);
      fb1R.gain.setTargetAtTime(fb * 1.03, now, 0.25);
      fb2L.gain.setTargetAtTime(fb * 0.70, now, 0.30);
      fb2R.gain.setTargetAtTime(fb * 0.73, now, 0.30);

      const outLevel = levelNorm <= 0.01 ? 0.0 : clamp(Math.pow(levelNorm, 0.72) * 1.65, 0, 1.65);
      masterGain.gain.setTargetAtTime(outLevel, now, 0.03);

      const bedQ = clamp(0.65 + resoNorm * 7.5, 0.65, 8.5);
      bedFilterL.Q.setTargetAtTime(bedQ, now, 0.20);
      bedFilterR.Q.setTargetAtTime(bedQ * 1.08, now, 0.20);

      const wet = clamp(0.28 + spaceNorm * 0.35, 0, 0.65);
      dryBusL.gain.setTargetAtTime(clamp(0.90 * _airGain, 0, 1.65), now, 0.06);
      dryBusR.gain.setTargetAtTime(clamp(0.90 * _airGain, 0, 1.65), now, 0.06);
      wetL.gain.setTargetAtTime(wet, now, 0.25);
      wetR.gain.setTargetAtTime(wet * 1.03, now, 0.25);

      const spread = clamp(0.45 + stereoNorm * 0.52, 0.2, 0.98);
      if (panL && panR) {
        const sway = 0.12 * Math.sin(gustPhase * 0.5);
        panL.pan.setTargetAtTime(clamp(-0.55 - stereoNorm * 0.42 + sway, -0.98, -0.35), now, 0.30);
        panR.pan.setTargetAtTime(clamp(0.55 + stereoNorm * 0.42 + sway, 0.35, 0.98), now, 0.30);
      }

      if (pauseTimer > 0) {
        pauseTimer = Math.max(0, pauseTimer - dt);
        return;
      }

      const pace = clamp((0.55 + windNorm * 0.75 + gustMod * gustNorm * 0.4) * (0.5 + amt), 0.3, 1.6);
      eventTimer -= dt * pace;
      if (eventTimer <= 0) {
        spawnGustBurst(toneHz, gustNorm, resoNorm, spread, levelNorm, 0.8 + 0.55 * gustEnv);
        if (nextRand() < 0.22) {
          pauseTimer = randRange(0.9, 2.2);
        }
        eventTimer = randRange(0.9, 2.4);
      }
          _sampleAnalyser();
    },

    onGate(payload = {}) {
      const params = payload.params || {};
      const modAmt = payload.modAmt ?? 0.6;
      pauseTimer = 0;
      gustEnv = Math.max(gustEnv, 0.95);
      const toneHz = numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 120, 2200, 620);
      const gustNorm = normParam(params, ['GUST_AMT', 'gust_amt', 'gustAmt'], 0.50);
      const resoNorm = normParam(params, ['RESO', 'reso'], 0.40);
      const spaceNorm = normParam(params, ['SPACE', 'space'], 0.55);
      const stereoNorm = normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.75);
      const levelNorm = clamp(normParam(params, ['LEVEL', 'level'], 0.70) * (0.75 + 0.4 * modAmt), 0, 1);
      const spread = clamp(0.5 + stereoNorm * 0.48, 0.25, 0.98);

      spawnGustBurst(toneHz * (0.9 + 0.3 * spaceNorm), gustNorm, resoNorm, spread, levelNorm, 1.2);
    },

    getTelemetry() {
      return {
        engine: 'air',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey, payload = {}) {
      if (actionKey === 'GUST_TRG' || actionKey === 'WIND_GUST' || actionKey === 'SYNC_TRG') {
        pauseTimer = 0;
        gustEnv = Math.max(gustEnv, 1.0);
        const params = payload.params || {};
        spawnGustBurst(
          numParam(params, ['TONE_HZ', 'tone_hz', 'toneHz'], 120, 2200, 620),
          normParam(params, ['GUST_AMT', 'gust_amt', 'gustAmt'], 0.65),
          normParam(params, ['RESO', 'reso'], 0.45),
          0.85,
          normParam(params, ['LEVEL', 'level'], 0.75),
          1.25
        );
      }
    },

    destroy() {
      try { if (_tapAnalyser) _tapAnalyser.disconnect(); } catch (_) {}
      for (const s of [bedSrcL, bedSrcR, modLfoL, modLfoR]) {
        try { s.stop(); s.disconnect(); } catch (_) {}
      }
      const nodes = [
        bedFilterL, bedFilterR, bedHpL, bedHpR, bedGainL, bedGainR,
        dryBusL, dryBusR, panL, panR,
        dL1, dR1, dL2, dR2, modGainL, modGainR,
        fbLpL, fbLpR, fb1L, fb1R, fb2L, fb2R,
        wetL, wetR, wetPanL, wetPanR, masterGain,
      ];
      for (const n of nodes) {
        if (n) {
          try { n.disconnect(); } catch (_) {}
        }
      }
    },
  };
}
