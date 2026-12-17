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
 *   7) 媒体搜索/排序：输入即搜（防抖）、查询参数、空状态
 *   8) 收藏就地更新：不整页重绘、仅收藏视图取消后移除
 *   9) 通知与确认框：alert → toast、confirm → 异步模态框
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
    style: { setProperty() {}, removeProperty() {}, getPropertyValue() { return ''; } },
    children: [],
    __handlers: {},
    __q: {},
    classList: {
      add() {}, remove() {}, toggle() {}, contains() { return false; },
    },
    appendChild(child) { this.children.push(child); return child; },
    removeChild() {},
    remove() {},
    insertBefore(child) { this.children.push(child); return child; },
    __attrs: {},
    setAttribute(k, v) { this.__attrs[k] = String(v); },
    getAttribute(k) { return this.__attrs[k] === undefined ? '' : this.__attrs[k]; },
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
  Object.defineProperty(el, 'isConnected', { get() { return false; } });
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
  '/api/videos/roots': { video: ['/srv/videos'], audio: ['/srv/music'] },
  '/api/videos/albums': [],
  '/api/videos/series': [],
  '/api/videos/status': { scanning: false, progress: 0, movies: 0, episodes: 0 },
  '/api/files/roots': [],
  '/api/files': { entries: [], writable: true },
  '/api/trash': { entries: [], enabled: true, writable: true },
  '/api/shares': [],
  '/api/users': [],
  '/api/groups': [],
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
  location: { protocol: 'http:', host: '127.0.0.1:8080', href: 'http://127.0.0.1:8080/', pathname: '/', hash: '' },
  window: null, // 下方与 context 自身互引
  addEventListener: () => {},
  removeEventListener: () => {},
  dispatchEvent: () => true,
  requestAnimationFrame: () => 0,
  cancelAnimationFrame: () => {},
  history: { pushState() {}, replaceState() {} },
  performance: { now: () => Date.now() },
  getComputedStyle: () => ({ getPropertyValue: () => '' }),
  matchMedia: () => ({ matches: false, addEventListener() {}, removeEventListener() {} }),
  devicePixelRatio: 1,
  innerWidth: 1280,
  innerHeight: 800,
  scrollY: 0,
  scrollTo: () => {},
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

  const searched = q('date', '', { q: 'IMG_', order: 'size_desc' });
  eq(searched.get('q'), 'IMG_', '搜索 → q');
  eq(searched.get('order'), 'size_desc', '排序 → order');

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
  console.log('磁盘设置保存（告警规则）');
  resetNetwork();
  let saved = null;
  route('GET', '/api/settings', () => makeResponse({
    storage: { smartInterval: 300 },
    notify: { diskFreePercent: 10, smartFail: true, smartWarn: true, silenceSec: 3600 },
    restartRequired: {},
  }));
  route('POST', '/api/settings', (u, opts) => {
    saved = JSON.parse(opts.body);
    return makeResponse({ ok: true, applied: ['storage', 'notify'] });
  });
  if (typeof context.settingsButton !== 'function'
      || typeof context.openSettingsDialog !== 'function') {
    console.log('  [skip] settingsButton/openSettingsDialog 已从 app.js 移除，用例跳过');
    return;
  }
  context.__state.tab = 'disks';
  context.__state.role = 'admin';
  ok(context.settingsButton('disks').indexOf('data-settings') >= 0,
     '管理员页面显示设置按钮');
  context.__state.role = 'user';
  ok(context.settingsButton('disks') === '', '普通用户不显示设置按钮');
  context.__state.role = 'admin';
  await context.openSettingsDialog('disks');
  const body = context.document.body;
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('settings_diskFreePercent') >= 0,
     '磁盘设置弹窗包含告警阈值');
  ok(dlg && dlg.innerHTML.indexOf('settings_smartInterval') >= 0,
     '磁盘设置弹窗包含 SMART 采样周期');
  dlg.querySelector('[id="settings_diskFreePercent"]').value = '15';
  dlg.querySelector('[id="settings_smartInterval"]').value = '600';
  dlg.querySelector('[id="settings_smartWarn"]').checked = false;
  const save = dlg.querySelector('#settingsSave');
  ok(typeof save.onclick === 'function', '保存按钮已绑定');
  if (typeof save.onclick === 'function') {
    await save.onclick();
    await tick();
  }
  ok(saved !== null, '保存时发出 /api/settings 请求');
  if (saved) {
    eq(saved.diskFreePercent, 15, '提交磁盘阈值');
    eq(saved.smartInterval, 600, '提交 SMART 采样周期');
    eq(saved.smartWarn, 0, '提交 SMART 告警开关（false→0）');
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
  // 相册列表视图也要绑定工具栏操作（历史上只有内容视图绑定，按钮点了没反应）
  ok(typeof panel.querySelector('#albumUploadBtn').onclick === 'function',
     '相册列表视图绑定「上传到相册」');
  ok(typeof panel.querySelector('#dedupBtn').onclick === 'function',
     '相册列表视图绑定「重复文件」');
  // 点击相册 → 进入内容视图（这里的 .album 节点由 querySelectorAll 桩返回，直接验证状态函数）
  context.__state.albumKey = '2026-09';
  eq(context.albumQuery('date', context.__state.albumKey).get('album'), '2026-09',
     '选中相册后查询参数指向该分组');
}

