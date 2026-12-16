import { createCvShaper, createParamSmoother } from './cv_util.js';

// Elektrostatik- & Hochspannungs-Klangwelt:
// Kondensator-Aufladung, Korona-Entladungen, Funken-Knistern, Netz-/Trafo-Brummen & weites Stereo-Echo
const TWO_PI = Math.PI * 2;
const PARAM_KEYS = ['chargeRt', 'coronaHz', 'sparkDens', 'humAmt', 'arcDecay', 'sparkLvl', 'echoFb', 'hpHz', 'space', 'stereoW', 'level'];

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

function rand01() {
  return Math.random();
}

function randSigned() {
  return Math.random() * 2.0 - 1.0;
}

function softClip(x, lim = 0.78) {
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
  if (!Number.isFinite(n)) return fallback;
  return clamp(n, min, max);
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
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1.0 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.025, depth: 0.35, maxLfoHz: 2.0 });

  let lastCvinGate = false;
  let lastGateHigh = false;
  let rmsAcc = 0.0;
  let peakHold = 0.0;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const smoother = createParamSmoother(
    {
      chargeRt: 0.50,
      coronaHz: 520,
      sparkDens: 0.55,
      humAmt: 0.35,
      arcDecay: 0.45,
      sparkLvl: 0.55,
      echoFb: 0.42,
      hpHz: 38,
      space: 0.58,
      stereoW: 0.78,
      level: 0.72,
    },
    0.01
  );

  const bufSize = 2048;
  const proc = audioCtx.createScriptProcessor(bufSize, 0, 2);

  const echoLen = Math.max(24576, Math.floor(sr * 1.35));
  const echoL = new Float32Array(echoLen);
  const echoR = new Float32Array(echoLen);
  let echoIdx = 0;

  let charge = 0.25;
  let arcEnv = 0.7;
  let burstEnv = 0.5;
  let humPhase = 0.0;
  let hum2Phase = 0.7;
  let coronaPhase = 0.0;
  let driftPhase = 0.0;

  let lpL = 0.0;
  let lpR = 0.0;
  let hpL = 0.0;
  let hpR = 0.0;

  function triggerArc(strength = 1.0) {
    const s = clamp(strength, 0.2, 1.3);
    arcEnv = clamp(Math.max(arcEnv * 0.25, s), 0.2, 1.0);
    burstEnv = clamp(Math.max(burstEnv * 0.3, s * 0.95), 0.15, 1.0);
    charge = 0.04;
  }

  triggerArc(0.95);

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const frames = outL.length;
    const blockSec = frames * invSr;

    for (const k of PARAM_KEYS) {
      smoother.stepSample(k, blockSec, 0.01);
    }

    const chargeRt = clamp(smoother.get('chargeRt'), 0.0, 1.0);
    const coronaHz = clamp(smoother.get('coronaHz'), 80.0, 1400.0);
    const sparkDens = clamp(smoother.get('sparkDens'), 0.0, 1.0);
    const humAmt = clamp(smoother.get('humAmt'), 0.0, 1.0);
    const arcDecayNorm = clamp(smoother.get('arcDecay'), 0.0, 1.0);
    const sparkLvl = clamp(smoother.get('sparkLvl'), 0.0, 1.0);
    const echoFbNorm = clamp(smoother.get('echoFb'), 0.0, 1.0);
    const hpHzVal = clamp(smoother.get('hpHz'), 20.0, 260.0);
    const space = clamp(smoother.get('space'), 0.0, 1.0);
    const stereoW = clamp(smoother.get('stereoW'), 0.0, 1.0);
    const level = clamp(smoother.get('level'), 0.0, 1.0);
      if (level <= 0.005) { level = 0; }

    // Kondensator-Aufladung bis zum Überschlag (gesteuert durch CHARGE_RT)
    const chargeRate = 0.12 + Math.pow(chargeRt, 1.15) * 3.6;
    charge += blockSec * chargeRate;
    if (charge >= 1.0) {
      triggerArc(0.55 + 0.45 * charge);
    }

    driftPhase = wrapTwoPi(driftPhase + TWO_PI * (0.08 + chargeRt * 0.9) * blockSec);
    const drift = Math.sin(driftPhase);

    const humInc = TWO_PI * 100.0 * invSr;
    const hum2Inc = TWO_PI * (50.0 + 1.5 * drift) * invSr;
    const arcFreq = clamp(coronaHz * (0.75 + 0.65 * charge + 0.25 * drift), 60.0, 3200.0);
    const arcInc = TWO_PI * arcFreq * invSr;

    const arcDecay = Math.exp(-blockSec / Math.max(0.02 + arcDecayNorm * 0.34, 0.015));
    const burstDecay = Math.exp(-blockSec / Math.max(0.015 + sparkDens * 0.20, 0.012));

    const lpHz = clamp(900.0 + sparkDens * 7500.0 + arcEnv * 2800.0, 400.0, 11000.0);
    const lpAlpha = clamp((TWO_PI * lpHz) / (sr + TWO_PI * lpHz), 0.02, 0.92);
    const hpAlpha = clamp(TWO_PI * hpHzVal * invSr, 0.001, 0.18);

    const tapL = Math.floor(clamp(sr * (0.04 + 0.32 * space), 24, echoLen - 32));
    const tapR = Math.floor(clamp(sr * (0.075 + 0.44 * space), 24, echoLen - 32));
    const fb = clamp(space * (0.14 + 0.24 * echoFbNorm + 0.22 * chargeRt), 0.0, 0.64);
    const wet = clamp(space * 0.62, 0.0, 0.65);
    const dry = 1.0 - 0.15 * wet;
    const sideGain = 0.1 + stereoW * 1.65;
    const outGain = (typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72))) <= 0.01 ? 0.0 : Math.pow(clamp(typeof levelNorm === 'number' ? levelNorm : (typeof level === 'number' ? level : (typeof cfg !== 'undefined' && cfg && cfg.level !== undefined ? cfg.level : 0.72)), 0, 1), 0.72) * 1.65;

    for (let i = 0; i < frames; i++) {
      humPhase = wrapTwoPi(humPhase + humInc);
      hum2Phase = wrapTwoPi(hum2Phase + hum2Inc);
      coronaPhase = wrapTwoPi(coronaPhase + arcInc);

      arcEnv *= arcDecay;
      burstEnv *= burstDecay;

      // 1) Netz- & Trafo-Brummen (HUM_AMT)
      const humRaw = Math.sin(humPhase) * 0.7 + Math.sin(hum2Phase) * 0.3;
      const hum = softClip(humRaw * (1.0 + humAmt * 2.5), 0.7) * (0.05 + 0.55 * humAmt);

      // 2) Funken & statisches Knistern (SPARK_DENS + Aufladung)
      const sparkProb = (0.0005 + Math.pow(sparkDens, 1.2) * 0.032) * (0.35 + 0.65 * charge + 0.5 * burstEnv);
      const spark = rand01() < sparkProb
        ? randSigned() * (0.35 + 0.65 * rand01()) * (0.20 + 1.05 * sparkLvl)
        : 0.0;
      const staticNoise = randSigned() * (0.02 + 0.26 * sparkLvl * (0.3 + 0.7 * burstEnv));

      // 3) Korona-Entladung & Auflade-Spannung (CORONA_HZ + CHARGE_RT)
      const coronaWave = Math.sin(coronaPhase + hum * 3.5);
      const corona = softClip(coronaWave * (0.2 + 0.8 * arcEnv + 0.35 * charge), 0.75) * (0.18 + 0.45 * arcEnv);

      const sigL = hum + corona + spark + staticNoise;
      const sigR = hum * 0.92 - corona * 0.85 - spark * 0.92 + staticNoise * (0.85 + 0.3 * drift);

      lpL += lpAlpha * (sigL - lpL);
      lpR += lpAlpha * (sigR - lpR);

      hpL += hpAlpha * (lpL - hpL);
      hpR += hpAlpha * (lpR - hpR);

      const fL = lpL - hpL * 0.4;
      const fR = lpR - hpR * 0.4;

      const mid = 0.5 * (fL + fR);
      const side = 0.5 * (fL - fR) * sideGain;
      const sL = mid + side;
      const sR = mid - side;

      const dL = echoL[(echoIdx - tapL + echoLen) % echoLen] || 0.0;
      const dR = echoR[(echoIdx - tapR + echoLen) % echoLen] || 0.0;

      echoL[echoIdx] = softClip(sL * 0.52 + dR * fb, 0.72);
      echoR[echoIdx] = softClip(sR * 0.52 + dL * fb, 0.72);
      echoIdx = (echoIdx + 1) % echoLen;

      const mixL = sL * dry + dL * wet;
      const mixR = sR * dry + dR * wet;

      const sOutL = softClip(mixL * outGain, 0.90);
      const sOutR = softClip(mixR * outGain, 0.90);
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
      const { now, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, gate = 0, modAmt = 0.5, params = {} } = payload;
      const brain = extractBrainInfluence(payload, params);
      const cvin = extractCvinSignal(payload, params);
      if (cvin.gate && !lastCvinGate && typeof triggerArc === 'function') {
        triggerArc(clamp(0.85 + cvin.mag * 0.35, 0.5, 1.35));
      }
      lastCvinGate = cvin.gate;
      const bEn = brain.active ? (brain.energy - 0.5) * 0.35 : 0;
      const bTe = brain.active ? (brain.tension - 0.5) * 0.30 : 0;
      const bNo = brain.active ? (brain.novelty - 0.5) * 0.30 : 0;
      const effCv0 = clamp(cv0 + cvin.value * 0.35, -1.5, 1.5);
      const effCv1 = clamp(cv1 + (brain.active ? (brain.energy - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv2 = clamp(cv2 + (brain.active ? (brain.tension - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effCv3 = clamp(cv3 + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0), -1.5, 1.5);
      const effMod = clamp((modAmt + cvin.mag * 0.15 + (brain.active ? brain.energy * 0.10 : 0)) * 0.35, 0, 0.45);
      const shaped = shapeCv({ now, cv0: effCv0, cv1: effCv1, cv2: effCv2, cv3: effCv3, modAmt: effMod });

      const chargeRt = clamp(normParam(params, ['CHARGE_RT', 'charge_rt', 'chargeRt'], 0.50) + 0.10 * (shaped.n1 - 0.5) + bEn * 0.25, 0.0, 1.0);
      const coronaHz = clamp(
        numParam(params, ['CORONA_HZ', 'corona_hz', 'coronaHz'], 80, 1400, 520) *
          Math.pow(2, clamp(effCv0 * 0.30 * shaped.amt + bTe * 0.20 + cvin.value * 0.10, -0.5, 0.5)),
        60,
        1800
      );
      const sparkDens = clamp(normParam(params, ['SPARK_DENS', 'spark_dens', 'sparkDens'], 0.55) + 0.10 * (shaped.n2 - 0.5) + bTe * 0.25 + cvin.mag * 0.12, 0.0, 1.0);
      const humAmt = clamp(normParam(params, ['HUM_AMT', 'hum_amt', 'humAmt'], 0.35) + bEn * 0.15, 0.0, 1.0);
      const arcDecay = clamp(normParam(params, ['ARC_DECAY', 'arc_decay', 'arcDecay'], 0.45) + bTe * 0.12, 0.0, 1.0);
      const sparkLvl = clamp(normParam(params, ['SPARK_LVL', 'spark_lvl', 'sparkLvl'], 0.55) + cv2 * 0.12 + bTe * 0.12, 0.0, 1.0);
      const echoFb = clamp(normParam(params, ['ECHO_FB', 'echo_fb', 'echoFb'], 0.42) + bNo * 0.10, 0.0, 1.0);
      const hpHz = clamp(numParam(params, ['HP_HZ', 'hp_hz', 'hpHz'], 20, 260, 38) * (1.0 + bTe * 0.10), 20, 260);
      const space = clamp(normParam(params, ['SPACE', 'space'], 0.58) + 0.10 * (shaped.n3 - 0.5) + bNo * 0.20, 0.0, 1.0);
      const stereoW = clamp(normParam(params, ['STEREO_W', 'stereo_w', 'stereoW'], 0.78) + bNo * 0.15, 0.0, 1.0);
      const level = clamp(normParam(params, ['LEVEL', 'level'], 0.72) + (brain.active ? (brain.energy - 0.5) * 0.12 : 0), 0.0, 1.0);
      if (level <= 0.005) { level = 0; }

      smoother.setTargets({ chargeRt, coronaHz, sparkDens, humAmt, arcDecay, sparkLvl, echoFb, hpHz, space, stereoW, level });

      const gateHigh = Number(gate) > 0.5 || Boolean(cvin.gate);
      if (gateHigh && !lastGateHigh) {
        triggerArc(1.05);
      }
      lastGateHigh = gateHigh;

      if (Math.abs(effCv1) > 0.8) {
        triggerArc(1.0);
      }
    },
    getTelemetry() {
      return {
        engine: 'elektro_statik',
        charge: Number(clamp(charge, 0, 1).toFixed(4)),
        arcEnv: Number(clamp(arcEnv, 0, 1).toFixed(4)),
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
          charge: Number(clamp(charge, 0, 1).toFixed(4)),
        },
        cvOut: Number(clamp((charge * 2.0 - 1.0) * 0.6 + arcEnv * 0.4, -1, 1).toFixed(4)),
        gateOut: arcEnv > 0.55 ? 1 : 0,
      };
    },
    onAction(actionKey) {
      const k = String(actionKey || '').trim().toUpperCase();
      if (!k || k === 'ARC_TRG' || k === 'ARC' || k === 'PULSE' || k === 'TRIG' || k === 'FILL' || k === 'SWELL' || k === 'SHIFT') {
        triggerArc(1.15);
      }
    },
    onGate() {
      triggerArc(1.05);
    },
    destroy() {
      try {
        proc.onaudioprocess = null;
        proc.disconnect();
      } catch (_) {}
    },
  };
}
