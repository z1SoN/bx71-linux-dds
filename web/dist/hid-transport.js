import {
  HID,
  controlReport,
  commandReport,
  parseHidReport,
  WaveFrameAssembler,
  SweepJsonAssembler
} from './hid-protocol.js';

/* 直接复用 ADS1115_TestProject/web/dist/hid-transport.js 的 WebHID 传输层架构：
 *   - Promise 链串行写，确保心跳与用户命令不并发踩缓冲；
 *   - 先挂 inputreport 监听再发 START，防止首帧丢失；
 *   - 每 1 s 发 KEEPALIVE，断开先发 STOP，token 过滤迟到旧报告；
 *   - 内置 WaveFrameAssembler / SweepJsonAssembler 自动重组 512B 多包分片。
 */
export class HidConnection {
  constructor(device, hid, { onWaveFrame, onSweepResult, onAck, onInvalid, onDisconnect }, token) {
    this.device = device;
    this.hid = hid;
    this.callbacks = { onWaveFrame, onSweepResult, onAck, onInvalid, onDisconnect };
    this.token = token || (crypto.getRandomValues(new Uint32Array(1))[0] || 1);
    this.writes = Promise.resolve();
    this.active = false;
    this.timer = null;
    this.closeTask = null;
    this.waveAsm = new WaveFrameAssembler();
    this.sweepAsm = new SweepJsonAssembler();

    this.onInput = event => {
      if (!this.active || event.device !== this.device) return;
      try {
        if (event.reportId !== 0) throw new Error('本接口不使用 Report ID');
        const msg = parseHidReport(event.data);
        if (msg.token !== this.token) return;
        if (msg.kind === 'ack') {
          this.callbacks.onAck?.(msg.ack);
        } else if (msg.kind === 'wave_chunk') {
          const frame = this.waveAsm.push(msg.chunk);
          if (frame) this.callbacks.onWaveFrame?.(frame);
        } else if (msg.kind === 'sweep_chunk') {
          const sweep = this.sweepAsm.push(msg.chunk);
          if (sweep) this.callbacks.onSweepResult?.(sweep);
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
    await this.write(controlReport(HID.start, this.token));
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
      await this.writes;
      if (this.device.opened) {
        try { await this.device.sendReport(0, controlReport(HID.stop, this.token)); } catch {}
        try { await this.device.close(); } catch {}
      }
    })();
    return this.closeTask;
  }
}