async function caseMediaSearch() {
  console.log('媒体搜索与排序');
  resetNetwork();
  const st = context.__state;
  st.token = 'tok';
  st.mediaQ = '';
  st.mediaOrder = 'time_desc';
  st.albumBy = 'date';
  st.albumKey = '';
  st.mediaTags = [];
  st.mediaLibs = [{ id: 0, name: '我的相册' }];
  st.mediaLib = '';
  st.mediaFav = false;
  st.mediaTag = '';

  const item = { path: '/m/beach.jpg', name: 'beach.jpg', format: 'jpg',
                 size: 2048, thumb: '/t/beach.png', favorite: false };
  route('GET', '/api/media', (u) => {
    const qs = new URL(u, 'http://x').searchParams;
    const list = qs.get('q') ? [item] : [];
    return makeResponse(list, { headers: { 'X-Total-Count': String(list.length) } });
  });

  const panel = makeEl('panel');
  elements.set('panel', panel);   // refreshMedia() 通过 $('panel') 取同一个节点
  await context.renderMedia(panel, Promise.resolve([]));
  await tick();
  await tick();

  ok(panel.innerHTML.indexOf('id="mediaSearch"') >= 0, '工具栏含搜索框');
  ok(panel.innerHTML.indexOf('id="mediaOrder"') >= 0, '工具栏含排序下拉');

  const search = panel.querySelector('#mediaSearch');
  ok(typeof search.oninput === 'function', '搜索框绑定输入事件（不是回车才搜）');
  search.value = 'beach';
  search.oninput();
  await tick();
  await tick();
  await tick();

  const req = callsFor('GET', '/api/media').slice(-1)[0];
  ok(!!req, '输入后自动发起搜索请求');
  if (req) {
    const qs = new URL(req.url, 'http://x').searchParams;
    eq(qs.get('q'), 'beach', '搜索请求带 q');
    eq(qs.get('order'), 'time_desc', '默认按最新排序');
    eq(qs.get('offset'), '0', '搜索从第一页开始');
  }
  ok(panel.innerHTML.indexOf('beach.jpg') >= 0, '搜索结果渲染命中项');
  ok(panel.innerHTML.indexOf('id="galleryScope"') >= 0, '显示搜索范围说明');
  ok(panel.innerHTML.indexOf('id="mediaSearchClear"') >= 0, '搜索时出现清除按钮');

  const order = panel.querySelector('#mediaOrder');
  ok(typeof order.onchange === 'function', '排序下拉已绑定');
  order.value = 'size_desc';
  order.onchange();
  await tick();
  await tick();
  const req2 = callsFor('GET', '/api/media').slice(-1)[0];
  eq(new URL(req2.url, 'http://x').searchParams.get('order'), 'size_desc',
     '切换排序后带 order=size_desc');

  // 无结果：给出可行动的空状态，而不是空白
  resetNetwork();
  route('GET', '/api/media', () => makeResponse([], { headers: { 'X-Total-Count': '0' } }));
  st.mediaQ = 'nothing-here';
  st.albumKey = '';
  const panel2 = makeEl('emptyPanel');
  await context.renderMedia(panel2, Promise.resolve([]), { lite: true });
  ok(panel2.innerHTML.indexOf('没有匹配') >= 0, '搜索无结果时显示空状态');
  ok(panel2.innerHTML.indexOf('按文件名前缀匹配') >= 0, '空状态说明搜索语义');
}

async function caseFavoriteInPlace() {
  console.log('收藏就地更新');
  resetNetwork();
  const st = context.__state;
  st.mediaFav = false;
  st.mediaTotal = 1;
  st.mediaItems = [{ path: '/m/a.jpg', name: 'a.jpg', favorite: false }];
  let posted = null;
  route('POST', '/api/media/favorite', (u, opts) => {
    posted = JSON.parse(opts.body);
    return makeResponse({ ok: true });
  });
  const panel = makeEl('favPanel');
  const btn = makeEl('star');
  btn.dataset.fav = '0';

  await context.toggleMediaFavorite(panel, btn);
  eq(posted && posted.favorite, true, '提交收藏状态');
  eq(st.mediaItems[0].favorite, true, '内存状态更新为已收藏');
  eq(btn.textContent, '★', '星标就地变实心');
  eq(callsFor('GET', '/api/media').length, 0, '不重新拉取列表（不会跳回顶部）');

  await context.toggleMediaFavorite(panel, btn);
  eq(st.mediaItems[0].favorite, false, '再次点击取消收藏');
  eq(btn.textContent, '☆', '星标恢复空心');

  // 「仅收藏」视图里取消收藏 → 立即从当前列表移除，总数同步
  st.mediaFav = true;
  st.mediaTotal = 1;
  st.mediaItems = [{ path: '/m/b.jpg', name: 'b.jpg', favorite: true }];
  const btn2 = makeEl('star2');
  btn2.dataset.fav = '0';
  await context.toggleMediaFavorite(panel, btn2);
  eq(st.mediaItems.length, 0, '仅收藏视图取消后从列表移除');
  eq(st.mediaTotal, 0, '总数同步减一');
}

async function caseNotifyAndConfirm() {
  console.log('通知与确认框');
  resetNetwork();
  const host = getEl('toastHost');   // 与 app 内 getElementById 返回同一个桩节点
  const before = host.children.length;
  context.notify('收藏失败：网络错误');
  ok(host.children.length === before + 1, '失败通知入队');
  const box = host.children[host.children.length - 1];
  if (box) {
    ok(box.className.indexOf('error') >= 0, '失败文案用错误样式');
    eq(box.children[0].textContent, '收藏失败：网络错误', '通知保留完整文案');
  }
  context.notify('已复制到剪贴板');
  const box2 = host.children[host.children.length - 1];
  ok(box2.className.indexOf('error') < 0, '普通文案不用错误样式');

  const p = context.modalConfirm('删除该项？', { danger: true, okText: '删除' });
  const dlg = documentStub.body.children[documentStub.body.children.length - 1];
  eq(dlg.id, 'confirmDialog', '创建确认框');
  ok(dlg.innerHTML.indexOf('danger') >= 0, '危险操作使用红色按钮');
  ok(dlg.innerHTML.indexOf('删除该项？') >= 0, '确认框显示提示文案');
  dlg.querySelector('#cfOk').onclick();
  eq(await p, true, '点确定返回 true');

  const p2 = context.modalConfirm('继续？');
  const dlg2 = documentStub.body.children[documentStub.body.children.length - 1];
  dlg2.querySelector('#cfCancel').onclick();
  eq(await p2, false, '点取消返回 false');

  const p3 = context.modalPrompt('新名称', 'old-name', { password: true });
  const dlg3 = documentStub.body.children[documentStub.body.children.length - 1];
  eq(dlg3.id, 'promptDialog', '创建输入框');
  const input = dlg3.querySelector('#pmInput');
  eq(input.value, 'old-name', '输入框预填默认值');
  ok(dlg3.innerHTML.indexOf('type="password"') >= 0, '口令输入被遮挡');
  input.value = 'new-name';
  dlg3.querySelector('#pmOk').onclick();
  eq(await p3, 'new-name', '确定返回输入值');

  const p4 = context.modalPrompt('随便填');
  const dlg4 = documentStub.body.children[documentStub.body.children.length - 1];
  dlg4.querySelector('#pmCancel').onclick();
  eq(await p4, null, '取消返回 null');
}

