/* ============================================================================
 * app.js — BX71-7020 WebHID 512B & 本机引擎双通道上位机主控
 *
 * 物理职责：
 *   1. 双传输适配：
 *      - WebHID 模式：直连 BX71 Linux /dev/hidg0 (512 字节 High-Speed Custom HID)，
 *        复用 ADS1115_TestProject 的 START/STOP/KEEPALIVE + token 机制。
 *      - 本机引擎模式：通过 server.mjs 的 /api/rpc 调取 bx71_daemon --tcp 17171，
 *        脱离硬件即可端到端验证 C++ 双精度扫频与 DDS 32-bit PINC 仿真模型。
 *   2. 示波器物理渲染：
 *      - 软件上升沿过零触发锁相（消除连续刷新时的波形左右漂移）；
 *      - 汉宁窗 Radix-2 FFT（幅值按相干增益归一，使满幅度正弦波峰值严格等于 0.00 dBFS）。
 *   3. 连续扫频分析：
 *      - 同时兼容 WebHID 512B SWEEP_CHUNK 紧凑曲线包与本机引擎完整 measure JSON。
 * ============================================================================ */

import { HID } from './hid-protocol.js';
import { HidConnection } from './hid-transport.js';

const DDS_CLK_HZ = 50_000_000;
const WAVE_NAMES = ['SINE', 'SQUARE', 'TRIANGLE', 'SAWTOOTH'];

const $ = id => document.getElementById(id);

const ui = {
  connBadge: $('connBadge'),
  fpsBadge: $('fpsBadge'),
  btnWebHid: $('btnWebHid'),
  btnLocalRpc: $('btnLocalRpc'),
  btnDisconnect: $('btnDisconnect'),
  tabDds: $('tabDds'),
  tabSweep: $('tabSweep'),
  panelDds: $('panelDds'),
  panelSweep: $('panelSweep'),
  waveSelect: $('waveSelect'),
  freqInput: $('freqInput'),
  freqSlider: $('freqSlider'),
  gainSlider: $('gainSlider'),
  gainLabel: $('gainLabel'),
  fsSelect: $('fsSelect'),
  samplesSelect: $('samplesSelect'),
  loopbackSelect: $('loopbackSelect'),
  chkStream: $('chkStream'),
  chkTrigger: $('chkTrigger'),
  btnApplyDds: $('btnApplyDds'),
  btnSingleCap: $('btnSingleCap'),
  formulaText: $('formulaText'),
  mFreq: $('mFreq'),
  mPinc: $('mPinc'),
  mSpc: $('mSpc'),
  mNyquist: $('mNyquist'),
  mPeak: $('mPeak'),
  mVpp: $('mVpp'),
  mLink: $('mLink'),
  mFrame: $('mFrame'),
  timeMeta: $('timeMeta'),
  fftMeta: $('fftMeta'),
  scopeCanvas: $('scopeCanvas'),
  fftCanvas: $('fftCanvas'),
  sweepType: $('sweepType'),
  swStart: $('swStart'),
  swStop: $('swStop'),
  swDur: $('swDur'),
  swLevel: $('swLevel'),
  swRate: $('swRate'),
  swPoints: $('swPoints'),
  swCh2Delay: $('swCh2Delay'),
  swCh2Gain: $('swCh2Gain'),
  btnRunSweep: $('btnRunSweep'),
  swMCh1Delay: $('swMCh1Delay'),
  swMCh1Ms: $('swMCh1Ms'),
  swMCh2Delay: $('swMCh2Delay'),
  swMCh2Ms: $('swMCh2Ms'),
  swMCh2Gain: $('swMCh2Gain'),
  swMCh1Gain: $('swMCh1Gain'),
  swMTime: $('swMTime'),
  swMPts: $('swMPts'),
  swSubView: $('swSubView'),
  swGainCanvas: $('swGainCanvas'),
  swPhaseCanvas: $('swPhaseCanvas'),
  logLine: $('logLine')
};

const state = {
  mode: 'none', // 'none' | 'webhid' | 'rpc'
  hidConn: null,
  reqId: 1,
  pendingAck: new Map(),
  pendingSweep: new Map(),
  streamTimer: null,
  capturing: false,
  frameCount: 0,
  fpsWindowStart: performance.now(),
  fpsFrames: 0,
  lastWaveFrame: null,
  lastSweep: null,
  activeTab: 'dds'
};

function log(msg) {
  const ts = new Date().toLocaleTimeString('zh-CN', { hour12: false });
  ui.logLine.textContent = `[${ts}] ${msg}`;
}

function fmtFreq(hz) {
  if (!Number.isFinite(hz)) return '--';
  if (hz >= 1e6) return `${(hz / 1e6).toFixed(4)} MHz`;
  if (hz >= 1e3) return `${(hz / 1e3).toFixed(2)} kHz`;
  return `${hz.toFixed(2)} Hz`;
}

function fmtTime(sec) {
  if (sec < 1e-6) return `${(sec * 1e9).toFixed(1)} ns`;
  if (sec < 1e-3) return `${(sec * 1e6).toFixed(2)} µs`;
  return `${(sec * 1e3).toFixed(2)} ms`;
}

