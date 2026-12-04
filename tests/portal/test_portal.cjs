// Run with node --test tests/portal/test_portal.cjs. All device traffic stays in memory.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const os = require('node:os');
const zlib = require('node:zlib');
const { execFileSync } = require('node:child_process');

const html = fs.readFileSync(path.join(__dirname, '../../main/portal.html'), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const token = 'X'.repeat(32), attempt = 'A'.repeat(16), receipt = 'R'.repeat(16), ticket = 'T'.repeat(32);
const host = 'a-board-001122334455.local', current = '192.168.2.81', previous = '192.168.8.41';
const stock = {symbol:'sh600519', kind:0, name:'贵州茅台'};
const marketIndex = {symbol:'sz399001', kind:1, name:'深证成指'};
const flush = () => new Promise(resolve => setImmediate(resolve));
const reply = (body, status = 200) => ({ok:status >= 200 && status < 300, status,
  json:async () => body, text:async () => typeof body === 'string' ? body : JSON.stringify(body)});

function page({ap = true, hash = '', hidden = false, handle} = {}) {
  const nodes = new Map(), timers = new Map(), requests = [], destinations = [];
  let nextTimer = 0, now = 0;
  function element() {
    return {children:[], events:{}, dataset:{}, value:'', _text:'', hidden:false, disabled:false, checked:false,
      style:{setProperty(key, value) { this[key] = value; }},
      classList:{add() {}, remove() {}, toggle() {}, contains() { return false; }},
      get textContent() { return this._text + this.children.map(child => child.textContent).join(''); },
      set textContent(value) { this.children = []; this._text = String(value); },
      addEventListener(type, fn) { this.events[type] = fn; },
      dispatchEvent(e) { const fn = this.events[e.type]; if (fn) fn(e); return true; },
      append(...children) { for (const child of children) { child.parentElement = this; this.children.push(child); if (child.id) nodes.set(child.id, child); } },
      replaceChildren(...children) { this.children = []; this._text = ''; this.append(...children); },
      get lastElementChild() { return this.children.at(-1); },
      get firstElementChild() { return this.children[0]; },
      add(option) { if (!this.children.length) this.value = String(option.value); this.append(option); },
      setAttribute(key, value) { this[key] = value; }, removeAttribute(key) { delete this[key]; },
      reset() {}, focus() {}, scrollIntoView() {}};
  }
  for (const [,id, attrs] of html.matchAll(/<[a-z][a-z0-9]*\b[^>]*?\bid="([\w-]+)"([^>]*)>/gi)) {
    const node = element(); node.hidden = /\bhidden\b/.test(attrs);
    const length = attrs.match(/\bmaxlength="(\d+)"/i);
    if (length) node.maxLength = Number(length[1]);
    nodes.set(id, node);
  }
  const get = id => nodes.get(id);
  const link = {on_ap:ap, wifi_configured:true, link:'online', result:'idle', sta:previous, ap:ap ? '192.168.4.1' : '',
    lan_host:host, scan_state:'ready', networks:['工作室 2.4G', '访客']};
  const cfg = {watch:[], mode:0, edge:0, top:0, left:1, right:2, source:0, sort:0, dim:0, power_save:0, green:0, sleep:0, brightness:90, refresh:10};
  const pf = {items:[], cash_cent:0, privacy:0};
  const location = {hash, pathname:'/', replace:url => destinations.push(url)};
  const clock = class extends Date { static now() { return now; } };
  const docEvents = {};
  const context = vm.createContext({document:{hidden, createElement:element, createElementNS:() => element(), getElementById:get, addEventListener(type, fn) { docEvents[type] = fn; }},
    Event:class { constructor(type, init = {}) { this.type = type; this.bubbles = !!init.bubbles; } },
    window:{addEventListener() {}, scrollTo() {}}, location, history:{replaceState() {location.hash = '';}}, confirm:() => true,
    Option:class { constructor(text, value) { this.text = text; this.value = value; } }, Date:clock, AbortController, TextEncoder, TextDecoder,
    setTimeout(fn, ms) { timers.set(++nextTimer, {fn, ms}); return nextTimer; }, clearTimeout:id => timers.delete(id),
    async fetch(url, opts) {
      const body = opts.body && JSON.parse(opts.body);
      const r = {url, opts, body, hash:location.hash}; requests.push(r);
      const custom = handle && await handle(r); if (custom) return custom;
      if (url === '/api/pair') return reply({token});
      if (url === '/api/link') return reply({...link});
      if (url === '/api/config') {
        if (!body) return reply({...cfg});
        if (Object.keys(body.base).some(key => JSON.stringify(body.base[key]) !== JSON.stringify(cfg[key])))
          return reply('同一项已被修改，请重新读取后再保存', 409);
        Object.assign(cfg, body.set);
        return reply({});
      }
      if (url === '/api/portfolio') {
        if (body) {
          if (Object.keys(body.base).some(key => JSON.stringify(body.base[key]) !== JSON.stringify(pf[key])))
            return reply('持仓已被修改，请重新读取后再保存', 409);
          Object.assign(pf, body.set);
          pf.items = pf.items.map(r => ({...r, updated_at:r.updated_at ?? Math.floor(now / 1000)}));
        }
        return reply({items:pf.items.map(r => ({...r})), cash_cent:pf.cash_cent, privacy:pf.privacy});
      }
      if (url === '/api/portfolio/summary') return reply({summary:{quoted:0, asof:0, count:pf.items.length, cash_cent:pf.cash_cent, weight_bp:null}, positions:[]});
      if (url === '/api/scan') return reply({});
      if (url === '/api/wifi') return reply({result:'testing', lan_host:host, attempt, receipt, ticket}, 202);
      if (url === '/api/handoff-status') return reply({on_ap:true, result:'testing', attempt, sta:''});
      if (url.endsWith('/api/handoff-ready')) return reply({ready:false});
      throw Error(`Unexpected request ${url}`);
    }});
  vm.runInContext(script, context);
  const event = (id, type, submitter, target = get(id)) => get(id).events[type]({preventDefault() {}, submitter, target});
  return {get, link, cfg, requests, destinations, event,
    hide(hidden) { context.document.hidden = hidden; docEvents.visibilitychange(); },
    pair:() => event('pairForm','submit'),
    async tick(ms) { const pair = [...timers].find(([,v]) => v.ms === ms); assert.ok(pair, `timer ${ms}`); timers.delete(pair[0]); await pair[1].fn(); await flush(); },
    setTime(ms) { now = ms; }};
}

test('the build-time gzip copy is valid, much smaller than the page, and left alone when nothing changed', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'portal-gz-'));
  const target = path.join(dir, 'portal.html.gz');
  const run = () => execFileSync(process.env.PYTHON || 'python',
    [path.join(__dirname, '../../main/portal_gzip.py'), path.join(__dirname, '../../main/portal.html'), target]);
  try {
    run();
    const packed = fs.readFileSync(target);
    assert.deepEqual(zlib.gunzipSync(packed), Buffer.from(html));
    assert.ok(packed.length * 2 < Buffer.byteLength(html), `gzip copy is ${packed.length} bytes`);
    fs.chmodSync(target, 0o444);          // a second run must not rewrite identical bytes
    run();
  } finally { fs.rmSync(dir, {recursive:true, force:true}); }
});

