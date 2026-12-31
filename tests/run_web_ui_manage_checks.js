// Run with node --test tests/run_web_ui_manage_checks.js.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const html = fs.readFileSync(path.join(__dirname, '../include/web_ui_manage.h'), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const flush = () => new Promise(resolve => setImmediate(resolve));

async function loadPage(upstream = {}) {
  const nodes = new Map();
  const intervals = new Map();
  const timeouts = new Map();
  const writes = [];
  const fsdWrites = [];
  const tempWrites = [];
  const vfWrites = [];
  const state = {
    dnsEnable: true, dnsAllow: 'example.com', dnsBlock: 'blocked.example',
    tempAllow: { active: false, unlimited: false, remainingMs: 0, totalMs: 0 },
    vehicleFilesAllow: false,
    ...upstream,
  };
  let now = 0;
  let nextTimerId = 0;
  let rejectDisable = false;
  let statusStalled = false;
  let statusReads = 0;
  function get(id) {
    if (!nodes.has(id)) {
      nodes.set(id, {
        value: '', textContent: '', style: {}, checked: false, open: false,
        matches: () => false,
        focus() {},
        showModal() { this.open = true; },
        close() { this.open = false; },
        addEventListener(event, handler) { this['on' + event] = handler; },
      });
    }
    return nodes.get(id);
  }
  function response(body, status = 200) {
    return { ok: status === 200, status, text: async () => body };
  }
  const context = {
    document: { getElementById: get, querySelectorAll: () => [], addEventListener() {} },
    sessionStorage: { getItem: () => '', setItem() {} },
    performance: { now: () => now },
    AbortController,
    setTimeout(fn, delay) { timeouts.set(++nextTimerId, { fn, at: now + delay }); return nextTimerId; },
    clearTimeout(id) { timeouts.delete(id); },
    setInterval(fn, delay) { intervals.set(++nextTimerId, { fn, delay }); return nextTimerId; },
    clearInterval(id) { intervals.delete(id); },
    async fetch(url, options) {
      const { pathname, searchParams } = new URL(url, 'http://device');
      switch (pathname) {
        case '/api/wifi-bridge/status': {
          ++statusReads;
          if (statusStalled) {
            return new Promise((_, reject) => options.signal.addEventListener('abort', () => reject(new Error('aborted'))));
          }
          const reasons = [];
          const allowCount = state.dnsAllow.split(/[\s,;]+/).filter(Boolean).length;
          if (!state.dnsEnable) reasons.push('dns_filter_disabled');
          if (allowCount === 0) reasons.push('dns_allowlist_empty');
          return response(JSON.stringify({ ...state, dnsAllowCount: allowCount, apInternetBlockReasons: reasons }));
        }
        case '/api/wifi-bridge/set': {
          searchParams.delete('token');
          const change = Object.fromEntries(searchParams);
          writes.push(change);
          if (change.dnsEnable === '0' && rejectDisable) return response('UNAUTH', 403);
          if ('dnsEnable' in change) state.dnsEnable = change.dnsEnable === '1';
          if ('upstreamEnable' in change) state.upstreamEnable = change.upstreamEnable === '1';
          if ('dnsAllow' in change) state.dnsAllow = change.dnsAllow;
          if ('dnsBlock' in change) state.dnsBlock = change.dnsBlock;
          if (change.dnsReset === 'allow') {
            state.dnsAllow = 'default.example';
            state.dnsEnable = true;
          }
          return response('OK');
        }
        case '/api/wifi-bridge/temp-allow': {
          searchParams.delete('token');
          const raw = searchParams.get('seconds');
          if (raw === 'unlimited') {
            tempWrites.push('unlimited');
            state.tempAllow = { active: true, unlimited: true, remainingMs: 0, totalMs: 0 };
          } else {
            const seconds = Number(raw);
            tempWrites.push(seconds);
            if (seconds > 0) {
              state.tempAllow = { active: true, unlimited: false, remainingMs: seconds * 1000, totalMs: seconds * 1000 };
            } else {
              state.tempAllow = { active: false, unlimited: false, remainingMs: 0, totalMs: 0 };
            }
          }
          return response(JSON.stringify({
            ok: true,
            active: state.tempAllow.active,
            unlimited: state.tempAllow.unlimited,
            remainingMs: state.tempAllow.remainingMs,
          }));
        }
        case '/api/wifi-bridge/vehicle-files-allow': {
          searchParams.delete('token');
          const enabled = searchParams.get('enabled') === '1';
          vfWrites.push(enabled);
          state.vehicleFilesAllow = enabled;
          return response(JSON.stringify({ ok: true, enabled }));
        }
        case '/api/fsd-mock/set': {
          fsdWrites.push(Object.fromEntries(searchParams));
          state.fsdMock.autoHermesOffOnHit = searchParams.get('autoHermesOffOnHit') === '1';
          return response('{}');
        }
        case '/api/auth':
          rejectDisable = false;
          return response('test-token');
        case '/api/scan':
          return response('{"error":"upstream_connecting"}', 409);
        default:
          assert.fail(`Unexpected URL ${url}`);
      }
    },
  };
  vm.runInNewContext(script, context);
  const hermes = vm.runInNewContext('({ applyHermes, applyHermesBlock, HERMES_DOMAIN })', context);
  await flush();
  return {
    get, writes, fsdWrites, state, hermes, tempWrites, vfWrites,
    rejectDisable() { rejectDisable = true; },
    stallStatus(stalled) { statusStalled = stalled; },
    statusReads() { return statusReads; },
    async refresh() { await vm.runInNewContext('refresh()', context); },
    tick(ms, interval = 250) {
      now += ms;
      for (const [id, { fn, at }] of timeouts) {
        if (at <= now) {
          timeouts.delete(id);
          fn();
        }
      }
      for (const { fn, delay } of intervals.values()) if (delay === interval) fn();
    },
    toggleDns(enabled) {
      get('dnsEn').checked = enabled;
      get('dnsEn').onchange();
    },
  };
}

