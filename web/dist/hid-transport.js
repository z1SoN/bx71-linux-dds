import {
  HID,
  controlReport,
  commandReport,
  parseHidReport,
  SweepJsonAssembler
} from './hid-protocol.js';

async function finishWithin(task, timeout) {
  let timer;
  try {
    return await Promise.race([
      task.then(() => true, () => false),
      new Promise(resolve => { timer = setTimeout(() => resolve(false), timeout); })
    ]);
  } finally {
    clearTimeout(timer);
  }
}

/* ============================================================================
 * hid-transport.js — 浏览器 WebHID 传输会话层（初学者导读）
 *
 * 复用 ADS1115_TestProject 的工业级 USB 会话防护模式，解决 4 个常见 USB 踩坑：
 *   1. Promise 串行写队列 (this.writes)：浏览器不允许同时并发两次 sendReport()，
 *      把心跳包和用户点击命令排成单队列顺序发送，绝不互相撞车；
 *   2. 先挂 inputreport 监听再发 START：确保板卡回传的第 1 包 ACK 不会被漏掉；
 *   3. 每 1 秒发 KEEPALIVE 心跳 + 断开先发 STOP：防止网页异常关闭后板卡一直空发数据；
 *   4. 32 位随机 token：每次重连生成新编号，直接丢弃上一次连接遗留在 USB 缓冲里的旧包。
 * ============================================================================ */
export class HidConnection {
  constructor(device, hid, { onSweepResult, onRfPage, expectsSweepResult, onAck, onInvalid, onDisconnect }, token) {
    this.device = device;
    this.hid = hid;
    this.callbacks = { onSweepResult, onRfPage, expectsSweepResult, onAck, onInvalid, onDisconnect };
    this.token = token || (crypto.getRandomValues(new Uint32Array(1))[0] || 1);
    this.writes = Promise.resolve();
    this.active = false;
    this.timer = null;
    this.closeTask = null;
    this.sweepAsm = new SweepJsonAssembler();

    this.onInput = event => {
      if (!this.active || event.device !== this.device) return;
      try {
        if (event.reportId !== 0) throw new Error('本接口不使用 Report ID');
        const msg = parseHidReport(event.data);
        if (msg.token !== this.token) return;
        if (msg.kind === 'ack') {
          this.callbacks.onAck?.(msg.ack);
        } else if (msg.kind === 'sweep_chunk') {
          if (this.callbacks.expectsSweepResult?.(msg.chunk.reqId) === false) return;
          const sweep = this.sweepAsm.push(msg.chunk);
          if (sweep) this.callbacks.onSweepResult?.(sweep);
        } else if (msg.kind === 'rf_page') {
          this.callbacks.onRfPage?.(msg.page);
        }
      } catch (err) {
        this.callbacks.onInvalid?.(err);
      }
    };
    this.onUnplug = event => {
      if (event.device === this.device) this.failed(new Error('USB 设备已拔出'));
    };
  }

  async start() {
    if (this.active || this.closeTask) throw new Error('HID 连接不能重复启动');
    this.active = true;
    this.device.addEventListener('inputreport', this.onInput);
    this.hid.addEventListener('disconnect', this.onUnplug);
    if (!await finishWithin(this.write(controlReport(HID.start, this.token)), 7000)) throw new Error('USB 启动报告超时或发送失败。');
    if (!this.active) throw new Error('HID 设备在启动时断开');
    this.timer = setInterval(() => {
      this.write(controlReport(HID.keepalive, this.token)).catch(err => this.failed(err));
    }, 1000);
  }

  write(bytes) {
    if (!this.active) return Promise.reject(new Error('HID 连接已结束'));
    const task = this.writes.then(() => {
      if (!this.active) throw new Error('HID 连接已结束');
      return this.device.sendReport(0, bytes);
    });
    this.writes = task.catch(() => {});
    return task;
  }

  sendCommand(text) {
    return this.write(commandReport(text, this.token));
  }

  forgetSweepResult(reqId) {
    this.sweepAsm.discard(reqId);
  }

  failed(error) {
    if (!this.active) return;
    clearInterval(this.timer);
    this.active = false;
    this.callbacks.onDisconnect?.(error);
  }

  close() {
    if (this.closeTask) return this.closeTask;
    this.active = false;
    clearInterval(this.timer);
    this.device.removeEventListener('inputreport', this.onInput);
    this.hid.removeEventListener('disconnect', this.onUnplug);
    this.closeTask = (async () => {
      const drained = await finishWithin(this.writes, 1000);
      if (this.device.opened) {
        if (drained) await finishWithin(Promise.resolve().then(() => this.device.sendReport(0, controlReport(HID.stop, this.token))), 1000);
        await finishWithin(Promise.resolve().then(() => this.device.close()), 1000);
      }
    })();
    return this.closeTask;
  }
}
