import { HID } from './hid-protocol.js';

const SNAPSHOT_MAX_BYTES = 2 * 1024 * 1024;

export class HidReplyTimeout extends Error {}

export function parseSnapshotAck(ack) {
  const fields = /^BYTES=(\d+)(?:,STATE=(running|done|cancelled|error))?$/.exec(ack.detail);
  const length = Number(fields?.[1]);
  if (!Number.isSafeInteger(length) || length < 1 || length > SNAPSHOT_MAX_BYTES) throw new Error('板端返回了无效的结果快照长度。');
  return { id: ack.reqId, length, state: fields[2] };
}

export async function readRfSnapshot(snapshot, requestPage, transfer, signal, now = () => performance.now()) {
  const bytes = new Uint8Array(snapshot.length);
  const packetSize = HID.sweepBytesPerChunk;
  const totalDeadline = now() + 20_000;
  if (snapshot.state === 'done' || snapshot.length > 4 * packetSize) transfer?.({ ...snapshot, received: 0 });
  for (let offset = 0; offset < bytes.length; offset += packetSize) {
    const pageDeadline = Math.min(now() + 2400, totalDeadline);
    const length = Math.min(packetSize, bytes.length - offset);
    let page;
    for (let attempt = 0; attempt < 3; attempt++) {
      signal?.throwIfAborted();
      const remaining = Math.floor(pageDeadline - now());
      if (remaining <= 0) break;
      try {
        const response = await requestPage(snapshot.id, offset, Math.min(remaining, 800));
        if (now() <= pageDeadline) page = response;
        break;
      } catch (error) {
        if (!(error instanceof HidReplyTimeout)) throw error;
      }
    }
    signal?.throwIfAborted();
    if (!page) throw new Error(`板端结果分页超时（${offset} / ${snapshot.length} B）。`);
    if (page.snapshotId !== snapshot.id || page.offset !== offset || page.bytes.length !== length) {
      throw new Error(`板端返回了不一致的结果页（偏移 ${offset} B）。`);
    }
    bytes.set(page.bytes, offset);
    if (snapshot.state === 'done' || snapshot.length > 4 * packetSize) transfer?.({ ...snapshot, received: offset + length });
  }
  let result;
  try {
    result = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes));
  } catch {
    throw new Error('板端结果快照无法解码。');
  }
  if (!result || typeof result !== 'object' || (snapshot.state && result.State !== snapshot.state)) {
    throw new Error('板端返回了不一致的测量快照状态。');
  }
  return result;
}
