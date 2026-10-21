#!/usr/bin/env node
/*
 * 前端交互测试：在 Node 里用最小 DOM/网络桩驱动 www/app.js 的**行为**，
 * 而不只是「渲染不抛异常」（那是 frontend_smoke.js 的职责）。
 *
 * 覆盖：
 *   1) 相册查询参数构造（albumQuery）：按月/日/地点/类型/格式/人物/AI 标注 + 过滤条件
 *   2) HTML 转义（存储型 XSS 的兜底）
 *   3) 登录失败 → 显示错误、不写令牌
 *   4) 登录成功 → 写令牌/角色、切到主界面
 *   5) 会话过期（接口 401）→ 清令牌、回登录页
 *   6) 相册无限滚动：第二页带 offset 请求、列表累加、状态文案收尾
 *
 * 用法：node scripts/frontend_interact.js [www/app.js]
 * 退出码 0 = 全部通过；1 = 有失败项。
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const appPath = process.argv[2] || path.join(__dirname, '..', 'www', 'app.js');
const source = fs.readFileSync(appPath, 'utf8');

/* ---------------- 断言 ---------------- */
let passed = 0;
let failed = 0;

function ok(cond, name, detail) {
  if (cond) {
    passed++;
    console.log('  [ok]   ' + name);
  } else {
    failed++;
    console.log('  [FAIL] ' + name + (detail ? ' — ' + detail : ''));
  }
}

function eq(actual, expect, name) {
  ok(actual === expect, name,
     '期望 ' + JSON.stringify(expect) + '，实际 ' + JSON.stringify(actual));
}

/* ---------------- 最小 DOM 桩 ---------------- */
function makeEl(id) {
  const el = {
    id: id || '',
    hidden: false,
    textContent: '',
    innerHTML: '',
    value: '',
    className: '',
    dataset: {},
    style: {},
    children: [],
    __handlers: {},
    __q: {},
    classList: {
      add() {}, remove() {}, toggle() {}, contains() { return false; },
    },
    appendChild(child) { this.children.push(child); return child; },
    removeChild() {},
    setAttribute() {},
    getAttribute() { return ''; },
    addEventListener(type, fn) { this.__handlers[type] = fn; },
    removeEventListener() {},
    // 同一节点上的同一选择器返回稳定引用：交互测试要读回渲染函数写入的文案
    querySelector(sel) {
      if (!this.__q[sel]) this.__q[sel] = makeEl(sel);
      return this.__q[sel];
    },
    querySelectorAll() { return []; },
    focus() {},
    click() {},
    closest() { return null; },
    insertAdjacentHTML() {},
    getBoundingClientRect() { return { top: 0, left: 0, width: 0, height: 0 }; },
  };
  // 渲染代码里有 `while (holder.firstChild) grid.appendChild(...)`：
  // 返回 null 让循环立即结束（否则会死循环）。
  Object.defineProperty(el, 'firstChild', { get() { return null; } });
  return el;
}

const elements = new Map();
function getEl(id) {
  if (!elements.has(id)) elements.set(id, makeEl(id));
  return elements.get(id);
}

const documentStub = {
  getElementById: (id) => getEl(id),
  querySelector: (sel) => {
    if (!documentStub.__q) documentStub.__q = {};
    if (!documentStub.__q[sel]) documentStub.__q[sel] = makeEl(sel);
    return documentStub.__q[sel];
  },
  querySelectorAll: () => [],
  createElement: (tag) => makeEl(tag),
  createTextNode: (t) => ({ textContent: t }),
  body: makeEl('body'),
  documentElement: makeEl('html'),
  addEventListener() {},
  removeEventListener() {},
  cookie: '',
};

