import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdir, mkdtemp, realpath, rm, writeFile } from 'node:fs/promises';
import path from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../../', import.meta.url));
const output = path.resolve(root, 'build', 'bench-web-qa');
const webPort = Number(process.env.BX71_TEST_WEB_PORT || 18865);
const daemonPort = Number(process.env.BX71_TEST_DAEMON_PORT || 18171);
const debugPort = Number(process.env.BX71_TEST_CDP_PORT || 19336);
const origin = `http://127.0.0.1:${webPort}`;
const debug = `http://127.0.0.1:${debugPort}`;
const windows = process.platform === 'win32';
const browserPath = process.env.BX71_BROWSER || (windows ? 'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe' : 'chromium');
const daemonPath = process.env.BX71_DAEMON || path.join(root, 'build', 'linux-stack-host', `bx71_daemon${windows ? '.exe' : ''}`);
const layoutOnly = process.env.BX71_BENCH_LAYOUT_ONLY === '1';
const requireProgress = process.env.BX71_REQUIRE_PROGRESS === '1';
await mkdir(output, { recursive: true });
const temp = await realpath(output);
const profile = await mkdtemp(path.join(temp, 'bx71-bench-browser-'));

const children = [];
function start(file, args, env = process.env) {
  const proc = spawn(file, args, { env, cwd: root, windowsHide: true, stdio: 'ignore' });
  proc.on('error', error => console.error(error.message));
  children.push(proc);
  return proc;
}

async function until(check, description) {
  const deadline = Date.now() + 25_000;
  let lastError;
  while (Date.now() < deadline) {
    try {
      const value = await check();
      if (value) return value;
    } catch (error) { lastError = error; }
    await sleep(120);
  }
  throw new Error(`Timed out waiting for ${description}${lastError ? `: ${lastError.message}` : ''}`);
}