test('AP entry, refresh and scans preserve the editable SSID', async () => {
  let rejectScan = false;
  const p = page({hidden:true, handle:r => r.url === '/api/scan' && rejectScan ? reply('busy',409) : null});
  await p.pair();
  assert.equal(p.get('dashboard').hidden, true); assert.equal(p.get('wifiForm').hidden, false);
  assert.ok(!p.requests.some(r => r.url === '/api/config'));
  const first = p.get('networks').children[0]; first.onclick();
  assert.equal(p.get('ssid').value, '工作室 2.4G');
  await p.get('retryLink').onclick(); assert.equal(p.get('networks').children[0], first);
  p.get('ssid').value = '手工名称'; await p.event('ssid','input');
  p.link.scan_state = 'scanning'; await p.get('scan').onclick(); await flush();
  assert.equal(p.get('networks').children.length, 0); assert.equal(p.get('joinWifi').disabled, true);
  assert.equal(p.get('wifiFields').disabled, false); assert.equal(p.get('ssid').value,'手工名称');
  Object.assign(p.link, {scan_state:'ready', networks:[]}); await p.get('retryLink').onclick();
  assert.match(p.get('scanMsg').textContent,/未发现/); assert.equal(p.get('joinWifi').disabled,false);
  for (const refused of [false,true]) { rejectScan = refused; p.link.scan_state = 'error'; await p.get('scan').onclick(); await flush(); assert.match(p.get('scanMsg').textContent,/扫描失败/); }
  rejectScan = false; Object.assign(p.link, {scan_state:'ready', networks:['新网络']}); await p.get('scan').onclick(); await flush();
  assert.equal(p.get('networks').children.length,1); assert.equal(p.get('ssid').value,'手工名称');
});

test('only visible orientation parameters reach config patches', async () => {
  const p = page({ap:false}); await p.pair();
  assert.equal(p.get('dashboard').hidden,false); assert.equal(p.get('setup').hidden,false);
  const mode = p.get('cfg-mode'), fixed = p.get('cfg-edge'), left = p.get('cfg-left');
  assert.equal(fixed.parentElement.hidden,false); assert.equal(left.parentElement.hidden,true);
  fixed.value = '3'; mode.value = '1'; await p.event('cfg-mode','change');
  assert.ok(fixed.disabled && left.disabled); await p.event('configForm','submit');
  assert.deepEqual(p.requests.at(-1).body,{base:{mode:0},set:{mode:1}});
  mode.value = '2'; await p.event('cfg-mode','change'); left.value = '0';
  assert.equal(left.parentElement.hidden,false); assert.equal(fixed.parentElement.hidden,true);
  await p.event('configForm','submit'); assert.deepEqual(p.requests.at(-1).body,{base:{mode:1,left:1},set:{mode:2,left:0}});
  left.value = '3'; await p.event('configForm','submit');
  assert.deepEqual(p.requests.at(-1).body, {base:{left:0}, set:{left:3}});
  await p.event('reloadSettings','click'); assert.equal(Number(left.value), 3);
});

test('all five refresh intervals can be saved and read back', async () => {
  const p = page({ap:false}); await p.pair();
  const refresh = p.get('cfg-refresh');
  const intervals = [1, 3, 5, 10, 30];
  assert.deepEqual(refresh.children.map(opt => [Number(opt.value), opt.text]),
    intervals.map(seconds => [seconds, `${seconds} 秒`]));
  for (const [from, to] of [[10, 1], [1, 5], [5, 3], [3, 30], [30, 10]]) {
    assert.equal(Number(refresh.value), from);
    refresh.value = String(to);
    await p.event('configForm', 'submit');
    assert.deepEqual(p.requests.at(-1).body, {base:{refresh:from}, set:{refresh:to}});
    refresh.value = String(from);
    await p.event('reloadSettings', 'click');
    assert.equal(Number(refresh.value), to);
  }
});

test('power-save choices follow dim and use per-field save, conflict and reload', async () => {
  const p = page({ap:false}); await p.pair();
  const field = p.get('cfg-power_save'), rows = p.get('fieldsDisplay').children;
  assert.equal(rows[rows.indexOf(p.get('cfg-dim').parentElement) + 1], field.parentElement);
  assert.equal(field.parentElement.firstElementChild.textContent, '省电模式');
  assert.deepEqual(field.children.map(opt => [Number(opt.value), opt.text]),
    [[0, '自动（仅电池供电时）'], [1, '开启'], [2, '关闭']]);
  assert.equal(Number(field.value), 0);
  for (const [from, to] of [[0, 1], [1, 2], [2, 0]]) {
    field.value = String(to);
    await p.event('configForm', 'submit');
    assert.deepEqual(p.requests.at(-1).body, {base:{power_save:from}, set:{power_save:to}});
    await p.event('reloadSettings', 'click');
    assert.equal(Number(field.value), to);
  }
  p.cfg.power_save = 2; // Another client changes this field after the phone's last read.
  field.value = '1';
  await p.event('configForm', 'submit');
  assert.match(p.get('configMsg').textContent, /已被修改/);
  assert.equal(field.value, '1');
  await p.event('reloadSettings', 'click');
  assert.equal(Number(field.value), 2);
});

function fillSecurity(p, {symbol, kind, name}) {
  p.get('market').value = symbol.slice(0, 2);
  p.get('code').value = symbol.slice(2);
  p.get('kind').selectedIndex = kind;
  p.get('alias').value = name;
}