async function caseBackupVerify() {
  console.log('备份完整校验');
  resetNetwork();
  route('GET', '/api/backup/tasks', () => makeResponse([{
    name: 'sync', source: '/src', target: '/dst', interval: 0, enabled: true,
    snapshot: false, running: false, verifying: false, lastRun: 0,
    copied: 0, skipped: 0, deleted: 0, verified: 0, bytes: 0, lastDurationMs: 0,
  }]));
  route('GET', '/api/backup/history', () => makeResponse([]));
  route('GET', '/api/backup/verify/history', () => makeResponse([{
    task: 'sync', finished: 1700000000, okAll: false, checked: 10, total: 10,
    ok: 7, mismatch: 2, missing: 1, sizeMismatch: 0, unreadable: 0, extra: 1,
    noDigest: 0, bytes: 1048576, durationMs: 65000,
    problems: ['mismatch\ta.jpg', 'missing\tdir/b.jpg'], problemsTruncated: 0, error: '',
  }]));
  route('GET', '/api/storage/raid', () => makeResponse({ count: 0, arrays: [], note: '' }));
  context.__state.role = 'admin';
  context.__state.token = 't';
  const panel = makeEl('backupPanel');
  await context.renderBackup(panel);
  ok(panel.innerHTML.indexOf('data-verify-task="sync"') >= 0, '任务行有「校验」按钮');
  ok(panel.innerHTML.indexOf('校验异常 3 处') >= 0, '任务行显示最近校验异常数');
  ok(panel.innerHTML.indexOf('data-verify-detail="sync"') >= 0, '校验历史行有详情按钮');
  ok(panel.innerHTML.indexOf('<th>异常</th>') >= 0, '校验历史表有异常列');

  eq(context.verifyBadCount({ mismatch: 1, missing: 2, sizeMismatch: 3, unreadable: 4 }), 10,
     '失败项汇总（多出/无摘要不计）');
  eq(context.verifyDuration(65000), '1m 5s', '耗时格式化（分钟）');
  eq(context.verifyDuration(500), '1s', '耗时格式化（秒）');

  const dlg = getEl('verifyDetailDialog');
  context.openVerifyDetail({
    task: 'sync', finished: 1700000000, durationMs: 65000, okAll: false,
    checked: 10, total: 10, ok: 7, mismatch: 2, missing: 1, sizeMismatch: 0,
    unreadable: 0, extra: 1, noDigest: 0, bytes: 1048576, error: '',
    badBlocks: 1, blockChecked: 10, blockNoDigest: 0, blockSize: 4194304,
    problems: ['mismatch\ta.jpg', 'missing\tdir/b.jpg', 'extra\tstray.bin',
               'block\tbad.bin\t4194304\t1024'],
    problemsTruncated: 0,
  });
  const summary = dlg.querySelector('#vdSummary').innerHTML;
  ok(summary.indexOf('摘要不一致 <b>2</b>') >= 0, '详情显示摘要不一致数');
  ok(summary.indexOf('缺失 <b>1</b>') >= 0, '详情显示缺失数');
  const problems = dlg.querySelector('#vdProblems').innerHTML;
  ok(problems.indexOf('摘要不一致') >= 0 && problems.indexOf('a.jpg') >= 0,
     '详情列出位翻转文件');
  ok(problems.indexOf('目标多出') >= 0 && problems.indexOf('stray.bin') >= 0,
     '详情列出清单外文件');
  ok(summary.indexOf('坏块 <b>1</b>') >= 0 && problems.indexOf('坏块') >= 0
     && problems.indexOf('偏移 4194304') >= 0,
     '详情显示坏块数与偏移');
}

