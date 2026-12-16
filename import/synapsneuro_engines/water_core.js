// Gemeinsamer, C++/synapsESP-freundlicher Wasser-Synthese-Kern
import { createCvShaper } from './cv_util.js';

export const TWO_PI = Math.PI * 2;

export function clamp(v, min, max) {
  return v < min ? min : (v > max ? max : v);
}

export function safe(v, fallback = 0) {
  return Number.isFinite(v) ? v : fallback;
}

export function softClip(x, ceiling = 0.90) {
  const s = safe(x, 0);
  const ax = Math.abs(s);
  const knee = ceiling * 0.72;
  if (ax <= knee) return s;
  const sign = s >= 0 ? 1 : -1;
  const over = ax - knee;
  const span = ceiling - knee;
  return sign * (knee + span * (over / (over + span)));
}

export function lpCoeff(cutHz, sr) {
  const f = clamp(cutHz, 5, sr * 0.45);
  const w = TWO_PI * f;
  return clamp(w / (sr + w), 0.0001, 0.85);
}

export function createRng(seed = 0x517cc1b7) {
  let state = (seed >>> 0) || 0x12345678;
  return {
    next01() {
      state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
      return state / 4294967296;
    },
    nextSigned() {
      return this.next01() * 2 - 1;
    }
  };
}

export function createBubbleBank(voices = 12) {
  const pool = new Array(voices);
  for (let i = 0; i < voices; i++) {
    pool[i] = {
      active: false,
      phase: 0,
      fStart: 200,
      fEnd: 260,
      pos: 0,
      step: 0.02,
      amp: 0.1,
      pan: 0.5,
      harm: 0.05
    };
  }

  return {
    spawn({ fStart, fEnd, durSec, amp, pan, harm = 0.05 }, sr, rng) {
      let slot = -1;
      let oldest = -1;
      for (let i = 0; i < voices; i++) {
        if (!pool[i].active) {
          slot = i;
          break;
        }
        if (pool[i].pos > oldest) {
          oldest = pool[i].pos;
          slot = i;
        }
      }
      if (slot < 0) return;

      const b = pool[slot];
      b.active = true;
      b.phase = rng.next01() * TWO_PI;
      b.fStart = clamp(fStart, 45, 4200);
      b.fEnd = clamp(fEnd, 45, 5200);
      b.pos = 0;
      b.step = 1 / Math.max(4, durSec * sr);
      b.amp = clamp(amp, 0.002, 0.45);
      b.pan = clamp(pan, 0.02, 0.98);
      b.harm = clamp(harm, 0, 0.4);
    },
    renderSample(invSr, outLR) {
      let l = 0;
      let r = 0;
      for (let i = 0; i < voices; i++) {
        const b = pool[i];
        if (!b.active) continue;

        // Glatte Glocken-Hüllkurve ohne harte Klicks
        const s = Math.sin(b.pos * Math.PI);
        const env = s * s;

        // Minnaert-inspirierter Frequenzverlauf
        const curFreq = b.fStart + (b.fEnd - b.fStart) * (b.pos * b.pos);
        b.phase += TWO_PI * curFreq * invSr;
        if (b.phase >= TWO_PI) b.phase -= TWO_PI;

        const sig = (Math.sin(b.phase) + b.harm * Math.sin(2 * b.phase)) * b.amp * env;
        l += sig * (1 - b.pan);
        r += sig * b.pan;

        b.pos += b.step;
        if (b.pos >= 1.0) {
          b.active = false;
        }
      }
      outLR[0] = l;
      outLR[1] = r;
    }
  };
}

let analysisRms = 0.0;
let analysisPeak = 0.0;


function _wcResolveParam(params, keys) {
  if (!params || typeof params !== 'object') return undefined;
  for (const k of keys) {
    if (k in params && params[k] != null && params[k] !== '') return params[k];
  }
  const low = Object.fromEntries(Object.entries(params).map(([k, v]) => [k.toLowerCase(), v]));
  for (const k of keys) {
    const lk = k.toLowerCase();
    if (lk in low && low[lk] != null && low[lk] !== '') return low[lk];
  }
  return undefined;
}