function decodeBase64Bytes(b64) {
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
  return bytes;
}

function decodeI16Base64(b64) {
  const bytes = decodeBase64Bytes(b64);
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const out = new Int16Array(bytes.byteLength >> 1);
  for (let i = 0; i < out.length; i++) out[i] = dv.getInt16(i * 2, true);
  return out;
}

function decodeF64Base64(b64) {
  const bytes = decodeBase64Bytes(b64);
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const out = new Float64Array(bytes.byteLength >> 3);
  for (let i = 0; i < out.length; i++) out[i] = dv.getFloat64(i * 8, true);
  return out;
}

function unpackTrace(traceObj) {
  if (!traceObj || !traceObj.X || !traceObj.Y) return null;
  const x = typeof traceObj.X === 'string' ? decodeF64Base64(traceObj.X) : Float64Array.from(traceObj.X);
  const y = typeof traceObj.Y === 'string' ? decodeF64Base64(traceObj.Y) : Float64Array.from(traceObj.Y);
  return { x, y };
}

/* ==================== 信号处理：触发与 Hann FFT ==================== */

/* 软件上升沿过零触发：在前半帧中寻找首个由负到正穿越 0 的采样点 */
function findRisingTrigger(samples) {
  const limit = Math.max(2, samples.length >> 1);
  for (let i = 1; i < limit; i++) {
    if (samples[i - 1] < 0 && samples[i] >= 0) return i;
  }
  return 0;
}

/* 浏览器端 Radix-2 Cooley-Tukey 实信号 Hann 窗频谱（与 libbx71_hw 的 dBFS 口径一致） */
function computeHannSpectrumDbfs(int16Samples) {
  let n = 1;
  while ((n << 1) <= int16Samples.length) n <<= 1;
  const re = new Float64Array(n);
  const im = new Float64Array(n);
  const twoPi = 2 * Math.PI;
  for (let i = 0; i < n; i++) {
    const w = 0.5 * (1 - Math.cos((twoPi * i) / n));
    re[i] = (int16Samples[i] / 32768.0) * w;
  }
  // 位反转置换
  for (let i = 1, j = 0; i < n; i++) {
    let bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      const tr = re[i]; re[i] = re[j]; re[j] = tr;
    }
  }
  // 蝶形运算
  for (let len = 2; len <= n; len <<= 1) {
    const half = len >> 1;
    const ang = -twoPi / len;
    const wLenR = Math.cos(ang);
    const wLenI = Math.sin(ang);
    for (let i = 0; i < n; i += len) {
      let wR = 1.0, wI = 0.0;
      for (let j = 0; j < half; j++) {
        const uR = re[i + j], uI = im[i + j];
        const vR = re[i + j + half] * wR - im[i + j + half] * wI;
        const vI = re[i + j + half] * wI + im[i + j + half] * wR;
        re[i + j] = uR + vR;
        im[i + j] = uI + vI;
        re[i + j + half] = uR - vR;
        im[i + j + half] = uI - vI;
        const nextR = wR * wLenR - wI * wLenI;
        wI = wR * wLenI + wI * wLenR;
        wR = nextR;
      }
    }
  }
  // 单边幅度 dBFS：Hann 窗相干增益 0.5，双边转单边 ×2，故除以 (N * 0.25)
  const scale = 1.0 / (n * 0.25);
  const out = new Float64Array((n >> 1) + 1);
  for (let k = 0; k < out.length; k++) {
    const mag = Math.hypot(re[k], im[k]) * (k === 0 || k === (n >> 1) ? scale * 0.5 : scale);
    out[k] = mag > 1e-9 ? 20 * Math.log10(mag) : -180.0;
  }
  return out;
}

/* ==================== 传输层：WebHID 512B & /api/rpc ==================== */

async function rpcCall(op, payload) {
  const res = await fetch(`/api/rpc?op=${encodeURIComponent(op)}`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(payload || {})
  });
  const data = await res.json();
  if (!res.ok || data.error) throw new Error(data.error || `HTTP ${res.status}`);
  return data;
}

function sendHidCommandWaitAck(verbWithArgs, timeoutMs = 4000) {
  if (!state.hidConn) return Promise.reject(new Error('WebHID 未连接'));
  const id = state.reqId++;
  const text = `${verbWithArgs.replace('__ID__', String(id))}\n`;
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      state.pendingAck.delete(id);
      reject(new Error(`HID 命令 #${id} 等待 ACK 超时`));
    }, timeoutMs);
    state.pendingAck.set(id, { resolve, reject, timer });
    state.hidConn.sendCommand(text).catch(err => {
      clearTimeout(timer);
      state.pendingAck.delete(id);
      reject(err);
    });
  });
}

function setConnectionUi(mode, label, cls) {
  state.mode = mode;
  ui.connBadge.textContent = label;
  ui.connBadge.className = `badge ${cls}`;
  const connected = mode !== 'none';
  ui.btnWebHid.disabled = connected;
  ui.btnLocalRpc.disabled = connected;
  ui.btnDisconnect.disabled = !connected;
  ui.btnApplyDds.disabled = !connected;
  ui.btnSingleCap.disabled = !connected;
  ui.btnRunSweep.disabled = !connected;
  if (!connected) {
    stopStreamLoop();
    ui.fpsBadge.textContent = '0.0 FPS';
  }
}