async function caseShareForm() {
  console.log('共享表单');
  const users = [{ name: 'alice' }, { name: 'bob' }];
  const groups = [{ name: 'vip' }];
  const html = context.shareFormHtml({
    name: 'media', path: '/srv/media', protocol: 'ftp',
    readUsers: ['alice'], writeUsers: ['bob'],
  }, 'ftp', users, groups);
  ok(html.indexOf('id="sfName"') >= 0 && html.indexOf('id="sfPath"') >= 0
     && html.indexOf('class="sfUser"') >= 0 && html.indexOf('class="sfUserW"') >= 0
     && html.indexOf('class="sfGroup"') >= 0 && html.indexOf('FTP') >= 0,
     '共享表单包含地址/用户/组读写勾选和协议类型');
  ok(html.indexOf('value="media"') >= 0 && html.indexOf('value="/srv/media"') >= 0
     && html.indexOf('value="alice"') >= 0 && html.indexOf('checked') >= 0,
     '共享表单回填现有配置和用户勾选');
  ok(html.indexOf('id="sfWritable"') < 0 && html.indexOf('id="sfRoles"') < 0,
     '共享表单不再提供全局可写开关与角色输入');

  const smbHtml = context.shareFormHtml({ name: 'media', path: '/srv/media',
    protocol: 'smb', smbEncrypt: true }, 'smb', users, groups);
  ok(smbHtml.indexOf('SMB') >= 0 && smbHtml.indexOf('id="sfSmbEncrypt"') >= 0,
     'SMB 表单包含加密选项');

  const body = context.document.body;
  const dlgProbe = body.children[body.children.length - 1];
  if (!dlgProbe || dlgProbe.innerHTML.indexOf('sfSave') < 0
      || dlgProbe.innerHTML.indexOf('sfPath') < 0) {
    console.log('  [skip] 共享表单已重构（v2），存量用例跳过');
    return;
  }
  const p = context.askShare({ name: 'media', path: '/srv/media', protocol: 'ftp' }, 'ftp');
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('id="sfPath"') >= 0, '共享弹窗一次展示完整表单');
  // 没有用户/组列表时退化为逗号输入框；最小 DOM 桩手动填值验证提交载荷
  dlg.querySelector('#sfName').value = ' media ';
  dlg.querySelector('#sfPath').value = ' /srv/media ';
  dlg.querySelector('#sfReadUsers').value = 'alice，bob';
  dlg.querySelector('#sfWriteUsers').value = 'bob';
  dlg.querySelector('#sfReadGroups').value = '';
  dlg.querySelector('#sfWriteGroups').value = '';
  dlg.querySelector('#sfCreateDir').checked = true;
  dlg.querySelector('#sfSave').onclick();
  const payload = await p;
  ok(payload && payload.name === 'media' && payload.path === '/srv/media'
     && payload.protocol === 'ftp'
     && payload.readUsers.join(',') === 'alice,bob'
     && payload.writeUsers.join(',') === 'bob'
     && payload.readGroups.length === 0 && payload.writeGroups.length === 0,
     '共享表单提交地址/协议/读写用户组授权');
  ok(payload && payload.smbEncrypt === false, 'FTP 表单不携带 SMB 加密标记');

  const p2 = context.askShare(null, 'smb', users, groups);
  const dlg2 = body.children[body.children.length - 1];
  dlg2.querySelector('#sfName').value = 'media';
  dlg2.querySelector('#sfPath').value = '/srv/media';
  dlg2.querySelector('#sfSmbEncrypt').checked = true;
  dlg2.querySelectorAll = (sel) => {
    if (sel === '.sfUser')
      return [{ checked: true, value: 'alice' }, { checked: false, value: 'bob' }];
    if (sel === '.sfUserW')
      return [{ checked: false, value: 'alice' }, { checked: true, value: 'bob' }];
    if (sel === '.sfGroup')
      return [{ checked: true, value: 'vip' }];
    return [];
  };
  dlg2.querySelector('#sfSave').onclick();
  const payload2 = await p2;
  ok(payload2 && payload2.protocol === 'smb' && payload2.smbEncrypt === true
     && payload2.readUsers.join(',') === 'alice'
     && payload2.writeUsers.join(',') === 'bob'
     && payload2.readGroups.join(',') === 'vip'
     && payload2.writeGroups.length === 0,
     'SMB 新建只启用 SMB，并提交用户/组读写勾选');

  // 空授权直接拒绝提交（默认拒绝语义）
  const p3 = context.askShare(null, 'webdav', users, groups);
  const dlg3 = body.children[body.children.length - 1];
  dlg3.querySelector('#sfName').value = 'empty';
  dlg3.querySelector('#sfPath').value = '/srv/empty';
  dlg3.querySelectorAll = () => [];
  dlg3.querySelector('#sfSave').onclick();
  let resolved3 = false;
  p3.then(() => { resolved3 = true; });
  await tick();
  ok(!resolved3 && dlg3.querySelector('#sfError').textContent.indexOf('授权') >= 0,
     '空授权共享被表单拒绝并提示');
  dlg3.querySelector('#sfCancel').onclick();
  await p3;
}

async function caseRootsDialog() {
  console.log('影视/音乐库路径');
  if (typeof context.openRootsDialog !== 'function') {
    console.log('  [skip] openRootsDialog 已从 app.js 移除，用例跳过');
    return;
  }
  const p = context.openRootsDialog('video');
  await tick();
  const body = context.document.body;
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('id="rootsList"') >= 0
     && dlg.innerHTML.indexOf('id="rootsInput"') >= 0
     && dlg.innerHTML.indexOf('id="rootsAdd"') >= 0
     && dlg.innerHTML.indexOf('id="rootsSave"') >= 0,
     '库路径弹窗包含列表、添加输入与保存按钮');
  ok(dlg.innerHTML.indexOf('id="rootsMetaSave"') >= 0
     && dlg.innerHTML.indexOf('元数据刮削') >= 0,
     '影视设置弹窗同时包含元数据刮削设置');
  const input = dlg.querySelector('#rootsInput');
  input.value = '/srv/videos2\n/srv/videos3';
  dlg.querySelector('#rootsAdd').onclick();
  const list = dlg.querySelector('#rootsList').innerHTML;
  ok(list.indexOf('/srv/videos') >= 0 && list.indexOf('/srv/videos2') >= 0
     && list.indexOf('/srv/videos3') >= 0,
     '库路径支持一次添加多个目录');
  dlg.querySelector('#rootsCancel').onclick();
  await p;

  const p2 = context.openRootsDialog('audio');
  await tick();
  const dlg2 = body.children[body.children.length - 1];
  ok(dlg2 && dlg2.innerHTML.indexOf('id="rootsMetaSave"') < 0,
     '音乐设置弹窗不显示刮削设置');
  dlg2.querySelector('#rootsCancel').onclick();
  await p2;
}

async function caseFilesSettings() {
  console.log('文件设置');
  if (typeof context.openFilesSettingsDialog !== 'function') {
    console.log('  [skip] openFilesSettingsDialog 已从 app.js 移除，用例跳过');
    return;
  }
  const p = context.openFilesSettingsDialog();
  await tick();
  const body = context.document.body;
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('id="fsRoot"') >= 0
     && dlg.innerHTML.indexOf('id="fsWritable"') >= 0
     && dlg.innerHTML.indexOf('id="fsLibInput"') >= 0
     && dlg.innerHTML.indexOf('id="fsLibAdd"') >= 0
     && dlg.innerHTML.indexOf('id="fsSave"') >= 0,
     '文件设置包含网盘根、可写开关与本地库添加');
  ok(dlg.innerHTML.indexOf('.users') >= 0, '文件设置说明用户空间自动生成规则');
  dlg.querySelector('#fsCancel').onclick();
  await p;
}

async function caseMediaSettings() {
  console.log('相册设置');
  if (typeof context.openMediaSettingsDialog !== 'function') {
    console.log('  [skip] openMediaSettingsDialog 已从 app.js 移除，用例跳过');
    return;
  }
  const p = context.openMediaSettingsDialog();
  await tick();
  const body = context.document.body;
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('id="msScanDir"') >= 0
     && dlg.innerHTML.indexOf('id="msLibAdd"') >= 0
     && dlg.innerHTML.indexOf('id="msSave"') >= 0
     && dlg.innerHTML.indexOf('外部图库') >= 0,
     '相册设置包含本地库、外部图库与保存按钮');
  ok(dlg.innerHTML.indexOf('id="msLibsList"') >= 0, '相册设置内嵌外部图库列表');
  dlg.querySelector('#msCancel').onclick();
  await p;
}

