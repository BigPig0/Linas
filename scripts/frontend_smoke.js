#!/usr/bin/env node
/*
 * 前端冒烟：用最小 DOM/网络桩在 Node 里加载 www/app.js，并调用各页面的渲染函数。
 *
 * 目的：抓住「未声明变量」这类只在浏览器里才暴露的前端缺陷
 * （历史上出现过 renderStorage 用了别的函数里的 raid、renderTrash 用了
 *  renderFiles 里的 rootInfo —— 严格模式下直接 ReferenceError，页面整块崩）。
 *
 * 用法：node scripts/frontend_smoke.js [www/app.js]
 * 退出码 0 = 全部页面渲染通过；1 = 有页面抛异常。
 */
'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const appPath = process.argv[2] || path.join(__dirname, '..', 'www', 'app.js');
const source = fs.readFileSync(appPath, 'utf8');

/* ---------- 最小 DOM 桩 ---------- */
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
    appendChild(child) { this.children.push(child); return child; },
    removeChild() {},
    remove() {},
    __attrs: {},
    setAttribute(k, v) { this.__attrs[k] = String(v); },
    getAttribute(k) { return this.__attrs[k] === undefined ? '' : this.__attrs[k]; },
    addEventListener() {},
    removeEventListener() {},
    querySelector() { return makeEl(); },
    querySelectorAll() { return []; },
    focus() {},
    click() {},
    closest() { return null; },
    getBoundingClientRect() { return { top: 0, left: 0, width: 0, height: 0 }; },
    insertAdjacentHTML() {},
  };
  return el;
}

const elements = new Map();
function getEl(id) {
  if (!elements.has(id)) elements.set(id, makeEl(id));
  return elements.get(id);
}

const documentStub = {
  getElementById: (id) => getEl(id),
  querySelector: () => makeEl(),
  querySelectorAll: () => [],
  createElement: (tag) => makeEl(tag),
  createTextNode: (t) => ({ textContent: t }),
  body: makeEl('body'),
  documentElement: makeEl('html'),
  addEventListener() {},
  removeEventListener() {},
  cookie: '',
};

/* ---------- 网络桩：全部返回空数据（渲染函数要能吃下空数据） ---------- */
const emptyJson = (body) => Promise.resolve({
  ok: true,
  status: 200,
  json: () => Promise.resolve(body),
  text: () => Promise.resolve(JSON.stringify(body)),
});

const RESPONSES = {
  '/api/storage/pools': [],
  '/api/storage/volumes': [],
  '/api/storage/health': [],
  '/api/storage/raid': { count: 0, arrays: [], note: '' },
  '/api/disks': [],
  '/api/media': [],
  '/api/media/albums': [],
  '/api/media/tags': [],
  '/api/media/libs': [],
  '/api/media/people': [],
  '/api/videos': [],
  '/api/videos/albums': [],
  '/api/videos/series': [],
  '/api/videos/status': { scanning: false, progress: 0, movies: 0, episodes: 0 },
  '/api/videos/scrape/status': { running: false },
  '/api/files/roots': [],
  '/api/files': { entries: [], writable: true },
  '/api/trash': { entries: [], enabled: true, writable: true },
  '/api/shares': [],
  '/api/audit': [],
  '/api/audit/stats': { days: 14, total: 5, ok: 4, fail: 1,
    daily: [{ date: '2026-10-20', total: 2, ok: 2, fail: 0 },
            { date: '2026-10-21', total: 3, ok: 2, fail: 1 }],
    actions: [{ name: 'login', count: 3 }, { name: 'backup.run', count: 2 }],
    users: [{ name: 'admin', count: 5 }] },
  '/api/backup/tasks': [],
  '/api/backup/history': [],
  '/api/backup/verify/history': [],
  '/api/users': [],
  '/api/sessions': [],
  '/api/api-tokens': [],
  '/api/system': { app: 'linas-web', version: '0.1.0', uptime: 1, host: '127.0.0.1', port: 8080, modules: [] },
  '/api/settings': { media: {}, storage: {}, web: {}, auth: {} },
  '/api/health': { status: 'ok', issues: [] },
  '/api/metrics/history': { points: [] },
  '/api/profile': { username: 'admin', role: 'admin' },
  '/api/logs': { lines: [] },
  '/api/ticket': { ticket: 'x', expiresAt: 0 },
};

function fakeFetch(url) {
  const pathOnly = String(url).split('?')[0];
  let body = RESPONSES[pathOnly];
  if (body === undefined) body = [];
  return emptyJson(body);
}

const context = {
  document: documentStub,
  localStorage: {
    _v: {},
    getItem(k) { return this._v[k] === undefined ? null : this._v[k]; },
    setItem(k, v) { this._v[k] = String(v); },
    removeItem(k) { delete this._v[k]; },
  },
  sessionStorage: { getItem: () => null, setItem: () => {}, removeItem: () => {} },
  fetch: fakeFetch,
  WebSocket: function () { this.close = () => {}; this.send = () => {}; },
  IntersectionObserver: function () { this.observe = () => {}; this.disconnect = () => {}; },
  MutationObserver: function () { this.observe = () => {}; this.disconnect = () => {}; },
  alert: () => {},
  confirm: () => true,
  prompt: () => '',
  setTimeout: (fn) => { try { fn(); } catch (e) { /* 忽略定时回调异常 */ } return 0; },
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
  navigator: { userAgent: 'node' },
  location: { protocol: 'http:', host: '127.0.0.1:8080', href: 'http://127.0.0.1:8080/', pathname: '/', hash: '' },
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
context.Intl = Intl;

vm.createContext(context);
try {
  vm.runInContext(source, context, { filename: appPath });
} catch (e) {
  console.error('[FAIL] 加载 app.js 失败: ' + e.message);
  process.exit(1);
}

/* ---------- 逐页渲染 ---------- */
const PAGES = [
  ['renderDisks', async () => context.renderDisks(makeEl('panel'), Promise.resolve([]))],
  ['renderStorage', async () => context.renderStorage(makeEl('panel'))],
  ['renderMedia', async () => context.renderMedia(makeEl('panel'), Promise.resolve([]))],
  ['renderVideos', async () => context.renderVideos(makeEl('panel'))],
  ['renderMusic', async () => context.renderMusic(makeEl('panel'))],
  ['renderFiles', async () => context.renderFiles(makeEl('panel'))],
  ['renderShares', async () => context.renderShares(makeEl('panel'))],
  ['renderSystem', async () => context.renderSystem(makeEl('panel'))],
  ['renderAudit', async () => context.renderAudit(makeEl('panel'))],
  ['renderBackup', async () => context.renderBackup(makeEl('panel'))],
  ['renderUsers', async () => context.renderUsers(makeEl('panel'), Promise.resolve([]))],
  ['renderMounts', async () => context.renderMounts(makeEl('panel'))],
];

(async () => {
  let failed = 0;
  for (const [name, fn] of PAGES) {
    if (typeof context[name] !== 'function') {
      console.error('[FAIL] 缺少渲染函数: ' + name);
      failed++;
      continue;
    }
    try {
      await fn();
      console.log('  [ok]   ' + name);
    } catch (e) {
      console.error('[FAIL] ' + name + ' 渲染异常: ' + (e && e.message ? e.message : e));
      failed++;
    }
  }
  if (failed > 0) {
    console.error('前端冒烟失败：' + failed + ' 个页面渲染异常');
    process.exit(1);
  }
  console.log('前端冒烟通过：' + PAGES.length + ' 个页面渲染正常');
})();
