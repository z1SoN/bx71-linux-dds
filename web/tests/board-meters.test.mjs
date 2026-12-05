import assert from 'node:assert/strict';
import test from 'node:test';
import { pairFrame } from '../dist/duplex.js';
import { meterValues } from '../dist/monitor.js';

function record(peakHz, peakDbfs) {
  const pack = a => Buffer.from(Float64Array.from(a).buffer).toString('base64');
  return {
    SampleCount:4, SampleRateHz:48000, Inputs:[{Source:1}], Outputs:[{FrequencyHz:10000}],
    ChannelsFsBase64:[pack([0,0,0,0])],
    Spectra:[{SpectrumDbfsBase64:pack([-90,-3,-80]), PeakHz:peakHz, PeakDbfs:peakDbfs,
      Meters:{RmsFs:.51, PeakToPeakFs:1, AcRmsFs:2**-31, CrestDb:3, DcFs:.5, MaxFs:1, MinFs:0, PeakFs:1}}]
  };
}

test('A refined marker and tiny AC reading survive transport independently of the display samples', () => {
  const frame=pairFrame(record(10000.123,-2.87),0,true);
  assert.deepEqual(meterValues(frame),[.51,1,10000.123,-2.87,2**-31,3,.5,1,0,1]);
});

test('Rejected peaks stay empty and missing board readings stop the frame', () => {
  const frame=pairFrame(record(null,null),0,true);
  assert.deepEqual(meterValues(frame).slice(2,4),[null,null]);
  delete frame.meters;
  assert.throws(()=>meterValues(frame), /仪表/);
  const incomplete=record(1000,-6);
  delete incomplete.Spectra[0].SpectrumDbfsBase64;
  assert.throws(()=>pairFrame(incomplete,0,true), /不完整/);
});