test('button guide lists the physical keys in order', () => {
  const start = html.indexOf('<summary>设备按键与屏幕标识');
  assert.ok(start >= 0 && start < html.indexOf('<section id="pairPanel"'));
  const guide = start < 0 ? '' : html.slice(start, html.indexOf('</details>', start));
  assert.ok(guide);
  assert.match(guide, /按键在上.*从左到右.*BOOT、PWR、KEY/);
  assert.match(guide, /<dt>BOOT<\/dt><dd>短按返回.*长按刷新/);
  assert.match(guide, /<dt>PWR<\/dt><dd>短按息屏.*唤醒/);
  assert.match(guide, /<dt>KEY<\/dt><dd>短按.*翻页.*详情页切换图表周期.*子菜单返回.*长按回大盘/);
});

const listCapacity = 30, lastSlot = listCapacity - 1;
const countLabel = n => `${n} / ${listCapacity}`;
const longName = '股' + '"\\'.repeat(30); // 63 UTF-8 bytes, 123 bytes inside compact JSON quotes
const watchRow = i => ({symbol:`sh${600000 + i}`, kind:0, name:longName});
const positionRow = i => ({symbol:`sz${300000 + i}`, kind:0, name:longName, shares:100000000 - i, cost_milli:9999999990, updated_at:4102444800 - i});
const rowName = card => card.children[1].children[0].textContent;
const rowPnl = card => card.children[2].children[0].textContent;
function openMenu(p, listId, index) {
  p.get(listId).children[index].lastElementChild.onclick();
  assert.equal(p.get('sheet').hidden, false);
  return p.get('sheetActions').children;
}
const menuRun = (p, listId, index, label) => openMenu(p, listId, index).find(b => b.textContent === label).onclick();
function fillPosition(p, row) {
  p.get('pfMarket').value = row.symbol.slice(0, 2); p.get('pfCode').value = row.symbol.slice(2);
  p.get('pfKind').value = String(row.kind); p.get('pfAlias').value = row.name;
  p.get('pfShares').value = String(row.shares); p.get('pfCost').value = (row.cost_milli / 10000).toFixed(4);
}

test(`manual drafts hold ${listCapacity} distinct watches and ${listCapacity} other positions, edit the last row, and reject row ${listCapacity + 1}`, async () => {
  let conflict = false;
  const p = page({ap:false, handle:r => conflict && r.url === '/api/config' && r.body ? reply('自选已被修改', 409) : null});
  await p.pair(); const start = p.requests.length;
  assert.equal(Buffer.byteLength(longName), 63);
  for (let i = 0; i < lastSlot; ++i) {
    fillSecurity(p, watchRow(i)); await p.event('securityForm','submit',p.get('draftSecurity'));
    fillPosition(p, positionRow(i)); await p.event('pfForm','submit',p.get('draftPf'));
  }
  assert.equal(p.requests.length, start);
  fillSecurity(p, {...watchRow(lastSlot), name:longName + 'x'});
  await p.event('securityForm','submit',p.get('draftSecurity')); assert.match(p.get('watchMsg').textContent, /UTF-8/);
  fillPosition(p, {...positionRow(lastSlot), name:longName + 'x'});
  await p.event('pfForm','submit',p.get('draftPf')); assert.match(p.get('pfMsg').textContent, /UTF-8/);
  assert.equal(p.get('count').textContent, countLabel(lastSlot)); assert.equal(p.get('pfCount').textContent, countLabel(lastSlot));

  fillSecurity(p, watchRow(lastSlot)); await p.event('securityForm','submit',p.get('applySecurity'));
  fillPosition(p, positionRow(lastSlot)); p.get('pfAlsoWatch').checked = true;
  await p.event('pfForm','submit',p.get('applyPf'));
  assert.match(p.get('pfMsg').textContent, new RegExp(`持仓已同步.*自选已满 ${listCapacity}`));
  assert.deepEqual(p.requests.slice(start).map(r => r.url), ['/api/config', '/api/portfolio']);
  assert.equal(p.get('count').textContent, countLabel(listCapacity)); assert.equal(p.get('pfCount').textContent, countLabel(listCapacity));
  for (const immediate of [false, true]) {
    fillSecurity(p, watchRow(listCapacity)); await p.event('securityForm','submit',p.get(immediate ? 'applySecurity' : 'draftSecurity'));
    fillPosition(p, positionRow(listCapacity)); await p.event('pfForm','submit',p.get(immediate ? 'applyPf' : 'draftPf'));
    assert.equal(p.get('watchMsg').textContent, `自选上限为 ${listCapacity} 只。`);
    assert.equal(p.get('pfMsg').textContent, `持仓上限为 ${listCapacity} 只。`);
  }
  assert.equal(p.requests.length, start + 2);
  const editLast = list => menuRun(p, list, lastSlot, '编辑');
  editLast('list'); p.get('alias').value = '自选尾项'; conflict = true;
  await p.event('securityForm','submit',p.get('applySecurity')); assert.match(p.get('watchMsg').textContent, /草稿.*已被修改/);
  conflict = false; await p.event('saveWatch','click');
  const watchPatch = p.requests.at(-1).body;
  assert.equal(watchPatch.base.watch.length, listCapacity); assert.equal(watchPatch.set.watch.length, listCapacity);
  assert.equal(watchPatch.base.watch[lastSlot].name, longName); assert.equal(watchPatch.set.watch[lastSlot].name, '自选尾项');
  editLast('pfList'); p.get('pfAlias').value = '持仓尾项';
  await p.event('pfForm','submit',p.get('applyPf'));
  const pfPatch = p.requests.at(-1).body;
  assert.equal(pfPatch.base.items.length, listCapacity); assert.equal(pfPatch.set.items.length, listCapacity);
  assert.equal(pfPatch.base.items[lastSlot].name, longName); assert.equal(pfPatch.set.items[lastSlot].name, '持仓尾项');
  await p.event('reloadWatch','click'); await p.event('reloadPf','click');
  assert.equal(rowName(p.get('list').children[lastSlot]), '自选尾项');
  assert.equal(rowName(p.get('pfList').children[lastSlot]), '持仓尾项');
});

