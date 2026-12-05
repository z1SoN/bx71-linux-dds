export const MODES = {
  monitor: { name: '监视器' }, meters: { name: '仪表' },
  log: { name: '连续扫频', stimulus: '对数 Chirp' },
  stepped: { name: '步进扫频', stimulus: '稳态正弦' },
  transfer: { name: '传递函数', stimulus: '宽带 PRBS' }
};

const MIN_HZ = 0.1;
const MAX_HZ = 25_000_000;
const TRACES = [
  { name: '增益', title: '增益响应', key: 'GainDb', unit: 'dB', color: '#087ca5' },
  { name: '相位', title: '相位响应', key: 'PhaseDeg', unit: '°', color: '#285cbe' },
  { name: '相干度', title: '相干度', key: 'Coherence', unit: '0–1', color: '#96571e' }
];
const UNITS = { 1: 'Hz', 1000: 'kHz', 1000000: 'MHz' };
const DUT = { matrix:'2 × 2 测试网络', direct: '直通', delay8: '8 点延时 / 半幅' };
const el = id => document.getElementById(id);
const finite = Number.isFinite;

export function frequencyLabel(hz, decimals = 6) {
  if (!finite(hz)) return '—';
  const unit = Math.abs(hz) >= 1e6 ? 1e6 : Math.abs(hz) >= 1e3 ? 1e3 : 1;
  return `${Number((hz / unit).toPrecision(decimals))} ${UNITS[unit]}`;
}

export function rateLabel(rate) {
  return frequencyLabel(rate).replace('MHz', 'MS/s').replace('kHz', 'kS/s').replace(' Hz', ' S/s');
}

export function rfHidCommand(id, request) {
  const { Mode, StartHz, StopHz, Points, Dut, Estimator, WelchFrames } = request;
  if (!request.Routing) throw new Error('必须指定测量路由');
  const {Matrix,Output,Reference,Response}=request.Routing;
  const fields=['RF',id,Mode,StartHz,StopHz,Points,Dut,Estimator||'H1',WelchFrames||7,+Matrix,Output,Reference,Response];
  if (Mode==='stepped') {
    if (!request.StepProfile) throw new Error('必须指定步进测量方式');
    fields.push(request.StepProfile);
  }
  return fields.join(',')+'\n';
}

function readResult(raw, request) {
  if (raw?.Mode !== request.Mode || raw.Dut !== request.Dut || !['SIM', 'PL'].includes(raw.Backend) || !Array.isArray(raw.Points)) {
    throw new Error('引擎返回的测量结果格式有误');
  }
  if (raw.Points.some(row => !finite(row?.FrequencyHz) || row.FrequencyHz <= 0)) throw new Error('引擎返回了无效的频点');
  const bands = Array.isArray(raw.Bands) ? raw.Bands : [];
  const points = raw.Points.slice().sort((a, b) => a.FrequencyHz - b.FrequencyHz).map(point => {
    const rate = point.SampleRateHz ?? raw.SampleRateHz;
    const band = bands.find(item => item.SampleRateHz === rate && point.FrequencyHz >= item.StartHz && point.FrequencyHz <= item.StopHz)
      ?? bands.find(item => item.SampleRateHz === rate);
    return { ...point, SampleRateHz: rate, band };
  });
  const curves=raw.Traces?.map(t=>readResult({...t,Dut:raw.Dut,Mode:raw.Mode,Backend:raw.Backend},request));
  return { ...raw, Bands: bands, Points: points, Traces:curves };
}

function stepFor(span, segments) {
  const raw = span / segments;
  const magnitude = 10 ** Math.floor(Math.log10(raw));
  const multiplier = [1, 2, 2.5, 5, 10].find(n => n >= raw / magnitude) ?? 10;
  return magnitude * multiplier;
}

function sequence(low, high, step) {
  const first = Math.ceil(low / step - 1e-8);
  const last = Math.floor(high / step + 1e-8);
  return Array.from({ length: Math.max(0, last - first + 1) }, (_, i) => (first + i) * step);
}