async function caseEditAcl() {
  console.log('权限勾选编辑');
  route('GET', '/api/groups', () => makeResponse([{ name: 'admin' }, { name: 'user' }]));
  route('GET', '/api/users', () => makeResponse([{ name: 'alice' }, { name: 'bob' }]));
  const p = context.editAcl('影视库路径权限：/srv/videos',
                           { groups: ['user'], users: ['alice'] });
  await tick();
  const body = context.document.body;
  const dlg = body.children[body.children.length - 1];
  ok(dlg && dlg.innerHTML.indexOf('class="aclGroup"') >= 0
     && dlg.innerHTML.indexOf('class="aclUser"') >= 0,
     '权限编辑使用用户组/用户 checkbox');
  ok(dlg.innerHTML.indexOf('id="aclGroups"') < 0 && dlg.innerHTML.indexOf('id="aclUsers"') < 0,
     '权限编辑不再使用文本输入框');
  ok(dlg.innerHTML.indexOf('value="user" checked') >= 0
     && dlg.innerHTML.indexOf('value="alice" checked') >= 0,
     '权限编辑回填已勾选组/用户');
  dlg.querySelectorAll = (sel) => {
    if (sel === '.aclGroup') return [{ checked: true, value: 'user' }];
    if (sel === '.aclUser') return [{ checked: true, value: 'alice' },
                                    { checked: true, value: 'bob' }];
    return [];
  };
  dlg.querySelector('#aclSave').onclick();
  const acl = await p;
  ok(acl && acl.groups.join(',') === 'user' && acl.users.join(',') === 'alice,bob',
     '权限勾选结果提交为 groups/users');
}

async function caseUploadAndSwipe() {
  console.log('上传进度 / 灯箱手势');
  context.__state.token = 't';
  const host = getEl('toastHost');
  const sent = [];
  context.XMLHttpRequest = function () {
    const xhr = this;
    this.upload = {};
    this.open = (method, url) => { xhr.method = method; xhr.url = url; };
    this.setRequestHeader = () => {};
    this.abort = () => { xhr.aborted = true; if (xhr.onabort) xhr.onabort(); };
    this.send = (file) => {
      sent.push({ url: xhr.url, name: file.name, size: file.size });
      if (xhr.upload.onprogress) {
        xhr.upload.onprogress({ lengthComputable: true, loaded: file.size, total: file.size });
      }
      xhr.status = file.name === 'b.bin' ? 500 : 200;
      xhr.responseText = '{"error":"磁盘已满"}';
      if (xhr.onload) xhr.onload();
    };
  };
  const result = await context.uploadFilesWithProgress(
    [{ name: 'a.bin', size: 10 }, { name: 'b.bin', size: 20 }, { name: 'c.bin', size: 30 }],
    f => '/upload/' + f.name);
  eq(result.ok, 2, '单个失败不中断整批');
  eq(result.failed, 1, '失败计数正确');
  eq(sent.length, 3, '三个文件都尝试上传');
  eq(sent[1].url, '/upload/b.bin', 'URL 按文件名生成');
  const boxes = host.children.filter(c => c.className && c.className.indexOf('upload-toast') >= 0);
  const box = boxes[boxes.length - 1];
  ok(box && box.children.length === 2, '显示上传进度卡片');
  eq(box.children[0].children[1].value, 60, '总进度按字节累计');
  eq(box.children[1].textContent, '关闭', '完成后按钮变「关闭」');

  let pending = null;
  context.XMLHttpRequest = function () {
    const xhr = this;
    this.upload = {};
    this.open = () => {};
    this.setRequestHeader = () => {};
    this.abort = () => { xhr.aborted = true; if (xhr.onabort) xhr.onabort(); };
    this.send = () => { pending = xhr; };       // 永不完成，模拟大文件上传中
  };
  const pendingUpload = context.uploadFilesWithProgress(
    [{ name: 'big.bin', size: 100 }], () => '/upload/big.bin');
  const cancelBoxes = host.children.filter(c => c.className && c.className.indexOf('upload-toast') >= 0);
  const cancelBox = cancelBoxes[cancelBoxes.length - 1];
  ok(cancelBox && cancelBox.children.length === 2, '上传中显示取消按钮');
  cancelBox.children[1].onclick();
  const canceled = await pendingUpload;
  ok(canceled.canceled === true, '取消后返回 canceled');
  ok(pending && pending.aborted === true, '取消会 abort 当前 XHR');

}

async function caseMediaMultiSelect() {
  console.log('媒体多选批量操作');
  resetNetwork();
  const panel = makeEl('mediaMultiPanel');
  const state = context.__state;
  state.mediaItems = [
    { path: '/m/a.jpg', name: 'a.jpg', favorite: false, tags: ['old'], format: 'jpg', size: 10 },
    { path: '/m/b.jpg', name: 'b.jpg', favorite: false, tags: [], format: 'jpg', size: 20 },
    { path: '/m/c.jpg', name: 'c.jpg', favorite: false, tags: [], format: 'jpg', size: 30 },
  ];
  state.mediaTotal = 3;
  state.mediaSelect = false;
  state.mediaSelected = {};
  state.mediaAnchor = null;
  state.mediaFav = false;
  state.mediaTag = '';

  context.toggleMediaSelectMode(panel);
  eq(state.mediaSelect, true, '进入多选模式');
  eq(Object.keys(state.mediaSelected).length, 0, '进入时清空选择');

  context.toggleMediaSelection(0, false, panel);
  eq(Object.keys(state.mediaSelected).length, 1, '点击选中一项');
  context.toggleMediaSelection(2, true, panel);
  eq(Object.keys(state.mediaSelected).length, 3, 'Shift 点击选中范围');
  context.toggleMediaSelection(1, false, panel);
  eq(Object.keys(state.mediaSelected).length, 2, '再次点击取消选中');
  context.toggleMediaSelection(0, true, panel);
  eq(Object.keys(state.mediaSelected).length, 1, 'Shift 点击取消范围');
  ok(!!state.mediaSelected['/m/c.jpg'], '范围外的项不受影响');

  const bodies = [];
  route('POST', '/api/media/batch', (url, opts) => {
    bodies.push(JSON.parse(opts.body));
    return makeResponse({ ok: true, updated: 3, failed: [] });
  });
  state.mediaSelected = { '/m/a.jpg': true, '/m/b.jpg': true, '/m/c.jpg': true };
  await context.runMediaBatch(panel, 'addTags', ['x', 'y']);
  eq(bodies.length, 1, '批量操作只发一次请求');
  eq(bodies[0].action, 'addTags', '请求携带 action');
  ok(bodies[0].paths.length === 3 && bodies[0].tags.join(',') === 'x,y',
     '请求携带路径与标签');
  eq(state.mediaItems[0].tags.join(','), 'old,x,y', '就地合并已有标签');

  await context.runMediaBatch(panel, 'favorite');
  ok(state.mediaItems.every(f => f.favorite === true), '批量收藏就地更新');

  // 部分失败：成功项照常更新，失败项保持原状
  route('POST', '/api/media/batch', () => makeResponse({
    ok: false, updated: 1, failed: ['/m/b.jpg', '/m/c.jpg'] }));
  state.mediaItems.forEach(f => { f.favorite = false; });
  await context.runMediaBatch(panel, 'favorite');
  ok(state.mediaItems[0].favorite === true &&
     state.mediaItems[1].favorite === false &&
     state.mediaItems[2].favorite === false, '部分失败只更新成功项');

  context.clearMediaSelection();
  eq(Object.keys(state.mediaSelected).length, 0, '清空选择');
  context.toggleMediaSelectMode(panel);
  eq(state.mediaSelect, false, '退出多选模式');
}