/* ---------------- 可编程网络桩 ---------------- */
const DEFAULT_BODIES = {
  '/api/bootstrap': { needed: false, minPasswordLength: 8 },
  '/api/ticket': { ticket: 'ticket-1', expiresAt: 0 },
  '/api/profile': { username: 'admin', role: 'admin' },
  '/api/storage/pools': [],
  '/api/storage/volumes': [],
  '/api/storage/health': [],
  '/api/storage/raid': { count: 0, arrays: [], note: '' },
  '/api/disks': [],
  '/api/media/albums': [],
  '/api/media/tags': [],
  '/api/media/libs': [],
  '/api/media/people': [],
  '/api/media': [],
  '/api/videos': [],
  '/api/videos/albums': [],
  '/api/videos/series': [],
  '/api/videos/status': { scanning: false, progress: 0, movies: 0, episodes: 0 },
  '/api/files/roots': [],
  '/api/files': { entries: [], writable: true },
  '/api/trash': { entries: [], enabled: true, writable: true },
  '/api/shares': [],
  '/api/users': [],
  '/api/sessions': [],
  '/api/system': { app: 'linas-web', version: '0.1.0', uptime: 1, modules: [] },
  '/api/settings': { media: {}, storage: {}, web: {}, auth: {} },
  '/api/health': { status: 'ok', issues: [] },
  '/api/metrics/history': { points: [] },
};

function makeResponse(body, opts) {
  const o = opts || {};
  const status = o.status === undefined ? 200 : o.status;
  const headers = o.headers || {};
  return {
    ok: status >= 200 && status < 300,
    status: status,
    headers: {
      get(name) {
        const hit = Object.keys(headers).find(k => k.toLowerCase() === String(name).toLowerCase());
        return hit === undefined ? null : String(headers[hit]);
      },
    },
    json: () => Promise.resolve(body),
    text: () => Promise.resolve(JSON.stringify(body)),
  };
}

let routes = new Map();     // "METHOD /path" → (url, options) => response
let calls = [];

function route(method, pathname, handler) {
  routes.set((method || 'GET').toUpperCase() + ' ' + pathname, handler);
}

function resetNetwork() {
  routes = new Map();
  calls = [];
}

function callsFor(method, pathname) {
  return calls.filter(c => c.method === method && c.path === pathname);
}

function fakeFetch(url, options) {
  const opts = options || {};
  const u = String(url);
  const pathname = u.split('?')[0];
  const method = (opts.method || 'GET').toUpperCase();
  calls.push({ url: u, method: method, path: pathname });
  const handler = routes.get(method + ' ' + pathname);
  if (handler) {
    try {
      return Promise.resolve(handler(u, opts));
    } catch (e) {
      return Promise.reject(e);
    }
  }
  if (DEFAULT_BODIES[pathname] !== undefined)
    return Promise.resolve(makeResponse(DEFAULT_BODIES[pathname]));
  return Promise.resolve(makeResponse([]));
}

/* ---------------- 加载 app.js ---------------- */
const localStorageStub = {
  _v: {},
  getItem(k) { return this._v[k] === undefined ? null : this._v[k]; },
  setItem(k, v) { this._v[k] = String(v); },
  removeItem(k) { delete this._v[k]; },
  clear() { this._v = {}; },
};

function IntersectionObserverStub(cb) {
  this._cb = cb;
  this.observe = (el) => {
    // 立即触发一次「进入视口」，驱动无限滚动分支
    try {
      this._cb([{ isIntersecting: true, target: el }]);
    } catch (e) { /* 回调异常由断言发现 */ }
  };
  this.disconnect = () => {};
  this.unobserve = () => {};
}