function extractBrainInfluence(payload = {}, params = {}) {
  const srcObj =
    (payload && (payload.brain || payload.brainState)) ||
    _wcResolveParam(params, ['brain', '_brain']) ||
    (payload && payload.nodeData && (payload.nodeData.brain || payload.nodeData.brain_state)) ||
    null;

  const e = _wcResolveParam(params, ['BRAIN_ENERGY', 'brain_energy', 'energy']);
  const t = _wcResolveParam(params, ['BRAIN_TENSION', 'brain_tension', 'stagnation']);
  const n = _wcResolveParam(params, ['BRAIN_NOVELTY', 'brain_novelty', 'novelty']);
  const b = srcObj && typeof srcObj === 'object' ? srcObj : {};

  return {
    active: Boolean(srcObj || e !== undefined || t !== undefined || n !== undefined),
    energy: clamp(Number(b.energy ?? b.coherence ?? e ?? 0.5), 0, 1),
    tension: clamp(Number(b.tension ?? b.stagnation ?? b.flux_trend ?? t ?? 0.5), 0, 1),
    novelty: clamp(Number(b.novelty ?? b.reward ?? n ?? 0.5), 0, 1),
  };
}

function extractCvinSignal(payload = {}, params = {}) {
  const rcv =
    (payload && (payload.cvin ?? payload.cvIn)) ??
    _wcResolveParam(params, ['CVIN', 'cvin', 'cv_in']) ??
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

  const rg =
    (payload && (payload.cvinGate ?? payload.cvInGate)) ??
    _wcResolveParam(params, ['CVIN_GATE', 'cvin_gate', 'cvinGate']);

  const gate =
    typeof rg === 'boolean'
      ? rg
      : typeof rg === 'number'
      ? rg > 0.5
      : typeof rg === 'string'
      ? ['1', 'true', 'on', 'high', 'gate'].includes(rg.trim().toLowerCase())
      : Math.abs(val) > 0.72;

  return { value: val, mag: clamp(Math.abs(val), 0, 1.5), gate };
}

export function wrapStreamEngine(audioCtx, out, shaperOpts, onUpdate, onGate, onSample) {
  const sr = audioCtx.sampleRate || 48000;
  const invSr = 1 / sr;
  const shapeCv = createCvShaper(shaperOpts);
  const proc = audioCtx.createScriptProcessor(2048, 0, 2);
  const masterGain = audioCtx.createGain();
  masterGain.gain.value = 1.0;
  proc.connect(masterGain);
  masterGain.connect(out);

  const bubOut = [0, 0];

  proc.onaudioprocess = (ev) => {
    const chL = ev.outputBuffer.getChannelData(0);
    const chR = ev.outputBuffer.getChannelData(1);
    const frames = chL.length;
    let rmsAcc = 0.0;
    let peakHold = 0.0;
    for (let i = 0; i < frames; i++) {
      onSample(i, sr, invSr, bubOut, chL, chR);
      const sL = Number.isFinite(chL[i]) ? chL[i] : 0.0;
      const sR = Number.isFinite(chR[i]) ? chR[i] : 0.0;
      const mono = 0.5 * (sL + sR);
      rmsAcc += mono * mono;
      const absMax = Math.max(Math.abs(sL), Math.abs(sR));
      if (absMax > peakHold) peakHold = absMax;
    }
    if (frames > 0) {
      analysisRms = Math.min(1, Math.max(0, Math.sqrt(rmsAcc / frames)));
      analysisPeak = Math.min(0.90, Math.max(peakHold, analysisPeak * 0.92));
    }
  };

  return {
    update(args = {}) {
      const params = args.params || {};
      const brain = extractBrainInfluence(args, params);
      const cvin = extractCvinSignal(args, params);
      const enriched = {
        ...args,
        cv0: (args.cv0 || 0) + cvin.value * 0.35,
        cv1: (args.cv1 || 0) + (brain.active ? (brain.energy - 0.5) * 0.45 : 0),
        cv2: (args.cv2 || 0) + (brain.active ? (brain.tension - 0.5) * 0.45 : 0),
        cv3: (args.cv3 || 0) + (brain.active ? (brain.novelty - 0.5) * 0.45 : 0),
        modAmt: Math.max(0.05, Math.min(1.5, (args.modAmt ?? 0.5) + cvin.mag * 0.20 + (brain.active ? brain.energy * 0.15 : 0))),
        brain,
        cvin,
      };
      const shaped = shapeCv(enriched);
      if (cvin.gate && !this._lastCvinGate && typeof onGate === 'function') onGate();
      this._lastCvinGate = cvin.gate;
      onUpdate(shaped, enriched);
    },
    onGate() {
      if (onGate) onGate();
    },
    getTelemetry() {
      return {
        analysis: {
          rms: Number(analysisRms.toFixed(4)),
          peak: Number(analysisPeak.toFixed(4)),
        },
        cvOut: Number(clamp(analysisRms * 1.6 - 0.3, -1, 1).toFixed(4)),
        gateOut: analysisPeak > 0.30 ? 1 : 0,
      };
    },
    destroy() {
      try { proc.disconnect(); masterGain.disconnect(); } catch (_) {}
    }
  };
}
