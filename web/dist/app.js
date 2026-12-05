import { HID } from './hid-protocol.js';
import { HidConnection } from './hid-transport.js';
import { MODES, frequencyLabel, rfHidCommand, setupRfPanel } from './rf-panel.js';
import { HidReplyTimeout, parseSnapshotAck, readRfSnapshot } from './rf-transfer.js';
import { setupDdsMonitor } from './monitor.js';
import { editDuplex, pairFrame } from './duplex.js';

const el = id => document.getElementById(id);
const modeTabs = Array.from(document.querySelectorAll('[data-mode]'));
const state = {
  mode: 'log',
  connection: null,
  hid: null,
  transition: false,
  nextRequest: 1,
  pending: new Map(),
  job: null,
  generatorOn: false,
  gateTask: null,
  ddsAction: false,
  capturePending: false,
  nextCapture: null,
  monitoring: false
};

const monitor = setupDdsMonitor();
const rf = setupRfPanel({ measure: measureRf, cancel: cancelRf });

function eventStatus(message) {
  el('footerEvent').textContent = message;
}

function setDdsStatus(message, error = false) {
  el('ddsStatus').textContent = message;
  el('ddsStatus').dataset.error = String(error);
}

function setMonitorStatus(message, error = false) {
  el('monitorStatus').textContent = message;
  el('monitorStatus').dataset.error = String(error);
}

async function rpc(op, payload = {}, options = {}) {
  const { signal: caller, ...requestOptions } = options;
  const deadline = AbortSignal.timeout(8000);
  const signal = caller ? AbortSignal.any([caller, deadline]) : deadline;
  try {
    const response = await fetch(`/api/rpc?op=${encodeURIComponent(op)}`, {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload),
      ...requestOptions, signal
    });
    const data = await response.json();
    if (!response.ok || data.error) throw new Error(data.error || `HTTP ${response.status}`);
    return data;
  } catch (error) {
    if (deadline.aborted && !caller?.aborted) throw new Error(`本机引擎应答超时（${op}）。`);
    throw error;
  }
}

function hidRequest(makeCommand, parseAck, { acceptsResult = false, acceptsPage = false, timeoutMs = 7000 } = {}) {
  if (!state.hid) return Promise.reject(new Error('USB 未连接。'));
  const connection = state.hid;
  const id = state.nextRequest++;
  return new Promise((resolve, reject) => {
    const settle = (value, failed = false) => {
      clearTimeout(timer);
      state.pending.delete(id);
      connection.forgetSweepResult(id);
      if (failed) reject(value);
      else resolve(value);
    };
    const timer = setTimeout(() => settle(new HidReplyTimeout(`USB 请求 #${id} 超时。`), true), timeoutMs);
    state.pending.set(id, { settle, parseAck, acceptsResult, acceptsPage });
    connection.sendCommand(makeCommand(id)).catch(error => settle(error, true));
  });
}

function usbCommand(verb, args = []) {
  return hidRequest(id => [verb, id, ...args].join(',') + '\n', ack => ack.detail);
}

async function duplexRequest(op, body = {}) {
  if (state.connection?.transport === 'RPC') return rpc(op, body);
  const command = {io_set:'IOSET',io_capture:'IOCAP',io_status:'IOGET'}[op];
  return hidRequest(id => [command,id,JSON.stringify(body)].join(',')+'\n',
    () => { throw new Error('未收到双通道数据'); }, { acceptsResult:true, timeoutMs:12000 });
}