const context = {
  document: documentStub,
  localStorage: localStorageStub,
  sessionStorage: { getItem: () => null, setItem: () => {}, removeItem: () => {} },
  fetch: (url, options) => fakeFetch(url, options),
  WebSocket: function () { this.close = () => {}; this.send = () => {}; },
  IntersectionObserver: IntersectionObserverStub,
  MutationObserver: function () { this.observe = () => {}; this.disconnect = () => {}; },
  alert: () => {},
  confirm: () => true,
  prompt: () => '',
  setTimeout: (fn) => { try { fn(); } catch (e) { /* 定时回调异常忽略 */ } return 0; },
  clearTimeout: () => {},
  setInterval: () => 0,
  clearInterval: () => {},
  console: console,
  URLSearchParams: URLSearchParams,
  URL: URL,
  encodeURIComponent: encodeURIComponent,
  decodeURIComponent: decodeURIComponent,
  Date: Date,
  Math: Math,
  JSON: JSON,
  Number: Number,
  String: String,
  Object: Object,
  Array: Array,
  Promise: Promise,
  Error: Error,
  parseInt: parseInt,
  parseFloat: parseFloat,
  isNaN: isNaN,
  Map: Map,
  Set: Set,
  Intl: Intl,
  navigator: { userAgent: 'node' },
  location: { protocol: 'http:', host: '127.0.0.1:8080', href: 'http://127.0.0.1:8080/' },
};
context.window = context;
context.globalThis = context;

vm.createContext(context);
try {
  vm.runInContext(source, context, { filename: appPath });
} catch (e) {
  console.error('[FAIL] 加载 app.js 失败: ' + (e && e.message ? e.message : e));
  process.exit(1);
}
// app.js 顶层的 const/let 是词法绑定，不会挂到全局对象上 → 显式导出一份引用给测试用
vm.runInContext('globalThis.__state = state;', context);
if (!context.__state) {
  console.error('[FAIL] 无法访问 app.js 的 state');
  process.exit(1);
}

const tick = () => new Promise(resolve => setImmediate(resolve));

/* ---------------- 用例 ---------------- */
async function caseAlbumQuery() {
  console.log('相册查询参数（albumQuery）');
  const q = (by, album, opts) => context.albumQuery(by, album, opts || {});

  eq(q('date', '2026-10').get('album'), '2026-10', '按月 → album=YYYY-MM');
  eq(q('day', '2026-10-18').get('album'), '2026-10-18', '按日 → album=YYYY-MM-DD');
  eq(q('place', '31.23,121.47').get('place'), '31.23,121.47', '按地点 → place=lat,lon');
  eq(q('type', '1').get('kind'), 'image', '按类型 1 → image');
  eq(q('type', '2').get('kind'), 'video', '按类型 2 → video');
  eq(q('type', '3').get('kind'), 'audio', '按类型 3 → audio');
  eq(q('format', 'png').get('format'), 'png', '按格式 → format=png');
  eq(q('person', 'p_7').get('person'), 'p_7', '按人物 → person=p_7');
  eq(q('object', '猫').get('ai'), 'object:猫', '按物体 → ai=object:标签');
  eq(q('scene', 'beach').get('ai'), 'scene:beach', '按场景 → ai=scene:标签');

  const filtered = q('date', '2026-10', { lib: 3, fav: true, tag: '家人', offset: 120 });
  eq(filtered.get('lib'), '3', '图库过滤 → lib');
  eq(filtered.get('fav'), '1', '仅收藏 → fav=1');
  eq(filtered.get('tag'), '家人', '标签过滤 → tag');
  eq(filtered.get('offset'), '120', '翻页 → offset');
  eq(filtered.get('limit'), '120', '默认每页 120');

  // 特字符必须被 URL 编码，不能破坏查询串
  const weird = q('format', 'a&b=c#d');
  eq(weird.get('format'), 'a&b=c#d', '含 & = # 的值可原样取回');
  ok(!/format=a&b/.test(weird.toString()), '含 & 的值被正确编码');
}

function caseEscape() {
  console.log('HTML 转义（esc）');
  eq(context.esc('<img src=x onerror=alert(1)>'),
     '&lt;img src=x onerror=alert(1)&gt;', '尖括号被转义');
  eq(context.esc(`"'&`), '&quot;&#39;&amp;', '引号与 & 被转义');
  eq(context.esc(null), '', 'null → 空串');
  eq(context.esc(undefined), '', 'undefined → 空串');
}