test('also-watch fills the last slot and synchronizes an existing unsaved watch without duplication', async () => {
  for (const alreadyDrafted of [false, true]) {
    const p = page({ap:false}); await p.pair();
    for (let i = 0; i < lastSlot; ++i) {
      fillSecurity(p, watchRow(i)); await p.event('securityForm','submit',p.get('draftSecurity'));
    }
    const row = positionRow(0);
    if (alreadyDrafted) { fillSecurity(p, row); await p.event('securityForm','submit',p.get('draftSecurity')); }
    fillPosition(p, row); p.get('pfAlsoWatch').checked = true;
    await p.event('pfForm','submit',p.get('applyPf'));
    const patch = p.requests.at(-1).body; assert.deepEqual(patch.base.watch, []);
    assert.equal(patch.set.watch.length, listCapacity); assert.equal(patch.set.watch[lastSlot].symbol, row.symbol);
    assert.equal(p.get('count').textContent, countLabel(listCapacity)); assert.equal(p.get('pfCount').textContent, countLabel(1));
  }
});

test(`full escaped backup imports, syncs and exports exactly; an oversized or ${listCapacity + 1}-row restore preserves the draft`, async () => {
  const p = page({ap:false}); await p.pair();
  const name = ' 股' + '"\\'.repeat(29) + ' ';
  assert.equal(Buffer.byteLength(name), 63);
  const backup = {items:Array.from({length:listCapacity}, (_, i) => ({...positionRow(i), name})), cash_cent:99999999900, privacy:1};
  const text = JSON.stringify(backup, null, 2).replace(/\\(["\\])/g, (_, c) => c === '"' ? '\\u0022' : '\\u005c');
  const box = p.get('pfBackupText'); assert.ok(text.length > 10000 && text.length <= box.maxLength);
  const start = p.requests.length; box.value = text; p.get('pfImport').onclick();
  assert.ok(p.get('pfMsg').textContent.includes(`已导入 ${listCapacity} 只持仓`)); assert.equal(p.requests.length, start);
  await p.event('savePf','click'); await p.event('reloadPf','click');
  const overCapacity = JSON.stringify({...backup, items:[...backup.items, positionRow(listCapacity)]});
  for (const [invalid, reason] of [[overCapacity, `持仓上限为 ${listCapacity} 只`], [text.padEnd(box.maxLength + 1), '备份文本过长']]) {
    box.value = invalid; p.get('pfImport').onclick(); assert.equal(p.get('pfMsg').textContent, `导入失败：${reason}`);
    p.get('pfExport').onclick(); assert.deepEqual(JSON.parse(box.value), backup);
  }
  box.value = text; p.get('pfImport').onclick(); await p.event('savePf','click');
  assert.deepEqual(p.requests.at(-1).body, {base:{items:backup.items}, set:{items:backup.items}});
});

test('quote lookup preserves the list and one sync writes drafts in page order', async () => {
  const p = page({ap:false, handle:r => r.url === '/api/preview' ? reply({name:marketIndex.name, price:12345.67, asof:1700000000}) : null});
  await p.pair();
  const start = p.requests.length;
  const configBodies = () => p.requests.slice(start).filter(r => r.url === '/api/config').map(r => r.body);

  fillSecurity(p, stock);
  await p.event('securityForm','submit',p.get('draftSecurity'));
  fillSecurity(p, marketIndex);
  await p.event('lookup','click');
  assert.match(p.get('preview').textContent, /12345\.67/);
  assert.deepEqual(p.requests.at(-1).body, {symbol:marketIndex.symbol});
  assert.deepEqual(p.get('list').children.map(rowName), [stock.name]);

  await p.event('securityForm','submit',p.get('draftSecurity'));
  menuRun(p, 'list', 1, '上移');
  assert.deepEqual(configBodies(), []);
  await p.event('saveWatch','click');
  assert.deepEqual(configBodies(), [{base:{watch:[]}, set:{watch:[marketIndex,stock]}}]);
});

test('explicit search discards older responses, fills, synchronizes and guards duplicates', async () => {
  let finishOld;
  const p = page({ap:false, handle: r => {
    if (r.url !== '/api/search') return;
    if (r.body.q === '迟到') return new Promise(resolve => { finishOld = resolve; });
    if (r.body.q === '故障') return reply('busy',503);
    return reply({source:r.body.q === '600519' ? 'local' : 'online',items:r.body.q === '无结果' ? [] : [stock]});
  }}); await p.pair();
  function search(q) { p.get('query').value = q; p.event('query','input'); return p.event('searchForm','submit'); }
  fillSecurity(p, marketIndex);
  await p.event('securityForm','submit',p.get('draftSecurity'));
  const old = search('迟到'); await search('600519'); finishOld(reply({source:'online',items:[]})); await old;
  assert.match(p.get('searchMsg').textContent,/本地/); p.get('candidates').children[0].onclick();
  assert.deepEqual(['market','code','alias'].map(id => p.get(id).value),['sh','600519','贵州茅台']); assert.equal(p.get('kind').selectedIndex,0);
  await p.event('securityForm','submit',p.get('applySecurity')); assert.deepEqual(p.requests.at(-1).body.set.watch,[marketIndex,stock]);
  await search('贵州'); p.get('candidates').children[0].onclick(); await p.event('securityForm','submit',p.get('applySecurity'));
  assert.match(p.get('watchMsg').textContent,/已在名单/); assert.equal(p.requests.filter(r => r.url === '/api/config' && r.body).length,1);
  await search('无结果'); assert.match(p.get('searchMsg').textContent,/没有匹配/);
  await search('故障'); assert.match(p.get('searchMsg').textContent,/服务暂不可用/);
});

async function submitWifi(p) { await p.pair(); p.get('ssid').value = '工作室'; p.get('pass').value = '12345678'; await p.event('wifiForm','submit'); await flush(); }
function checkProofRequest(r) {
  assert.equal(new URL(r.url).search,''); assert.equal(r.opts.mode,'cors'); assert.equal(r.opts.credentials,'omit');
  assert.equal(r.opts.redirect,'error'); assert.equal(r.opts.referrerPolicy,'no-referrer'); assert.equal(r.opts.headers,undefined); assert.equal(r.body,undefined);
}

test('lost AP or wrong device stays unconfirmed, confirmed failure allows retry', async () => {
  let status = 'lost';
  const p = page({handle:r => {
    if (r.url === '/api/handoff-status') {
      assert.deepEqual({...r.opts.headers},{'X-Handoff-Receipt':receipt});
      if (status === 'lost') throw Error('AP unavailable');
      return reply({on_ap:true, result:'failed', attempt:status === 'own failure' ? attempt : 'Z'.repeat(16), sta:previous});
    }
    if (r.url.endsWith('/api/handoff-ready')) { checkProofRequest(r); return reply({ready:true,attempt:'Z'.repeat(16),address:previous}); }
  }});
  await submitWifi(p); assert.equal(p.destinations.length,0); assert.match(p.get('wifiMsg').textContent,/尚未确认/);
  assert.match(p.get('manualLan').href,/\.local\/$/); assert.equal(p.get('manualIP').hidden,true);
  await p.get('checkLan').onclick(); await flush(); assert.equal(p.destinations.length,0);
  status = 'wrong'; await p.tick(2500); assert.ok(p.get('wifiFields').disabled);
  status = 'own failure'; await p.tick(2500); assert.equal(p.get('wifiFields').disabled,false);
  assert.match(p.get('wifiMsg').textContent,/连接失败/); assert.equal(p.get('ssid').value,'工作室');
  assert.equal(p.get('handoffTools').hidden,true); assert.equal(p.requests.filter(r => r.url === '/api/link').length,1);
});

test('matched AP receipt and matched anonymous LAN proof hand off only to the responding origin', async () => {
  let saved = false;
  const p = page({handle:r => {
    if (r.url === '/api/handoff-status') return reply({on_ap:true, attempt, result:saved ? 'saved' : 'testing', sta:saved ? current : previous});
    if (r.url === '/api/handoff-ack') { assert.deepEqual(r.body,{receipt}); assert.equal(r.opts.headers['X-Dashboard-Token'],undefined); throw Error('ack lost'); }
    if (r.url.endsWith('/api/handoff-ready')) {
      checkProofRequest(r); return reply({ready:saved && new URL(r.url).hostname === current, attempt, address:current});
    }
  }});
  await submitWifi(p); assert.equal(p.destinations.length,0);
  assert.deepEqual(p.requests.find(r => r.url === '/api/wifi').body,{ssid:'工作室',password:'12345678',handoff:true});
  saved = true; await p.tick(350); assert.deepEqual(p.destinations,[`http://${current}/#handoff=${ticket}`]);
  assert.equal(p.get('manualIP').href,`http://${current}/`); assert.equal(p.get('manualLan').href,`http://${host}/`);
  const postSubmit = p.requests.slice(p.requests.findIndex(r => r.url === '/api/wifi') + 1);
  assert.ok(postSubmit.every(r => !r.opts.headers?.['X-Dashboard-Token'] && !r.url.includes(ticket)));
});

test('a user-initiated check supersedes an in-flight probe and ignores its later result', async () => {
  const probes = [];
  const p = page({handle:r => {
    if (r.url.endsWith('/api/handoff-ready')) return new Promise(resolve => probes.push({r,resolve}));
  }});
  await submitWifi(p);
  const old = probes.splice(0); assert.equal(old.length,2);
  p.get('checkLan').onclick(); await flush();
  assert.ok(old.every(({r}) => r.opts.signal.aborted)); assert.equal(probes.length,2);
  p.get('checkLan').onclick(); assert.equal(probes.length,2);
  for (const {resolve} of old) resolve(reply({ready:true,attempt,address:previous}));
  await flush(); assert.equal(p.destinations.length,0);
  for (const {r,resolve} of probes) resolve(reply({ready:r.url.includes(host),attempt,address:current}));
  await flush(); assert.deepEqual(p.destinations,[`http://${host}/#handoff=${ticket}`]);
});

test('a missing acceptance is unconfirmed and no management credential is retried at the old IP', async () => {
  const p = page({handle:r => { if (r.url === '/api/wifi') throw Error('acceptance lost'); }});
  await submitWifi(p); assert.match(p.get('wifiMsg').textContent,/未收到受理确认/); assert.equal(p.get('repair').hidden,false);
  const count = p.requests.length; await p.get('retryLink').onclick(); assert.equal(p.requests.length,count);
  assert.equal(p.destinations.length,0); assert.equal(p.get('manualLan').href,`http://${host}/`);
});

test('expired attempts retain safe manual entries and stop using the old session', async () => {
  const p = page(); await submitWifi(p); p.setTime(300001); await p.get('checkLan').onclick();
  assert.equal(p.get('checkLan').hidden,true); assert.equal(p.get('repair').hidden,false); assert.match(p.get('wifiMsg').textContent,/过期/);
  const previousCount = p.requests.length; await p.get('retryLink').onclick(); assert.equal(p.requests.length,previousCount);
  p.get('repair').onclick(); assert.equal(p.get('pairPanel').hidden,false);
});

test('LAN redemption scrubs the fragment before any request and falls back to pairing on replay', async () => {
  for (const accepted of [true,false]) {
    const p = page({ap:false,hash:'#handoff='+ticket,handle:r => r.url === '/api/handoff' ? reply(accepted ? {token} : {},accepted ? 200 : 409) : null});
    await flush(); const first = p.requests[0]; assert.equal(first.hash,''); assert.equal(first.url,'/api/handoff');
    assert.deepEqual(first.body,{ticket}); assert.equal(first.opts.mode,'same-origin'); assert.equal(first.opts.headers['X-Dashboard-Token'],undefined);
    assert.equal(p.get('pairPanel').hidden,accepted); assert.equal(p.get('dashboard').hidden,!accepted);
    if (accepted) assert.match(p.get('connection').textContent,/配网成功/);
  }
});

test('portfolio CRUD, negative/zero cost, index rejection, diluted calculator, meta and JSON backup', async () => {
  const etf = {symbol:'sh510300', kind:2, name:'沪深300ETF'};
  const p = page({ap:false, handle:r => {
    if (r.url === '/api/search') return reply({source:'online', items:[marketIndex, etf]});
    if (r.url === '/api/preview') return reply({name:etf.name, price:3.95, asof:1700000000});
  }});
  await p.pair();
  assert.deepEqual(p.get('cfg-top').children.map(o => o.text), ['时钟', '大盘', '自选', '持仓']);

  // Search rejects index and accepts ETF
  p.get('pfQuery').value = '300';
  await p.event('pfSearchForm', 'submit');
  assert.equal(p.get('pfCandidates').children.length, 2);
  p.get('pfCandidates').children[0].onclick();
  assert.match(p.get('pfSearchMsg').textContent, /指数不可直接作为持仓/);
  p.get('pfCandidates').children[1].onclick();
  assert.equal(p.get('pfCode').value, '510300');
  assert.equal(p.get('pfKind').value, '2');

  // Preview + quick add + diluted-cost buy & sell (reaching negative cost)
  await p.event('pfLookup', 'click');
  assert.equal(p.get('pfCost').value, '3.950');
  p.get('pfShares').value = '1000';
  p.get('pfAdd500').onclick();
  assert.equal(p.get('pfShares').value, '1500');
  p.get('pfCost').value = '10';
  p.get('pfCalcSide').value = 'sell';
  p.get('pfCalcQty').value = '1000';
  p.get('pfCalcPx').value = '16';
  p.setTime(1700000000000);
  p.get('pfCalcApply').onclick();
  // (1500*10 - 1000*16) / 500 = -2
  assert.equal(p.get('pfShares').value, '500');
  assert.equal(p.get('pfCost').value, '-2');

  // Save & sync with optional also-watch
  p.get('pfAlsoWatch').checked = true;
  await p.event('pfForm', 'submit', p.get('applyPf'));
  const pfPost = p.requests.find(r => r.url === '/api/portfolio' && r.body);
  assert.deepEqual(pfPost.body, {
    base:{items:[]},
    set:{items:[{symbol:'sh510300', name:'沪深300ETF', kind:2, shares:500, cost_milli:-20000}]}
  });
  const watchPost = p.requests.find(r => r.url === '/api/config' && r.body?.set?.watch);
  assert.deepEqual(watchPost.body.set.watch, [etf]);

  // Cash & privacy sync
  p.get('pfCash').value = '12345.67';
  p.get('pfPrivacy').checked = true;
  await p.event('pfMetaForm', 'submit');
  assert.deepEqual(p.requests.at(-1).body, {base:{cash_cent:0, privacy:0}, set:{cash_cent:1234567, privacy:1}});

  // Export & import backup (rejects index, accepts zero cost)
  p.get('pfExport').onclick();
  const exported = JSON.parse(p.get('pfBackupText').value);
  assert.equal(exported.items.length, 1);
  assert.equal(exported.cash_cent, 1234567);
  assert.equal(exported.privacy, 1);

  p.get('pfBackupText').value = JSON.stringify({items:[{symbol:'sh000001', name:'上证指数', kind:1, shares:100, cost_milli:10000}]});
  p.get('pfImport').onclick();
  assert.match(p.get('pfMsg').textContent, /导入失败/);
  p.get('pfCode').value = '000001'; p.get('pfMarket').value = 'sh'; p.get('pfKind').value = '0';
  await p.event('pfForm', 'submit', p.get('draftPf'));
  assert.match(p.get('pfMsg').textContent, /指数不可直接作为持仓/);

  p.get('pfBackupText').value = JSON.stringify({items:[{symbol:'sh600519', name:'贵州茅台', kind:0, shares:100, cost_milli:0}], cash_cent:0, privacy:0});
  p.get('pfImport').onclick();
  assert.match(p.get('pfMsg').textContent, /已导入 1 只持仓/);
  await p.event('savePf', 'click');
  const lastPfPost = p.requests.filter(r => r.url === '/api/portfolio' && r.body).at(-1);
  assert.equal(lastPfPost.body.set.items[0].cost_milli, 0);
  assert.equal(lastPfPost.body.set.cash_cent, 0);
  assert.equal(lastPfPost.body.set.privacy, 0);
  await p.event('reloadPf', 'click');
  assert.equal(Number(p.get('pfCash').value), 0);
  assert.equal(p.get('pfPrivacy').checked, false);
});

test('editing retains four cost decimals and only financial changes request a new device timestamp', async () => {
  const p = page({ap:false}); await p.pair();
  const row = {...stock, shares:135, cost_milli:1251234, updated_at:1710000000};
  p.get('pfBackupText').value = JSON.stringify({items:[row]});
  p.get('pfImport').onclick(); await p.event('savePf', 'click');
  const edit = () => menuRun(p, 'pfList', 0, '编辑');
  edit(); assert.equal(p.get('pfCost').value, '125.1234');
  p.get('pfAlias').value = '别名'; await p.event('pfForm', 'submit', p.get('applyPf'));
  assert.deepEqual(p.requests.at(-1).body.set.items, [{...row, name:'别名'}]);
  edit(); p.setTime(1720000000000); p.get('pfShares').value = '136';
  await p.event('pfForm', 'submit', p.get('applyPf'));
  const patch = p.requests.at(-1).body;
  assert.equal(patch.base.items[0].updated_at, row.updated_at);
  assert.equal(patch.set.items[0].cost_milli, 1251234);
  assert.equal(patch.set.items[0].updated_at, undefined);
  p.get('pfExport').onclick();
  assert.equal(JSON.parse(p.get('pfBackupText').value).items[0].updated_at, 1720000000);
});

test('a conflicting restore keeps items and account settings together in the draft', async () => {
  let conflict = true;
  const p = page({ap:false, handle:r => conflict && r.url === '/api/portfolio' && r.body ? reply('持仓已被修改', 409) : null});
  await p.pair();
  const backup = {items:[{...stock, shares:105, cost_milli:-12501, updated_at:0}], cash_cent:12345, privacy:1};
  p.get('pfBackupText').value = JSON.stringify(backup); p.get('pfImport').onclick();
  await p.event('savePf', 'click');
  assert.match(p.get('pfMsg').textContent, /草稿.*已被修改/);
  assert.deepEqual(p.requests.at(-1).body, {base:{items:[], cash_cent:0, privacy:0}, set:backup});
  p.get('pfExport').onclick(); assert.deepEqual(JSON.parse(p.get('pfBackupText').value), backup);
  p.get('pfBackupText').value = JSON.stringify({...backup, items:[], cash_cent:-1}); p.get('pfImport').onclick();
  assert.match(p.get('pfMsg').textContent, /导入失败/);
  conflict = false; await p.event('savePf', 'click'); await p.event('reloadPf', 'click');
  p.get('pfExport').onclick(); assert.deepEqual(JSON.parse(p.get('pfBackupText').value), backup);
});

test('saving cash picks up device privacy changes without losing unsaved holdings', async () => {
  const p = page({ap:false, handle:r => r.url === '/api/portfolio' && r.body?.set.cash_cent === 2500 ?
    reply({items:[], cash_cent:2500, privacy:1}) : null});
  await p.pair();
  const draft = {...stock, shares:100, cost_milli:123456, updated_at:0};
  p.get('pfBackupText').value = JSON.stringify({items:[draft]}); p.get('pfImport').onclick();
  p.get('pfCash').value = '25'; await p.event('pfMetaForm','submit');
  assert.deepEqual(p.requests.at(-1).body, {base:{cash_cent:0}, set:{cash_cent:2500}});
  assert.equal(p.get('pfPrivacy').checked, true);
  p.get('pfExport').onclick();
  assert.deepEqual(JSON.parse(p.get('pfBackupText').value), {items:[draft], cash_cent:2500, privacy:1});
});

test('watch picker follows drafts and a different symbol invalidates its quote in the valuation preview', async () => {
  const p = page({ap:false, handle:r => r.url === '/api/preview' ? reply(r.body.symbol === stock.symbol ? {price:12.34, name:stock.name} : {}) : null});
  await p.pair(); fillSecurity(p, stock); await p.event('securityForm','submit',p.get('draftSecurity'));
  p.get('pfPickWatch').onclick(); assert.equal(p.get('pfCode').value, '600519');
  p.get('pfShares').value = '100'; p.get('pfCost').value = '10';
  await p.event('pfLookup', 'click'); assert.match(p.get('pfPreview').textContent, /1234\.00/);
  p.get('pfShares').value = ''; await p.event('pfForm', 'input', undefined, p.get('pfShares'));
  assert.doesNotMatch(p.get('pfPreview').textContent, /1234\.00/);
  p.get('pfShares').value = '100'; p.get('pfCode').value = '600000';
  await p.event('pfForm', 'input', undefined, p.get('pfCode'));
  assert.doesNotMatch(p.get('pfPreview').textContent, /12\.34|按现价/);
  await p.event('pfLookup', 'click'); assert.match(p.get('pfPreview').textContent, /预计投入成本.*暂无报价/);
});

const valuation = {quoted:2, asof:1796176800, market_value_cent:15226500, pnl_cent:282500, pnl_bp:189, today_pnl_cent:151900,
  today_bp:76, today_valid:true, estimated:false, weight_bp:7528};
const holdings = [{...stock, shares:100, cost_milli:14523000, updated_at:0},
  {symbol:'sh510300', kind:2, name:'沪深300ETF', shares:1000, cost_milli:42100, updated_at:0}];

test('tabs switch panes; the holdings tab polls the valuation endpoint without touching the draft', async () => {
  let summaryCalls = 0, pnl = [287600, -5100];
  const p = page({ap:false, handle:r => {
    if (r.url === '/api/portfolio') return reply({items:holdings, cash_cent:5000000, privacy:0});
    if (r.url === '/api/portfolio/summary') {
      summaryCalls++;
      return reply({summary:{...valuation, count:2, cash_cent:5000000}, positions:holdings.map((row, i) => ({...row, pnl_cent:pnl[i]})).reverse()});
    }
  }});
  await p.pair();
  assert.deepEqual(['watch','portfolio','settings','wifi'].map(id => p.get(id).hidden), [false, true, true, true]);
  assert.equal(p.get('tabbar').hidden, false); assert.equal(p.get('tab-watch').className, 'on');
  assert.equal(p.get('pfSummary').hidden, true);
  assert.equal(summaryCalls, 0);
  p.get('tab-portfolio').onclick(); await p.tick(0);
  assert.deepEqual(['watch','portfolio','settings','wifi'].map(id => p.get(id).hidden), [true, false, true, true]);
  assert.equal(p.get('tab-portfolio').className, 'on'); assert.equal(p.get('tab-watch').className, '');
  assert.equal(summaryCalls, 1);
  assert.equal(p.requests.at(-1).url, '/api/portfolio/summary');
  assert.equal(p.requests.at(-1).opts.headers['X-Dashboard-Token'], token);
  assert.equal(p.get('pfSummary').hidden, false);
  assert.equal(p.get('sumMv').textContent, '152,265.00');
  assert.equal(p.get('sumDayText').textContent, '▲ +1,519.00'); assert.equal(p.get('sumDayPct').textContent, '+0.76%');
  assert.equal(p.get('sumDayNote').textContent, '今日');
  assert.match(p.get('sumTime').textContent, /2026.*12.*2.*10:00/);
  assert.equal(p.get('sumPnl').textContent, '+2,825'); assert.equal(p.get('sumPnl').className, 'up');
  assert.equal(p.get('sumPnlPct').textContent, '▲ +1.89%');
  assert.equal(p.get('sumCash').textContent, '50,000'); assert.equal(p.get('sumWeight').textContent, '75.3%');
  assert.equal(p.get('sumCount').textContent, '报价 2/2');
  assert.equal(p.get('sumMeterFill').style.width, '75.28%');
  assert.equal(rowPnl(p.get('pfList').children[0]), '▲ +2,876'); assert.equal(rowPnl(p.get('pfList').children[1]), '▼ -51.00');
  const firstRow = p.get('pfList').children[0];
  await p.tick(30000);
  assert.equal(p.get('pfList').children[0], firstRow);
  // an unsaved draft survives the refresh and its changed row drops the stale valuation
  p.get('pfBackupText').value = JSON.stringify({items:[{...stock, shares:7, cost_milli:1, updated_at:0}]});
  p.get('pfImport').onclick();
  pnl = [300000, -20000];
  await p.tick(30000);
  assert.equal(summaryCalls, 3);
  assert.equal(p.get('pfCount').textContent, '1 / 30');
  assert.equal(rowPnl(p.get('pfList').children[0]), '待报价');
  assert.equal(p.get('pfState').className, 'dock-state dirty');

  p.get('tab-settings').onclick();
  await p.tick(15000);                      // the regular link poll must not fetch a valuation
  assert.equal(summaryCalls, 3);
  await assert.rejects(p.tick(30000));      // and the holdings poll is gone
});

test('a portfolio without quotes keeps the summary card on placeholders', async () => {
  const p = page({ap:false, handle:r => {
    if (r.url === '/api/portfolio') return reply({items:[holdings[0]], cash_cent:0, privacy:0});
    if (r.url === '/api/portfolio/summary') return reply({summary:{quoted:0, count:1, asof:0, cash_cent:0, market_value_cent:0,
      pnl_cent:0, pnl_bp:null, today_pnl_cent:0, today_bp:null, today_valid:false, estimated:false, weight_bp:null}, positions:[]});
  }});
  await p.pair(); p.get('tab-portfolio').onclick(); await p.tick(0);
  assert.equal(p.get('pfSummary').hidden, false);
  assert.equal(p.get('sumMv').textContent, '—'); assert.equal(p.get('sumDayText').textContent, '今日 —');
  assert.equal(p.get('sumDayNote').textContent, '待报价'); assert.equal(p.get('sumWeight').textContent, '—');
  assert.equal(p.get('sumCount').textContent, '报价 0/1');
  assert.equal(rowPnl(p.get('pfList').children[0]), '待报价');
});

test('device valuations never travel back in a patch or a backup', async () => {
  const p = page({ap:false, handle:r => {
    if (r.url === '/api/portfolio' && !r.body) return reply({items:[holdings[0]], cash_cent:0, privacy:0});
    if (r.url === '/api/portfolio/summary') return reply({summary:{...valuation, cash_cent:0, count:1}, positions:[{...holdings[0], pnl_cent:287600}]});
  }});
  await p.pair(); p.get('tab-portfolio').onclick(); await p.tick(0);
  p.get('pfExport').onclick();
  assert.deepEqual(JSON.parse(p.get('pfBackupText').value).items, [{symbol:stock.symbol, name:stock.name, kind:0, shares:100, cost_milli:14523000, updated_at:0}]);
  p.get('pfBackupText').value = JSON.stringify({items:[{...stock, shares:50, cost_milli:1, updated_at:0}]});
  p.get('pfImport').onclick(); await p.event('savePf','click');
  assert.equal('pnl_cent' in p.requests.at(-1).body.set.items[0], false);
});

test('row menu edits, reorders and deletes, and the dock reports unsaved changes', async () => {
  const p = page({ap:false}); await p.pair();
  assert.equal(p.get('watchState').textContent, '已同步'); assert.equal(p.get('watchState').className, 'dock-state');
  for (const row of [stock, marketIndex, {symbol:'sh510300', kind:2, name:'沪深300ETF'}]) {
    fillSecurity(p, row); await p.event('securityForm','submit',p.get('draftSecurity'));
  }
  assert.equal(p.get('watchState').textContent, '有更改未同步'); assert.equal(p.get('watchState').className, 'dock-state dirty');
  const actions = openMenu(p, 'list', 0);
  assert.equal(p.get('sheetTitle').textContent, '贵州茅台 · SH600519');
  assert.deepEqual(actions.map(b => b.textContent), ['编辑', '上移', '下移', '从自选删除']);
  assert.equal(actions[1].disabled, true); assert.equal(actions[2].disabled, false);
  assert.equal(p.get('scrim').hidden, false);
  p.get('scrim').onclick(); assert.equal(p.get('sheet').hidden, true); assert.equal(p.get('scrim').hidden, true);
  assert.equal(openMenu(p, 'list', 2)[2].disabled, true);
  menuRun(p, 'list', 2, '上移');
  assert.deepEqual(p.get('list').children.map(rowName), ['贵州茅台', '沪深300ETF', '深证成指']);
  assert.match(p.get('watchMsg').textContent, /顺序已调整/);
  menuRun(p, 'list', 0, '编辑');
  assert.equal(p.get('securityTitle').textContent, '编辑第 1 只证券');
  assert.equal(p.get('cancelEdit').hidden, false); assert.equal(p.get('alias').value, '贵州茅台');
  p.get('cancelEdit').onclick(); assert.equal(p.get('cancelEdit').hidden, true);
  menuRun(p, 'list', 1, '从自选删除');
  assert.deepEqual(p.get('list').children.map(rowName), ['贵州茅台', '深证成指']);
  p.get('list').children[1].children[1].onclick();            // tapping the row itself edits it
  assert.equal(p.get('alias').value, '深证成指');
  p.get('cancelEdit').onclick();
  await p.event('saveWatch','click');
  assert.equal(p.get('watchState').textContent, '已同步');
  assert.deepEqual(p.requests.at(-1).body.set.watch, [stock, marketIndex]);
});

test('the pairing code paints its four boxes and clears for the next session', async () => {
  const p = page();
  assert.deepEqual([1,2,3,4].map(i => p.get('pairBox' + i).textContent), ['', '', '', '']);
  p.get('pairCode').value = '482'; await p.event('pairCode', 'input');
  assert.deepEqual([1,2,3,4].map(i => p.get('pairBox' + i).textContent), ['4', '8', '2', '']);
  assert.deepEqual([1,2,3,4].map(i => p.get('pairBox' + i).className), ['filled', 'filled', 'filled', '']);
  await p.pair();
  assert.equal(p.get('pairCode').value, ''); assert.equal(p.get('pairBox1').textContent, '');
  assert.equal(p.get('tabbar').hidden, true);                  // the setup AP only offers Wi-Fi
  assert.equal(p.get('dashboard').hidden, true); assert.equal(p.get('wifi').hidden, false);
});


test('a hidden page stops polling and ignores a late valuation, even a late 401', async () => {
  let finish, calls = 0;
  const p = page({ap:false, handle:r => {
    if (r.url === '/api/portfolio/summary') {
      calls++;
      if (calls === 1) return new Promise(resolve => { finish = resolve; });
      return reply({summary:{...valuation, count:2, cash_cent:25, today_bp:0, pnl_bp:0, weight_bp:0}, positions:[]});
    }
  }});
  await p.pair(); p.get('tab-portfolio').onclick();
  const pending = p.tick(0); await flush();
  const old = p.requests.at(-1);
  assert.equal(old.url, '/api/portfolio/summary');
  p.get('tab-portfolio').onclick(); await assert.rejects(p.tick(0));
  p.hide(true); assert.equal(old.opts.signal.aborted, true); await assert.rejects(p.tick(30000));
  p.hide(false); await p.tick(0);
  assert.equal(p.get('sumWeight').textContent, '0.0%'); assert.equal(p.get('sumDayPct').textContent, '0.00%');
  assert.match(p.get('sumPnlPct').textContent, /0.00%/);
  finish(reply('expired',401)); await pending;
  assert.equal(p.get('dashboard').hidden, false); assert.equal(p.get('sumCash').textContent, '0.25');
  assert.equal(calls, 2);
});

test('errors for an initially hidden quote box are visible and do not send invalid symbols', async () => {
  const p = page({ap:false}); await p.pair(); const start = p.requests.length;
  await p.event('lookup','click');
  assert.equal(p.get('preview').hidden, false); assert.match(p.get('preview').textContent, /六位/);
  assert.equal(p.requests.length, start);
});
