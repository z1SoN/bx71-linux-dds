import { frequencyLabel, rateLabel } from './rf-panel.js';

export function meterValues(frame) {
  const m = frame.meters;
  if (!m) throw new Error('缺少同帧仪表数据');
  return [m.RmsFs, m.PeakToPeakFs, frame.peakHz, frame.peakDbfs, m.AcRmsFs,
          m.CrestDb, m.DcFs, m.MaxFs, m.MinFs, m.PeakFs];
}

function risingEdge(samples) {
  for (let i = 1; i < samples.length / 2; i++) if (samples[i - 1] < 0 && samples[i] >= 0) return i;
  return 0;
}

function chart(canvas, { values = [], peer, min, max, xTitle, xLabels, xPeer, color }) {
  const width = canvas.clientWidth;
  const height = canvas.clientHeight;
  if (!width || !height) return;
  const dpr = window.devicePixelRatio || 1;
  if (canvas.width !== Math.round(width * dpr) || canvas.height !== Math.round(height * dpr)) {
    canvas.width = Math.round(width * dpr);
    canvas.height = Math.round(height * dpr);
  }
  const ctx = canvas.getContext('2d');
  ctx.setTransform(canvas.width / width, 0, 0, canvas.height / height, 0, 0);
  ctx.clearRect(0, 0, width, height);
  const left = 37, right = width - 19, top = 12, bottom = height - (xPeer ? 54 : 37);
  const w = right - left, h = bottom - top;
  const Y = x => top + (max - x) * h / (max - min);
  ctx.font = '10px Consolas, monospace';
  ctx.fillStyle = '#526981';
  for (let tick = 0; tick <= 4; tick++) {
    const x = left + w * tick / 4;
    const y = top + h * tick / 4;
    ctx.strokeStyle = '#e2e8f0';
    ctx.beginPath();
    ctx.moveTo(x, top);
    ctx.lineTo(x, bottom);
    ctx.moveTo(left, y);
    ctx.lineTo(right, y);
    ctx.stroke();
    ctx.textAlign = 'right';
    ctx.textBaseline = 'middle';
    ctx.fillText(String(Number((max - (max - min) * tick / 4).toFixed(1))), left - 5, y);
    ctx.textAlign = 'center';
    ctx.textBaseline = 'top';
    if (xLabels) {
      ctx.fillStyle=xPeer?color:'#526981';
      ctx.fillText(xLabels(tick/4),x,bottom+5);
      if(xPeer){ctx.fillStyle='#cd6008';ctx.fillText(xPeer(tick/4),x,bottom+20);}
      ctx.fillStyle='#526981';
    }
  }
  ctx.font = '11px "Microsoft YaHei", sans-serif';
  ctx.fillText(xTitle, (left + right) / 2, bottom + (xPeer ? 35 : 19));
  ctx.strokeStyle = '#9bacbf';
  ctx.strokeRect(left, top, w, h);
  if (!values.length) return;
  ctx.save();
  ctx.beginPath();
  ctx.rect(left, top, w, h);
  ctx.clip();
  for (const [trace,stroke] of [[values,color],[peer,'#dc6c19']]) {
    if(!trace?.length) continue;
    ctx.strokeStyle=stroke;
    ctx.lineWidth=1.5;
    ctx.beginPath();
    for(let i=0;i<trace.length;i++) {
      const x=left+i*w/Math.max(1,trace.length-1), y=Y(trace[i]);
      if(i)ctx.lineTo(x,y);else ctx.moveTo(x,y);
    }
    ctx.stroke();
  }
  ctx.restore();
}