el('duplexCancel').onclick=()=>el('duplexDialog').close();
el('monitorInput').onchange=()=>{monitor.redraw();updateControls();};
el('duplexEdit').onclick=async()=>{
  const connection=state.connection;
  state.ddsAction=true;
  updateControls();
  try {
    const status=await duplexRequest('io_status');
    if(state.connection!==connection) return;
    editDuplex(el('duplexDialog'),status,async delta=>{
      if(state.connection!==connection) throw new Error('设备已断开');
      const info=await duplexRequest('io_set',delta);
      if(state.connection!==connection) return;
      const main=info.Outputs[0];
      state.generatorOn=main.Enabled;
      if (delta.Outputs.some(o=>o.Channel===2 && 'Enabled' in o)) connection.owned2=info.Outputs[1].Enabled;
      el('ddsWave').selectedIndex=main.WaveType;
      el('ddsFrequency').value=main.FrequencyHz;
      el('ddsGain').value=main.Gain;
      setDdsStatus(info.Outputs.map(o=>'OUT'+o.Channel+' '+(o.OutputEnabled===false?'通道已关':o.Enabled?frequencyLabel(o.FrequencyHz):o.Dither?'仅抖动':'激励已关')).join(' · '));
      if (!state.monitoring) monitor.clear();
      updateControls();
    });
    // 编辑期间避免 USB 配置与读帧交错。应用或取消后沿用原有监视状态。
    await new Promise(resolve => el('duplexDialog').addEventListener('close', resolve, { once: true }));
  } catch(error) { setDdsStatus(error.message,true); }
  finally { state.ddsAction=false; updateControls(); }
};

function decodeHidInfo(raw) {
  const fields = Object.fromEntries(raw.split(',').map(entry => entry.split('=', 2)));
  const version = Number(fields.VER);
  const caps = Number(fields.CAPS);
  if (fields.PROTO !== '3' || version !== 0x00050200 || (caps & 0x40800) !== 0x40800)
    throw new Error('请连接 V5 双通道测量引擎。');
  return {
    transport: 'USB',
    backend: fields.HW === '1' ? 'PL' : 'SIM',
    version: Number.isInteger(version) ? [16, 8, 0].map(shift => (version >>> shift) & 255).join('.') : '—',
    enabled: fields.DDS_ON === '1'
  };
}

async function openUsb() {
  if (!navigator.hid) throw new Error('当前浏览器不支持 WebHID，请在 Chrome 或 Edge 中打开本机网页。');
  const filter = { vendorId: HID.vendorId, productId: HID.productId, usagePage: HID.usagePage, usage: HID.usage };
  // An explicit Connect click may reopen the single BX71 this origin already
  // has permission to use. First use and ambiguous matches go to the chooser.
  const known = (await navigator.hid.getDevices()).filter(device =>
    device.vendorId === filter.vendorId && device.productId === filter.productId &&
    device.collections.some(c => c.usagePage === filter.usagePage && c.usage === filter.usage));
  const [device] = known.length === 1 ? known : await navigator.hid.requestDevice({ filters: [filter] });
  if (!device) throw new Error('未选择设备。请在 USB 选择器中选择 BX71 DDS & Sweep HID。');
  if (!device.opened) await device.open();
  const conn = new HidConnection(device, navigator.hid, {
    onAck(ack) {
      const waiter = state.pending.get(ack.reqId);
      if (!waiter) return;
      if (!ack.ok) {
        waiter.settle(new Error(ack.detail || ack.raw), true);
        return;
      }
      try { waiter.settle(waiter.parseAck(ack)); }
      catch (error) { waiter.settle(error, true); }
    },
    expectsSweepResult: id => state.pending.get(id)?.acceptsResult === true,
    onSweepResult({ reqId, data }) {
      state.pending.get(reqId)?.settle(data);
    },
    onRfPage(page) {
      const waiter = state.pending.get(page.reqId);
      if (waiter?.acceptsPage) waiter.settle(page);
    },
    onDisconnect(error) { void disconnect(error.message, true); },
    onInvalid(error) { eventStatus(`USB 报告异常 · ${error.message}`); }
  });
  state.hid = conn;
  await conn.start();
  return decodeHidInfo(await usbCommand('CAPS'));
}