test('disabling requires ten seconds, acknowledgment, and one successful submit', async () => {
  const page = await loadPage();
  const { get, writes } = page;
  const dialog = get('dnsDisableDialog');
  const ack = get('dnsDisableAck');
  const submit = get('dnsDisableSubmit');
  assert.match(html, /\[!!危险!!\] 确认禁用/);

  page.toggleDns(false);
  assert.ok(dialog.open && get('dnsEn').checked);
  assert.ok(ack.disabled && submit.disabled);
  page.tick(9999);
  assert.ok(ack.disabled && submit.disabled);
  submit.onclick();
  page.tick(1);
  assert.ok(!ack.disabled && submit.disabled);
  submit.onclick();
  assert.deepEqual(writes, []);

  ack.checked = true;
  ack.onchange();
  assert.ok(!submit.disabled);
  submit.onclick();
  submit.onclick();
  await flush();
  assert.deepEqual(writes, [{ dnsEnable: '0' }]);
  assert.ok(!dialog.open && !get('dnsEn').checked);
  assert.equal(get('apInternetWarning').hidden, false);
  assert.match(get('apInternetWarningDetails').textContent, /DNS 过滤已关闭/);
});

test('cancel, Escape, and PIN rejection require a fresh confirmation', async () => {
  const page = await loadPage();
  const { get, writes, state } = page;
  const dialog = get('dnsDisableDialog');
  const ack = get('dnsDisableAck');
  for (const cancel of [get('dnsDisableCancel').onclick, () => dialog.oncancel({ preventDefault() {} })]) {
    page.toggleDns(false);
    page.tick(10000);
    ack.checked = true;
    cancel();
    assert.ok(!dialog.open && !ack.checked && state.dnsEnable);
  }
  assert.deepEqual(writes, []);

  page.rejectDisable();
  page.toggleDns(false);
  assert.match(get('dnsDisableCountdown').textContent, /10 秒/);
  page.tick(10000);
  ack.checked = true;
  get('dnsDisableSubmit').onclick();
  await flush();
  assert.ok(state.dnsEnable && get('dnsEn').checked && !dialog.open);
  assert.equal(get('pinOverlay').style.display, 'flex');
  await get('pinBtn').onclick();
  await flush();
  assert.deepEqual(writes, [{ dnsEnable: '0' }]);
  page.toggleDns(false);
  assert.ok(dialog.open && ack.disabled && !ack.checked);
});