export function setupDdsMonitor() {
  const el = id => document.getElementById(id);
  const scope = el('scopeCanvas');
  const fft = el('spectrumCanvas');
  let activeFrame = null;

  function plotFrame() {
    // Keep both channels in acquisition order, even when one trace is hidden.
    const selected = el('monitorInput').value;
    const frame = activeFrame?.peer && selected !== 'both'
      ? (selected === '1' ? activeFrame.peer : {...activeFrame, peer:null})
      : activeFrame;
    // 值来自当前显示的这一帧。采样环在屏幕刷新期间继续写入，帧间跳号与帧内缺样要分开。
    el('spectrumSource').textContent=frame?.spectrumBackend ?? '—';
    el('spectrumBin').textContent=frame ? Number((frame.sampleRateHz/frame.samples.length).toPrecision(6))+' Hz' : '—';
    el('captureCount').textContent=frame?.samples.length.toLocaleString() ?? '—';
    el('captureGap').textContent=Number.isFinite(frame?.skipped) ? frame.skipped.toLocaleString() : '—';
    const diff=[frame?.comparison,frame?.peer?.comparison].filter(Boolean).sort((a,b)=>b.MaxDeltaLsb-a.MaxDeltaLsb)[0];
    el('comparisonRow').hidden=!diff;
    el('comparisonValue').textContent=diff ? Number(diff.MaxDeltaLsb.toPrecision(4))+' LSB' : '—';
    const samples = frame?.samples;
    const setting=el('triggerLane').value;
    const separate=setting==='dual' && !!frame?.peer;
    el('cycle2Label').hidden=!separate;
    const channel=activeFrame?.peer && setting==='1'?activeFrame.peer:activeFrame;
    function bounds(f,k){
      if(!f)return {start:0,n:0,us:0};
      const start=el('ddsTrigger').checked?risingEdge(f.samples):0;
      const cycles=Math.min(10,Math.max(1,Number(el(k).value)||3));
      const n=Math.min(f.samples.length-start,Math.max(3,Math.round(cycles*f.sampleRateHz/f.actualFreqHz)+1));
      return {start,n,us:(n-1)*1e6/f.sampleRateHz};
    }
    const a=bounds(setting==='dual'?frame:channel,setting==='dual'&&selected==='1'?'cycle2':'cycle1');
    const b=separate?bounds(frame.peer,'cycle2'):a;
    // 只画所选带宽内的实测格点，横轴末端与最后一个格点一致。
    const bins=frame ? Math.min(frame.spectrumDbfs.length,1+Math.floor((frame.bandwidthHz||frame.sampleRateHz/2)*frame.samples.length/frame.sampleRateHz)) : 0;
    const nyquist = frame ? (bins-1)*frame.sampleRateHz/frame.samples.length : 0;
    const freqDiv = nyquist >= 1e6 ? 1e6 : 1e3;
    const slice = (s,r) => s ? Float64Array.from(s.subarray(r.start,r.start+r.n),x=>x/32768) : [];
    const one=slice(samples,a),two=slice(frame?.peer?.samples,b);
    let scale=1;
    for(const values of [one,two])for(const v of values)scale=Math.max(scale,Math.abs(v));
    chart(scope,{values:one,peer:two,min:-scale,max:scale,
      xTitle:separate?'独立时间轴 (µs) · 不比较相位':'时间 (µs) · 幅度 (FS)',color:selected==='1'?'#dc6c19':'#087ca5',
      xLabels:frame?t=>(separate&&t===0?'CH1  ':'')+Number((a.us*t).toPrecision(4)):null,
      xPeer:separate?t=>(t===0?'CH2  ':'')+Number((b.us*t).toPrecision(4)):null });
    chart(fft, { values: frame?.spectrumDbfs.subarray(0,bins), peer: frame?.peer?.spectrumDbfs.subarray(0,bins), min: frame?.precision && frame.precision!=='Preview' ? -200 : -160, max: 6,
      xTitle: `频率 (${freqDiv === 1e6 ? 'MHz' : 'kHz'}) · 电平 (dBFS)`, color: '#2664b1',
      xLabels: frame ? fraction => String(Number((nyquist / freqDiv * fraction).toPrecision(3))) : null });
  }

  const catalog=[
    ['RMS 电平','FS rms'],['峰峰值','FS pp'],['峰值频率','Hz'],['FFT 峰值','dBFS'],
    ['交流 RMS','FS rms'],['峰值因数','dB'],['直流电平','FS'],['最大值','FS'],['最小值','FS'],['峰值','FS']
  ];
  const visible=[0,1,2,3];
  const grid=el('meterGrid'),choice=el('meterChoice');
  function layout(){
    grid.replaceChildren(); choice.replaceChildren();
    for(const k of visible){
      const card=document.createElement('div');
      const [title,unit]=catalog[k];
      card.innerHTML=`<header><strong>${title}</strong><small>${unit}</small><button type="button" aria-label="移除${title}">−</button></header>
        <div class="meter-reading"><b>CH1</b><output id="reading-${k}-0">—</output></div>
        <div class="meter-reading"><b>CH2</b><output id="reading-${k}-1">—</output></div>`;
      card.querySelector('button').onclick=()=>{visible.splice(visible.indexOf(k),1);layout();};
      grid.append(card);
    }
    catalog.forEach(([title],k)=>{if(!visible.includes(k))choice.add(new Option(title,k));});
    el('meterAdd').disabled=choice.disabled=!choice.length;
    fillMeters();
  }
  el('meterAdd').onclick=()=>{if(choice.length){visible.push(Number(choice.value));layout();}};
  function fillMeters(){
    [activeFrame,activeFrame?.peer].forEach((frame,ch)=>{
      let values=[];
      if(frame){
        values = meterValues(frame);
      }
      for(const k of visible) {
        const value=values[k];
        el(`reading-${k}-${ch}`).textContent=Number.isFinite(value)?value.toFixed([2,3,5].includes(k)?3:6):'—';
      }
    });
  }
  layout();
  const observer = new ResizeObserver(plotFrame);
  observer.observe(scope);
  observer.observe(fft);
  for(const id of ['ddsTrigger','triggerLane','cycle1','cycle2'])el(id).addEventListener('change',plotFrame);
  return {
    redraw: plotFrame,
    render(frame) {
      activeFrame = frame;
      plotFrame();
      fillMeters();
    },
    clear() {
      activeFrame = null;
      plotFrame();
      fillMeters();
    }
  };
}