async function openRpc() {
  const caps = await rpc('capabilities');
  if (caps.ProtocolVersion !== 3 || caps.EngineVersion !== '5.2.0' || !caps.Capabilities?.BoardMeters || !caps.Capabilities.Tpdf32)
    throw new Error('请使用 V5 双通道测量引擎。');
  const ddsState = await rpc('dds_status');
  if (typeof ddsState.Enabled !== 'boolean') throw new Error('引擎未返回 DDS 运行状态。');
  return {
    transport: 'RPC',
    backend: caps.SimulatedHardware === false ? 'PL' : 'SIM',
    version: caps.PlVersion || '—',
    enabled: ddsState.Enabled === true
  };
}

function updateControls() {
  const connection = state.connection;
  const connected = Boolean(connection) && !state.transition;
  const busy = Boolean(state.job) || state.ddsAction || state.capturePending;
  const ddsAvailable = connected;
  const generator = state.generatorOn;
  const canCapture = ddsAvailable && !busy && isLive(state.mode);
  el('duplexEdit').hidden = !connected;
  el('monitorInput').hidden = !connected || state.mode==='meters';
  el('duplexEdit').disabled = !connected || busy;
  el('monitorInput').disabled = busy;
  const precision = el('spectrumPrecision');
  precision.parentElement.hidden = !connected;
  precision.disabled = busy;
  el('spectrumWindow').parentElement.hidden=precision.parentElement.hidden;
  el('spectrumWindow').disabled=busy;
  el('pairLegend').hidden=!connected || el('monitorInput').value!=='both';
  el('captureFormat').textContent = '2 × Q1.31 · FS';
  el('genHeading').textContent = 'OUT1';
  el('ddsFrequency').max = '25000000';
  const canMonitor = (canCapture || (state.monitoring && state.capturePending)) && !state.transition;
  el('btnWebHid').disabled = Boolean(connection) || state.transition;
  el('btnLocalRpc').disabled = el('btnWebHid').disabled;
  el('btnDisconnect').disabled = !connected;
  el('toolbarGenerator').disabled = !ddsAvailable || busy;
  el('generatorSwitch').disabled = !ddsAvailable || busy;
  el('ddsFields').disabled = !ddsAvailable || busy;
  el('ddsCapture').disabled = !canCapture || state.monitoring;
  el('ddsMonitor').disabled = !canMonitor;
  el('ddsMonitor').setAttribute('aria-pressed', String(state.monitoring));
  el('ddsMonitor').textContent = state.monitoring ? '停止连续监视' : '开始连续监视';
  for (const button of modeTabs) button.disabled = Boolean(state.job) && button.dataset.mode !== state.mode;
  el('toolbarGenerator').setAttribute('aria-checked', String(generator));
  el('toolbarGenerator').textContent = `GEN ${generator ? 'ON' : 'OFF'}`;
  el('generatorSwitch').setAttribute('aria-checked', String(generator));
  el('generatorSwitch').querySelector('b').textContent = generator ? 'ON' : 'OFF';
  el('footerGenerator').textContent = `DDS ${generator ? '开启' : '关闭'}`;
  const routed = connected;
  el('rfRoutes').hidden=!routed;
  el('stepProfileRow').hidden=!routed || state.mode!=='stepped';
  el('stepProfile').disabled=busy;
  el('rfDut').querySelector('[value=matrix]').disabled=!routed;
  if(!routed && el('rfDut').value==='matrix')el('rfDut').value='direct';
  rf.setAvailability(connected && !busy, connected, connected);
}

function setConnection(connection) {
  state.connection = connection;
  state.generatorOn = Boolean(connection?.enabled);
  const label = connection?.transport === 'USB' ? 'USB / WebHID' : '本机引擎 / RPC';
  const backendLabels = { PL: 'PL 硬件', SIM: 'SIM 软件仿真' };
  const source = backendLabels[connection?.backend];
  el('engineStatus').dataset.source = connection?.backend ?? '';
  el('engineStatus').textContent = connection ? `${label} · ${source}` : '未连接';
  el('pathTransport').textContent = connection ? label : '—';
  el('pathVersion').textContent = connection?.version ?? '—';
  el('pathBackend').textContent = source ?? '—';
  if (state.generatorOn) setDdsStatus('DDS 已开启。');
  else setDdsStatus('DDS 已关闭。');
  setMonitorStatus(connection ? '可启动采集。' : '连接设备后可采集。');
  monitor.clear();
  updateControls();
}