async function connectWebHid() {
  if (!('hid' in navigator)) {
    log('当前浏览器不支持 WebHID，请使用 Chrome 或 Edge 打开 http://127.0.0.1:8765');
    return;
  }
  try {
    const devices = await navigator.hid.requestDevice({
      filters: [{
        vendorId: HID.vendorId,
        productId: HID.productId,
        usagePage: HID.usagePage,
        usage: HID.usage
      }]
    });
    if (!devices.length) return;
    const dev = devices[0];
    if (!dev.opened) await dev.open();

    const conn = new HidConnection(dev, navigator.hid, {
      onAck(ack) {
        const waiter = state.pendingAck.get(ack.reqId);
        if (waiter) {
          clearTimeout(waiter.timer);
          state.pendingAck.delete(ack.reqId);
          if (ack.ok) waiter.resolve(ack);
          else waiter.reject(new Error(ack.detail || ack.raw));
        }
      },
      onWaveFrame(frame) {
        handleIncomingWaveFrame({
          ...frame,
          spectrumDbfs: computeHannSpectrumDbfs(frame.samples),
          transport: `WebHID 512B (${Math.ceil(frame.samples.length / HID.waveSamplesPerChunk)} 包)`
        });
      },
      onSweepResult({ reqId, data }) {
        const waiter = state.pendingSweep.get(reqId);
        if (waiter) {
          clearTimeout(waiter.timer);
          state.pendingSweep.delete(reqId);
          waiter.resolve(data);
        } else {
          renderSweepData(data, 0);
        }
      },
      onInvalid(err) {
        log(`收到异常 HID 报告: ${err.message}`);
      },
      onDisconnect(err) {
        log(`USB 连接中断: ${err.message}`);
        disconnectAll();
      }
    });

    await conn.start();
    state.hidConn = conn;
    const caps = await sendHidCommandWaitAck('CAPS,__ID__');
    const isHw = caps.detail.includes('HW=1');
    setConnectionUi('webhid', isHw ? 'WebHID 512B · PL硬件' : 'WebHID 512B · 板端仿真', isHw ? 'badge-ok' : 'badge-sim');
    log(`WebHID 已连接 (${dev.productName || 'BX71'}) · ${caps.detail}`);
    await applyDdsConfig();
    if (ui.chkStream.checked) startStreamLoop();
  } catch (err) {
    log(`WebHID 连接失败: ${err.message}`);
    await disconnectAll();
  }
}

async function connectLocalRpc() {
  try {
    const caps = await rpcCall('capabilities', {});
    const isHw = !caps.Capabilities?.SimulatedBackend;
    setConnectionUi('rpc', isHw ? '本机引擎 · PL硬件' : '本机引擎 · SIM仿真', isHw ? 'badge-ok' : 'badge-sim');
    log(`已连接本机 bx71_daemon (${caps.Engine}, PL=0x${(caps.PlVersion || 0).toString(16)})`);
    await applyDdsConfig();
    if (ui.chkStream.checked) startStreamLoop();
  } catch (err) {
    log(`本机引擎连接失败: ${err.message}`);
  }
}

async function disconnectAll() {
  stopStreamLoop();
  for (const [, w] of state.pendingAck) { clearTimeout(w.timer); w.reject(new Error('连接已断开')); }
  state.pendingAck.clear();
  for (const [, w] of state.pendingSweep) { clearTimeout(w.timer); w.reject(new Error('连接已断开')); }
  state.pendingSweep.clear();
  if (state.hidConn) {
    const c = state.hidConn;
    state.hidConn = null;
    try { await c.close(); } catch {}
  }
  setConnectionUi('none', '未连接', 'badge-idle');
}

/* ==================== DDS 控制与采集 ==================== */

function readDdsUiParams() {
  const wave = ui.waveSelect.value;
  const freqHz = Math.max(1, Math.min(1_000_000, Number(ui.freqInput.value) || 1000));
  const gain = Math.max(0.05, Math.min(1.0, Number(ui.gainSlider.value) || 0.8));
  const sampleRateHz = Number(ui.fsSelect.value) || 50_000_000;
  const samples = Number(ui.samplesSelect.value) || 2048;
  const loopbackSel = Number(ui.loopbackSelect.value) || 0;
  return { wave, freqHz, gain, sampleRateHz, samples, loopbackSel };
}

function updateFormulaPreview(p, actualFreqHz, pinc, sampleRateHz, sampleDiv) {
  const gainQ15 = Math.round(p.gain * 32767);
  const chunks = Math.ceil(p.samples / HID.waveSamplesPerChunk);
  const spc = actualFreqHz > 0 ? sampleRateHz / actualFreqHz : 0;
  ui.formulaText.innerHTML =
    `f_out = 50 MHz × ${pinc} / 2³² = <b>${fmtFreq(actualFreqHz)}</b><br>` +
    `F_s   = 50 MHz / ${sampleDiv} = <b>${fmtFreq(sampleRateHz)}</b> (每周期 ${spc.toFixed(1)} 点)<br>` +
    `幅度  = ${p.gain.toFixed(2)} FS → Q1.15 = <b>${gainQ15}</b> (峰值码字 ±${gainQ15})<br>` +
    `单帧  = ${p.samples} × 2 B = ${p.samples * 2} B → <b>${chunks} 包 512B HID</b>`;
}

