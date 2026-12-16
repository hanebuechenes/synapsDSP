import { createCvShaper, createParamSmoother } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const STEPS_PER_BAR = 16;

// Basis-16tel-Muster (0..1 = Wahrscheinlichkeit), dynamisch durch Brain & Dynamik moduliert
const BASE_KICK_PROB = [0.98, 0.06, 0.14, 0.08, 0.96, 0.05, 0.22, 0.12, 0.98, 0.06, 0.16, 0.10, 0.96, 0.08, 0.28, 0.18];
const BASE_SNARE_PROB = [0.02, 0.04, 0.06, 0.05, 0.94, 0.04, 0.10, 0.08, 0.03, 0.05, 0.08, 0.06, 0.94, 0.06, 0.14, 0.18];
const BASE_HAT_PROB = [0.75, 0.85, 0.95, 0.85, 0.78, 0.88, 0.96, 0.88, 0.75, 0.85, 0.95, 0.88, 0.78, 0.88, 0.96, 0.92];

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

function softDrive(x, drive = 1.0) {
  if (!Number.isFinite(x)) return 0;
  const g = 1.0 + drive * 3.2;
  const y = Math.tanh(x * g);
  return y / Math.tanh(g);
}

function numParam(params, keys, min, max, fallback) {
  if (!params || typeof params !== 'object') return fallback;
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) {
    const raw = k in params ? params[k] : low[k.toLowerCase()];
    if (raw !== undefined && raw !== null && raw !== '') {
      const n = Number(raw);
      if (Number.isFinite(n)) return clamp(n, min, max);
    }
  }
  return fallback;
}

function normParam(params, keys, fallbackNorm) {
  if (!params || typeof params !== 'object') return fallbackNorm;
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) {
    const raw = k in params ? params[k] : low[k.toLowerCase()];
    if (raw !== undefined && raw !== null && raw !== '') {
      const n = Number(raw);
      if (Number.isFinite(n)) {
        return clamp(n > 1.001 ? n / 100 : n, 0, 1);
      }
    }
  }
  return fallbackNorm;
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