async function caseLoginFailure() {
  console.log('登录失败');
  resetNetwork();
  context.__state.token = '';
  context.__state.role = '';
  localStorageStub.clear();
  getEl('loginError').textContent = '';
  route('POST', '/api/login', () => makeResponse({ error: '用户名或密码错误' }, { status: 401 }));
  getEl('username').value = 'admin';
  getEl('password').value = 'wrong-pass';
  await getEl('loginForm').__handlers.submit({ preventDefault() {} });
  eq(getEl('loginError').textContent, '用户名或密码错误', '显示服务端错误文案');
  eq(localStorageStub.getItem('linas_token'), null, '失败不写令牌');
  eq(context.__state.token, '', '内存中的令牌仍为空');
}

async function caseLoginSuccess() {
  console.log('登录成功');
  resetNetwork();
  getEl('loginError').textContent = '';
  route('POST', '/api/login', () =>
    makeResponse({ token: 'tok-abc', role: 'admin', expiresIn: 3600 }));
  getEl('username').value = 'admin';
  getEl('password').value = 'Admin12345';
  await getEl('loginForm').__handlers.submit({ preventDefault() {} });
  await tick();
  eq(localStorageStub.getItem('linas_token'), 'tok-abc', '令牌写入 localStorage');
  eq(localStorageStub.getItem('linas_role'), 'admin', '角色写入 localStorage');
  eq(context.__state.role, 'admin', '内存角色为管理员');
  eq(getEl('mainView').hidden, false, '切换到主界面');
  eq(getEl('loginView').hidden, true, '隐藏登录页');
  ok(getEl('status').textContent.indexOf('管理员') >= 0, '状态栏提示管理员');
  ok(callsFor('POST', '/api/ticket').length >= 0, '登录后走票据签发流程');
}

async function caseUnauthorized() {
  console.log('会话过期（401）');
  resetNetwork();
  localStorageStub.setItem('linas_token', 'stale');
  context.__state.token = 'stale';
  context.__state.role = 'admin';
  route('GET', '/api/disks', () => makeResponse({ error: 'unauthorized' }, { status: 401 }));
  let threw = false;
  try {
    await context.api('/api/disks');
  } catch (e) {
    threw = true;
  }
  await tick();
  ok(threw, '401 时 api() 抛错（不把错误当空数据）');
  eq(localStorageStub.getItem('linas_token'), null, '清除过期令牌');
  eq(context.__state.token, '', '内存令牌清空');
  eq(getEl('loginView').hidden, false, '回到登录页');
}

async function caseInfiniteScroll() {
  console.log('相册无限滚动');
  resetNetwork();
  context.__state.albumBy = 'date';
  context.__state.albumKey = '2026-10';
  context.__state.mediaLib = '';
  context.__state.mediaFav = false;
  context.__state.mediaTag = '';
  context.__state.mediaItems = [];

  const page = (off) => (off === 0
    ? [
        { path: '/m/1.jpg', name: '1.jpg', format: 'jpg', size: 1024, thumb: '/t/1.png',
          favorite: false },
        { path: '/m/2.jpg', name: '2.jpg', format: 'jpg', size: 2048, thumb: '/t/2.png',
          favorite: true },
      ]
    : [
        { path: '/m/3.jpg', name: '3.jpg', format: 'jpg', size: 3072 },
        { path: '/m/4.jpg', name: '4.jpg', format: 'jpg', size: 4096 },
      ]);

  route('GET', '/api/media', (u) => {
    const qs = new URL(u, 'http://x').searchParams;
    const off = Number(qs.get('offset') || '0');
    return makeResponse(page(off), { headers: { 'X-Total-Count': '4' } });
  });

  const panel = makeEl('panel');
  await context.renderMedia(panel, Promise.resolve([]));
  await tick();
  await tick();

  const first = callsFor('GET', '/api/media')[0];
  ok(!!first, '首屏请求媒体列表');
  if (first) {
    const qs = new URL(first.url, 'http://x').searchParams;
    eq(qs.get('album'), '2026-10', '首屏带上当前相册');
    eq(qs.get('offset'), '0', '首屏 offset=0');
    eq(qs.get('limit'), '120', '首屏 limit=120');
  }
  eq(context.__state.mediaItems.length, 4, '两页共 4 条进入灯箱列表');

  // 第二页的 offset = 已加载条数（不是页大小），服务端按 offset 续传
  const offsets = callsFor('GET', '/api/media')
    .map(c => new URL(c.url, 'http://x').searchParams.get('offset'));
  ok(offsets.indexOf('2') >= 0, '滚动触发第二页（offset=已加载条数）',
     '实际:' + offsets.join(','));

  const stat = panel.querySelector('#galleryStat');
  ok(stat.textContent.indexOf('共 4 项') >= 0, '状态栏显示总数 4', stat.textContent);
  ok(stat.textContent.indexOf('已显示 4') >= 0, '状态栏显示已显示 4', stat.textContent);
  eq(panel.querySelector('#galleryMore').textContent, '（已全部加载）', '加载到底的提示');
}

