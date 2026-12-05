/* ============================================================================
 * server.mjs — 零依赖本地静态网页服务 + 本机联调 RPC 反向代理
 *
 * 为什么不能直接双击打开 index.html？
 *   Chrome/Edge 的 WebHID API 仅在安全上下文 (https:// 或 http://127.0.0.1) 下开放，
 *   且要求响应头携带 Permissions-Policy: hid=(self)。
 *   - 实板 USB 模式下：本服务只负责把 web/dist/ 里的 HTML/CSS/JS 送给浏览器，所有实时波形
 *     由浏览器直接通过 WebHID 经 USB 线与 BX71 通信，不经过 Node.js；
 *   - 无板联调模式下：/api/rpc 接口把浏览器请求封装成 [4字节小端长度 + "op\njson"] 转发给
 *     本机 bx71_daemon --tcp 17171，实现同一套网页界面无缝切换真机/仿真。
 * ============================================================================ */
import http from 'node:http';
import net from 'node:net';
import { readFile } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import path from 'node:path';

// 复用 ADS1115_TestProject/web/server.mjs 的极简静态服务架构：
//   - 真实板卡模式下：仅提供网页文件 + Permissions-Policy: hid=(self)，浏览器通过 WebHID 直连 BX71 USB。
//   - 开发机联调模式下：额外提供 /api/rpc 转发到本机 bx71_daemon --tcp 17171，脱离板卡即可实测真实 C++ 算法与 DDS 模型。
const root = path.resolve(fileURLToPath(new URL('./dist/', import.meta.url)));
const port = Number(process.env.PORT || 8765);
const daemonPort = Number(process.env.BX71_DAEMON_PORT || 17171);
const types = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.json': 'application/json; charset=utf-8'
};

function callLocalDaemon(op, payloadJson, signal) {
  return new Promise((resolve, reject) => {
    const sock = net.createConnection({ host: '127.0.0.1', port: daemonPort });
    const raw = Buffer.from(`${op}\n${payloadJson}`, 'utf-8');
    const hdr = Buffer.alloc(4);
    hdr.writeUInt32LE(raw.length, 0);
    let chunks = [];
    let expected = null;
    let total = 0;
    let settled = false;

    function finish(error, result) {
      if (settled) return;
      settled = true;
      clearTimeout(deadline);
      signal.removeEventListener('abort', abort);
      sock.destroy();
      if (error) reject(error);
      else resolve(result);
    }
    const abort = () => finish(new Error('Browser RPC request closed'));
    const limit = ['rf_begin', 'rf_poll', 'rf_cancel'].includes(op) ? 7500 : 30000;
    const deadline = setTimeout(() => finish(new Error('Daemon RPC deadline elapsed')), limit);
    signal.addEventListener('abort', abort, { once: true });
    if (signal.aborted) abort();

    sock.on('connect', () => sock.write(Buffer.concat([hdr, raw])));
    sock.on('data', buf => {
      chunks.push(buf);
      total += buf.length;
      if (expected === null && total >= 4) {
        const merged = Buffer.concat(chunks);
        expected = merged.readUInt32LE(0);
        chunks = [merged.subarray(4)];
        total = chunks[0].length;
      }
      if (expected !== null && total >= expected) {
        finish(null, Buffer.concat(chunks).subarray(0, expected).toString('utf-8'));
      }
    });
    sock.on('error', err => finish(err));
    sock.on('close', () => finish(new Error('Daemon closed before the complete RPC reply')));
  });
}

const server = http.createServer(async (req, res) => {
  try {
    const url = new URL(req.url, 'http://localhost');
    if (req.method === 'POST' && url.pathname === '/api/rpc') {
      const op = url.searchParams.get('op') || '';
      const bodyChunks = [];
      for await (const c of req) bodyChunks.push(c);
      const body = Buffer.concat(bodyChunks).toString('utf-8') || '{}';
      const client = new AbortController();
      res.once('close', () => client.abort());
      try {
        const reply = await callLocalDaemon(op, body, client.signal);
        if (reply.startsWith('!BX71ERROR')) {
          res.writeHead(400, { 'Content-Type': 'application/json; charset=utf-8' })
            .end(JSON.stringify({ error: reply.slice(11).trim() }));
        } else {
          res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8', 'Cache-Control': 'no-store' })
            .end(reply);
        }
      } catch (err) {
        if (res.destroyed) return;
        res.writeHead(502, { 'Content-Type': 'application/json; charset=utf-8' })
          .end(JSON.stringify({ error: `未连接到本机 bx71_daemon (127.0.0.1:${daemonPort}): ${err.message}` }));
      }
      return;
    }

    const pathname = decodeURIComponent(url.pathname);
    const file = path.resolve(root, '.' + (pathname === '/' ? '/index.html' : pathname));
    if (!file.startsWith(root + path.sep) && file !== path.join(root, 'index.html')) {
      res.writeHead(403).end('Forbidden');
      return;
    }
    const content = await readFile(file);
    res.writeHead(200, {
      'Content-Type': types[path.extname(file)] || 'application/octet-stream',
      'Cache-Control': 'no-store',
      'X-Content-Type-Options': 'nosniff',
      'Content-Security-Policy': "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'self'",
      'Permissions-Policy': 'hid=(self)'
    }).end(content);
  } catch {
    res.writeHead(404).end('Not found');
  }
});

server.on('error', error => {
  console.error(error.code === 'EADDRINUSE' ? `端口 ${port} 已被占用，请改用 PORT 环境变量或关闭旧进程。` : error.message);
  process.exitCode = 1;
});

server.listen(port, '127.0.0.1', () => {
  console.log(`BX71 WebHID 上位机: http://127.0.0.1:${port}`);
  console.log(`  - 实板模式: 点击「连接 USB (WebHID)」直连 BX71 512B Custom HID`);
  console.log(`  - 本机联调: 另开终端运行 bx71_daemon --mode sim --tcp ${daemonPort}，网页点「连接本机引擎」`);
});
