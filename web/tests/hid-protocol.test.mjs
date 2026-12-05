import test from 'node:test';
import assert from 'node:assert/strict';
import {
  HID,
  controlReport,
  commandReport,
  parseHidReport,
  SweepJsonAssembler
} from '../dist/hid-protocol.js';
import { rfHidCommand } from '../dist/rf-panel.js';

test('512B control & command envelope matches BX71 token/version conventions', () => {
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

test('RF request carries Hz, point count and digital route in the current HID envelope', () => {
  const request = { Mode: 'transfer', StartHz: 1_000_000, StopHz: 25_000_000, Points: 81, Dut: 'delay8', Routing:{Matrix:false,Output:1,Reference:1,Response:2} };
  const token = 0x5aa5;
  const report = commandReport(rfHidCommand(17, request), token);
  const data = new DataView(report.buffer);
  assert.equal(report.byteLength, HID.size);
  assert.equal(report[0], HID.command);
  assert.equal(data.getUint32(HID.tokenOffset, true), token);
  assert.equal(new TextDecoder().decode(report.subarray(4, 4 + data.getUint16(2, true))),
    'RF,17,transfer,1000000,25000000,81,delay8,H1,7,0,1,1,2\n');
});

test('Transfer HID request keeps fractional Hz and optional estimator settings', () => {
  const request = { Mode: 'transfer', StartHz: 0.1, StopHz: 25_000_000, Points: 201, Dut: 'direct', Estimator: 'H2', WelchFrames: 1, Routing:{Matrix:false,Output:2,Reference:2,Response:1} };
  assert.equal(rfHidCommand(44, request), 'RF,44,transfer,0.1,25000000,201,direct,H2,1,0,2,2,1\n');
});

test('Routed steps require explicit profile and routing', () => {
  const step = {Mode:'stepped',StartHz:1e6,StopHz:2e6,Points:7,Dut:'matrix',
    Routing:{Matrix:true,Output:1,Reference:0,Response:0}};
  const prefix = 'RF,3,stepped,1000000,2000000,7,matrix,H1,7,1,1,0,0';
  assert.throws(()=>rfHidCommand(3,step), /步进/);
  assert.throws(()=>rfHidCommand(3,{...step,Routing:null}), /路由/);
  for (const StepProfile of ['fast','flat','average','harmonics'])
    assert.equal(rfHidCommand(3,{...step,StepProfile}),prefix+','+StepProfile+'\n');
});

test('Discarding an expired RF result preserves assembly for a different request', () => {
  const bytes = new TextEncoder().encode(JSON.stringify({ Mode: 'transfer', Data: 'x'.repeat(600) }));
  const asm = new SweepJsonAssembler();
  const chunk = (reqId, index) => ({
    reqId, chunkIdx: index, chunkTotal: 2, totalBytes: bytes.length,
    bytes: bytes.subarray(index * HID.sweepBytesPerChunk, (index + 1) * HID.sweepBytesPerChunk)
  });
  assert.equal(asm.push(chunk(17, 0)), null);
  assert.equal(asm.push(chunk(18, 0)), null);
  asm.discard(17);
  assert.equal(asm.push(chunk(17, 1)), null);
  assert.equal(asm.push(chunk(18, 1))?.data.Mode, 'transfer');
});

test('RF assembler checks the lengths across all fragments and rejects malformed UTF-8', () => {
  const asm = new SweepJsonAssembler();
  const first = { reqId: 20, chunkIdx: 0, chunkTotal: 2, totalBytes: 495, bytes: new Uint8Array(492) };
  assert.throws(() => asm.push({ ...first, totalBytes: 0xffffffff }), /总长、片数或片长不一致/);
  assert.throws(() => asm.push({ ...first, bytes: new Uint8Array(3) }), /总长、片数或片长不一致/);
  assert.equal(asm.push(first), null);
  assert.throws(() => asm.push({ ...first, chunkIdx: 1, totalBytes: 496, bytes: new Uint8Array(4) }), /总长已改变/);

  const malformed = Uint8Array.of(0x22, 0xff, 0x22); // Quoted invalid UTF-8 could otherwise decode as valid JSON.
  assert.throws(() => asm.push({ reqId: 21, chunkIdx: 0, chunkTotal: 1, totalBytes: malformed.length, bytes: malformed }), TypeError);
});