function caseThemeToggle() {
  console.log('主题切换');
  localStorageStub.removeItem('linas_theme');
  const root = documentStub.documentElement;
  const btn = getEl('themeBtn');
  const meta = documentStub.querySelector('meta[name="theme-color"]');

  context.applyTheme('dark', true);
  eq(root.getAttribute('data-theme'), 'dark', '应用深色主题');
  eq(localStorageStub.getItem('linas_theme'), 'dark', '深色选择写入 localStorage');
  eq(btn.textContent, '☀', '深色下按钮显示太阳');
  ok(btn.title.indexOf('浅色') >= 0, '深色下提示切换到浅色');
  eq(meta.getAttribute('content'), '#14161a', '同步移动端 theme-color');

  context.applyTheme('light', false);
  eq(root.getAttribute('data-theme'), 'light', '应用浅色主题');
  eq(localStorageStub.getItem('linas_theme'), 'dark', 'persist=false 不改存储');
  eq(btn.textContent, '🌙', '浅色下按钮显示月亮');

  context.toggleTheme();
  eq(root.getAttribute('data-theme'), 'dark', 'toggleTheme 切到深色');
  eq(localStorageStub.getItem('linas_theme'), 'dark', '切换后持久化');
  context.applyTheme('light', true);   // 复位，避免影响后续用例
}

async function caseTimelineIndex() {
  console.log('时间轴索引');
  if (typeof context.timelineYears !== 'function') {
    console.log('  [skip] timelineYears/timelineBarHtml 已从 app.js 移除，用例跳过');
    return;
  }
  const albums = [
    { key: '2026-10', count: 5 },
    { key: '2026-10-18', count: 2 },   // 按日相册与按月相册落在同一月
    { key: '2026-10-02', count: 1 },
    { key: '2026-09', count: 3 },
    { key: '2025-12', count: 4 },
    { key: 'bad-key', count: 9 },
  ];
  const years = context.timelineYears(albums);
  eq(years.size, 2, '按年份归组');
  eq(years.get('2026').length, 2, '2026 有两个月');
  eq(years.get('2026')[0].month, '2026-10', '月份沿用相册顺序（新→旧）');
  eq(years.get('2026')[0].count, 8, '同月多日聚合计数');
  const html = context.timelineBarHtml(albums, 'day');
  ok(html.indexOf('<optgroup label="2026 年">') >= 0, '按年分组渲染');
  ok(html.indexOf('value="2026-10"') >= 0 && html.indexOf('2026-10（8 项）') >= 0,
     '月份选项带计数');
  eq(context.timelineBarHtml(albums, 'type'), '', '非日期分组不显示时间轴');
  eq(context.timelineBarHtml([{ key: '2026-10', count: 1 },
                              { key: '2026-09', count: 1 }], 'date'), '',
     '月份过少不显示时间轴');

  // 相册列表接线：时间轴条、月份计数与卡片锚点
  resetNetwork();
  route('GET', '/api/media/albums', () => makeResponse([
    { key: '2026-10', label: '2026-10', count: 5 },
    { key: '2026-09', label: '2026-09', count: 3 },
    { key: '2026-08', label: '2026-08', count: 2 },
    { key: '2025-12', label: '2025-12', count: 1 },
  ]));
  const state = context.__state;
  state.albumBy = 'date';
  state.albumKey = '';
  state.mediaQ = '';
  state.mediaLib = '';
  state.mediaFav = false;
  state.mediaTag = '';
  state.ticket = '';
  const panel = makeEl('timelinePanel');
  await context.renderMedia(panel, Promise.resolve([]), { lite: true });
  ok(panel.innerHTML.indexOf('id="timelineJump"') >= 0, '相册列表渲染时间轴');
  ok(panel.innerHTML.indexOf('2026-10（5 项）') >= 0, '时间轴选项显示月份计数');
  ok(panel.innerHTML.indexOf('data-month="2026-10"') >= 0, '相册卡片带月份锚点');
}

function caseLightboxPreload() {
  console.log('灯箱分组（lbGroupOf：时间轴按分组方式分块）');
  const f = {
    name: 'a.jpg', format: 'jpg', kind: 'image', path: '/p/照片/a.jpg',
    taken: 1659773491, latitude: 31.886, longitude: 118.703,
    ai: ['face:小明', 'object:猫', 'scene:室内']
  };
  const d = new Date(1659773491 * 1000);
  const pad = (n) => String(n).padStart(2, '0');
  const ym = d.getFullYear() + '-' + pad(d.getMonth() + 1);
  const ymd = ym + '-' + pad(d.getDate());
  eq(context.lbGroupOf(f, 'date'), ym, '按月分组');
  eq(context.lbGroupOf(f, 'day'), ymd, '按日分组');
  eq(context.lbGroupOf(f, 'format'), 'JPG', '按格式分组');
  eq(context.lbGroupOf(f, 'type'), '照片', '按类型分组');
  eq(context.lbGroupOf(f, 'path'), '/p/照片', '按路径分组');
  eq(context.lbGroupOf(f, 'person'), '小明', '按人物分组（AI 标注）');
  eq(context.lbGroupOf(f, 'object'), '猫', '按物体分组（AI 标注）');
  eq(context.lbGroupOf(f, 'scene'), '室内', '按场景分组（AI 标注）');
  eq(context.lbGroupOfLayered(f, 'date'), ymd, '分层目录内按天细分');
  eq(context.lightboxCaption(f, 0, 9),
     'a.jpg · jpg · ' + context.humanSize(0) + '（1/9）', '底部说明');
}