export function createEngine({ audioCtx, out, makeNoiseBuffer }) {
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.14, depth: 0.55, maxLfoHz: 3.0 });
  const noiseBuf = typeof makeNoiseBuffer === 'function' ? makeNoiseBuffer(audioCtx) : null;

  const smoother = createParamSmoother(
    {
      bpm: 132,
      kickHz: 54,
      kickDecay: 0.42,
      punchAmt: 0.65,
      grooveDyn: 0.62,
      driveAmt: 0.45,
      hatOpen: 0.35,
      cutoffHz: 3600,
      space: 0.34,
      level: 0.75,
    },
    0.08
  );

  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  // Stereo-Delay/Raum für Techno-Snare/HiHat-Tiefe
  const roomCap = Math.max(16384, Math.floor(sr * 1.4));
  const roomL = new Float32Array(roomCap);
  const roomR = new Float32Array(roomCap);
  let roomIdx = 0;
  let lpRoomL = 0;
  let lpRoomR = 0;
  let lpOutL = 0;
  let lpOutR = 0;

  // Sequencer- & Voice-Zustände
  let stepAccumulator = 0.0;
  let stepIndex = 0;
  let barCount = 0;

  // Kick-Zustand
  let kickPhase = 0.0;
  let kickEnv = 0.0;
  let kickPitchEnv = 0.0;
  let kickClickEnv = 0.0;
  let kickBaseHz = 54.0;
  let kickDecaySec = 0.42;
  let kickPunch = 0.65;

  // Snare / Clap / Rim-Zustand
  let snareEnv = 0.0;
  let snareBodyPhase = 0.0;
  let snareBodyEnv = 0.0;
  let snareLp = 0.0;
  let snareHp = 0.0;

  // Hi-Hat-Zustand (6 metallische Frequenzen + Bandpass)
  let hatEnv = 0.0;
  let hatDecaySec = 0.06;
  let hatLp = 0.0;
  const hatPhases = new Float32Array(6);
  const hatRatios = [1.0, 1.342, 1.615, 2.043, 2.491, 3.177];
  for (let h = 0; h < hatPhases.length; h++) hatPhases[h] = Math.random() * TWO_PI;

  // Dynamische Pattern-Offsets
  const kickDelta = new Float32Array(STEPS_PER_BAR);
  const snareDelta = new Float32Array(STEPS_PER_BAR);
  const hatDelta = new Float32Array(STEPS_PER_BAR);

  let pendingTrig = false;
  let lastNow = audioCtx.currentTime;
  let lastCvinGate = false;

  let liveCfg = {
    bpm: 132,
    kickHz: 54,
    kickDecay: 0.42,
    punchAmt: 0.65,
    grooveDyn: 0.62,
    driveAmt: 0.45,
    hatOpen: 0.35,
    cutoffHz: 3600,
    space: 0.34,
    level: 0.75,
  };

  function mutatePattern(dyn) {
    for (let s = 0; s < STEPS_PER_BAR; s++) {
      kickDelta[s] = (Math.random() * 2.0 - 1.0) * 0.28 * dyn;
      snareDelta[s] = (Math.random() * 2.0 - 1.0) * 0.32 * dyn;
      hatDelta[s] = (Math.random() * 2.0 - 1.0) * 0.25 * dyn;
    }
  }
  mutatePattern(0.6);

  function triggerKick(cfg, accent = 1.0) {
    kickPhase = 0.0;
    kickBaseHz = cfg.kickHz * (0.96 + Math.random() * 0.08);
    kickDecaySec = clamp(cfg.kickDecay * (0.85 + Math.random() * 0.30), 0.12, 1.35);
    kickPunch = clamp(cfg.punchAmt * (0.85 + Math.random() * 0.30), 0.1, 1.2);
    kickEnv = clamp(0.85 * accent, 0.2, 1.25);
    kickPitchEnv = 1.0;
    kickClickEnv = clamp(0.45 * kickPunch * accent, 0.0, 0.9);
  }

  function triggerSnare(cfg, accent = 1.0) {
    snareEnv = clamp(0.55 * accent * (0.85 + 0.3 * Math.random()), 0.1, 1.0);
    snareBodyEnv = clamp(0.45 * accent, 0.08, 0.9);
    snareBodyPhase = 0.0;
  }

  function triggerHat(cfg, isOpen, accent = 1.0) {
    const openAmt = clamp(cfg.hatOpen + (isOpen ? 0.35 : -0.10) + (Math.random() - 0.5) * 0.25 * cfg.grooveDyn, 0.02, 1.0);
    hatDecaySec = lerp(0.028, 0.38, openAmt * openAmt);
    hatEnv = clamp(0.32 * accent * (0.75 + 0.45 * Math.random()), 0.05, 0.65);
  }

  function stepSequencer(stepIdx, cfg) {
    const dyn = cfg.grooveDyn;
    const isFillWindow = stepIdx >= 12 && (barCount % 2 === 1);

    const kProb = clamp(BASE_KICK_PROB[stepIdx] + kickDelta[stepIdx] + (isFillWindow && stepIdx % 2 === 1 ? 0.25 * dyn : 0), 0.0, 1.0);
    const sProb = clamp(BASE_SNARE_PROB[stepIdx] + snareDelta[stepIdx] + (isFillWindow && stepIdx === 15 ? 0.35 * dyn : 0), 0.0, 1.0);
    const hProb = clamp(BASE_HAT_PROB[stepIdx] + hatDelta[stepIdx], 0.05, 1.0);

    const accent = (stepIdx % 4 === 0 ? 1.15 : 0.88) * (0.85 + 0.30 * Math.random());

    if (Math.random() < kProb) {
      triggerKick(cfg, accent);
    }
    if (Math.random() < sProb) {
      triggerSnare(cfg, accent * 0.92);
    }
    if (Math.random() < hProb) {
      const openChance = clamp(cfg.hatOpen * 0.55 + (stepIdx % 4 === 2 ? 0.22 : 0.0), 0.0, 0.85);
      triggerHat(cfg, Math.random() < openChance, accent * 0.85);
    }
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const cfg = liveCfg;
    const blockSec = frames * invSr;

    if (pendingTrig) {
      pendingTrig = false;
      triggerKick(cfg, 1.15);
      triggerHat(cfg, true, 0.9);
      if (Math.random() < 0.5 * cfg.grooveDyn) mutatePattern(cfg.grooveDyn);
    }

    // 16tel-Schritte pro Sekunde: BPM / 60 * 4
    const stepsPerSec = clamp((cfg.bpm / 60.0) * 4.0, 1.0, 24.0);
    const samplesPerStep = sr / stepsPerSec;

    const nChan = noiseBuf ? noiseBuf.getChannelData(0) : null;
    const tapL = Math.floor(clamp(sr * lerp(0.11, 0.26, cfg.space), 64, roomCap - 32));
    const tapR = Math.floor(clamp(sr * lerp(0.16, 0.34, cfg.space), 64, roomCap - 32));
    const fb = clamp(cfg.space * 0.42, 0.0, 0.48);
    const wet = clamp(cfg.space * 0.36, 0.0, 0.42);
    const dry = 1.0 - 0.15 * wet;
    const outAlpha = clamp(TWO_PI * cfg.cutoffHz * invSr, 0.02, 0.85);

    const kDecStep = Math.exp(-invSr / Math.max(kickDecaySec, 0.08));
    const kPitchDec = Math.exp(-invSr / 0.032);
    const kClickDec = Math.exp(-invSr / 0.0045);
    const sDecStep = Math.exp(-invSr / 0.14);
    const sBodyDec = Math.exp(-invSr / 0.075);
    const hDecStep = Math.exp(-invSr / Math.max(hatDecaySec, 0.015));

    const snareLpA = clamp(TWO_PI * 2400 * invSr, 0.02, 0.8);
    const snareHpA = clamp(TWO_PI * 520 * invSr, 0.01, 0.5);
    const hatLpA = clamp(TWO_PI * clamp(cfg.cutoffHz * 1.4, 1800, 9000) * invSr, 0.05, 0.9);

              let rmsAcc = 0.0;
          let peakHold = 0.0;

          for (let i = 0; i < frames; i++) {
      stepAccumulator += 1.0;
      if (stepAccumulator >= samplesPerStep) {
        stepAccumulator -= samplesPerStep;
        stepSequencer(stepIndex, cfg);
        stepIndex = (stepIndex + 1) % STEPS_PER_BAR;
        if (stepIndex === 0) {
          barCount++;
          if (Math.random() < 0.35 + 0.55 * cfg.grooveDyn) {
            mutatePattern(cfg.grooveDyn);
          }

          if (frames > 0) {
            analysisRms = clamp(Math.sqrt(rmsAcc / frames), 0, 1);
            analysisPeak = clamp(Math.max(peakHold, analysisPeak * 0.92), 0, 0.90);
          }
        }
      }

      const rawN = nChan ? nChan[(i + roomIdx) % nChan.length] : (Math.random() * 2.0 - 1.0);

      // 1. Kick (Pitch-Sweep + Körper + Click)
      let kickSig = 0.0;
      if (kickEnv > 1e-5) {
        const sweepHz = kickBaseHz + kickBaseHz * (1.8 + 2.4 * kickPunch) * (kickPitchEnv * kickPitchEnv);
        kickPhase = wrapTwoPi(kickPhase + TWO_PI * sweepHz * invSr);
        const body = Math.sin(kickPhase) * kickEnv;
        const click = rawN * kickClickEnv * 0.45;
        kickSig = softDrive(body + click, cfg.driveAmt * 0.85);
        kickEnv *= kDecStep;
        kickPitchEnv *= kPitchDec;
        kickClickEnv *= kClickDec;
      }

      // 2. Snare / Clap (gefiltertes Rauschen + resonanter Ton)
      let snareSig = 0.0;
      if (snareEnv > 1e-5 || snareBodyEnv > 1e-5) {
        snareLp += snareLpA * (rawN - snareLp);
        snareHp += snareHpA * (snareLp - snareHp);
        const noiseBand = snareLp - snareHp;

        snareBodyPhase = wrapTwoPi(snareBodyPhase + TWO_PI * (kickBaseHz * 3.1) * invSr);
        const body = Math.sin(snareBodyPhase) * snareBodyEnv * 0.45;
        snareSig = (noiseBand * snareEnv * 0.85 + body);

        snareEnv *= sDecStep;
        snareBodyEnv *= sBodyDec;
      }

      // 3. Hi-Hat (metallische Teilton-Bank)
      let hatSig = 0.0;
      if (hatEnv > 1e-5) {
        let metal = 0.0;
        const hatBase = clamp(kickBaseHz * 9.5, 420, 1400);
        for (let h = 0; h < hatPhases.length; h++) {
          hatPhases[h] = wrapTwoPi(hatPhases[h] + TWO_PI * hatBase * hatRatios[h] * invSr);
          metal += Math.sin(hatPhases[h]);
        }
        metal = (metal / hatPhases.length) * 0.65 + rawN * 0.35;
        hatLp += hatLpA * (metal - hatLp);
        hatSig = hatLp * hatEnv;
        hatEnv *= hDecStep;
      }

      // Dynamisches Ducking des Raums durch den Kick für knackigen Techno-Druck
      const duck = clamp(1.0 - Math.abs(kickSig) * 0.55 * cfg.punchAmt, 0.25, 1.0);
      const dryMono = softDrive(kickSig * 0.75 + snareSig * 0.55 + hatSig * 0.48, cfg.driveAmt);

      const dL = roomL[(roomIdx - tapL + roomCap) % roomCap] || 0.0;
      const dR = roomR[(roomIdx - tapR + roomCap) % roomCap] || 0.0;
      lpRoomL += 0.045 * (dL - lpRoomL);
      lpRoomR += 0.045 * (dR - lpRoomR);

      const sendSig = snareSig * 0.65 + hatSig * 0.55;
      roomL[roomIdx] = softDrive(sendSig * 0.5 + lpRoomR * fb, cfg.driveAmt * 0.4);
      roomR[roomIdx] = softDrive(sendSig * 0.5 + lpRoomL * fb, cfg.driveAmt * 0.4);
      roomIdx = (roomIdx + 1) % roomCap;

      const mixL = dryMono * dry + lpRoomL * wet * duck;
      const mixR = dryMono * dry + lpRoomR * wet * duck;

      lpOutL += outAlpha * (mixL - lpOutL);
      lpOutR += outAlpha * (mixR - lpOutR);

      outL[i] = Math.min(0.90, Math.max(-0.90, softDrive(lpOutL * (clamp(cfg.level, 0, 1) <= 0.01 ? 0.0 : Math.pow(clamp(cfg.level, 0, 1), 0.72) * 1.65), cfg.driveAmt * 0.35)));
      outR[i] = Math.min(0.90, Math.max(-0.90, softDrive(lpOutR * (clamp(cfg.level, 0, 1) <= 0.01 ? 0.0 : Math.pow(clamp(cfg.level, 0, 1), 0.72) * 1.65), cfg.driveAmt * 0.35)));
      void blockSec;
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

  proc.connect(out);

  return {
    update(payload = {}) {
      const { now, f0 = 54, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, modAmt = 0.65, params = {} } = payload;
      const dt = Math.max(0.001, Math.min(0.25, now - lastNow));
      lastNow = now;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate) pendingTrig = true;
      lastCvinGate = cvin.gate;

      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;

      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp(modAmt + cvin.mag * 0.25 + (brain.active ? brain.energy * 0.15 : 0), 0.1, 1.5);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });

      const pitchFactor = Math.pow(2, clamp(effCv0 * 0.45 * (0.3 + shaped.amt) + cvin.value * 0.15, -0.75, 0.75));
      const baseKick = numParam(params, ['KICK_HZ', 'ROOT_HZ', 'BASE_HZ', 'FREQ_HZ'], 36, 130, Number.isFinite(f0) && f0 <= 140 ? f0 : 54);
      const kickHz = clamp(baseKick * pitchFactor, 34, 150);

      const bpm = clamp(
        numParam(params, ['BPM', 'TEMPO_BPM', 'RATE_HZ'], 95, 165, 132) +
          12.0 * (shaped.n1 - 0.5) +
          bEn * 18.0 +
          cvin.mag * 8.0,
        85,
        180
      );
      const kickDecay = clamp(
        numParam(params, ['KICK_DECAY', 'DECAY_SEC', 'SUSTAIN_SEC'], 0.15, 1.2, 0.42) *
          (1.0 + 0.25 * (shaped.n0 - 0.5) + bTe * 0.20),
        0.12,
        1.35
      );
      const punchAmt = clamp(
        normParam(params, ['PUNCH_AMT', 'PUNCH', 'ATTACK'], 0.65) + 0.20 * (shaped.n0 - 0.5) + bEn * 0.25,
        0.05,
        1.0
      );
      const grooveDyn = clamp(
        normParam(params, ['GROOVE_DYN', 'DYNAMICS', 'CHAOS_VAR', 'FLORA_VAR'], 0.62) +
          0.25 * (shaped.n2 - 0.5) +
          bNo * 0.35,
        0.0,
        1.0
      );
      const driveAmt = clamp(
        normParam(params, ['DRIVE_AMT', 'DRIVE', 'FOLD_AMT'], 0.45) + 0.22 * (shaped.n1 - 0.5) + bTe * 0.30,
        0.0,
        1.0
      );
      const hatOpen = clamp(
        normParam(params, ['HAT_OPEN', 'DECAY', 'OPEN'], 0.35) + 0.22 * (shaped.n2 - 0.5) + bNo * 0.25,
        0.0,
        1.0
      );
      const cutoffHz = clamp(
        numParam(params, ['CUTOFF_HZ', 'TONE_LP', 'CANOPY_LP'], 600, 9000, 3600) *
          (1.0 + bTe * 0.35 + bEn * 0.15),
        400,
        12000
      );
      const space = clamp(
        normParam(params, ['SPACE', 'ROOM_SPACE', 'REVERB'], 0.34) + 0.20 * (shaped.n3 - 0.5) + bNo * 0.20,
        0.0,
        1.0
      );
      const level = clamp(
        normParam(params, ['LEVEL', 'GAIN'], 0.75) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0),
        0.0,
        1.0
      );
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({ bpm, kickHz, kickDecay, punchAmt, grooveDyn, driveAmt, hatOpen, cutoffHz, space, level });

      liveCfg = {
        bpm: smoother.get('bpm'),
        kickHz: smoother.get('kickHz'),
        kickDecay: smoother.get('kickDecay'),
        punchAmt: smoother.get('punchAmt'),
        grooveDyn: smoother.get('grooveDyn'),
        driveAmt: smoother.get('driveAmt'),
        hatOpen: smoother.get('hatOpen'),
        cutoffHz: smoother.get('cutoffHz'),
        space: smoother.get('space'),
        level: smoother.get('level'),
      };

      if (Math.abs(cv1) > 0.80) {
        pendingTrig = true;
      }
      void dt;
    },
    getTelemetry() {
      return {
        engine: 'techno_drum',
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      if (actionKey === 'KICK_TRG' || actionKey === 'PULSE_TRG' || actionKey === 'STRIKE_TRG') {
        pendingTrig = true;
      }
    },
    onGate() {
      pendingTrig = true;
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