function yAxis(key, points) {
  if (key === 'PhaseDeg') return { low: -180, high: 180, ticks: [-180, -120, -60, 0, 60, 120, 180] };
  if (key === 'Coherence') return { low: 0, high: 1, ticks: sequence(0, 1, 0.2) };
  const values = points.map(p => p[key]).filter(finite);
  const min = values.length ? Math.min(...values) : 0;
  const max = values.length ? Math.max(...values) : 0;
  const pad = Math.max(key === 'UnwrappedPhaseDeg' ? 15 : 0.5, (max - min) * 0.06);
  const step = stepFor(max - min + 2 * pad, 6);
  const low = Math.floor((min - pad) / step) * step;
  const high = Math.ceil((max + pad) / step) * step;
  return { low, high, ticks: sequence(low, high, step) };
}

function frequencyTicks(low, high, logarithmic, width) {
  if (!logarithmic || high / low < 2.1) return sequence(low, high, stepFor(high - low, Math.max(2, Math.floor(width / 83))));
  const ticks = [];
  const minor = high / low <= 100 || width > 650;
  for (let decade = 10 ** Math.floor(Math.log10(low)); decade <= high; decade *= 10) {
    for (const multiplier of minor ? [1, 2, 5] : [1]) {
      const tick = decade * multiplier;
      if (tick >= low && tick <= high) ticks.push(tick);
    }
  }
  return ticks;
}

function plot(canvas, points, range, trace, { key, cursor, curves=[], mini = false, scale = 'log', units = 'auto' }) {
  const width = canvas.clientWidth;
  const height = canvas.clientHeight;
  if (!width || !height) return null;
  const dpr = window.devicePixelRatio || 1;
  const pixelWidth = Math.round(width * dpr);
  const pixelHeight = Math.round(height * dpr);
  if (canvas.width !== pixelWidth || canvas.height !== pixelHeight) {
    canvas.width = pixelWidth;
    canvas.height = pixelHeight;
  }
  const ctx = canvas.getContext('2d');
  ctx.setTransform(pixelWidth / width, 0, 0, pixelHeight / height, 0, 0);
  ctx.clearRect(0, 0, width, height);

  const left = mini ? 1 : 47;
  const right = width - (mini ? 1 : 30);
  const top = mini ? 1 : 14;
  const bottom = height - (mini ? 1 : 42);
  const w = right - left;
  const h = bottom - top;
  const { low, high, ticks } = yAxis(key, curves.length?curves.flatMap(c=>c.Points):points);
  const start = Math.min(range.StartHz, points[0]?.FrequencyHz ?? Infinity);
  const stop = Math.max(range.StopHz, points.at(-1)?.FrequencyHz ?? -Infinity);
  const logarithmic = scale === 'log';
  const transform = logarithmic ? Math.log10 : x => x;
  const xOrigin = transform(start);
  const xSpan = transform(stop) - xOrigin;
  const X = x => left + (transform(x) - xOrigin) * w / xSpan;
  const Y = y => top + (high - y) * h / (high - low);

  ctx.fillStyle = '#fdfefe';
  ctx.fillRect(left, top, w, h);
  const xTicks = frequencyTicks(start, stop, logarithmic, w).filter(hz => hz > start * (1 + 1e-10) && hz < stop * (1 - 1e-10));
  const axisLabels = [start, ...xTicks, stop];
  ctx.font = '11px Consolas, monospace';
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  ctx.fillStyle = '#43596f';
  const digits = Math.min(12, Math.max(4, Math.ceil(Math.log10(stop / (stop - start))) + 2));
  const xLabel = hz => units === 'auto' ? frequencyLabel(hz, digits) : String(Number((hz / Number(units)).toPrecision(Math.max(5, digits))));
  const edgeX = (hz, text) => {
    const half = ctx.measureText(text).width / 2;
    return Math.min(width - half - 3, Math.max(half + 3, X(hz)));
  };
  let previousRight = -Infinity;
  const stopLeft = edgeX(stop, xLabel(stop)) - ctx.measureText(xLabel(stop)).width / 2;
  for (const hz of axisLabels) {
    const x = X(hz);
    ctx.beginPath();
    ctx.strokeStyle = '#e0e7ef';
    ctx.moveTo(x, top);
    ctx.lineTo(x, bottom);
    ctx.stroke();
    if (mini) continue;
    const label = xLabel(hz);
    const labelX = edgeX(hz, label);
    const labelHalf = ctx.measureText(label).width / 2;
    if (hz !== start && hz !== stop && (labelX - labelHalf < previousRight + 6 || labelX + labelHalf > stopLeft - 6)) continue;
    ctx.fillText(label, labelX, bottom + 5);
    previousRight = labelX + labelHalf;
  }
  if (!mini) {
    ctx.font = '11px "Microsoft YaHei", sans-serif';
    ctx.fillText(units === 'auto' ? '频率' : `频率 (${UNITS[units]})`, (left + right) / 2, bottom + 22);
  }
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'right';
  ctx.font = '11px Consolas, monospace';
  for (const value of ticks) {
    const y = Y(value);
    ctx.beginPath();
    ctx.strokeStyle = value === 0 && key !== 'Coherence' ? '#a9bacb' : '#e0e7ef';
    ctx.moveTo(left, y);
    ctx.lineTo(right, y);
    ctx.stroke();
    if (!mini) ctx.fillText(String(Number(value.toFixed(2))), left - 6, y);
  }
  ctx.strokeStyle = '#9db0c1';
  ctx.strokeRect(left, top, w, h);

  ctx.save();
  ctx.beginPath();
  ctx.rect(left - 1, top - 1, w + 2, h + 2);
  ctx.clip();
  for(const curve of curves){
    if(curve.Points===points)continue;
    ctx.strokeStyle=({H11:'#087ca5',H12:'#7662cb',H21:'#df771d',H22:'#129779'})[curve.Path];
    ctx.beginPath();ctx.lineWidth=1.3;
    let last;
    for(const pt of curve.Points){
      if(!finite(pt[key])){last=null;continue;}
      if(!last || pt.SampleRateHz!==last.SampleRateHz || (key==='PhaseDeg' && Math.abs(pt[key]-last[key])>180))
        ctx.moveTo(X(pt.FrequencyHz),Y(pt[key]));
      else ctx.lineTo(X(pt.FrequencyHz),Y(pt[key]));
      last=pt;
    }
    ctx.stroke();
  }
  ctx.lineWidth = mini ? 1 : 1.6;
  ctx.strokeStyle = trace.color;
  ctx.fillStyle = trace.color;
  ctx.beginPath();
  let previous = null;
  for (const point of points) {
    const value = point[key];
    if (!finite(value)) {
      previous = null;
      continue;
    }
    const x = X(point.FrequencyHz);
    const y = Y(value);
    if (!previous || previous.SampleRateHz !== point.SampleRateHz || (key === 'PhaseDeg' && Math.abs(value - previous[key]) > 180)) ctx.moveTo(x, y);
    else ctx.lineTo(x, y);
    previous = point;
  }
  ctx.stroke();
  for (const point of points) {
    if (!finite(point[key])) continue;
    ctx.beginPath();
    ctx.arc(X(point.FrequencyHz), Y(point[key]), mini ? 0.7 : 1.65, 0, Math.PI * 2);
    ctx.fill();
  }
  if (cursor) {
    const x = X(cursor.FrequencyHz);
    ctx.strokeStyle = '#61798d';
    ctx.lineWidth = 1;
    ctx.setLineDash([4, 3]);
    ctx.beginPath();
    ctx.moveTo(x, top);
    ctx.lineTo(x, bottom);
    ctx.stroke();
    if (finite(cursor[key])) {
      ctx.beginPath();
      ctx.arc(x, Y(cursor[key]), 4, 0, Math.PI * 2);
      ctx.fill();
    }
  }
  ctx.restore();
  return X;
}

