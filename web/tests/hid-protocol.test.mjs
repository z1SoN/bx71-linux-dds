import test from 'node:test';
import assert from 'node:assert/strict';
import {
  HID,
  controlReport,
  commandReport,
  parseHidReport,
  WaveFrameAssembler,
  SweepJsonAssembler
} from '../dist/hid-protocol.js';

test('512B control & command envelope matches ADS1115 token/version conventions', () => {
  const token = 0x12345678;
  const start = controlReport(HID.start, token);
  assert.equal(start.byteLength, 512);
  assert.equal(start[0], HID.start);
  assert.equal(start[1], 1);
  assert.equal(new DataView(start.buffer).getUint32(508, true), token);

  const cmd = commandReport('DDS,7,SINE,1000000,0.8,50000000,0\n', token);
  assert.equal(cmd[0], HID.command);
  const len = new DataView(cmd.buffer).getUint16(2, true);
  assert.equal(new TextDecoder().decode(cmd.subarray(4, 4 + len)), 'DDS,7,SINE,1000000,0.8,50000000,0\n');
});

test('2048-sample 1 MHz waveform reassembles across 9 x 512B HID WAVE_CHUNK packets', () => {
  const token = 99;
  const total = 2048;
  const chunks = Math.ceil(total / HID.waveSamplesPerChunk);
  assert.equal(chunks, 9);

  const expected = new Int16Array(total);
  for (let i = 0; i < total; i++) expected[i] = Math.round(Math.sin(2 * Math.PI * i / 50) * 26214);

  const asm = new WaveFrameAssembler();
  let frame = null;
  for (let c = 0; c < chunks; c++) {
    const off = c * HID.waveSamplesPerChunk;
    const n = Math.min(HID.waveSamplesPerChunk, total - off);
    const rep = new Uint8Array(HID.size);
    const v = new DataView(rep.buffer);
    rep[0] = HID.waveChunk;
    rep[1] = 1;
    rep[2] = 0; // SINE
    rep[3] = 1; // HW flag
    v.setUint32(4, 101, true);
    v.setUint16(8, c, true);
    v.setUint16(10, chunks, true);
    v.setUint16(12, total, true);
    v.setUint16(14, n, true);
    v.setUint32(16, 50000000, true);
    v.setUint32(20, 85899346, true);
    v.setFloat32(24, 1000000.0, true);
    for (let i = 0; i < n; i++) v.setInt16(28 + i * 2, expected[off + i], true);
    v.setUint32(508, token, true);

    const parsed = parseHidReport(rep);
    assert.equal(parsed.kind, 'wave_chunk');
    assert.equal(parsed.token, token);
    frame = asm.push(parsed.chunk);
  }
  assert.ok(frame);
  assert.equal(frame.sampleRateHz, 50000000);
  assert.equal(frame.samples.length, 2048);
  assert.deepEqual(Array.from(frame.samples), Array.from(expected));
});

test('Sweep JSON reassembles across multiple 512B SWEEP_CHUNK packets', () => {
  const token = 777;
  const obj = { SampleRate: 48000, Ch1DelaySamples: 0, Ch2DelaySamples: 12, Data: 'x'.repeat(1200) };
  const raw = new TextEncoder().encode(JSON.stringify(obj));
  const chunks = Math.ceil(raw.length / HID.sweepBytesPerChunk);
  const asm = new SweepJsonAssembler();
  let result = null;
  for (let c = 0; c < chunks; c++) {
    const off = c * HID.sweepBytesPerChunk;
    const slice = raw.subarray(off, Math.min(raw.length, off + HID.sweepBytesPerChunk));
    const rep = new Uint8Array(HID.size);
    const v = new DataView(rep.buffer);
    rep[0] = HID.sweepChunk;
    rep[1] = 1;
    v.setUint16(2, slice.length, true);
    v.setUint32(4, 5, true);
    v.setUint16(8, c, true);
    v.setUint16(10, chunks, true);
    v.setUint32(12, raw.length, true);
    rep.set(slice, 16);
    v.setUint32(508, token, true);
    const parsed = parseHidReport(rep);
    result = asm.push(parsed.chunk);
  }
  assert.ok(result);
  assert.equal(result.reqId, 5);
  assert.equal(result.data.Ch2DelaySamples, 12);
  assert.equal(result.data.Data.length, 1200);
});