let ws;
try {
  const daemon = layoutOnly ? null : start(daemonPath, ['--mode', 'sim', '--tcp', String(daemonPort)]);
  start(process.execPath, ['web/server.mjs'], { ...process.env, PORT: String(webPort), BX71_DAEMON_PORT: String(daemonPort) });
  const edge = start(browserPath, [
    '--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check', '--disable-extensions',
    ...(windows ? ['--disable-features=RendererAppContainer'] : []),
    `--remote-debugging-port=${debugPort}`, `--user-data-dir=${profile}`, 'about:blank'
  ]);

  const api = async (op, data = {}) => {
    const reply = await fetch(`${origin}/api/rpc?op=${op}`, { method: 'POST', body: JSON.stringify(data) });
    const body = await reply.json();
    if (!reply.ok) throw new Error(body.error);
    return body;
  };
  if (!layoutOnly) {
    const caps = await until(() => api('capabilities'), 'SIM daemon');
    assert.equal(caps.SimulatedHardware, true);
    assert.ok(caps.Operations.includes('rf_begin'), 'This smoke test requires the async RF daemon');
    assert.equal((await api('dds_status')).Enabled, false);
  } else await until(async () => (await fetch(origin)).ok, 'web server');

  const page = await until(async () => (await (await fetch(`${debug}/json/list`)).json()).find(item => item.type === 'page'), 'Chromium CDP');
  ws = new WebSocket(page.webSocketDebuggerUrl);
  await new Promise((resolve, reject) => {
    ws.addEventListener('open', resolve, { once: true });
    ws.addEventListener('error', reject, { once: true });
  });
  const pending = new Map();
  const pageErrors = [];
  const requests = [];
  let nextId = 1;
  ws.addEventListener('message', event => {
    const packet = JSON.parse(event.data);
    if (packet.method === 'Runtime.exceptionThrown') pageErrors.push(packet.params.exceptionDetails);
    if (packet.method === 'Network.requestWillBeSent') requests.push(packet.params.request.url);
    if (!packet.id) return;
    const waiter = pending.get(packet.id);
    if (!waiter) return;
    clearTimeout(waiter.timer);
    pending.delete(packet.id);
    if (packet.error) waiter.reject(new Error(packet.error.message));
    else waiter.resolve(packet.result);
  });
  function cdp(method, params = {}) {
    return new Promise((resolve, reject) => {
      const id = nextId++;
      const timer = setTimeout(() => {
        pending.delete(id);
        reject(new Error(`Timed out in CDP ${method}`));
      }, method === 'Page.navigate' ? 14_000 : 5000);
      pending.set(id, { resolve, reject, timer });
      ws.send(JSON.stringify({ id, method, params }));
    });
  }
  async function evaluate(expression) {
    const result = await cdp('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true });
    if (result.exceptionDetails) throw new Error(result.exceptionDetails.exception?.description || result.exceptionDetails.text);
    return result.result.value;
  }
  async function shot(name) {
    const { data } = await cdp('Page.captureScreenshot', { format: 'png' });
    await writeFile(path.join(output, `${name}.png`), Buffer.from(data, 'base64'));
  }
  async function viewport(width, height, mobile = false) {
    await cdp('Emulation.setDeviceMetricsOverride', { width, height, mobile, deviceScaleFactor: 1 });
    await sleep(100);
  }
  const element = selector => `document.querySelector(${JSON.stringify(selector)})`;
  const read = selector => evaluate(`${element(selector)}.textContent`);
  const click = selector => evaluate(`${element(selector)}.click()`);
  const set = (selector, value, event = 'input') => evaluate(`{
    const input = ${element(selector)};
    input.value = ${JSON.stringify(value)};
    input.dispatchEvent(new Event(${JSON.stringify(event)}, { bubbles: true }));
  }`);
  const waitFor = (expression, description) => until(() => evaluate(expression), description);
  async function run() {
    await click('#rfRun');
    await waitFor(`${element('#rfStatus')}.textContent.startsWith('测量完成')`, 'measurement result');
    assert.match(await read('#rfDatasets tbody tr:first-child'), /SIM/);
  }

  await cdp('Runtime.enable');
  await cdp('Network.enable');
  await cdp('Page.enable');
  await viewport(1440, 900);
  await cdp('Page.navigate', { url: origin });
  await waitFor("document.querySelectorAll('#rfResultList button').length === 2", 'Bench boot');
  assert.equal(await read('#rfEmpty'), '等待测量数据');
  assert.equal(await read('#toolbarGenerator'), 'GEN OFF');
  assert.equal(await evaluate(`${element('#rfStart')}.value`), '0.1');
  assert.match(await read('#rfMeasurementHint'), /3 分 9 秒/);
  assert.equal(await evaluate(`${element('#rfRun')}.disabled`), true);
  assert.equal(await evaluate("[...document.querySelectorAll('[data-mode]')].map(b => b.dataset.mode).join(',')"), 'monitor,meters,log,stepped,transfer');
  await shot('bench-desktop-idle');
  await viewport(390, 900, true);
  assert.equal(await evaluate('document.documentElement.scrollWidth <= window.innerWidth'), true);
  await shot('bench-mobile-idle');
  await viewport(1440, 900);

  if (!layoutOnly) {
    await click('#btnLocalRpc');
    await waitFor(`!${element('#rfRun')}.disabled`, 'local RPC available');
    assert.match(await read('#engineStatus'), /SIM/);
    await click('#modeMonitor');
    const duplex=await evaluate("!document.getElementById('duplexEdit').hidden");
    assert.equal(await evaluate(`${element('#ddsCapture')}.disabled`), !duplex);
    assert.equal(await evaluate(`${element('#ddsMonitor')}.disabled`), !duplex);
    if (duplex) {
      await click('#duplexEdit');
      await waitFor("document.getElementById('duplexDialog').open", "2x2 configuration");
      await evaluate("document.querySelector('[name=Outputs1Enabled]').value='true'; document.querySelector('[name=Outputs1FrequencyHz]').value=1562500;document.querySelector('[name=Inputs1Gain]').value=.75");
      // 单独提交 OUT2 的抖动，核对守护进程状态，避免另一通道被表单覆盖。
      await evaluate("document.querySelector('[name=Outputs1Dither]').value='true'");
      await evaluate("document.querySelector('[name=Outputs1OutputEnabled]').value='false'");
      await shot('bench-duplex');
      await click('#duplexDialog button[type=submit]');
      await waitFor("!document.getElementById('duplexDialog').open", "apply OUT2");
      const io=await api('io_status');
      assert.equal(io.Outputs[1].FrequencyHz,1562500);
      assert.equal(io.Outputs[1].Enabled,true);
      assert.equal(io.Outputs[1].OutputEnabled,false);
      assert.equal(io.Outputs[0].OutputEnabled,true);
      assert.equal(io.Inputs[1].Gain,.75);
      assert.equal(io.Outputs[0].Enabled,false);
      assert.deepEqual(io.Outputs.map(out => out.Dither),[false,true]);
      await click('#duplexEdit');
      await waitFor("document.getElementById('duplexDialog').open","reopen TPDF");
      assert.equal(await evaluate("document.querySelector('[name=Outputs1Dither]').value"),'true');
      await evaluate("document.querySelector('[name=Outputs1OutputEnabled]').value='true'");
      await evaluate("document.querySelector('[name=Outputs1Dither]').value='false'");
      await click('#duplexDialog button[type=submit]');
      await waitFor("!document.getElementById('duplexDialog').open","disable TPDF");
      assert.deepEqual((await api('io_status')).Outputs.map(out => out.Dither),[false,false]);
    }
    await click('#ddsForm button');
    await waitFor(`${element('#ddsStatus')}.textContent.includes('已应用')`, 'DDS configuration');
    assert.equal((await api('dds_status')).Enabled, false);
    assert.equal(requests.filter(url => /op=(dds|io)_capture/.test(url)).length, 0);
    await click('#generatorSwitch');
    await waitFor(`${element('#generatorSwitch')}.getAttribute('aria-checked') === 'true'`, 'DDS enable');
    assert.equal((await api('dds_status')).Enabled, true);
    assert.equal(requests.filter(url => /op=(dds|io)_capture/.test(url)).length, 0);
    await click('#ddsCapture');
    await waitFor(`${element('#reading-3-0')}.textContent !== '—'`, 'explicit DDS capture');
    if (duplex && (await api('capabilities')).Capabilities.PreciseSpectrum) {
      // 以真实回包校验显示，不能只看下拉选项。
      await waitFor(`${element('#monitorStatus')}.textContent.includes('CPU-FP64')`,'precision result');
      assert.deepEqual(await evaluate("Array.from(document.querySelectorAll('#spectrumPrecision option'), x=>x.value)"),
                       ['Precise','Preview','Compare']);
      await set('#spectrumPrecision','Compare','change');
      await set('#spectrumWindow','Rectangular','change');
      await click('#ddsCapture');
      await waitFor(`${element('#monitorStatus')}.textContent.includes('最大差')`,'same-frame comparison');
      await shot('bench-precision-compare');
      await set('#spectrumPrecision','Preview','change');
      await set('#spectrumWindow','Hann','change');
      await click('#ddsCapture');
      await waitFor(`${element('#monitorStatus')}.textContent.endsWith('CPU-FP32')`,'preview result');
      await set('#spectrumPrecision','Precise','change');
    }
    if(duplex)await set('#triggerLane','dual','change');
    await shot('bench-desktop-monitors');
    assert.equal(await evaluate("document.getElementById('ddsRate')===null"),true);
    await set('#monitorBandwidth','20000','change');
    await click('#ddsCapture');
    await waitFor(`${element('#spectrumBin')}.textContent.includes('39.0625')`,'20 kHz / 2048');
    assert.equal((await api('io_status')).SampleRateHz,80000);
    await set('#ddsFrequency','25000000','input');
    await click('#ddsForm button');
    await waitFor(`!${element('#ddsFields')}.disabled`,'25 MHz accepted');
    const endpoint=await api('io_status');
    assert.equal(endpoint.Outputs[0].FrequencyHz,25000000);
    assert.equal(endpoint.SampleRateHz,80000);
    await set('#ddsFrequency','1000000','input');
    await click('#ddsForm button');
    await waitFor(`!${element('#ddsFields')}.disabled`,'restore DDS');
    await set('#monitorBandwidth','0','change');
    await click('#ddsCapture');
    await waitFor(`!${element('#ddsCapture')}.disabled`,'restore full bandwidth');
    await click('#modeMeters');
    if (duplex) {
      const boardMeters = (await api('capabilities')).Capabilities.BoardMeters;
      if (boardMeters) {
        await set('#ddsFrequency','1000123','input');
        await set('#ddsSamples','4096','change');
        await click('#ddsForm button');
        await waitFor(`${element('#ddsStatus')}.textContent.includes('已应用') && !document.getElementById('ddsCapture').disabled`, 'off-bin tone');
      }
      await evaluate("document.getElementById('reading-0-1').textContent='pending'");
      await click('#ddsCapture');
      await waitFor("Number.isFinite(Number(document.getElementById('reading-0-1').textContent))", 'fresh CH2 reading on Meters');
      if (boardMeters) {
        const hz = await evaluate("Number(document.getElementById('reading-2-0').textContent)");
        assert.ok(Math.abs(hz-1000123)<1, 'Expected board peak, got '+hz+' Hz');
        console.log('Refined meter peak', hz);
      }
    }
    await shot('bench-desktop-meters');
    await click('#meterGrid header button');
    assert.equal(await evaluate("document.querySelectorAll('#meterGrid header').length"),3);
    await click('#meterAdd');
    assert.equal(await evaluate("document.querySelectorAll('#meterGrid header').length"),4);
    await click('#modeMonitor');
    await click('#ddsMonitor');
    await waitFor(`${element('#monitorStatus')}.textContent.includes('连续监视')`, 'DDS monitor');
    // GEN 是输出控制。连续监视必须跨越关、开两次操作，且每次都真正收到新采集。
    for (const label of ['GEN OFF','GEN ON']) {
      await waitFor(`!${element('#toolbarGenerator')}.disabled`,'GEN available');
      await click('#toolbarGenerator');
      await waitFor(`${element('#toolbarGenerator')}.textContent === '${label}'`,label);
      assert.equal(await evaluate(`${element('#ddsMonitor')}.getAttribute('aria-pressed')`),'true');
      const start = requests.filter(url => /op=io_capture/.test(url)).length;
      await until(() => requests.filter(url => /op=io_capture/.test(url)).length > start,'new frame after '+label);
      await waitFor(`${element('#monitorStatus')}.textContent.includes('连续监视')`,'continuous after '+label);
    }
    await click('#modeLog');
    await waitFor(`!${element('#toolbarGenerator')}.disabled`, 'DDS capture drained');
    const captures = requests.filter(url => /op=(dds|io)_capture/.test(url)).length;
    await click('#modeMonitor');
    await sleep(310);
    assert.equal(requests.filter(url => /op=(dds|io)_capture/.test(url)).length, captures);
    await click('#toolbarGenerator');
    await waitFor(`${element('#toolbarGenerator')}.textContent === 'GEN OFF'`, 'DDS disabled');
    assert.equal((await api('dds_status')).Enabled, false);

    await click('#modeLog');
    await click('#rfHighPreset');
    assert.equal(await evaluate(`${element('#rfStart')}.valueAsNumber * Number(${element('#rfStartUnit')}.value)`), 1_000_000);
    assert.equal(await evaluate(`${element('#rfStop')}.valueAsNumber * Number(${element('#rfStopUnit')}.value)`), 25_000_000);
    await run();
    assert.equal(await read('#anaRate'), '100 MS/s');
    await shot('bench-desktop-log');
    if(await evaluate("!document.getElementById('rfRoutes').hidden")){
      await set('#rfMatrix','1','change');
      await run();
      assert.equal(await evaluate("document.querySelectorAll('#rfInspect option').length"),4);
      await set('#rfInspect','2','change');
      assert.ok(Math.abs(parseFloat(await read('#rfCursorValue'))+24.0824)<.1);
      await shot('bench-matrix');
      await set('#rfMatrix','0','change');
    }

    await click('#modeStepped');
    await set('#rfDut', 'delay8');
    if(duplex && (await api('capabilities')).Capabilities.SteppedProfiles) {
      assert.equal(await evaluate("document.getElementById('stepProfileRow').hidden"),false);
      await set('#stepProfile','fast','change');
    }
    await run();
    await click('#rfResultList [data-trace=PhaseDeg]');
    await set('#rfPhaseView', 'UnwrappedPhaseDeg', 'change');
    await evaluate(`${element('#rfCanvas')}.dispatchEvent(new KeyboardEvent('keydown', { key: 'End' }));`);
    assert.ok(Math.abs(parseFloat(await read('#rfCursorValue')) + 720) < 1);
    await shot('bench-desktop-stepped');

    await click('#modeTransfer');
    await run();
    await click('#rfFilmstrip [data-trace=Coherence]');
    assert.equal(await read('#rfCursorValue'), '1.0000');
    assert.equal(await read('#anaDelay'), '80 ns · 8 点');
    await shot('bench-desktop-transfer');
    await viewport(390, 920, true);
    assert.equal(await evaluate('document.documentElement.scrollWidth <= window.innerWidth'), true);
    await shot('bench-mobile-transfer');
    await viewport(1440, 900);

    await click('#rfTableToggle');
    assert.equal(await evaluate("document.querySelectorAll('#rfPointTable tbody tr').length"), 81);
    await click('#rfTableToggle');
    await click('#rfAppend');
    await set('#rfWelchFrames', '1');
    await set('#rfEstimator', 'MagnitudeOnly');
    await run();
    assert.equal(await read('#rfEmpty'), '相干度需要多帧 Welch 数据');
    assert.equal(await read('#rfCursorValue'), '—');
    await click('#rfFilmstrip [data-trace=PhaseDeg]');
    assert.equal(await read('#rfEmpty'), '仅幅值估计没有相位读数');
    assert.equal(await evaluate("document.querySelectorAll('#rfDatasets tbody tr').length"), 2);

    await click('#modeStepped');
    await set('#rfStart', '0.1');
    await set('#rfStartUnit', '1');
    await set('#rfPoints', '11');
    await run();
    assert.match(await read('#anaRate'), /分段采样/);
    await evaluate(`${element('#rfCanvas')}.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home' }));`);
    assert.ok(Math.abs(parseFloat(await read('#rfCursorFreq')) - 0.1) < 0.001);
    assert.notEqual(await read('#rfCursorBand'), '—');
    await shot('bench-desktop-low-to-rf');

    await click('#modeLog');
    await set('#rfPoints', '201');
    await evaluate(`new Promise(resolve => {
      const stop = ${element('#rfStopRun')};
      const observer = new MutationObserver(() => {
        if (!stop.disabled && !stop.hidden) {
          observer.disconnect();
          stop.click();
          resolve();
        }
      });
      observer.observe(stop, { attributes: true });
      ${element('#rfRun')}.click();
    })`);
    await waitFor(`!${element('#rfRun')}.hidden`, 'RF cancel settlement');
    const stopStatus = await read('#rfStatus');
    assert.match(stopStatus, /测量已停止|测量完成/);
    assert.equal(requests.some(url => url.includes('op=rf_cancel')), true);
    console.log(`RF stop settlement: ${stopStatus}`);

    await click('#toolbarGenerator');
    await waitFor(`${element('#toolbarGenerator')}.textContent === 'GEN ON'`, 'DDS re-enabled');
    await click('#btnDisconnect');
    await waitFor(`${element('#engineStatus')}.textContent === '未连接'`, 'disconnect');
    assert.equal((await api('dds_status')).Enabled, false);
    assert.equal(requests.some(url => url.includes('sweep_loopback')), false);

    if (requireProgress) {
      await click('#btnLocalRpc');
      await waitFor(`!${element('#rfRun')}.disabled`, 'reconnected daemon');
      await click('#modeStepped');
      await set('#rfPoints', '201');
      await evaluate(`{
        window.benchProgressSamples = [];
        const status = ${element('#rfStatus')};
        const details = ${element('#rfStageMetrics')};
        const points = ${element('#anaPoints')};
        const observer = new MutationObserver(() => {
          if (${element('#rfResultSource')}.textContent.includes('实时测量')) {
            window.benchProgressSamples.push({ status: status.textContent, details: details.textContent, points: points.textContent });
          }
        });
        observer.observe(${element('#rfLiveProgress')}, { childList: true, subtree: true });
      }`);
      await click('#rfRun');
      const partial = await waitFor('window.benchProgressSamples.find(row => { const n = parseInt(row.points, 10); return n > 0 && n < 201; })', 'actual partial RF result');
      assert.match(partial.details, /频点已完成/);
      await shot('bench-desktop-live-progress');
      await waitFor(`${element('#rfStatus')}.textContent.startsWith('测量完成')`, 'final RF result after partial');
      assert.match(await read('#anaPoints'), /201 \/ 201/);
      console.log(`RF live partial: ${JSON.stringify(partial)}`);

      // Terminate the locally spawned SIM daemon only, once the UI has a job ID.
      await evaluate(`new Promise(resolve => {
        const stop = ${element('#rfStopRun')};
        const observer = new MutationObserver(() => {
          if (!stop.disabled && !stop.hidden) {
            observer.disconnect();
            resolve();
          }
        });
        observer.observe(stop, { attributes: true });
        ${element('#rfRun')}.click();
      })`);
      assert.equal(daemon.kill(), true);
      await waitFor(`${element('#rfStatus')}.dataset.error === 'true'`, 'visible link-loss error');
      assert.equal(await evaluate(`${element('#rfRun')}.hidden`), false);
      assert.match(await read('#anaPoints'), /201 \/ 201/);
    }
  }
  assert.deepEqual(pageErrors, []);
  console.log(layoutOnly ? 'Bench layout smoke passed.' : 'Bench RPC smoke passed: DDS gate, three RF modes, missing results, datasets, cursors and responsive layout.');
  await cdp('Browser.close').catch(() => {});
  if (edge.exitCode === null) await Promise.race([new Promise(resolve => edge.once('close', resolve)), sleep(1000)]);
} finally {
  ws?.close();
  for (const child of children) child.kill();
  const absolute = await realpath(profile);
  if (path.dirname(absolute) === temp && path.basename(absolute).startsWith('bx71-bench-browser-')) {
    await rm(absolute, { recursive: true, force: true, maxRetries: 4, retryDelay: 100 }).catch(error => console.warn(error.message));
  }
}