async function connect(opener) {
  if (state.connection || state.transition) return;
  state.transition = true;
  updateControls();
  try {
    const connection = await opener();
    if (!connection) return;
    setConnection(connection);
    eventStatus('已连接仪器。');
  } catch (error) {
    const hid = state.hid;
    state.hid = null;
    if (hid) await hid.close();
    setConnection(null);
    eventStatus(`连接失败 · ${error.message}`);
  } finally {
    state.transition = false;
    updateControls();
  }
}

async function setGenerator(enabled, connection = state.connection) {
  if (connection.transport === 'USB') {
    const detail = await usbCommand('DDSRUN', [enabled ? 1 : 0]);
    const flag = /(?:^|,)DDS_ON=([01])(?:,|$)/.exec(detail);
    if (flag) return flag[1] === '1';
    return decodeHidInfo(await usbCommand('CAPS')).enabled;
  }
  const value = (await rpc('dds_enable', { Enabled: enabled })).Enabled;
  if (typeof value !== 'boolean') throw new Error('引擎未返回 DDS 运行状态。');
  return value;
}

async function readGenerator(connection) {
  if (connection.transport === 'USB') return decodeHidInfo(await usbCommand('CAPS')).enabled;
  const enabled = (await rpc('dds_status')).Enabled;
  if (typeof enabled !== 'boolean') throw new Error('引擎未返回 DDS 运行状态。');
  return enabled;
}

async function disconnect(reason = '已断开连接。', unexpected = false) {
  if (!state.connection && !state.hid) return;
  if (state.transition && !unexpected) return;
  state.transition = true;
  stopMonitoring();
  updateControls();
  const connection = state.connection;
  const job = state.job;
  const hid = state.hid;
  const gate = state.gateTask;
  let shutdownError = '';
  if (!unexpected && connection) {
    try { if (job?.id) await cancelRf(); } catch (error) { shutdownError = error.message; }
    try {
      await gate?.catch(() => {});
      if(connection.transport==='RPC' && connection.owned2)
        await rpc('io_set',{Outputs:[{Channel:2,Enabled:false}]});
      if ((state.generatorOn || gate) && connection.transport!=='USB')
        await setGenerator(false, connection);
    } catch (error) { shutdownError = error.message; }
  }
  if (job) {
    job.closed = true;
    if (unexpected) job.linkError = reason;
  }
  job?.controller.abort();
  for (const pending of state.pending.values()) pending.settle(new Error('连接已断开。'), true);
  state.hid = null;
  if (hid) await hid.close();
  state.transition = false;
  setConnection(null);
  eventStatus(shutdownError ? `关闭输出时出错 · ${shutdownError}` : reason);
}

async function pollUsbRf(job, since, connection, onTransfer) {
    const snapshot = await hidRequest(id => `RFSNAPSHOT,${id},${job.id},${since}\n`, parseSnapshotAck);
    const readPage = (snapshotId, offset, timeoutMs) => hidRequest(
      id => `RFREAD,${id},${snapshotId},${offset}\n`,
      () => { throw new Error('板端未返回请求的结果页。'); },
      { acceptsPage: true, timeoutMs }
    );
    return readRfSnapshot(snapshot, readPage, onTransfer, job.controller.signal);

}