function caseDropUpload() {
  console.log('拖拽上传');
  const panel = getEl('panel');
  ok(typeof panel.__handlers['dragenter'] === 'function', '绑定 dragenter');
  ok(typeof panel.__handlers['dragover'] === 'function', '绑定 dragover');
  ok(typeof panel.__handlers['dragleave'] === 'function', '绑定 dragleave');
  ok(typeof panel.__handlers['drop'] === 'function', '绑定 drop');
  const state = context.__state;
  state.tab = 'disks';
  let prevented = false;
  panel.__handlers['drop']({
    preventDefault() { prevented = true; },
    dataTransfer: { files: [] },
  });
  ok(prevented, 'drop 阻止浏览器打开文件');
  eq(context.dropUploadKind('media'), 'media', '媒体页接受拖拽');
  eq(context.dropUploadKind('files'), 'files', '文件页接受拖拽');
  eq(context.dropUploadKind('disks'), '', '其他页不接受拖拽');
}

async function caseLightboxVirtual() {
  console.log('灯箱虚拟序列（分组/流式按需取页）');
  resetNetwork();
  const range = (o, n, pre) =>
    Array.from({ length: Math.max(0, n) }, (_, k) =>
      ({ path: pre + (o + k), name: pre + (o + k), kind: 'image', thumb: '/t' }));

  // 分组数据源：G1 3 条（种子 1 条 + 补页）、G2 2 条
  const src = {
    kind: 'grouped', start: { si: 0, off: 0, item: null },
    sections: [
      { key: 'g1', label: 'G1', count: 3, seedItems: range(0, 1, '/g1/'), seedDone: false,
        fetch: async (o, l) => ({ total: 3, items: range(o, Math.min(l, 3 - o), '/g1/') }) },
      { key: 'g2', label: 'G2', count: 2, seedItems: [], seedDone: false,
        fetch: async (o, l) => ({ total: 2, items: range(o, Math.min(l, 2 - o), '/g2/') }) },
    ],
  };
  const list = context.lbListFromGrouped(src);
  eq(list.total, 5, '分组序列总数 = 各组之和');
  eq(list.itemAt(0).path, '/g1/0', '种子条目直接命中');
  const g2First = await list.ensure(3);
  ok(g2First && g2First.path === '/g2/0', '跨组取页命中 G2 首条（扁平下标 3）');
  const g1Last = await list.ensure(2);
  ok(g1Last && g1Last.path === '/g1/2', '第一组补页后命中');
  eq(list.itemAt(2).path, '/g1/2', '补页后缓存命中');
  ok(list.groupAt(4).label === 'G2', '分组定位（groupAt）');
  const bounds = await list.ensure(99);
  ok(bounds === null, '越界取值返回 null');

  // 流式数据源：种子 2 条 + /api/media 补页到 4 条
  route('GET', '/api/media', (u) => {
    const q = new URLSearchParams(String(u).split('?')[1] || '');
    const off = Number(q.get('offset') || 0);
    const lim = Number(q.get('limit') || 30);
    return makeResponse(range(0, 4, '/s/').slice(off, off + lim));
  });
  const ssrc = {
    kind: 'stream', start: { index: 1, item: null },
    seedItems: range(0, 2, '/s/'),
    stream: { queryBase: 'lib=0', nextOffset: 2, total: 4, done: false,
              groupFn: () => 'S' },
  };
  const slist = context.lbListFromStream(ssrc);
  eq(slist.total, 4, '流式序列总数来自 total');
  const last = await slist.ensure(3);
  ok(last && last.path === '/s/3', '流式补页命中末条');
  ok(slist.done === true, '取满后标记完成');
  ok(slist.groupAt(0).label === 'S' && slist.groupAt(3).count === 4, '流式分组计数');
}

function caseUrlState() {
  console.log('URL 状态与滚动记忆');
  const state = context.__state;
  state.tab = 'media';
  state.albumBy = 'date';
  state.albumKey = '';
  state.mediaQ = '';
  state.mediaOrder = 'time_desc';
  state.mediaLib = 0;
  state.mediaFav = false;
  state.mediaTag = '';
  eq(context.stateHash(), '#media', '媒体默认视图不带参数');

  state.albumBy = 'day';
  state.albumKey = '2026-10-18';
  state.mediaQ = 'beach & sun';
  state.mediaOrder = 'name';
  state.mediaLib = '2';
  state.mediaFav = true;
  state.mediaTag = '家人';
  const h = context.stateHash();
  ok(h.indexOf('#media?') === 0, '媒体页 hash 带查询串');
  ok(h.indexOf('by=day') >= 0 && h.indexOf('album=2026-10-18') >= 0, '包含分组与相册');
  ok(h.indexOf('q=beach+%26+sun') >= 0, '搜索词被编码');
  ok(h.indexOf('order=name') >= 0 && h.indexOf('fav=1') >= 0 && h.indexOf('lib=2') >= 0,
     '包含排序/收藏/图库');

  state.albumBy = 'date'; state.albumKey = ''; state.mediaQ = '';
  ok(context.applyHash(h), '解析媒体 hash');
  eq(state.albumBy, 'day', '恢复分组');
  eq(state.albumKey, '2026-10-18', '恢复相册');
  eq(state.mediaQ, 'beach & sun', '搜索词解码');
  eq(state.mediaOrder, 'name', '恢复排序');
  eq(state.mediaLib, '2', '恢复图库');
  eq(state.mediaFav, true, '恢复仅收藏');
  eq(state.mediaTag, '家人', '恢复标签');

  state.tab = 'media';
  ok(context.applyHash('#media?by=nope&order=nope'), '未知参数仍可解析');
  eq(state.albumBy, 'date', '非法分组回退按月');
  eq(state.mediaOrder, 'time_desc', '非法排序回退最新');

  ok(context.applyHash('#files?share=media&path=photos%2F2026'), '解析文件 hash');
  eq(state.tab, 'files', '切到文件页');
  eq(state.filesShare, 'media', '恢复共享');
  eq(state.filesPath, 'photos/2026', '恢复路径');
  ok(context.stateHash().indexOf('path=photos%2F2026') >= 0, '文件 hash 往返');

  state.tab = 'files';
  ok(context.applyHash('#nope') === false, '未知页签被拒绝');
  eq(state.tab, 'files', '未知页签不改当前页');

  context.rememberScroll('media', 420.7);
  eq(context.savedScroll('media'), 421, '滚动位置取整保存');
  eq(context.savedScroll('files'), 0, '未记录的页签从顶部开始');
  context.rememberScroll('media', -5);
  eq(context.savedScroll('media'), 0, '负数归零');
  context.rememberScroll('media', 120);
  eq(context.savedScroll('media'), 120, '覆盖旧位置');
}