test('upstream and list saves are independent and reason banners use saved values', async () => {
  const page = await loadPage();
  const { get, writes, state } = page;
  get('dnsAllow').value = ' ; , ';
  get('upEn').checked = true;
  get('upEn').onchange();
  await flush();
  assert.equal(get('dnsAllow').value, ' ; , ');
  assert.equal(get('apInternetWarning').hidden, true);

  await get('dnsSave').onclick();
  await flush();
  assert.deepEqual(writes, [{ upstreamEnable: '1' }, { dnsAllow: ' ; , ', dnsBlock: 'blocked.example' }]);
  assert.equal(get('apInternetWarning').hidden, false);
  assert.match(get('apInternetWarningDetails').textContent, /白名单为空/);
  assert.ok(state.dnsEnable);

  page.toggleDns(false);
  page.tick(10000);
  get('dnsDisableAck').checked = true;
  get('dnsDisableSubmit').onclick();
  await flush();
  assert.match(get('apInternetWarningDetails').textContent, /DNS 过滤已关闭，白名单为空/);
  get('dnsResetAllow').onclick();
  await flush();
  assert.deepEqual(writes.at(-1), { dnsReset: 'allow' });
  assert.ok(get('dnsEn').checked && get('apInternetWarning').hidden);
  assert.equal(get('dnsAllow').value, 'default.example');
});

test('hermes vehicle control opens only hermes-prd', async () => {
  const page = await loadPage();
  const { get, hermes } = page;
  const HERMES = 'hermes-prd.vn.cloud.tesla.cn';
  const STREAM = 'hermes-stream-prd.vn.cloud.tesla.cn';
  const X2 = 'hermes-x2-api.prd.vn.cloud.tesla.cn';
  const SIGNALING = 'signaling.vn.cloud.tesla.cn';
  assert.equal(hermes.HERMES_DOMAIN, HERMES);
  get('dnsAllow').value = 'qq.com';
  get('dnsBlock').value = [HERMES, STREAM, X2, SIGNALING].join(' ');

  hermes.applyHermes(true);
  assert.deepEqual(get('dnsAllow').value.split(' '), ['qq.com', HERMES]);
  assert.deepEqual(get('dnsBlock').value.split(' '), [STREAM, X2, SIGNALING]);

  hermes.applyHermes(false);
  assert.deepEqual(get('dnsAllow').value.split(' '), ['qq.com']);
  assert.deepEqual(get('dnsBlock').value.split(' '), [STREAM, X2, SIGNALING, HERMES]);
});

test('temporary api-prd allow confirms, counts down, and auto-blocks', async () => {
  const page = await loadPage({ fsdMock: { enabled: false } });
  const { get, tempWrites } = page;
  get('tempAllowSec').value = '10';
  get('tempAllowBtn').onclick();
  assert.equal(get('tempAllowDialog').open, true);
  assert.equal(get('tempAllowDialogSec').textContent, '10');
  await get('tempAllowConfirmBtn').onclick();
  await flush();
  assert.deepEqual(tempWrites, [10]);
  assert.match(get('tempAllowState').textContent, /剩余 10 秒/);
  assert.equal(get('tempAllowStop').style.display, '');

  page.tick(4000, 1000);
  assert.match(get('tempAllowState').textContent, /剩余 6 秒/);

  page.state.tempAllow = { active: false, remainingMs: 0, totalMs: 0 };
  await page.refresh();
  assert.match(get('tempAllowMsg').textContent, /已恢复黑名单阻断/);
  assert.equal(get('tempAllowStop').style.display, 'none');
  assert.equal(get('tempAllowBtn').disabled, false);
});

