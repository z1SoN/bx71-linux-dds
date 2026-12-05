import test from 'node:test';
import assert from 'node:assert/strict';
import { HID, parseHidReport } from '../dist/hid-protocol.js';
import { HidConnection } from '../dist/hid-transport.js';
import { HidReplyTimeout, parseSnapshotAck, readRfSnapshot } from '../dist/rf-transfer.js';

function pageReport(reqId, snapshotId, offset, bytes, token) {
  const report = new Uint8Array(HID.size);
  const view = new DataView(report.buffer);
  report[0] = HID.rfPage;
  report[1] = HID.version;
  view.setUint16(2, bytes.length, true);
  view.setUint32(4, reqId, true);
  view.setUint32(8, snapshotId, true);
  view.setUint32(12, offset, true);
  report.set(bytes, 16);
  view.setUint32(HID.tokenOffset, token, true);
  return view;
}

test('native inputreport transport scopes RF pages to the connection token', async () => {
  const device = Object.assign(new EventTarget(), { opened: true, sendReport() {}, close() { this.opened = false; } });
  const hid = new EventTarget();
  const accepted = [];
  const disconnected = [];
  const transport = new HidConnection(device, hid, {
    onRfPage: page => accepted.push(page), onDisconnect: error => disconnected.push(error.message)
  }, 17);
  await transport.start();
  const input = (token, reqId) => device.dispatchEvent(Object.assign(new Event('inputreport'), {
    device, reportId: 0, data: pageReport(reqId, 12, 492, [1, 2], token)
  }));
  input(16, 19);
  input(17, 20);
  assert.deepEqual(accepted, [{ reqId: 20, snapshotId: 12, offset: 492, bytes: Uint8Array.of(1, 2) }]);
  hid.dispatchEvent(Object.assign(new Event('disconnect'), { device }));
  input(17, 21);
  await assert.rejects(transport.sendCommand('RFREAD,21,12,492\n'), /连接已结束/);
  assert.equal(accepted.length, 1);
  assert.equal(disconnected.length, 1);
  await transport.close();
});

test('snapshot reader retries only a missing page at the same absolute offset', async () => {
  const sample = { State: 'done', Result: { note: '板端分片'.repeat(100) } };
  const bytes = new TextEncoder().encode(JSON.stringify(sample));
  const snapshot = parseSnapshotAck({ reqId: 40, detail: `BYTES=${bytes.length},STATE=done` });
  const attempted = [];
  const updates = [];
  let now = 0, failed = false;
  const result = await readRfSnapshot(snapshot, async (snapshotId, offset, timeoutMs) => {
    attempted.push([snapshotId, offset, timeoutMs]);
    if (offset === 492 && !failed) {
      failed = true;
      now += timeoutMs;
      throw new HidReplyTimeout('dropped');
    }
    return { snapshotId, offset, bytes: bytes.slice(offset, offset + 492) };
  }, progress => updates.push(progress.received), undefined, () => now);
  assert.deepEqual(result, sample);
  assert.deepEqual(attempted.map(row => row[1]).slice(0, 4), [0, 492, 492, 984]);
  assert.equal(updates[0], 0);
  assert.equal(updates.at(-1), bytes.length);
  assert.ok(attempted.every(row => row[0] === 40 && row[2] <= 800));
});

test('page retries have an absolute bound and reject wrong snapshot and lost connection', async () => {
  const snapshot = parseSnapshotAck({ reqId: 40, detail: 'BYTES=7' });
  let now = 0;
  let requests = 0;
  await assert.rejects(readRfSnapshot(snapshot, async (id, offset, timeoutMs) => {
    requests++;
    now += timeoutMs;
    throw new HidReplyTimeout('dropped');
  }, undefined, undefined, () => now), /分页超时/);
  assert.equal(requests, 3);
  assert.equal(now, 2400);
  await assert.rejects(readRfSnapshot(snapshot, async () => ({ snapshotId: 41, offset: 0, bytes: new Uint8Array(7) })), /不一致/);
  const abort = new AbortController();
  await assert.rejects(readRfSnapshot(snapshot, async () => {
    abort.abort(new Error('USB 拔出'));
    throw new HidReplyTimeout('dropped');
  }, undefined, abort.signal), /USB 拔出/);
});

test('RF page rejects malformed header and invalid snapshot lengths', () => {
  const report = pageReport(2, 0, 0, [1], 9);
  assert.throws(() => parseHidReport(report), /报告字段无效/);
  assert.throws(() => parseSnapshotAck({ reqId: 40, detail: 'BYTES=0' }), /快照长度/);
  assert.throws(() => parseSnapshotAck({ reqId: 40, detail: 'BYTES=4294967295' }), /快照长度/);
});

test('Unknown frame types are rejected instead of producing a waveform', () => {
  const data=pageReport(2,1,0,[1],9);
  const view=data instanceof DataView ? data : new DataView(data.buffer);
  view.setUint8(0,4);
  assert.throws(()=>parseHidReport(view),/未知 HID/);
});