async function measureRf(request, { ready, progress, transfer }) {
  const connection = state.connection;
  if (!connection || state.transition || state.job || state.ddsAction || state.capturePending) throw new Error('当前无法占用采集通道。');
  const job = { id: null, closed: false, transport: connection.transport, controller: new AbortController() };
  function closedResult() {
    if (job.linkError) throw new Error(job.linkError);
    return null;
  }
  state.job = job;
  stopMonitoring();
  updateControls();
  eventStatus(`正在运行${MODES[request.Mode].name}。`);
  try {
    if (connection.transport === 'USB') {
      const detail = await hidRequest(id => rfHidCommand(id, request), ack => ack.detail);
      job.id = Number(/\bJOB=(\d+)/.exec(detail)?.[1]);
    } else {
      job.id = (await rpc('rf_begin', request)).JobId;
    }
    if (!Number.isSafeInteger(job.id) || job.id < 1) throw new Error('引擎未返回有效的测量任务编号。');
    if (job.closed || state.transition) {
      if (job.transport === 'RPC') await rpc('rf_cancel', { JobId: job.id }).catch(() => {});
      return closedResult();
    }
    ready(connection.backend);
    let since = 0;
    while (!job.closed) {
      const response = connection.transport === 'USB'
        ? await pollUsbRf(job, since, connection, transfer)
        : await rpc('rf_poll', { JobId: job.id, SincePoint: since }, { signal: job.controller.signal });
      if (job.closed) return closedResult();
      if (response.JobId !== undefined && response.JobId !== job.id) throw new Error('引擎返回了其他任务的测量状态。');
      if (response.State === 'running') {
        const points = response.Points ?? [];
        const next = response.NextPoint ?? since;
        if (!Array.isArray(points) || !Number.isSafeInteger(next) || next !== since + points.length || next > request.Points) {
          throw new Error('引擎返回了不连续的测量频点。');
        }
        since = next;
        progress({ board: response.Progress, points });
        await new Promise(resolve => setTimeout(resolve, 400));
        continue;
      }
      if (response.State === 'cancelled') {
        eventStatus('测量已停止。');
        return null;
      }
      if (response.State === 'error') throw new Error(response.Error || '测量失败。');
      if (response.State === 'done' || (connection.transport === 'USB' && Array.isArray(response.Points))) {
        eventStatus('测量完成。');
        return response.Result ?? response;
      }
      throw new Error('引擎返回了未知的测量状态。');
    }
    return closedResult();
  } catch (error) {
    if (job.linkError) throw new Error(job.linkError);
    if (job.closed || state.transition || !state.connection) return null;
    if (job.cancelRequested && /cancel/i.test(error.message)) {
      eventStatus('测量已停止。');
      return null;
    }
    if (job.id && !job.cancelRequested) void cancelRf().catch(() => {});
    eventStatus(`测量失败 · ${error.message}`);
    throw error;
  } finally {
    if (state.job === job) state.job = null;
    updateControls();
  }
}

async function cancelRf() {
  const job = state.job;
  if (!job?.id || job.cancelRequested) return;
  job.cancelRequested = true;
  try {
    if (job.transport === 'USB') await usbCommand('RFCANCEL', [job.id]);
    else await rpc('rf_cancel', { JobId: job.id });
  } catch (error) {
    job.cancelRequested = false;
    throw error;
  }
}

async function toggleGenerator() {
  if (el('toolbarGenerator').disabled) return;
  const connection = state.connection;
  // GEN 只改变输出，保留连续监视定时器和正在显示的最近一帧。
  const target = !state.generatorOn;
  state.ddsAction = true;
  updateControls();
  const gate = setGenerator(target, connection);
  state.gateTask = gate;
  try {
    const enabled = await gate;
    if (state.connection !== connection || state.transition) return;
    state.generatorOn = enabled;
    if (state.generatorOn !== target) throw new Error('回读的 DDS 运行状态与请求不符。');
    setDdsStatus(state.generatorOn ? 'DDS 已开启。' : 'DDS 已关闭。');
    if (!state.monitoring) setMonitorStatus('可启动采集。');
    eventStatus(el('ddsStatus').textContent);
  } catch (error) {
    if (state.connection !== connection || state.transition) return;
    try {
      const enabled = await readGenerator(connection);
      if (state.connection === connection && !state.transition) {
        state.generatorOn = enabled;
        if (!state.monitoring) setMonitorStatus('可启动采集。');
      }
    } catch {}
    setDdsStatus(`DDS 开关失败 · ${error.message}`, true);
    eventStatus(el('ddsStatus').textContent);
  } finally {
    if (state.gateTask === gate) state.gateTask = null;
    state.ddsAction = false;
    updateControls();
  }
}

