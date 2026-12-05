// Both transports use the same configuration object. Send only fields the
// operator changed so a panel adjustment to the other output is preserved.
export function editDuplex(dialog, status, apply) {
  const form = dialog.querySelector('form');
  const panels = form.querySelector('.io-pair');
  const error = dialog.querySelector('[role="status"]');
  error.textContent = '';
  panels.replaceChildren();
  const read = [];
  for (let n = 0; n < 2; ++n) {
    const section = document.createElement('fieldset');
    section.innerHTML = `<legend>CH${n+1}</legend>`;
    panels.append(section);
    const control = (side, key, label, options) => {
      const original = status[side][n][key];
      const row = document.createElement('label');
      row.className = 'setting';
      const text = document.createElement('span');
      text.textContent = label;
      const list = Array.isArray(options);
      const field = document.createElement(list ? 'select' : 'input');
      field.name = side+n+key;
      if (list) {
        for (const [value, name] of options) field.add(new Option(name, String(value)));
      } else {
        Object.assign(field,{type:'number',step:'any',min:options.min,max:options.max,required:true});
      }
      field.value = String(original);
      row.append(text,field);
      section.append(row);
      read.push(changes => {
        const value = typeof original === 'boolean' ? field.value === 'true' : Number(field.value);
        if (value !== original) changes[side][n][key] = value;
      });
    };
    const gate = [[true,'开启'],[false,'关闭']];
    control('Outputs','OutputEnabled','输出通道',gate);
    control('Outputs','Enabled','GEN 激励',gate);
    control('Outputs','Dither','32 位 TPDF',gate);
    control('Outputs','WaveType','波形',[[0,'正弦'],[1,'方波'],[2,'三角波'],[3,'锯齿波']]);
    control('Outputs','FrequencyHz','频率 Hz',{min:.1,max:25e6});
    control('Outputs','Gain','振幅 FS',{min:0,max:1});
    control('Outputs','OffsetFs','偏置 FS',{min:-1,max:1});
    control('Outputs','PhaseDeg','相位 °',{min:-360,max:360});
    section.append(document.createElement('hr'));
    control('Inputs','Enabled','输入',gate);
    control('Inputs','Source','回环来源',[[1,'OUT1'],[2,'OUT2']]);
    control('Inputs','Gain','增益 ×',{min:0,max:16});
    control('Inputs','OffsetFs','偏移 FS',{min:-1,max:1});
    control('Inputs','DelayNs','扫频校准延时 ns',{min:-1e9,max:1e9});
  }
  form.elements.sync.checked = false;
  form.onsubmit = async event => {
    event.preventDefault();
    const delta = {Outputs:[{Channel:1},{Channel:2}],Inputs:[{Channel:1},{Channel:2}]};
    for (const take of read) take(delta);
    for (const side of ['Outputs','Inputs'])
      delta[side] = delta[side].filter(ch => Object.keys(ch).length > 1);
    delta.Sync = form.elements.sync.checked;
    const button = form.querySelector('[type=submit]');
    button.disabled = true;
    try {
      await apply(delta);
      dialog.close();
    } catch (e) { error.textContent = e.message; }
    finally { button.disabled = false; }
  };
  dialog.showModal();
}

export function pairFrame(data, index, hardware) {
  const raw = atob(data.ChannelsFsBase64[index]);
  if (raw.length !== data.SampleCount*8) throw new Error('双通道样本长度错误');
  const bytes = Uint8Array.from(raw, x => x.charCodeAt(0));
  const view = new DataView(bytes.buffer);
  const samples = Float64Array.from({length:data.SampleCount}, (_,i) => view.getFloat64(i*8,true)*32768);
  // 波形、频谱与表头必须来自同一条板端记录。
  const spectrum=data.Spectra?.[index];
  if (!spectrum?.Meters || !spectrum.SpectrumDbfsBase64) throw new Error('板端双路分析结果不完整');
    const binary=atob(spectrum.SpectrumDbfsBase64);
    if(binary.length!==(data.SampleCount/2+1)*8) throw new Error('板端频谱长度错误');
    const buf=new DataView(Uint8Array.from(binary,x=>x.charCodeAt(0)).buffer);
    const spectrumDbfs=Float64Array.from({length:binary.length/8},(_,i)=>buf.getFloat64(8*i,true));
  return {hardware, samples, sampleRateHz:data.SampleRateHz, bandwidthHz:spectrum.BandwidthHz,
    meters:spectrum.Meters, peakHz:spectrum.PeakHz, peakDbfs:spectrum.PeakDbfs,
    precision:spectrum.Precision, spectrumBackend:spectrum.SpectrumBackend,
    comparison:spectrum.Comparison, skipped:data.SkippedSamples,
    actualFreqHz:data.Outputs[data.Inputs[index].Source-1].FrequencyHz, spectrumDbfs};
}