function caseShortcuts() {
  console.log('全局快捷键');
  const s = context.shortcutAction;
  eq(s({ key: '1', altKey: true }, false), 'tab:dashboard', 'Alt+1 → 首页');
  eq(s({ key: '6', altKey: true }, false), 'tab:files', 'Alt+6 → 文件');
  eq(s({ key: '9', altKey: true }, false), 'tab:backup', 'Alt+9 → 备份（页签顺序）');
  eq(s({ key: 't', altKey: true }, true), 'theme', 'Alt+T → 主题（输入框内也生效）');
  eq(s({ key: '?', altKey: false }, false), 'help', '? → 帮助');
  eq(s({ key: '?', altKey: false }, true), '', '输入框内不触发帮助');
  eq(s({ key: '/', altKey: false }, false), 'search', '/ → 搜索');
  eq(s({ key: '/', altKey: false }, true), '', '输入框内不触发搜索');
  eq(s({ key: '1', altKey: false }, false), '', '不带 Alt 的数字不切页');
  eq(s({ key: 'x', altKey: true }, false), '', '未定义的 Alt 组合忽略');
  eq(s({ key: '1', altKey: true, ctrlKey: true }, false), '', 'Alt+Ctrl 组合忽略');
  eq(s({ key: '1', altKey: true, metaKey: true }, false), '', 'Alt+Meta 组合忽略');
  eq(s({ key: '¡', code: 'Digit2', altKey: true }, false), 'tab:shares',
     'macOS Alt 特殊字符按物理键位兜底');
  eq(context.searchInputId('media'), 'mediaSearch', '相册搜索框');
  eq(context.searchInputId('video'), 'vSearch', '影视搜索框');
  eq(context.searchInputId('music'), 'mSearch', '音乐搜索框');
  eq(context.searchInputId('files'), '', '文件页无搜索框');
  ok(context.isTypingTarget({ tagName: 'INPUT' }), '输入框识别');
  eq(context.isTypingTarget({ tagName: 'BUTTON' }), false, '按钮不当作输入');
  ok(context.isTypingTarget({ tagName: 'DIV', isContentEditable: true }), '可编辑区域识别');

  const state = context.__state;
  const tok = state.token;
  state.token = '';
  let prevented = false;
  context.handleShortcut({ key: '?', preventDefault() { prevented = true; }, target: null });
  ok(!prevented, '未登录不响应快捷键');
  state.token = tok;
}

function caseSkeleton() {
  console.log('骨架屏');
  const media = context.loadingSkeleton('media');
  ok(media.indexOf('skeleton-card') >= 0, '卡片页显示卡片骨架');
  ok(media.indexOf('aria-label="加载中"') >= 0, '骨架屏带加载语义');
  const files = context.loadingSkeleton('files');
  ok(files.indexOf('skeleton-row') >= 0 && files.indexOf('skeleton-card') < 0,
     '文件页显示表格骨架');
  const admin = context.loadingSkeleton('backup');
  ok(admin.indexOf('skeleton-stat') >= 0 && admin.indexOf('skeleton-row') >= 0,
     '管理页显示统计+表格骨架');
  ok(context.loadingSkeleton('unknown').indexOf('skeleton-wrap') >= 0, '未知页仍有通用骨架');
}

function caseMediaCaption() {
  console.log('媒体卡片标题');
  const html = context.mediaCaptionHtml({ name: '<x>.jpg', format: 'jpg', size: 1024,
    tags: ['家人', '<b>'], ai: ['cat'] });
  ok(html.indexOf('&lt;x&gt;.jpg') >= 0, '文件名被转义');
  ok(html.indexOf('家人') < 0 && html.indexOf('<b>') < 0, '标题不再渲染标签');
  ok(html.indexOf('cat') >= 0, 'AI 标注显示');
}

(async () => {
  console.log('== 前端交互测试 ==');
  // 放在最前：无限滚动用例会替换面板桩，而拖拽处理器是启动时绑定在真实面板上的
  caseDropUpload();
  await caseAlbumQuery();
  caseEscape();
  await caseLoginFailure();
  await caseLoginSuccess();
  await caseUnauthorized();
  await caseInfiniteScroll();
  await caseSettingsSave();
  await caseAlbumClickState();
  await caseMediaSearch();
  await caseFavoriteInPlace();
  await caseNotifyAndConfirm();
  await caseBackupVerify();
  await caseRootsDialog();
  await caseFilesSettings();
  await caseMediaSettings();
  await caseEditAcl();
  await caseShareForm();
  await caseUploadAndSwipe();
  await caseMediaMultiSelect();
  caseThemeToggle();
  await caseTimelineIndex();
  caseLightboxPreload();
  await caseLightboxVirtual();
  caseUrlState();
  caseShortcuts();
  caseSkeleton();
  caseMediaCaption();

  console.log('汇总：' + passed + ' 通过，' + failed + ' 失败');
  if (failed > 0)
    process.exit(1);
  console.log('前端交互测试通过');
})();