async function applyDdsConfig() {
  if (state.mode === 'none') return;
  const p = readDdsUiParams();
  if (p.freqHz >= p.sampleRateHz * 0.45) {
    log(`提示：目标频率 ${fmtFreq(p.freqHz)} 接近或超过当前采样率 ${fmtFreq(p.sampleRateHz)} 的奈奎斯特极限，建议调高 F_s`);
  }
  try {
    if (state.mode === 'webhid') {
      const ack = await sendHidCommandWaitAck(
        `DDS,__ID__,${p.wave},${p.freqHz.toFixed(2)},${p.gain.toFixed(4)},${p.sampleRateHz},${p.loopbackSel}`
      );
      const pinc = Math.round((p.freqHz / DDS_CLK_HZ) * 4294967296);
      const div = Math.max(1, Math.round(DDS_CLK_HZ / p.sampleRateHz));
      updateFormulaPreview(p, (pinc * DDS_CLK_HZ) / 4294967296, pinc, Math.round(DDS_CLK_HZ / div), div);
      log(`DDS 已更新 (WebHID): ${ack.detail}`);
    } else if (state.mode === 'rpc') {
      const r = await rpcCall('dds_set', {
        Wave: p.wave,
        FrequencyHz: p.freqHz,
        Gain: p.gain,
        SampleRateHz: p.sampleRateHz,
        LoopbackSel: p.loopbackSel
      });
      updateFormulaPreview(p, r.ActualFreqHz, r.Pinc, r.SampleRateHz, r.SampleDiv);
      log(`DDS 已更新: ${r.Wave} ${fmtFreq(r.ActualFreqHz)}, PINC=${r.Pinc}, Fs=${fmtFreq(r.SampleRateHz)}`);
    }
    await captureOneFrame();
  } catch (err) {
    log(`DDS 配置失败: ${err.message}`);
  }
}

async function captureOneFrame() {
  if (state.mode === 'none' || state.capturing) return;
  state.capturing = true;
  const p = readDdsUiParams();
  try {
    if (state.mode === 'webhid') {
      await sendHidCommandWaitAck(`CAP,__ID__,${p.samples}`);
    } else if (state.mode === 'rpc') {
      const r = await rpcCall('dds_capture', { Samples: p.samples, IncludeSpectrum: true });
      const samples = decodeI16Base64(r.SamplesI16Base64);
      const spec = r.SpectrumDbfsBase64
        ? decodeF64Base64(r.SpectrumDbfsBase64)
        : computeHannSpectrumDbfs(samples);
      handleIncomingWaveFrame({
        frameId: ++state.frameCount,
        waveType: r.WaveType,
        hardware: r.HardwareAccelerated,
        sampleRateHz: r.SampleRateHz,
        pinc: r.Pinc,
        actualFreqHz: r.ActualFreqHz,
        samples,
        spectrumDbfs: spec,
        transport: `RPC ${r.CaptureMs.toFixed(2)} ms (${r.HardwareAccelerated ? 'PL-DMA' : 'SIM'})`
      });
    }
  } catch (err) {
    log(`采集失败: ${err.message}`);
    if (state.mode === 'rpc') stopStreamLoop();
  } finally {
    state.capturing = false;
  }
}

function startStreamLoop() {
  stopStreamLoop();
  if (state.mode === 'none' || !ui.chkStream.checked) return;
  state.streamTimer = setInterval(() => {
    if (state.activeTab === 'dds' && !state.capturing) captureOneFrame();
  }, 85);
}

function stopStreamLoop() {
  if (state.streamTimer) {
    clearInterval(state.streamTimer);
    state.streamTimer = null;
  }
}

