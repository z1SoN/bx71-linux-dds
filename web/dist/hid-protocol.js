/* ============================================================================
 * hid-protocol.js
 * 复用 ADS1115_TestProject/web/dist/hid-protocol.js 的显式小端二进制信封思想，
 * 升级为 USB 2.0 High-Speed 512 字节长报告，支持 双路同步记录与扫频结果回传。
 *
 * 物理布局（全部小端排列，无 Report ID，浏览器固定调用 sendReport(0, bytes)）：
 *   [0]        uint8   消息类型：
 *                        0x10 START / 0x11 STOP / 0x12 KEEPALIVE
 *                        0x03 COMMAND (Host -> Board) / 0x02 ACK (Board -> Host)
 *                        0x05 SWEEP_CHUNK (492 字节 UTF-8 测量结果分片/包)
 *                        0x06 RF_PAGE (应答 ID、快照 ID、绝对偏移和最多 492 字节)
 *   [1]        uint8   信封版本 = 1
 *   [2..507]   bytes   按消息类型定义的载荷
 *   [508..511] uint32  会话隔离编号 token（重连后屏蔽旧连接在途迟到包）
 * ============================================================================ */

export const HID = Object.freeze({
  size: 512,
  version: 1,
  ack: 0x02,
  command: 0x03,
  sweepChunk: 0x05,
  rfPage: 0x06,
  start: 0x10,
  stop: 0x11,
  keepalive: 0x12,
  textMax: 504,
  sweepBytesPerChunk: 492,
  tokenOffset: 508,
  vendorId: 0x1209,
  productId: 0x5751,
  usagePage: 0xff00,
  usage: 1
});

export function controlReport(type, token) {
  if (![HID.start, HID.stop, HID.keepalive].includes(type))
    throw new Error('无效 HID 控制指令类型');
  if (!Number.isInteger(token) || token < 1 || token > 0xffffffff)
    throw new Error('无效连接编号 token');
  const bytes = new Uint8Array(HID.size);
  bytes[0] = type;
  bytes[1] = HID.version;
  new DataView(bytes.buffer).setUint32(HID.tokenOffset, token, true);
  return bytes;
}

export function commandReport(text, token) {
  if (typeof text !== 'string' || !/^[\x20-\x7e]+\n$/.test(text))
    throw new Error('HID 命令必须是单行 ASCII 并以换行结束');
  const payload = new TextEncoder().encode(text);
  if (payload.length > HID.textMax)
    throw new Error(`命令长度 ${payload.length} 超过 512B HID 信封容量`);
  const bytes = controlReport(HID.start, token);
  bytes[0] = HID.command;
  new DataView(bytes.buffer).setUint16(2, payload.length, true);
  bytes.set(payload, 4);
  return bytes;
}

export function parseHidReport(data) {
  const view = data instanceof DataView ? data : new DataView(data.buffer, data.byteOffset, data.byteLength);
  if (view.byteLength !== HID.size || view.getUint8(1) !== HID.version)
    throw new Error(`HID 报告长度(${view.byteLength})或版本(${view.getUint8(1)})不匹配`);
  const type = view.getUint8(0);
  const token = view.getUint32(HID.tokenOffset, true);

  if (type === HID.ack) {
    const len = view.getUint16(2, true);
    if (!len || len > HID.textMax) throw new Error('HID ACK 长度异常');
    const text = new TextDecoder().decode(new Uint8Array(view.buffer, view.byteOffset + 4, len)).trim();
    const parts = text.split(',');
    return {
      kind: 'ack',
      token,
      ack: { raw: text, reqId: Number(parts[1] || 0), ok: parts[2] === 'OK', detail: parts.slice(3).join(',') }
    };
  }

  if (type === HID.sweepChunk) {
    const payloadLen = view.getUint16(2, true);
    const reqId = view.getUint32(4, true);
    const chunkIdx = view.getUint16(8, true);
    const chunkTotal = view.getUint16(10, true);
    const totalBytes = view.getUint32(12, true);
    if (payloadLen > HID.sweepBytesPerChunk || chunkIdx >= chunkTotal)
      throw new Error('SWEEP_CHUNK 分片越界');
    const slice = new Uint8Array(view.buffer, view.byteOffset + 16, payloadLen);
    return {
      kind: 'sweep_chunk',
      token,
      chunk: { reqId, chunkIdx, chunkTotal, totalBytes, bytes: new Uint8Array(slice) }
    };
  }

  if (type === HID.rfPage) {
    const length = view.getUint16(2, true);
    const reqId = view.getUint32(4, true);
    const snapshotId = view.getUint32(8, true);
    const offset = view.getUint32(12, true);
    if (!reqId || !snapshotId || !length || length > HID.sweepBytesPerChunk) throw new Error('RFREAD 报告字段无效');
    const bytes = new Uint8Array(view.buffer, view.byteOffset + 16, length).slice();
    return { kind: 'rf_page', token, page: { reqId, snapshotId, offset, bytes } };
  }

  throw new Error(`未知 HID 报告类型 0x${type.toString(16)}`);
}

/* 用固定步长与总长验证测量 JSON 分片。信封 v1 没有额外校验和字段。 */
export class SweepJsonAssembler {
  constructor() { this.pending = new Map(); }
  discard(reqId) { this.pending.delete(reqId); }
  push(chunk) {
    const offset = chunk.chunkIdx * HID.sweepBytesPerChunk;
    const chunkCount = Math.ceil(chunk.totalBytes / HID.sweepBytesPerChunk);
    const length = Math.min(HID.sweepBytesPerChunk, chunk.totalBytes - offset);
    if (chunkCount < 1 || chunkCount > 0xffff || chunk.chunkTotal !== chunkCount ||
        chunk.chunkIdx < 0 || chunk.chunkIdx >= chunkCount || chunk.bytes.length !== length) {
      throw new Error('SWEEP_CHUNK 总长、片数或片长不一致');
    }
    let entry = this.pending.get(chunk.reqId);
    if (!entry) {
      entry = { received: 0, seen: new Uint8Array(chunkCount), buffer: new Uint8Array(chunk.totalBytes) };
      this.pending.set(chunk.reqId, entry);
    } else if (entry.buffer.length !== chunk.totalBytes) {
      throw new Error('SWEEP_CHUNK 同一请求的总长已改变');
    }
    if (!entry.seen[chunk.chunkIdx]) {
      entry.seen[chunk.chunkIdx] = 1;
      entry.received++;
      entry.buffer.set(chunk.bytes, offset);
    }
    if (entry.received === chunk.chunkTotal) {
      this.pending.delete(chunk.reqId);
      return { reqId: chunk.reqId, data: JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(entry.buffer)) };
    }
    return null;
  }
}