async function applyDds(event) {
  event.preventDefault();
  if (el('ddsFields').disabled) return;
  const connection = state.connection;
  // 调节激励不重设采样时基，带宽由下一次采集请求统一控制。
  const output={Channel:1,WaveType:el('ddsWave').selectedIndex,
    FrequencyHz:el('ddsFrequency').valueAsNumber,Gain:el('ddsGain').valueAsNumber};
  state.ddsAction = true;
  updateControls();
  try {
    setDdsStatus('正在应用发生器设置…');
    const response=await duplexRequest('io_set',{Outputs:[output]});
    setDdsStatus(`已应用 · ${frequencyLabel(response.Outputs[0].FrequencyHz)} · DDS ${state.generatorOn ? '开启' : '关闭'}。`);
  } catch (error) {
    setDdsStatus(`DDS 设置失败 · ${error.message}`, true);
  } finally {
    state.ddsAction = false;
    updateControls();
  }
}

async function captureDds() {
  if (!isLive(state.mode) || !state.connection || state.transition || state.capturePending || state.ddsAction || state.job) return;
  const connection = state.connection;
  const samples = Number(el('ddsSamples').value);
  state.capturePending = true;
  updateControls();
  try {
    const dual=state.mode==='meters' || el('monitorInput').value==='both';
    const index=dual?0:Number(el('monitorInput').value);
    const request={Samples:samples,BandwidthHz:Number(el('monitorBandwidth').value),
      BenchSpectrum:true, Window:el('spectrumWindow').value, Precision:el('spectrumPrecision').value
    };
    const data=await duplexRequest('io_capture',request);
    if(!data.Spectra?.[1]?.SpectrumBackend)
      throw new Error('引擎未返回双路分析结果');
    if (![0,1].every(i => data.Spectra?.[i]?.Meters))
      throw new Error('引擎未返回同帧表头读数');
    if(state.connection===connection && isLive(state.mode)) {
      const frame=pairFrame(data,0,connection.backend==='PL');
      frame.peer=pairFrame(data,1,connection.backend==='PL');
      monitor.render(frame);
      const candidates=dual?data.Spectra:[data.Spectra?.[index]];
      const diff=candidates?.map(item=>item?.Comparison).filter(Boolean)
        .sort((a,b)=>b.MaxDeltaLsb-a.MaxDeltaLsb)[0];
      const comparison=diff?' · '+diff.Backend+' 最大差 '+Number(diff.MaxDeltaLsb.toPrecision(4))+' LSB':'';
      setMonitorStatus((state.monitoring?'连续监视 · ':'')+(dual?'IN1 + IN2':'IN'+(index+1))+' · '+data.SampleCount+' 对同步样本'+(data.Spectra?' · '+data.Spectra[0].SpectrumBackend:'')+comparison);
    }
  } catch (error) {
    setMonitorStatus(`采集失败 · ${error.message}`, true);
    stopMonitoring();
  } finally {
    state.capturePending = false;
    updateControls();
  }
}

function stopMonitoring() {
  clearTimeout(state.nextCapture);
  state.nextCapture = null;
  state.monitoring = false;
}

async function streamDds() {
  if (!state.monitoring || !isLive(state.mode) || state.transition) return;
  await captureDds();
  if (state.monitoring) state.nextCapture = setTimeout(streamDds, 120);
}