function handleIncomingWaveFrame(frame) {
  state.lastWaveFrame = frame;
  state.fpsFrames++;
  const now = performance.now();
  if (now - state.fpsWindowStart >= 1000) {
    const fps = (state.fpsFrames * 1000) / (now - state.fpsWindowStart);
    ui.fpsBadge.textContent = `${fps.toFixed(1)} FPS`;
    state.fpsFrames = 0;
    state.fpsWindowStart = now;
  }

  // 计算峰峰值与频谱主峰
  let mn = 32767, mx = -32768;
  for (let i = 0; i < frame.samples.length; i++) {
    const v = frame.samples[i];
    if (v < mn) mn = v;
    if (v > mx) mx = v;
  }
  const spec = frame.spectrumDbfs;
  const binHz = frame.sampleRateHz / ((spec.length - 1) * 2);
  let peakBin = 1, peakDb = -180;
  for (let k = 1; k < spec.length; k++) {
    if (spec[k] > peakDb) { peakDb = spec[k]; peakBin = k; }
  }

  ui.mFreq.textContent = `${WAVE_NAMES[frame.waveType] || '?'} · ${fmtFreq(frame.actualFreqHz)}`;
  ui.mPinc.textContent = `PINC = ${frame.pinc} (0x${(frame.pinc >>> 0).toString(16).padStart(8, '0')})`;
  const spc = frame.actualFreqHz > 0 ? frame.sampleRateHz / frame.actualFreqHz : 0;
  ui.mSpc.textContent = `${spc.toFixed(2)} pts/cyc`;
  ui.mNyquist.textContent = `F_nyq = ${fmtFreq(frame.sampleRateHz * 0.5)}`;
  ui.mPeak.textContent = `${fmtFreq(peakBin * binHz)} · ${peakDb.toFixed(2)} dBFS`;
  ui.mVpp.textContent = `码字 [${mn}, ${mx}] (${((mx - mn) / 65536).toFixed(3)} FSpp)`;
  ui.mLink.textContent = frame.transport;
  ui.mFrame.textContent = `Frame #${frame.frameId} · ${frame.hardware ? 'PL 硬件' : '仿真模型'}`;

  drawScope(frame);
  drawSpectrum(frame, peakBin, peakDb, binHz);
}

/* ==================== Canvas 绘图引擎 ==================== */

function prepCanvas(canvas) {
  const dpr = window.devicePixelRatio || 1;
  const rect = canvas.getBoundingClientRect();
  const w = Math.max(300, Math.round(rect.width));
  const h = Math.max(180, Math.round(rect.height));
  if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) {
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);
  return { ctx, w, h };
}

function drawScope(frame) {
  const { ctx, w, h } = prepCanvas(ui.scopeCanvas);
  const pad = { l: 56, r: 16, t: 14, b: 28 };
  const pw = w - pad.l - pad.r;
  const ph = h - pad.t - pad.b;

  const trig = ui.chkTrigger.checked ? findRisingTrigger(frame.samples) : 0;
  // 自适应显示 5~8 个完整周期，便于看清 1 MHz 单周期细节
  const spc = frame.actualFreqHz > 0 ? frame.sampleRateHz / frame.actualFreqHz : 64;
  const desired = Math.round(Math.max(64, Math.min(frame.samples.length - trig, spc * 6)));
  const viewLen = Math.min(frame.samples.length - trig, desired);
  const winSec = viewLen / frame.sampleRateHz;
  ui.timeMeta.textContent = `视窗: ${viewLen} 点 (${fmtTime(winSec)}) · 触发点 #${trig}`;

  // 网格
  ctx.strokeStyle = '#1b293b';
  ctx.lineWidth = 1;
  ctx.font = '11px ui-monospace, Consolas, monospace';
  ctx.fillStyle = '#94a3b8';
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + (ph * i) / 4;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(pad.l + pw, y); ctx.stroke();
    const val = (1 - i * 0.5).toFixed(1);
    ctx.fillText(`${val} FS`, 6, y + 4);
  }
  for (let i = 0; i <= 5; i++) {
    const x = pad.l + (pw * i) / 5;
    ctx.beginPath(); ctx.moveTo(x, pad.t); ctx.lineTo(x, pad.t + ph); ctx.stroke();
    ctx.fillText(fmtTime((winSec * i) / 5), x - 14, h - 8);
  }

  // 零轴
  ctx.strokeStyle = '#334155';
  ctx.beginPath();
  ctx.moveTo(pad.l, pad.t + ph * 0.5);
  ctx.lineTo(pad.l + pw, pad.t + ph * 0.5);
  ctx.stroke();

  // 波形曲线
  ctx.strokeStyle = '#22d3ee';
  ctx.lineWidth = 1.8;
  ctx.beginPath();
  for (let i = 0; i < viewLen; i++) {
    const x = pad.l + (pw * i) / Math.max(1, viewLen - 1);
    const norm = frame.samples[trig + i] / 32768.0;
    const y = pad.t + ph * (0.5 - norm * 0.48);
    if (i === 0) ctx.moveTo(x, y);
    else ctx.lineTo(x, y);
  }
  ctx.stroke();
}