test('FSD auto-off for Hermes saves independently and the DNS switch reflects the change', async () => {
  const domain = 'hermes-prd.vn.cloud.tesla.cn';
  const page = await loadPage({ fsdMock: { enabled: true }, dnsAllow: 'example.com ' + domain });
  const { get, state, fsdWrites } = page;
  const input = get('fsdAutoHermesOff');
  assert.equal(input.checked, false);
  assert.equal(get('hermesControl').checked, true);
  input.checked = true;
  await input.onchange();
  assert.deepEqual(fsdWrites, [{ autoHermesOffOnHit: '1' }]);
  state.dnsAllow = 'example.com';
  state.dnsBlock = 'blocked.example ' + domain;
  await page.refresh();
  assert.equal(input.checked, true);
  assert.equal(get('hermesControl').checked, false);
  assert.match(get('dnsBlock').value, /hermes-prd/);
});

test('temporary api-prd allow is blocked while FSD is on and can be stopped early', async () => {
  const fsdPage = await loadPage({ fsdMock: { enabled: true } });
  const { get, tempWrites } = fsdPage;
  await fsdPage.refresh();
  assert.equal(get('tempAllowBtn').disabled, true);
  assert.match(get('tempAllowState').textContent, /不生效/);
  get('tempAllowBtn').onclick();
  assert.equal(get('tempAllowDialog').open, false);
  assert.match(get('tempAllowMsg').textContent, /FSD 虚拟服务器开启/);
  assert.deepEqual(tempWrites, []);

  const page = await loadPage({ fsdMock: { enabled: false } });
  await page.refresh();
  page.get('tempAllowSec').value = '5';
  page.get('tempAllowBtn').onclick();
  await page.get('tempAllowConfirmBtn').onclick();
  await flush();
  assert.deepEqual(page.tempWrites, [5]);
  assert.equal(page.get('tempAllowStop').style.display, '');
  await page.get('tempAllowStop').onclick();
  await flush();
  assert.deepEqual(page.tempWrites, [5, 0]);
  assert.equal(page.get('tempAllowStop').style.display, 'none');
  assert.match(page.get('tempAllowMsg').textContent, /已立即封禁/);
});

test('unlimited api-prd allow for OTA checks stays active until stopped or FSD enables', async () => {
  const page = await loadPage({ fsdMock: { enabled: false } });
  const { get, tempWrites, state } = page;
  get('tempAllowSec').value = 'unlimited';
  get('tempAllowBtn').onclick();
  assert.equal(get('tempAllowDialog').open, true);
  assert.match(get('tempAllowTitle').textContent, /不限时放通/);
  assert.equal(get('tempAllowDialogSec').textContent, '不限时');
  assert.equal(get('tempAllowDialogTimed').style.display, 'none');
  assert.equal(get('tempAllowDialogUnlimited').style.display, '');
  assert.match(get('tempAllowDialogEnd').textContent, /不会自动结束/);

  await get('tempAllowConfirmBtn').onclick();
  await flush();
  assert.deepEqual(tempWrites, ['unlimited']);
  assert.match(get('tempAllowState').textContent, /不限时放通中/);
  assert.equal(get('tempAllowStop').style.display, '');
  assert.equal(get('tempAllowBtn').disabled, true);
  assert.equal(get('tempAllowSec').disabled, true);

  // Ticking well past any timed window must NOT expire unlimited mode locally.
  page.tick(60000, 1000);
  assert.match(get('tempAllowState').textContent, /不限时放通中/);
  assert.equal(get('tempAllowStop').style.display, '');

  // Manual stop sends seconds=0 and restores idle state.
  await get('tempAllowStop').onclick();
  await flush();
  assert.deepEqual(tempWrites, ['unlimited', 0]);
  assert.equal(get('tempAllowStop').style.display, 'none');
  assert.equal(get('tempAllowBtn').disabled, false);
  assert.match(get('tempAllowMsg').textContent, /已立即封禁/);

  // Page loaded with active unlimited allow from backend syncs UI and reacts when FSD turns on.
  const resumed = await loadPage({
    fsdMock: { enabled: false },
    tempAllow: { active: true, unlimited: true, remainingMs: 0, totalMs: 0 },
  });
  assert.equal(resumed.get('tempAllowSec').value, 'unlimited');
  assert.equal(resumed.get('tempAllowStop').style.display, '');
  assert.match(resumed.get('tempAllowState').textContent, /不限时放通中/);
  resumed.state.fsdMock.enabled = true;
  resumed.state.tempAllow = { active: false, unlimited: false, remainingMs: 0, totalMs: 0 };
  await resumed.refresh();
  assert.equal(resumed.get('tempAllowStop').style.display, 'none');
  assert.match(resumed.get('tempAllowMsg').textContent, /FSD 虚拟服务器已开启/);
});