function formatTrace(value, trace) {
  if (!finite(value)) return '—';
  if (trace.key === 'Coherence') return value.toFixed(4);
  if (trace.key === 'PhaseDeg') return `${value.toFixed(2)}°`;
  return `${value.toFixed(3)} dB`;
}

function delayLabel(samples, rate) {
  if (!finite(samples) || !finite(rate) || rate <= 0) return '—';
  if (samples === 0) return '0 ns · 0 点';
  const seconds = Math.abs(samples / rate);
  const [scale, units] = seconds >= 1 ? [1, 's'] : seconds >= 1e-3 ? [1e3, 'ms'] : seconds >= 1e-6 ? [1e6, 'µs'] : [1e9, 'ns'];
  return `${Number((samples / rate * scale).toPrecision(5))} ${units} · ${samples} 点`;
}

function rowWith(values, cellType = 'td') {
  const row = document.createElement('tr');
  for (const value of values) {
    const cell = document.createElement(cellType);
    if (cellType === 'th') cell.scope = 'col';
    cell.append(value);
    row.append(cell);
  }
  return row;
}

const PHASE_LABELS = {
  queued: '等待板端采集通道', preparing: '板端准备采集', capture: '采集数字回环',
  settling: '检查稳态读窗', analysis: '分析已采集数据', done: '板端已完成采集',
  error: '板端测量出错', cancelled: '板端已停止采集'
};

