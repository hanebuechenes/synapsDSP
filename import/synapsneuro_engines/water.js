// Portierbar auf synapsESP: weicheres Wasser-Bett + kurze, un-quietschige Blasen-Impulse
import { createCvShaper } from './cv_util.js';

const TWO_PI = Math.PI * 2;
const BUBBLE_VOICES = 10;

function clamp(v, min, max) {
  return v < min ? min : (v > max ? max : v);
}

function safe(v, fallback = 0) {
  return Number.isFinite(v) ? v : fallback;
}

function softClip(x, ceiling = 0.90) {
  const s = safe(x, 0);
  const ax = Math.abs(s);
  const knee = ceiling * 0.72;
  if (ax <= knee) return s;
  const sign = s >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = ceiling - knee;
  return sign * (knee + span * (over / (over + span)));
}
function resolveParam(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  for (const k of keys) if (k in params && params[k] != null && params[k] !== '') return params[k];
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [String(k).toLowerCase(), v]));
  for (const k of keys) { const lk = String(k).toLowerCase(); if (lk in low && low[lk] != null && low[lk] !== '') return low[lk]; }
  return undefined;
}
function extractBrainInfluence(payload, params) {
  const raw = (payload && (payload.brain || payload.brainState)) || (params && (params.brain || params._brain)) ||
    (payload && payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) || null;
  const e = resolveParam(params, ['BRAIN_ENERGY', 'brain_energy', 'coherence']);
  const t = resolveParam(params, ['BRAIN_TENSION', 'brain_tension', 'stagnation']);
  const n = resolveParam(params, ['BRAIN_NOVELTY', 'brain_novelty', 'novelty']);
  const b = raw && typeof raw === 'object' ? raw : {};
  const clamp01 = (x) => { const v = Number(x); return !Number.isFinite(v) ? 0.5 : (v < 0 ? 0 : (v > 1 ? 1 : v)); };
  return {
    active: Boolean(raw || e !== undefined || t !== undefined || n !== undefined),
    energy: clamp01(b.energy ?? b.coherence ?? e ?? 0.5),
    tension: clamp01(b.tension ?? b.stagnation ?? b.flux_trend ?? t ?? 0.5),
    novelty: clamp01(b.novelty ?? b.reward ?? n ?? 0.5),
  };
}
function extractCvinSignal(payload, params) {
  const rcv = (payload && (payload.cvin ?? payload.cvIn)) ?? resolveParam(params, ['CVIN', 'cvin', 'cv_in']) ??
    (payload && payload.nodeData && (payload.nodeData.cvin ?? payload.nodeData.cv_in));
  let val = 0;
  if (typeof rcv === 'number' && Number.isFinite(rcv)) val = Math.abs(rcv) > 1.5 ? rcv / 5.0 : rcv;
  else if (typeof rcv === 'string' && rcv.trim()) { const x = Number(rcv); if (Number.isFinite(x)) val = Math.abs(x) > 1.5 ? x / 5.0 : x; }
  else if (rcv && typeof rcv === 'object') val = Number(rcv.value ?? rcv.cv ?? rcv.level ?? 0) || 0;
  val = Math.max(-1.5, Math.min(1.5, val));
  const rg = (payload && (payload.cvinGate ?? payload.cvInGate)) ?? resolveParam(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate']);
  const gate = typeof rg === 'boolean' ? rg : typeof rg === 'number' ? rg > 0.5 :
    typeof rg === 'string' ? ['1', 'true', 'on', 'high', 'gate'].includes(rg.trim().toLowerCase()) : Math.abs(val) > 0.72;
  return { value: val, mag: Math.min(1.5, Math.abs(val)), gate };
}


export function createEngine({ audioCtx, out }) {
  let lastCvinGate = false;
  let lastGateHigh = false;
  let analysisRms = 0.0;
  let analysisPeak = 0.0;

  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1 / sr;
  const shapeCv = createCvShaper({ slewSec: 0.35, depth: 0.45, maxLfoHz: 1.2 });

  const proc = audioCtx.createScriptProcessor(1024, 0, 2);
  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 0.85;
  proc.connect(masterGain);
  masterGain.connect(out);

  let rng = 0x9e3779b9;
  function rand01() {
    rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
    return rng / 4294967296;
  }
  function randSigned() {
    return rand01() * 2 - 1;
  }

  const bubbles = new Array(BUBBLE_VOICES);
  for (let i = 0; i < BUBBLE_VOICES; i++) {
    bubbles[i] = {
      active: false,
      phase: 0,
      freqStart: 150,
      freqEnd: 190,
      pos: 0,
      step: 0.04,
      amp: 0.08,
      pan: 0.5
    };
  }

  // Mehrstufige weiche Filterung für natürliches Wasser-Bett (ohne harsches Weißrauschen)
  let lp1 = 0;
  let lp2 = 0;
  let lpMid = 0;
  let lpHigh = 0;

  let phWave = rand01() * TWO_PI;
  let phSwirl = rand01() * TWO_PI;
  let phRipple = rand01() * TWO_PI;

  let surge = 0;
  let gateBoost = 0;
  let spawnAcc = 0;

  const p = {
    mode: 1,       // 0 = WAVES, 1 = BACH, 2 = FALLS
    flow: 0.48,
    bubbles: 0.55,
    pitch: 0.45,
    chaos: 0.40,
    swirl: 0.30,
    stereo: 0.70,
    spray: 0.14,
    level: 0.78
  };

  function spawnBubble(boost = 1.0) {
    let slot = -1;
    let maxPos = -1;
    for (let i = 0; i < BUBBLE_VOICES; i++) {
      if (!bubbles[i].active) {
        slot = i;
        break;
      }
      if (bubbles[i].pos > maxPos) {
        maxPos = bubbles[i].pos;
        slot = i;
      }
    }
    if (slot < 0) return;

    const b = bubbles[slot];
    const r = rand01();
    const pitchFactor = 0.75 + p.pitch * 0.55;

    // Kurze, weiche Wasser-Bläschen (kein langes Quietsch-Glissando)
    if (p.mode === 1) {
      // BACH: kleine, weiche Tropfen/Bläschen im 130..480 Hz Bereich
      const f0 = (135 + r * 240) * pitchFactor;
      b.freqStart = clamp(f0, 90, 520);
      b.freqEnd = clamp(f0 * (1.06 + rand01() * 0.14), 100, 620);
      const durSec = 0.012 + rand01() * 0.022;
      b.step = invSr / Math.max(0.008, durSec);
      b.amp = clamp((0.05 + rand01() * 0.06) * boost, 0.015, 0.14);
    } else if (p.mode === 2) {
      // FALLS: etwas dichtere, weiche Impulse
      const f0 = (110 + r * 220) * pitchFactor;
      b.freqStart = clamp(f0, 80, 480);
      b.freqEnd = clamp(f0 * (1.04 + rand01() * 0.12), 90, 560);
      const durSec = 0.010 + rand01() * 0.020;
      b.step = invSr / Math.max(0.008, durSec);
      b.amp = clamp((0.05 + rand01() * 0.06) * boost, 0.015, 0.14);
    } else {
      // WAVES: tiefe, weiche Wasser-Bewegungsimpulse
      const f0 = (85 + r * 130) * (0.7 + p.pitch * 0.45);
      b.freqStart = clamp(f0, 65, 320);
      b.freqEnd = clamp(f0 * (1.03 + rand01() * 0.08), 70, 380);
      const durSec = 0.022 + rand01() * 0.038;
      b.step = invSr / Math.max(0.012, durSec);
      b.amp = clamp((0.04 + rand01() * 0.05) * boost, 0.015, 0.12);
    }

    b.active = true;
    b.phase = rand01() * TWO_PI;
    b.pos = 0;
    b.pan = clamp(0.5 + randSigned() * (0.15 + p.stereo * 0.40), 0.05, 0.95);
  }

  proc.onaudioprocess = (ev) => {
    const outL = ev.outputBuffer.getChannelData(0);
    const outR = ev.outputBuffer.getChannelData(1);
    const len = outL.length;

    let waveHz = 0.12;
    let swirlHz = 0.32;
    let rippleHz = 1.6;
    let cutLow = 160;
    let cutMid = 680;
    let cutHigh = 2400;
    let lowGain = 0.24;
    let midGain = 0.16;
    let highGain = 0.07;
    let bubRate = 8.0;

    if (p.mode === 0) {
      // WAVES
      waveHz = 0.10 + p.swirl * 0.06;
      swirlHz = 0.22 + p.swirl * 0.18;
      rippleHz = 1.0 + p.chaos * 1.0;
      cutLow = 140 + p.flow * 80;
      cutMid = 480 + p.flow * 260;
      cutHigh = 1500 + p.spray * 900;
      lowGain = 0.30;
      midGain = 0.13;
      highGain = 0.04;
      bubRate = 3.0 + p.bubbles * 6.0;
    } else if (p.mode === 2) {
      // FALLS
      waveHz = 0.15 + p.swirl * 0.09;
      swirlHz = 0.42 + p.swirl * 0.30;
      rippleHz = 2.4 + p.chaos * 2.0;
      cutLow = 190 + p.flow * 110;
      cutMid = 880 + p.flow * 480;
      cutHigh = 3000 + p.spray * 1400;
      lowGain = 0.26;
      midGain = 0.22;
      highGain = 0.11;
      bubRate = 10.0 + p.bubbles * 16.0;
    } else {
      // BACH
      waveHz = 0.13 + p.swirl * 0.08;
      swirlHz = 0.36 + p.swirl * 0.25;
      rippleHz = 1.9 + p.chaos * 1.6;
      cutLow = 165 + p.flow * 90;
      cutMid = 740 + p.flow * 420;
      cutHigh = 2500 + p.spray * 1200;
      lowGain = 0.22;
      midGain = 0.18;
      highGain = 0.08;
      bubRate = 7.0 + p.bubbles * 12.0;
    }

    const incWave = TWO_PI * waveHz * invSr;
    const incSwirl = TWO_PI * swirlHz * invSr;
    const incRipple = TWO_PI * rippleHz * invSr;

    const aLow = clamp((TWO_PI * cutLow) / (sr + TWO_PI * cutLow), 0.0005, 0.35);
    const aMid = clamp((TWO_PI * cutMid) / (sr + TWO_PI * cutMid), 0.001, 0.55);
    const aHigh = clamp((TWO_PI * cutHigh) / (sr + TWO_PI * cutHigh), 0.005, 0.85);

    const surgeDecay = Math.exp(-invSr / 2.2);
    const gateDecay = Math.exp(-invSr / 0.35);
    const masterScale = clamp(p.level, 0, 1) <= 0.01 ? 0.0 : Math.pow(clamp(p.level, 0, 1), 0.72) * 1.65;

    let rmsAcc = 0;
    let peakHold = 0;
    const frames = len;
    if (typeof analysisRms === 'undefined') var analysisRms = 0;
    if (typeof analysisPeak === 'undefined') var analysisPeak = 0;
    for (let i = 0; i < len; i++) {
      phWave = (phWave + incWave) % TWO_PI;
      phSwirl = (phSwirl + incSwirl) % TWO_PI;
      phRipple = (phRipple + incRipple) % TWO_PI;

      const sWave = 0.5 + 0.5 * Math.sin(phWave);
      const sSwirl = Math.sin(phSwirl);
      const sRipple = Math.sin(phRipple);

      surge *= surgeDecay;
      gateBoost *= gateDecay;

      const flowEnv = clamp(
        0.65 + 0.25 * sWave * (0.4 + 0.6 * p.flow) + 0.10 * sSwirl * p.swirl + surge * 0.20 + gateBoost * 0.12,
        0.25,
        1.30
      );

      // Ausgewogenes Wasser-Rauschen: tiefer Körper + weiche Mitten + dezente Höhen
      const nRaw = randSigned();
      lp1 += aLow * (nRaw - lp1);
      lp2 += aLow * (lp1 - lp2);
      lpMid += aMid * (nRaw - lpMid);
      lpHigh += aHigh * (nRaw - lpHigh);

      const highBand = lpHigh - lpMid;
      const midBand = lpMid - lp2;
      const waterBed =
        (lp2 * lowGain * (1.1 + 0.3 * sWave)) +
        (midBand * midGain * (0.8 + 0.2 * sRipple)) +
        (highBand * highGain * (0.4 + 0.6 * p.spray) * (0.7 + 0.3 * sRipple));

      // Sanfte Bläschen-Impulse ohne Rattern oder Quietschen
      const rateNow = Math.max(0.5, bubRate * (0.65 + 0.45 * flowEnv) * (0.75 + 0.25 * p.chaos));
      spawnAcc += rateNow * invSr;
      if (spawnAcc >= 1.0) {
        spawnAcc -= 1.0;
        if (p.bubbles > 0.03 && rand01() < clamp(0.35 + p.bubbles * 0.55, 0.1, 0.92)) {
          spawnBubble(clamp(0.75 + flowEnv * 0.3, 0.4, 1.2));
        }
      }

      let bubL = 0;
      let bubR = 0;
      for (let bIdx = 0; bIdx < BUBBLE_VOICES; bIdx++) {
        const b = bubbles[bIdx];
        if (!b.active) continue;

        // Glatter Sinus-Envelope ohne harte Kanten oder Obertöne
        const sEnv = Math.sin(b.pos * Math.PI);
        const env = sEnv * sEnv;
        const curFreq = b.freqStart + (b.freqEnd - b.freqStart) * b.pos;
        b.phase = (b.phase + TWO_PI * curFreq * invSr) % TWO_PI;

        const sig = Math.sin(b.phase) * b.amp * env;
        bubL += sig * (1 - b.pan);
        bubR += sig * b.pan;

        b.pos += b.step;
        if (b.pos >= 1.0) {
          b.active = false;
        }
      }

      const pan = clamp(0.5 + sSwirl * 0.20 * p.stereo, 0.1, 0.9);
      const bedL = waterBed * flowEnv * (1 - pan * 0.3) + bubL;
      const bedR = waterBed * flowEnv * (0.7 + pan * 0.3) + bubR;

      const _yL = softClip(bedL * masterScale, 0.90);
      const _yR = softClip(bedR * masterScale, 0.90);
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

  return {
    getTelemetry() {
      return {
        engine: 'water',
        analysis: {
          rms: Number((typeof analysisRms !== 'undefined' ? analysisRms : 0).toFixed(4)),
          peak: Number((typeof analysisPeak !== 'undefined' ? analysisPeak : 0).toFixed(4)),
        },
        cvOut: 0,
        gateOut: 0,
      };
    },
    update(payload = {}) {
      const { now, f0 = 110, cv0 = 0, cv1 = 0, cv2 = 0, cv3 = 0, modAmt = 0.5 } = (payload || {});
      const _brain = (typeof extractBrainInfluence === 'function') ? extractBrainInfluence(payload, payload) : null;
      const _bEn = (_brain && _brain.active) ? ((_brain.energy - 0.5) * 0.35) : 0;
      const _bTe = (_brain && _brain.active) ? ((_brain.tension - 0.5) * 0.30) : 0;
      const _bNo = (_brain && _brain.active) ? ((_brain.novelty - 0.5) * 0.30) : 0;
      const { n0, n1, n2, n3 } = shapeCv({ now, cv0, cv1, cv2, cv3, modAmt });
      const fNorm = clamp((safe(f0, 110) - 45) / (660 - 45), 0, 1);

      if (f0 < 85) p.mode = 0;
      else if (f0 > 240) p.mode = 2;
      else p.mode = 1;

      p.flow = clamp(0.25 + n0 * 0.55 + (fNorm - 0.5) * 0.20, 0.05, 0.95);
      p.bubbles = clamp(0.30 + n1 * 0.55, 0.05, 0.90);
      p.pitch = clamp(0.25 + fNorm * 0.45 + (n2 - 0.5) * 0.30, 0.05, 0.90);
      p.chaos = clamp(0.20 + n2 * 0.50, 0.05, 0.85);
      p.swirl = clamp(0.15 + n2 * 0.45, 0.05, 0.80);
      p.stereo = clamp(0.50 + n3 * 0.45, 0.10, 1.00);
      p.spray = clamp(0.08 + n3 * 0.25, 0.0, 0.45);
      p.level = clamp(0.68 + n0 * 0.25, 0.30, 1.00);
    },
    onGate() {
      surge = Math.max(surge, 0.35);
      gateBoost = Math.min(1.0, gateBoost + 0.30);
      spawnBubble(1.0);
    },
    destroy() {
      try { proc.disconnect(); masterGain.disconnect(); } catch (_) {}
    }
  };
}
