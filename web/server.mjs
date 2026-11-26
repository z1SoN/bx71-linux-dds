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

function callLocalDaemon(op, payloadJson) {
  return new Promise((resolve, reject) => {
    const sock = net.createConnection({ host: '127.0.0.1', port: daemonPort });
    const raw = Buffer.from(`${op}\n${payloadJson}`, 'utf-8');
    const hdr = Buffer.alloc(4);
    hdr.writeUInt32LE(raw.length, 0);
    let chunks = [];
    let expected = null;
    let total = 0;

    sock.setTimeout(30000);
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
        sock.end();
        resolve(Buffer.concat(chunks).subarray(0, expected).toString('utf-8'));
      }
    });
    sock.on('timeout', () => { sock.destroy(); reject(new Error('Daemon RPC timeout')); });
    sock.on('error', err => reject(err));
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
      try {
        const reply = await callLocalDaemon(op, body);
        if (reply.startsWith('!BX71ERROR')) {
          res.writeHead(400, { 'Content-Type': 'application/json; charset=utf-8' })
            .end(JSON.stringify({ error: reply.slice(11).trim() }));
        } else {
          res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8', 'Cache-Control': 'no-store' })
            .end(reply);
        }
      } catch (err) {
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