function drawSpectrum(frame, peakBin, peakDb, binHz) {
  const { ctx, w, h } = prepCanvas(ui.fftCanvas);
  const pad = { l: 56, r: 16, t: 14, b: 28 };
  const pw = w - pad.l - pad.r;
  const ph = h - pad.t - pad.b;
  const spec = frame.spectrumDbfs;
  const nyq = frame.sampleRateHz * 0.5;
  // 若基波远低于奈奎斯特，自动聚焦前 6 次谐波区间以便观察方波/三角波谐波簇
  const maxHz = Math.min(nyq, Math.max(frame.actualFreqHz * 6.5, nyq * 0.2));
  const maxBin = Math.max(8, Math.min(spec.length - 1, Math.ceil(maxHz / binHz)));
  ui.fftMeta.textContent = `Δf = ${fmtFreq(binHz)} · 显示 0 ~ ${fmtFreq(maxBin * binHz)}`;

  const minDb = -120, maxDb = 6;
  ctx.strokeStyle = '#1b293b';
  ctx.lineWidth = 1;
  ctx.font = '11px ui-monospace, Consolas, monospace';
  ctx.fillStyle = '#94a3b8';
  for (let db = 0; db >= -120; db -= 20) {
    const y = pad.t + ph * ((maxDb - db) / (maxDb - minDb));
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(pad.l + pw, y); ctx.stroke();
    ctx.fillText(`${db} dB`, 6, y + 4);
  }
  for (let i = 0; i <= 5; i++) {
    const x = pad.l + (pw * i) / 5;
    ctx.beginPath(); ctx.moveTo(x, pad.t); ctx.lineTo(x, pad.t + ph); ctx.stroke();
    ctx.fillText(fmtFreq((maxBin * binHz * i) / 5), x - 18, h - 8);
  }

  ctx.strokeStyle = '#a78bfa';
  ctx.lineWidth = 1.6;
  ctx.beginPath();
  for (let k = 0; k <= maxBin; k++) {
    const x = pad.l + (pw * k) / maxBin;
    const db = Math.max(minDb, Math.min(maxDb, spec[k]));
    const y = pad.t + ph * ((maxDb - db) / (maxDb - minDb));
    if (k === 0) ctx.moveTo(x, y);
    else ctx.lineTo(x, y);
  }
  ctx.stroke();

  if (peakBin <= maxBin) {
    const px = pad.l + (pw * peakBin) / maxBin;
    const py = pad.t + ph * ((maxDb - Math.max(minDb, Math.min(maxDb, peakDb))) / (maxDb - minDb));
    ctx.fillStyle = '#f59e0b';
    ctx.beginPath(); ctx.arc(px, py, 4, 0, Math.PI * 2); ctx.fill();
    ctx.fillText(`f0=${fmtFreq(peakBin * binHz)} (${peakDb.toFixed(1)} dBFS)`, Math.min(px + 8, w - 180), Math.max(py - 6, 22));
  }
}

/* ==================== 连续扫频执行与绘图 ==================== */

function normalizeSweepData(raw) {
  if (raw.Primary) {
    return {
      sampleRate: raw.Primary.SampleRate,
      ch1DelaySamples: raw.Primary.EstimatedDelaySamples,
      ch1DelayMs: raw.Primary.EstimatedDelayMs,
      ch2DelaySamples: raw.Secondary ? raw.Secondary.EstimatedDelaySamples : null,
      ch2DelayMs: raw.Secondary ? raw.Secondary.EstimatedDelayMs : null,
      ch1Points: raw.Primary.ResponsePoints || [],
      ch2Points: raw.Secondary ? (raw.Secondary.ResponsePoints || []) : [],
      ch1GroupDelay: unpackTrace(raw.Primary.GroupDelay),
      presentation: raw.Presentation || null
    };
  }
  return {
    sampleRate: raw.SampleRate,
    ch1DelaySamples: raw.Ch1DelaySamples,
    ch1DelayMs: raw.Ch1DelayMs,
    ch2DelaySamples: raw.Ch2DelaySamples,
    ch2DelayMs: raw.Ch2DelayMs,
    ch1Points: raw.Ch1Points || [],
    ch2Points: raw.Ch2Points || [],
    ch1GroupDelay: unpackTrace(raw.Ch1GroupDelay),
    presentation: raw.Presentation || null
  };
}

async function runSweep() {
  if (state.mode === 'none') return;
  const type = Number(ui.sweepType.value);
  const startHz = Number(ui.swStart.value);
  const stopHz = Number(ui.swStop.value);
  const durS = Number(ui.swDur.value);
  const levelDb = Number(ui.swLevel.value);
  const rate = Number(ui.swRate.value);
  const points = Number(ui.swPoints.value);
  const ch2Delay = Number(ui.swCh2Delay.value);
  const ch2Gain = Number(ui.swCh2Gain.value);

  ui.btnRunSweep.disabled = true;
  const t0 = performance.now();
  log(`正在运行 ${type === 2 ? 'Fast Sweep' : 'Log Chirp'} (${startHz}–${stopHz} Hz, ${points} 点)...`);
  try {
    let raw;
    if (state.mode === 'webhid') {
      const id = state.reqId++;
      const sweepPromise = new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          state.pendingSweep.delete(id);
          reject(new Error('等待 SWEEP_CHUNK 分片超时'));
        }, 25000);
        state.pendingSweep.set(id, { resolve, reject, timer });
      });
      const modeWord = type === 2 ? 'FAST' : 'LOG';
      await state.hidConn.sendCommand(`SWEEP,${id},${modeWord},${startHz},${stopHz},${durS},${levelDb},${rate},${points}\n`);
      raw = await sweepPromise;
    } else {
      raw = await rpcCall('sweep_loopback', {
        ChirpType: type,
        StartFrequencyHz: startHz,
        StopFrequencyHz: stopHz,
        DurationSeconds: durS,
        LevelDbfs: levelDb,
        SampleRate: rate,
        OutputPoints: points,
        Ch2DelaySamples: ch2Delay,
        Ch2GainDb: ch2Gain
      });
    }
    const elapsed = performance.now() - t0;
    renderSweepData(raw, elapsed);
    log(`扫频完成 (${elapsed.toFixed(1)} ms)`);
  } catch (err) {
    log(`扫频失败: ${err.message}`);
  } finally {
    ui.btnRunSweep.disabled = state.mode === 'none';
  }
}