const isLive = mode => mode==='monitor' || mode==='meters';
function selectMode(mode) {
  if (state.job || state.mode === mode) return;
  const wasMonitoring = state.monitoring;
  state.mode = mode;
  stopMonitoring();
  if (wasMonitoring) setMonitorStatus('已暂停监视。');
  for (const button of modeTabs) {
    const selected = button.dataset.mode === mode;
    button.setAttribute('aria-selected', String(selected));
    button.tabIndex = selected ? 0 : -1;
  }
  const isMonitor = isLive(mode);
  el('meterDesk').hidden = mode!=='meters';
  el('monitorView').querySelector('.monitor-plots').hidden = mode==='meters';
  if(isMonitor)el('monitorView').setAttribute('aria-labelledby',mode==='meters'?'modeMeters':'modeMonitor');
  if(isMonitor && wasMonitoring) {state.monitoring=true; state.nextCapture=setTimeout(streamDds,120);}
  el('monitorView').hidden = !isMonitor;
  el('rfView').hidden = isMonitor;
  el('rfAnalyzerReadouts').hidden = isMonitor;
  el('ddsAnalyzerReadouts').hidden = !isMonitor;
  if (!isMonitor) el('rfView').setAttribute('aria-labelledby', modeTabs.find(tab => tab.dataset.mode === mode).id);
  el('footerMode').textContent = MODES[mode].name;
  rf.selectMode(mode);
  updateControls();
}

for (const [index, tab] of modeTabs.entries()) {
  tab.addEventListener('click', () => selectMode(tab.dataset.mode));
  tab.addEventListener('keydown', event => {
    if (state.job || !['ArrowLeft', 'ArrowRight', 'Home', 'End'].includes(event.key)) return;
    event.preventDefault();
    const size = modeTabs.length;
    const next = event.key === 'Home' ? 0 : event.key === 'End' ? size - 1 : (index + (event.key === 'ArrowLeft' ? size - 1 : 1)) % size;
    selectMode(modeTabs[next].dataset.mode);
    modeTabs[next].focus();
  });
}
const compactLayout = matchMedia('(max-width: 690px)');
for (const [buttonId, panelId, hiddenClass] of [['showPath', 'signalPath', 'path-hidden'], ['showIo', 'ioPane', 'io-hidden']]) {
  const button = el(buttonId);
  const panel = el(panelId);
  let manuallySet = false;
  function display(show) {
    panel.hidden = !show;
    button.setAttribute('aria-expanded', String(show));
    el('bench').classList.toggle(hiddenClass, !show);
  }
  display(!compactLayout.matches);
  compactLayout.addEventListener('change', event => { if (!manuallySet) display(!event.matches); });
  button.addEventListener('click', () => {
    manuallySet = true;
    display(panel.hidden);
    if (!panel.hidden && compactLayout.matches) panel.scrollIntoView({ block: 'nearest' });
  });
}
el('btnWebHid').addEventListener('click', () => connect(openUsb));
el('btnLocalRpc').addEventListener('click', () => connect(openRpc));
el('btnDisconnect').addEventListener('click', () => disconnect());
el('toolbarGenerator').addEventListener('click', toggleGenerator);
el('generatorSwitch').addEventListener('click', toggleGenerator);
el('ddsForm').addEventListener('submit', applyDds);
el('ddsCapture').addEventListener('click', captureDds);
el('ddsMonitor').addEventListener('click', () => {
  if (state.monitoring) {
    stopMonitoring();
    setMonitorStatus('已暂停监视。');
    updateControls();
  } else {
    state.monitoring = true;
    updateControls();
    void streamDds();
  }
});
window.addEventListener('pagehide', () => {
  stopMonitoring();
  if (state.connection?.transport === 'RPC') {
    const options = { keepalive: true };
    if (state.job?.id) void rpc('rf_cancel', { JobId: state.job.id }, options).catch(() => {});
    if(state.connection.owned2) void rpc('io_set',{Outputs:[{Channel:2,Enabled:false}]},options).catch(()=>{});
    if (state.generatorOn || state.gateTask) void rpc('dds_enable', { Enabled: false }, options).catch(() => {});
  }
  if (state.hid) void state.hid.close();
});
window.addEventListener('pageshow', event => {
  if (event.persisted && (state.connection || state.hid)) void disconnect('页面已恢复，请重新连接仪器。', true);
});
updateControls();