function durationLabel(seconds) {
  const n = Math.max(0, Math.ceil(seconds));
  return n < 60 ? `${n} 秒` : `${Math.floor(n / 60)} 分 ${n % 60} 秒`;
}

export function setupRfPanel({ measure, cancel }) {
  const form = el('rfForm');
  const canvas = el('rfCanvas');
  const phaseView = el('rfPhaseView');
  const unit = el('rfChartUnit');
  const scale = el('rfChartScale');
  const stored = new Map(Object.keys(MODES).map(mode => [mode, []]));
  let mode = 'log';
  let available = false;
  let connected = false;
  let supported = false;
  let running = false;
  let cancelable = false;
  let cancelling = false;
  let activeTrace = TRACES[0];
  let selected = null;
  let live = null;
  let mapX;
  let cursor = -1;
  let cursorsOn = true;
  let tableOn = false;
  let datasetNumber = 0;

  function updateRoute(event){
    const matrix=el('rfMatrix').value==='1',ref=el('rfReference'),resp=el('rfResponse');
    el('rfSingle').hidden=matrix;
    if(matrix && event.target.id==='rfMatrix')el('rfDut').value='matrix';
    if(+ref.value && (+resp.value===0||resp.value===ref.value)){
      if(event.target===resp)ref.value=+resp.value?String(3-Number(resp.value)):'0';
      else resp.value=String(3-Number(ref.value));
    }
    el('rfRouteHint').textContent=matrix?'OUT1、OUT2 依次激励，发生器作参考':'未选输出在测量期间静音';
  }
  el('rfRoutes').addEventListener('change',updateRoute);
  el('rfInspect').onchange=()=>{refreshResults();updateResultRefs();};
  function readRequest() {
    const request = {
      Mode: mode,
      StartHz: el('rfStart').valueAsNumber * Number(el('rfStartUnit').value),
      StopHz: el('rfStop').valueAsNumber * Number(el('rfStopUnit').value),
      Points: el('rfPoints').valueAsNumber,
      Dut: el('rfDut').value
    };
    if(!el('rfRoutes').hidden){
      const Matrix=el('rfMatrix').value==='1';
      request.Routing={Matrix,Output:+el('rfOutput').value,Reference:Matrix?0:+el('rfReference').value,Response:Matrix?0:+el('rfResponse').value};
      request.ApplyCalibration=true;
      if(mode==='stepped'){
        const profile=el('stepProfile').value;
        request.StepProfile=profile;
        request.SettlingAlgorithm=profile==='fast'?'none':profile==='average'?'average':'flat';
        request.Harmonics=profile==='harmonics'?5:0;
      }
    }
    if (mode === 'transfer') {
      request.Estimator = el('rfEstimator').value;
      request.WelchFrames = el('rfWelchFrames').valueAsNumber;
    }
    return request;
  }
  const rfStatus = (message, error = false) => {
    el('rfStatus').textContent = message;
    el('rfStatus').dataset.error = String(error);
  };
  const recordInView = () => live ?? selected;
  const activePoints = () => {
    const result=recordInView()?.result;
    return result?.Traces?.[Number(el('rfInspect').value)]?.Points ?? result?.Points ?? [];
  };
  const keyFor = trace => trace.key === 'PhaseDeg' ? phaseView.value : trace.key;

  function drawMainPlot() {
    const points = activePoints();
    const record = recordInView();
    const result = record?.result;
    const key = keyFor(activeTrace);
    const point = cursorsOn ? points[cursor] : null;
    const availableValues = points.some(row => finite(row[key]));
    const request = record?.request ?? readRequest();
    const validRange = request.StartHz >= MIN_HZ && request.StopHz <= MAX_HZ && request.StartHz < request.StopHz;
    const range = validRange ? request : { StartHz: MIN_HZ, StopHz: MAX_HZ };
    canvas.tabIndex = points.length && cursorsOn ? 0 : -1;
    el('rfEmpty').hidden = availableValues;
    let emptyMessage = live && !points.length ? '等待首批实测频点' : result ? '本次测量无可用读数' : '等待测量数据';
    if (result && key === 'Coherence' && (result.Frames ?? request.WelchFrames) === 1) emptyMessage = '相干度需要多帧 Welch 数据';
    if (result && activeTrace.key === 'PhaseDeg' && (result.Estimator ?? request.Estimator) === 'MagnitudeOnly') emptyMessage = '仅幅值估计没有相位读数';
    el('rfEmpty').textContent = emptyMessage;
    el('rfCursorFreq').textContent = frequencyLabel(point?.FrequencyHz, 8);
    el('rfCursorValueName').textContent = key === 'UnwrappedPhaseDeg' ? '展开相位' : activeTrace.name;
    el('rfCursorValue').textContent = formatTrace(point?.[key], activeTrace);
    el('rfCursorRate').textContent = rateLabel(point?.SampleRateHz);
    el('rfCursorBand').textContent = point?.band ? `${frequencyLabel(point.band.StartHz)}–${frequencyLabel(point.band.StopHz)}` : '—';
    el('rfCursorDelayField').hidden = !result?.Bands.length || finite(result.SampleRateHz);
    el('rfCursorDelay').textContent = delayLabel(point?.band?.DelaySamples, point?.band?.SampleRateHz);
    mapX = plot(canvas, points, range, activeTrace, { key, cursor: point, curves:result?.Traces, scale: scale.value, units: unit.value });
  }

  function drawPointTable() {
    if (!tableOn) return;
    const head = document.createElement('thead');
    const body = document.createElement('tbody');
    head.append(rowWith(['频率 (Hz)', `${activeTrace.name} (${activeTrace.unit})`, '采样率'], 'th'));
    const key = keyFor(activeTrace);
    for (const p of activePoints()) body.append(rowWith([
      `${Number(p.FrequencyHz.toPrecision(10))}`, formatTrace(p[key], activeTrace), rateLabel(p.SampleRateHz)
    ]));
    el('rfPointTable').replaceChildren(head, body);
  }

  function updateTools() {
    el('rfChartTitle').textContent = activeTrace.title;
    el('rfYUnit').textContent = `Y · ${activeTrace.unit}`;
    el('rfPhaseOption').hidden = activeTrace.key !== 'PhaseDeg';
    const points = activePoints();
    el('rfCursorToggle').disabled = !points.length || tableOn;
    el('rfTableToggle').disabled = !points.length;
    el('rfCursorToggle').setAttribute('aria-pressed', String(cursorsOn));
    el('rfTableToggle').setAttribute('aria-pressed', String(tableOn));
    el('rfPlotFrame').hidden = tableOn;
    el('rfTableWrap').hidden = !tableOn;
  }

  function updateResultRefs() {
    const result = recordInView()?.result;
    const points = activePoints();
    el('rfResultSource').textContent = live ? [result.Backend, '实时测量'].filter(Boolean).join(' · ')
      : result ? (result.Backend === 'PL' ? 'PL · 数字回环' : 'SIM · 软件仿真') : '';
    el('anaRate').textContent = live && finite(live.stageRate) ? `当前 ${rateLabel(live.stageRate)}`
      : result?.Bands.length > 1 && !finite(result.SampleRateHz) ? `${result.Bands.length} 频段 · 分段采样` : rateLabel(result?.SampleRateHz);
    const selectedCurve=result?.Traces?.[Number(el('rfInspect').value)];
    const method=points[0]?.Acquisition;
    el('rfComputation').textContent=method==='TonePlan'?'FPGA 批量扫频':
      method==='WindowIntegrals'?'FPGA 分窗积分':result?.SpectrumBackend ??
        (result?.PhaseEstimator==='Worksheet'?'工作表相位':points.length?'逐帧分析':'—');
    el('anaDelay').textContent = delayLabel(selectedCurve?selectedCurve.DelaySamples:result?.DelaySamples, result?.SampleRateHz);
    el('anaPoints').textContent = result ? `${points.filter(p => finite(p.GainDb)).length} / ${live?.request.Points ?? points.length}` : '—';
    if (!points.length) tableOn = false;
    updateTools();
    drawMainPlot();
    drawPointTable();
  }

  function setTrace(trace) {
    activeTrace = trace;
    for (const button of document.querySelectorAll('[data-trace]')) button.setAttribute('aria-pressed', String(button.dataset.trace === trace.key));
    updateResultRefs();
  }

  const traceList = () => mode === 'transfer' ? TRACES : TRACES.slice(0, 2);
  function refreshResults() {
    const list = el('rfResultList');
    const strip = el('rfFilmstrip');
    list.replaceChildren();
    strip.replaceChildren();
    const traces = traceList();
    if (!traces.includes(activeTrace)) activeTrace = traces[0];
    for (const trace of traces) {
      const button = () => {
        const btn = document.createElement('button');
        btn.type = 'button';
        btn.dataset.trace = trace.key;
        btn.setAttribute('aria-pressed', String(trace === activeTrace));
        btn.addEventListener('click', () => setTrace(trace));
        return btn;
      };
      const row = button();
      const caption = document.createElement('span');
      caption.textContent = trace.unit;
      row.append(trace.name, caption);
      list.append(row);
      const thumb = button();
      const preview = document.createElement('canvas');
      preview.setAttribute('aria-hidden', 'true');
      thumb.append(preview, trace.name);
      strip.append(thumb);
      const request = recordInView()?.request ?? readRequest();
      const valid = request.StartHz >= MIN_HZ && request.StopHz <= MAX_HZ && request.StartHz < request.StopHz;
      plot(preview, activePoints(), valid ? request : { StartHz: MIN_HZ, StopHz: MAX_HZ }, trace, { key: keyFor(trace), mini: true });
    }
  }

  function select(record) {
    selected = record;
    const pick=el('rfInspect');
    pick.replaceChildren();
    for(const [i,t] of (record?.result.Traces??[]).entries())
      pick.add(new Option(t.Path+' · OUT'+t.Output+' → IN'+t.Response+' / '+(t.Reference?'IN'+t.Reference:'GEN'),i));
    pick.hidden=!pick.length;
    cursor = record ? Math.floor(record.result.Points.length / 2) : -1;
    refreshResults();
    refreshDatasets();
    updateResultRefs();
  }

  function refreshDatasets() {
    const rows = el('rfDatasets').tBodies[0];
    rows.replaceChildren();
    for (const item of stored.get(mode)) {
      const choice = document.createElement('input');
      choice.type = 'radio';
      choice.name = 'rfDataset';
      choice.checked = item === selected;
      choice.disabled = running;
      choice.addEventListener('change', () => select(item));
      const label = document.createElement('label');
      label.append(choice, `测量 ${item.number}`);
      const row = rowWith([label, item.time, item.result.Backend, DUT[item.request.Dut], `${item.result.Points.length}`]);
      if (item === selected) row.setAttribute('aria-current', 'true');
      rows.append(row);
    }
    el('rfClear').disabled = running || !stored.get(mode).length;
    el('rfCsv').disabled = running || !selected?.result.Points.length;
  }

  function updateRunButtons() {
    el('rfRun').hidden = running;
    el('rfRun').disabled = !available;
    el('rfStopRun').hidden = !running;
    el('rfStopRun').disabled = !cancelable || cancelling;
    el('rfStopRun').textContent = cancelling ? '正在停止…' : '■ 停止';
    el('rfFields').disabled = running;
    el('rfDut').disabled = running;
  }

  function validate() {
    const request = readRequest();
    const start = el('rfStart');
    const stop = el('rfStop');
    const allowed = value => value >= MIN_HZ && value <= MAX_HZ;
    start.setCustomValidity(finite(request.StartHz) && !allowed(request.StartHz) ? '频率范围为 0.1 Hz 至 25 MHz。' : '');
    stop.setCustomValidity(finite(request.StopHz) && !allowed(request.StopHz) ? '频率范围为 0.1 Hz 至 25 MHz。'
      : request.StartHz >= request.StopHz ? '终止频率必须高于起始频率。' : '');
    if (request.StartHz === 0.1 && request.StopHz === MAX_HZ) {
      const defaultSeconds = { log: 188.125, stepped: 286.875,
        transfer: (4096 + Math.max(0, (request.WelchFrames || 1) - 1) * 2048) / 51.2 };
      el('rfMeasurementHint').textContent = `实板全频段最低频段首次采集约 ${durationLabel(defaultSeconds[mode])}。全程还包括其他频点、分析与回传。`;
    } else if (request.StartHz < 10) {
      el('rfMeasurementHint').textContent = '实板低频采集可能耗时数分钟，开始后可查看当前阶段的估计时长。';
    } else {
      el('rfMeasurementHint').textContent = '';
    }
  }

  function updateLive({ board, points }) {
    if (!live || cancelling) return;
    const progress = el('rfPointProgress');
    el('rfLiveProgress').hidden = false;
    const { BandStartHz: start, BandStopHz: stop, SampleRateHz: rate, FrequencyHz: tone,
      RecordSamples: samples, RecordSeconds: expected, StageElapsedSeconds: stageElapsed, ElapsedSeconds: elapsed,
      CompletedPoints: done, TotalPoints: total } = board ?? {};
    const phase = String(board?.Phase ?? '').toLowerCase();
    rfStatus(PHASE_LABELS[phase] ?? (board ? '板端正在测量' : '等待板端完成采集…'));
    const details = [];
    if (finite(done) && finite(total) && total > 0 && done >= 0 && done <= total) {
      progress.max = total;
      progress.value = done;
      details.push(`${done} / ${total} 频点已完成`);
    }
    if (finite(elapsed)) details.push(`总计已用 ${durationLabel(elapsed)}`);
    if (finite(start) && finite(stop)) details.push(`频段 ${frequencyLabel(start)}–${frequencyLabel(stop)}`);
    if (finite(tone)) details.push(`当前频点 ${frequencyLabel(tone)}`);
    if (finite(samples) && finite(rate)) details.push(`${samples.toLocaleString('zh-CN')} 点 @ ${rateLabel(rate)}`);
    if (phase === 'capture' && finite(expected) && expected > 0) {
      const simulated = live.result.Backend === 'SIM';
      const duration = `${simulated ? '实板等效时长' : '本次采集估计'} ${durationLabel(expected)}`;
      const stage = simulated || !finite(stageElapsed) ? '' : stageElapsed < expected ? ` · 约剩 ${durationLabel(expected - stageElapsed)}` : ' · 等待板端确认';
      details.push(duration + stage);
    }
    el('rfStageMetrics').textContent = board ? details.join('\n') : '此连接尚未返回分阶段进度。';
    if (finite(start) && finite(stop) && finite(rate) && !live.result.Bands.some(b => b.StartHz === start && b.StopHz === stop && b.SampleRateHz === rate)) {
      live.result.Bands.push({ StartHz: start, StopHz: stop, SampleRateHz: rate });
    }
    const previousRate = live.stageRate;
    live.stageRate = rate;
    if (points.length) {
      live.result = readResult({ ...live.result, Points: [...activePoints(), ...points] }, live.request);
      if (cursor < 0) cursor = 0;
      refreshResults();
    }
    if (points.length || previousRate !== rate) updateResultRefs();
  }

  function updateTransfer({ state, received, length }) {
    if (!live || cancelling) return;
    el('rfLiveProgress').hidden = false;
    rfStatus(state === 'done' ? '正在读取最终结果…' : '正在读取板端结果…');
    el('rfStageMetrics').textContent = `${received.toLocaleString('zh-CN')} / ${length.toLocaleString('zh-CN')} B 已接收`;
  }

  form.addEventListener('input', () => {
    validate();
    if (!selected) drawMainPlot();
  });
  el('rfDut').addEventListener('input', validate);
  el('rfHighPreset').addEventListener('click', () => {
    el('rfStart').value = '1';
    el('rfStartUnit').value = '1000000';
    el('rfStop').value = '25';
    el('rfStopUnit').value = '1000000';
    validate();
    if (!selected) drawMainPlot();
  });
  form.addEventListener('submit', async event => {
    event.preventDefault();
    validate();
    if (!available || running || !form.reportValidity()) return;
    const request = readRequest();
    const append = el('rfAppend').checked;
    running = true;
    live = { request, result: { Mode: request.Mode, Dut: request.Dut, Points: [], Bands: [], Backend: null } };
    cursor = -1;
    el('rfPointProgress').removeAttribute('value');
    el('rfLiveProgress').hidden = false;
    el('rfStageMetrics').textContent = '';
    updateRunButtons();
    refreshDatasets();
    refreshResults();
    updateResultRefs();
    rfStatus('正在启动板端测量…');
    const start = performance.now();
    try {
      const data = await measure(request, {
        ready(backend) {
          live.result.Backend = backend;
          cancelable = true;
          updateRunButtons();
          updateResultRefs();
        },
        progress: updateLive,
        transfer: updateTransfer
      });
      if (!data) {
        rfStatus('测量已停止。');
        return;
      }
      const result = readResult(data, request);
      const record = { request, result, number: ++datasetNumber, time: new Date().toLocaleTimeString('zh-CN', { hour12: false }) };
      if (!append) stored.get(mode).length = 0;
      stored.get(mode).unshift(record);
      selected = record;
      rfStatus(`测量完成 · ${((performance.now() - start) / 1000).toFixed(2)} s · ${result.Backend}`);
    } catch (error) {
      rfStatus(error.message, true);
    } finally {
      running = false;
      live = null;
      cancelable = false;
      cancelling = false;
      el('rfLiveProgress').hidden = true;
      select(selected);
      updateRunButtons();
    }
  });
  el('rfStopRun').addEventListener('click', async () => {
    cancelling = true;
    updateRunButtons();
    rfStatus('正在停止采集…');
    try { await cancel(); }
    catch (error) {
      rfStatus(error.message, true);
      cancelling = false;
      updateRunButtons();
    }
  });

  phaseView.addEventListener('change', () => {
    refreshResults();
    updateResultRefs();
  });
  for (const control of [unit, scale]) control.addEventListener('change', drawMainPlot);
  el('rfCursorToggle').addEventListener('click', () => {
    cursorsOn = !cursorsOn;
    updateResultRefs();
  });
  el('rfTableToggle').addEventListener('click', () => {
    tableOn = !tableOn;
    updateResultRefs();
  });
  el('rfDatasetsToggle').addEventListener('click', event => {
    const wrap = el('rfDatasetsWrap');
    wrap.hidden = !wrap.hidden;
    event.currentTarget.setAttribute('aria-expanded', String(!wrap.hidden));
  });
  el('rfClear').addEventListener('click', () => {
    stored.get(mode).length = 0;
    select(null);
    updateAvailabilityMessage();
  });
  el('rfCsv').addEventListener('click', () => {
    const columns = ['FrequencyHz', 'SampleRateHz', 'GainDb', 'PhaseDeg', 'UnwrappedPhaseDeg', 'Coherence'];
    const lines = [columns.join(','), ...activePoints().map(point => columns.map(name => point[name] ?? '').join(','))];
    const url = URL.createObjectURL(new Blob([lines.join('\r\n')], { type: 'text/csv;charset=utf-8' }));
    const a = document.createElement('a');
    a.href = url;
    a.download = `BX71-${mode}-${selected.result.Backend}-${selected.number}.csv`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(url), 5000);
  });
  const pointCursor = event => {
    if (!mapX || !cursorsOn || !activePoints().length) return;
    const x = event.clientX - canvas.getBoundingClientRect().left;
    let closest = cursor;
    let distance = Infinity;
    for (const [index, point] of activePoints().entries()) {
      const dx = Math.abs(mapX(point.FrequencyHz) - x);
      if (dx < distance) {
        closest = index;
        distance = dx;
      }
    }
    if (closest !== cursor) {
      cursor = closest;
      drawMainPlot();
    }
  };
  canvas.addEventListener('pointermove', event => { if (event.pointerType !== 'touch') pointCursor(event); });
  canvas.addEventListener('pointerdown', pointCursor);
  canvas.addEventListener('keydown', event => {
    if (!cursorsOn || !activePoints().length || !['ArrowLeft', 'ArrowRight', 'Home', 'End'].includes(event.key)) return;
    event.preventDefault();
    const last = activePoints().length - 1;
    if (event.key === 'Home') cursor = 0;
    else if (event.key === 'End') cursor = last;
    else cursor = Math.min(last, Math.max(0, cursor + (event.key === 'ArrowLeft' ? -1 : 1)));
    drawMainPlot();
  });
  new ResizeObserver(drawMainPlot).observe(canvas);
  select(null);
  validate();

  function updateAvailabilityMessage() {
    if (running) return;
    const message = !connected ? '连接仪器后可开始测量。' : !supported ? '当前仪器未启用此测量。' : '已就绪。';
    rfStatus(message);
  }

  return {
    selectMode(next) {
      if (next === 'monitor' || next === 'meters' || next === mode) return;
      mode = next;
      el('rfStimulus').textContent = MODES[mode].stimulus;
      el('rfTransferFields').hidden = mode !== 'transfer';
      el('rfWelchFrames').disabled = mode !== 'transfer';
      activeTrace = TRACES[0];
      tableOn = false;
      select(stored.get(mode)[0] ?? null);
      validate();
      updateAvailabilityMessage();
    },
    setAvailability(ready, isConnected, isSupported) {
      const change = connected !== isConnected || supported !== isSupported;
      available = ready;
      connected = isConnected;
      supported = isSupported;
      if (change) updateAvailabilityMessage();
      updateRunButtons();
    }
  };
}