function renderSweepData(raw, elapsedMs) {
  const sw = normalizeSweepData(raw);
  state.lastSweep = sw;
  ui.swMCh1Delay.textContent = `${sw.ch1DelaySamples} samples`;
  ui.swMCh1Ms.textContent = `${Number(sw.ch1DelayMs || 0).toFixed(4)} ms`;
  ui.swMCh2Delay.textContent = sw.ch2DelaySamples != null ? `${sw.ch2DelaySamples} samples` : '--';
  ui.swMCh2Ms.textContent = sw.ch2DelayMs != null ? `${Number(sw.ch2DelayMs).toFixed(4)} ms` : '--';
  const mid = Math.floor(sw.ch1Points.length / 2);
  const g1 = sw.ch1Points[mid]?.Ch1GainDb;
  const g2 = sw.ch2Points[mid]?.Ch1GainDb;
  ui.swMCh2Gain.textContent = Number.isFinite(g2) ? `${g2.toFixed(3)} dB` : '--';
  ui.swMCh1Gain.textContent = Number.isFinite(g1) ? `Ch1 = ${g1.toFixed(3)} dB` : 'Ch1 = --';
  ui.swMTime.textContent = elapsedMs > 0 ? `${elapsedMs.toFixed(1)} ms` : 'HID';
  ui.swMPts.textContent = `${sw.ch1Points.length} pts @ ${sw.sampleRate} Hz`;

  drawSweepGain(sw);
  drawSweepSubPlot(sw);
}

function drawLogPlot(canvas, seriesList, yLabel, yMin, yMax) {
  const { ctx, w, h } = prepCanvas(canvas);
  const pad = { l: 60, r: 18, t: 16, b: 28 };
  const pw = w - pad.l - pad.r;
  const ph = h - pad.t - pad.b;

  let fMin = Infinity, fMax = 0;
  for (const s of seriesList) {
    for (let i = 0; i < s.x.length; i++) {
      if (s.x[i] > 0) {
        if (s.x[i] < fMin) fMin = s.x[i];
        if (s.x[i] > fMax) fMax = s.x[i];
      }
    }
  }
  if (!Number.isFinite(fMin) || fMax <= fMin) return;
  const logLo = Math.log10(fMin), logHi = Math.log10(fMax);

  // 自动放缩 Y
  if (yMin == null || yMax == null) {
    let lo = Infinity, hi = -Infinity;
    for (const s of seriesList) {
      for (let i = 0; i < s.y.length; i++) {
        const v = s.y[i];
        if (Number.isFinite(v)) { if (v < lo) lo = v; if (v > hi) hi = v; }
      }
    }
    if (!Number.isFinite(lo)) { lo = -10; hi = 10; }
    const span = Math.max(1e-3, hi - lo);
    yMin = lo - span * 0.15;
    yMax = hi + span * 0.15;
  }

  ctx.strokeStyle = '#1b293b';
  ctx.lineWidth = 1;
  ctx.font = '11px ui-monospace, Consolas, monospace';
  ctx.fillStyle = '#94a3b8';
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + (ph * i) / 4;
    const val = yMax - ((yMax - yMin) * i) / 4;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(pad.l + pw, y); ctx.stroke();
    ctx.fillText(`${val.toFixed(1)} ${yLabel}`, 4, y + 4);
  }
  for (let i = 0; i <= 4; i++) {
    const frac = i / 4;
    const x = pad.l + pw * frac;
    const hz = Math.pow(10, logLo + (logHi - logLo) * frac);
    ctx.beginPath(); ctx.moveTo(x, pad.t); ctx.lineTo(x, pad.t + ph); ctx.stroke();
    ctx.fillText(fmtFreq(hz), x - 18, h - 8);
  }

  for (const s of seriesList) {
    ctx.strokeStyle = s.color;
    ctx.lineWidth = 2;
    ctx.beginPath();
    let started = false;
    for (let i = 0; i < s.x.length; i++) {
      const fx = s.x[i], vy = s.y[i];
      if (!(fx > 0) || !Number.isFinite(vy)) { started = false; continue; }
      const x = pad.l + pw * ((Math.log10(fx) - logLo) / (logHi - logLo));
      const y = pad.t + ph * ((yMax - vy) / (yMax - yMin));
      if (!started) { ctx.moveTo(x, y); started = true; }
      else ctx.lineTo(x, y);
    }
    ctx.stroke();
  }
}

function drawSweepGain(sw) {
  const s1 = {
    color: '#22d3ee',
    x: sw.ch1Points.map(p => p.FrequencyHz),
    y: sw.ch1Points.map(p => p.Ch1GainDb)
  };
  const series = [s1];
  if (sw.ch2Points.length) {
    series.push({
      color: '#f59e0b',
      x: sw.ch2Points.map(p => p.FrequencyHz),
      y: sw.ch2Points.map(p => p.Ch1GainDb)
    });
  }
  drawLogPlot(ui.swGainCanvas, series, 'dB', null, null);
}