test('one-click vehicle-files runtime allow enables, persists in status, and blocks immediately', async () => {
  const page = await loadPage({ fsdMock: { enabled: true } });
  const { get, vfWrites } = page;
  assert.equal(get('vfAllowBtn').disabled, false);
  assert.equal(get('vfAllowStop').style.display, 'none');
  assert.match(get('vfAllowState').textContent, /未放行/);

  // Works even when FSD virtual server is ON (independent of api-prd hijack).
  await get('vfAllowBtn').onclick();
  await flush();
  assert.deepEqual(vfWrites, [true]);
  assert.equal(get('vfAllowBtn').disabled, true);
  assert.equal(get('vfAllowStop').style.display, '');
  assert.match(get('vfAllowState').textContent, /放行中.*vehicle-files/);
  assert.match(get('vfAllowMsg').textContent, /已放行车辆文件域名/);

  await get('vfAllowStop').onclick();
  await flush();
  assert.deepEqual(vfWrites, [true, false]);
  assert.equal(get('vfAllowBtn').disabled, false);
  assert.equal(get('vfAllowStop').style.display, 'none');
  assert.match(get('vfAllowState').textContent, /未放行/);
  assert.match(get('vfAllowMsg').textContent, /已立即封禁车辆文件域名/);

  // Disabled when DNS filtering is turned off.
  const dnsOff = await loadPage({ dnsEnable: false });
  assert.equal(dnsOff.get('vfAllowBtn').disabled, true);
  assert.match(dnsOff.get('vfAllowState').textContent, /DNS 过滤已关闭/);
});