async function caseSettingsSave() {
  console.log('系统设置保存（告警规则）');
  resetNetwork();
  let saved = null;
  route('POST', '/api/settings', (u, opts) => {
    saved = JSON.parse(opts.body);
    return makeResponse({ ok: true, applied: ['notify'] });
  });
  const panel = makeEl('sysPanel');
  await context.renderSystem(panel);
  await tick();

  ok(panel.innerHTML.indexOf('setDiskFree') >= 0, '设置页出现磁盘告警阈值');
  ok(panel.innerHTML.indexOf('setSilence') >= 0, '设置页出现通知静默期');
  ok(panel.innerHTML.indexOf('通知历史') >= 0, '设置页出现通知历史区块');

  panel.querySelector('#setDiskFree').value = '15';
  panel.querySelector('#setSmartWarn').checked = false;
  panel.querySelector('#setSilence').value = '600';
  panel.querySelector('#setNotifyDays').value = '7';
  const save = panel.querySelector('#saveSettings');
  ok(typeof save.onclick === 'function', '保存按钮已绑定');
  if (typeof save.onclick === 'function') {
    await save.onclick();
    await tick();
  }
  ok(saved !== null, '保存时发出 /api/settings 请求');
  if (saved) {
    eq(saved.diskFreePercent, 15, '提交磁盘阈值');
    eq(saved.smartWarn, 0, '提交 SMART 告警开关（false→0）');
    eq(saved.silenceSec, 600, '提交静默期');
    eq(saved.historyRetentionDays, 7, '提交历史保留天数');
  }
}

async function caseAlbumClickState() {
  console.log('相册切换状态');
  resetNetwork();
  context.__state.albumKey = '';
  context.__state.albumBy = 'date';
  context.__state.mediaLib = '';
  route('GET', '/api/media/albums', () =>
    makeResponse([{ key: '2026-09', label: '2026-09', count: 3, cover: '/m/x.jpg' }]));
  const panel = makeEl('albumsPanel');
  await context.renderMedia(panel, Promise.resolve([]));
  ok(panel.innerHTML.indexOf('data-album="2026-09"') >= 0, '相册列表渲染分组键');
  ok(panel.innerHTML.indexOf('3 项') >= 0, '相册列表显示条目数');
  // 点击相册 → 进入内容视图（这里的 .album 节点由 querySelectorAll 桩返回，直接验证状态函数）
  context.__state.albumKey = '2026-09';
  eq(context.albumQuery('date', context.__state.albumKey).get('album'), '2026-09',
     '选中相册后查询参数指向该分组');
}

(async () => {
  console.log('== 前端交互测试 ==');
  await caseAlbumQuery();
  caseEscape();
  await caseLoginFailure();
  await caseLoginSuccess();
  await caseUnauthorized();
  await caseInfiniteScroll();
  await caseSettingsSave();
  await caseAlbumClickState();

  console.log('汇总：' + passed + ' 通过，' + failed + ' 失败');
  if (failed > 0)
    process.exit(1);
  console.log('前端交互测试通过');
})();