function drawSweepSubPlot(sw) {
  const mode = ui.swSubView.value;
  if (mode === 'GroupDelay') {
    if (sw.ch1GroupDelay) {
      drawLogPlot(ui.swPhaseCanvas, [{ color: '#34d399', x: sw.ch1GroupDelay.x, y: sw.ch1GroupDelay.y }], 'ms', null, null);
    }
    return;
  }
  const pair = sw.presentation?.Phases?.[mode];
  const series = [];
  if (pair?.Channel1) {
    const t = unpackTrace(pair.Channel1);
    if (t) series.push({ color: '#22d3ee', x: t.x, y: t.y });
  }
  if (pair?.Channel2) {
    const t = unpackTrace(pair.Channel2);
    if (t) series.push({ color: '#f59e0b', x: t.x, y: t.y });
  }
  if (!series.length) {
    series.push({
      color: '#22d3ee',
      x: sw.ch1Points.map(p => p.FrequencyHz),
      y: sw.ch1Points.map(p => p.MeasuredPhaseDeg)
    });
  }
  drawLogPlot(ui.swPhaseCanvas, series, '°', null, null);
}

/* ==================== UI 事件绑定 ==================== */

function sliderToFreq(v) {
  // 对数映射 10 Hz ~ 1,000,000 Hz
  return Math.round(Math.pow(10, 1 + (v / 1000) * 5));
}
function freqToSlider(hz) {
  const clamped = Math.max(10, Math.min(1_000_000, hz));
  return Math.round(((Math.log10(clamped) - 1) / 5) * 1000);
}

ui.btnWebHid.addEventListener('click', connectWebHid);
ui.btnLocalRpc.addEventListener('click', connectLocalRpc);
ui.btnDisconnect.addEventListener('click', disconnectAll);

ui.tabDds.addEventListener('click', () => {
  state.activeTab = 'dds';
  ui.tabDds.classList.add('active');
  ui.tabSweep.classList.remove('active');
  ui.panelDds.classList.remove('hidden');
  ui.panelSweep.classList.add('hidden');
  if (state.lastWaveFrame) {
    const f = state.lastWaveFrame;
    const binHz = f.sampleRateHz / ((f.spectrumDbfs.length - 1) * 2);
    drawScope(f);
    drawSpectrum(f, 1, -180, binHz);
  }
});

ui.tabSweep.addEventListener('click', () => {
  state.activeTab = 'sweep';
  ui.tabSweep.classList.add('active');
  ui.tabDds.classList.remove('active');
  ui.panelSweep.classList.remove('hidden');
  ui.panelDds.classList.add('hidden');
  if (state.lastSweep) {
    drawSweepGain(state.lastSweep);
    drawSweepSubPlot(state.lastSweep);
  }
});

ui.freqSlider.addEventListener('input', () => {
  ui.freqInput.value = String(sliderToFreq(Number(ui.freqSlider.value)));
});
ui.freqSlider.addEventListener('change', applyDdsConfig);
ui.freqInput.addEventListener('change', () => {
  ui.freqSlider.value = String(freqToSlider(Number(ui.freqInput.value)));
  applyDdsConfig();
});
ui.gainSlider.addEventListener('input', () => {
  const g = Number(ui.gainSlider.value);
  ui.gainLabel.textContent = `${g.toFixed(2)} FS (${Math.round(g * 32767)})`;
});
ui.gainSlider.addEventListener('change', applyDdsConfig);
ui.waveSelect.addEventListener('change', applyDdsConfig);
ui.fsSelect.addEventListener('change', applyDdsConfig);
ui.loopbackSelect.addEventListener('change', applyDdsConfig);
ui.samplesSelect.addEventListener('change', captureOneFrame);
ui.chkStream.addEventListener('change', () => {
  if (ui.chkStream.checked) startStreamLoop();
  else stopStreamLoop();
});
ui.btnApplyDds.addEventListener('click', applyDdsConfig);
ui.btnSingleCap.addEventListener('click', captureOneFrame);
ui.btnRunSweep.addEventListener('click', runSweep);
ui.swSubView.addEventListener('change', () => {
  if (state.lastSweep) drawSweepSubPlot(state.lastSweep);
});

for (const btn of document.querySelectorAll('.chip[data-freq]')) {
  btn.addEventListener('click', () => {
    const f = Number(btn.dataset.freq);
    const fs = Number(btn.dataset.fs);
    ui.freqInput.value = String(f);
    ui.freqSlider.value = String(freqToSlider(f));
    ui.fsSelect.value = String(fs);
    applyDdsConfig();
  });
}

window.addEventListener('resize', () => {
  if (state.activeTab === 'dds' && state.lastWaveFrame) {
    const f = state.lastWaveFrame;
    const binHz = f.sampleRateHz / ((f.spectrumDbfs.length - 1) * 2);
    drawScope(f);
    drawSpectrum(f, 1, -180, binHz);
  } else if (state.activeTab === 'sweep' && state.lastSweep) {
    drawSweepGain(state.lastSweep);
    drawSweepSubPlot(state.lastSweep);
  }
});

window.addEventListener('pagehide', () => { disconnectAll(); });