test('upstream shows the failing SSID, reason and next retry using the device timer', async () => {
  const page = await loadPage({
    upstreamEnable: true,
    upstreamState: 'retry_wait',
    upstreamStatus: '等待重试',
    upstreamSSID: 'PhoneA',
    upstreamRetrySSID: 'Backup<Wi-Fi>',
    upstreamRetryInMs: 3000,
    upstreamFailure: { code: 'disconnect', ssid: 'PhoneA' },
    upstreamLastReason: 202,
    upstreamLastReasonText: 'auth_fail',
    upstreamNetworks: [{ ssid: 'PhoneA', active: true }, { ssid: 'Backup<Wi-Fi>' }],
  });
  const { get, state } = page;
  assert.match(get('bUp').textContent, /等待重试/);
  assert.match(get('upFailure').textContent, /PhoneA.*认证失败.*202/);
  assert.match(get('upRetry').textContent, /3 秒后重试「Backup<Wi-Fi>」/);
  assert.match(get('netRows').innerHTML, /PhoneA.*最近连接异常/);
  assert.match(get('netRows').innerHTML, /Backup&lt;Wi-Fi&gt;.*等待重试/);
  assert.doesNotMatch(get('netRows').innerHTML, /连接中/);
  page.tick(1000, 1000);
  assert.match(get('upRetry').textContent, /2 秒后重试/);
  page.tick(1000, 1000);
  assert.match(get('upRetry').textContent, /1 秒后重试/);
  assert.equal(page.statusReads(), 1);

  Object.assign(state, {
    upstreamState: 'connecting',
    upstreamStatus: '连接中',
    upstreamSSID: 'Backup<Wi-Fi>',
    upstreamRetryInMs: null,
    upstreamRetrySSID: '',
    upstreamNetworks: [{ ssid: 'PhoneA' }, { ssid: 'Backup<Wi-Fi>', active: true }],
  });
  page.tick(1000, 1000);
  assert.match(get('upRetry').textContent, /确认重试状态/);
  await flush();
  assert.equal(page.statusReads(), 2);
  assert.ok(get('upRetry').hidden);
  assert.match(get('upFailure').textContent, /PhoneA/);
  assert.match(get('netRows').innerHTML, /Backup&lt;Wi-Fi&gt;.*连接中/);

  Object.assign(state, { upstreamState: 'obtaining_ip', upstreamStatus: '正在获取 IP' });
  page.tick(1000, 1000);
  await flush();
  assert.match(get('netRows').innerHTML, /Backup&lt;Wi-Fi&gt;.*正在获取 IP/);
  await get('netScan').onclick();
  assert.match(get('netMsg').textContent, /正在连接上游 Wi-Fi，请稍后再扫描/);

  Object.assign(state, {
    upstreamState: 'connected',
    upstreamStatus: '已连接',
    upstreamConnected: true,
    upstreamIP: '192.168.2.34',
    upstreamSignal: '良好',
    upstreamFailure: null,
    upstreamNetworks: [{ ssid: 'PhoneA' }, { ssid: 'Backup<Wi-Fi>', active: true, connected: true }],
  });
  await page.refresh();
  assert.equal(get('upIp').textContent, '192.168.2.34 · 良好');
  assert.ok(get('upRetry').hidden && get('upFailure').hidden);
  assert.match(get('netRows').innerHTML, /Backup&lt;Wi-Fi&gt;.*已连接/);
});

test('upstream shows DHCP timeout or a paused retry without an invented countdown', async () => {
  const page = await loadPage({
    upstreamEnable: true,
    upstreamState: 'waiting_for_scan',
    upstreamStatus: '等待扫描完成',
    upstreamRetrySSID: 'PhoneA',
    upstreamRetryInMs: null,
    upstreamFailure: { code: 'dhcp_timeout', ssid: 'PhoneA' },
    upstreamNetworks: [{ ssid: 'PhoneA', active: true }],
  });
  const { get, state } = page;
  assert.match(get('upFailure').textContent, /获取 IP 地址超时/);
  assert.match(get('upRetry').textContent, /扫描完成后自动连接「PhoneA」/);
  Object.assign(state, {
    upstreamState: 'thermal_paused',
    upstreamStatus: '过热保护中',
    upstreamRetrySSID: '',
    upstreamFailure: null,
  });
  await page.refresh();
  assert.match(get('upRetry').textContent, /降温后自动恢复/);
  assert.ok(get('upFailure').hidden);

  Object.assign(state, {
    upstreamState: 'retry_wait', upstreamStatus: '等待重试', upstreamRetryInMs: 15000,
  });
  await page.refresh();
  page.stallStatus(true);
  const blockedRefresh = page.refresh();
  page.tick(5000, 1000);
  await blockedRefresh;
  assert.match(get('bUp').textContent, /状态暂不可用/);
  assert.doesNotMatch(get('upRetry').textContent, /秒后/);
  page.stallStatus(false);
  await page.refresh();
  assert.match(get('upRetry').textContent, /15 秒后/);
});
