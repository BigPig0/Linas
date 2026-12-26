'use strict';

/**
 * 单页面架构（所有角色共用 index.html）：
 *   - 普通用户页签 + 仅管理员可见的管理页签（用户/系统/审计）在同一页；
 *   - isAdmin() = 登录角色是否管理员，页签显隐与页内管理按钮都按它判定。
 */

const TOKEN_KEY = 'linas_token';
const ROLE_KEY = 'linas_role';
const state = {
  token: localStorage.getItem(TOKEN_KEY) || '',
  role: localStorage.getItem(ROLE_KEY) || '',
  ticket: '',        // 媒体票据（短时；用于缩略图/播放/下载 URL，避免长期令牌进 URL）
  ticketExp: 0,
  mediaRev: 1,       // 媒体图片缓存版本（元数据变更后自增，URL 随之变化以拿到新图）
  tab: 'dashboard',
  albumBy: 'date',   // 相册分组方式：date/day/place/type/format
  albumKey: '',      // 已选相册（空 = 显示相册列表）
  mediaQ: '',        // 媒体搜索词（空 = 不搜索）
  mediaOrder: 'time_desc', // 媒体排序：time_desc/time_asc/name/size_desc
  mediaTotal: 0,     // 当前筛选条件下的总数（收藏/翻页时就地更新）
  mediaSelect: false,     // 多选模式（点击卡片=选择，不打开灯箱）
  mediaSelected: {},      // path -> true（只存当前视图已加载的条目）
  mediaAnchor: null,      // Shift 范围选择的锚点（已加载列表下标）
  mediaLib: 0,            // 图库过滤：0/''=全部，'0'=共享相册，其它=外部图库 id
  mediaFav: false,        // 仅收藏（由位置下拉「收藏」控制）
  mediaLoc: '',           // 相册位置：'' 全部 | lib:0 相册 | lib:<id> 图库 | @fav 收藏
  mediaView: 'grid',      // 相册内容视图：grid | list
  mediaLay: layPref('linas_media_lay', 'layers') === 'single' ? 'single' : 'layers',
  filesShare: '',         // 文件页当前共享
  filesPath: '',          // 文件页当前相对路径
  mountId: 0,             // 存储页当前挂载
  mountPath: '',          // 存储页当前驱动内路径
  mountReadOnly: false,   // 当前挂载是否只读（拖拽上传用）
  mountQuery: '',         // 存储页搜索词
  mountSort: 'name_asc',  // 存储页排序
  mountView: 'list',      // 存储页视图：list/grid
  mountSelected: {},      // 存储页多选（rel 路径 -> true）
  mountGroups: [],        // 聚合页左侧分组顺序（账号级偏好）
  prefsLoaded: false,     // 账号偏好是否已从服务端加载
  filesRoots: [],         // 文件页位置列表（我的网盘 + 本地文件夹）
  filesSelected: {},      // 文件页多选（网盘模式）
  filesSelKey: '',        // 多选所属的 share|path
  filesFavTag: '',        // 文件收藏视图的标签筛选
  mediaFavTag: '',        // 相册收藏视图的标签筛选
  filesCache: null,       // 网盘目录数据缓存（share|path → data，用于视图切换不重拉）
  filesFavSet: null,      // 收藏集合缓存（Set）
  mountListCache: null,   // /api/mounts 列表缓存
  mountFavSet: null,      // 本地文件夹收藏集合缓存（Set）
  filesMountData: null,   // 本地文件夹目录数据缓存（mount|path → entries）
  filesPathView: false,   // 文件页按路径卡片视图
  filesList: '',          // '' | favorites
  filesSort: 'name_asc',  // name|mtime|size + _asc|_desc
  filesOffset: 0,
  filesLimit: 200,
  filesFavSet: null,
  syncAllDevices: false,
  downloadInfo: null,     // /api/downloads/roots 缓存（离线下载入口）
  downloadEnabled: false, // 离线下载是否启用（入口按钮显隐）
  scrollPos: {}           // tab -> 切页前的 window.scrollY
};
// 页面模式常量：管理控制台页内恒为 true，用户门户页内恒为 false
const isAdmin = () => state.role === 'admin';

/*==================== 主题与配色 ====================*/
const THEME_KEY = 'linas_theme';
const ACCENT_KEY = 'linas_accent';
const THEMES = [
  { id: 'paper', name: '纸感', mode: 'light', desc: '暖白纸感，衬线标题',
    swatches: ['#f7f6f3', '#1a1c22', '#bb1919'] },
  { id: 'cinema', name: '影院', mode: 'dark', desc: '近黑影院，暖金点睛',
    swatches: ['#0b0b0c', '#f3f0ea', '#d6b36a'] },
  { id: 'midnight', name: '午夜', mode: 'dark', desc: '深蓝夜色，电光青',
    swatches: ['#0a0f18', '#e8eefb', '#38e1c4'] },
  { id: 'ember', name: '暖夜', mode: 'dark', desc: '暖棕夜色，琥珀',
    swatches: ['#120e0b', '#f5e9dd', '#ff8a4c'] },
];
const ACCENT_SWATCHES = ['#bb1919', '#d6b36a', '#38e1c4', '#ff8a4c', '#4f7cff', '#2f9e6e'];

function themeById(id) {
  return THEMES.find(t => t.id === id) || THEMES[0];
}
function currentTheme() {
  return document.documentElement.getAttribute('data-theme') || 'paper';
}
function currentMode() {
  return document.documentElement.getAttribute('data-mode') === 'dark' ? 'dark' : 'light';
}
function accentInk(hex) {
  const m = /^#?([0-9a-f]{6})$/i.exec(String(hex || ''));
  if (!m) return '#ffffff';
  const n = parseInt(m[1], 16);
  const r = (n >> 16) & 255, g = (n >> 8) & 255, b = n & 255;
  const lum = (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255;
  return lum > 0.58 ? '#111111' : '#ffffff';
}
function applyAccent(hex, persist) {
  const value = String(hex || '').trim();
  const root = document.documentElement;
  if (!value) {
    root.style.removeProperty('--accent');
    root.style.removeProperty('--accent-action');
    root.style.removeProperty('--accent-ink');
  } else {
    root.style.setProperty('--accent', value);
    root.style.setProperty('--accent-action', value);
    root.style.setProperty('--accent-ink', accentInk(value));
  }
  if (persist) {
    try {
      if (value) localStorage.setItem(ACCENT_KEY, value);
      else localStorage.removeItem(ACCENT_KEY);
    } catch (e) { /* ignore */ }
    scheduleSavePreferences();
  }
}
function applyTheme(id, persist) {
  const theme = themeById(id);
  const root = document.documentElement;
  root.setAttribute('data-theme', theme.id);
  root.setAttribute('data-mode', theme.mode);
  let savedAccent = '';
  try { savedAccent = localStorage.getItem(ACCENT_KEY) || ''; } catch (e) { savedAccent = ''; }
  applyAccent(savedAccent, false);
  const meta = document.querySelector('meta[name="theme-color"]');
  if (meta) meta.setAttribute('content', theme.swatches[0]);
  const btn = document.getElementById('themeBtn');
  if (btn) btn.title = '主题与配色';
  if (persist) {
    try { localStorage.setItem(THEME_KEY, theme.id); }
    catch (e) { /* 隐私模式禁用存储时忽略 */ }
    scheduleSavePreferences();
  }
}
function toggleTheme() {
  openThemeDialog();
}

function openThemeDialog() {
  let dlg = document.getElementById('themeDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'themeDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box theme-box">' +
      '<h3>主题与配色</h3>' +
      '<p class="muted">主题与强调色跟随账号，本机缓存用于首屏避免闪烁；强调色用于按钮、链接和选中态。</p>' +
      '<div class="theme-grid" id="themeGrid"></div>' +
      '<div class="accent-panel">' +
        '<div class="accent-head"><span>强调色</span>' +
          '<button type="button" id="accentReset" class="linkbtn">恢复主题默认</button></div>' +
        '<div class="accent-row" id="accentSwatches"></div>' +
        '<label class="accent-custom">自定义 <input type="color" id="accentColor"></label>' +
      '</div>' +
      '<div class="modal-actions"><button type="button" id="themeClose">完成</button></div>' +
      '</div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#themeClose').onclick = () => { dlg.style.display = 'none'; };
    const grid = dlg.querySelector('#themeGrid');
    grid.innerHTML = THEMES.map(t =>
      '<button type="button" class="theme-card" data-theme-id="' + t.id + '">' +
        '<span class="theme-swatches">' +
          t.swatches.map(c => '<i style="background:' + c + '"></i>').join('') +
        '</span>' +
        '<b>' + t.name + '</b>' +
        '<small>' + t.desc + '</small>' +
      '</button>').join('');
    grid.querySelectorAll('[data-theme-id]').forEach(card => {
      card.onclick = () => {
        applyTheme(card.dataset.themeId, true);
        refreshThemeDialog();
      };
    });
    const sw = dlg.querySelector('#accentSwatches');
    sw.innerHTML = ACCENT_SWATCHES.map(c =>
      '<button type="button" class="accent-swatch" data-accent="' + c + '"' +
      ' style="background:' + c + '" title="' + c + '"></button>').join('');
    sw.querySelectorAll('[data-accent]').forEach(b => {
      b.onclick = () => {
        applyAccent(b.dataset.accent, true);
        refreshThemeDialog();
      };
    });
    dlg.querySelector('#accentColor').oninput = (ev) => {
      applyAccent(ev.target.value, true);
      refreshThemeDialog(ev.target.value);
    };
    dlg.querySelector('#accentReset').onclick = () => {
      applyAccent('', true);
      applyTheme(currentTheme(), false);
      refreshThemeDialog();
    };
  }
  dlg.style.display = 'flex';
  refreshThemeDialog();
}

function refreshThemeDialog(accentOverride) {
  const dlg = document.getElementById('themeDialog');
  if (!dlg) return;
  const cur = currentTheme();
  dlg.querySelectorAll('[data-theme-id]').forEach(card =>
    card.classList.toggle('active', card.dataset.themeId === cur));
  let accent = accentOverride || '';
  if (!accent) {
    try { accent = localStorage.getItem(ACCENT_KEY) || ''; } catch (e) { accent = ''; }
  }
  if (!accent)
    accent = getComputedStyle(document.documentElement).getPropertyValue('--accent').trim();
  const picker = dlg.querySelector('#accentColor');
  if (picker && /^#[0-9a-f]{6}$/i.test(accent)) picker.value = accent;
  dlg.querySelectorAll('[data-accent]').forEach(b =>
    b.classList.toggle('active', b.dataset.accent.toLowerCase() === String(accent).toLowerCase()));
}

/* 偏好同步：数据库存账号级配置，localStorage 只做首屏缓存 */
let prefsSaveTimer = 0;

function currentAccentValue() {
  try { return localStorage.getItem(ACCENT_KEY) || ''; } catch (e) { return ''; }
}

function scheduleSavePreferences() {
  if (!state.token) return;
  if (prefsSaveTimer) clearTimeout(prefsSaveTimer);
  prefsSaveTimer = setTimeout(() => {
    prefsSaveTimer = 0;
    savePreferences();
  }, 400);
}

async function savePreferences() {
  if (!state.token) return;
  try {
    await api('/api/profile/preferences', {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        theme: currentTheme(),
        accent: currentAccentValue(),
        ...(state.prefsLoaded && Array.isArray(state.mountGroups)
          ? { mountGroups: state.mountGroups } : {})
      })
    });
  } catch (e) { /* 离线/会话过期：本地已生效，下次登录会重试 */ }
}

async function loadPreferences() {
  if (!state.token) return;
  let prefs;
  try {
    prefs = await (await api('/api/profile/preferences')).json();
  } catch (e) {
    return;
  }
  if (!prefs || !prefs.configured) {
    // 服务端还没有记录：把本机当前值（含旧版分组顺序）作为账号初始值
    try {
      const localGroups = JSON.parse(localStorage.getItem(MOUNT_GROUP_ORDER_KEY) || '[]');
      if (Array.isArray(localGroups)) state.mountGroups = localGroups;
    } catch (e) { /* ignore */ }
    state.prefsLoaded = true;
    scheduleSavePreferences();
    return;
  }
  const theme = THEMES.some(t => t.id === prefs.theme) ? prefs.theme : 'paper';
  const accent = String(prefs.accent || '');
  const hasGroups = Array.isArray(prefs.mountGroups);
  if (hasGroups) {
    state.mountGroups = prefs.mountGroups.filter(id => typeof id === 'string');
  } else {
    // 旧记录只有主题/强调色：沿用本机分组顺序并补写回账号
    try {
      const localGroups = JSON.parse(localStorage.getItem(MOUNT_GROUP_ORDER_KEY) || '[]');
      if (Array.isArray(localGroups)) state.mountGroups = localGroups;
    } catch (e) { /* ignore */ }
  }
  state.prefsLoaded = true;
  try {
    localStorage.setItem(THEME_KEY, theme);
    if (accent) localStorage.setItem(ACCENT_KEY, accent);
    else localStorage.removeItem(ACCENT_KEY);
    localStorage.setItem(MOUNT_GROUP_ORDER_KEY, JSON.stringify(state.mountGroups));
  } catch (e) { /* ignore */ }
  applyTheme(theme, false);      // 内部会应用 localStorage 里的强调色
  applyAccent(accent, false);
  if (!hasGroups) scheduleSavePreferences();
}

let ws = null;
let wsSuspended = false;
let wsBackoffMs = 3000;          // 穿透隧道拥塞时避免 3s 固定高频重连轰炸

function connectWS() {
  if (ws || wsSuspended) return;
  const proto = location.protocol === 'https:' ? 'wss' : 'ws';
  ws = new WebSocket(`${proto}://${location.host}/ws?ticket=${encodeURIComponent(state.ticket || '')}`);
  ws.onopen = () => { $('wsStatus').textContent = 'WS 已连接'; wsBackoffMs = 3000; };
  ws.onclose = () => {
    $('wsStatus').textContent = '';
    ws = null;
    // 页面进入 bfcache 时由 pagehide 主动关闭，不在这里重连
    if (!wsSuspended && (state.token || state.ticket)) {
      setTimeout(connectWS, wsBackoffMs);
      wsBackoffMs = Math.min(wsBackoffMs * 2, 60000);   // 指数退避，上限 60s
    }
  };
  ws.onerror = () => { $('wsStatus').textContent = 'WS 连接失败'; };
  ws.onmessage = (e) => handleWs(JSON.parse(e.data));
}

function disconnectWS() {
  if (ws) { ws.close(); ws = null; }
}

function handleWs(msg) {
  if (!msg || !msg.topic) return;
  if (msg.topic === 'media.scan') {
    const d = msg.data || {};
    if (d.state === 'start') $('wsStatus').textContent = '扫描中…';
    else if (d.state === 'progress') $('wsStatus').textContent = `扫描中… 已更新 ${d.indexed}`;
    else if (d.state === 'done') $('wsStatus').textContent = `扫描完成：更新 ${d.indexed}，跳过 ${d.skipped}，删除 ${d.removed}`;
    if (state.tab === 'media') loadTab('media');
  }
  if (msg.topic === 'backup.task') {
    const d = msg.data || {};
    if (d.state === 'start') $('wsStatus').textContent = `备份 ${d.task} 执行中…`;
    else if (d.state === 'done') $('wsStatus').textContent =
      `备份 ${d.task} 完成：复制 ${d.copied}${d.deleted ? '，删除 ' + d.deleted : ''}`;
    else if (d.state === 'cancelled') $('wsStatus').textContent = `备份 ${d.task} 已取消`;
    else if (d.state === 'error') $('wsStatus').textContent = `备份 ${d.task} 失败：${d.error || ''}`;
    // start 也要刷新：定时任务启动后页面需显示实时进度与“取消”按钮
    if (state.tab === 'backup') setTimeout(() => loadTab('backup'), 300);
  }
  if (msg.topic === 'backup.verify') {
    const d = msg.data || {};
    if (d.state === 'start') $('wsStatus').textContent = `校验 ${d.task} 开始…`;
    else if (d.state === 'progress') {
      const bad = (d.mismatch || 0) + (d.missing || 0) +
                  (d.sizeMismatch || 0) + (d.unreadable || 0);
      $('wsStatus').textContent = `校验 ${d.task}：${d.checked}/${d.total}` +
        (bad ? `（异常 ${bad}）` : '');
    }
    else if (d.state === 'done') {
      $('wsStatus').textContent = `校验完成：${d.task}，${d.ok} 项一致`;
      if (state.tab === 'backup') setTimeout(() => loadTab('backup'), 400);
    } else if (d.state === 'error') {
      $('wsStatus').textContent = `校验失败：${d.task}`;
      notify(`备份校验失败：${d.task}${d.error ? '（' + d.error + '）' : ''}`);
      if (state.tab === 'backup') setTimeout(() => loadTab('backup'), 400);
    }
  }
  if (msg.topic === 'download.done') {
    const d = msg.data || {};
    notify(`下载完成：${d.name || ('任务 ' + d.id)}`);
    if (document.getElementById('downloadTasksDialog')) refreshDownloadTasks();
    if (state.tab === 'files') setTimeout(() => refreshFilesView(), 300);
  }
  if (msg.topic === 'download.error') {
    const d = msg.data || {};
    notify(`下载失败：${d.error || ('任务 ' + d.id)}`, 'error');
    if (document.getElementById('downloadTasksDialog')) refreshDownloadTasks();
  }
}

const $ = (id) => document.getElementById(id);

/* HTML 转义：所有来自服务端的文本进入 innerHTML 前必须过这里（防存储型 XSS） */
function esc(v) {
  if (v === null || v === undefined) return '';
  return String(v)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

/*==================== URL 状态（#tab?...）与滚动位置记忆 ====================*/
const HASH_TABS = ['dashboard', 'shares', 'video', 'music', 'media',
                   'files', 'downloads', 'sync', 'backup', 'users', 'system', 'settings', 'audit',
                   'mounts', 'rdesk'];
/**
 * 页签集合：用户页签所有登录用户可见；管理页签（用户/系统/设置/审计）仅管理员可见。
 * 共享 / 备份是两类角色都使用的功能，共用同一页签（管理按钮只对管理员出现）。
 * 「系统」= 运行状态/数据库维护/日志/磁盘与存储；「设置」= 各模块的可配置项。
 */
const USER_TABS = ['dashboard', 'video', 'music', 'media',
                   'files', 'downloads', 'sync', 'backup', 'rdesk', 'mounts', 'shares'];
/** 仅管理员可见的管理页签（普通用户的页签里不出现） */
const ADMIN_ONLY_TABS = ['users', 'system', 'settings', 'audit'];
function tabsForRole() {
  return isAdmin() ? USER_TABS.concat(ADMIN_ONLY_TABS) : USER_TABS.slice();
}
function tabAllowed(tab) { return tabsForRole().indexOf(tab) >= 0; }
function defaultTabForRole() { return 'dashboard'; }
const ALBUM_BYS = ['date', 'day', 'place', 'type', 'format', 'path', 'person', 'object', 'scene'];
const MEDIA_ORDERS = ['time_desc', 'time_asc', 'name', 'size_desc'];

/** 当前状态 → 可分享的 hash；媒体/文件页带上筛选与路径 */
function stateHash() {
  let h = '#' + state.tab;
  const q = new URLSearchParams();
  if (state.tab === 'media') {
    if (state.albumBy && state.albumBy !== 'date') q.set('by', state.albumBy);
    if (state.albumKey) q.set('album', state.albumKey);
    if (state.mediaQ) q.set('q', state.mediaQ);
    if (state.mediaOrder && state.mediaOrder !== 'time_desc') q.set('order', state.mediaOrder);
    if (state.mediaLib) q.set('lib', String(state.mediaLib));
    if (state.mediaFav) q.set('fav', '1');
  } else if (state.tab === 'files') {
    if (state.filesShare) q.set('share', state.filesShare);
    if (state.filesPath) q.set('path', state.filesPath);
  } else if (state.tab === 'rdesk') {
    if (state.rdeskFocusId) q.set('id', state.rdeskFocusId);
  }
  const s = q.toString();
  return s ? h + '?' + s : h;
}

/** 解析外部 hash；未知页签返回 null（不改变当前视图） */
function parseHash(hash) {
  const raw = String(hash || '').replace(/^#/, '');
  if (!raw) return null;
  const i = raw.indexOf('?');
  const tab = i < 0 ? raw : raw.slice(0, i);
  if (HASH_TABS.indexOf(tab) < 0) return null;
  return { tab: tab, params: new URLSearchParams(i < 0 ? '' : raw.slice(i + 1)) };
}

/** 把 hash 写回 state；媒体/文件页缺省参数会重置为该页默认视图 */
function applyHash(hash) {
  const h = parseHash(hash);
  if (!h) return false;
  state.tab = h.tab;
  const p = h.params;
  if (h.tab === 'media') {
    const by = p.get('by') || 'date';
    state.albumBy = ALBUM_BYS.indexOf(by) >= 0 ? by : 'date';
    state.albumKey = p.get('album') || '';
    state.mediaQ = p.get('q') || '';
    const order = p.get('order') || 'time_desc';
    state.mediaOrder = MEDIA_ORDERS.indexOf(order) >= 0 ? order : 'time_desc';
    state.mediaLib = p.has('lib') ? p.get('lib') : 0;
    state.mediaFav = p.get('fav') === '1';
    if (state.mediaFav) state.mediaLoc = '@fav';
    else if (!p.has('lib')) state.mediaLoc = '';
    else state.mediaLoc = String(state.mediaLib) === '0'
      ? 'lib:0' : 'lib:' + state.mediaLib;
  } else if (h.tab === 'files') {
    state.filesShare = p.get('share') || '';
    state.filesPath = p.get('path') || '';
  } else if (h.tab === 'rdesk') {
    // 远程桌面深链：#rdesk?id=<设备ID> → 打开该页签并定位/高亮该设备
    state.rdeskFocusId = p.get('id') || '';
  }
  return true;
}

/** 地址栏同步：replaceState 不产生历史记录，也不会触发 hashchange */
function syncHash() {
  if (!state.token || typeof location === 'undefined') return;
  const h = stateHash();
  if (location.hash === h) return;
  if (typeof history === 'undefined' || !history.replaceState) return;
  try { history.replaceState(null, '', h); } catch (e) { /* 特殊协议下忽略 */ }
}

/** 滚动位置记忆（按页签） */
function rememberScroll(tab, y) {
  if (!tab) return;
  const n = Number(y);
  state.scrollPos[tab] = Number.isFinite(n) && n > 0 ? Math.round(n) : 0;
}

function savedScroll(tab) {
  const n = Number(state.scrollPos[tab]);
  return Number.isFinite(n) && n > 0 ? n : 0;
}

function scrollPageTop() {
  const panel = typeof document !== 'undefined' ? document.getElementById('panel') : null;
  if (panel) panel.scrollTop = 0;
  if (typeof window !== 'undefined' && typeof window.scrollTo === 'function')
    window.scrollTo(0, 0);
}

/*==================== 全局快捷键 ====================*/
const SHORTCUT_TABS = HASH_TABS.slice(0, 9);   // Alt+1..9 对应前 9 个页签
const SEARCH_IDS = { media: 'mediaSearch', video: 'vSearch', music: 'mSearch' };

/** 纯函数：按键 → 动作（便于交互测试）；typing 表示焦点在输入框/下拉中 */
function shortcutAction(e, typing) {
  if (!e) return '';
  if (e.altKey && !e.ctrlKey && !e.metaKey) {
    const k = String(e.key || '');
    let slot = (k >= '1' && k <= '9') ? k : '';
    // macOS 的 Alt+数字会生成特殊字符（如 ¡），用物理键位兜底
    if (!slot && /^Digit[1-9]$/.test(String(e.code || '')))
      slot = String(e.code).slice(5);
    if (slot) return 'tab:' + SHORTCUT_TABS[Number(slot) - 1];
    if (k.toLowerCase() === 't') return 'theme';
    return '';
  }
  if (typing) return '';
  if (e.key === '?') return 'help';
  if (e.key === '/') return 'search';
  return '';
}

function isTypingTarget(el) {
  if (!el) return false;
  const tag = (el.tagName || '').toLowerCase();
  return tag === 'input' || tag === 'textarea' || tag === 'select' || !!el.isContentEditable;
}

function searchInputId(tab) {
  return SEARCH_IDS[tab] || '';
}

/** 弹窗/灯箱遮罩打开时，除主题切换外不响应全局快捷键 */
function anyModalOpen() {
  if (openModalCount > 0) return true;
  if (document.getElementById('lightbox')) return true;
  const list = document.querySelectorAll ? document.querySelectorAll('.modal') : [];
  for (const m of list) {
    if (m && m.parentNode && m.style && m.style.display !== 'none') return true;
  }
  return false;
}

function goTab(tab) {
  if (!tabAllowed(tab)) { notify('该页签仅管理员可见'); return; }
  if (tab === state.tab) return;
  // 页签切换留一条历史记录；筛选变化仍用 replaceState（由 syncHash 处理）
  if (typeof history !== 'undefined' && history.pushState) {
    try { history.pushState({ tab: tab }, '', '#' + tab); } catch (e) { /* 忽略 */ }
  }
  loadTab(tab);
}

function openShortcutHelp() {
  if (openModalCount > 0 || document.getElementById('shortcutDialog')) return;
  const dlg = document.createElement('div');
  dlg.id = 'shortcutDialog';
  dlg.className = 'modal';
  dlg.innerHTML =
    '<div class="modal-box shortcut-box">' +
    '<h3>键盘快捷键</h3>' +
    '<table class="shortcuts"><tbody>' +
    '<tr><td><kbd>Alt</kbd> + <kbd>1</kbd>…<kbd>9</kbd></td><td>切换页签（磁盘 … 用户）</td></tr>' +
    '<tr><td><kbd>/</kbd></td><td>聚焦相册 / 影视 / 音乐搜索框</td></tr>' +
    '<tr><td><kbd>?</kbd></td><td>打开本帮助</td></tr>' +
    '<tr><td><kbd>Alt</kbd> + <kbd>T</kbd></td><td>深色 / 浅色主题</td></tr>' +
    '<tr><td><kbd>Esc</kbd></td><td>关闭弹窗 / 灯箱</td></tr>' +
    '</tbody></table>' +
    '<div class="modal-actions"><button id="shortcutClose" type="button" class="primary">知道了</button></div>' +
    '</div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  const close = () => {
    document.removeEventListener('keydown', onKey);
    openModalCount = Math.max(0, openModalCount - 1);
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  const onKey = (e) => { if (e.key === 'Escape') { e.preventDefault(); close(); } };
  dlg.querySelector('#shortcutClose').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  document.addEventListener('keydown', onKey);
  openModalCount++;
  const btn = dlg.querySelector('#shortcutClose');
  if (btn && btn.focus) btn.focus();
}

function handleShortcut(e) {
  if (!state.token) return;
  const action = shortcutAction(e, isTypingTarget(e.target));
  if (!action) return;
  if (action !== 'theme' && anyModalOpen()) return;
  if (action.indexOf('tab:') === 0) {
    e.preventDefault();
    goTab(action.slice(4));
  } else if (action === 'theme') {
    e.preventDefault();
    toggleTheme();
  } else if (action === 'help') {
    e.preventDefault();
    openShortcutHelp();
  } else if (action === 'search') {
    const id = searchInputId(state.tab);
    if (!id) { notify('当前页没有搜索框'); return; }
    e.preventDefault();
    const el = document.getElementById(id);
    if (el && el.focus) el.focus();
  }
}

/*==================== 通知与确认（非阻塞） ====================*/

/* 当前打开的模态框数量：灯箱/播放器的键盘处理要避开弹窗（否则 Esc 会同时关掉两层） */
let openModalCount = 0;

/**
 * 右下角通知：替代原生 alert()（会阻塞页面且样式不可控）。
 * 失败类文案自动用红色并延长展示时间；点击 × 立即关闭。
 */
function toast(message, type, timeoutMs) {
  const text = String(message === null || message === undefined ? '' : message);
  const kind = type || (/失败|错误|无法|不允许|未配置|不足|无效|过期|异常|不可用/.test(text)
    ? 'error' : 'ok');
  let host = document.getElementById('toastHost');
  if (!host) {
    host = document.createElement('div');
    host.id = 'toastHost';
    host.className = 'toast-host';
    document.body.appendChild(host);
  }
  const box = document.createElement('div');
  box.className = 'toast ' + kind;
  box.setAttribute('role', kind === 'error' ? 'alert' : 'status');
  const msg = document.createElement('div');
  msg.className = 'toast-msg';
  msg.textContent = text;
  const close = document.createElement('button');
  close.className = 'toast-close';
  close.type = 'button';
  close.textContent = '×';
  close.setAttribute('aria-label', '关闭通知');
  close.onclick = () => { if (box.parentNode) box.parentNode.removeChild(box); };
  box.appendChild(msg);
  box.appendChild(close);
  host.appendChild(box);
  const ttl = timeoutMs || (kind === 'error'
    ? Math.min(12000, 5000 + text.length * 40)
    : Math.min(6000, 2500 + text.length * 25));
  setTimeout(() => { if (box.parentNode) box.parentNode.removeChild(box); }, ttl);
  return box;
}

/** 所有原先的 alert() 调用点统一走这里 */
function notify(message, type) { return toast(message, type); }

/**
 * 异步确认框：替代原生 confirm()（同步阻塞、样式不可控）。
 * 返回 Promise<boolean>；Enter = 确定，Esc/点遮罩 = 取消。
 */
/** 信息弹窗（HTML 内容由调用方转义） */
function modalInfo(title, html) {
  return new Promise((resolve) => {
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    dlg.innerHTML =
      '<div class="modal-box confirm-box"><h3>' + esc(title) + '</h3>' +
      '<div class="info-body">' + html + '</div>' +
      '<div class="modal-actions"><button id="infoClose" type="button" class="primary">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve();
    };
    const onKey = (e) => { if (e.key === 'Escape' || e.key === 'Enter') finish(); };
    dlg.querySelector('#infoClose').onclick = finish;
    dlg.onclick = (e) => { if (e.target === dlg) finish(); };
    document.addEventListener('keydown', onKey);
    openModalCount++;
    const btn = dlg.querySelector('#infoClose');
    if (btn && btn.focus) btn.focus();
  });
}

function modalConfirm(message, opts) {
  const o = opts || {};
  return new Promise((resolve) => {
    const dlg = document.createElement('div');
    dlg.id = 'confirmDialog';
    dlg.className = 'modal';
    dlg.innerHTML =
      '<div class="modal-box confirm-box">' +
      '<h3>' + esc(o.title || '请确认') + '</h3>' +
      '<p class="confirm-msg">' + esc(message) + '</p>' +
      '<div class="modal-actions">' +
      '<button id="cfCancel" type="button">' + esc(o.cancelText || '取消') + '</button>' +
      '<button id="cfOk" type="button" class="' + (o.danger ? 'danger' : 'primary') + '">' +
      esc(o.okText || '确定') + '</button>' +
      '</div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    let done = false;
    const finish = (value) => {
      if (done) return;
      done = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(value);
    };
    const onKey = (e) => {
      if (e.key === 'Escape') finish(false);
      else if (e.key === 'Enter') finish(true);
    };
    dlg.querySelector('#cfOk').onclick = () => finish(true);
    dlg.querySelector('#cfCancel').onclick = () => finish(false);
    dlg.onclick = (e) => { if (e.target === dlg) finish(false); };
    document.addEventListener('keydown', onKey);
    openModalCount++;
    const ok = dlg.querySelector('#cfOk');
    if (ok && ok.focus) ok.focus();
  });
}

/** 异步输入框：替代原生 prompt()，返回 Promise<string|null> */
function modalPrompt(message, defaultValue, opts) {
  const o = opts || {};
  return new Promise((resolve) => {
    const dlg = document.createElement('div');
    dlg.id = 'promptDialog';
    dlg.className = 'modal';
    dlg.innerHTML =
      '<div class="modal-box confirm-box">' +
      '<h3>' + esc(o.title || '请输入') + '</h3>' +
      '<p class="confirm-msg">' + esc(message) + '</p>' +
      '<input id="pmInput" type="' + (o.password ? 'password' : 'text') + '">' +
      '<div class="modal-actions">' +
      '<button id="pmCancel" type="button">取消</button>' +
      '<button id="pmOk" type="button" class="primary">确定</button>' +
      '</div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    const input = dlg.querySelector('#pmInput');
    input.value = defaultValue === undefined || defaultValue === null ? '' : String(defaultValue);
    let done = false;
    const finish = (value) => {
      if (done) return;
      done = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(value);
    };
    const onKey = (e) => {
      if (e.key === 'Escape') finish(null);
      else if (e.key === 'Enter') finish(input.value);
    };
    dlg.querySelector('#pmOk').onclick = () => finish(input.value);
    dlg.querySelector('#pmCancel').onclick = () => finish(null);
    dlg.onclick = (e) => { if (e.target === dlg) finish(null); };
    document.addEventListener('keydown', onKey);
    openModalCount++;
    if (input.focus) input.focus();
    if (input.select) input.select();
  });
}

/**
 * 通用表单弹窗：把原本「连续多次 modalPrompt」的流程合并为一个对话框。
 *
 * fields: [{ key, label, type, value, placeholder, hint, options }]
 *   type: 'text'（默认）/ 'password' / 'number' / 'textarea' / 'select'
 *   select 需给出 options: [{ v, label }]
 * opts: { okText, wide, validate(values) -> string|'' }  validate 返回错误文案则不关闭
 *
 * 返回 Promise<object|null>：确定 → { key: 字符串值 }；取消/关闭 → null。
 */
function openFormDialog(title, fields, opts = {}) {
  return new Promise((resolve) => {
    const control = (f) => {
      const id = 'ff-' + f.key;
      if (f.type === 'select') {
        return `<select id="${id}">` + (f.options || []).map(o =>
          `<option value="${esc(o.v)}"${String(o.v) === String(f.value == null ? '' : f.value)
            ? ' selected' : ''}>${esc(o.label == null ? o.v : o.label)}</option>`).join('') +
          '</select>';
      }
      if (f.type === 'textarea') {
        return `<textarea id="${id}" rows="${f.rows || 3}"` +
          `${f.placeholder ? ` placeholder="${esc(f.placeholder)}"` : ''}>` +
          `${esc(f.value == null ? '' : f.value)}</textarea>`;
      }
      const t = f.type === 'password' ? 'password' : f.type === 'number' ? 'number' : 'text';
      const input = `<input id="${id}" name="${esc(id)}" type="${t}"` +
        ` value="${esc(f.value == null ? '' : f.value)}"` +
        `${f.placeholder ? ` placeholder="${esc(f.placeholder)}"` : ''}` +
        `${f.type === 'number' ? ' min="0" step="any"' : ''}` +
        `${f.type === 'password'
            ? ' autocomplete="new-password" spellcheck="false" data-lpignore="true" data-1p-ignore="true"'
            : ' autocomplete="off"'}>`;
      if (f.pick === 'dir')    // 服务器路径：输入框旁加「浏览」按钮（目录选择弹窗）
        return `<span class="pick-group">${input}` +
          `<button type="button" class="ff-pickbtn" data-for="${id}">浏览…</button></span>`;
      return input;
    };
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    if (opts.wide) dlg.innerHTML = '<div class="modal-box wide share-form">';
    else dlg.innerHTML = '<div class="modal-box share-form">';
    dlg.firstChild.innerHTML += '<h3>' + esc(title) + '</h3>' +
      fields.map(f => '<label>' + esc(f.label) + control(f) +
        (f.hint ? `<small class="muted">${esc(f.hint)}</small>` : '') + '</label>').join('') +
      '<p id="ffError" class="error"></p>' +
      '<div class="modal-actions">' +
      '<button id="ffCancel" type="button">取消</button>' +
      '<button id="ffOk" type="button" class="primary">' + esc(opts.okText || '确定') + '</button>' +
      '</div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    // 浏览器可能把已保存凭据自动填进口令框；没有默认值的口令字段主动清空一次
    const emptyPasswords = fields
      .filter(f => f.type === 'password' && (f.value == null || f.value === ''))
      .map(f => 'ff-' + f.key);
    if (emptyPasswords.length) {
      dlg.querySelectorAll('input[type="password"]').forEach(el =>
        el.addEventListener('input', () => { el.dataset.userTyped = '1'; }));
      setTimeout(() => {
        for (const id of emptyPasswords) {
          const el = dlg.querySelector('#' + id);
          if (el && !el.dataset.userTyped) el.value = '';
        }
      }, 80);
    }
    let done = false;
    const finish = (values) => {
      if (done) return;
      done = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(values);
    };
    const collect = () => {
      const values = {};
      for (const f of fields) {
        const el = dlg.querySelector('#ff-' + f.key);
        values[f.key] = el ? el.value : '';
      }
      return values;
    };
    const ok = () => {
      const values = collect();
      const err = opts.validate ? opts.validate(values) : '';
      const errEl = dlg.querySelector('#ffError');
      if (err) { if (errEl) errEl.textContent = err; return; }
      finish(values);
    };
    const onKey = (e) => {
      if (e.key === 'Escape') finish(null);
      else if (e.key === 'Enter' && e.target && e.target.tagName !== 'TEXTAREA'
               && e.target.tagName !== 'SELECT') ok();
    };
    // 路径字段的「浏览」按钮：打开目录选择弹窗，选中后回填（multi=逗号分隔多个时追加）
    dlg.querySelectorAll('.ff-pickbtn').forEach(btn => {
      btn.onclick = async () => {
        const inp = dlg.querySelector('#' + btn.dataset.for);
        const f = fields.find(x => 'ff-' + x.key === btn.dataset.for);
        if (!inp) return;
        const first = String(inp.value || '').split(/[,;]/)[0].trim();
        const start = isAbsFsPath(first) ? first : '';   // 相对路径从默认视图开始
        const picked = await openFsPicker({ start: start, title: f ? f.label : '' });
        if (picked == null) return;
        inp.value = (f && f.pickMulti && String(inp.value || '').trim())
          ? inp.value.trim() + ', ' + picked
          : picked;
      };
    });
    dlg.querySelector('#ffOk').onclick = ok;
    dlg.querySelector('#ffCancel').onclick = () => finish(null);
    dlg.onclick = (e) => { if (e.target === dlg) finish(null); };
    document.addEventListener('keydown', onKey);
    openModalCount++;
    const first = dlg.querySelector('.modal-box input, .modal-box select, .modal-box textarea');
    if (first && first.focus) first.focus();
  });
}

/** 简单防抖（搜索输入用） */
function debounce(fn, ms) {
  let timer = 0;
  return function (...args) {
    clearTimeout(timer);
    timer = setTimeout(() => fn.apply(this, args), ms);
  };
}

/*==================== 上传进度（XHR，可取消） ====================*/

/** 上传进度条：toast() 只支持纯文本，这里单独构造带 <progress> 的卡片 */
function uploadProgressToast(title) {
  let host = document.getElementById('toastHost');
  if (!host) {
    host = document.createElement('div');
    host.id = 'toastHost';
    host.className = 'toast-host';
    document.body.appendChild(host);
  }
  const box = document.createElement('div');
  box.className = 'toast progress upload-toast';
  const msg = document.createElement('div');
  msg.className = 'toast-msg';
  const label = document.createElement('div');
  label.className = 'upload-label';
  label.textContent = title;
  const bar = document.createElement('progress');
  bar.className = 'upload-bar';
  bar.max = 1;
  bar.value = 0;
  msg.appendChild(label);
  msg.appendChild(bar);
  const cancel = document.createElement('button');
  cancel.type = 'button';
  cancel.className = 'toast-close upload-cancel';
  cancel.textContent = '取消';
  box.appendChild(msg);
  box.appendChild(cancel);
  host.appendChild(box);
  return {
    label, bar, cancel,
    close() { if (box.parentNode) box.parentNode.removeChild(box); },
  };
}

/**
 * 顺序上传一批文件：XHR 提供上传进度，可随时取消。
 * fetch 拿不到上传进度，所以这里单独走 XMLHttpRequest；
 * 其余行为（Bearer 令牌、401 回登录页、错误体解析）与 api() 保持一致。
 */
async function uploadFilesWithProgress(files, urlOf) {
  const totalBytes = files.reduce((sum, f) => sum + (f.size || 0), 0) || 1;
  let doneBytes = 0, ok = 0, failed = 0, canceled = false;
  let current = null;
  const ui = uploadProgressToast(`准备上传 ${files.length} 个文件…`);
  ui.cancel.onclick = () => {
    canceled = true;
    if (current) { try { current.abort(); } catch (e) { /* 已结束 */ } }
  };
  for (let i = 0; i < files.length && !canceled; ++i) {
    const f = files[i];
    ui.label.textContent = `上传 ${i + 1}/${files.length}：${f.name}`;
    try {
      await new Promise((resolve, reject) => {
        const xhr = new XMLHttpRequest();
        current = xhr;
        xhr.open('PUT', urlOf(f), true);
        xhr.setRequestHeader('Authorization', 'Bearer ' + state.token);
        xhr.setRequestHeader('Content-Type', 'application/octet-stream');
        xhr.upload.onprogress = (e) => {
          if (!e.lengthComputable) return;
          ui.bar.max = totalBytes;
          ui.bar.value = doneBytes + e.loaded;
          const pct = Math.round(e.loaded * 100 / (e.total || 1));
          ui.label.textContent = `上传 ${i + 1}/${files.length}：${f.name}（${pct}%）`;
        };
        xhr.onload = () => {
          if (xhr.status === 401) {
            handleUnauthorized();
            reject(new Error('登录已过期，请重新登录'));
          } else if (xhr.status >= 200 && xhr.status < 300) {
            resolve();
          } else {
            let msg = 'HTTP ' + xhr.status;
            try {
              const body = JSON.parse(xhr.responseText || '{}');
              if (body && body.error) msg = body.error;
            } catch (e) { /* 非 JSON 错误体，用状态码兜底 */ }
            reject(new Error(msg));
          }
        };
        xhr.onerror = () => reject(new Error('网络错误'));
        xhr.onabort = () => reject(new Error('已取消'));
        xhr.send(f);
      });
      ok++;
    } catch (e) {
      if (canceled) break;
      failed++;
      notify(`上传 ${f.name} 失败：` + e);
    }
    doneBytes += (f.size || 0);
  }
  current = null;
  ui.bar.max = totalBytes;
  ui.bar.value = canceled ? Math.min(doneBytes, totalBytes) : totalBytes;
  ui.label.textContent = canceled
    ? `已取消：成功 ${ok} 个，未完成 ${files.length - ok - failed} 个`
    : `上传完成：成功 ${ok} 个${failed ? '，失败 ' + failed + ' 个' : ''}`;
  ui.cancel.textContent = '关闭';
  ui.cancel.onclick = () => ui.close();
  if (!canceled && !failed) setTimeout(() => ui.close(), 2500);
  return { ok, failed, canceled };
}

function api(path, options = {}) {
  const headers = Object.assign({ 'Authorization': 'Bearer ' + state.token },
                                options.headers || {});
  return fetch(path, Object.assign({}, options, { headers })).then(async (res) => {
    if (res.status === 401) {
      handleUnauthorized();
      throw new Error('登录已过期，请重新登录');
    }
    if (!res.ok) {
      let msg = 'HTTP ' + res.status;
      try {
        const body = await res.json();
        if (body && body.error) msg = body.error;
      } catch (e) { /* 非 JSON 错误体，用状态码兜底 */ }
      const err = new Error(msg);
      err.status = res.status;
      throw err;
    }
    return res;
  });
}

/* 会话失效：回到登录页（避免 401 被当成空数据） */
let handlingUnauthorized = false;
function handleUnauthorized() {
  if (handlingUnauthorized) return;
  handlingUnauthorized = true;
  disconnectWS();
  state.token = '';
  state.role = '';
  state.prefsLoaded = false;
  state.mountGroups = [];
  localStorage.removeItem(TOKEN_KEY);
  localStorage.removeItem(ROLE_KEY);
  showLogin();
  setTimeout(() => { handlingUnauthorized = false; }, 500);
}

async function login(username, password) {
  const res = await fetch('/api/login', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ username, password })
  });
  if (!res.ok) throw new Error('用户名或密码错误');
  const data = await res.json();
  state.token = data.token;
  state.role = data.role || 'user';
  localStorage.setItem(TOKEN_KEY, state.token);
  localStorage.setItem(ROLE_KEY, state.role);
}

/* 签发/续期媒体票据：长期令牌只走 Authorization 头，URL 里只用短时票据 */
/* 签发/续期媒体票据：长期令牌只走 Authorization 头，URL 里只用短时票据。
 * 失败（如穿透隧道 502）时保留旧票继续用——旧票通常仍在有效期内；
 * 清空旧票会让后续 WS 以空票连接，必然失败且加剧隧道拥塞。 */
async function refreshTicket() {
  if (!state.token) return;
  try {
    // ttl 取上限 3600s：同一张票同时供控制台 /ws 与 rdesk 引擎页（localStorage
    // 共享）使用——rdesk 页打开后可能数小时内才发起中继连接，短票会过期。
    const r = await api('/api/ticket?ttl=3600', { method: 'POST' });
    const d = await r.json();
    state.ticket = d.ticket || '';
    state.ticketExp = d.expiresAt || 0;
    // rdesk 远控页同源读取（信令/中继 WS 鉴权用）；同源跨标签共享，
    // 引擎每次建 WS 都拿到当前票。失败时沿用旧票（见下）。
    if (state.ticket) {
      try { localStorage.setItem('rdeskTicket', state.ticket); } catch (e) {}
    }
  } catch (e) {
    if (state.ticket) $('wsStatus').textContent = '票据续期失败，沿用旧票据';
  }
}

function logout() {
  disconnectWS();
  api('/api/logout', { method: 'POST' }).catch(() => {});
  if (state.ticketTimer) { clearInterval(state.ticketTimer); state.ticketTimer = 0; }
  state.token = '';
  state.role = '';
  state.ticket = '';
  try { localStorage.removeItem('rdeskTicket'); } catch (e) {}
  state.prefsLoaded = false;
  state.mountGroups = [];
  localStorage.removeItem(TOKEN_KEY);
  localStorage.removeItem(ROLE_KEY);
  showLogin();
}

function showLogin() {
  $('loginView').hidden = false;
  $('mainView').hidden = true;
  $('logoutBtn').hidden = true;
  $('userBox').hidden = true;
  $('status').textContent = '';
}

async function showMain() {
  // 登录页可能改过 hash：进入主界面时以当前地址为准
  if (typeof location !== 'undefined' && location.hash) applyHash(location.hash);
  await loadPreferences();               // 先对齐账号偏好，避免进主界面后主题跳变
  if (!state.token) return;              // 会话已失效时 handleUnauthorized 已切回登录页
  $('loginView').hidden = true;
  $('mainView').hidden = false;
  $('logoutBtn').hidden = false;
  // 页签按角色显隐：管理页签只有管理员可见
  document.querySelectorAll('.tab[data-tab]')
    .forEach(b => { b.hidden = !tabAllowed(b.dataset.tab); });
  if (!tabAllowed(state.tab))
    state.tab = defaultTabForRole();
  $('status').textContent = isAdmin() ? '已登录（管理员）' : '已登录';
  $('userBox').hidden = false;
  // 先签发媒体票据（媒体 URL 只用票据；长期令牌仅走 Authorization 头）
  await refreshTicket();
  if (state.ticketTimer) clearInterval(state.ticketTimer);
  state.ticketTimer = setInterval(refreshTicket, 5 * 60 * 1000);
  loadProfile();
  connectWS();
  loadTab(state.tab);
}

function humanSize(bytes) {
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let v = bytes, i = 0;
  while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
  return v.toFixed(i === 0 ? 0 : 1) + ' ' + units[i];
}

function humanDuration(ms) {
  const total = Math.round(ms / 1000);
  const h = Math.floor(total / 3600), m = Math.floor((total % 3600) / 60), s2 = total % 60;
  const pad = (v) => String(v).padStart(2, '0');
  return h > 0 ? `${h}:${pad(m)}:${pad(s2)}` : `${m}:${pad(s2)}`;
}

function fmtTime(epoch) {
  return epoch ? new Date(epoch * 1000).toLocaleString() : '-';
}

/**
 * 极简内联 SVG 折线/面积图（无外部依赖）。
 * points: [{ts, value}]；opts: {width, height, color, fmt, unit}
 */
function svgTrend(points, opts = {}) {
  if (!points || points.length < 2)
    return '<p class="muted">暂无足够采样点（按采样周期累积，稍后再看）</p>';
  const w = opts.width || 560, h = opts.height || 130, padX = 44, padY = 18;
  const fmt = opts.fmt || ((v) => String(Math.round(v)));
  const xs = points.map(p => p.ts), ys = points.map(p => p.value);
  const t0 = xs[0], t1 = xs[xs.length - 1];
  const vMin = Math.min(...ys), vMax = Math.max(...ys);
  const pad = (vMax - vMin) || Math.max(1, Math.abs(vMax) * 0.1);
  const lo = vMin - pad * 0.15, hi = vMax + pad * 0.15;
  const X = (t) => padX + (t - t0) / Math.max(1, t1 - t0) * (w - padX - 12);
  const Y = (v) => h - padY - (v - lo) / (hi - lo) * (h - padY - 12);
  const line = points.map((p, i) => `${i ? 'L' : 'M'}${X(p.ts).toFixed(1)},${Y(p.value).toFixed(1)}`).join(' ');
  const area = `${line} L${X(t1).toFixed(1)},${h - padY} L${X(t0).toFixed(1)},${h - padY} Z`;
  const color = opts.color || '#3b82f6';
  const grid = [0, 0.5, 1].map(f => {
    const y = padY + f * (h - padY - 12);
    const v = hi - f * (hi - lo);
    return `<line class="chart-grid" x1="${padX}" y1="${y.toFixed(1)}" x2="${w - 12}" y2="${y.toFixed(1)}" stroke-width="1"/>` +
           `<text class="chart-label" x="${padX - 6}" y="${(y + 4).toFixed(1)}" text-anchor="end" font-size="10">${fmt(v)}</text>`;
  }).join('');
  const last = points[points.length - 1].value;
  return `<svg viewBox="0 0 ${w} ${h}" preserveAspectRatio="none" style="width:100%;height:${h}px">` +
    grid +
    `<path d="${area}" fill="${color}" opacity="0.12"/>` +
    `<path d="${line}" fill="none" stroke="${color}" stroke-width="2"/>` +
    `<circle cx="${X(t1).toFixed(1)}" cy="${Y(last).toFixed(1)}" r="3" fill="${color}"/>` +
    `<text class="chart-label" x="${padX}" y="${h - 4}" font-size="10">${fmtTime(t0)}</text>` +
    `<text class="chart-label" x="${w - 12}" y="${h - 4}" text-anchor="end" font-size="10">${fmtTime(t1)}</text>` +
    `</svg>`;
}

/** 按日柱状图：成功（蓝）与失败（红）叠加，空白日画一条底线 */
function svgBars(points, opts = {}) {
  if (!points || !points.length)
    return '<p class="muted">暂无数据</p>';
  const w = opts.width || 560, h = opts.height || 140, padX = 30, padY = 16;
  const n = points.length;
  const maxV = Math.max(1, ...points.map(p => (p.ok || 0) + (p.fail || 0)));
  const step = (w - padX - 12) / n;
  const bw = Math.max(2, step * 0.62);
  const base = h - padY;
  const barH = (v) => (v / maxV) * (h - padY - 12);
  let bars = '';
  points.forEach((p, i) => {
    const ok = p.ok || 0, fail = p.fail || 0, total = ok + fail;
    const x = (padX + i * step + (step - bw) / 2).toFixed(1);
    if (!total) {
      bars += `<rect x="${x}" y="${base - 1}" width="${bw.toFixed(1)}" height="1" fill="var(--line, #d1d5db)"/>`;
      return;
    }
    const okH = barH(ok), failH = barH(fail);
    if (failH > 0) {
      bars += `<rect x="${x}" y="${(base - okH - failH).toFixed(1)}" width="${bw.toFixed(1)}" ` +
        `height="${failH.toFixed(1)}" fill="#ef4444"><title>${esc(p.label)}：失败 ${fail}</title></rect>`;
    }
    if (okH > 0) {
      bars += `<rect x="${x}" y="${(base - okH).toFixed(1)}" width="${bw.toFixed(1)}" ` +
        `height="${okH.toFixed(1)}" fill="#3b82f6"><title>${esc(p.label)}：成功 ${ok}</title></rect>`;
    }
  });
  const labelEvery = Math.ceil(n / 7);
  let labels = '';
  points.forEach((p, i) => {
    if (i % labelEvery !== 0 && i !== n - 1) return;
    const x = padX + i * step + step / 2;
    labels += `<text class="chart-label" x="${x.toFixed(1)}" y="${h - 4}" text-anchor="middle" font-size="10">${esc(p.label)}</text>`;
  });
  return `<svg viewBox="0 0 ${w} ${h}" preserveAspectRatio="none" style="width:100%;height:${h}px">` +
    `<line class="chart-grid" x1="${padX}" y1="${padY}" x2="${w - 12}" y2="${padY}" stroke-width="1"/>` +
    `<text class="chart-label" x="${padX - 6}" y="${padY + 4}" text-anchor="end" font-size="10">${maxV}</text>` +
    `<line class="chart-grid" x1="${padX}" y1="${base}" x2="${w - 12}" y2="${base}" stroke-width="1"/>` +
    bars + labels + '</svg>';
}

/** 数据返回前的骨架占位：与目标页结构相近，避免空白/文字闪烁 */
function loadingSkeleton(kind) {
  const cards = kind === 'media' || kind === 'video' || kind === 'music' || kind === 'shares';
  let body = '';
  if (cards) {
    body = '<div class="skeleton-grid">';
    for (let i = 0; i < 8; i++)
      body += '<div class="skeleton-card">' +
        '<div class="skeleton skeleton-poster"></div>' +
        '<div class="skeleton skeleton-line"></div>' +
        '<div class="skeleton skeleton-line short"></div></div>';
    body += '</div>';
  } else if (kind === 'files') {
    body = '<div class="skeleton-table">';
    for (let i = 0; i < 6; i++) body += '<div class="skeleton skeleton-row"></div>';
    body += '</div>';
  } else {
    body = '<div class="skeleton skeleton-title"></div>' +
      '<div class="skeleton-stats">' +
      '<div class="skeleton skeleton-stat"></div>'.repeat(3) + '</div>' +
      '<div class="skeleton-table">';
    for (let i = 0; i < 5; i++) body += '<div class="skeleton skeleton-row"></div>';
    body += '</div>';
  }
  return '<div class="skeleton-wrap" role="status" aria-label="加载中" aria-busy="true">' +
    body + '</div>';
}

/** 文件页局部刷新：只替换 #panel 内容，不走页签骨架/整页重渲染 */
async function refreshFilesView(opts = {}) {
  if (state.tab !== 'files') return;
  const panel = $('panel');
  if (!panel) return;
  if (opts.resetScroll) panel.scrollTop = 0;
  try {
    await renderFiles(panel, opts);
    if (state.tab === 'files') syncHash();
  } catch (e) {
    notify('加载失败：' + e);
  }
}

async function loadTab(tab) {
  if (window.__spCleanup) { try { window.__spCleanup(); } catch (e) { /* 忽略 */ } window.__spCleanup = null; }
  if (!tabAllowed(tab)) {
    state.tab = defaultTabForRole();       // 深链/残留 hash 越权时回落
    tab = state.tab;
  }
  const prev = state.tab;
  const panelEl = $('panel');
  const prevTop = panelEl ? panelEl.scrollTop : 0;
  if (prev)
    rememberScroll(prev, prevTop);          // 离开前记住当前页签的滚动位置
  state.tab = tab;
  document.querySelectorAll('.tab').forEach(b => b.classList.toggle('active', b.dataset.tab === tab));
  const activeTab = document.querySelector('.tab.active');
  const title = activeTab && activeTab.querySelector('span');
  const topTitle = document.getElementById('topbarTitle');
  if (topTitle && title) topTitle.textContent = title.textContent;
  const shell = document.getElementById('mainView');
  if (shell && window.innerWidth <= 900) shell.classList.remove('sidebar-open');
  syncHash();
  const panel = $('panel');
  panel.classList.toggle('has-split', tab === 'mounts' || tab === 'settings');
  panel.innerHTML = loadingSkeleton(tab);
  try {
    let result;
    if (tab === 'dashboard') result = renderDashboard(panel);
    else if (tab === 'shares') result = renderShares(panel);
    else if (tab === 'video') result = renderVideos(panel);
    else if (tab === 'music') result = renderMusic(panel);
    else if (tab === 'media') result = renderMedia(panel, Promise.resolve([]));
    else if (tab === 'files') result = renderFiles(panel);
    else if (tab === 'downloads') result = renderDownloads(panel);
    else if (tab === 'sync') result = renderSync(panel);
    else if (tab === 'backup') result = renderBackup(panel);
    else if (tab === 'rdesk') result = renderRdesk(panel);
    else if (tab === 'users') result = renderUsers(panel, (await api('/api/users')).json());
    else if (tab === 'system') result = renderSystem(panel);
    else if (tab === 'settings') result = renderSettings(panel);
    else if (tab === 'audit') result = renderAudit(panel);
    else if (tab === 'mounts') result = renderMounts(panel);
    if (result && typeof result.then === 'function') await result;
    syncHash();                             // 渲染过程可能补全默认共享/路径
    if (tab !== prev) {
      const top = savedScroll(tab);
      if (panel) panel.scrollTop = top;      // 切回旧页签恢复位置，新页签从顶部开始
      if (typeof window !== 'undefined' && typeof window.scrollTo === 'function')
        window.scrollTo(0, top);
    } else if (panel) {
      panel.scrollTop = prevTop;             // 原地刷新时保持滚动位置
    }
    return result;
  } catch (e) {
    if (String(e).includes('401')) { logout(); return; }
    // 不静默吞异常：控制台留栈，页面上给出具体原因（403/500/JS 错误各不相同）
    if (typeof console !== 'undefined' && console.error) console.error('[loadTab] ' + tab + ' 渲染失败', e);
    const reason = (e && (e.message || e)) ? String(e.message || e) : '';
    panel.innerHTML = '<p class="error">加载失败' +
      (reason ? '：' + esc(reason) : '') + '</p>' +
      '<p class="muted">详情见浏览器控制台（Console）。</p>';
  }
}

/** 首页：模块概览 + 系统信息摘要（原磁盘/存储页的展示内容并入这里与系统页） */
async function renderDashboard(panel) {
  // 用户门户首页：不调用管理接口（/api/system 对普通用户只返回基本信息子集）
  let sys = {};
  try { sys = await (await api('/api/system')).json(); } catch (e) { sys = {}; }
  const rt = sys.runtime || {};
  let health = { status: '-', issues: [], warnings: [] };
  try { health = await (await api('/api/health')).json(); } catch (e) { /* 忽略 */ }
  let shares = [];
  try { shares = await (await api('/api/shares')).json(); } catch (e) { shares = []; }

  const byProto = (p) => shares.filter(x => x.protocol === p).length;
  const user = sys.user || state.user || '';
  const hour = new Date().getHours();
  const greet = hour < 6 ? '夜深了' : hour < 12 ? '早上好' : hour < 18 ? '下午好' : '晚上好';
  const mediaCount = rt.media != null ? rt.media : '-';
  const uptime = (() => {
    const sec = Number(sys.uptime || 0);
    if (sec < 60) return sec + ' 秒';
    if (sec < 3600) return Math.floor(sec / 60) + ' 分钟';
    if (sec < 86400) return Math.floor(sec / 3600) + ' 小时';
    return Math.floor(sec / 86400) + ' 天';
  })();
  const healthy = health.status === 'ok';
  const healthLabel = healthy ? '运行正常'
    : (health.status === 'degraded' ? '部分降级' : (health.status || '未知'));
  const healthNotes = [].concat(health.issues || [], health.warnings || []);

  const moduleCard = (tab, kicker, title, desc) =>
    `<button type="button" class="module-card" data-jump="${esc(tab)}">` +
      `<span class="module-kicker">${esc(kicker)}</span>` +
      `<span class="module-title">${esc(title)}</span>` +
      `<span class="module-desc">${esc(desc)}</span>` +
      `<span class="module-arrow">→</span>` +
    `</button>`;

  let html = '<div class="dash">' +
    '<section class="dash-hero">' +
      '<div class="dash-copy">' +
        '<p class="eyebrow">LINAS · 个人云</p>' +
        `<h1>${greet}，${esc(user)}</h1>` +
        '<p class="dash-lead">媒体、文件与共享都在一个地方。今天想先看点什么？</p>' +
        '<div class="dash-actions">' +
          '<button type="button" class="primary" data-jump="video">打开影视</button>' +
          '<button type="button" data-jump="files">浏览文件</button>' +
          '<button type="button" data-jump="media">打开相册</button>' +
        '</div>' +
      '</div>' +
      '<div class="dash-side">' +
        `<span class="health-chip${healthy ? '' : ' warn'}">${esc(healthLabel)}</span>` +
        (healthNotes.length ? `<span class="dash-note">${esc(healthNotes.join('；'))}</span>` : '') +
        `<span class="dash-meta">${esc(sys.app || 'Linas')} v${esc(sys.version || '')} · 已运行 ${uptime}</span>` +
      '</div>' +
    '</section>' +
    '<div class="stat-grid">' +
      `<div class="stat-card"><span>媒体条目</span><b>${esc(mediaCount)}</b><small>照片与视频索引</small></div>` +
      `<div class="stat-card"><span>共享</span><b>${shares.length}</b><small>FTP · SMB · SFTP · WebDAV</small></div>` +
      `<div class="stat-card"><span>健康状态</span><b class="${healthy ? 'good' : 'warn'}">${healthy ? '正常' : '注意'}</b><small>${esc(healthLabel)}</small></div>` +
      `<div class="stat-card"><span>运行时间</span><b>${esc(uptime)}</b><small>当前进程</small></div>` +
    '</div>' +
    '<section class="dash-section">' +
      '<div class="section-head"><h2>媒体</h2><span class="muted">内容与收藏</span></div>' +
      '<div class="module-grid">' +
        moduleCard('media', 'PHOTOS', '相册', `${mediaCount} 项已索引，按时间与地点浏览`) +
        moduleCard('video', 'FILM', '影视', '电影、剧集、继续观看与刮削') +
        moduleCard('music', 'AUDIO', '音乐', '本机音乐库与专辑封面') +
      '</div>' +
    '</section>' +
    '<section class="dash-section">' +
      '<div class="section-head"><h2>文件与系统</h2><span class="muted">日常操作</span></div>' +
      '<div class="module-grid">' +
        moduleCard('files', 'FILES', '文件', '我的网盘、本地文件夹与回收站') +
        moduleCard('mounts', 'CLOUD', '聚合', 'WebDAV、阿里云盘、百度、115 等外站') +
        moduleCard('shares', 'SHARE', '共享', `FTP ${byProto('ftp')} · SMB ${byProto('smb')} · ` +
          `SFTP ${byProto('sftp')} · WebDAV ${byProto('webdav')}`) +
        moduleCard('rdesk', 'REMOTE', '远程桌面', '远控设备、地址簿与连接') +
      '</div>' +
    '</section>';
  if (isAdmin()) {
    html += '<section class="dash-section">' +
      '<div class="section-head"><h2>管理</h2><span class="muted">仅管理员</span></div>' +
      '<div class="module-grid">' +
        moduleCard('users', 'USERS', '用户', '账号、角色与两步验证') +
        moduleCard('system', 'SYSTEM', '系统', '日志、磁盘与运行状态') +
        moduleCard('settings', 'SETTINGS', '设置', '站点配置、端口与外观主题') +
        moduleCard('audit', 'AUDIT', '审计', '登录与管理操作记录') +
      '</div>' +
    '</section>';
  }
  html += '</div>';

  panel.innerHTML = html;
  panel.querySelectorAll('[data-jump]').forEach(b => b.onclick = () => loadTab(b.dataset.jump));
}

async function renderDisks(panel, promise) {
  const disks = await promise;
  await loadDiskHealth();
  let html = '<table><thead><tr><th>设备</th><th>挂载点</th><th>类型</th><th>总量</th><th>可用</th><th>健康</th><th>可移动</th><th></th></tr></thead><tbody>';
  for (const d of disks) {
    const pct = d.total ? Math.round((d.free / d.total) * 100) : 0;
    const health = diskHealthOf(d.name);
    const cls = health === 'FAILED' ? ' class="error"' : '';
    html += `<tr><td>${esc(d.name)}</td><td>${esc(d.mountPoint)}</td><td>${esc(d.fsType)}</td>` +
            `<td>${humanSize(d.total)}</td><td>${humanSize(d.free)} (${pct}%)</td>` +
            `<td${cls}>${health}</td>` +
            `<td>${d.removable ? '是' : '否'}</td>` +
            `<td><button data-smart="${esc(d.name)}">SMART</button></td></tr>`;
  }
  panel.innerHTML = html + '</tbody></table>';

  panel.querySelectorAll('[data-smart]').forEach(b => b.onclick = async () => {
    const res = await api('/api/storage/smart?device=' + encodeURIComponent(b.dataset.smart));
    const info = await res.json();
    notify(info.available
      ? `${info.device}\n健康: ${info.health}\n${info.detail}`
      : `${info.device}\n不可用: ${info.detail}`);
  });
}

async function renderStorage(panel) {
  let raid = { count: 0, arrays: [], note: '' };
  try { raid = await (await api('/api/storage/raid')).json(); } catch (e) { /* 忽略：无 RAID 时不可用 */ }

  let html = '';
  if (!raid.arrays || !raid.arrays.length) {
    html += '<p class="muted">未检测到 RAID 阵列' +
      (raid.note ? ('（' + raid.note + '）') : '') + '</p>';
  } else {
    html += '<table><thead><tr><th>名称</th><th>级别</th><th>状态</th>' +
      '<th>成员</th><th>mdadm</th></tr></thead><tbody>';
    for (const a of raid.arrays) {
      const cls = a.status === 'degraded' ? ' class="warn"'
        : (a.status === 'inactive' ? ' class="error"' : '');
      html += `<tr><td>${esc(a.name)}</td><td>${esc(a.level)}</td><td${cls}>${esc(a.status)}</td>` +
        `<td>${a.activeDevices}/${a.totalDevices}</td>` +
        `<td class="muted">${esc(a.detail || '-')}</td></tr>`;
    }
    html += '</tbody></table>';
  }
  panel.innerHTML = html;
}

/**
 * 相册内容视图的查询参数（纯函数：不进 DOM，便于单测）。
 * by = date/day/place/type/format/person/object/scene/label，
 * album = 该分组下的键（2026-10 / 31.23,121.47 / 1 …）。
 */
function albumQuery(by, album, opts = {}) {
  const q = new URLSearchParams({ limit: String(opts.limit || 120),
                                 offset: String(opts.offset || 0) });
  if (opts.lib) q.set('lib', String(opts.lib));
  if (by === 'date' || by === 'day') q.set('album', album);
  else if (by === 'place') {
    // 城市相册（GPS 反查地点名）→ city 参数；未覆盖的坐标 → 原网格框
    if (String(album).includes(',')) q.set('place', album);
    else q.set('city', album);
  }
  else if (by === 'type')
    q.set('kind', album === '1' ? 'image' : album === '2' ? 'video'
                   : album === '3' ? 'audio' : '');
  else if (by === 'format') q.set('format', album);
  else if (by === 'path') q.set('dir', album);
  else if (by === 'person') q.set('person', album);
  else if (by === 'object' || by === 'scene' || by === 'label') q.set('ai', by + ':' + album);
  if (opts.tag) q.set('tag', opts.tag);
  if (opts.q) q.set('q', opts.q);
  if (opts.order) q.set('order', opts.order);
  return q;
}

function mediaThumbOf(f) {
  return f.thumb
    ? `/api/media/thumb?path=${encodeURIComponent(f.thumb)}&ticket=${encodeURIComponent(state.ticket || '')}`
    : '';
}

function mediaGridItemHtml(f, i) {
  const th = mediaThumbOf(f);
  return `<figure class="item" data-media-idx="${i}">` +
    `<button class="star${f.favorite ? ' on' : ''}" data-fav="${i}" title="` +
    `${f.favorite ? '取消收藏' : '收藏'}">${f.favorite ? '★' : '☆'}</button>` +
    (th ? `<img src="${th}" loading="lazy" alt="">` : '<div class="noimg">无预览</div>') +
    `<figcaption>${mediaCaptionHtml(f)}</figcaption></figure>`;
}

function mediaListRowHtml(f, i) {
  return `<tr data-media-idx="${i}">` +
    `<td class="name" data-label="名称">${f.favorite ? '★' : ''} ${esc(f.name)}</td>` +
    `<td class="size" data-label="大小">${f.kind === 'dir' ? '—' : humanSize(f.size || 0)}</td>` +
    `<td class="time" data-label="修改时间">${f.taken ? fmtTime(f.taken) : '—'}</td>` +
    '<td class="acts" data-label="操作">' +
      `<button class="star${f.favorite ? ' on' : ''}" data-fav="${i}" title="` +
      `${f.favorite ? '取消收藏' : '收藏'}">${f.favorite ? '★' : '☆'}</button></td></tr>`;
}

function bindMediaItemEvents(root, panel) {
  root.querySelectorAll('[data-media-idx]:not([data-bound])').forEach(el => {
    el.dataset.bound = '1';
    el.onclick = (e) => {
      if (state.mediaSelect) {
        toggleMediaSelection(Number(el.dataset.mediaIdx), e.shiftKey, panel);
        return;
      }
      openLightbox(Number(el.dataset.mediaIdx), el);
    };
  });
  root.querySelectorAll('[data-fav]:not([data-fav-bound])').forEach(btn => {
    btn.dataset.favBound = '1';
    btn.onclick = async (e) => {
      e.stopPropagation();
      const idx = Number(btn.dataset.fav);
      const f = (state.mediaItems || [])[idx];
      if (!f) return;
      if (f.favorite) {
        // 已收藏 → 直接取消（星标视图里也可取消）
        btn.disabled = true;
        try {
          await api('/api/media/favorite', { method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ path: f.path, favorite: false }) });
          f.favorite = false; f.tags = [];
          btn.classList.remove('on');
          btn.textContent = '☆';
          btn.title = '收藏';
        } catch (err) { notify('取消收藏失败：' + err); }
        btn.disabled = false;
        return;
      }
      const tags = await openFavoriteTagsDialog();
      if (tags === null) return;
      btn.disabled = true;
      try {
        await api('/api/media/favorite', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ path: f.path, favorite: true, tags }) });
        f.favorite = true; f.tags = tags.slice();
        btn.classList.add('on');
        btn.textContent = '★';
        btn.title = '取消收藏';
      } catch (err) { notify('收藏失败：' + err); }
      btn.disabled = false;
    };
  });
}

/** 媒体列表面板的轻量刷新：只重绘，不重复拉取标签/图库等静态数据 */
function refreshMedia(opts) {
  const panel = $('panel');
  if (!panel) return Promise.resolve();
  return renderMedia(panel, Promise.resolve([]), Object.assign({ lite: true }, opts || {}));
}

/** 收藏切换：就地更新星标，不再整页重绘（避免滚回顶部） */
async function toggleMediaFavorite(panel, btn) {
  const idx = Number(btn && btn.dataset ? btn.dataset.fav : -1);
  const f = (state.mediaItems || [])[idx];
  if (!f || btn.disabled) return;
  const next = !f.favorite;
  btn.disabled = true;
  try {
    await api('/api/media/favorite', { method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ path: f.path, favorite: next }) });
    f.favorite = next;
    if (btn.classList && btn.classList.toggle) btn.classList.toggle('on', next);
    btn.textContent = next ? '★' : '☆';
    btn.title = next ? '取消收藏' : '收藏';
    // 「仅收藏」视图里取消收藏 → 立即从当前列表移除
    if (!next && state.mediaFav) removeMediaItem(panel, idx);
  } catch (err) {
    notify('收藏失败：' + err);
  } finally {
    btn.disabled = false;
  }
}

/** 从当前已加载列表移除一项（仅收藏视图取消收藏时用），并重排 DOM 索引 */
function removeMediaItem(panel, idx) {
  const items = state.mediaItems || [];
  if (idx < 0 || idx >= items.length) return;
  const removedPath = items[idx].path;
  items.splice(idx, 1);
  if (state.mediaSelected) delete state.mediaSelected[removedPath];
  state.mediaAnchor = null;
  state.mediaTotal = Math.max(0, (state.mediaTotal || 0) - 1);
  const grid = panel.querySelector('#galleryGrid');
  if (grid) {
    const card = grid.querySelector('[data-media-idx="' + idx + '"]');
    if (card) {
      if (card.remove) card.remove();
      else if (card.parentNode) card.parentNode.removeChild(card);
    }
    let i = 0;
    grid.querySelectorAll('[data-media-idx]').forEach(el => {
      el.dataset.mediaIdx = String(i);
      const star = el.querySelector('[data-fav]');
      if (star) star.dataset.fav = String(i);
      i++;
    });
  }
  const stat = panel.querySelector('#galleryStat');
  if (stat) stat.textContent = `共 ${state.mediaTotal || 0} 项（已显示 ${items.length}）`;
  if (state.mediaSelect) updateMediaSelectionUi(panel);
}

/** 卡片标题：列表渲染与标签就地更新共用 */
function mediaCaptionHtml(f) {
  return `${esc(f.name)}<br><small>${esc(f.format)} · ${humanSize(f.size)}` +
    `${f.duration ? ' · ' + humanDuration(f.duration) : ''}</small>` +
    ((f.ai && f.ai.length) ? `<br><span class="ai">${esc(f.ai.join(' · '))}</span>` : '');
}

/*================ 媒体多选：收藏 / 标签（批量接口） ================*/

function clearMediaSelection() {
  state.mediaSelected = {};
  state.mediaAnchor = null;
}

function updateMediaSelectionUi(panel) {
  const items = state.mediaItems || [];
  const selected = state.mediaSelected || {};
  const count = Object.keys(selected).length;
  const bar = panel.querySelector('#selectBar');
  if (bar) {
    bar.hidden = !state.mediaSelect;
    const countEl = bar.querySelector('#selCount');
    if (countEl) countEl.textContent = `已选 ${count} 项`;
    const all = bar.querySelector('#selAllBtn');
    if (all) all.textContent = (items.length > 0 && count >= items.length)
      ? '取消全选' : '全选已加载';
  }
  const grid = panel.querySelector('#galleryGrid');
  if (grid) grid.classList.toggle('selecting', state.mediaSelect);
  panel.querySelectorAll('[data-media-idx]').forEach(el => {
    const f = items[Number(el.dataset.mediaIdx)];
    el.classList.toggle('selected', !!(f && selected[f.path]));
  });
  const btn = panel.querySelector('#multiSelectBtn');
  if (btn) btn.textContent = state.mediaSelect ? '退出多选' : '多选';
}

function toggleMediaSelectMode(panel) {
  state.mediaSelect = !state.mediaSelect;
  clearMediaSelection();
  updateMediaSelectionUi(panel);
}

/** 点击卡片：多选模式下切换选中；Shift 点击按范围选择/取消 */
function toggleMediaSelection(index, shiftKey, panel) {
  const items = state.mediaItems || [];
  if (!items[index]) return;
  const anchor = state.mediaAnchor;
  if (shiftKey && anchor !== null && anchor !== undefined && items[anchor]) {
    const from = Math.min(anchor, index);
    const to = Math.max(anchor, index);
    const select = !state.mediaSelected[items[index].path];
    for (let i = from; i <= to; ++i) {
      if (select) state.mediaSelected[items[i].path] = true;
      else delete state.mediaSelected[items[i].path];
    }
  } else {
    const path = items[index].path;
    if (state.mediaSelected[path]) delete state.mediaSelected[path];
    else state.mediaSelected[path] = true;
    state.mediaAnchor = index;
  }
  updateMediaSelectionUi(panel);
}

/** 批量操作：批量接口逐项校验权限，失败项单独返回 */
async function runMediaBatch(panel, action, tags) {
  const paths = Object.keys(state.mediaSelected || {});
  if (!paths.length) {
    notify('先选择媒体');
    return;
  }
  const label = { favorite: '收藏', unfavorite: '取消收藏' }[action] || action;
  let result;
  try {
    result = await (await api('/api/media/batch', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action, paths, tags: tags || [] })
    })).json();
  } catch (e) {
    notify(label + '失败：' + e);
    return;
  }
  const failedSet = new Set(result.failed || []);
  const successSet = new Set(paths.filter(p => !failedSet.has(p)));
  for (const f of (state.mediaItems || [])) {
    if (!successSet.has(f.path)) continue;
    if (action === 'favorite') { f.favorite = true; f.tags = tags || []; }
    else if (action === 'unfavorite') { f.favorite = false; f.tags = []; }
  }
  panel.querySelectorAll('[data-media-idx]').forEach(el => {
    const f = (state.mediaItems || [])[Number(el.dataset.mediaIdx)];
    if (!f || !successSet.has(f.path)) return;
    const star = el.querySelector('.star');
    if (star) {
      star.classList.toggle('on', !!f.favorite);
      star.textContent = f.favorite ? '★' : '☆';
    }
    const cap = el.querySelector('figcaption');
    if (cap) cap.innerHTML = mediaCaptionHtml(f);
  });
  const failed = (result.failed || []).length;
  notify(`${label}：成功 ${result.updated} 项` + (failed ? `，${failed} 项失败` : ''));
  // 收藏/标签过滤视图里，批量结果可能不再满足筛选条件 → 重新查询
  if (state.mediaFav) refreshMedia();
}

function bindSelectBar(panel) {
  const bar = panel.querySelector('#selectBar');
  if (!bar) return;
  const on = (id, fn) => {
    const el = bar.querySelector(id);
    if (el) el.onclick = fn;
  };
  on('#selAllBtn', () => {
    const items = state.mediaItems || [];
    const count = Object.keys(state.mediaSelected || {}).length;
    if (count >= items.length) clearMediaSelection();
    else {
      state.mediaSelected = {};
      for (const f of items) state.mediaSelected[f.path] = true;
      state.mediaAnchor = null;
    }
    updateMediaSelectionUi(panel);
  });
  on('#selNoneBtn', () => { clearMediaSelection(); updateMediaSelectionUi(panel); });
  on('#selFavBtn', async () => {
    if (!Object.keys(state.mediaSelected || {}).length) {
      notify('先选择媒体');
      return;
    }
    const tags = await openFavoriteTagsDialog();
    if (tags === null) return;
    runMediaBatch(panel, 'favorite', tags);
  });
  on('#selUnfavBtn', () => runMediaBatch(panel, 'unfavorite'));
  updateMediaSelectionUi(panel);
}

/** 刷新后把焦点还给原来的控件（搜索框/下拉），避免输入被打断 */
function restoreMediaFocus(panel, opts) {
  if (!opts || !opts.focusId) return;
  const el = panel.querySelector('#' + opts.focusId);
  if (!el || !el.focus) return;
  el.focus();
  if (typeof el.setSelectionRange === 'function' && typeof el.value === 'string') {
    try { el.setSelectionRange(el.value.length, el.value.length); } catch (e) { /* 非文本输入 */ }
  }
}

/*================ 单页分组（Explorer 此电脑风格：可折叠分组 + 视口懒加载 + 右侧定位条） ================*/

/** 读取/保存布局偏好（layers | single） */
function layPref(key, def) {
  try { return localStorage.getItem(key) || def; } catch (e) { return def; }
}
function setLayPref(key, val) {
  try { localStorage.setItem(key, val); } catch (e) { /* 忽略 */ }
}

/**
 * 单页分组渲染：所有分组标题一次渲染；内容按视口懒加载（只加载当前滚动段前后），
 * 组内分页（pageSize）滚动追加；右侧定位条拖动可预览分组名并快速跳转。
 * cfg: {
 *   groups: [{ key, label, sub, count }],
 *   grid: bool, unit, pageSize, emptyText,
 *   groupLabel(g), groupSub(g),
 *   fetchPage(group, offset, limit) -> Promise<{ items, total }>,
 *   itemHtml(item, idx, st) -> html,
 *   mapIndex(st, item, k) -> idx,     // 可选：分配共享数组下标（相册灯箱用）
 *   bind(root, st, items) -> void,    // 新追加内容后绑定事件
 * }
 */
function renderSingleGroups(wrap, cfg) {
  const groups = cfg.groups || [];
  const unit = cfg.unit || '项';
  const pageSize = cfg.pageSize || 120;
  const gridMode = !!cfg.grid;
  wrap.classList.add('sp-wrap');
  wrap.innerHTML = '';
  // 清理上一页可能残留的滚动监听 / 定位条
  if (window.__spCleanup) { try { window.__spCleanup(); } catch (e) { /* 忽略 */ } window.__spCleanup = null; }
  const oldRail = document.getElementById('spTimeline');
  if (oldRail) oldRail.remove();
  if (!groups.length) {
    wrap.innerHTML = '<p class="muted empty">' + esc(cfg.emptyText || '暂无内容') + '</p>';
    return;
  }
  // 未加载前占位高度：让滚动条大致反映内容量，方便拖动定位
  const estHeight = (g) => {
    const n = Math.max(1, Number(g.count) || 0);
    if (gridMode) return Math.min(1800, Math.max(140, Math.ceil(n / 6) * 150));
    return Math.min(1800, Math.max(70, n * 40));
  };
  const sts = groups.map((g, i) => {
    const sec = document.createElement('section');
    sec.className = 'sp-group';
    sec.dataset.spIdx = String(i);
    const label = cfg.groupLabel ? cfg.groupLabel(g) : (g.label || g.key);
    const sub = cfg.groupSub ? cfg.groupSub(g) : (g.sub || '');
    sec.innerHTML =
      '<header class="sp-head" role="button" tabindex="0">' +
        '<span class="sp-arrow">▾</span>' +
        '<span class="sp-title">' + esc(label) + '</span>' +
        (sub ? '<small class="sp-sub">' + esc(sub) + '</small>' : '') +
        '<span class="sp-count">' + (Number(g.count) || 0) + ' ' + unit + '</span>' +
      '</header>' +
      '<div class="sp-body"><div class="sp-placeholder muted" style="height:' +
        estHeight(g) + 'px">向下滚动加载…</div></div>';
    wrap.appendChild(sec);
    return {
      g, i, sec,
      head: sec.querySelector('.sp-head'),
      body: sec.querySelector('.sp-body'),
      items: [], total: Number(g.count) || 0,
      loaded: false, loading: false, expanded: true, done: false,
      root: null, itemsEl: null, moreEl: null
    };
  });

  // —— 右侧分组定位条：与 #panel 滚动条对齐；拖动时实时滚动（像普通滚动条） ——
  const scroller = wrap.closest('#panel') || document.getElementById('panel');
  const rail = document.createElement('div');
  rail.id = 'spTimeline';
  rail.innerHTML = '<div class="sp-rail-track"><div class="sp-rail-line"></div>' +
    sts.map((st, i) => '<i class="sp-rail-tick" data-sp-i="' + i + '"></i>').join('') +
    '<div class="sp-rail-thumb"></div></div>' +
    '<div class="sp-rail-bubble" hidden></div>';
  document.body.appendChild(rail);
  const track = rail.querySelector('.sp-rail-track');
  const thumbEl = rail.querySelector('.sp-rail-thumb');
  const bubbleEl = rail.querySelector('.sp-rail-bubble');
  const labelOf = (st) => {
    const lbl = cfg.groupLabel ? cfg.groupLabel(st.g) : (st.g.label || st.g.key);
    return lbl + ' · ' + (Number(st.g.count) || 0) + unit +
      '（' + (st.i + 1) + '/' + sts.length + '）';
  };
  let bubbleTimer = 0;
  const showBubble = (text) => {
    if (!text) return;
    bubbleEl.textContent = text;
    bubbleEl.hidden = false;
    clearTimeout(bubbleTimer);
    bubbleTimer = setTimeout(() => { bubbleEl.hidden = true; }, 1100);
  };
  // 定位条与 #panel 的滚动区域对齐（与滚动条等高，无上下空白），并避开原生滚动条
  const syncRailBox = () => {
    if (!scroller) return;
    const r = scroller.getBoundingClientRect();
    const sbw = Math.max(0, scroller.offsetWidth - scroller.clientWidth);
    rail.style.top = Math.max(0, r.top) + 'px';
    rail.style.bottom = Math.max(0, window.innerHeight - r.bottom) + 'px';
    rail.style.right = Math.max(2, window.innerWidth - r.right + sbw + 4) + 'px';
  };
  const maxScrollOf = () => scroller ? Math.max(1, scroller.scrollHeight - scroller.clientHeight) : 1;
  const contentYOf = (el) => {
    const sr = scroller.getBoundingClientRect();
    return el.getBoundingClientRect().top - sr.top + scroller.scrollTop;
  };
  const updateRail = () => {
    if (!scroller) return 0;
    const maxScroll = maxScrollOf();
    const stTop = scroller.scrollTop;
    let cur = 0;
    const ticks = rail.querySelectorAll('.sp-rail-tick');
    sts.forEach((st, i) => {
      const y = contentYOf(st.sec);
      const frac = Math.max(0, Math.min(1, y / maxScroll));
      ticks[i].style.top = (frac * 100).toFixed(2) + '%';
      const past = y <= stTop + 80;
      ticks[i].classList.toggle('past', past);
      if (past) cur = i;
    });
    thumbEl.style.top = (Math.max(0, Math.min(1, stTop / maxScroll)) * 100).toFixed(2) + '%';
    return cur;
  };
  const jumpTo = (i, smooth) => {
    if (!scroller) return;
    const st = sts[Math.max(0, Math.min(sts.length - 1, i))];
    const y = contentYOf(st.sec) - 8;
    scroller.scrollTo({ top: Math.max(0, y), behavior: smooth ? 'smooth' : 'auto' });
    showBubble(labelOf(st));
  };
  const fracAtY = (clientY) => {
    const r = track.getBoundingClientRect();
    return Math.max(0, Math.min(1, (clientY - r.top) / Math.max(1, r.height)));
  };
  const nearestIdx = (frac) => {
    if (!scroller) return 0;
    const maxScroll = maxScrollOf();
    let best = 0, bestD = Infinity;
    sts.forEach((st, i) => {
      const y = contentYOf(st.sec);
      const d = Math.abs(Math.min(1, y / maxScroll) - frac);
      if (d < bestD) { bestD = d; best = i; }
    });
    return best;
  };
  let railDragging = false;
  // 拖动 = 按比例直接设置滚动位置（像普通滚动条一样实时滚动），气泡显示对应分组
  const seekRail = (clientY) => {
    if (!scroller) return;
    const frac = fracAtY(clientY);
    scroller.scrollTop = Math.round(frac * maxScrollOf());
    updateRail();
    bubbleEl.style.top = (frac * 100).toFixed(2) + '%';
    const idx = nearestIdx(frac);
    showBubble(labelOf(sts[idx]));
  };
  track.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    railDragging = true;
    rail.classList.add('dragging');
    try { track.setPointerCapture(e.pointerId); } catch (_) { /* 忽略 */ }
    seekRail(e.clientY);
  });
  track.addEventListener('pointermove', (e) => { if (railDragging) seekRail(e.clientY); });
  const endDrag = () => { railDragging = false; rail.classList.remove('dragging'); };
  track.addEventListener('pointerup', endDrag);
  track.addEventListener('pointercancel', endDrag);
  rail.querySelectorAll('.sp-rail-tick').forEach(t => t.addEventListener('click', (e) => {
    e.stopPropagation();
    jumpTo(Number(t.dataset.spI), true);
  }));

  // —— 懒加载 & 分页 ——
  const moreTargets = new Map();
  const moreIO = ('IntersectionObserver' in window)
    ? new IntersectionObserver((ents) => {
        for (const en of ents) {
          if (!en.isIntersecting) continue;
          const st = moreTargets.get(en.target);
          if (st) loadPage(st);
        }
      }, { rootMargin: '700px 0px' })
    : null;
  const ensureDom = (st) => {
    if (st.root) return;
    st.body.innerHTML = '';
    if (gridMode) {
      const root = document.createElement('div');
      root.className = 'gallery sp-items';
      st.body.appendChild(root);
      st.root = root;
      st.itemsEl = root;
    } else {
      const root = document.createElement('div');
      root.className = 'drive-list';
      root.innerHTML = '<table class="files mount-files"><thead><tr>' +
        '<th>名称</th><th class="col-size">大小</th><th class="col-time">修改时间</th>' +
        '<th class="col-acts"></th></tr></thead><tbody class="sp-items"></tbody></table>';
      st.body.appendChild(root);
      st.root = root;
      st.itemsEl = root.querySelector('.sp-items');
    }
    st.moreEl = document.createElement('div');
    st.moreEl.className = 'sp-more muted';
    st.body.appendChild(st.moreEl);
    if (moreIO) {
      moreTargets.set(st.moreEl, st);
      moreIO.observe(st.moreEl);
    }
  };
  const loadPage = async (st) => {
    if (st.loading || st.done || !st.expanded) return;
    st.loading = true;
    ensureDom(st);
    if (st.moreEl) st.moreEl.textContent = '加载中…';
    try {
      const res = await cfg.fetchPage(st.g, st.items.length, pageSize);
      if (!document.body.contains(wrap)) { st.loading = false; return; }
      const items = res.items || [];
      const total = Number(res.total) || 0;
      if (total > 0) st.total = total;
      const html = items.map((it, k) => {
        const idx = cfg.mapIndex ? cfg.mapIndex(st, it, k) : (st.items.length + k);
        return cfg.itemHtml(it, idx, st);
      }).join('');
      if (html) {
        // 网格用 div；列表行 <tr> 必须以 tbody 作为解析上下文
        const holder = document.createElement(gridMode ? 'div' : 'tbody');
        holder.innerHTML = html;
        const frag = document.createDocumentFragment();
        while (holder.firstChild) frag.appendChild(holder.firstChild);
        st.itemsEl.appendChild(frag);
      }
      st.items.push.apply(st.items, items);
      if (cfg.bind && html) cfg.bind(st.itemsEl, st, items);
      st.loaded = true;
      const effTotal = Math.max(total, st.total);
      if (st.items.length >= effTotal || items.length < pageSize) {
        st.done = true;
        if (moreTargets.has(st.moreEl)) {
          moreTargets.delete(st.moreEl);
          if (moreIO) moreIO.unobserve(st.moreEl);
        }
        st.moreEl.textContent = st.items.length ? '（已全部加载）' : '';
      } else {
        st.moreEl.textContent = '向下滚动加载更多…';
      }
    } catch (e) {
      if (st.moreEl) st.moreEl.textContent = '加载失败：' + e;
    }
    st.loading = false;
    updateRail();
  };
  const secIO = ('IntersectionObserver' in window)
    ? new IntersectionObserver((ents) => {
        for (const en of ents) {
          if (!en.isIntersecting) continue;
          const st = sts[Number(en.target.dataset.spIdx)];
          if (st && st.expanded && !st.loaded && !st.loading) loadPage(st);
        }
      }, { rootMargin: '600px 0px' })
    : null;

  // —— 折叠/展开 ——
  sts.forEach(st => {
    const toggle = () => {
      st.expanded = !st.expanded;
      st.sec.classList.toggle('collapsed', !st.expanded);
      st.body.hidden = !st.expanded;
      if (st.expanded && !st.loaded) loadPage(st);
      updateRail();
    };
    st.head.addEventListener('click', toggle);
    st.head.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); toggle(); }
    });
  });

  // —— 滚动联动：更新定位条 + 浮出当前分组名（拖动系统滚动条也生效） ——
  let raf = 0;
  const onScroll = () => {
    if (raf) return;
    raf = requestAnimationFrame(() => {
      raf = 0;
      if (!document.body.contains(wrap)) { cleanup(); return; }
      if (railDragging) return;
      const cur = updateRail();
      showBubble(labelOf(sts[cur]));
    });
  };
  const onResize = () => { syncRailBox(); updateRail(); };
  const cleanup = () => {
    if (scroller) scroller.removeEventListener('scroll', onScroll);
    window.removeEventListener('resize', onResize);
    if (secIO) secIO.disconnect();
    if (moreIO) moreIO.disconnect();
    moreTargets.clear();
    if (rail && rail.parentNode) rail.remove();
  };
  window.__spCleanup = cleanup;
  if (scroller) scroller.addEventListener('scroll', onScroll, { passive: true });
  window.addEventListener('resize', onResize);
  syncRailBox();
  if (secIO) sts.forEach(st => secIO.observe(st.sec));
  else sts.forEach(st => loadPage(st));
  updateRail();
  return { sts };
}

/** 相册单页模式：分组平铺（注册表项 → 资源管理器「此电脑」风格） */
function renderMediaSingle(panel, html, ctx) {
  const { by, albums, locOptions, opts, view } = ctx;
  const gridMode = view !== 'list';
  state.mediaItems = [];
  state.mediaTotal = 0;
  state.mediaCache = null;
  state.mediaSelect = false;
  html += '<div id="spWrap"></div>';
  panel.innerHTML = html;
  bindMediaLocation(panel, locOptions);
  bindMediaToolbar(panel, by);
  bindMediaActions(panel, by);
  restoreMediaFocus(panel, opts);
  const wrap = panel.querySelector('#spWrap');
  const labelOfAlbum = (a) =>
    (by === 'person' && /^p_|^\d+$/.test(String(a.label || ''))) ? '未命名' : (a.label || a.key);
  const groups = (albums || []).map(a => ({
    key: a.key, label: labelOfAlbum(a), count: a.count, raw: a
  }));
  if (!groups.length) {
    wrap.innerHTML = '<p class="muted empty">暂无相册。点击上方「立即扫描」导入拍摄目录，' +
      '或在「文件」页上传到收件箱。</p>';
    return;
  }
  const fetchPage = async (g, offset, limit) => {
    const q = albumQuery(by, g.raw.key, {
      lib: String(state.mediaLib || ''),
      order: state.mediaOrder || 'time_desc',
      limit, offset
    });
    const r = await api('/api/media?' + q.toString());
    const items = await r.json();
    const total = parseInt(r.headers.get('X-Total-Count') || '0', 10) || items.length;
    return { items, total };
  };
  const single = renderSingleGroups(wrap, {
    groups, grid: gridMode, unit: '项', pageSize: 120,
    emptyText: '暂无相册',
    groupLabel: (g) => g.label || String(g.key),
    fetchPage,
    mapIndex: (st, item, k) => {
      const base = state.mediaItems.length;
      state.mediaItems.push(item);
      state.mediaTotal = state.mediaItems.length;
      return base;
    },
    itemHtml: (f, idx) => gridMode ? mediaGridItemHtml(f, idx) : mediaListRowHtml(f, idx),
    bind: (root, st) => bindMediaItemEvents(root, panel)
  });
  // 灯箱数据源：单页模式 = 全部图片（按当前分组方式分块）
  state.mediaSinglePage = {
    by, groups, fetchPage,
    sts: (single && single.sts) || []
  };
}

async function renderMedia(panel, promise, opts = {}) {
  if (window.__spCleanup) { try { window.__spCleanup(); } catch (e) { /* 忽略 */ } window.__spCleanup = null; }
  await promise;
  const by = state.albumBy || 'date';
  state.mediaFav = state.mediaLoc === '@fav';
  const album = state.albumKey || '';
  const keyword = (state.mediaQ || '').trim();
  clearMediaSelection();          // 视图/筛选变化后旧选择不再可见
  syncHash();                     // 搜索/排序/图库/相册变化后立即反映到地址栏

  if (!opts.lite || !(state.mediaLibs && state.mediaLibs.length)) {
    try {
      const libs = await (await api('/api/media/libs')).json();
      state.mediaLibs = [{ id: 0, name: '我的相册' }].concat(
        libs.filter(l => l.id !== 0).map(l => ({ id: l.id, name: l.name })));
    } catch (e) { state.mediaLibs = state.mediaLibs || []; }
  }

  // 相册列表：列表视图与分组联动共用（按 分组+图库 缓存）
  const albumsCacheKey = by + '|' + String(state.mediaLib || '');
  let albums = [];
  if (state.albumsCache && state.albumsCache.key === albumsCacheKey) {
    albums = state.albumsCache.albums;
  } else {
    try {
      albums = await (await api(`/api/media/albums?by=${by}` +
        (state.mediaLib ? '&lib=' + state.mediaLib : ''))).json();
      state.albumsCache = { key: albumsCacheKey, albums };
    } catch (e) {
      albums = [];
      state.albumsCache = { key: albumsCacheKey, albums, error: String(e) };
    }
  }

  const favMode = !!state.mediaFav;
  const locKey = state.mediaLoc || '';
  const locOptions = [
    { key: '', label: '全部' },
    { key: 'lib:0', label: '相册' },
    { key: '@fav', label: '收藏' },
    ...(state.mediaLibs || []).filter(l => Number(l.id) !== 0)
      .map(l => ({ key: 'lib:' + l.id, label: l.name })),
  ];
  const locLabel = (locOptions.find(o => o.key === locKey) || { label: '全部' }).label;
  const isLib = locKey.startsWith('lib:') && Number(locKey.slice(4)) !== 0;
  // 面包屑用显示名：person/object 等分组的 key（p_123 等）转成列表同款 label
  const albumInfo = (state.albumsCache && state.albumsCache.key === albumsCacheKey
                     && (state.albumsCache.albums || []).find(a => String(a.key) === album)) || null;
  const albumLabel = albumInfo
    ? ((by === 'person' && /^p_|^\d+$/.test(albumInfo.label) ? '未命名' : albumInfo.label))
    : album;
  const view = state.mediaView === 'list' ? 'list' : 'grid';

  const orders = [['time_desc', '最新优先'], ['time_asc', '最早优先'],
                  ['name', '名称'], ['size_desc', '大小']];
  const searchIcons = (clearVisible) =>
    `<button id="mediaSearchClear" class="search-ico" type="button" title="清除"` +
      `${clearVisible ? '' : ' hidden'}>✕</button>` +
    '<button id="mediaSearchGo" class="search-ico" type="button" title="搜索" aria-label="搜索">' +
      '<svg viewBox="0 0 24 24" aria-hidden="true"><circle cx="11" cy="11" r="7"/>' +
      '<path d="m20 20-4-4"/></svg>' +
    '</button>';

  let html = '<div class="drive-head">' +
    '<div class="drive-title">' +
      '<span class="drive-glyph">' + (favMode ? '⭐' : '🖼️') + '</span>' +
      '<div class="drive-title-text">' +
        '<div class="drive-name">' + mediaLocationPicker(locOptions, locKey) + '</div>' +
        '<div class="drive-sub">' + esc(locLabel) + '</div>' +
      '</div>' +
    '</div>' +
    '<div class="drive-actions">' +
      '<label class="albumsel">分组：<select id="albumBy">' +
      ['date:按月', 'day:按日', 'place:按城市', 'type:按类型', 'format:按格式', 'path:按路径',
       'person:按人物', 'object:按物体', 'scene:按场景']
        .map(o => { const [v, t] = o.split(':'); return `<option value="${v}"${v === by ? ' selected' : ''}>${t}</option>`; })
        .join('') +
      '</select></label>' +
      '<label class="upload" id="albumUploadBtn" title="上传到收件箱，系统会按拍摄时间归档到 YYYY/MM">上传' +
        '<input id="albumUploadInput" type="file" accept="image/*,video/*" multiple hidden></label>' +
      `<button id="mediaMkdir" class="ghost" type="button"` +
        `${isLib ? '' : ' disabled title="选择一个本地文件夹图库后，可在其中创建文件夹"'}>＋ 创建文件夹</button>` +
      '<button id="dedupBtn" class="ghost" type="button">重复文件</button>' +
      (by === 'person' ? '<button id="peopleBtn" class="ghost" type="button">人物管理</button>' : '') +
      ((album || keyword) ? `<button id="multiSelectBtn" class="ghost" type="button">${state.mediaSelect ? '退出多选' : '多选'}</button>` : '') +
    '</div>' +
  '</div>' +
  // 路径行与文件页同构：↑ 上一级 + 可点面包屑 + 搜索/排序/视图/刷新
  '<div class="drive-bar">' +
    `<button id="mediaUp" class="icon-btn" type="button" title="上一级"` +
      `${(album || keyword) ? '' : ' disabled'}>↑</button>` +
    '<div class="drive-crumbs">' +
      `<a data-mcrumb="" href="#">${esc(locLabel)}</a>` +
      (album ? '<span class="crumb-sep">›</span>' +
        `<a data-mcrumb="${esc(album)}" href="#">${esc(albumLabel)}</a>` : '') +
      (keyword ? '<span class="crumb-sep">›</span>' +
        `<a data-mcrumb="@search" href="#">搜索「${esc(keyword)}」</a>` : '') +
    '</div>' +
    '<div class="drive-tools">' +
      '<div class="drive-search">' +
        '<input id="mediaSearch" type="search" placeholder="搜索文件名前缀…" value="' + esc(keyword) + '"' +
        ' aria-label="搜索媒体" autocomplete="off" spellcheck="false">' +
        searchIcons(!!keyword) +
      '</div>' +
      '<select id="mediaOrder" title="排序方式">' +
      orders.map(o => `<option value="${o[0]}"${o[0] === (state.mediaOrder || 'time_desc') ? ' selected' : ''}>${o[1]}</option>`).join('') +
      '</select>' +
      '<button id="mediaLay" class="icon-btn lay-btn" type="button" title="切换 单页（分组平铺）/ 分层（逐层进入）">' +
        (state.mediaLay === 'single' ? '分层' : '单页') + '</button>' +
      '<button id="mediaView" class="icon-btn" type="button" title="切换网格/列表视图">' +
        (view === 'grid' ? '☰' : '▦') + '</button>' +
      '<button id="mediaRefresh" class="icon-btn" type="button" title="刷新">⟳</button>' +
    '</div>' +
  '</div>';

  // 「收藏」位置：统一收藏列表（kind=media）
  if (favMode) return renderMediaFavorites(panel, locOptions);

  // 单页分组模式（无搜索时）：分组平铺在一页，可折叠 + 视口懒加载
  if (state.mediaLay === 'single' && !keyword) {
    return renderMediaSingle(panel, html, { by, albums, locOptions, opts, view });
  }

  if (!album && !keyword) {
    // 相册列表视图
    state.mediaSelect = false;
    const albumsErr = (state.albumsCache && state.albumsCache.key === albumsCacheKey
                       && state.albumsCache.error) || '';
    if (albumsErr) {
      panel.innerHTML = html + '<p class="error">相册加载失败：' + esc(albumsErr) + '</p>';
      bindMediaToolbar(panel, by);
      bindMediaActions(panel, by);
      restoreMediaFocus(panel, opts);
      return;
    }
    if (!albums.length) {
      panel.innerHTML = html + '<p class="muted empty">暂无相册。点击上方「立即扫描」导入拍摄目录，' +
        '或在「文件」页上传到收件箱。</p>';
      bindMediaToolbar(panel, by);
      bindMediaActions(panel, by);
      restoreMediaFocus(panel, opts);
      return;
    }
    if (view === 'grid') {
      html += '<div class="albums">';
      for (const a of albums) {
        const cover = a.coverThumb
          ? `/api/media/thumb?path=${encodeURIComponent(a.coverThumb)}&ticket=${encodeURIComponent(state.ticket || '')}`
          : '';
        const month = (by === 'date' || by === 'day') ? String(a.key).slice(0, 7) : '';
        html += '<figure class="album" data-album="' + esc(a.key) + '"' +
          (month ? ' data-month="' + esc(month) + '"' : '') + '>' +
          (cover ? `<img src="${cover}" loading="lazy" alt="">` : '<div class="noimg">无预览</div>') +
          `<figcaption>${by === 'person' && /^p_|^\d+$/.test(a.label) ? '未命名' : esc(a.label)}` +
          `<br><small>${a.count} 项</small></figcaption>` +
          '</figure>';
      }
      html += '</div>';
    } else {
      html += '<div class="drive-list"><table class="files mount-files">' +
        '<thead><tr><th>名称</th><th class="col-size">数量</th><th class="col-acts"></th></tr></thead><tbody>';
      for (const a of albums) {
        const label = by === 'person' && /^p_|^\d+$/.test(a.label) ? '未命名' : a.label;
        html += `<tr data-album="${esc(a.key)}">` +
          `<td class="name" data-label="名称">📁 ${esc(label)}</td>` +
          `<td class="size" data-label="数量">${a.count} 项</td>` +
          '<td class="acts" data-label="操作"><button type="button">打开</button></td></tr>';
      }
      html += '</tbody></table></div>';
    }
    panel.innerHTML = html;
    bindMediaLocation(panel, locOptions);
    bindMediaToolbar(panel, by);
    bindMediaActions(panel, by);
    panel.querySelectorAll('.album, [data-album]').forEach(el => el.onclick = () => {
      state.albumKey = el.dataset.album;
      scrollPageTop();
      refreshMedia();
    });
    restoreMediaFocus(panel, opts);
    return;
  }

  // 相册内容 / 搜索结果 / 收藏视图
  const q = albumQuery(by, keyword ? '' : album, {
    lib: String(state.mediaLib || ''),
    q: keyword, order: state.mediaOrder || 'time_desc'
  });
  // 灯箱数据源（分层模式）：当前目录 / 搜索结果（整个查询可分页加载）
  state.mediaContent = {
    by, static: false,
    queryBase: q.toString(),
    label: keyword ? ('搜索「' + keyword + '」') : (album ? albumLabel : locLabel),
  };

  const thumbOf = (f) => mediaThumbOf(f);
  const itemHtml = (f, i) => mediaGridItemHtml(f, i);
  const rowHtml = (f, i) => mediaListRowHtml(f, i);
  const bindItems = (root) => bindMediaItemEvents(root, panel);

  let first;
  const reuseItems = opts.reuse && state.mediaCache && state.mediaCache.q === q.toString();
  if (reuseItems) {
    state.mediaItems = state.mediaCache.items.slice();
    state.mediaTotal = state.mediaCache.total;
  } else {
    try {
      first = await api('/api/media?' + q.toString());
    } catch (e) {
      panel.innerHTML = html + '<p class="error">媒体加载失败：' + e + '</p>';
      bindMediaToolbar(panel, by);
      bindMediaActions(panel, by);
      restoreMediaFocus(panel, opts);
      return;
    }
    const items = await first.json();
    const total = parseInt(first.headers.get('X-Total-Count') || '0', 10) || items.length;
    state.mediaItems = items.slice();
    state.mediaTotal = total;
    state.mediaCache = { q: q.toString(), items: state.mediaItems.slice(), total };
  }
  const items = state.mediaItems;
  const total = state.mediaTotal;

  if (keyword || album) {
    html += '<div id="galleryScope" class="muted">' +
      (keyword ? '搜索「' + esc(keyword) + '」的结果（按文件名前缀匹配）'
               : '相册：' + esc(album)) + '</div>';
  } else if (favMode) {
    html += '<div id="galleryScope" class="muted">收藏的媒体</div>';
  }
  html += `<div class="muted" id="galleryStat">共 ${total} 项（已显示 ${items.length}）</div>`;

  if (!items.length) {
    html += '<p class="muted empty">' + (keyword
      ? '没有匹配「' + esc(keyword) + '」的文件。搜索按文件名前缀匹配（不区分大小写）。'
      : (favMode ? '还没有收藏任何媒体。' : '这里还没有媒体文件。')) + '</p>';
    panel.innerHTML = html;
    bindMediaToolbar(panel, by);
    bindMediaActions(panel, by);
    restoreMediaFocus(panel, opts);
    return;
  }

  html += '<div id="selectBar" class="select-bar"' + (state.mediaSelect ? '' : ' hidden') + '>' +
    '<b id="selCount">已选 0 项</b>' +
    '<button id="selAllBtn">全选已加载</button>' +
    '<button id="selNoneBtn">清空</button>' +
    '<button id="selFavBtn">收藏</button>' +
    '<button id="selUnfavBtn">取消收藏</button>' +
    '<span class="muted">Shift 点击选择范围</span>' +
    '</div>';
  if (view === 'grid') {
    html += '<div class="gallery" id="galleryGrid">' + items.map(itemHtml).join('') + '</div>';
  } else {
    html += '<div class="drive-list"><table class="files mount-files">' +
      '<thead><tr><th>名称</th><th class="col-size">大小</th>' +
      '<th class="col-time">修改时间</th><th class="col-acts"></th></tr></thead><tbody id="galleryGrid">' +
      items.map(rowHtml).join('') + '</tbody></table></div>';
  }
  html += '<div id="galleryMore" class="muted" style="padding:10px 0">' +
    (items.length < total ? '向下滚动加载更多…' : '') + '</div>';
  panel.innerHTML = html;
  bindMediaLocation(panel, locOptions);
  bindMediaToolbar(panel, by);
  bindMediaActions(panel, by);
  bindItems(panel);
  bindSelectBar(panel);
  restoreMediaFocus(panel, opts);

  let loading = false;
  const more = panel.querySelector('#galleryMore');
  const loadMore = async () => {
    if (loading || !more || state.mediaItems.length >= state.mediaTotal) return;
    loading = true;
    more.textContent = '加载中…';
    q.set('offset', String(state.mediaItems.length));
    try {
      const page = await api('/api/media?' + q.toString());
      const list = await page.json();
      const grid = panel.querySelector('#galleryGrid');
      if (!grid) { loading = false; return; }
      const start = state.mediaItems.length;
      const holder = document.createElement('div');
      holder.innerHTML = list.map((f, k) => (view === 'grid'
        ? itemHtml(f, start + k) : rowHtml(f, start + k))).join('');
      while (holder.firstChild) grid.appendChild(holder.firstChild);
      state.mediaItems.push.apply(state.mediaItems, list);
      bindItems(panel);
      updateMediaSelectionUi(panel);
      const stat = panel.querySelector('#galleryStat');
      if (stat) stat.textContent = `共 ${state.mediaTotal} 项（已显示 ${state.mediaItems.length}）`;
      more.textContent = state.mediaItems.length >= state.mediaTotal
        ? '（已全部加载）' : '向下滚动加载更多…';
      mediaTlRefresh();
    } catch (e) {
      more.textContent = '加载失败：' + e;
    }
    loading = false;
  };
  mediaTl.loadMore = loadMore;
  if (items.length < total) {
    if ('IntersectionObserver' in window) {
      const io = new IntersectionObserver((entries) => {
        if (entries.some(en => en.isIntersecting)) loadMore();
      }, { rootMargin: '600px' });
      io.observe(more);
    } else {
      more.innerHTML = '<button id="galleryMoreBtn">加载更多</button>';
      more.querySelector('#galleryMoreBtn').onclick = loadMore;
    }
  }
  if (view === 'grid') attachMediaTimeline(panel);
}

/** 相册页位置下拉（全部 / 相册 / 收藏 / 各图库） */
/*================ iCloud 式右侧竖向时间轴（内容网格视图） ================*/
/* 连续滚动浏览（无限加载已有）+ 右侧竖轴：滚动联动、拖动定位、刻度按月/按天 */
const mediaTl = { dragging: false, hideTimer: 0, scrollBound: false, loadMore: null };

function mediaTlTickKey(f, dayMode) {
  const t = ((f.taken || f.mtime || 0) * 1000) || 0;
  const d = t ? new Date(t) : new Date();
  const pad = (n) => String(n).padStart(2, '0');
  const ym = `${d.getFullYear()}-${pad(d.getMonth() + 1)}`;
  return dayMode ? `${ym}-${pad(d.getDate())}` : ym;
}

function mediaTlLabel(f) {
  const t = ((f.taken || f.mtime || 0) * 1000) || 0;
  const d = t ? new Date(t) : new Date();
  const pad = (n) => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
}

/** 内容网格：渲染右侧竖向时间轴（网格已在 panel 内） */
function attachMediaTimeline(panel) {
  const old = document.getElementById('mediaTimeline');
  if (old) old.remove();
  const grid = panel.querySelector('#galleryGrid');
  const N = state.mediaItems.length;
  if (!grid || N < 8) return;            // 照片太少不需要时间轴
  const scroller = panel;                // #panel 是页面滚动容器（不是 window）

  // 刻度粒度：跨月按月，单月按天
  let dayMode = true;
  const months = new Set();
  for (const f of state.mediaItems) months.add(mediaTlTickKey(f, false));
  if (months.size > 1) dayMode = false;
  const ticks = [];
  let last = null;
  state.mediaItems.forEach((f, i) => {
    const k = mediaTlTickKey(f, dayMode);
    if (k !== last) { ticks.push({ idx: i, label: k }); last = k; }
  });

  const el = document.createElement('div');
  el.id = 'mediaTimeline';
  el.innerHTML =
    '<div class="tl-track">' +
      '<div class="tl-line"></div>' +
      ticks.map(t => `<div class="tl-tick" data-tl-idx="${t.idx}" role="button"` +
        ` style="top:${(t.idx / Math.max(1, N - 1) * 100).toFixed(2)}%">` +
        `<i></i><span>${esc(t.label)}</span></div>`).join('') +
      '<div class="tl-thumb"></div>' +
    '</div>' +
    '<div class="tl-bubble" hidden></div>';
  panel.appendChild(el);

  const track = el.querySelector('.tl-track');
  const thumb = el.querySelector('.tl-thumb');
  const bubble = el.querySelector('.tl-bubble');
  const idxOfChild = (c) => Array.prototype.indexOf.call(grid.children, c);
  const scrollToItem = (i, smooth) => {
    const c = grid.children[Math.max(0, Math.min(grid.children.length - 1, i))];
    if (!c) return;
    const sr = scroller.getBoundingClientRect();
    const top = Math.max(0, scroller.scrollTop + (c.getBoundingClientRect().top - sr.top) -
      Math.max(0, (scroller.clientHeight - c.offsetHeight) / 2));
    scroller.scrollTo(smooth ? { top, behavior: 'smooth' } : { top });
  };
  const setThumbByIndex = (i) => {
    thumb.style.top = (N > 1 ? (i / (N - 1) * 100).toFixed(2) : 0) + '%';
  };
  const showBubble = (text) => {
    bubble.textContent = text;
    bubble.hidden = false;
    clearTimeout(mediaTl.hideTimer);
    mediaTl.hideTimer = setTimeout(() => { bubble.hidden = true; }, 900);
  };
  // 第一个可见项（按行抽查：网格行内元素垂直位置相同）
  const firstVisible = () => {
    const kids = grid.children;
    const sr = scroller.getBoundingClientRect();
    const cutoff = sr.top + 70;
    let lo = 0, hi = kids.length - 1, ans = 0;
    while (lo <= hi) {
      const mid = (lo + hi) >> 1;
      if (kids[mid].getBoundingClientRect().bottom > cutoff) { ans = mid; hi = mid - 1; }
      else lo = mid + 1;
    }
    // ans 所在行的第一个元素
    const rowTop = kids[ans].getBoundingClientRect().top;
    let first = ans;
    while (first > 0 && kids[first - 1].getBoundingClientRect().top === rowTop) first--;
    return first;
  };
  const syncThumb = () => {
    const i = firstVisible();
    setThumbByIndex(i);
    const f = state.mediaItems[i];
    if (f && !mediaTl.dragging) showBubble(mediaTlLabel(f));
  };

  // 拖动定位
  const seek = (clientY) => {
    const r = track.getBoundingClientRect();
    const frac = Math.max(0, Math.min(1, (clientY - r.top) / Math.max(1, r.height)));
    const i = Math.round(frac * (grid.children.length - 1));
    setThumbByIndex(i);
    const f = state.mediaItems[Math.min(i, state.mediaItems.length - 1)];
    showBubble(f ? mediaTlLabel(f) : '');
    scrollToItem(i, false);
    if (frac > 0.85 && i >= grid.children.length - 2 &&
        typeof mediaTl.loadMore === 'function') mediaTl.loadMore();
  };
  track.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    mediaTl.dragging = true;
    el.classList.add('dragging');
    try { track.setPointerCapture(e.pointerId); } catch (_) { /* 老浏览器忽略 */ }
    seek(e.clientY);
  });
  track.addEventListener('pointermove', (e) => { if (mediaTl.dragging) seek(e.clientY); });
  track.addEventListener('pointerup', () => {
    mediaTl.dragging = false;
    el.classList.remove('dragging');
  });
  track.addEventListener('pointercancel', () => {
    mediaTl.dragging = false;
    el.classList.remove('dragging');
  });
  el.querySelectorAll('.tl-tick').forEach(t => t.addEventListener('click', (e) => {
    e.stopPropagation();
    const i = Number(t.dataset.tlIdx);
    setThumbByIndex(i);
    showBubble(mediaTlLabel(state.mediaItems[i]));
    scrollToItem(i, true);
  }));

  // 滚动联动（#panel 上只挂一次；元素不在时自动空转）
  if (scroller && !scroller.dataset.mediaTlBound) {
    scroller.dataset.mediaTlBound = '1';
    let raf = 0;
    scroller.addEventListener('scroll', () => {
      if (!document.getElementById('mediaTimeline') || mediaTl.dragging) return;
      if (raf) return;
      raf = requestAnimationFrame(() => { raf = 0; syncThumb(); });
    }, { passive: true });
  }
  syncThumb();
}

/** 追加加载后：刻度百分比重算（N 变了），几何用真实元素位置无需缓存 */
function mediaTlRefresh() {
  const el = document.getElementById('mediaTimeline');
  if (!el) return;
  const N = state.mediaItems.length;
  el.querySelectorAll('.tl-tick').forEach(t => {
    const i = Number(t.dataset.tlIdx);
    t.style.top = (N > 1 ? (i / (N - 1) * 100).toFixed(2) : 0) + '%';
  });
}

function mediaLocationPicker(options, current) {
  const items = options.map(o =>
    `<button type="button" class="loc-item${o.key === current ? ' active' : ''}"` +
    ` data-loc="${esc(o.key)}">${esc(o.label)}</button>`).join('');
  const label = (options.find(o => o.key === current) || { label: '全部' }).label;
  return '<div class="loc-picker" id="mediaLocPicker">' +
    '<button type="button" id="mediaLocBtn" class="drive-location loc-btn">' +
      `<span id="mediaLocLabel">${esc(label)}</span><span class="loc-caret">▾</span>` +
    '</button>' +
    '<div class="loc-menu" id="mediaLocMenu" hidden>' + items + '</div></div>';
}

function bindMediaLocation(panel, options) {
  const btn = panel.querySelector('#mediaLocBtn');
  const menu = panel.querySelector('#mediaLocMenu');
  if (!btn || !menu) return;
  btn.onclick = (e) => { e.stopPropagation(); menu.hidden = !menu.hidden; };
  menu.querySelectorAll('[data-loc]').forEach(b => b.onclick = (e) => {
    e.stopPropagation();
    menu.hidden = true;
    const key = b.dataset.loc;
    state.mediaLoc = key;
    state.mediaFav = key === '@fav';
    state.mediaLib = key === '@fav' ? ''
      : (key === 'lib:0' ? '0' : key.startsWith('lib:') ? key.slice(4) : 0);
    state.albumKey = '';
    scrollPageTop();
    refreshMedia({ resetScroll: true });
  });
}
/*==================== 统一收藏：标签选择对话框与列表视图 ====================*/

/** 当前用户的收藏标签清单（可选按类型过滤） */
async function fetchFavoriteTags(kind) {
  const q = kind ? '?kind=' + encodeURIComponent(kind) : '';
  try { return await (await api('/api/favorites/tags' + q)).json(); }
  catch (e) { return []; }
}

/** 标签选择对话框：勾选已有标签 + 新建标签；确定返回标签数组，取消返回 null */
async function openFavoriteTagsDialog(currentTags = []) {
  const tags = await fetchFavoriteTags();
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  const boxes = tags.map(t =>
    '<label class="fav-tag-item"><input type="checkbox" value="' + esc(t.tag) + '"' +
    `${currentTags.includes(t.tag) ? ' checked' : ''}> ${esc(t.tag)}` +
    ` <small class="muted">(${t.count})</small></label>`).join('');
  dlg.innerHTML = '<div class="modal-box">' +
    '<h3>收藏到…</h3>' +
    '<div class="fav-tag-list">' + (boxes || '<p class="muted">还没有标签，直接确定 = 收藏到「默认」</p>') + '</div>' +
    '<label class="albumsel">新建标签：<input id="favNewTag" type="text" placeholder="如：旅行"></label>' +
    '<p class="muted">不选任何标签 = 收藏到「默认」</p>' +
    '<div class="modal-actions"><button id="favTagsCancel" type="button">取消</button>' +
    '<button id="favTagsOk" type="button" class="primary">确定</button></div></div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  openModalCount++;
  return new Promise(resolve => {
    const close = (v) => {
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      openModalCount = Math.max(0, openModalCount - 1);
      resolve(v);
    };
    dlg.querySelector('#favTagsCancel').onclick = () => close(null);
    dlg.onclick = (e) => { if (e.target === dlg) close(null); };
    dlg.querySelector('#favTagsOk').onclick = () => {
      const picked = Array.from(dlg.querySelectorAll('.fav-tag-list input:checked'))
        .map(c => c.value);
      const nt = (dlg.querySelector('#favNewTag') || {}).value || '';
      nt.split(',').map(t => t.trim()).filter(Boolean).forEach(t => {
        if (!picked.includes(t)) picked.push(t);
      });
      close(picked);
    };
  });
}

/** 相册页「收藏」视图：kind=media 的统一收藏列表（可按标签筛选） */
async function renderMediaFavorites(panel, locOptions) {
  const view = state.mediaView === 'list' ? 'list' : 'grid';
  const tag = state.mediaFavTag || '';
  let tags = [];
  let list = { entries: [] };
  try {
    tags = await (await api('/api/favorites/tags?kind=media')).json();
    list = await (await api('/api/media/favorites' +
      (tag ? '?tag=' + encodeURIComponent(tag) : ''))).json();
  } catch (e) {
    list = { entries: [], error: String(e) };
  }
  state.mediaItems = (list.entries || []).slice();   // 灯箱用
  state.mediaTotal = state.mediaItems.length;
  state.mediaContent = { by: 'date', static: true, label: '收藏' };

  let html = '<div class="drive-head">' +
    '<div class="drive-title">' +
      '<span class="drive-glyph">⭐</span>' +
      '<div class="drive-title-text">' +
        '<div class="drive-name">' + mediaLocationPicker(locOptions, '@fav') + '</div>' +
        '<div class="drive-sub">收藏</div>' +
      '</div>' +
    '</div>' +
    '<div class="drive-actions">' +
      '<button id="mediaRefresh" class="ghost" type="button">刷新</button>' +
    '</div>' +
  '</div>' +
  '<div class="drive-bar">' +
    '<div class="drive-crumbs">收藏' +
      (tag === '-' ? ' › 默认' : (tag ? ' › ' + esc(tag) : '')) + '</div>' +
    '<div class="drive-tools">' +
      '<label class="albumsel">标签：<select id="mediaFavTagSel">' +
        `<option value=""${tag === '' ? ' selected' : ''}>全部</option>` +
        `<option value="-"${tag === '-' ? ' selected' : ''}>默认</option>` +
        tags.map(t => `<option value="${esc(t.tag)}"${t.tag === tag ? ' selected' : ''}>` +
          `${esc(t.tag)}（${t.count}）</option>`).join('') +
      '</select></label>' +
      '<button id="mediaView" class="icon-btn" type="button" title="切换网格/列表视图">' +
        (view === 'grid' ? '☰' : '▦') + '</button>' +
      '<button id="mediaRefresh2" class="icon-btn" type="button" title="刷新">⟳</button>' +
    '</div>' +
  '</div>';

  const thumbOf = (f) => f.thumb
    ? `/api/media/thumb?path=${encodeURIComponent(f.thumb)}&ticket=${encodeURIComponent(state.ticket || '')}`
    : '';
  if (list.error) {
    html += `<p class="error">${esc(list.error)}</p>`;
  } else if (!state.mediaItems.length) {
    html += '<div class="drive-empty"><div class="drive-empty-icon">⭐</div>' +
      '<p>还没有收藏任何媒体</p><span class="muted">在照片上点「收藏」即可加入</span></div>';
  } else if (view === 'grid') {
    html += '<div class="gallery" id="galleryGrid">' +
      state.mediaItems.map((f, i) =>
        `<figure class="item" data-media-idx="${i}">` +
        `<button class="star on" data-unfav="${i}" title="取消收藏">★</button>` +
        (thumbOf(f) ? `<img src="${thumbOf(f)}" loading="lazy" alt="">` : '<div class="noimg">无预览</div>') +
        `<figcaption>${mediaCaptionHtml(f)}</figcaption></figure>`).join('') +
      '</div>';
  } else {
    html += '<div class="drive-list"><table class="files mount-files">' +
      '<thead><tr><th>名称</th><th class="col-size">大小</th>' +
      '<th class="col-time">拍摄时间</th><th class="col-acts"></th></tr></thead><tbody>' +
      state.mediaItems.map((f, i) =>
        `<tr data-media-idx="${i}">` +
        `<td class="name" data-label="名称">${esc(f.name)}</td>` +
        `<td class="size" data-label="大小">${humanSize(f.size || 0)}</td>` +
        `<td class="time" data-label="拍摄时间">${f.taken ? fmtTime(f.taken) : '—'}</td>` +
        '<td class="acts" data-label="操作">' +
          '<button type="button" data-unfav="' + i + '">取消收藏</button></td></tr>').join('') +
      '</tbody></table></div>';
  }
  panel.innerHTML = html;
  bindMediaLocation(panel, locOptions);
  bindMediaToolbar(panel, 'date');
  // 卡片点击 → 灯箱；星标/操作列 → 取消收藏
  panel.querySelectorAll('[data-media-idx]').forEach(el => {
    el.onclick = (e) => {
      if (e.target.closest('[data-unfav]')) return;
      openLightbox(Number(el.dataset.mediaIdx), el);
    };
  });
  panel.querySelectorAll('[data-unfav]').forEach(b => b.onclick = async (ev) => {
    ev.stopPropagation();
    const idx = Number(b.dataset.unfav);
    const f = state.mediaItems[idx];
    if (!f) return;
    try {
      await api('/api/media/favorite', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ path: f.path, favorite: false }) });
    } catch (e) { notify('取消收藏失败：' + e); return; }
    removeMediaItem(panel, idx);
  });
  const tagSel = panel.querySelector('#mediaFavTagSel');
  if (tagSel) tagSel.onchange = () => {
    state.mediaFavTag = tagSel.value;
    refreshMedia({ reuse: true });
  };
  const rBtn2 = panel.querySelector('#mediaRefresh2');
  if (rBtn2) rBtn2.onclick = () => refreshMedia();
}

/*==================== 拖拽上传（媒体收件箱 / 文件管理器当前目录） ====================*/

/** 当前页签是否接受文件拖拽；只有媒体页与文件页有明确上传目标 */
function dropUploadKind(tab) {
  if (tab === 'media') return 'media';
  if (tab === 'files') return 'files';
  if (tab === 'mounts') return 'mounts';
  return '';
}

/** 拖到媒体页 = 上传到收件箱（与「上传到相册」按钮同一路径） */
async function dropUploadMedia(files) {
  let info = { inboxShare: '' };
  try { info = await (await api('/api/media/config')).json(); } catch (e) { /* 忽略 */ }
  if (!info.inboxShare) {
    notify('未配置相册收件箱（[Media] inboxDir 或对应共享），无法上传');
    return;
  }
  const result = await uploadFilesWithProgress(files,
    f => fileApiUrl('/api/files/upload', info.inboxShare, f.name));
  if (result.ok)
    notify(`已上传 ${result.ok} 个文件到收件箱，系统正在按拍摄时间归档（数秒后出现在相册）`);
  if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
  setTimeout(() => { if (state.tab === 'media') loadTab('media'); }, 4000);
}

/** 拖到文件页 = 上传到当前共享/当前目录 */
async function dropUploadFiles(files) {
  if (!state.filesShare) {
    notify('请先在文件页选择一个共享');
    return;
  }
  const result = await uploadFilesWithProgress(files,
    f => fileApiUrl('/api/files/upload', state.filesShare, joinRel(state.filesPath, f.name)));
  if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
  if (state.tab === 'files') refreshFilesView();
}

/** 拖到存储页 = 上传到当前挂载/当前目录 */
async function dropUploadMounts(files) {
  if (!state.mountId) {
    notify('请先选择一个存储挂载');
    return;
  }
  if (state.mountReadOnly) {
    notify('当前挂载为只读，无法上传');
    return;
  }
  const result = await uploadFilesWithProgress(files,
    f => mountApiUrl('/api/mounts/upload', state.mountId,
                     joinRel(state.mountPath, f.name)));
  if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
  if (state.tab === 'mounts') loadTab('mounts');
}

/** 全局只绑定一次：#panel 在切页时复用，避免每次渲染重复注册处理器 */
function initDropUpload() {
  const panel = $('panel');
  if (!panel || panel.__dropBound) return;
  panel.__dropBound = true;
  let depth = 0;
  const hasFiles = (e) => {
    const dt = e.dataTransfer;
    if (!dt) return false;
    if (!dt.types) return true;
    return Array.from(dt.types).indexOf('Files') >= 0;
  };
  const clear = () => {
    depth = 0;
    if (panel.classList) panel.classList.remove('drop-active');
  };
  panel.addEventListener('dragenter', (e) => {
    if (!hasFiles(e)) return;
    e.preventDefault();
    depth++;
    if (dropUploadKind(state.tab) && panel.classList) panel.classList.add('drop-active');
  });
  panel.addEventListener('dragover', (e) => {
    if (!hasFiles(e)) return;
    e.preventDefault();          // 阻止浏览器直接打开被拖入的文件
    if (e.dataTransfer)
      e.dataTransfer.dropEffect = dropUploadKind(state.tab) ? 'copy' : 'none';
  });
  panel.addEventListener('dragleave', () => {
    depth = Math.max(0, depth - 1);
    if (depth === 0) clear();
  });
  panel.addEventListener('drop', async (e) => {
    e.preventDefault();
    clear();
    const kind = dropUploadKind(state.tab);
    const files = Array.from((e.dataTransfer && e.dataTransfer.files) || []);
    if (!kind || !files.length) return;
    if (kind === 'media') await dropUploadMedia(files);
    else if (kind === 'mounts') await dropUploadMounts(files);
    else await dropUploadFiles(files);
  });
}

/** 媒体页工具栏上的操作按钮（相册列表视图与内容视图都要绑定） */
function bindMediaActions(panel, by) {
  const albumBtn = panel.querySelector('#albumUploadBtn');
  const albumInput = panel.querySelector('#albumUploadInput');
  if (albumBtn && albumInput) {
    albumBtn.onclick = () => albumInput.click();
    albumInput.onchange = async () => {
      let info = { inboxShare: '' };
      try { info = await (await api('/api/media/config')).json(); } catch (e) { /* 忽略 */ }
      if (!info.inboxShare) {
        notify('未配置相册收件箱（[Media] inboxDir 或对应共享），无法从网页上传');
        return;
      }
      const files = Array.from(albumInput.files || []);
      if (!files.length) return;
      const result = await uploadFilesWithProgress(files,
        f => fileApiUrl('/api/files/upload', info.inboxShare, f.name));
      if (result.ok) {
        notify(`已上传 ${result.ok} 个文件到收件箱，系统正在按拍摄时间归档（数秒后出现在相册）`);
      }
      if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
      setTimeout(() => { if (state.tab === 'media') loadTab('media'); }, 4000);
    };
  }
  const peopleBtn = panel.querySelector('#peopleBtn');
  if (peopleBtn) peopleBtn.onclick = () => openPeopleDialog();
  const dedup = panel.querySelector('#dedupBtn');
  if (dedup) dedup.onclick = () => openDedupDialog();
}


/*==================== 影视库（Plex 式） ====================*/

const videoState = {
  view: 'home', q: '', series: '', rootPath: '',
  sort: 'mtime_desc', genre: '', year: 0,
  offset: 0, total: 0, facets: {}
};
let vMoreObserver = null;   // 电影网格滚动自动分页

function videoPosterUrl(item) {
  return item.hasPoster
    ? `/api/videos/poster?id=${item.id}&ticket=${encodeURIComponent(state.ticket || '')}` +
      `&r=${state.mediaRev}`
    : '';
}

function videoEpisodeThumbUrl(id) {
  return `/api/videos/episode-thumb?id=${id}` +
    `&ticket=${encodeURIComponent(state.ticket || '')}&r=${Date.now()}`;
}

function videoSeriesPosterUrl(key) {
  return `/api/videos/series/poster?key=${encodeURIComponent(key)}` +
    `&ticket=${encodeURIComponent(state.ticket || '')}&r=${state.mediaRev}`;
}

function videoDisplayTitle(item) {
  return item.kind === 'episode' ? (item.seriesName || '') : (item.title || '');
}

function videoPct(item) {
  if(!(item.durationMs > 0) || !(item.positionMs > 0))
    return 0;
  return Math.min(100, Math.round(item.positionMs / item.durationMs * 100));
}

function videoRemaining(item) {
  if(!(item.durationMs > 0) || !(item.positionMs > 0))
    return '';
  const left = item.durationMs - item.positionMs;
  return left > 60000 ? `剩余 ${humanDuration(left)}` : '';
}

function videoCard(item, playDirect) {
  const poster = videoPosterUrl(item);
  const title = videoDisplayTitle(item);
  const pct = videoPct(item);
  const sub = item.kind === 'episode'
    ? (item.episodeLabel || '')
    : (item.year ? String(item.year) : '');
  const rating = item.rating > 0
    ? `<span class="vrating">★ ${item.rating.toFixed(1)}</span>` : '';
  const action = playDirect ? 'play' : 'detail';
  return `<figure class="vcard" data-vid="${item.id}" data-vkind="${esc(item.kind)}"` +
      ` data-action="${action}">` +
    `<div class="vcard-poster">` +
      (poster ? `<img src="${poster}" loading="lazy" alt="">`
              : '<div class="noimg">无封面</div>') +
      (item.watched ? '<span class="vbadge">已看</span>' : rating) +
      `<button type="button" class="vmenu-btn" data-menu="${item.id}" title="更多">⋯</button>` +
      `<div class="vcard-hover"><strong>${esc(title)}</strong>` +
        (item.plot ? `<p>${esc(String(item.plot).slice(0, 110))}</p>` : '') +
        `<span class="vhover-play" data-quickplay="${item.id}">▶ 播放</span></div>` +
      (pct > 0 ? `<div class="vprogress"><i style="width:${pct}%"></i></div>` : '') +
    '</div>' +
    `<figcaption><span class="vname">${esc(title)}</span>` +
      (sub ? ` <small>${esc(sub)}</small>` : '') +
      (videoRemaining(item)
        ? `<br><small class="muted">${videoRemaining(item)}</small>` : '') +
    '</figcaption></figure>';
}

function seriesCard(row) {
  const poster = row.hasPoster ? videoSeriesPosterUrl(row.key) : '';
  return `<figure class="vcard" data-series="${encodeURIComponent(row.key)}"` +
      ' data-action="series">' +
    '<div class="vcard-poster">' +
      (poster ? `<img src="${poster}" loading="lazy" alt="">`
              : '<div class="noimg">无封面</div>') +
      (row.rating > 0 ? `<span class="vrating">★ ${row.rating.toFixed(1)}</span>` : '') +
    '</div>' +
    `<figcaption><span class="vname">${esc(row.name)}</span>` +
      `<br><small class="muted">${row.seasonCount} 季 · ${row.episodeCount} 集</small>` +
    '</figcaption></figure>';
}

function videoSection(title, viewKey, cards, wrapGrid = false) {
  const body = wrapGrid
    ? `<div class="vgrid">${cards}</div>`
    : `<div class="vrow-scroll">${cards}</div>`;
  return '<section class="vsection"><div class="vsection-head">' +
    `<h3>${esc(title)}</h3>` +
    (viewKey ? `<button type="button" class="linkbtn" data-goview="${viewKey}">查看全部 ›</button>` : '') +
    `</div>${body}</section>`;
}

/** 卡片交互：详情/直接播放/剧集详情/快捷播放/菜单 */
function bindVideoCards(root) {
  root.querySelectorAll('.vcard').forEach(card => {
    card.onclick = (e) => {
      if(e.target.closest('[data-menu]') || e.target.closest('[data-quickplay]'))
        return;
      const kind = card.dataset.action;
      if(kind === 'series') {
        openSeriesDetail(decodeURIComponent(card.dataset.series));
      } else if(kind === 'play') {
        openVideoPlayer(Number(card.dataset.vid));
      } else {
        openVideoDetail(Number(card.dataset.vid));
      }
    };
  });
  root.querySelectorAll('[data-quickplay]').forEach(btn => {
    btn.onclick = (e) => {
      e.stopPropagation();
      openVideoPlayer(Number(btn.dataset.quickplay));
    };
  });
  root.querySelectorAll('[data-menu]').forEach(btn => {
    btn.onclick = (e) => {
      e.stopPropagation();
      openVideoMenu(btn, Number(btn.dataset.menu));
    };
  });
}

function closeVideoMenu() {
  document.querySelectorAll('.vmenu-pop').forEach(el => el.remove());
}

async function openVideoMenu(anchor, id) {
  closeVideoMenu();
  let info = null;
  try { info = await (await api('/api/videos/item?id=' + id)).json(); }
  catch (e) { notify('读取条目失败：' + e); return; }
  const pop = document.createElement('div');
  pop.className = 'vmenu-pop';
  pop.innerHTML =
    '<button type="button" data-act="play">▶ 播放</button>' +
    '<button type="button" data-act="detail">详情</button>' +
    (info.kind === 'episode'
      ? '<button type="button" data-act="series">剧集详情</button>' : '') +
    `<button type="button" data-act="watch">${info.watchlisted ? '移出片单' : '加入片单'}</button>` +
    '<button type="button" data-act="watched">标记已看</button>' +
    '<button type="button" data-act="refresh">刷新元数据</button>';
  document.body.appendChild(pop);
  const rect = anchor.getBoundingClientRect ? anchor.getBoundingClientRect() : null;
  if(rect) {
    pop.style.position = 'fixed';
    pop.style.top = Math.min(window.innerHeight - 220, rect.bottom + 4) + 'px';
    pop.style.left = Math.min(window.innerWidth - 170, rect.left) + 'px';
  }
  const close = () => { pop.remove(); document.removeEventListener('click', outside); };
  const outside = (e) => { if(!pop.contains(e.target)) close(); };
  setTimeout(() => document.addEventListener('click', outside), 0);
  pop.querySelectorAll('[data-act]').forEach(b => b.onclick = async (e) => {
    e.stopPropagation();
    const act = b.dataset.act;
    close();
    if(act === 'play') {
      openVideoPlayer(id);
    } else if(act === 'detail') {
      if(info.kind === 'episode') openSeriesDetail(info.seriesKey || '');
      else openVideoDetail(id);
    } else if(act === 'series') {
      openSeriesDetail(info.seriesKey || '');
    } else if(act === 'watch') {
      try {
        await api('/api/videos/watchlist', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id, add: info.watchlisted ? 0 : 1 }) });
        notify(info.watchlisted ? '已移出片单' : '已加入片单');
        renderVideos(document.getElementById('panel'));
      } catch (err) { notify('片单操作失败：' + err); }
    } else if(act === 'watched') {
      const duration = info.durationMs || 0;
      try {
        await api('/api/videos/progress', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id, positionMs: duration, durationMs: duration,
                                 watched: 1 }) });
        notify('已标记为已看');
        renderVideos(document.getElementById('panel'));
      } catch (err) { notify('标记失败：' + err); }
    } else if(act === 'refresh') {
      try {
        await api('/api/videos/scrape/item', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id }) });
        notify('已开始刷新元数据');
        setTimeout(() => renderVideos(document.getElementById('panel')), 2500);
      } catch (err) { notify('刷新失败：' + err); }
    }
  });
}

/** 详情弹窗（电影）：海报/背景 + 简介/评分/类型 + 播放/片单/刷新 + 演职员/推荐 */
/**
 * 元数据变更后自增 mediaRev：海报 URL 带该参数，卡片/弹框重建时会取新图
 * 而不是用浏览器旧缓存。页面不再整页重绘，只更新单个卡片与详情弹框。
 */
function bumpMediaRev() { state.mediaRev = (state.mediaRev || 1) + 1; }

/** 单条「刷新元数据」是后台任务：轮询该条目直到元数据有变化（或超时） */
async function waitVideoItemUpdated(id, timeoutMs) {
  const deadline = Date.now() + (timeoutMs || 15000);
  let before = null;
  try { before = await (await api('/api/videos/item?id=' + id)).json(); } catch (e) { return false; }
  while (Date.now() < deadline) {
    await new Promise(r => setTimeout(r, 700));
    let now = null;
    try { now = await (await api('/api/videos/item?id=' + id)).json(); } catch (e) { continue; }
    if (!now || !before) return false;
    if (now.hasPoster !== before.hasPoster || now.plot !== before.plot
        || now.title !== before.title || now.year !== before.year
        || now.rating !== before.rating) return true;
  }
  return false;
}

/** 手动匹配：输入片名/剧名 → 搜索 TMDB → 选择候选并应用 */
function openVideoMatch(panel, opts) {
  if(!panel)
    return;
  panel.hidden = false;
  const scroller = panel.closest('.vdetail-content');
  if(scroller) scroller.scrollTop = 0;
  panel.innerHTML =
    '<div class="vmatch-head">手动搜索 TMDB（用正确的片名/剧名匹配）</div>' +
    '<div class="vmatch-row">' +
      `<input class="vmatch-q" type="text" value="${esc(opts.query || '')}" placeholder="片名 / 剧名">` +
      `<input class="vmatch-y" type="number" value="${opts.year || ''}" placeholder="年份（可选）">` +
      '<button class="vmatch-go" type="button">搜索</button>' +
      '<button class="vmatch-cancel" type="button">收起</button>' +
    '</div>' +
    '<div class="vmatch-msg muted"></div>' +
    '<div class="vmatch-list"></div>';
  const qEl = panel.querySelector('.vmatch-q');
  const yEl = panel.querySelector('.vmatch-y');
  const msg = panel.querySelector('.vmatch-msg');
  const list = panel.querySelector('.vmatch-list');
  panel.querySelector('.vmatch-cancel').onclick = () => { panel.hidden = true; };
  qEl.focus();
  const doSearch = async () => {
    const q = qEl.value.trim();
    if(!q) { msg.textContent = '请先输入名称'; return; }
    msg.textContent = '搜索中…';
    list.innerHTML = '';
    let rows = [];
    try {
      const url = `/api/videos/scrape/search?id=${opts.itemId}` +
        `&q=${encodeURIComponent(q)}&year=${encodeURIComponent(yEl.value || '')}`;
      rows = await (await api(url)).json();
    } catch (e) { msg.textContent = '搜索失败：' + e; return; }
    if(!Array.isArray(rows) || !rows.length) {
      msg.textContent = '没有找到候选，换个名称试试';
      return;
    }
    msg.textContent = `找到 ${rows.length} 个候选，选择正确的条目：`;
    list.innerHTML = rows.map((r, i) =>
      '<div class="vmatch-item">' +
        '<div class="vmatch-item-main">' +
          `<b>${esc(r.title || '')}</b>` +
          `${r.year ? ' <span class="muted">(' + r.year + ')</span>' : ''}` +
          (r.originalTitle && r.originalTitle !== r.title
            ? `<div class="muted">${esc(r.originalTitle)}</div>` : '') +
          (r.overview
            ? `<div class="vmatch-plot muted">${esc(String(r.overview).slice(0, 160))}</div>` : '') +
        '</div>' +
        `<button type="button" data-pick="${i}">使用</button>` +
      '</div>').join('');
    list.querySelectorAll('[data-pick]').forEach(btn => {
      btn.onclick = async () => {
        const r = rows[Number(btn.dataset.pick)];
        btn.disabled = true;
        btn.textContent = '应用中…';
        try {
          const res = await (await api('/api/videos/scrape/apply', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ id: opts.itemId, tmdbId: r.id })
          })).json();
          notify(`已应用「${r.title}」${res.updated > 1 ? '（' + res.updated + ' 集）' : ''}`);
          if(opts.onApplied) opts.onApplied();
        } catch (e) {
          btn.disabled = false;
          btn.textContent = '使用';
          msg.textContent = '应用失败：' + e;
        }
      };
    });
  };
  panel.querySelector('.vmatch-go').onclick = doSearch;
  qEl.addEventListener('keydown', (e) => { if(e.key === 'Enter') doSearch(); });
}

/** 详情弹框内容 HTML（首次打开与原地刷新共用） */
function videoDetailModalHtml(info) {
  const poster = videoPosterUrl(info);
  const title = info.title || (info.kind === 'episode' ? info.seriesName : '');
  const year = info.year ? ` (${info.year})` : '';
  const rating = info.rating > 0 ? `★ ${info.rating.toFixed(1)}` : '';
  const genres = info.genres || '';
  const pct = videoPct(info);
  const playLabel = pct > 0 ? `继续播放（${pct}%）` : '播放';
  return '<div class="modal-box wide vdetail">' +
    '<div class="vdetail-hero" style="' + (poster
      ? `background-image:url('${poster}')` : '') + '">' +
      '<div class="vdetail-shade"></div>' +
      '<div class="vdetail-main">' +
        (poster ? `<img class="vdetail-poster" src="${poster}" alt="">`
                : '<div class="vdetail-poster noimg">无封面</div>') +
        '<div class="vdetail-info">' +
          `<h2>${esc(title)}${esc(year)}</h2>` +
          `<div class="vdetail-meta">${esc(rating)}${rating && genres ? ' · ' : ''}${esc(genres)}</div>` +
          `<p class="vdetail-plot">${esc(info.plot || '暂无简介（可点「刷新元数据」）')}</p>` +
          '<div class="vdetail-actions">' +
            `<button id="vdPlay" type="button" class="primary">▶ ${esc(playLabel)}</button>` +
            `<button id="vdWatch" type="button">${info.watchlisted ? '移出片单' : '+ 片单'}</button>` +
            '<button id="vdMatchBtn" type="button">手动匹配</button>' +
            '<button id="vdRefresh" type="button">刷新元数据</button>' +
            '<button id="vdClose" type="button">关闭</button>' +
          '</div>' +
        '</div>' +
      '</div>' +
    '</div>' +
    '<div class="vdetail-content">' +
      '<div class="vmatch" id="vdMatch" hidden></div>' +
      '<div class="vdetail-extra" id="vdExtra"></div>' +
    '</div>' +
  '</div>';
}

/** 只刷新网格里某部剧的卡片海报（系列卡片按 key 聚合） */
function updateSeriesCardPoster(key) {
  const want = encodeURIComponent(key);
  document.querySelectorAll('.vcard[data-series]').forEach(card => {
    if(card.dataset.series !== want)
      return;
    const img = card.querySelector('.vcard-poster img');
    if(img) img.src = videoSeriesPosterUrl(key);
  });
}

/** 只更新影视网格里对应那一个卡片（海报/标题/评分/简介），不重绘整页 */
function updateVideoCardInPage(item) {
  if(!item)
    return;
  document.querySelectorAll('.vcard[data-vid]').forEach(card => {
    if(Number(card.dataset.vid) !== Number(item.id))
      return;
    const playDirect = card.dataset.action === 'play';
    const holder = document.createElement('div');
    holder.innerHTML = videoCard(item, playDirect);
    const fresh = holder.firstElementChild;
    if(!fresh)
      return;
    card.replaceWith(fresh);
    bindVideoCards(fresh.parentElement || document);
  });
}

/** 原地刷新详情弹框 + 对应卡片（不关闭弹框、不整页重绘） */
async function refreshVideoDetailInPlace(dlg, id) {
  let info;
  try { info = await (await api('/api/videos/item?id=' + id)).json(); }
  catch (e) { return null; }
  const scroller = dlg.querySelector('.vdetail-content');
  const keepScroll = scroller ? scroller.scrollTop : 0;
  dlg.innerHTML = videoDetailModalHtml(info);
  wireVideoDetail(dlg, info);
  const after = dlg.querySelector('.vdetail-content');
  if(after) after.scrollTop = keepScroll;
  updateVideoCardInPage(info);
  return info;
}

/** 详情弹框内的事件绑定（首次打开与原地刷新后都要重挂） */
function wireVideoDetail(dlg, info) {
  const close = () => { dlg.remove(); };
  dlg.querySelector('#vdClose').onclick = close;
  dlg.onclick = (e) => { if(e.target === dlg) close(); };
  dlg.querySelector('#vdPlay').onclick = () => { close(); openVideoPlayer(info.id); };
  dlg.querySelector('#vdWatch').onclick = async () => {
    try {
      await api('/api/videos/watchlist', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: info.id, add: info.watchlisted ? 0 : 1 }) });
      info.watchlisted = !info.watchlisted;
      dlg.querySelector('#vdWatch').textContent = info.watchlisted ? '移出片单' : '+ 片单';
      notify(info.watchlisted ? '已加入片单' : '已移出片单');
    } catch (e) { notify('片单操作失败：' + e); }
  };
  const title = info.title || (info.kind === 'episode' ? info.seriesName : '');
  dlg.querySelector('#vdMatchBtn').onclick = () => openVideoMatch(dlg.querySelector('#vdMatch'), {
    itemId: info.id,
    query: title,
    year: info.year || '',
    onApplied: async () => {
      // 应用成功后：只刷新详情弹框与该卡片，不整页重绘
      bumpMediaRev();
      await refreshVideoDetailInPlace(dlg, info.id);
    }
  });
  dlg.querySelector('#vdRefresh').onclick = async () => {
    const btn = dlg.querySelector('#vdRefresh');
    if (btn) { btn.disabled = true; btn.textContent = '刷新中…'; }
    try {
      await api('/api/videos/scrape/item', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: info.id }) });
      await waitVideoItemUpdated(info.id);
      bumpMediaRev();
      await refreshVideoDetailInPlace(dlg, info.id);
      notify('元数据已刷新');
    } catch (e) {
      notify('刷新失败：' + e);
      if (btn) { btn.disabled = false; btn.textContent = '刷新元数据'; }
    }
  };
  loadDiscover(info.id, dlg.querySelector('#vdExtra'), info.kind);
}

async function openVideoDetail(id) {
  let info;
  try { info = await (await api('/api/videos/item?id=' + id)).json(); }
  catch (e) { notify('读取详情失败：' + e); return; }
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML = videoDetailModalHtml(info);
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  wireVideoDetail(dlg, info);
}

/** 剧集详情：头部信息 + 季选择 + 集列表 + 演职员/推荐 */
async function openSeriesDetail(key, existingDlg) {
  if(!key)
    return;
  let data;
  try {
    data = await (await api('/api/videos/series/' + encodeURIComponent(key) +
      (videoState.rootPath ? '?root=' + encodeURIComponent(videoState.rootPath) : ''))).json();
  } catch (e) { notify('读取剧集失败：' + e); return; }
  const episodes = data.episodes || [];
  if(!episodes.length) { notify('该剧没有可播放的集'); return; }
  const poster = videoSeriesPosterUrl(key);
  const seasons = Array.from(new Set(episodes.map(ep => ep.season || 1)))
    .sort((a, b) => a - b);
  const next = episodes.find(ep => ep.id === data.nextEpisodeId) || episodes[0];
  let currentSeason = next.season || seasons[0];
  const dlg = existingDlg || document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML = '<div class="modal-box wide vdetail">' +
    '<div class="vdetail-hero" style="background-image:url(\'' + poster + '\')">' +
      '<div class="vdetail-shade"></div>' +
      '<div class="vdetail-main">' +
        `<img class="vdetail-poster" src="${poster}" alt="">` +
        '<div class="vdetail-info">' +
          `<h2>${esc(data.name || key)}${data.year ? ' (' + data.year + ')' : ''}</h2>` +
          `<div class="vdetail-meta">${data.rating > 0 ? '★ ' + data.rating.toFixed(1) : ''}` +
            `${data.rating && data.genres ? ' · ' : ''}${esc(data.genres || '')}` +
            `${data.rating || data.genres ? ' · ' : ''}${seasons.length} 季 · ${episodes.length} 集</div>` +
          `<p class="vdetail-plot">${esc(data.plot || '暂无简介')}</p>` +
          '<div class="vdetail-actions">' +
            `<button id="vsNext" type="button" class="primary">▶ 播放 ${esc(next.episodeLabel || '')}</button>` +
            `<button id="vsWatch" type="button">${data.watchlisted ? '移出片单' : '+ 剧集片单'}</button>` +
            '<button id="vsMatchBtn" type="button">手动匹配</button>' +
            '<button id="vsRefresh" type="button">刷新元数据</button>' +
            '<button id="vsClose" type="button">关闭</button>' +
          '</div>' +
        '</div>' +
      '</div>' +
    '</div>' +
    '<div class="vdetail-content">' +
    '<div class="vmatch" id="vsMatch" hidden></div>' +
    `<div class="vdetail-body"><div class="season-tabs" id="vsSeasons">` +
      seasons.map(s => `<button type="button" data-season="${s}"` +
        `${s === currentSeason ? ' class="active"' : ''}>第 ${s} 季</button>`).join('') +
    '</div><div id="vsEpisodes" class="ep-list"></div>' +
    '<div class="vdetail-extra" id="vsExtra"></div></div>' +
    '</div>' +
  '</div>';
  if(!existingDlg) {
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
  }
  const close = () => dlg.remove();
  dlg.querySelector('#vsClose').onclick = close;
  dlg.onclick = (e) => { if(e.target === dlg) close(); };
  dlg.querySelector('#vsNext').onclick = () => { close(); openVideoPlayer(next.id); };
  let seriesWatch = !!data.watchlisted;
  dlg.querySelector('#vsWatch').onclick = async () => {
    try {
      await api('/api/videos/watchlist', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ seriesKey: key, add: seriesWatch ? 0 : 1 }) });
      seriesWatch = !seriesWatch;
      dlg.querySelector('#vsWatch').textContent = seriesWatch ? '移出片单' : '+ 剧集片单';
      notify(seriesWatch ? '已加入剧集片单' : '已移出剧集片单');
    } catch (e) { notify('片单操作失败：' + e); }
  };
  dlg.querySelector('#vsMatchBtn').onclick = () => openVideoMatch(dlg.querySelector('#vsMatch'), {
    itemId: next.id,
    query: data.name || key,
    year: data.year || '',
    onApplied: async () => {
      // 原地刷新剧集弹框与该剧卡片，不整页重绘
      bumpMediaRev();
      await openSeriesDetail(key, dlg);
      updateSeriesCardPoster(key);
    }
  });
  dlg.querySelector('#vsRefresh').onclick = async () => {
    const btn = dlg.querySelector('#vsRefresh');
    if (btn) { btn.disabled = true; btn.textContent = '刷新中…'; }
    try {
      await api('/api/videos/scrape/item', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: next.id }) });
      await waitVideoItemUpdated(next.id);
      bumpMediaRev();
      await openSeriesDetail(key, dlg);
      updateSeriesCardPoster(key);
      notify('元数据已刷新');
    } catch (e) {
      notify('刷新失败：' + e);
      if (btn) { btn.disabled = false; btn.textContent = '刷新元数据'; }
    }
  };
  const renderSeason = (season) => {
    const list = episodes.filter(ep => (ep.season || 1) === season);
    const box = dlg.querySelector('#vsEpisodes');
    box.innerHTML = list.map(ep => {
      const pct = videoPct(ep);
      const thumb = videoEpisodeThumbUrl(ep.id);
      return `<div class="ep-row" data-ep="${ep.id}">` +
        (thumb ? `<img class="ep-thumb" src="${thumb}" loading="lazy" alt="">`
               : '<div class="ep-thumb noimg">无图</div>') +
        '<div class="ep-main">' +
          `<div class="ep-title">${esc(ep.episodeLabel || '')}` +
            `${ep.watched ? ' <span class="vbadge inline">已看</span>' : ''}</div>` +
          `<div class="ep-meta muted">${humanSize(ep.size || 0)}` +
            `${ep.durationMs ? ' · ' + humanDuration(ep.durationMs) : ''}` +
            `${pct > 0 && !ep.watched ? ' · 已看 ' + pct + '%' : ''}</div>` +
        '</div>' +
        '<button type="button" class="ep-play" data-ep-play="' + ep.id + '">▶</button>' +
      '</div>';
    }).join('') || '<p class="muted">本季没有剧集</p>';
    box.querySelectorAll('[data-ep]').forEach(row => {
      row.onclick = () => { close(); openVideoPlayer(Number(row.dataset.ep)); };
    });
  };
  renderSeason(currentSeason);
  dlg.querySelectorAll('[data-season]').forEach(b => b.onclick = () => {
    currentSeason = Number(b.dataset.season);
    dlg.querySelectorAll('[data-season]').forEach(x => x.classList.toggle(
      'active', Number(x.dataset.season) === currentSeason));
    renderSeason(currentSeason);
  });
  loadDiscover(next.id, dlg.querySelector('#vsExtra'), 'episode');
}

/** 演职员/预告片/相似推荐（TMDB 按需查询） */
async function loadDiscover(itemId, container, kind) {
  if(!container)
    return;
  container.innerHTML = '<p class="muted">加载演职员与推荐…</p>';
  let data = null;
  try { data = await (await api('/api/videos/discover?id=' + itemId)).json(); }
  catch (e) { container.innerHTML = ''; return; }
  let html = '';
  if(data.cast && data.cast.length) {
    html += '<p class="vdiscover-cast"><span class="muted">演职员：</span>' +
      data.cast.map(c => esc(c.name) + (c.role ? `<small class="muted">（${esc(c.role)}）</small>` : ''))
        .join('、') + '</p>';
  }
  if(data.trailer && data.trailer.url) {
    html += `<p><a class="btn" href="${esc(data.trailer.url)}" target="_blank" rel="noopener">` +
      `▶ 预告片${data.trailer.name ? '：' + esc(data.trailer.name) : ''}</a></p>`;
  }
  if(data.similar && data.similar.length) {
    const targetView = kind === 'episode' ? 'series' : 'movie';
    html += '<h3 class="vdiscover-title">相似推荐</h3><div class="vrow-scroll">' +
      data.similar.map(s => {
        const img = s.poster
          ? `<img src="${esc(s.poster)}" loading="lazy" alt="">`
          : '<div class="noimg">无图</div>';
        return `<figure class="vcard vcard-similar" data-similar-title="${esc(s.title)}"` +
          ` data-similar-view="${targetView}">` +
          `<div class="vcard-poster">${img}</div>` +
          `<figcaption><span class="vname">${esc(s.title)}</span>` +
          `${s.year ? `<br><small class="muted">${s.year}` +
            `${s.rating ? ' · ★ ' + Number(s.rating).toFixed(1) : ''}</small>` : ''}` +
          '</figcaption></figure>';
      }).join('') + '</div>';
  }
  container.innerHTML = html;
  container.querySelectorAll('[data-similar-title]').forEach(el => {
    el.onclick = () => {
      document.querySelectorAll('.modal').forEach(m => m.remove());
      videoState.q = el.dataset.similarTitle || '';
      videoState.view = el.dataset.similarView || 'movie';
      videoState.offset = 0;
      renderVideos(document.getElementById('panel'));
    };
  });
}

/** 工具栏 + 视图/搜索/刮削状态 */
function videoToolbar(status) {
  const views = [['home', '全部'], ['movie', '电影'], ['series', '剧集'],
                 ['played', '最近播放'], ['recent', '最近添加'],
                 ['watchlist', '我的片单'], ['path', '按路径']];
  const tabs = views.map(([v, t]) =>
    `<button type="button" class="vtab${v === videoState.view ? ' active' : ''}"` +
      ` data-vview="${v}">${esc(t)}</button>`).join('');
  const rootText = videoState.rootPath || '';
  const rootChip = rootText
    ? `<button id="vRootBack" class="vroot-chip" type="button" title="清除路径筛选：${esc(rootText)}">` +
        `<span class="vroot-text">${esc(rootText)}</span>` +
        '<span class="vroot-x" aria-hidden="true">✕</span>' +
      '</button>'
    : '';
  return '<div class="toolbar files-bar video-bar">' +
    '<div class="video-top">' +
      '<div class="vview-tabs" role="tablist" aria-label="影视视图">' + tabs + '</div>' +
      '<div class="vtoolbar-controls">' +
        (status.scanning ? '<span class="vtool-note">扫描中…</span>' : '') +
        '<span class="vtool-note" id="vScrapeStatus"></span>' +
        (videoState.series ? '<button id="vBack" class="vchip-btn" type="button">返回剧集</button>' : '') +
        rootChip +
        '<div class="vsearch-wrap">' +
          '<input id="vSearch" class="vsearch" placeholder="搜索片名/剧名" value="' +
            esc(videoState.q || '') + '">' +
        '</div>' +
        '<div class="vmore-wrap">' +
          '<button id="vMoreActions" class="vmore-btn" type="button" title="更多操作" ' +
            'aria-haspopup="true" aria-expanded="false">…</button>' +
          '<div id="vActionsMenu" class="vmore-menu" hidden>' +
            '<button type="button" data-vaction="rescan">重新扫描</button>' +
            '<button type="button" data-vaction="scrape" ' +
              'title="从 TMDB / Bangumi 拉取片名、简介、评分与海报">刮削元数据</button>' +
          '</div>' +
        '</div>' +
      '</div>' +
    '</div>' +
    '<div class="vgenre-tabs" id="vGenreTabs" role="tablist" aria-label="视频类型">' +
      '<span class="muted">类型加载中…</span></div>' +
    '</div>';
      '<button id="vMoreActions" class="vmore-btn" type="button" title="更多操作" ' +
        'aria-haspopup="true" aria-expanded="false">…</button>' +
      '<div id="vActionsMenu" class="vmore-menu" hidden>' +
        '<button type="button" data-vaction="rescan">重新扫描</button>' +
        '<button type="button" data-vaction="scrape" ' +
          'title="从 TMDB / Bangumi 拉取片名、简介、评分与海报">刮削元数据</button>' +
      '</div>' +
    '</div>' +
    '<div class="vgenre-tabs" id="vGenreTabs" role="tablist" aria-label="视频类型">' +
      '<span class="muted">类型加载中…</span></div>' +
    '</div>';
}

function videoGenreTabsHtml(genres) {
  const list = [''].concat(genres || []);
  const label = (g) => g || '全部';
  return list.map(g =>
    `<button type="button" class="vtab vgenre-tab${g === (videoState.genre || '') ? ' active' : ''}"` +
      ` data-vgenre="${esc(g)}">${esc(label(g))}</button>`).join('');
}

function bindVideoGenreTabs(panel, genres) {
  const box = panel.querySelector('#vGenreTabs');
  if(!box)
    return;
  box.innerHTML = videoGenreTabsHtml(genres);
  box.querySelectorAll('[data-vgenre]').forEach(b => b.onclick = () => {
    videoState.genre = b.dataset.vgenre || '';
    videoState.offset = 0;
    renderVideos(document.getElementById('panel'));
  });
}

async function refreshVideoGenreTabs(panel) {
  if(!['home', 'movie', 'series'].includes(videoState.view)) {
    const box = panel.querySelector('#vGenreTabs');
    if(box) box.innerHTML = '';
    return;
  }
  const facetKind = videoState.view === 'movie' ? 'movie'
    : videoState.view === 'series' ? 'episode' : '';
  const facets = await videoFacets(facetKind);
  bindVideoGenreTabs(panel, facets.genres || []);
}

async function videoFacets(kind) {
  if(videoState.facets[kind])
    return videoState.facets[kind];
  try {
    const data = await (await api('/api/videos/facets?kind=' + encodeURIComponent(kind))).json();
    videoState.facets[kind] = data || { genres: [], years: [] };
  } catch (e) {
    videoState.facets[kind] = { genres: [], years: [] };
  }
  return videoState.facets[kind];
}

function videoFilterBar(facets, kind) {
  const showFacets = true;      // 电影与剧集都支持类型/年份（剧集按集过滤）
  return '<div class="toolbar files-bar vfilter">' +
    '<label>排序：<select id="vSort">' +
      [['mtime_desc', '最近更新'], ['added_desc', '最近添加'], ['rating_desc', '评分'],
       ['year_desc', '年份 ↓'], ['year_asc', '年份 ↑'], ['name_asc', '名称']]
        .map(([v, t]) => `<option value="${v}"${videoState.sort === v ? ' selected' : ''}>${t}</option>`)
        .join('') + '</select></label>' +
    (showFacets
      ? '<label>年份：<select id="vYear"><option value="0">全部</option>' +
          (facets.years || []).map(y => `<option value="${y}"` +
            `${videoState.year === y ? ' selected' : ''}>${y}</option>`).join('') +
        '</select></label>'
      : '') +
    '<span class="muted" id="vCount"></span>' +
    '</div>';
}

function bindVideoFilters(body, kind) {
  const sort = body.querySelector('#vSort');
  if(sort) sort.onchange = () => { videoState.sort = sort.value; videoState.offset = 0; renderVideos(document.getElementById('panel')); };
  const year = body.querySelector('#vYear');
  if(year) year.onchange = () => { videoState.year = Number(year.value) || 0; videoState.offset = 0; renderVideos(document.getElementById('panel')); };
}

async function loadMovieGrid(body, append, kind = 'movie') {
  if(vMoreObserver) { vMoreObserver.disconnect(); vMoreObserver = null; }
  const limit = 60;
  const offset = append ? videoState.offset : 0;
  const params = new URLSearchParams({ kind, limit: String(limit),
    offset: String(offset), sort: videoState.sort, q: videoState.q || '' });
  if(videoState.genre) params.set('genre', videoState.genre);
  if(videoState.year) params.set('year', String(videoState.year));
  if(videoState.rootPath) params.set('root', videoState.rootPath);
  let data = { items: [], total: 0 };
  try { data = await (await api('/api/videos?' + params.toString())).json(); }
  catch (e) { body.querySelector('#vGrid').innerHTML = '<p class="error">加载失败：' + e + '</p>'; return; }
  const items = data.items || [];
  videoState.offset = offset + items.length;
  videoState.total = data.total || 0;
  const grid = body.querySelector('#vGrid');
  if(!append)
    grid.innerHTML = items.length ? '' : '<p class="muted">没有内容</p>';
  if(items.length) {
    const box = document.createElement('div');
    box.className = 'vgrid';
    box.innerHTML = items.map(i => videoCard(i, false)).join('');
    grid.appendChild(box);
    bindVideoCards(box);
  }
  const count = body.querySelector('#vCount');
  if(count) count.textContent = kind === 'movie' ? `共 ${videoState.total} 部` : `共 ${videoState.total} 项`;
  const more = body.querySelector('#vMore');
  if(more) {
    if(videoState.offset < videoState.total) {
      more.innerHTML = '<div id="vMoreSentinel" class="muted">上滑加载更多…</div>';
      const sentinel = more.querySelector('#vMoreSentinel');
      if(sentinel && window.IntersectionObserver) {
        vMoreObserver = new IntersectionObserver((entries) => {
          if(entries.some(en => en.isIntersecting)) {
            if(vMoreObserver) { vMoreObserver.disconnect(); vMoreObserver = null; }
            loadMovieGrid(body, true);
          }
        }, { rootMargin: '400px' });
        vMoreObserver.observe(sentinel);
      } else {
        more.innerHTML = `<button type="button" id="vMoreBtn">加载更多（${videoState.offset}/${videoState.total}）</button>`;
        const btn = more.querySelector('#vMoreBtn');
        if(btn) btn.onclick = () => loadMovieGrid(body, true);
      }
    } else {
      more.innerHTML = '';
    }
  }
}

/* 「全部 + 类型」：电影按条目显示，剧集按剧聚合，不把每一集铺出来。 */
async function loadAllGrid(body, append) {
  if(vMoreObserver) { vMoreObserver.disconnect(); vMoreObserver = null; }
  const limit = 30;
  const offset = append ? videoState.offset : 0;
  const common = { limit: String(limit), offset: String(offset),
                   sort: videoState.sort, q: videoState.q || '' };
  if(videoState.genre) common.genre = videoState.genre;
  if(videoState.year) common.year = String(videoState.year);
  if(videoState.rootPath) common.root = videoState.rootPath;
  const movieParams = new URLSearchParams({ kind: 'movie', ...common });
  const seriesParams = new URLSearchParams({ q: common.q || '', sort: common.sort || '',
                                             genre: common.genre || '',
                                             year: common.year || '0' });
  const [movieRes, seriesRes] = await Promise.allSettled([
    api('/api/videos?' + movieParams.toString()),
    api('/api/videos/series?' + seriesParams.toString())
  ]);
  let movies = [];
  let movieTotal = 0;
  let series = [];
  if(movieRes.status === 'fulfilled') {
    const data = await movieRes.value.json();
    movies = data.items || [];
    movieTotal = data.total || 0;
  }
  if(seriesRes.status === 'fulfilled') series = await seriesRes.value.json() || [];
  if(!document.body.contains(body.querySelector('#vGrid') || body)) return;
  videoState.offset = offset + Math.max(movies.length, series.length);
  videoState.total = movieTotal + series.length;
  const grid = body.querySelector('#vGrid');
  if(!append) grid.innerHTML = (movies.length || series.length)
    ? '' : '<p class="muted">没有内容</p>';
  if(movies.length || series.length) {
    const box = document.createElement('div');
    box.className = 'vgrid';
    box.innerHTML = movies.map(i => videoCard(i, false)).join('') +
                    series.map(row => seriesCard(row)).join('');
    grid.appendChild(box);
    bindVideoCards(box);
  }
  const count = body.querySelector('#vCount');
  if(count) count.textContent = `电影 ${movieTotal} · 剧集 ${series.length ? '已加载' : 0}`;
  const more = body.querySelector('#vMore');
  if(more) {
    // series 接口暂无 total；两路任一还有整页数据就继续加载。
    const hasMore = movies.length >= limit || series.length >= limit;
    if(hasMore) {
      more.innerHTML = '<div id="vMoreSentinel" class="muted">上滑加载更多…</div>';
      const sentinel = more.querySelector('#vMoreSentinel');
      if(sentinel && window.IntersectionObserver) {
        vMoreObserver = new IntersectionObserver((entries) => {
          if(entries.some(en => en.isIntersecting)) {
            if(vMoreObserver) { vMoreObserver.disconnect(); vMoreObserver = null; }
            loadAllGrid(body, true);
          }
        }, { rootMargin: '400px' });
        vMoreObserver.observe(sentinel);
      } else {
        more.innerHTML = `<button type="button" id="vMoreBtn">加载更多</button>`;
        const btn = more.querySelector('#vMoreBtn');
        if(btn) btn.onclick = () => loadAllGrid(body, true);
      }
    } else {
      more.innerHTML = '';
    }
  }
}

async function loadSeriesGrid(body) {
  let rows = [];
  const sortMap = { mtime_desc: 'latest', added_desc: 'latest', rating_desc: 'rating_desc',
                    name_asc: 'name_asc' };
  const sortParam = sortMap[videoState.sort] || '';
  let url = '/api/videos/series?q=' + encodeURIComponent(videoState.q || '') +
    '&sort=' + encodeURIComponent(sortParam);
  if(videoState.genre) url += '&genre=' + encodeURIComponent(videoState.genre);
  if(videoState.year) url += '&year=' + String(videoState.year);
  if(videoState.rootPath) url += '&root=' + encodeURIComponent(videoState.rootPath);
  try { rows = await (await api(url)).json(); }
  catch (e) { body.querySelector('#vGrid').innerHTML = '<p class="error">加载失败：' + e + '</p>'; return; }
  const grid = body.querySelector('#vGrid');
  grid.innerHTML = rows.length
    ? '<div class="vgrid">' + rows.map(seriesCard).join('') + '</div>'
    : '<p class="muted">还没有剧集</p>';
  bindVideoCards(grid);
  const count = body.querySelector('#vCount');
  if(count) count.textContent = `共 ${rows.length} 部剧集`;
}

async function renderHome(body) {
  body.innerHTML = '<p class="muted">加载中…</p>';
  const specs = [
    { title: '我的片单', view: 'watchlist', url: '/api/videos/watchlist?limit=20', play: false },
    { title: '剧集片单', view: '', url: '/api/videos/watchlist?kind=series&limit=20', series: true },
    { title: '电影', view: 'movie', url: '/api/videos?kind=movie&sort=mtime_desc&limit=18',
      play: false, wrapGrid: true },
    { title: '剧集', view: 'series', url: '/api/videos/series?limit=18', play: false,
      series: true, wrapGrid: true }
  ];
  const results = await Promise.all(specs.map(async spec => {
    try { return await (await api(spec.url)).json(); }
    catch (e) { return spec.series ? [] : { items: [] }; }
  }));
  let html = '';
  specs.forEach((spec, i) => {
    const data = results[i];
    if(spec.series) {
      const rows = Array.isArray(data) ? data : [];
      if(rows.length)
        html += videoSection(spec.title, spec.view, rows.map(seriesCard).join(''),
                             !!spec.wrapGrid);
      return;
    }
    const items = Array.isArray(data) ? data : (data.items || []);
    if(items.length)
      html += videoSection(spec.title, spec.view,
        items.map(item => videoCard(item, spec.play)).join(''), !!spec.wrapGrid);
  });
  body.innerHTML = html || '<p class="muted">影视库还没有内容，先点「重新扫描」。</p>';
  bindVideoCards(body);
  body.querySelectorAll('[data-goview]').forEach(b => b.onclick = () => {
    videoState.view = b.dataset.goview;
    videoState.offset = 0;
    renderVideos(document.getElementById('panel'));
  });
}

async function renderVideos(panel) {
  let status = { scanning: false, progress: 0, movies: 0, episodes: 0, roots: 0 };
  try { status = await (await api('/api/videos/status')).json(); } catch (e) { /* 忽略 */ }

  let html = videoToolbar(status);
  if(!status.roots) {
    panel.innerHTML = html + '<p>影视库还没有配置根目录。' +
      (isAdmin() ? '请在「设置」页的「影视设置」中添加一个或多个目录。'
                 : '请联系管理员在「设置」页配置影视库路径。') + '</p>';
    bindVideosToolbar(panel);
    return;
  }
  panel.innerHTML = html + '<div id="vBody">' + loadingSkeleton('video') + '</div>';
  bindVideosToolbar(panel);
  (async () => {
    try {
      const st = await (await api('/api/videos/scrape/status')).json();
      const el = panel.querySelector('#vScrapeStatus');
      if(!el) return;
      if(st.running) el.textContent = `刮削中 ${st.done}/${st.total}（失败 ${st.failed}）`;
      else if(st.done > 0) el.textContent = `上次刮削 ${st.done} 条${st.failed ? `，失败 ${st.failed}` : ''}`;
      else if(!st.enabled) el.textContent = '刮削未启用';
    } catch (e) { /* 忽略 */ }
  })();
  refreshVideoGenreTabs(panel);
  const body = panel.querySelector('#vBody');
  if(!body) return;

  try {
    if(videoState.series) {
      await openSeriesDetail(videoState.series);
      videoState.series = '';
      await renderHome(body);
      return;
    }
    if(videoState.view === 'home') {
      // 「全部」未选类型时仍是聚合首页；选择类型后变成全库过滤网格。
      if(videoState.genre) {
        body.innerHTML = '<div id="vGrid"></div><div id="vMore" class="vmore"></div>';
        await loadAllGrid(body, false);
        return;
      }
      await renderHome(body);
      return;
    }
    if(videoState.view === 'path') {
      if(!videoState.rootPath) {
        const paths = await (await api('/api/videos/paths?kind=video')).json();
        if(!paths.length) { body.innerHTML = '<p class="muted">暂无可见路径</p>'; return; }
        body.innerHTML = '<div class="vpath-grid">' + paths.map(p => {
          const name = String(p.path || '').split('/').filter(Boolean).pop() || p.path;
          return `<figure class="vcard vpath-card" data-path="${encodeURIComponent(p.path)}">` +
            '<div class="vpath-ico" aria-hidden="true">📁</div>' +
            '<div class="vpath-info">' +
              `<div class="vpath-name">${esc(name)}</div>` +
              `<div class="vpath-full" title="${esc(p.path)}">${esc(p.path)}</div>` +
              `<div class="vpath-count">${p.movies || 0} 部电影 · ${p.episodes || 0} 集</div>` +
            '</div></figure>';
        }).join('') + '</div>';
        body.querySelectorAll('[data-path]').forEach(f => f.onclick = () => {
          videoState.rootPath = decodeURIComponent(f.dataset.path);
          renderVideos(panel);
        });
        return;
      }
      const data = await (await api('/api/videos?limit=200&root=' +
        encodeURIComponent(videoState.rootPath))).json();
      const items = data.items || [];
      body.innerHTML = items.length
        ? '<div class="vgrid">' + items.map(i => videoCard(i, false)).join('') + '</div>'
        : '<p class="muted">该路径暂无内容</p>';
      bindVideoCards(body);
      return;
    }
    if(videoState.view === 'movie') {
      const facets = await videoFacets('movie');
      body.innerHTML = videoFilterBar(facets, 'movie') +
        '<div id="vGrid"></div><div id="vMore" class="vmore"></div>';
      bindVideoFilters(body, 'movie');
      await loadMovieGrid(body, false);
      return;
    }
    if(videoState.view === 'series') {
      const facets = await videoFacets('episode');
      body.innerHTML = videoFilterBar(facets, 'series') +
        '<div id="vGrid"></div><div id="vMore"></div>';
      bindVideoFilters(body, 'series');
      await loadSeriesGrid(body);
      return;
    }
    // 继续观看 / 最近播放 / 最近添加 / 片单
    let url = '';
    let play = true;
    if(videoState.view === 'played') url = '/api/videos/played?limit=60&kind=video';
    else if(videoState.view === 'watchlist') { url = '/api/videos/watchlist?limit=200'; play = false; }
    else url = '/api/videos/recent?days=30&limit=60&kind=video';
    if(videoState.rootPath)
      url += '&root=' + encodeURIComponent(videoState.rootPath);
    let data = { items: [] };
    try { data = await (await api(url)).json(); } catch (e) { data = { items: [] }; }
    const items = Array.isArray(data) ? data : (data.items || []);
    body.innerHTML = items.length
      ? '<div class="vgrid">' + items.map(i => videoCard(i, play)).join('') + '</div>'
      : '<p class="muted">没有内容</p>';
    bindVideoCards(body);
  } catch (e) {
    body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
  }
}
/**
 * 影视/音乐库设置（内嵌在设置页）：库路径 + 路径权限（+ 影视元数据刮削）。
 * 视频与音乐各渲染一份，元素 ID 用前缀区分（vr* / ar*）。
 */
/**
 * 影视/音乐库路径（设置页内嵌；视频另含元数据刮削）。
 * 目录列表下方是「＋ 添加目录」按钮，点开才出现输入框，确认后收起。
 */
async function renderRootsSection(box, kind, ctx) {
  if (!isAdmin()) return;
  const isVideo = kind === 'video';
  const p = isVideo ? 'vr' : 'ar';          // 本节元素 ID 前缀
  let data = { video: [], audio: [] };
  try { data = await (await api('/api/videos/roots')).json(); }
  catch (e) { box.innerHTML = '<p class="error">读取库路径失败：' + esc(String(e)) + '</p>'; return; }
  let settings = (ctx && ctx.settings) || {};
  if (isVideo && !ctx) {
    try { settings = await (await api('/api/settings')).json(); } catch (e) { settings = {}; }
  }
  let paths = (isVideo ? data.video : data.audio).slice();
  const other = (isVideo ? data.audio : data.video).slice();
  let aclMap = (isVideo ? data.videoAcl : data.audioAcl) || {};
  let metaHtml = '';
  if (isVideo) {
    let rows = '';
    for (const field of SETTINGS_SPECS.video.fields)
      rows += `<tr><td>${esc(field.label)}</td><td>${settingsFieldHtml(field, settings)}</td></tr>`;
    metaHtml = '<h3 class="roots-meta-title">元数据刮削</h3>' +
      '<table><tbody>' + rows + '</tbody></table>' +
      '<p class="muted">扫描到新片目时按此配置刮削（保存后立即生效）。</p>';
  }
  box.innerHTML =
    `<h3>${isVideo ? '影视设置' : '音乐库设置'}</h3>` +
    '<p class="muted">库路径可以添加多个目录，均为服务器上的绝对路径，例如 ' +
      '<code>/mnt/media/movies</code>；删除或新增后点底部「保存设置」生效。</p>' +
    `<div id="${p}List" class="roots-list"></div>` +
    '<div class="add-dir">' +
      `<button id="${p}AddBtn" type="button">＋ 添加目录</button>` +
      `<div id="${p}Form" class="add-dir-form" hidden>` +
        `<label>目录 <input id="${p}Input" placeholder="/mnt/media/movies"></label>` +
        `<button id="${p}Confirm" type="button" class="primary">确定</button>` +
        `<button id="${p}Cancel" type="button">取消</button>` +
      '</div>' +
    '</div>' +
    metaHtml +
    `<p id="${p}Error" class="error roots-error"></p>`;
  const errorEl = box.querySelector('#' + p + 'Error');
  const listEl = box.querySelector('#' + p + 'List');
  const formEl = box.querySelector('#' + p + 'Form');
  const inputEl = box.querySelector('#' + p + 'Input');
  addPathBrowseBtn(inputEl, { title: p === 'video' ? '选择影视库目录' : '选择音乐库目录' });
  const render = () => {
    if (!paths.length) {
      listEl.innerHTML = '<p class="muted">暂无路径</p>';
      return;
    }
    listEl.innerHTML = paths.map((pth, i) =>
      `<div class="roots-row"><code>${esc(pth)}</code>` +
      `<button type="button" data-acl-root="${i}">权限</button>` +
      `<button type="button" data-rm-root="${i}">删除</button></div>`).join('');
    listEl.querySelectorAll('[data-rm-root]').forEach(b => {
      b.onclick = () => {
        paths.splice(Number(b.dataset.rmRoot), 1);
        if (errorEl) errorEl.textContent = '';
        render();
      };
    });
    listEl.querySelectorAll('[data-acl-root]').forEach(b => {
      b.onclick = async () => {
        const pth = paths[Number(b.dataset.aclRoot)];
        await openAclTree({
          scope: isVideo ? 'video' : 'music',
          resource: pth,
          title: (isVideo ? '影视库' : '音乐库') + '路径权限：' + pth,
          hint: '该路径下：查看/下载用于浏览与播放；上传/删除/分享暂由文件管理能力决定。',
        });
      };
    });
  };
  const openForm = () => {
    if (!formEl) return;
    formEl.hidden = false;
    if (inputEl) { inputEl.value = ''; inputEl.focus(); }
  };
  const closeForm = () => {
    if (formEl) formEl.hidden = true;
    if (inputEl) inputEl.value = '';
    if (errorEl) errorEl.textContent = '';
  };
  const confirmAdd = () => {
    const value = String(inputEl && inputEl.value || '').trim();
    if (!value) { if (errorEl) errorEl.textContent = '目录不能为空'; return; }
    if (paths.includes(value)) {
      if (errorEl) errorEl.textContent = '路径已在列表中：' + value;
      return;
    }
    paths.push(value);
    closeForm();
    render();
  };
  box.querySelector('#' + p + 'AddBtn').onclick = () => {
    if (errorEl) errorEl.textContent = '';
    if (formEl && formEl.hidden) openForm(); else closeForm();
  };
  box.querySelector('#' + p + 'Confirm').onclick = confirmAdd;
  box.querySelector('#' + p + 'Cancel').onclick = closeForm;
  if (inputEl) inputEl.onkeydown = (e) => {
    if (e.key === 'Enter') { e.preventDefault(); confirmAdd(); }
    else if (e.key === 'Escape') closeForm();
  };
  if (ctx) {
    let initPaths = ((isVideo ? data.video : data.audio) || []).slice();
    (ctx.afterSave = ctx.afterSave || []).push(() => { initPaths = paths.slice(); });
    const same = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
    ctx.collectors.push(() => {
      if (same(paths, initPaths)) return {};
      return { roots: isVideo ? { video: paths.slice(), audio: other.slice() }
                              : { video: other.slice(), audio: paths.slice() } };
    });
  }
  render();
}

function bindVideosToolbar(panel) {
  panel.querySelectorAll('[data-vview]').forEach(b => b.onclick = () => {
    const view = b.dataset.vview;
    if(view === videoState.view) return;
    videoState.view = view;
    videoState.series = '';
    videoState.genre = '';
    videoState.offset = 0;
    renderVideos(panel);
  });
  panel.querySelectorAll('[data-vgenre]').forEach(b => b.onclick = () => {
    videoState.genre = b.dataset.vgenre || '';
    videoState.offset = 0;
    renderVideos(panel);
  });
  const moreBtn = panel.querySelector('#vMoreActions');
  const moreMenu = panel.querySelector('#vActionsMenu');
  if(moreBtn && moreMenu) {
    moreBtn.onclick = (e) => {
      e.stopPropagation();
      const open = moreMenu.hidden;
      moreMenu.hidden = !open;
      moreBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
    };
    moreMenu.addEventListener('click', (e) => e.stopPropagation());
    moreMenu.querySelectorAll('[data-vaction]').forEach(b => b.onclick = async () => {
      moreMenu.hidden = true;
      moreBtn.setAttribute('aria-expanded', 'false');
      if(b.dataset.vaction === 'rescan') await runRescan();
      else if(b.dataset.vaction === 'scrape') await runScrape();
    });
  }
  const runRescan = async () => {
    try {
      await api('/api/videos/rescan', { method: 'POST' });
      notify('已开始扫描（进度可稍后刷新查看）');
    } catch (e) { notify('触发失败：' + e); }
    videoState.facets = {};
    setTimeout(() => renderVideos(panel), 1500);
  };
  const runScrape = async () => {
    try {
      const st = await (await api('/api/videos/scrape/status')).json();
      if (!st.enabled) {
        notify('未启用刮削：请在 conf 的 [Metadata] 里配置 provider（tmdb 需 tmdbApiKey；国内可用 bangumi）');
        return;
      }
      if (!(await modalConfirm(`从 ${st.provider} 刮削缺失的元数据/海报？`, { okText: '开始刮削' }))) return;
      const res = await api('/api/videos/scrape', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ missingOnly: true, limit: 500 }) });
      if (!res.ok) {
        const body = await res.json().catch(() => ({}));
        throw new Error(body.error || ('HTTP ' + res.status));
      }
      notify('已开始刮削（每 300ms 一条，可稍后刷新查看进度）');
      setTimeout(() => renderVideos(panel), 2000);
    } catch (e) { notify('启动失败：' + e); }
  };
  const rootBack = panel.querySelector('#vRootBack');
  if (rootBack) rootBack.onclick = () => { videoState.rootPath = ''; renderVideos(panel); };
  const search = panel.querySelector('#vSearch');
  if (search) {
    const apply = async () => {
      const v = String(search.value || '').trim();
      if (v === (videoState.q || '')) return;
      videoState.q = v;
      videoState.offset = 0;
      if (videoState.view === 'home')
        videoState.view = 'movie';
      await renderVideos(panel);
      // 重绘后把焦点/光标还给搜索框，避免输入被中断
      const el = panel.querySelector('#vSearch');
      if (el && el.focus) {
        el.focus();
        if (typeof el.setSelectionRange === 'function' && typeof el.value === 'string') {
          try { el.setSelectionRange(el.value.length, el.value.length); } catch (e) { /* 忽略 */ }
        }
      }
    };
    search.oninput = debounce(apply, 300);
    search.onkeydown = (e) => { if (e.key === 'Enter') apply(); };
  }
  const back = panel.querySelector('#vBack');
  if (back) back.onclick = () => { videoState.series = ''; renderVideos(panel); };
}

/** 播放器：Range 直连 + 每 10 秒上报进度 + 字幕轨 */
let videoKeyHandler = null;
let videoTimer = null;

async function openVideoPlayer(id, kind) {
  let info;
  try { info = await (await api('/api/videos/item?kind=' + encodeURIComponent(kind || 'video') +
      '&id=' + id)).json(); }
  catch (e) { notify('读取失败：' + e); return; }
  if(document.getElementById('videoPlayer'))
    closeVideoPlayer();
  // 音轨浏览器不支持（TrueHD/DTS/AC3…）→ 默认走「视频直通 + 音频转 AAC」，
  // 画面无损不重编码，只修声音
  const audioFix = info.audioUnsupported === true;
  const qs = (v) => encodeURIComponent(v);
  const tKey = `&ticket=${encodeURIComponent(state.ticket || '')}`;
  const directSrc = `/api/videos/stream?kind=${qs(info.kind)}&id=${info.id}${tKey}`;
  const audioFixSrc = `/api/videos/transcode?kind=${qs(info.kind)}&id=${info.id}` +
    `&video=copy${tKey}`;
  const overlay = document.createElement('div');
  overlay.id = 'videoPlayer';
  overlay.className = 'modal';
  const title = info.kind === 'episode'
    ? `${info.seriesName} ${info.episodeLabel || ''}`
    : (info.kind === 'audio'
        ? `${info.title}${info.artist ? ' — ' + info.artist : ''}`
        : `${info.title}${info.year ? ' (' + info.year + ')' : ''}`);
  const subs = (info.subtitles || []).filter(s => s.webPlayable);
  const audioTracks = Array.isArray(info.audioTracks) ? info.audioTracks : [];
  const langName = (lang) => ({
    chi: '中文', zho: '中文', zh: '中文', chs: '简体中文', cht: '繁体中文',
    eng: '英语', en: '英语', jpn: '日语', ja: '日语', kor: '韩语', ko: '韩语',
    fre: '法语', fra: '法语', fr: '法语', ger: '德语', deu: '德语', de: '德语',
    spa: '西班牙语', es: '西班牙语', rus: '俄语', ru: '俄语', ita: '意大利语',
    it: '意大利语', por: '葡萄牙语', pt: '葡萄牙语', tha: '泰语', vie: '越南语'
  }[String(lang || '').toLowerCase()] || '');
  const audioTrackLabel = (t) => {
    if(!t) return '';
    const lang = langName(t.language) || t.title || `音轨 ${t.streamIndex + 1}`;
    const parts = [lang];
    if(t.title && lang !== t.title) parts.push(t.title);
    if(t.codec) parts.push(String(t.codec).toUpperCase());
    if(t.channels >= 6) parts.push('5.1');
    else if(t.channels === 2) parts.push('立体声');
    else if(t.channels === 1) parts.push('单声道');
    return parts.join(' · ');
  };
  overlay.innerHTML = '<div class="modal-box wide vplayer-box">' +
    '<button id="vClose" class="vplayer-close" type="button" title="关闭 (Esc)">✕</button>' +
    '<div class="vplayer-head"><h3>' + esc(title) + '</h3></div>' +
    '<div class="vplayer-stage" id="vStage">' +
      '<video id="vPlayer" autoplay playsinline preload="metadata"></video>' +
      '<div class="vnext-card" id="vNextCard" hidden>' +
        '<strong id="vNextTitle">下一集</strong>' +
        '<div class="vnext-actions">' +
          '<button id="vNextPlay" type="button" class="primary">立即播放</button>' +
          '<button id="vNextCancel" type="button">取消</button>' +
        '</div>' +
      '</div>' +
      '<div class="vcontrols" id="vControls">' +
        '<div id="vHint"></div>' +
        '<div class="vseek">' +
          '<span id="vCur">0:00</span>' +
          '<div class="vseek-track" id="vSeekTrack">' +
            '<i class="vseek-buf" id="vSeekBuf"></i>' +
            '<i class="vseek-fill" id="vSeekFill"></i>' +
          '</div>' +
          '<span id="vDur">--:--</span>' +
        '</div>' +
        '<div class="vplayer-bar">' +
          '<button id="vPlayPause" type="button" title="播放/暂停（空格）">⏸</button>' +
          '<button id="vBack10" type="button" title="后退 10 秒（←）">−10s</button>' +
          '<button id="vFwd10" type="button" title="前进 10 秒（→）">+10s</button>' +
          '<button id="vMute" type="button" title="静音（M）">🔊</button>' +
          '<input id="vVol" type="range" min="0" max="1" step="0.05" value="1" title="音量">' +
          '<label>倍速<select id="vRate">' +
            ['0.75', '1', '1.25', '1.5', '2'].map(r =>
              `<option value="${r}"${r === '1' ? ' selected' : ''}>${r}×</option>`).join('') +
          '</select></label>' +
          (audioTracks.length > 1
            ? '<label>音轨<select id="vAudio">' +
              '<option value="-1">自动</option>' +
              audioTracks.map(t =>
                `<option value="${t.streamIndex}">${esc(audioTrackLabel(t))}</option>`).join('') +
              '</select></label>'
            : '') +
          (subs.length
            ? '<label>字幕<select id="vSubs"><option value="-1">关闭</option>' +
              subs.map((s, i) => `<option value="${i}">${esc(s.name)}</option>`).join('') +
              '</select></label>'
            : '') +
          '<label>画质<select id="vQuality">' +
            (audioFix ? '<option value="copy">原画（修复音轨）</option>' : '') +
            '<option value="0" selected>原画（直连）</option>' +
            '<option value="1080">1080p（转码）</option>' +
            '<option value="720">720p（转码）</option>' +
            '<option value="480">480p（转码，最省）</option>' +
          '</select></label>' +
          '<label class="vautonext"><input id="vAutoNext" type="checkbox"' +
            (state.autoNext === false ? '' : ' checked') + '> 连播</label>' +
          '<button id="vNext" type="button">下一集</button>' +
          '<span class="vbar-spacer"></span>' +
          '<button id="vPageFull" type="button" title="网页全屏：铺满网页区域">▤</button>' +
          '<button id="vPip" type="button" title="画中画">◫</button>' +
          '<button id="vFull" type="button" title="全屏（F）">⛶</button>' +
          '<span id="vHintT"></span>' +
        '</div>' +
      '</div>' +
    '</div>' +
  '</div>';
  document.body.appendChild(overlay);
  overlay.style.display = 'flex';

  const player = overlay.querySelector('#vPlayer');
  const hint = overlay.querySelector('#vHint');
  const hintT = overlay.querySelector('#vHintT');
  const quality = overlay.querySelector('#vQuality');
  const playPause = overlay.querySelector('#vPlayPause');
  const muteBtn = overlay.querySelector('#vMute');
  const rate = overlay.querySelector('#vRate');
  const subsSel = overlay.querySelector('#vSubs');
  const audioSelEl = overlay.querySelector('#vAudio');
  const nextCard = overlay.querySelector('#vNextCard');
  const nextTitle = overlay.querySelector('#vNextTitle');
  const autoNext = overlay.querySelector('#vAutoNext');
  const nextBtn = overlay.querySelector('#vNext');
  const seekTrack = overlay.querySelector('#vSeekTrack');
  const seekFill = overlay.querySelector('#vSeekFill');
  const seekBuf = overlay.querySelector('#vSeekBuf');
  const curLabel = overlay.querySelector('#vCur');
  const durLabel = overlay.querySelector('#vDur');
  const vol = overlay.querySelector('#vVol');
  if(audioFix && hintT)
    hintT.textContent = `原音轨（${info.audioCodec || '高规格编码'}）浏览器不支持；` +
      '当前为原画直连，若无声请切换「原画（修复音轨）」';

  /* ---- 播放源与进度：直连/转码统一成普通视频的进度体验 ---- */
  let mode = quality.value === '0' ? 'direct'
    : (quality.value === 'copy' ? 'copy' : 'transcode');
  let audioSel = -1;        // -1 = 自动（默认音轨）；否则容器音轨流序号
  let streamOffset = 0;     // 转码流起始秒数（绝对时间 = streamOffset + currentTime）
  let pendingSeek = 0;      // 直连模式加载完成后要跳转到的秒数
  let dragRatio = -1;       // 拖动进度条时的预览比例

  const totalDur = () => {
    const d = Number(info.durationSec) || 0;
    if(d > 0) return d;
    return isFinite(player.duration) && player.duration > 0 ? player.duration : 0;
  };
  const curPos = () => (mode === 'direct' ? 0 : streamOffset) + (player.currentTime || 0);
  const fmtClock = (s) => {
    s = Math.max(0, Math.floor(s || 0));
    const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), sec = s % 60;
    return h > 0
      ? `${h}:${String(m).padStart(2, '0')}:${String(sec).padStart(2, '0')}`
      : `${m}:${String(sec).padStart(2, '0')}`;
  };
  const applySubs = () => {
    if(!subsSel) return;
    const idx = Number(subsSel.value);
    const list = player.textTracks || [];
    for(let i = 0; i < list.length; ++i)
      list[i].mode = (i === idx ? 'showing' : 'disabled');
  };
  /* 字幕轨按当前播放偏移动态重建：转码/续播流从 0 计时，cue 需要平移对齐 */
  const buildTracks = (offsetSec) => {
    player.querySelectorAll('track').forEach(t => t.remove());
    if(!subs.length) return;
    const off = Math.max(0, Math.floor(offsetSec || 0));
    subs.forEach(s => {
      const el = document.createElement('track');
      el.kind = 'subtitles';
      el.label = s.name;
      el.srclang = s.lang || 'zh';
      el.src = `${s.url}&offset=${off}` +
        `&ticket=${encodeURIComponent(state.ticket || '')}`;
      el.addEventListener('load', () => applySubs());
      player.appendChild(el);
    });
    setTimeout(applySubs, 100);
  };
  const updateSeek = () => {
    const dur = totalDur();
    const pos = dragRatio >= 0 ? dragRatio * dur : curPos();
    seekFill.style.width = (dur > 0 ? Math.min(100, pos / dur * 100) : 0) + '%';
    curLabel.textContent = fmtClock(dragRatio >= 0 ? pos : curPos());
    durLabel.textContent = dur > 0 ? fmtClock(dur) : '--:--';
    if(mode === 'direct' && player.buffered && player.buffered.length > 0 && dur > 0) {
      seekBuf.style.width = Math.min(
        100, player.buffered.end(player.buffered.length - 1) / dur * 100) + '%';
    } else {
      seekBuf.style.width = '0%';
    }
  };
  const setSource = (val, start, autoplay) => {
    const s = Math.max(0, Math.floor(start || 0));
    // 浏览器直连只能播默认音轨：选了指定音轨时改走「视频直通+音频转 AAC」
    let v = val;
    if(v === '0' && audioSel >= 0) v = 'copy';
    mode = v === '0' ? 'direct' : (v === 'copy' ? 'copy' : 'transcode');
    streamOffset = mode === 'direct' ? 0 : s;
    pendingSeek = mode === 'direct' ? s : 0;
    player.controls = false;      // 统一使用自定义控制条（自动隐藏/画中画/全屏）
    const audioQ = audioSel >= 0 ? `&audioStream=${audioSel}` : '';
    if(mode === 'direct')
      player.src = directSrc;
    else if(mode === 'copy')
      player.src = `/api/videos/transcode?kind=${qs(info.kind)}&id=${info.id}` +
        `&video=copy${audioQ}&start=${s}${tKey}`;
    else
      player.src = `/api/videos/transcode?kind=${qs(info.kind)}&id=${info.id}` +
        `&maxHeight=${val}${audioQ}&start=${s}${tKey}`;
    buildTracks(mode === 'direct' ? 0 : s);
    updateSeek();
    if(autoplay) player.play().catch(() => {});
  };
  const seekTo = (t) => {
    const dur = totalDur();
    if(dur > 0) t = Math.min(Math.max(0, t), Math.max(0, dur - 0.5));
    if(mode === 'direct') {
      try { player.currentTime = t; } catch (e) { /* 忽略 */ }
      updateSeek();
      return;
    }
    const wasPlaying = !player.paused;
    setSource(quality.value, t, wasPlaying);
  };

  const report = async (force) => {
    const position = Math.floor(curPos() * 1000);
    const dur = totalDur();
    const duration = Math.floor((dur > 0 ? dur : info.durationMs / 1000 || 0) * 1000);
    const watched = player.ended;
    try {
      await api('/api/videos/progress', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: info.id, kind: info.kind, positionMs: position,
                               durationMs: duration, watched }) });
    } catch (e) { /* 忽略 */ }
  };
  const stopTimer = () => {
    if(videoTimer) { clearInterval(videoTimer); videoTimer = null; }
  };
  const close = () => {
    stopTimer();
    report(false);
    closeVideoPlayer();
  };
  const togglePlay = () => {
    if(player.paused) player.play().catch(() => {});
    else player.pause();
  };
  const toggleMute = () => {
    player.muted = !player.muted;
    muteBtn.textContent = player.muted ? '🔇' : '🔊';
  };
  const toggleFull = () => {
    const stage = overlay.querySelector('#vStage');
    if(document.fullscreenElement) document.exitFullscreen().catch(() => {});
    else if(stage && stage.requestFullscreen) stage.requestFullscreen().catch(() => {});
  };
  const playNext = () => {
    if(!info.nextEpisodeId) return;
    stopTimer();
    report(true);
    closeVideoPlayer();
    setTimeout(() => openVideoPlayer(info.nextEpisodeId), 50);
  };
  const showNext = (auto) => {
    if(!info.nextEpisodeId)
      return;
    nextCard.hidden = false;
    const label = info.nextEpisodeLabel || '';
    nextTitle.textContent = `下一集 ${label}`;
    if(auto && state.autoNext !== false) {
      let left = 5;
      nextTitle.textContent = `下一集 ${label}（${left}s 后自动播放）`;
      videoTimer = setInterval(() => {
        left--;
        if(left <= 0) { stopTimer(); playNext(); return; }
        nextTitle.textContent = `下一集 ${label}（${left}s 后自动播放）`;
      }, 1000);
    }
  };

  playPause.onclick = togglePlay;
  overlay.querySelector('#vBack10').onclick = () => seekTo(curPos() - 10);
  overlay.querySelector('#vFwd10').onclick = () => seekTo(curPos() + 10);
  muteBtn.onclick = toggleMute;
  overlay.querySelector('#vPip').onclick = () => {
    if(document.pictureInPictureEnabled && player.requestPictureInPicture)
      player.requestPictureInPicture().catch(() => notify('当前浏览器不支持画中画'));
    else
      notify('当前浏览器不支持画中画');
  };
  overlay.querySelector('#vFull').onclick = toggleFull;
  /* 网页全屏：视频区铺满网页可视区（不调系统全屏），Esc 退出 */
  const setPageFull = (on) => {
    const box = overlay.querySelector('.vplayer-box');
    if(!box) return;
    overlay.classList.toggle('vpage-full', on);
    const btn = overlay.querySelector('#vPageFull');
    if(btn) btn.textContent = on ? '✕ 网页全屏' : '▤';
    updateSeek();
    showControls();
  };
  overlay.querySelector('#vPageFull').onclick = () => {
    setPageFull(!overlay.classList.contains('vpage-full'));
  };
  rate.onchange = () => { player.playbackRate = Number(rate.value) || 1; };
  if(vol) {
    vol.oninput = () => {
      player.volume = Number(vol.value);
      if(player.volume > 0 && player.muted) player.muted = false;
    };
    player.onvolumechange = () => {
      vol.value = String(player.muted ? 0 : player.volume);
      muteBtn.textContent = player.muted || player.volume === 0 ? '🔇' : '🔊';
    };
  }
  if(subsSel) subsSel.onchange = applySubs;

  /* 控制条：仿原生——播放时鼠标静止自动隐藏，移动/暂停时显示 */
  const controlsEl = overlay.querySelector('#vControls');
  const stageEl = overlay.querySelector('#vStage');
  let hideTimer = 0;
  const showControls = () => {
    if(!controlsEl) return;
    controlsEl.classList.remove('vhidden');
    if(hideTimer) { clearTimeout(hideTimer); hideTimer = 0; }
    if(!player.paused)
      hideTimer = setTimeout(() => controlsEl.classList.add('vhidden'), 2600);
  };
  if(stageEl) {
    stageEl.addEventListener('pointermove', showControls);
    stageEl.addEventListener('pointerdown', showControls);
    stageEl.addEventListener('mouseleave', () => {
      if(controlsEl && !player.paused) controlsEl.classList.add('vhidden');
    });
    // 单击视频：播放/暂停；双击：全屏（延迟判定避免双击被单击吃掉）
    let clickTimer = 0;
    stageEl.addEventListener('click', (e) => {
      if(e.target.closest('.vcontrols') || e.target.closest('#vNextCard')) return;
      if(clickTimer) return;
      clickTimer = setTimeout(() => { clickTimer = 0; togglePlay(); }, 220);
    });
    stageEl.addEventListener('dblclick', (e) => {
      if(e.target.closest('.vcontrols') || e.target.closest('#vNextCard')) return;
      if(clickTimer) { clearTimeout(clickTimer); clickTimer = 0; }
      toggleFull();
    });
  }
  player.addEventListener('play', () => {
    showControls();
  });
  player.addEventListener('pause', () => {
    if(hideTimer) { clearTimeout(hideTimer); hideTimer = 0; }
    if(controlsEl) controlsEl.classList.remove('vhidden');
  });
  if(audioSelEl) audioSelEl.onchange = () => {
    audioSel = Number(audioSelEl.value);
    const wasPlaying = !player.paused;
    setSource(quality.value, curPos(), wasPlaying);
    if(hintT) hintT.textContent = audioSel >= 0
      ? `已选音轨：${audioTrackLabel(audioTracks.find(t => t.streamIndex === audioSel))}` +
        '（画面直通，音频转 AAC）'
      : '';
  };

  /* 进度条：按下/拖动只做预览，松开才跳转（转码模式跳转会重启流） */
  let seeking = false;
  const seekFromEvent = (e, commit) => {
    const rect = seekTrack.getBoundingClientRect();
    if(rect.width <= 0) return;
    const ratio = Math.min(1, Math.max(0, (e.clientX - rect.left) / rect.width));
    dragRatio = ratio;
    updateSeek();
    if(commit) {
      const dur = totalDur();
      dragRatio = -1;
      if(dur > 0) seekTo(ratio * dur);
      updateSeek();
    }
  };
  seekTrack.addEventListener('pointerdown', (e) => {
    seeking = true;
    try { seekTrack.setPointerCapture(e.pointerId); } catch (err) { /* 忽略 */ }
    seekFromEvent(e, false);
  });
  seekTrack.addEventListener('pointermove', (e) => { if(seeking) seekFromEvent(e, false); });
  seekTrack.addEventListener('pointerup', (e) => {
    if(!seeking) return;
    seeking = false;
    seekFromEvent(e, true);
  });
  seekTrack.addEventListener('pointercancel', () => {
    seeking = false;
    dragRatio = -1;
    updateSeek();
  });

  overlay.querySelector('#vNextPlay').onclick = playNext;
  overlay.querySelector('#vNextCancel').onclick = () => { stopTimer(); nextCard.hidden = true; };
  overlay.querySelector('#vClose').onclick = close;

  quality.onchange = () => {
    const wasPlaying = !player.paused;
    setSource(quality.value, curPos(), wasPlaying);
    if(hintT) hintT.textContent = quality.value === 'copy'
      ? '仅转音频（原音轨浏览器不支持），画面不转码、质量无损'
      : quality.value === '0'
        ? (audioFix ? '该片源音轨浏览器不支持，此档位没有声音；可切换「原画（修复音轨）」' : '')
        : '转码需要 CPU；本机慢时请选更低画质';
  };
  player.onerror = () => {
    if(!hintT) return;
    if(quality.value === 'copy')
      hintT.textContent = '音频修复转码不可用（机器未启用 ffmpeg 或并发已满），可换转码档位';
    else if(quality.value === '0')
      hintT.textContent = '当前编码浏览器不支持，试试上面的「修复音轨」或「转码」档位';
  };
  player.onplay = () => { playPause.textContent = '⏸'; };
  player.onpause = () => { playPause.textContent = '▶'; };
  let lastReport = 0;
  player.ontimeupdate = () => {
    updateSeek();
    const now = Date.now();
    if(now - lastReport > 10000) { lastReport = now; report(false); }
  };
  player.onloadedmetadata = () => {
    if(pendingSeek > 0 && mode === 'direct') {
      try { player.currentTime = pendingSeek; } catch (e) { /* 忽略 */ }
      pendingSeek = 0;
    }
    applySubs();
    updateSeek();
  };
  player.onprogress = updateSeek;
  player.ondurationchange = updateSeek;
  player.onended = () => { report(true); showNext(true); };
  if(autoNext) autoNext.onchange = () => { state.autoNext = autoNext.checked; };
  if(nextBtn) {
    if(!info.nextEpisodeId) {
      nextBtn.disabled = true;
      nextBtn.title = '已是最后一集（或不是剧集）';
    } else {
      nextBtn.onclick = playNext;
    }
  }

  const resumeSec = (info.positionMs > 5000 && !info.watched) ? info.positionMs / 1000 : 0;
  setSource(quality.value, resumeSec, true);
  if(resumeSec > 0) {
    hint.innerHTML = '已从上次位置继续 · <button id="vRestart" type="button">从头播放</button>';
    const restart = hint.querySelector('#vRestart');
    if(restart) restart.onclick = () => { setSource(quality.value, 0, true); hint.textContent = ''; };
  }
  const onKey = (e) => {
    if(!document.getElementById('videoPlayer')) return;
    const tag = (e.target && e.target.tagName || '').toLowerCase();
    if(tag === 'input' || tag === 'select' || tag === 'textarea') return;
    if(e.code === 'Space') { e.preventDefault(); togglePlay(); }
    else if(e.key === 'ArrowLeft') { e.preventDefault(); seekTo(curPos() - 10); }
    else if(e.key === 'ArrowRight') { e.preventDefault(); seekTo(curPos() + 10); }
    else if(e.key === 'f' || e.key === 'F') { e.preventDefault(); toggleFull(); }
    else if(e.key === 'm' || e.key === 'M') { e.preventDefault(); toggleMute(); }
    else if((e.key === 'n' || e.key === 'N') && info.nextEpisodeId) { e.preventDefault(); playNext(); }
    else if(e.key === 'Escape') {
      e.preventDefault();
      if(overlay.classList.contains('vpage-full')) {
        setPageFull(false);
      } else {
        close();
      }
    }
  };
  document.addEventListener('keydown', onKey);
  videoKeyHandler = onKey;
}

function closeVideoPlayer() {
  const overlay = document.getElementById('videoPlayer');
  if(videoKeyHandler) {
    document.removeEventListener('keydown', videoKeyHandler);
    videoKeyHandler = null;
  }
  if(videoTimer) { clearInterval(videoTimer); videoTimer = null; }
  if(overlay) {
    const player = overlay.querySelector('video');
    if(player) { try { player.pause(); } catch (e) { /* 忽略 */ } }
    overlay.remove();
  }
}



/*==================== 音乐库 ====================*/

const musicState = { by: 'path', key: '', name: '', q: '', path: '', lay: 'layers' };  // 默认按路径（文件夹式浏览）；name = 分组显示名（key 可能是未分类占位符）；lay=layers|single
musicState.lay = layPref('linas_music_lay', 'layers') === 'single' ? 'single' : 'layers';
let musicRenderSeq = 0;   // 渲染代数：慢请求返回时若已有更新的渲染，丢弃旧结果（防止旧视图覆盖新视图）

/*==================== 全局音频播放器（独立于视频弹框） ====================*/

const AP = {
  el: null,
  queue: [],          // 播放队列（当前列表）
  index: -1,
  item: null,         // 当前曲目（列表接口返回的对象）
  itemId: 0,
  pendingSeek: 0,     // 恢复上次收听位置（秒）
  lastReport: 0
};

function apEnsure() {
  if(AP.el) return AP.el;
  AP.el = new Audio();
  AP.el.preload = 'auto';
  AP.el.addEventListener('timeupdate', () => {
    adUpdateLyrics();
    const now = Date.now();
    if(now - AP.lastReport > 10000) {
      AP.lastReport = now;
      apReport(false);
    }
  });
  AP.el.addEventListener('play', () => { apUpdateBar(); apRefreshRows(); });
  AP.el.addEventListener('pause', () => { apUpdateBar(); apRefreshRows(); });
  AP.el.addEventListener('ended', () => { apReport(true); apNext(true); });
  AP.el.addEventListener('error', () => {
    apUpdateBar();
    notify('音频播放失败（文件不可用或浏览器不支持该格式）');
  });
  AP.el.addEventListener('loadedmetadata', () => {
    if(AP.pendingSeek > 0) {
      try { AP.el.currentTime = AP.pendingSeek; } catch (e) { /* 忽略 */ }
      AP.pendingSeek = 0;
    }
    apUpdateBar();
  });
  return AP.el;
}

async function apTicket() {
  if(!state.ticket) {
    try { await refreshTicket(); } catch (e) { /* 忽略 */ }
  }
  return state.ticket || '';
}

async function apPlay(item, queue, index) {
  if(!item) return;
  const el = apEnsure();
  if(queue) {
    AP.queue = queue;
    AP.index = index >= 0 ? index : 0;
  }
  AP.item = item;
  AP.itemId = item.id;
  AP.pendingSeek = Number(item.positionMs) > 3000 ? Number(item.positionMs) / 1000 : 0;
  const tk = await apTicket();
  el.src = `/api/videos/stream?kind=audio&id=${item.id}` +
    `&ticket=${encodeURIComponent(tk)}`;
  el.play().catch(() => notify('播放失败'));
  apUpdateBar();
  apRefreshRows();
}

function apToggle() {
  if(!AP.item) return;
  const el = apEnsure();
  if(el.paused) el.play().catch(() => {});
  else el.pause();
}

function apStop() {
  if(AP.el) {
    try { AP.el.pause(); } catch (e) { /* 忽略 */ }
  }
  AP.item = null;
  AP.itemId = 0;
  apUpdateBar();
  apRefreshRows();
}

function apNext(auto) {
  if(!AP.queue.length) { apStop(); return; }
  let i = AP.index + 1;
  if(i >= AP.queue.length) {
    if(auto) { apStop(); return; }
    i = 0;
  }
  apPlay(AP.queue[i], AP.queue, i);
}

function apPrev() {
  if(!AP.queue.length) return;
  let i = AP.index - 1;
  if(i < 0) i = AP.queue.length - 1;
  apPlay(AP.queue[i], AP.queue, i);
}

function apReport(watched) {
  if(!AP.itemId) return;
  const el = AP.el;
  const position = Math.floor((el && el.currentTime || 0) * 1000);
  const duration = Math.floor((el && el.duration || 0) * 1000);
  api('/api/videos/progress', {
    method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ id: AP.itemId, kind: 'audio', positionMs: position,
                           durationMs: duration, watched: !!watched })
  }).catch(() => { /* 忽略 */ });
}

function apUpdateBar() {
  const bar = document.getElementById('apBar');
  if(!bar) return;
  if(!AP.item) {
    bar.hidden = true;
    return;
  }
  bar.hidden = false;
  const title = document.getElementById('apTitle');
  const artist = document.getElementById('apArtist');
  const toggle = document.getElementById('apToggle');
  if(title) title.textContent = AP.item.title || ('曲目 ' + AP.item.id);
  if(artist) artist.textContent = AP.item.artist || '';
  if(toggle) toggle.textContent = AP.el && !AP.el.paused ? '⏸' : '▶';
  bar.classList.toggle('playing', !!(AP.el && !AP.el.paused));
}

function apRefreshRows() {
  document.querySelectorAll('.vrow[data-vid]').forEach(el => {
    el.classList.toggle('playing',
      !!AP.itemId && Number(el.dataset.vid) === AP.itemId
        && !!(AP.el && !AP.el.paused));
  });
}

/*==================== 音频详情弹框（介绍 / 歌词） ====================*/

let adState = { info: null, tab: 'intro', box: null };

function parseLrc(text) {
  const out = [];
  if(!text) return out;
  for(const raw of String(text).split(/\r?\n/)) {
    const tags = raw.match(/\[(\d{1,2}):(\d{1,2})(?:[.:](\d{1,3}))?\]/g);
    if(!tags) continue;
    const content = raw.replace(/(\[[^\]]*\])+/g, '').trim();
    if(!content) continue;
    for(const tag of tags) {
      const m = /\[(\d{1,2}):(\d{1,2})(?:[.:](\d{1,3}))?\]/.exec(tag);
      if(!m) continue;
      const t = Number(m[1]) * 60 + Number(m[2])
        + (m[3] ? Number('0.' + m[3].slice(0, 3)) : 0);
      out.push({ t, text: content });
    }
  }
  out.sort((a, b) => a.t - b.t);
  return out;
}

function adUpdateLyrics() {
  const box = document.getElementById('adLyrics');
  if(!box || !AP.el) return;
  if(Number(box.dataset.aid) !== AP.itemId) return;
  const t = AP.el.currentTime || 0;
  const lines = box.querySelectorAll('.lyr-line');
  if(!lines.length) return;
  let active = -1;
  for(let i = 0; i < lines.length; ++i) {
    if(Number(lines[i].dataset.lt) <= t) active = i;
    else break;
  }
  lines.forEach((el, i) => el.classList.toggle('active', i === active));
  const el = lines[active];
  if(el) {
    const boxRect = box.getBoundingClientRect();
    const elRect = el.getBoundingClientRect();
    if(elRect.top < boxRect.top + 24 || elRect.bottom > boxRect.bottom - 24)
      box.scrollTop += (elRect.top - boxRect.top) - boxRect.height / 2 + elRect.height / 2;
  }
}

function adShowLyrics(body, info, data) {
  const wrap = body.querySelector('#adLyrics');
  if(!wrap) return;
  wrap.dataset.aid = String(info.id);
  const srcLabel = { netease: '来源：网易云', file: '来源：同名 .lrc 文件',
                     manual: '来源：手动导入' }[data.source] || '';
  const srcEl = body.querySelector('#adLyrSrc');
  if(srcEl) srcEl.textContent = srcLabel;
  const lines = parseLrc(data.lyrics);
  if(!lines.length) {
    wrap.innerHTML = '<p class="muted">暂无歌词。点击下方「刮削歌词」从网易云音乐获取。</p>';
    return;
  }
  wrap.innerHTML = lines.map(l =>
    `<div class="lyr-line" data-lt="${l.t}">${esc(l.text)}</div>`).join('');
  wrap.querySelectorAll('.lyr-line').forEach(el => el.onclick = () => {
    const t = Number(el.dataset.lt) || 0;
    if(AP.itemId !== info.id) {
      apPlay(info, adState.queue || [info], adState.index || 0).then(() => {
        try { AP.el.currentTime = t; } catch (e) { /* 忽略 */ }
      });
    } else if(AP.el) {
      try { AP.el.currentTime = t; } catch (e) { /* 忽略 */ }
      if(AP.el.paused) AP.el.play().catch(() => {});
    }
  });
  adUpdateLyrics();
}

async function adRenderLyrics(body, info) {
  body.innerHTML = '<div class="ad-lyr-wrap">' +
    '<div id="adLyrics" class="ad-lyrics"><p class="muted">加载中…</p></div>' +
    '<div class="ad-lyr-actions">' +
      '<button id="adScrape" type="button">刮削歌词</button>' +
      '<span id="adLyrSrc" class="muted"></span>' +
    '</div></div>';
  let data = { lyrics: '', source: '' };
  try { data = await (await api('/api/videos/lyrics?id=' + info.id)).json(); }
  catch (e) { /* 保持空 */ }
  adShowLyrics(body, info, data);
  const scrape = body.querySelector('#adScrape');
  if(scrape) scrape.onclick = async () => {
    scrape.disabled = true;
    scrape.textContent = '刮削中…';
    try {
      const r = await api('/api/videos/lyrics/scrape', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: info.id })
      });
      const d = await r.json();
      adShowLyrics(body, info, { lyrics: d.lyrics || '', source: d.source || '' });
      notify('歌词已刮削' + (d.matched
        ? `：${d.matched.title}${d.matched.artist ? ' — ' + d.matched.artist : ''}`
        : ''));
    } catch (e) {
      notify('刮削失败：' + e);
    }
    scrape.disabled = false;
    scrape.textContent = '重新刮削';
  };
}

function adRenderIntro(body, info) {
  const cover = info.hasPoster
    ? `/api/videos/poster?kind=audio&id=${info.id}` +
      `&ticket=${encodeURIComponent(state.ticket || '')}`
    : '';
  body.innerHTML = '<div class="ad-intro">' +
    '<div class="ad-cover">' +
      (cover ? `<img src="${cover}" alt="">` : '<div class="noimg">♪</div>') +
    '</div>' +
    '<div class="ad-info">' +
      `<h2>${esc(info.title || ('曲目 ' + info.id))}</h2>` +
      `<div class="ad-artist">${esc(info.artist || '未知歌手')}</div>` +
      (info.album ? `<div class="muted">专辑：${esc(info.album)}</div>` : '') +
      (info.trackNo ? `<div class="muted">曲目：${info.trackNo}</div>` : '') +
      (info.durationMs ? `<div class="muted">时长：${humanDuration(info.durationMs)}</div>` : '') +
      (info.size ? `<div class="muted">大小：${humanSize(info.size)}</div>` : '') +
      `<div class="muted ad-path" title="${esc(info.path || '')}">${esc(info.path || '')}</div>` +
      '<div class="ad-actions">' +
        '<button id="adPlay" class="primary" type="button">▶ 播放</button>' +
        '<button id="adPrev" type="button">上一首</button>' +
        '<button id="adNext" type="button">下一首</button>' +
      '</div>' +
    '</div></div>';
  const playBtn = body.querySelector('#adPlay');
  if(playBtn) playBtn.onclick = () => {
    if(AP.itemId === info.id) {
      apToggle();
    } else {
      apPlay(info, adState.queue || [info], 0);
    }
  };
  const prevBtn = body.querySelector('#adPrev');
  if(prevBtn) prevBtn.onclick = () => apPrev();
  const nextBtn = body.querySelector('#adNext');
  if(nextBtn) nextBtn.onclick = () => apNext(false);
}

async function openAudioDetail(id, queue, index) {
  const old = document.getElementById('audioDetail');
  if(old) old.remove();
  let info;
  try {
    info = await (await api('/api/videos/item?kind=audio&id=' + id)).json();
  } catch (e) {
    notify('读取失败：' + e);
    return;
  }
  adState = { info, tab: 'intro', box: null,
              queue: Array.isArray(queue) ? queue : null, index: index || 0 };
  const overlay = document.createElement('div');
  overlay.id = 'audioDetail';
  overlay.className = 'modal';
  overlay.innerHTML = '<div class="modal-box wide adetail-box">' +
    '<div class="adetail-head">' +
      '<h3>' + esc(info.title || ('曲目 ' + info.id)) + '</h3>' +
      '<div class="adetail-tabs">' +
        '<button class="adtab active" data-adt="intro" type="button">介绍</button>' +
        '<button class="adtab" data-adt="lyrics" type="button">歌词</button>' +
      '</div>' +
      '<button id="adClose" type="button" title="关闭">✕</button>' +
    '</div>' +
    '<div class="adetail-body" id="adBody"></div>' +
  '</div>';
  document.body.appendChild(overlay);
  overlay.style.display = 'flex';
  adState.box = overlay;
  const body = overlay.querySelector('#adBody');
  const renderTab = () => {
    overlay.querySelectorAll('[data-adt]').forEach(b =>
      b.classList.toggle('active', b.dataset.adt === adState.tab));
    if(adState.tab === 'lyrics') adRenderLyrics(body, info);
    else adRenderIntro(body, info);
  };
  overlay.querySelectorAll('[data-adt]').forEach(b => b.onclick = () => {
    adState.tab = b.dataset.adt;
    renderTab();
  });
  overlay.querySelector('#adClose').onclick = () => overlay.remove();
  overlay.onclick = (e) => { if(e.target === overlay) overlay.remove(); };
  renderTab();
}

async function renderMusic(panel) {
  if (window.__spCleanup) { try { window.__spCleanup(); } catch (e) { /* 忽略 */ } window.__spCleanup = null; }
  const seq = ++musicRenderSeq;
  // 曲目列表标题：分组名（专辑/歌手）或路径节点名
  const trackTitle = musicState.key ? (musicState.name || musicState.key)
    : (musicState.by === 'path' && musicState.path
        ? (String(musicState.path).split('/').filter(Boolean).pop() || musicState.path) : '');

  let html = '<div class="toolbar">' +
    '<button id="mRescan" title="重新扫描影视/音乐库">重新扫描</button>' +
    '<label class="albumsel">分组：<select id="mBy">' +
      ['path:按路径', 'album:按专辑', 'artist:按歌手'].map(o => {
        const [v, t] = o.split(':');
        return `<option value="${v}"${v === musicState.by ? ' selected' : ''}>${t}</option>`;
      }).join('') +
    '</select></label>' +
    '<button id="mLay" class="lay-btn" type="button" title="切换 单页（分组平铺）/ 分层（逐层进入）">' +
      (musicState.lay === 'single' ? '分层' : '单页') + '</button>' +
    '<input id="mSearch" placeholder="搜索歌名/歌手/专辑" value="' + (musicState.q || '') + '">' +
    (musicState.key || musicState.path ? '<button id="mBack">返回' + (musicState.key ? '列表' : '路径') + '</button>' : '') +
    '<div id="apBar" class="apbar" hidden>' +
      '<button id="apToggle" class="apbtn" type="button" title="播放/暂停">▶</button>' +
      '<button id="apMeta" class="apmeta" type="button" title="打开播放详情">' +
        '<span id="apTitle"></span><small id="apArtist"></small>' +
      '</button>' +
    '</div>' +
    '</div>';

  // 单页分组模式：所有分组平铺在一页（可折叠 + 视口懒加载）；搜索时显示结果列表
  if (musicState.lay === 'single') {
    if (musicState.q) return renderMusicSearchSingle(panel, html);
    return renderMusicSingle(panel, html);
  }

  // 曲目列表：点开专辑/歌手分组，或点开一个路径节点
  if (musicState.key || (musicState.by === 'path' && musicState.path)) {
    const q = new URLSearchParams({ kind: 'audio', limit: '500' });
    if (musicState.key) {
      if (musicState.by === 'artist') q.set('artist', musicState.key);
      else q.set('album', musicState.key);
    }
    if (musicState.path) q.set('root', musicState.path);
    panel.innerHTML = html + '<div id="mBody">' + loadingSkeleton('music') + '</div>';
    bindMusicToolbar(panel);
    const body = panel.querySelector('#mBody');
    let data = { items: [] };
    try { data = await (await api('/api/videos?' + q.toString())).json(); }
    catch (e) {
      if (seq === musicRenderSeq) body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
      return;
    }
    if (seq !== musicRenderSeq) return;   // 已有更新的渲染，丢弃旧结果
    const items = data.items || [];
    if (!items.length) {
      body.innerHTML = '<p class="muted">' +
        (musicState.key ? '没有曲目' : '该路径下没有曲目') + '</p>';
      return;
    }
    let list = '<h3>' + esc(trackTitle) +
      `<small class="muted">（${items.length} 首）</small></h3><div class="vlist">`;
    for (const t of items) {
      list += `<div class="vrow" data-vid="${t.id}">` +
        `<span class="v-idx"><button class="aprow-btn" data-ap-play="${t.id}"` +
        ` type="button" title="播放">▶</button>` +
        `${t.trackNo ? String(t.trackNo).padStart(2, '0') : '—'}</span>` +
        `<span>${esc(t.title || t.path.split('/').pop())}` +
        `<br><small class="muted">${esc(t.artist || '')}${t.album ? ' · ' + esc(t.album) : ''}</small></span>` +
        `<span class="muted">${t.durationMs ? humanDuration(t.durationMs) : ''}</span>` +
        (t.watched ? '<span class="vbadge">已听</span>' : '<span></span>') + '</div>';
    }
    body.innerHTML = list + '</div>';
    body.querySelectorAll('[data-vid]').forEach(el => {
      const id = Number(el.dataset.vid);
      const idx = items.findIndex(x => x.id === id);
      el.onclick = () => openAudioDetail(id, items, idx);
      const pb = el.querySelector('[data-ap-play]');
      if(pb) pb.onclick = (e) => {
        e.stopPropagation();
        apPlay(items[idx], items, idx);
      };
    });
    return;
  }

  // 按路径：先列路径节点，点节点进入该路径的曲目列表
  if (musicState.by === 'path') {
    panel.innerHTML = html + '<div id="mBody">' + loadingSkeleton('music') + '</div>';
    bindMusicToolbar(panel);
    const body = panel.querySelector('#mBody');
    let paths = [];
    try { paths = await (await api('/api/videos/paths?kind=audio')).json(); }
    catch (e) {
      if (seq === musicRenderSeq) body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
      return;
    }
    if (seq !== musicRenderSeq) return;
    if (!paths.length) { body.innerHTML = '<p class="muted">暂无可见音乐路径</p>'; return; }
    body.innerHTML = '<div class="vgrid">' + paths.map(p => {
      const name = String(p.path || '').split('/').filter(Boolean).pop() || p.path;
      return `<figure class="vcard" data-mpath="${encodeURIComponent(p.path)}">` +
        '<div class="noimg">🎵</div><figcaption>' + esc(name) +
        `<br><small>${esc(p.path)}</small><br><small>${p.count || 0} 首</small>` +
        '</figcaption></figure>';
    }).join('') + '</div>';
    body.querySelectorAll('[data-mpath]').forEach(f => f.onclick = () => {
      // 点节点 = 进入该路径：直接列出曲目（文件夹式浏览），不再套一层专辑分组
      musicState.path = decodeURIComponent(f.dataset.mpath);
      musicState.key = '';
      musicState.name = '';
      renderMusic(panel);
    });
    return;
  }

  // 按专辑/歌手：分组卡片
  panel.innerHTML = html + '<div id="mBody">' + loadingSkeleton('music') + '</div>';
  bindMusicToolbar(panel);
  const body = panel.querySelector('#mBody');
  let groups = [];
  try { groups = await (await api('/api/videos/albums?by=' + musicState.by +
      (musicState.path ? '&root=' + encodeURIComponent(musicState.path) : ''))).json(); }
  catch (e) {
    if (seq === musicRenderSeq) body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
    return;
  }
  if (seq !== musicRenderSeq) return;
  if (!groups.length) {
    body.innerHTML = '<p class="muted">音乐库为空。' +
      (isAdmin() ? '请在「设置 → 音乐」中完善库路径并保存。'
                 : '请联系管理员在「设置 → 音乐」中配置库路径。') + '</p>';
    return;
  }
  let grid = '<div class="vgrid">';
  for (const g of groups) {
    const poster = g.coverId
      ? `/api/videos/poster?kind=audio&id=${g.coverId}&ticket=${encodeURIComponent(state.ticket || '')}` : '';
    grid += `<figure class="vcard" data-mkey="${encodeURIComponent(g.key)}">` +
      (poster ? `<img src="${poster}" loading="lazy" alt="">` : '<div class="noimg">♪</div>') +
      `<figcaption>${esc(g.name)}${musicState.by === 'album' && g.artist ? '<br><small>' + esc(g.artist) + '</small>' : ''}` +
      `<br><small>${g.trackCount} 首</small></figcaption></figure>`;
  }
  body.innerHTML = grid + '</div>';
  body.querySelectorAll('[data-mkey]').forEach(f => f.onclick = () => {
    musicState.key = decodeURIComponent(f.dataset.mkey);
    const g = groups.find(x => x.key === musicState.key);
    musicState.name = g ? (g.name || g.key) : musicState.key;
    renderMusic(panel);
  });
}

/** 音乐曲目行（单页分组与搜索结果复用） */
function musicRowHtml(t) {
  return `<div class="vrow" data-vid="${t.id}">` +
    `<span class="v-idx"><button class="aprow-btn" data-ap-play="${t.id}"` +
    ` type="button" title="播放">▶</button>` +
    `${t.trackNo ? String(t.trackNo).padStart(2, '0') : '—'}</span>` +
    `<span>${esc(t.title || (t.path || '').split('/').pop() || '')}` +
    `<br><small class="muted">${esc(t.artist || '')}${t.album ? ' · ' + esc(t.album) : ''}</small></span>` +
    `<span class="muted">${t.durationMs ? humanDuration(t.durationMs) : ''}</span>` +
    (t.watched ? '<span class="vbadge">已听</span>' : '<span></span>') + '</div>';
}
function bindMusicRows(root, items) {
  root.querySelectorAll('.vrow[data-vid]:not([data-bound])').forEach(el => {
    el.dataset.bound = '1';
    const id = Number(el.dataset.vid);
    const idx = items.findIndex(x => x.id === id);
    if (idx < 0) return;
    el.onclick = () => openAudioDetail(id, items, idx);
    const pb = el.querySelector('[data-ap-play]');
    if (pb) pb.onclick = (e) => {
      e.stopPropagation();
      apPlay(items[idx], items, idx);
    };
  });
}

/** 音乐单页分组：按路径/专辑/歌手分组平铺在一页，可折叠 + 视口懒加载 */
async function renderMusicSingle(panel, html) {
  const seq = ++musicRenderSeq;
  const by = musicState.by;
  panel.innerHTML = html + '<div id="spWrap">' + loadingSkeleton('music') + '</div>';
  bindMusicToolbar(panel);
  const wrap = panel.querySelector('#spWrap');
  let groups = [];
  try {
    if (by === 'path') {
      const paths = await (await api('/api/videos/paths?kind=audio')).json();
      groups = (paths || []).map(p => ({
        key: p.path,
        label: String(p.path || '').split('/').filter(Boolean).pop() || p.path,
        sub: p.path, count: Number(p.count) || 0
      }));
    } else {
      const list = await (await api('/api/videos/albums?by=' + encodeURIComponent(by))).json();
      groups = (list || []).map(g => ({
        key: g.key,
        label: g.name || g.key,
        sub: (by === 'album' && g.artist) ? g.artist : '',
        count: Number(g.trackCount) || 0
      }));
    }
  } catch (e) {
    if (seq === musicRenderSeq) wrap.innerHTML = '<p class="error">加载失败：' + e + '</p>';
    return;
  }
  if (seq !== musicRenderSeq) return;
  if (!groups.length) {
    wrap.innerHTML = '<p class="muted">' + (by === 'path' ? '暂无可见音乐路径'
      : '音乐库为空。' + (isAdmin() ? '请在「设置 → 音乐」中完善库路径并保存。'
                                    : '请联系管理员在「设置 → 音乐」中配置库路径。')) + '</p>';
    return;
  }
  renderSingleGroups(wrap, {
    groups, grid: false, unit: '首', pageSize: 120,
    emptyText: by === 'path' ? '暂无可见音乐路径' : '音乐库为空',
    fetchPage: async (g, offset, limit) => {
      const q = new URLSearchParams({ kind: 'audio', limit: String(limit), offset: String(offset) });
      if (by === 'path') q.set('root', g.key);
      else if (by === 'album') q.set('album', g.key);
      else q.set('artist', g.key);
      const data = await (await api('/api/videos?' + q.toString())).json();
      const items = data.items || [];
      return { items, total: Number(data.total) || 0 };
    },
    itemHtml: (t) => musicRowHtml(t),
    bind: (root, st) => bindMusicRows(root, st.items)
  });
}

/** 音乐单页模式下的搜索结果列表 */
async function renderMusicSearchSingle(panel, html) {
  const seq = ++musicRenderSeq;
  panel.innerHTML = html + '<div id="mBody">' + loadingSkeleton('music') + '</div>';
  bindMusicToolbar(panel);
  const body = panel.querySelector('#mBody');
  let data = { items: [] };
  try {
    data = await (await api('/api/videos?kind=audio&limit=500&q=' +
      encodeURIComponent(musicState.q) +
      (musicState.path ? '&root=' + encodeURIComponent(musicState.path) : ''))).json();
  } catch (e) {
    if (seq === musicRenderSeq) body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
    return;
  }
  if (seq !== musicRenderSeq) return;
  const items = data.items || [];
  body.innerHTML = items.length
    ? '<div class="vlist">' + items.map(musicRowHtml).join('') + '</div>'
    : '<p class="muted">没有匹配</p>';
  bindMusicRows(body, items);
}

function bindMusicToolbar(panel) {
  const rescan = panel.querySelector('#mRescan');
  if (rescan) rescan.onclick = async () => {
    try { await api('/api/videos/rescan', { method: 'POST' }); notify('已开始扫描'); }
    catch (e) { notify('触发失败：' + e); }
    setTimeout(() => renderMusic(panel), 2000);
  };
  const by = panel.querySelector('#mBy');
  if (by) by.onchange = () => {
    musicState.by = by.value; musicState.key = ''; musicState.name = '';
    musicState.path = ''; renderMusic(panel);
  };
  const mLay = panel.querySelector('#mLay');
  if (mLay) mLay.onclick = () => {
    musicState.lay = musicState.lay === 'single' ? 'layers' : 'single';
    setLayPref('linas_music_lay', musicState.lay);
    musicState.key = ''; musicState.name = ''; musicState.path = '';
    scrollPageTop();
    renderMusic(panel);
  };
  const search = panel.querySelector('#mSearch');
  if (search) {
    const apply = () => {
      musicState.q = String(search.value || '').trim();
      if (musicState.lay === 'single') {
        // 单页模式搜索：整体重渲染（结果列表 / 清空回分组）
        renderMusic(panel);
        return;
      }
      if (musicState.q) {
        const seq = ++musicRenderSeq;   // 搜索结果也走代数守卫，避免慢结果覆盖新视图
        api('/api/videos?kind=audio&limit=500&q=' + encodeURIComponent(musicState.q) +
              (musicState.path ? '&root=' + encodeURIComponent(musicState.path) : ''))
          .then(r => r.json()).then(data => {
            if (seq !== musicRenderSeq) return;
            const body = panel.querySelector('#mBody');
            const items = data.items || [];
            if (!body) return;
            body.innerHTML = items.length
              ? '<div class="vlist">' + items.map(t =>
                  `<div class="vrow" data-vid="${t.id}">` +
                  `<span class="v-idx"><button class="aprow-btn" data-ap-play="${t.id}"` +
                  ` type="button" title="播放">▶</button>${t.trackNo || ''}</span>` +
                  `<span>${esc(t.title)}<br><small class="muted">${esc(t.artist || '')}</small></span>` +
                  `<span class="muted">${t.durationMs ? humanDuration(t.durationMs) : ''}</span><span></span></div>`
                ).join('') + '</div>'
              : '<p class="muted">没有匹配</p>';
            body.querySelectorAll('[data-vid]').forEach(el => {
              const id = Number(el.dataset.vid);
              const idx = items.findIndex(x => x.id === id);
              el.onclick = () => openAudioDetail(id, items, idx);
              const pb = el.querySelector('[data-ap-play]');
              if(pb) pb.onclick = (e) => {
                e.stopPropagation();
                apPlay(items[idx], items, idx);
              };
            });
          });
      } else {
        renderMusic(panel);
      }
    };
    search.oninput = debounce(apply, 300);
    search.onkeydown = (e) => { if (e.key === 'Enter') apply(); };
  }
  const back = panel.querySelector('#mBack');
  if (back) back.onclick = () => {
    if (musicState.key) { musicState.key = ''; musicState.name = ''; }
    else { musicState.path = ''; musicState.by = 'path'; }
    renderMusic(panel);
  };
  apBindBar();
}

/*==================== 文件管理器（按共享） ====================*/

function fileApiUrl(path, share, rel) {
  const q = new URLSearchParams({ share: share || '', path: rel || '' });
  return path + '?' + q.toString();
}

/** 同步/搜索/收藏结果里的根键 → 展示名。 */
function shareKeyLabel(key) {
  if (!key || key === '@private') return '我的网盘';
  if (String(key).startsWith('mount:')) return '本地文件夹';
  if (String(key).startsWith('share:')) return String(key).slice(6);
  return key;
}

/*==================== 文件页位置下拉（根路径 + 收藏夹/回收站） ====================*/
function filesLocationKey() {
  if (state.filesList === 'favorites') return '@favorites';
  return state.filesShare || '';
}

function filesLocationLabel(shares, key) {
  if (key === '@favorites') return '收藏夹';
  const hit = (shares || []).find(r => r.key === key);
  return hit ? hit.label : (key || '位置');
}

function filesLocationPicker(shares) {
  const cur = filesLocationKey();
  const roots = (shares || []).map(r =>
    `<button type="button" class="loc-item${r.key === cur ? ' active' : ''}"` +
    ` data-loc="${esc(r.key)}">${esc(r.label)}</button>`).join('');
  return '<div class="loc-picker" id="filesLocPicker">' +
    '<button type="button" id="filesLocBtn" class="drive-location loc-btn">' +
      `<span id="filesLocLabel">${esc(filesLocationLabel(shares, cur))}</span>` +
      '<span class="loc-caret" aria-hidden="true">▾</span>' +
    '</button>' +
    '<div class="loc-menu" id="filesLocMenu" hidden>' + roots +
      '<hr class="loc-sep">' +
      `<button type="button" class="loc-item${cur === '@favorites' ? ' active' : ''}"` +
        ' data-loc="@favorites">收藏夹</button>' +
    '</div></div>';
}

function selectFilesLocation(key) {
  state.filesSearch = '';
  state.filesOffset = 0;
  state.filesSelected = {};
  state.filesMountSelected = {};
  state.filesMountQuery = '';
  if (key === '@favorites') {
    state.filesList = 'favorites';
    state.filesPath = '';
    refreshFilesView({ resetScroll: true });
    return;
  }
  state.filesList = '';
  state.filesShare = key;
  state.filesPath = '';
  refreshFilesView({ resetScroll: true });
}

function bindFilesLocation(panel, shares) {
  const btn = panel.querySelector('#filesLocBtn');
  const menu = panel.querySelector('#filesLocMenu');
  if (!btn || !menu) return;
  btn.onclick = (e) => {
    e.stopPropagation();
    menu.hidden = !menu.hidden;
  };
  menu.querySelectorAll('[data-loc]').forEach(b => b.onclick = (e) => {
    e.stopPropagation();
    menu.hidden = true;
    selectFilesLocation(b.dataset.loc, shares);
  });
}

/** 网盘内的「回收站」伪目录：像普通文件夹一样打开，内容区展示回收站条目 */
const TRASH_PATH = '@trash';
const TRASH_LABEL = '回收站';

function joinRel(base, name) {
  const b = (base || '').replace(/^\/+|\/+$/g, '');
  return b ? b + '/' + name : name;
}

function parentRel(rel) {
  const r = (rel || '').replace(/\/+$/, '');
  const i = r.lastIndexOf('/');
  return i < 0 ? '' : r.slice(0, i);
}

/** 同步管理页：设备令牌 + 服务端配对文件夹（Web 侧管理/预配置）。 */
async function renderSync(panel) {
  const admin = isAdmin();
  let devices = [];
  let folders = [];
  let roots = [];
  try {
    devices = await (await api('/api/sync/v1/devices' +
      (admin && state.syncAllDevices ? '?all=1' : ''))).json();
  } catch (e) { devices = []; }
  try {
    folders = (await (await api('/api/sync/v1/folders')).json()).folders || [];
  } catch (e) { folders = []; }
  try {
    roots = await (await api('/api/files/roots')).json();
  } catch (e) { roots = []; }

  const rootLabel = (key) => {
    const info = (roots || []).find(r => r.key === key);
    if (info) return info.label;
    return shareKeyLabel(key);
  };

  let html = '<div class="toolbar files-bar">' +
    '<button id="syncRefresh">刷新</button> ' +
    '<button id="syncAddDevice">注册设备</button> ' +
    '<button id="syncAddFolder">新增配对</button> ' +
    (admin ? `<label class="share-check"><input id="syncAllDevices" type="checkbox"` +
      (state.syncAllDevices ? ' checked' : '') + '> 全部用户设备</label> ' : '') +
    '<span class="muted">同步由客户端发起；此处用于预配置服务端配对、管理与吊销设备令牌</span></div>';

  html += '<h3>同步设备</h3>';
  if (!devices.length) {
    html += '<p class="muted">还没有注册设备（可在客户端登录后注册，或在此生成令牌后填入客户端）</p>';
  } else {
    html += '<table><thead><tr>' + (state.syncAllDevices && admin ? '<th>用户</th>' : '') +
      '<th>名称</th><th>平台</th><th>注册时间</th><th>最后在线</th><th>状态</th>' +
      '<th>操作</th></tr></thead><tbody>';
    for (const d of devices) {
      const revoked = !!d.revoked;
      html += '<tr>' + (state.syncAllDevices && admin
          ? '<td>' + esc(d.user || '') + '</td>' : '') +
        '<td>' + esc(d.name || '') + '</td>' +
        '<td>' + esc(d.platform || '-') + '</td>' +
        '<td>' + (d.createdAt ? fmtTime(d.createdAt) : '-') + '</td>' +
        '<td>' + (d.lastSeen ? fmtTime(d.lastSeen) : '-') + '</td>' +
        '<td>' + (revoked ? '<span class="muted">已吊销</span>' : '正常') + '</td>' +
        '<td>' + (revoked ? '-' :
          `<button data-sync-revoke="${d.id}">吊销</button>`) + '</td></tr>';
    }
    html += '</tbody></table>';
  }

  html += '<h3>同步文件夹（服务端配对）</h3>';
  if (!folders.length) {
    html += '<p class="muted">还没有配对文件夹。可在客户端「同步」页添加，或在此预配置。</p>';
  } else {
    html += '<table><thead><tr><th>名称</th><th>根</th><th>路径</th><th>方向</th>' +
      '<th>操作</th></tr></thead><tbody>';
    for (const f of folders) {
      html += '<tr><td>' + esc(f.name || '') + '</td>' +
        '<td>' + esc(rootLabel(f.root)) + '</td>' +
        '<td>' + esc(f.path || '/') + '</td>' +
        '<td>' + esc(f.direction || '') + '</td>' +
        '<td><button data-sync-unpair="' + f.id + '">移除配对</button></td></tr>';
    }
    html += '</tbody></table>';
  }

  panel.innerHTML = html;

  const refresh = panel.querySelector('#syncRefresh');
  if (refresh) refresh.onclick = () => loadTab('sync');
  const allBox = panel.querySelector('#syncAllDevices');
  if (allBox) allBox.onchange = () => {
    state.syncAllDevices = allBox.checked;
    loadTab('sync');
  };
  const addDevice = panel.querySelector('#syncAddDevice');
  if (addDevice) addDevice.onclick = async () => {
    const name = await modalPrompt('设备名称（用于冲突副本命名，如 DESKTOP-01）', 'web-provision');
    if (name === null) return;
    try {
      const res = await api('/api/sync/v1/devices', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name: name.trim() || 'web-provision', platform: 'web' }),
      });
      const info = await res.json();
      await modalInfo('设备令牌（只显示一次）',
        '<p>设备名：' + esc(info.name || name) + '</p>' +
        '<p>请立即复制到客户端；关闭后无法再次查看：</p>' +
        '<p><code style="word-break:break-all">' + esc(info.token || '') + '</code></p>');
    } catch (e) {
      modalInfo('注册失败', '<p class="error">' + esc(String(e)) + '</p>');
    }
    loadTab('sync');
  };
  const addFolder = panel.querySelector('#syncAddFolder');
  if (addFolder) addFolder.onclick = () => openSyncPairDialog(roots);
  panel.querySelectorAll('[data-sync-revoke]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('吊销该设备令牌？该设备将立即无法同步。', { danger: true, okText: '吊销' }))) return;
    try { await api('/api/sync/v1/devices/' + b.dataset.syncRevoke, { method: 'DELETE' }); }
    catch (e) { notify('吊销失败：' + e); }
    loadTab('sync');
  });
  panel.querySelectorAll('[data-sync-unpair]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('移除该配对？只删除配对，不会删除任何文件。', { danger: true, okText: '移除' }))) return;
    try { await api('/api/sync/v1/folders/' + b.dataset.syncUnpair, { method: 'DELETE' }); }
    catch (e) { notify('移除失败：' + e); }
    loadTab('sync');
  });
}

/** 预配置配对：根 + 路径 + 方向 + 名称。 */
function openSyncPairDialog(roots) {
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.style.display = 'flex';
  const options = (roots || []).map(r =>
    `<option value="${esc(r.key)}"${r.writable ? '' : ' data-readonly="1"'}>` +
    `${esc(r.label)}${r.writable ? '' : '（只读）'}</option>`).join('');
  dlg.innerHTML =
    '<div class="modal-box" style="min-width:420px"><h3>新增同步配对</h3>' +
    '<p class="muted">路径相对于所选根；留空 = 整个根。客户端仍需在本机选择对应目录。</p>' +
    '<table><tbody>' +
    '<tr><td>名称</td><td><input id="spName" type="text" placeholder="可选，默认取目录名"></td></tr>' +
    '<tr><td>服务端根</td><td><select id="spRoot">' + options + '</select></td></tr>' +
    '<tr><td>路径</td><td><input id="spPath" type="text" placeholder="如 work/docs"></td></tr>' +
    '<tr><td>方向</td><td><select id="spDir">' +
    '<option value="two-way">双向</option><option value="up">仅上传</option>' +
    '<option value="down">仅下载</option></select></td></tr>' +
    '</tbody></table><p id="spError" class="error"></p>' +
    '<div class="modal-actions"><button id="spCancel" type="button">取消</button>' +
    '<button id="spOk" type="button" class="primary">创建配对</button></div></div>';
  document.body.appendChild(dlg);
  openModalCount++;
  const close = () => {
    openModalCount = Math.max(0, openModalCount - 1);
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  dlg.querySelector('#spCancel').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  dlg.querySelector('#spOk').onclick = async () => {
    const name = dlg.querySelector('#spName').value.trim();
    const root = dlg.querySelector('#spRoot').value;
    const path = dlg.querySelector('#spPath').value.trim();
    const direction = dlg.querySelector('#spDir').value;
    try {
      await api('/api/sync/v1/folders', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, root, path, direction }),
      });
      close();
      loadTab('sync');
    } catch (e) {
      dlg.querySelector('#spError').textContent = String(e);
    }
  };
}

async function renderFiles(panel, opts = {}) {
  state.filesShare = state.filesShare || '';
  state.filesPath = state.filesPath || '';
  state.filesSearch = state.filesSearch || '';
  const cacheKey = state.filesShare + '|' + (state.filesPath || '');

  // 根列表：我的网盘（@private）+ 本地文件夹（mount:<id>）；共享不出现在文件页
  let shares = [];
  if (opts.reuse && Array.isArray(state.filesRoots) && state.filesRoots.length) {
    shares = state.filesRoots;                       // 视图切换等局部刷新：不重拉
  } else {
    try { shares = await (await api('/api/files/roots')).json(); } catch (e) { shares = []; }
  }
  if (!shares.length) {
    panel.innerHTML = '<p>暂无可用位置（请检查 [Files] root 配置）</p>';
    return;
  }
  // 离线下载入口：未启用/引擎未就绪时不显示（不影响文件页其它功能）
  if (!opts.reuse || !state.downloadInfo) {
    try {
      state.downloadInfo = await (await api('/api/downloads/roots')).json();
    } catch (e) {
      state.downloadInfo = null;
    }
  }
  state.downloadEnabled = !!(state.downloadInfo && state.downloadInfo.enabled &&
                             state.downloadInfo.engineReady);
  state.filesRoots = shares;
  const selKey = state.filesShare + '|' + (state.filesPath || '');
  if (state.filesSelKey !== selKey) {
    state.filesSelected = {};
    state.filesSelKey = selKey;
  }
  const names = shares.map(s => s.key);
  if (!names.includes(state.filesShare))
    state.filesShare = names[0];
  syncHash();                      // 补上默认共享/实际路径

  // 收藏夹视图：由位置下拉切换，不依赖当前文件根
  if (state.filesList === 'favorites') return renderFavorites(panel, shares);

  // 本地文件夹：复用存储页的挂载浏览器（只列出本地文件夹）
  if (String(state.filesShare).startsWith('mount:')) {
    state.filesList = '';
    // 位置下拉里选中的本地文件夹 → 挂载浏览器当前挂载
    const selectedMountId = Number(String(state.filesShare).slice(6));
    if (selectedMountId > 0) state.filesMountId = selectedMountId;
    const localRootInfo = shares.find(s => s.key === state.filesShare) || {};

    // 搜索按钮触发的递归搜索结果（与网盘搜索同一种视图）
    if (state.filesSearch) {
      const q = state.filesSearch;
      let res = { entries: [] };
      try {
        res = await (await api(mountApiUrl('/api/mounts/search', selectedMountId, '') +
          '&q=' + encodeURIComponent(q) + '&limit=200')).json();
      } catch (e) {
        res = { entries: [], error: String(e) };
      }
      let html = '<div class="drive-head">' +
        '<div class="drive-title">' +
          '<span class="drive-glyph">📁</span>' +
          '<div class="drive-title-text">' +
            '<div class="drive-name">' + filesLocationPicker(shares) + '</div>' +
            '<div class="drive-sub">本地文件夹 · 搜索「' + esc(q) + '」</div>' +
          '</div>' +
        '</div>' +
        '<div class="drive-bar">' +
          '<div class="drive-search">' +
            `<input id="filesSearch" name="files-search" type="search" autocomplete="off"` +
            ` spellcheck="false" value="${esc(q)}">` +
            '<button id="filesSearchClear" class="search-ico" type="button" title="清除">✕</button>' +
            '<button id="filesSearchGo" class="search-ico" type="button" title="搜索" aria-label="搜索">' +
              '<svg viewBox="0 0 24 24" aria-hidden="true"><circle cx="11" cy="11" r="7"/>' +
              '<path d="m20 20-4-4"/></svg>' +
            '</button>' +
          '</div>' +
        '</div>';
      html += `<p class="muted">搜索「${esc(q)}」：共 ${(res.entries || []).length} 条</p>`;
      if (res.error) {
        html += `<p class="error">${esc(res.error)}</p>`;
      } else if (!(res.entries || []).length) {
        html += '<p class="muted">没有匹配的文件</p>';
      } else {
        html += '<div class="drive-list"><table class="files mount-files">' +
          '<thead><tr><th>名称</th><th>位置</th><th>大小</th>' +
          '<th>修改时间</th><th class="col-acts"></th></tr></thead><tbody>';
        for (const e of res.entries) {
          const icon = e.isDir ? '📁' : '📄';
          html += `<tr data-mrow="${esc(e.name)}">` +
            `<td class="name" data-label="名称">${icon} ${esc(e.name)}</td>` +
            `<td class="loc" data-label="位置">${esc(localRootInfo.label || '本地文件夹')} / ${esc(e.path)}</td>` +
            `<td class="size" data-label="大小">${e.isDir ? '—' : humanSize(e.size)}</td>` +
            `<td class="time" data-label="修改时间">${e.mtime ? fmtTime(e.mtime) : '—'}</td>` +
            '<td class="acts" data-label="操作">' +
              (e.isDir
                ? `<button data-hit-dir="${esc(e.path)}" data-hit-share="${esc(state.filesShare)}">打开</button>`
                : `<a class="btn" href="${esc(mountDownloadUrl(selectedMountId, e.path))}" download>下载</a>`) +
            '</td></tr>';
        }
        html += '</tbody></table></div>';
      }
      panel.innerHTML = html;
      bindFilesLocation(panel, shares);
      bindFiles(panel, false);
      return;
    }

    let allMounts = [];
    if (opts.reuse && Array.isArray(state.mountListCache) && state.mountListCache.length) {
      allMounts = state.mountListCache;
    } else {
      try { allMounts = await (await api('/api/mounts')).json(); }
      catch (e) { allMounts = []; }
      state.mountListCache = allMounts;
    }
    const localMounts = allMounts.filter(m => m.driver === 'local');
    // 与网盘共用同一套外壳（位置/上传/搜索/排序/面包屑/表格），
    // 本地文件夹不支持的按钮在 renderMountBrowser 里置灰。
    await renderMounts(panel, { mounts: localMounts, shareMode: true, shares, rootInfo: localRootInfo,
                                rerender: () => renderFiles(panel), reuse: !!opts.reuse });
    return;
  }

  const trashMode = state.filesShare === '@private' && state.filesPath === TRASH_PATH;

  // 收藏集合（用于列表行的星标状态；失败不影响列表）
  if (!trashMode && !(opts.reuse && state.filesFavSet instanceof Set)) {
    try {
      const favs = await (await api('/api/files/favorites')).json();
      state.filesFavSet = new Set((favs.entries || []).map(
        e => (e.share || '') + '|' + e.path));
    } catch (e) {
      state.filesFavSet = new Set();
    }
  }

  let data;
  if (trashMode) {
    data = { entries: [], writable: false, total: 0 };
  } else if (opts.reuse && state.filesCache && state.filesCache.key === cacheKey
             && state.filesCache.data) {
    data = state.filesCache.data;                    // 视图切换：只换显示，不重拉
  } else {
    const sortParts = String(state.filesSort || 'name_asc').split('_');
    const sortKey = sortParts[0] || 'name';
    const sortOrder = sortParts[1] || 'asc';
    try {
      data = await (await api(fileApiUrl('/api/files', state.filesShare, state.filesPath) +
        '&sort=' + encodeURIComponent(sortKey) + '&order=' + encodeURIComponent(sortOrder) +
        '&limit=' + state.filesLimit + '&offset=' + state.filesOffset)).json();
      if (!data.error)
        state.filesCache = { key: cacheKey, data };
    } catch (e) {
      data = { entries: [], writable: false, total: 0, error: String(e) };
    }
  }
  const writable = trashMode ? false : !!data.writable;
  const crumb = [];
  const parts = (state.filesPath || '').split('/').filter(Boolean);
  const rootInfo = shares.find(s => s.key === state.filesShare) || { label: state.filesShare };
  const caps = rootInfo.capabilities ||
    { versions: true, trash: true, favorites: true, index: true,
      shareLink: false, offlineDownload: true };
  crumb.push(`<a data-crumb="" href="#">${esc(rootInfo.label)}</a>`);
  let acc = '';
  parts.forEach((p, i) => {
    acc = acc ? acc + '/' + p : p;
    crumb.push(`<a data-crumb="${esc(acc)}" href="#">${esc(p === TRASH_PATH ? TRASH_LABEL : p)}</a>`);
  });

  const kindLabel = rootInfo.kind === 'private' ? '我的网盘'
    : (rootInfo.kind === 'mount' ? '本地文件夹' : '共享位置');
  const sortOptions = [['name_asc', '名称 ↑'], ['name_desc', '名称 ↓'],
    ['mtime_desc', '时间 ↓'], ['mtime_asc', '时间 ↑'],
    ['size_desc', '大小 ↓'], ['size_asc', '大小 ↑']]
    .map(([v, t]) => `<option value="${v}"${state.filesSort === v ? ' selected' : ''}>${t}</option>`).join('');
  let html = '<div class="drive-head">' +
    '<div class="drive-title">' +
      '<span class="drive-glyph">' + (rootInfo.kind === 'private' ? '🔒' : '📁') + '</span>' +
      '<div class="drive-title-text">' +
        '<div class="drive-name">' + filesLocationPicker(shares) + '</div>' +
        '<div class="drive-sub">' + esc(kindLabel) + '</div>' +
      '</div>' +
    '</div>' +
    '<div class="drive-actions">' +
      (writable
        ? '<label class="upload" title="上传到当前目录">上传<input id="filesUpload" type="file" multiple hidden></label>'
        : '<span class="upload disabled" title="只读位置，无法上传">上传</span>') +
      `<button id="filesMkdir" class="ghost" type="button"` +
        `${writable ? '' : ' disabled title="只读位置，无法新建"'}>＋ 新建文件夹</button>` +
      `<button id="filesReindex" class="ghost" type="button"` +
        `${!trashMode && isAdmin() && caps.index ? '' : ' disabled'}` +
        ` title="${!trashMode && isAdmin() && caps.index
                   ? '按磁盘内容重建当前位置的索引' : '此位置不支持索引重建'}">重建索引</button>` +
    '</div>' +
  '</div>' +
  '<div class="drive-bar">' +
    '<button id="filesUp" class="icon-btn" type="button" title="上一级">↑</button>' +
    '<div class="drive-crumbs">' + crumb.join('<span class="crumb-sep">›</span>') + '</div>' +
    '<div class="drive-tools">' +
      '<div class="drive-search">' +
        '<input id="filesSearch" name="files-search" type="search" placeholder="搜索文件名"' +
        ' autocomplete="off" spellcheck="false" autocapitalize="off"' +
        ' data-lpignore="true" data-1p-ignore="true"' +
        ` value="${esc(state.filesSearch || '')}">` +
        '<button id="filesSearchClear" class="search-ico" type="button" title="清除" hidden>✕</button>' +
        '<button id="filesSearchGo" class="search-ico" type="button" title="搜索" aria-label="搜索">' +
          '<svg viewBox="0 0 24 24" aria-hidden="true"><circle cx="11" cy="11" r="7"/>' +
          '<path d="m20 20-4-4"/></svg>' +
        '</button>' +
      '</div>' +
      '<select id="filesSort" title="排序方式">' + sortOptions + '</select>' +
      '<button id="filesPathView" class="icon-btn" type="button" title="切换列表/路径视图">' +
        (state.filesPathView ? '☰' : '▦') + '</button>' +
      '<button id="filesRefresh" class="icon-btn" type="button" title="刷新">⟳</button>' +
    '</div>' +
  '</div>';

  if (trashMode) {
    let trash = { entries: [], enabled: true, writable: false };
    try {
      trash = await (await api('/api/trash?share=@private')).json();
    } catch (e) {
      trash = { entries: [], enabled: false, writable: false, error: String(e) };
    }
    if (trash.error) {
      html += `<p class="error">${esc(trash.error)}</p>`;
    } else if (!(trash.entries || []).length) {
      html += '<div class="drive-empty"><div class="drive-empty-icon">🗑️</div>' +
        '<p>回收站为空</p></div>';
    } else {
      html += '<div class="drive-list"><table class="files mount-files">' +
        '<thead><tr><th>原路径</th><th>类型</th><th>大小</th>' +
        '<th>删除时间</th><th class="col-acts"></th></tr></thead><tbody>';
      for (const e of trash.entries) {
        html += '<tr>' +
          `<td class="name" data-label="原路径">${esc(e.path)}</td>` +
          `<td data-label="类型">${e.isDir ? '目录' : '文件'}</td>` +
          `<td class="size" data-label="大小">${e.isDir ? '—' : humanSize(e.size)}</td>` +
          `<td class="time" data-label="删除时间">${e.ts ? fmtTrashTs(e.ts) : '—'}</td>` +
          '<td class="acts" data-label="操作">' +
            `<button type="button" data-tr-restore="${esc(e.id)}">还原</button>` +
            `<button type="button" data-tr-purge="${esc(e.id)}" class="danger">彻底删除</button>` +
          '</td></tr>';
      }
      html += '</tbody></table></div>';
    }
    panel.innerHTML = html;
    bindFiles(panel, writable);
    bindTrashActions(panel);
    return;
  }

  if (state.filesSearch) {
    let found = { entries: [], total: 0 };
    try {
      found = await (await api('/api/files/search?q=' +
        encodeURIComponent(state.filesSearch) + '&limit=200')).json();
    } catch (e) {
      found = { entries: [], total: 0, error: String(e) };
    }
    const shareLabel = (key) => {
      const info = shares.find(s => s.key === key);
      if (info) return info.label;
      if (key === '@private' || key === '') return '我的网盘';
      if (String(key).startsWith('mount:')) return '本地文件夹';
      if (String(key).startsWith('share:')) return String(key).slice(6);
      return key || '网盘';
    };
    html += `<p class="muted">检索「${esc(state.filesSearch)}」：共 ${found.total || 0} 条` +
      ((found.entries || []).length < (found.total || 0)
        ? `（显示前 ${(found.entries || []).length} 条）` : '') + '</p>';
    if (found.error) {
      html += `<p class="error">${esc(found.error)}</p>`;
    } else if (!(found.entries || []).length) {
      html += '<p class="muted">没有匹配的文件</p>';
    } else {
      html += '<table class="files mount-files"><thead><tr><th>名称</th><th>位置</th>' +
        '<th>大小</th><th>修改时间</th><th class="col-acts"></th></tr></thead><tbody>';
      for (const e of found.entries) {
        const icon = e.isDir ? '📁' : '📄';
        const shareKey = e.share || '';
        html += `<tr data-mrow="${esc(e.name)}"><td>${icon} ${esc(e.name)}</td>` +
          `<td>${esc(shareKeyLabel(shareKey))} / ${esc(e.path)}</td>` +
          `<td>${e.isDir ? '-' : humanSize(e.size)}</td>` +
          `<td>${e.mtime ? fmtTime(e.mtime) : '-'}</td><td>` +
          (e.isDir
            ? `<button data-hit-dir="${esc(e.path)}" data-hit-share="${esc(shareKey)}">打开</button>`
            : `<a href="${esc(fileApiUrl('/api/files/download', shareKey, e.path))}` +
              `&ticket=${encodeURIComponent(state.ticket || '')}">下载</a>`) +
          '</td></tr>';
      }
      html += '</tbody></table>';
    }
    panel.innerHTML = html;
    bindFiles(panel, writable);
    return;
  }

  if (state.filesPathView) {
    // 网格视图只改变展示方式：内容与列表视图一致（根目录也显示当前内容）
    let cards = '<div class="vgrid">';
    if (data.error) {
      cards += `<p class="error">${esc(data.error)}</p>`;
    } else {
      if (rootInfo.kind === 'private' && !state.filesPath) {
        cards += `<figure class="vcard" data-dir="${TRASH_PATH}">` +
          '<div class="noimg">🗑️</div><figcaption>回收站' +
          '<br><small>已删除的文件与文件夹</small></figcaption></figure>';
      }
      if (!data.entries.length) {
        cards += '<p class="muted">空目录</p>';
      } else {
        for (const e of data.entries) {
          const rel = joinRel(state.filesPath, e.name);
          cards += `<figure class="vcard"${e.isDir ? ` data-dir="${esc(rel)}"` : ` data-file="${esc(rel)}"`}>` +
            `<div class="noimg">${e.isDir ? '📁' : '📄'}</div><figcaption>${esc(e.name)}` +
            `<br><small>${e.isDir ? '目录' : humanSize(e.size)}</small></figcaption></figure>`;
        }
      }
    }
    cards += '</div>';
    panel.innerHTML = html + cards;
    bindFiles(panel, writable);
    return;
  }

  if (data.error) {
    html += '<div class="drive-empty error"><div class="drive-empty-icon">⚠️</div>' +
      '<p class="error">' + esc(data.error) + '</p></div>';
  } else if (!data.entries.length && rootInfo.kind !== 'private') {
    html += '<div class="drive-empty"><div class="drive-empty-icon">📂</div>' +
      '<p>这里还是空的</p><span class="muted">' +
      (writable ? '点右上角「上传」添加文件' : '只读位置') + '</span></div>';
  } else if (!data.entries.length && state.filesPath) {
    html += '<div class="drive-empty"><div class="drive-empty-icon">📂</div>' +
      '<p>这里还是空的</p><span class="muted">' +
      (writable ? '点右上角「上传」添加文件' : '只读位置') + '</span></div>';
  } else {
    html += '<div class="drive-batch" id="filesBatch" hidden>' +
      '<span id="filesBatchInfo">已选 0 项</span>' +
      '<span class="drive-batch-spacer"></span>' +
      '<button id="filesBatchDownload" class="ghost" type="button">下载</button>' +
      '<button id="filesBatchFav" class="ghost" type="button">收藏</button>' +
      '<button id="filesBatchClear" class="ghost" type="button">取消选择</button>' +
      '</div>';
    html += '<div class="drive-list"><table class="files mount-files">' +
      '<thead><tr><th class="sel"><input type="checkbox" id="filesSelAll" title="全选"></th>' +
      '<th class="col-name">名称</th><th class="col-size">大小</th>' +
      '<th class="col-time">修改时间</th><th class="col-acts"></th></tr></thead><tbody>';
    if (rootInfo.kind === 'private' && !state.filesPath) {
      html += `<tr data-mrow="${TRASH_PATH}">` +
        '<td class="sel"></td>' +
        `<td class="name" data-label="名称">` +
          `<a href="#" data-dir="${TRASH_PATH}" title="${TRASH_LABEL}">` +
            '<span class="file-ico dir">🗑️</span>' +
            `<span class="file-name">${TRASH_LABEL}</span></a></td>` +
        '<td class="size" data-label="大小">—</td>' +
        '<td class="time" data-label="修改时间">—</td>' +
        `<td class="acts" data-label="操作">` +
          `<button type="button" data-dir="${TRASH_PATH}">打开</button></td>` +
        '</tr>';
    }
    for (const e of data.entries) {
      const rel = joinRel(state.filesPath, e.name);
      const isDir = !!e.isDir;
      const kind = isDir ? '' : mountPreviewKind(e.name);
      const icon = isDir ? '📁' : kind === 'image' ? '🖼️' : kind === 'video' ? '🎬'
        : kind === 'audio' ? '🎵' : '📄';
      const fav = !!(state.filesFavSet &&
        state.filesFavSet.has((state.filesShare || '') + '|' + rel));
      const nameHtml = isDir
        ? `<a href="#" data-dir="${esc(rel)}" title="${esc(e.name)}">` +
            `<span class="file-ico dir">${icon}</span>` +
            `<span class="file-name">${esc(e.name)}</span></a>`
        : `<span class="file-ico">${icon}</span>` +
          `<span class="file-name" title="${esc(e.name)}">${esc(e.name)}</span>`;
      html += `<tr data-mrow="${esc(rel)}">` +
        `<td class="sel" data-label="选择"><input type="checkbox" data-fsel="${esc(rel)}"` +
          `${state.filesSelected[rel] ? ' checked' : ''}></td>` +
        `<td class="name" data-label="名称">${nameHtml}</td>` +
        `<td class="size" data-label="大小">${isDir ? '—' : humanSize(e.size)}</td>` +
        `<td class="time" data-label="修改时间">${e.mtime ? fmtTime(e.mtime) : '—'}</td>` +
        `<td class="acts" data-label="操作">` +
          (isDir
            ? `<a class="btn" href="${esc(fileApiUrl('/api/files/zip', state.filesShare, rel))}` +
              `&ticket=${encodeURIComponent(state.ticket || '')}" title="下载文件夹（ZIP）">下载</a>`
            : `<a class="btn" href="${esc(fileApiUrl('/api/files/download', state.filesShare, rel))}` +
              `&ticket=${encodeURIComponent(state.ticket || '')}" title="下载">下载</a>`) +
          `<button type="button" data-detail="${esc(rel)}" data-detail-share="${esc(state.filesShare)}" title="详情">详情</button>` +
          `<span class="act-more-wrap">` +
            `<button type="button" class="act-more" data-mmore="${esc(rel)}" title="更多操作">⋯</button>` +
            `<span class="act-menu" data-mmenu="${esc(rel)}">` +
              `<button type="button" data-fav="${esc(rel)}" data-fav-share="${esc(state.filesShare)}"` +
                `${fav ? ' data-fav-on="1"' : ''}>${fav ? '取消收藏' : '收藏'}</button>` +
              (isDir
                ? `<button type="button" data-cloud-share="${esc(rel)}">分享</button>` : '') +
            `</span>` +
          `</span>` +
          (writable
            ? `<button type="button" data-rename="${esc(rel)}" data-name="${esc(e.name)}" title="重命名">重命名</button>` +
              `<button type="button" data-del="${esc(rel)}" data-name="${esc(e.name)}" class="danger" title="删除">删除</button>`
            : '') +
        `</td></tr>`;
    }
    html += '</tbody></table></div>';
    const total = Number(data.total || 0);
    if (total > state.filesLimit) {
      const from = state.filesOffset + 1;
      const to = Math.min(state.filesOffset + state.filesLimit, total);
      html += `<p class="muted">共 ${total} 项，当前 ${from}-${to}` +
        (state.filesOffset > 0 ? ' <button id="filesPrev">上一页</button>' : '') +
        (to < total ? ' <button id="filesNext">下一页</button>' : '') + '</p>';
    }
  }
  panel.innerHTML = html;
  bindFiles(panel, writable);
}

/** 回收站（伪目录内容）：还原 / 彻底删除 */
function bindTrashActions(panel) {
  panel.querySelectorAll('[data-tr-restore]').forEach(b => b.onclick = async () => {
    try {
      await api('/api/trash/restore?share=@private', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: b.dataset.trRestore, share: '@private' })
      });
    } catch (e) { notify('还原失败：' + e); }
    refreshFilesView();
  });
  panel.querySelectorAll('[data-tr-purge]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('彻底删除该条目？不可恢复。',
                             { danger: true, okText: '彻底删除' }))) return;
    try {
      await api('/api/trash/purge?share=@private', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: b.dataset.trPurge, share: '@private' })
      });
    } catch (e) { notify('删除失败：' + e); }
    refreshFilesView();
  });
}

function bindFiles(panel, writable) {
  bindFilesLocation(panel, state.filesRoots || []);
  const batch = panel.querySelector('#filesBatch');
  const batchInfo = panel.querySelector('#filesBatchInfo');
  const refreshBatch = () => {
    const n = Object.keys(state.filesSelected || {}).length;
    if (batch) batch.hidden = n === 0;
    if (batchInfo) batchInfo.textContent = `已选 ${n} 项`;
  };
  panel.querySelectorAll('[data-fsel]').forEach(cb => cb.onchange = () => {
    if (cb.checked) state.filesSelected[cb.dataset.fsel] = true;
    else delete state.filesSelected[cb.dataset.fsel];
    refreshBatch();
  });
  const selAll = panel.querySelector('#filesSelAll');
  if (selAll) selAll.onchange = () => {
    panel.querySelectorAll('[data-fsel]').forEach(cb => {
      cb.checked = selAll.checked;
      if (cb.checked) state.filesSelected[cb.dataset.fsel] = true;
      else delete state.filesSelected[cb.dataset.fsel];
    });
    refreshBatch();
  };
  const batchClear = panel.querySelector('#filesBatchClear');
  if (batchClear) batchClear.onclick = () => {
    state.filesSelected = {};
    panel.querySelectorAll('[data-fsel]').forEach(cb => { cb.checked = false; });
    if (selAll) selAll.checked = false;
    refreshBatch();
  };
  const batchDownload = panel.querySelector('#filesBatchDownload');
  if (batchDownload) batchDownload.onclick = async () => {
    const cbs = Array.from(panel.querySelectorAll('[data-fsel]'))
      .filter(cb => state.filesSelected[cb.dataset.fsel]);
    for (const cb of cbs) {
      const rel = cb.dataset.fsel;
      const row = cb.closest('tr');
      const isDir = !!(row && row.querySelector('td.name [data-dir]'));
      const url = (isDir
        ? fileApiUrl('/api/files/zip', state.filesShare, rel)
        : fileApiUrl('/api/files/download', state.filesShare, rel)) +
        '&ticket=' + encodeURIComponent(state.ticket || '');
      triggerBrowserDownload(url);
      await new Promise(r => setTimeout(r, 150));
    }
  };
  const batchFav = panel.querySelector('#filesBatchFav');
  if (batchFav) batchFav.onclick = async () => {
    const paths = Object.keys(state.filesSelected || {});
    if (!paths.length) return;
    let ok = 0;
    const failed = [];
    for (const rel of paths) {
      try {
        await api('/api/files/favorite?share=' + encodeURIComponent(state.filesShare) +
                  '&path=' + encodeURIComponent(rel), {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ share: state.filesShare, path: rel, favorite: true })
        });
        ok++;
      } catch (e) { failed.push(rel + '：' + e); }
    }
    state.filesSelected = {};
    notify(`已收藏 ${ok} 项` + (failed.length ? `，失败 ${failed.length} 项（${failed[0]}）` : ''));
    refreshFilesView();
  };
  refreshBatch();
  const searchInput = panel.querySelector('#filesSearch');
  const searchClearBtn = panel.querySelector('#filesSearchClear');
  const applyFilesFilter = () => {
    const q = (searchInput ? searchInput.value : '').trim().toLowerCase();
    if (searchClearBtn) searchClearBtn.hidden = !q;
    panel.querySelectorAll('[data-mrow]').forEach(row => {
      const label = row.querySelector('.file-name');
      const text = label ? label.textContent.toLowerCase() : '';
      row.style.display = (!q || text.includes(q)) ? '' : 'none';
    });
    panel.querySelectorAll('.vcard').forEach(card => {
      const cap = card.querySelector('figcaption');
      const text = cap ? cap.textContent.toLowerCase() : '';
      card.style.display = (!q || text.includes(q)) ? '' : 'none';
    });
  };
  const runSearch = () => {
    state.filesSearch = (searchInput ? searchInput.value : '').trim();
    refreshFilesView({ resetScroll: true });
  };
  if (searchInput) {
    searchInput.oninput = applyFilesFilter;
    searchInput.onkeydown = (e) => { if (e.key === 'Enter') runSearch(); };
  }
  const searchGo = panel.querySelector('#filesSearchGo');
  if (searchGo) searchGo.onclick = runSearch;
  if (searchClearBtn) searchClearBtn.onclick = () => {
    searchInput.value = '';
    if (state.filesSearch) {
      state.filesSearch = '';
      refreshFilesView();
    } else {
      applyFilesFilter();
    }
  };
  const reindex = panel.querySelector('#filesReindex');
  if (reindex) reindex.onclick = async () => {
    if (!(await modalConfirm('按磁盘内容重建当前位置的文件索引？大目录可能耗时较久。',
                             { okText: '重建' }))) return;
    try {
      const res = await api('/api/fs/reindex?share=' + encodeURIComponent(state.filesShare),
                            { method: 'POST', headers: { 'Content-Type': 'application/json' },
                              body: '{}' });
      const info = await res.json();
      notify('索引重建完成：' + (info.roots || 0) + ' 个顶层项 / ' +
             (info.indexed || 0) + ' 条');
    } catch (e) { notify('重建失败：' + e); }
    refreshFilesView();
  };
  panel.querySelectorAll('[data-mmore]').forEach(b => b.onclick = (ev) => {
    ev.stopPropagation();
    const wrap = b.closest('.act-more-wrap');
    const menu = wrap && wrap.querySelector('.act-menu');
    if (!menu) return;
    const wasOpen = menu.classList.contains('open');
    panel.querySelectorAll('.act-menu.open').forEach(m => m.classList.remove('open'));
    if (!wasOpen) menu.classList.add('open');
  });
  panel.querySelectorAll('[data-cloud-share]').forEach(b => b.onclick = () => {
    openShareLinks(state.filesShare, b.dataset.cloudShare);
  });
  panel.querySelectorAll('[data-fav]').forEach(b => b.onclick = async () => {
    const shareKey = b.dataset.favShare || '';
    const path = b.dataset.fav;
    const next = b.dataset.favOn !== '1';
    let tags = [];
    if (next) {
      tags = await openFavoriteTagsDialog();
      if (tags === null) return;
    }
    try {
      await api('/api/files/favorite?share=' + encodeURIComponent(shareKey) +
                '&path=' + encodeURIComponent(path), {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ share: shareKey, path, favorite: next, tags }),
      });
      refreshFilesView();
    } catch (e) {
      modalInfo('操作失败', '<p class="error">' + esc(String(e)) + '</p>');
    }
  });
  panel.querySelectorAll('[data-detail]').forEach(b => b.onclick = async () => {
    const shareKey = b.dataset.detailShare || '';
    const path = b.dataset.detail;
    if (String(shareKey).startsWith('mount:')) {
      const hit = (state.filesRoots || []).find(r => r.key === shareKey);
      openMountDetail({ id: Number(String(shareKey).slice(6)),
                        name: hit ? hit.label : shareKeyLabel(shareKey) }, path);
      return;
    }
    try {
      const q = '?share=' + encodeURIComponent(shareKey) +
                '&path=' + encodeURIComponent(path);
      const info = await (await api('/api/files/entry' + q)).json();
      let activity = { changes: [] };
      try { activity = await (await api('/api/files/activity' + q + '&limit=10')).json(); }
      catch (e) { activity = { changes: [] }; }
      let versions = [];
      if (!info.isDir) {
        try { versions = (await (await api('/api/files/versions' + q)).json()).versions || []; }
        catch (e) { versions = []; }
      }
      const rows = [
        ['位置', esc(shareKeyLabel(shareKey)) + ' / ' + esc(info.path)],
        ['类型', info.isDir ? '目录' : '文件'],
        ['大小', info.isDir ? '-' : humanSize(info.size)],
        ['修改时间', info.mtime ? fmtTime(info.mtime) : '-'],
        ['版本', String(info.version || 0)],
        ['历史版本', String(info.versionCount || 0) + ' 份'],
        ['收藏', info.favorite ? '是' : '否'],
        ['SHA-256', info.hash ? '<code>' + esc(info.hash) + '</code>' : '（未计算）'],
      ];
      let body = '<table class="kv">' + rows.map(r =>
        '<tr><th>' + r[0] + '</th><td>' + r[1] + '</td></tr>').join('') + '</table>';
      if (!info.isDir) {
        body += '<h4>历史版本</h4>';
        if (!versions.length) {
          body += '<p class="muted">暂无历史版本</p>';
        } else {
          body += '<table class="files versions"><thead><tr><th>版本</th><th>大小</th>' +
            '<th>时间</th><th>原因</th><th>操作</th></tr></thead><tbody>';
          for (const v of versions) {
            const dl = '/api/files/versions/download?share=' +
              encodeURIComponent(shareKey) + '&path=' + encodeURIComponent(path) +
              '&version=' + v.version + '&ticket=' +
              encodeURIComponent(state.ticket || '');
            body += '<tr><td>v' + esc(String(v.version)) + '</td>' +
              '<td>' + humanSize(v.size) + '</td>' +
              '<td>' + (v.createdAt ? fmtTime(v.createdAt) : '-') + '</td>' +
              '<td>' + esc(v.reason || '') + '</td><td>' +
              '<a href="' + dl + '">下载</a> ' +
              '<button data-vrestore="' + esc(String(v.version)) + '">恢复</button>' +
              '</td></tr>';
          }
          body += '</tbody></table>';
        }
      }
      const changes = activity.changes || [];
      body += '<h4>最近活动</h4>';
      body += changes.length
        ? '<ul class="activity">' + changes.map(c =>
            '<li>' + esc(fmtTime(c.ts)) + ' · ' + esc(c.op) + ' · ' + esc(c.path) +
            (c.oldPath ? '（原 ' + esc(c.oldPath) + '）' : '') + '</li>').join('') + '</ul>'
        : '<p class="muted">暂无记录</p>';
      const dialogPromise = modalInfo(info.name || '条目详情', body);
      document.querySelectorAll('[data-vrestore]').forEach(btn => btn.onclick = async () => {
        const version = btn.dataset.vrestore;
        if (!(await modalConfirm('恢复到版本 v' + version + '？当前内容会先保存为历史版本。',
                                 { okText: '恢复' }))) return;
        try {
          await api('/api/files/versions/restore?share=' + encodeURIComponent(shareKey) +
                    '&path=' + encodeURIComponent(path), {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ share: shareKey, path, version: Number(version) }),
          });
          const close = document.getElementById('infoClose');
          if (close) close.click();
          refreshFilesView();
        } catch (e) {
          modalInfo('恢复失败', '<p class="error">' + esc(String(e)) + '</p>');
        }
      });
      await dialogPromise;
    } catch (e) {
      modalInfo('读取详情失败', '<p class="error">' + esc(String(e)) + '</p>');
    }
  });
  panel.querySelectorAll('[data-hit-dir]').forEach(b => b.onclick = () => {
    state.filesShare = b.dataset.hitShare;
    state.filesPath = b.dataset.hitDir;
    state.filesSearch = '';
    state.filesList = '';
    state.filesOffset = 0;
    scrollPageTop();
    refreshFilesView();
  });
  const sortSel = panel.querySelector('#filesSort');
  if (sortSel) sortSel.onchange = () => {
    state.filesSort = sortSel.value;
    state.filesOffset = 0;
    refreshFilesView();
  };
  const prevPage = panel.querySelector('#filesPrev');
  if (prevPage) prevPage.onclick = () => {
    state.filesOffset = Math.max(0, state.filesOffset - state.filesLimit);
    refreshFilesView();
  };
  const nextPage = panel.querySelector('#filesNext');
  if (nextPage) nextPage.onclick = () => {
    state.filesOffset += state.filesLimit;
    refreshFilesView();
  };
  panel.querySelectorAll('[data-file]').forEach(f => f.onclick = () => {
    location.href = fileApiUrl('/api/files/download', state.filesShare, f.dataset.file) +
      '&ticket=' + encodeURIComponent(state.ticket || '');
  });
  panel.querySelectorAll('[data-share-root]').forEach(f => f.onclick = () => {
    state.filesShare = f.dataset.shareRoot;
    state.filesPath = '';
    state.filesPathView = false;   // 进入选中的根目录，先显示列表
    scrollPageTop();
    refreshFilesView();
  });
  panel.querySelectorAll('[data-crumb]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    state.filesPath = a.dataset.crumb;
    state.filesList = '';
    state.filesSearch = '';
    state.filesOffset = 0;
    scrollPageTop();
    refreshFilesView();
  });
  panel.querySelectorAll('[data-dir]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    state.filesPath = a.dataset.dir;
    state.filesSearch = '';
    state.filesOffset = 0;
    scrollPageTop();
    refreshFilesView();
  });
  const up = panel.querySelector('#filesUp');
  if (up) up.onclick = () => {
    state.filesPath = parentRel(state.filesPath);
    scrollPageTop();
    refreshFilesView();
  };
  const refresh = panel.querySelector('#filesRefresh');
  if (refresh) refresh.onclick = () => refreshFilesView();
  const pathView = panel.querySelector('#filesPathView');
  if (pathView) pathView.onclick = () => {
    if (state.filesShare === '@private' && state.filesPath === TRASH_PATH) {
      notify('回收站暂不支持网格视图');
      return;
    }
    state.filesPathView = !state.filesPathView;
    refreshFilesView({ reuse: true });     // 只换显示，不重新拉数据
  };

  const mkdir = panel.querySelector('#filesMkdir');
  if (mkdir) mkdir.onclick = async () => {
    const name = await modalPrompt('新目录名称');
    if (!name) return;
    try {
      await api(fileApiUrl('/api/files/mkdir', state.filesShare, joinRel(state.filesPath, name)),
                { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' });
    } catch (e) { notify('创建失败：' + e); }
    refreshFilesView();
  };

  const upload = panel.querySelector('#filesUpload');
  if (upload) upload.onchange = async () => {
    const files = Array.from(upload.files || []);
    if (!files.length) return;
    const result = await uploadFilesWithProgress(files,
      f => fileApiUrl('/api/files/upload', state.filesShare, joinRel(state.filesPath, f.name)));
    if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
    if (state.tab === 'files') refreshFilesView();
  };

  panel.querySelectorAll('[data-rename]').forEach(b => b.onclick = async () => {
    const nn = await modalPrompt('新名称', b.dataset.name);
    if (!nn || nn === b.dataset.name) return;
    try {
      await api(fileApiUrl('/api/files/rename', state.filesShare, b.dataset.rename), {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ newName: nn })
      });
    } catch (e) { notify('重命名失败：' + e); }
    refreshFilesView();
  });
  panel.querySelectorAll('[data-del]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm(`删除「${b.dataset.name}」？目录会连同内容一起删除。`, { danger: true, okText: '删除' }))) return;
    try {
      await api(fileApiUrl('/api/files', state.filesShare, b.dataset.del), { method: 'DELETE' });
    } catch (e) { notify('删除失败：' + e); }
    refreshFilesView();
  });
}

/** 文件页收藏夹（网盘 + 本地文件夹；位置下拉里的「收藏夹」） */
async function renderFavorites(panel, shares) {
  const favTag = state.filesFavTag || '';
  let tags = [];
  let list = { entries: [] };
  try {
    tags = await (await api('/api/favorites/tags?kind=file')).json();
    list = await (await api('/api/files/favorites' +
      (favTag ? '?tag=' + encodeURIComponent(favTag) : ''))).json();
  } catch (e) {
    list = { entries: [], error: String(e) };
  }
  const labelOf = (shareKey) => {
    const hit = (shares || []).find(r => r.key === shareKey);
    if (hit) return hit.label;
    if (String(shareKey).startsWith('mount:')) return '本地文件夹';
    return shareKeyLabel(shareKey);
  };
  let html = '<div class="drive-head">' +
    '<div class="drive-title">' +
      '<span class="drive-glyph">⭐</span>' +
      '<div class="drive-title-text">' +
        '<div class="drive-name">' + filesLocationPicker(shares) + '</div>' +
        '<div class="drive-sub">我的网盘与本地文件夹</div>' +
      '</div>' +
    '</div>' +
    '<div class="drive-actions">' +
      '<button id="filesRefresh" class="ghost" type="button">刷新</button>' +
    '</div>' +
  '</div>' +
  '<div class="drive-bar">' +
    '<div class="drive-crumbs">收藏夹' +
      (favTag === '-' ? ' › 默认' : (favTag ? ' › ' + esc(favTag) : '')) + '</div>' +
    '<div class="drive-tools">' +
      '<label class="albumsel">标签：<select id="filesFavTagSel">' +
        `<option value=""${favTag === '' ? ' selected' : ''}>全部</option>` +
        `<option value="-"${favTag === '-' ? ' selected' : ''}>默认</option>` +
        tags.map(t => `<option value="${esc(t.tag)}"${t.tag === favTag ? ' selected' : ''}>` +
          `${esc(t.tag)}（${t.count}）</option>`).join('') +
      '</select></label>' +
    '</div>' +
  '</div>';

  html += `<p class="muted">收藏夹：${(list.entries || []).length} 条</p>`;
  if (list.error) {
    html += `<p class="error">${esc(list.error)}</p>`;
  } else if (!(list.entries || []).length) {
    html += '<p class="muted">还没有收藏。可在文件行的「⋯」菜单或多选工具栏里收藏。</p>';
  } else {
    html += '<div class="drive-list"><table class="files mount-files">' +
      '<thead><tr><th class="col-name">名称</th><th class="col-loc">位置</th>' +
      '<th class="col-size">大小</th><th class="col-time">修改时间</th>' +
      '<th class="col-acts"></th></tr></thead><tbody>';
    for (const e of list.entries) {
      const icon = e.isDir ? '📁' : '📄';
      const shareKey = e.share || '';
      const isMount = String(shareKey).startsWith('mount:');
      const dl = isMount
        ? mountDownloadUrl(Number(String(shareKey).slice(6)), e.path)
        : fileApiUrl('/api/files/download', shareKey, e.path) +
          '&ticket=' + encodeURIComponent(state.ticket || '');
      html += `<tr><td class="name" data-label="名称">${icon} ${esc(e.name)}</td>` +
        `<td class="loc" data-label="位置">${esc(labelOf(shareKey))} / ${esc(e.path)}${(e.tags && e.tags.length)
          ? '<br><small class="muted">标签：' + esc(e.tags.join(' / ')) + '</small>' : ''}</td>` +
        `<td class="size" data-label="大小">${e.isDir ? '—' : humanSize(e.size)}</td>` +
        `<td class="time" data-label="修改时间">${e.mtime ? fmtTime(e.mtime) : '—'}</td>` +
        `<td class="acts" data-label="操作">` +
          (e.isDir
            ? `<button data-hit-dir="${esc(e.path)}" data-hit-share="${esc(shareKey)}">打开</button>`
            : `<a class="btn" href="${esc(dl)}" download>下载</a>`) +
          ` <button data-detail="${esc(e.path)}" data-detail-share="${esc(shareKey)}">详情</button>` +
          ` <button data-fav="${esc(e.path)}" data-fav-share="${esc(shareKey)}"` +
            ` data-fav-on="1">取消收藏</button>` +
        `</td></tr>`;
    }
    html += '</tbody></table></div>';
  }
  panel.innerHTML = html;
  bindFilesLocation(panel, shares);
  bindFiles(panel, false);
  const tagSel = panel.querySelector('#filesFavTagSel');
  if (tagSel) tagSel.onchange = () => {
    state.filesFavTag = tagSel.value;
    refreshFilesView({ reuse: true });
  };
}

/** 批次名 YYYYmmdd-HHMMSS → 可读时间 */
function fmtTrashTs(ts) {
  const s = String(ts);
  if (s.length !== 14) return s;
  return `${s.slice(0,4)}-${s.slice(4,6)}-${s.slice(6,8)} ${s.slice(8,10)}:${s.slice(10,12)}:${s.slice(12,14)}`;
}

/*==================== 离线下载（文件页入口） ====================*/

const DL_STATUS_TEXT = {
  queued: '排队中', fetching_metadata: '解析元数据', downloading: '下载中',
  paused: '已暂停', moving: '落位中', done: '已完成', failed: '失败',
  cancelled: '已取消'
};
const dlStatusText = (s) => DL_STATUS_TEXT[s] || s || '';

let dlTasksTimer = 0;

/* 任务列表视图状态（筛选/排序/分页，服务端排序与分页） */
const dlView = { status: '', rootKey: '', search: '',
                 sort: 'created', order: 'desc', limit: 200, offset: 0, total: 0 };
const dlSel = {};               // 勾选的任务 id → true（批量操作）

const DL_STATUS_FILTERS = [
  ['', '全部状态'], ['queued', '排队中'], ['fetching_metadata', '解析元数据'],
  ['downloading', '下载中'], ['paused', '已暂停'], ['moving', '落位中'],
  ['done', '已完成'], ['failed', '失败'], ['cancelled', '已取消']
];
function dlListQuery() {
  const params = new URLSearchParams();
  // 状态/位置/搜索过滤在前端做（左侧栏需要各状态的计数），后端只负责排序与分页
  params.set('sort', dlView.sort);
  params.set('order', dlView.order);
  params.set('limit', String(dlView.limit));
  params.set('offset', String(dlView.offset));
  return '/api/downloads?' + params.toString();
}

/** 任务行归类到侧栏状态桶（含转存/上传任务的近似归并） */
function dlTaskBucket(t) {
  if (t.kind !== 'dl') {
    if (t.state === 'failed') return 'failed';
    if (t.state === 'done') return 'done';
    return 'downloading';
  }
  return t.status || '';
}

function closeDownloadModal(id) {
  const el = document.getElementById(id);
  if (!el) return;
  if (el.__escHandler) {
    document.removeEventListener('keydown', el.__escHandler);
    el.__escHandler = null;
  }
  el.style.display = 'none';
  if (el.parentNode) el.parentNode.removeChild(el);
  // BT 下载页还挂在页面上时保留自动刷新定时器（容器空转由刷新函数自身守卫）
  if (id === 'downloadTasksDialog' && dlTasksTimer
      && !document.getElementById('dlTaskBody')) {
    clearInterval(dlTasksTimer);
    dlTasksTimer = 0;
  }
  openModalCount = Math.max(0, openModalCount - 1);
}

function openDownloadModal(dlg, id) {
  dlg.id = id;
  dlg.className = 'modal';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  openModalCount++;
  dlg.addEventListener('click', (e) => { if (e.target === dlg) closeDownloadModal(id); });
}

/** 文件页当前共享/路径 → 离线下载目标根 key。 */
function dlRootForCurrent() {
  if (String(state.filesShare).startsWith('mount:')) return state.filesShare;
  return '@private';                    // 网盘（share 为空或 @private）
}

/** 云端文件/目录辅助：下载根 key → 列目录 / 下载 URL（与 createMountDirPicker 同口径） */
function cloudRootListUrl(root, path) {
  const key = String((root && root.key) || '');
  if (key.startsWith('mount:'))
    return mountApiUrl('/api/mounts/list', key.slice(6), path || '');
  const share = key.startsWith('share:') ? key.slice(6) : '';
  return fileApiUrl('/api/files', share, path || '');
}

function cloudRootDownloadUrl(root, rel) {
  const key = String((root && root.key) || '');
  if (key.startsWith('mount:'))
    return mountApiUrl('/api/mounts/download', key.slice(6), rel || '');
  const share = key.startsWith('share:') ? key.slice(6) : '';
  return fileApiUrl('/api/files/download', share, rel || '');
}

function arrayBufferToBase64(buf) {
  const bytes = new Uint8Array(buf);
  let binary = '';
  for (let i = 0; i < bytes.length; i += 0x8000)
    binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
  return btoa(binary);
}

async function fetchCloudFileBase64(sel) {
  const res = await api(sel.url);
  const buf = await res.arrayBuffer();
  return arrayBufferToBase64(buf);
}

/** 云端文件选择弹窗（浏览下载根位置；accept 传扩展名如 '.torrent' 只列匹配文件）。 */
function pickCloudFile(opts = {}) {
  return new Promise((resolve) => {
    const roots = (opts.roots || []).slice();
    if (!roots.length) { notify('没有可用的云端位置'); resolve(null); return; }
    let root = roots[0];
    let cur = '';
    const accept = String(opts.accept || '').toLowerCase();
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    dlg.innerHTML =
      '<div class="modal-box wide mount-picker cloud-file-picker">' +
        '<h3>' + esc(opts.title || '选择云端文件') + '</h3>' +
        '<div class="picker-row"><label>位置</label><select id="cfRoot">' +
          roots.map(r => `<option value="${esc(r.key)}">${esc(r.label || r.key)}</option>`).join('') +
        '</select></div>' +
        '<div class="picker-crumb" id="cfCrumb"></div>' +
        '<div class="picker-list cloud-file-list" id="cfList"></div>' +
        '<p id="cfError" class="error"></p>' +
        '<div class="modal-actions">' +
          '<button id="cfUp" type="button">上级</button>' +
          '<button id="cfRefresh" type="button">刷新</button>' +
          '<span style="flex:1"></span>' +
          '<button id="cfCancel" type="button">取消</button>' +
        '</div>' +
      '</div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    openModalCount++;
    const listEl = dlg.querySelector('#cfList');
    const errEl = dlg.querySelector('#cfError');
    const crumbEl = dlg.querySelector('#cfCrumb');
    let closed = false;
    const close = (val) => {
      if (closed) return;
      closed = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(val);
    };
    const onKey = (e) => { if (e.key === 'Escape') { e.stopPropagation(); close(null); } };
    document.addEventListener('keydown', onKey);
    const renderCrumb = () => {
      const parts = String(cur || '').split('/').filter(Boolean);
      let html = `<a href="#" data-cfcrumb="">${esc(root.label || root.key)}</a>`;
      let acc = '';
      parts.forEach(part => {
        acc = acc ? acc + '/' + part : part;
        html += '<span class="sep">›</span><a href="#" data-cfcrumb="' + esc(acc) + '">' +
          esc(part) + '</a>';
      });
      crumbEl.innerHTML = html;
      crumbEl.querySelectorAll('[data-cfcrumb]').forEach(a =>
        a.onclick = (e) => { e.preventDefault(); load(a.dataset.cfcrumb); });
    };
    const load = async (p) => {
      cur = p || '';
      errEl.textContent = '';
      renderCrumb();
      listEl.innerHTML = '<p class="muted">加载中…</p>';
      let data;
      try { data = await (await api(cloudRootListUrl(root, cur))).json(); }
      catch (e) { errEl.textContent = '读取目录失败：' + e; listEl.innerHTML = ''; return; }
      if (data.error) { errEl.textContent = data.error; listEl.innerHTML = ''; return; }
      const entries = (data.entries || []).slice().sort((a, b) => {
        if (!!a.isDir !== !!b.isDir) return a.isDir ? -1 : 1;
        return String(a.name || '').localeCompare(String(b.name || ''), 'zh-CN');
      });
      const visible = entries.filter(e => e.isDir || !accept ||
        String(e.name || '').toLowerCase().endsWith(accept));
      if (!visible.length) {
        listEl.innerHTML = '<p class="muted">' +
          (accept ? '该目录下没有匹配的文件' : '目录为空') + '</p>';
        return;
      }
      listEl.innerHTML = visible.map(e => {
        const rel = joinRel(cur, e.name);
        return `<button type="button" class="picker-dir cloud-file-item" data-cfrel="${esc(rel)}"` +
          ` data-cfdir="${e.isDir ? '1' : ''}">` +
          (e.isDir ? '📁 ' : '📄 ') + esc(e.name) +
          (!e.isDir ? ` <small class="muted">${humanSize(e.size || 0)}</small>` : '') +
          '</button>';
      }).join('');
      listEl.querySelectorAll('[data-cfrel]').forEach(b => b.onclick = () => {
        const rel = b.dataset.cfrel;
        if (b.dataset.cfdir) { load(rel); return; }
        close({ rootKey: root.key, path: rel, name: rel.split('/').pop(),
                url: cloudRootDownloadUrl(root, rel) });
      });
    };
    dlg.querySelector('#cfRoot').value = root.key;
    dlg.querySelector('#cfRoot').onchange = (e) => {
      root = roots.find(r => r.key === e.target.value) || roots[0];
      load('');
    };
    dlg.querySelector('#cfUp').onclick = () => {
      const parts = String(cur || '').split('/').filter(Boolean);
      parts.pop();
      load(parts.join('/'));
    };
    dlg.querySelector('#cfRefresh').onclick = () => load(cur);
    dlg.querySelector('#cfCancel').onclick = () => close(null);
    dlg.onclick = (e) => { if (e.target === dlg) close(null); };
    load('');
  });
}

async function openDownloadDialog() {
  let info;
  try { info = await (await api('/api/downloads/roots')).json(); }
  catch (e) { notify('离线下载不可用：' + e); return; }
  state.downloadInfo = info;
  const allRoots = (info && info.roots) || [];
  const roots = allRoots.filter(r => r.writable !== false);
  const readOnlyRoots = allRoots.filter(r => r.writable === false);
  if (!info || !info.enabled || !info.engineReady || !roots.length) {
    const names = readOnlyRoots.map(r => r.label).filter(Boolean).join('、');
    notify('离线下载未启用或没有可写目标位置' +
      (names ? '（' + names + ' 为只读）' : ''));
    return;
  }
  const preferred = dlRootForCurrent();
  const hasPreferred = roots.some(r => r.key === preferred);
  const defaultRoot = hasPreferred ? preferred : roots[0].key;
  const defaultPath = hasPreferred ? (state.filesPath || '') : '';
  const hasWritableLocal = roots.some(r => String(r.key).startsWith('mount:'));
  const readOnlyNames = readOnlyRoots.map(r => r.label).filter(Boolean).join('、');
  const rootOptions = allRoots.map(r => {
    const ro = r.writable === false;
    const local = String(r.key).startsWith('mount:');
    const free = (!ro && r.freeBytes !== undefined && r.freeBytes !== null)
      ? ' · 剩余 ' + humanSize(r.freeBytes) : '';
    return '<option value="' + esc(r.key) + '"' + (ro ? ' disabled' : '') +
      (r.key === defaultRoot ? ' selected' : '') + '>' +
      esc(r.label) +
      (ro ? ' · 只读，不可写入' : esc(free)) + '</option>';
  }).join('');
  const localHint = readOnlyRoots.length
    ? '<p class="picker-note muted">' + esc(readOnlyNames) +
      ' 为只读位置，不能作为保存目标；可把其中不含网盘数据的' +
      '可写子目录单独登记为本地文件夹。</p>'
    : (!hasWritableLocal
      ? '<p class="picker-note muted">没有可写的本地文件夹；' +
        '可在「存储」页添加并授权后出现在这里。</p>'
      : '');
  const canImport = info.bt && isAdmin();

  const dlg = document.createElement('div');
  dlg.innerHTML =
    '<div class="modal-box wide download-dialog">' +
      '<div class="dl-create-tabs" role="tablist">' +
        '<button type="button" class="dl-create-tab active" data-dltab="download">下载</button>' +
        '<button type="button" class="dl-create-tab" data-dltab="import">导入</button>' +
      '</div>' +
      '<div class="dl-pane" data-dlpane="download">' +
        '<div class="dl-source">' +
          '<label>下载地址（HTTP/HTTPS 直链或 magnet 磁力）' +
            '<textarea id="dlSource" rows="3" ' +
              'placeholder="https://example.com/file.iso 或 magnet:?xt=urn:btih:..."></textarea>' +
          '</label>' +
          '<div class="dl-file-row">' +
            '<label class="dl-file-btn">📄 本地种子' +
              '<input id="dlTorrent" type="file" accept=".torrent,application/x-bittorrent" hidden>' +
            '</label>' +
            '<button id="dlCloudTorrent" type="button" class="dl-file-btn">☁ 云端种子</button>' +
            '<span id="dlTorrentName" class="muted">未选择 .torrent</span>' +
          '</div>' +
          '<div class="dl-opts dl-bt-flags">' +
            '<label title="勾选后为多文件种子在保存位置创建同名文件夹；取消则直接保存到所选目录">' +
              '<input id="dlCreateFolder" type="checkbox" checked> 创建文件夹来保存文件</label>' +
            '<label title="目标目录已有部分文件时继续下载；取消则忽略已有文件从 0 重新下载">' +
              '<input id="dlResume" type="checkbox" checked> 继续下载已有部分文件</label>' +
          '</div>' +
        '</div>' +
        '<label class="transfer-root">保存到' +
          '<select id="dlDestRoot">' + rootOptions + '</select>' +
        '</label>' +
        localHint +
        '<div class="transfer-browse">' +
          '<div class="transfer-pathbar">' +
            '<button id="dlUp" class="icon-btn" type="button" title="上一级">↑</button>' +
            '<div class="transfer-crumbs" id="dlCrumb"></div>' +
            '<button id="dlRefresh" class="icon-btn" type="button" title="刷新">⟳</button>' +
          '</div>' +
          '<div class="transfer-list" id="dlList"></div>' +
        '</div>' +
        '<p class="transfer-current" id="dlCurrent"></p>' +
        '<details class="dl-more">' +
          '<summary>下载选项（限速 / 做种 / 高级）</summary>' +
          '<div class="dl-opts">' +
            '<label><input id="dlPaused" type="checkbox"> 添加后暂停</label>' +
            '<label><input id="dlSequential" type="checkbox"> 顺序下载（BT）</label>' +
            '<label><input id="dlSeed" type="checkbox"> 完成后继续做种</label>' +
            '<label>分享率上限 <input id="dlSeedRatio" type="number" min="0" step="0.1" ' +
            'placeholder="全局"></label>' +
            '<label>时间上限 <input id="dlSeedTime" type="number" min="0" ' +
            'placeholder="全局"> 分钟</label>' +
          '</div>' +
          '<div class="dl-opts">' +
            '<label>下载限速 <input id="dlDownLimit" type="number" min="0" ' +
            'placeholder="0=不限"> KB/s</label>' +
            '<label>上传限速 <input id="dlUpLimit" type="number" min="0" ' +
            'placeholder="0=不限"> KB/s</label>' +
          '</div>' +
          '<div class="dl-opts dl-advanced">' +
            '<label>User-Agent <input id="dlUserAgent" type="text" maxlength="256" ' +
            'placeholder="留空=默认"></label>' +
            '<label>Referer <input id="dlReferer" type="text" maxlength="1024" ' +
            'placeholder="留空=不发送"></label>' +
            '<label>SHA-256 <input id="dlSha256" type="text" maxlength="64" ' +
            'placeholder="64 位 hex，留空=不校验"></label>' +
          '</div>' +
        '</details>' +
        '<p id="dlError" class="error"></p>' +
        '<div class="modal-actions">' +
          '<button class="dl-cancel-btn" type="button">取消</button>' +
          '<button id="dlSubmit" type="button" class="primary" disabled>开始下载</button>' +
        '</div>' +
      '</div>' +
      '<div class="dl-pane" data-dlpane="import" hidden>' +
        (canImport
          ? '<div class="dl-import">' +
              '<p class="picker-note muted">选择已下载的数据目录，直接在原目录继续下载（不移动文件）。' +
              '导入前请先退出下载工具。目录中若有下载工具备份的种子会列出；没有时可指定云端种子或磁力地址。</p>' +
              '<div class="dl-import-apps" id="impApps"><span class="muted">正在检测本机下载工具…</span></div>' +
              '<div class="dl-file-row">' +
                '<input id="impDir" type="text" class="dl-qb-dir" ' +
                  'placeholder="云端目录（例如 /media/wll/downloads）">' +
                '<button id="impPickDir" type="button" class="dl-file-btn">☁ 选择目录</button>' +
                '<button id="impScan" type="button" class="dl-file-btn">扫描</button>' +
              '</div>' +
              '<div id="impList"></div>' +
              '<div class="dl-file-row">' +
                '<button id="impPickTorrent" type="button" class="dl-file-btn">☁ 云端种子</button>' +
                '<span id="impTorrentName" class="muted">可选 .torrent（目录无备份种子时）</span>' +
              '</div>' +
              '<label>或磁力地址' +
                '<textarea id="impMagnet" rows="2" placeholder="magnet:?xt=urn:btih:..."></textarea>' +
              '</label>' +
              '<div class="dl-file-row" id="impActions" hidden>' +
                '<span id="impCount" class="muted" style="flex:1"></span>' +
                '<button id="impImportBtn" type="button" class="dl-file-btn">导入所选（原地继续下载）</button>' +
              '</div>' +
              '<p id="impError" class="error"></p>' +
              '<div class="modal-actions">' +
                '<button class="dl-cancel-btn" type="button">取消</button>' +
                '<button id="impSubmit" type="button" class="primary">开始导入</button>' +
              '</div>' +
            '</div>'
          : '<p class="muted">导入功能需要管理员权限并启用 BT 引擎。</p>' +
            '<div class="modal-actions"><button class="dl-cancel-btn" type="button">关闭</button></div>') +
      '</div>' +
    '</div>';

  openDownloadModal(dlg, 'downloadCreateDialog');
  const closeDialog = () => closeDownloadModal('downloadCreateDialog');
  dlg.querySelectorAll('.dl-cancel-btn').forEach(b => b.onclick = closeDialog);
  dlg.querySelectorAll('.dl-create-tab').forEach(tab => tab.onclick = () => {
    const name = tab.dataset.dltab;
    dlg.querySelectorAll('.dl-create-tab').forEach(t => t.classList.toggle('active', t === tab));
    dlg.querySelectorAll('.dl-pane').forEach(p => { p.hidden = p.dataset.dlpane !== name; });
  });

  // ================= 下载 tab =================
  const submitEl = dlg.querySelector('#dlSubmit');
  const errorEl = dlg.querySelector('#dlError');
  const picker = createMountDirPicker({
    roots,
    rootKey: defaultRoot,
    path: defaultPath,
    listEl: dlg.querySelector('#dlList'),
    crumbEl: dlg.querySelector('#dlCrumb'),
    upEl: dlg.querySelector('#dlUp'),
    currentEl: dlg.querySelector('#dlCurrent'),
    onBusy: (busy) => { submitEl.disabled = busy; },
    onError: (msg) => { errorEl.textContent = msg; },
  });
  dlg.querySelector('#dlDestRoot').onchange = (e) => picker.setRoot(e.target.value);
  dlg.querySelector('#dlRefresh').onclick = () => picker.reload();

  const torrentEl = dlg.querySelector('#dlTorrent');
  const torrentNameEl = dlg.querySelector('#dlTorrentName');
  const sourceEl = dlg.querySelector('#dlSource');
  let cloudTorrent = null;
  const setTorrentLabel = () => {
    const f = torrentEl.files[0];
    if (f) torrentNameEl.textContent = f.name;
    else if (cloudTorrent) torrentNameEl.textContent = '☁ ' + cloudTorrent.name;
    else torrentNameEl.textContent = '未选择 .torrent';
  };
  torrentEl.onchange = () => {
    cloudTorrent = null;
    setTorrentLabel();
    if (torrentEl.files[0]) sourceEl.value = '';
  };
  sourceEl.oninput = () => {
    if (sourceEl.value.trim()) {
      torrentEl.value = '';
      cloudTorrent = null;
      setTorrentLabel();
    }
  };
  dlg.querySelector('#dlCloudTorrent').onclick = async () => {
    const sel = await pickCloudFile({ roots: allRoots, title: '选择云端种子文件', accept: '.torrent' });
    if (!sel) return;
    cloudTorrent = sel;
    torrentEl.value = '';
    sourceEl.value = '';
    setTorrentLabel();
  };
  submitEl.onclick = async () => {
    errorEl.textContent = '';
    const source = sourceEl.value.trim();
    const torrentFile = torrentEl.files[0];
    if (!source && !torrentFile && !cloudTorrent) {
      errorEl.textContent = '请填写下载地址、选择种子文件或使用云端种子';
      return;
    }
    if (!picker.root) {
      errorEl.textContent = '请选择保存位置';
      return;
    }
    const payload = {
      dest: { root: picker.root.key, path: picker.path },
      paused: dlg.querySelector('#dlPaused').checked,
      sequential: dlg.querySelector('#dlSequential').checked,
      seedAfterComplete: dlg.querySelector('#dlSeed').checked,
      downloadLimit: Math.max(0, Number(dlg.querySelector('#dlDownLimit').value || 0)) * 1024,
      uploadLimit: Math.max(0, Number(dlg.querySelector('#dlUpLimit').value || 0)) * 1024
    };
    const seedRatioText = dlg.querySelector('#dlSeedRatio').value.trim();
    const seedTimeText = dlg.querySelector('#dlSeedTime').value.trim();
    if (seedRatioText !== '')
      payload.seedRatioLimit = Math.max(0, Number(seedRatioText));
    if (seedTimeText !== '')
      payload.seedTimeLimit = Math.max(0, Number(seedTimeText)) * 60;
    const userAgent = dlg.querySelector('#dlUserAgent').value.trim();
    const referer = dlg.querySelector('#dlReferer').value.trim();
    const sha256 = dlg.querySelector('#dlSha256').value.trim().toLowerCase();
    if (userAgent) payload.userAgent = userAgent;
    if (referer) payload.referer = referer;
    if (sha256) {
      if (!/^[0-9a-f]{64}$/.test(sha256)) {
        errorEl.textContent = 'SHA-256 必须是 64 位十六进制';
        return;
      }
      payload.sha256 = sha256;
    }
    try {
      if (torrentFile) {
        payload.kind = 'bt';
        payload.source = '';
        payload.torrent = await new Promise((resolve, reject) => {
          const reader = new FileReader();
          reader.onload = () => resolve(String(reader.result).split(',')[1] || '');
          reader.onerror = () => reject(new Error('读取种子文件失败'));
          reader.readAsDataURL(torrentFile);
        });
      } else if (cloudTorrent) {
        payload.kind = 'bt';
        payload.source = '';
        submitEl.textContent = '读取云端种子…';
        payload.torrent = await fetchCloudFileBase64(cloudTorrent);
      } else if (/^magnet:\?/i.test(source)) {
        payload.kind = 'bt';
        payload.source = source;
      } else {
        payload.kind = 'http';
        payload.source = source;
      }
      if (payload.kind === 'bt') {
        payload.direct = true;
        payload.createFolder = dlg.querySelector('#dlCreateFolder').checked;
        payload.resume = dlg.querySelector('#dlResume').checked;
      }
      submitEl.disabled = true;
      submitEl.textContent = '提交中…';
      await api('/api/downloads', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      closeDialog();
      notify('已加入下载队列');
      openDownloadTasks();
    } catch (e) {
      errorEl.textContent = String(e);
      submitEl.disabled = false;
      submitEl.textContent = '开始下载';
    }
  };

  // ================= 导入 tab =================
  if (canImport) {
    const impDir = dlg.querySelector('#impDir');
    const impList = dlg.querySelector('#impList');
    const impError = dlg.querySelector('#impError');
    const impCount = dlg.querySelector('#impCount');
    const impActions = dlg.querySelector('#impActions');
    const impImportBtn = dlg.querySelector('#impImportBtn');
    const impSubmit = dlg.querySelector('#impSubmit');
    const impTorrentName = dlg.querySelector('#impTorrentName');
    const impMagnet = dlg.querySelector('#impMagnet');
    let scanDataDir = '';
    let selectedKeys = [];
    let impTorrent = null;

    const setImpTorrentLabel = () => {
      impTorrentName.textContent = impTorrent ? ('☁ ' + impTorrent.name)
        : '可选 .torrent（目录无备份种子时）';
    };
    const selectedCount = () => selectedKeys.length;
    const updateImportButtons = () => {
      impCount.textContent = '已选 ' + selectedKeys.length + ' 项';
      impActions.hidden = !selectedKeys.length;
      impImportBtn.disabled = !selectedKeys.length;
    };
    const renderImportItems = (items, dirText) => {
      scanDataDir = '';
      selectedKeys = [];
      if (!dirText) {
        impList.innerHTML = '';
        updateImportButtons();
        return;
      }
      const usable = (items || []).filter(it => !it.error);
      if (!items || !items.length) {
        impList.innerHTML = '<p class="muted">该目录下没有下载工具备份的种子文件，可在下方选择云端种子或填写磁力地址。</p>';
        updateImportButtons();
        return;
      }
      impList.innerHTML = '<div class="dl-qb-table">' + items.map(it => {
        const pct = it.totalBytes > 0
          ? Math.min(100, Math.round((it.haveBytes || 0) / it.totalBytes * 100)) : 0;
        const info = it.error
          ? `<span class="error">${esc(it.error)}</span>`
          : `<label class="qb-pick"><input type="checkbox" data-impkey="${esc(it.hash)}" checked> ` +
            (it.hasResume ? `${pct}% · ` : '') + humanSize(it.totalBytes) + '</label>';
        return '<div class="qb-row">' +
          `<label class="qb-name">${esc(it.name || it.hash)}</label>` +
          `<span class="qb-meta">${info}<small class="muted" title="${esc(it.savePath || '')}">` +
          `${esc(it.savePath || '')}</small></span></div>`;
      }).join('') + '</div>';
      selectedKeys = usable.map(it => it.hash);
      impList.querySelectorAll('input[data-impkey]').forEach(box => {
        box.onchange = () => {
          const key = box.dataset.impkey;
          if (box.checked && !selectedKeys.includes(key)) selectedKeys.push(key);
          if (!box.checked) selectedKeys = selectedKeys.filter(k => k !== key);
          updateImportButtons();
        };
      });
      updateImportButtons();
    };
    const scanImport = async (body) => {
      impError.textContent = '';
      impList.innerHTML = '<p class="muted">扫描中…</p>';
      const data = await (await api('/api/downloads/import/scan', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body)
      })).json();
      if (data.dir) impDir.value = data.dir;
      scanDataDir = data.dataDir || '';
      renderImportItems(data.items || [], impDir.value.trim());
      setImpTorrentLabel();
    };
    // 应用按钮：直接扫描各下载工具默认目录，列出其任务
    (async () => {
      let apps = [];
      try { apps = (await (await api('/api/downloads/import/apps')).json()).apps || []; }
      catch (e) { apps = []; }
      const box = dlg.querySelector('#impApps');
      if (!box) return;
      if (!apps.length) { box.innerHTML = ''; return; }
      box.innerHTML = '<span class="muted">快捷导入：</span>' + apps.map(a =>
        `<button type="button" class="dl-file-btn imp-app-btn" data-app="${esc(a.id)}"` +
        ` ${a.available ? '' : 'disabled'} title="${a.available ? esc(a.dir) : '未检测到数据目录'}">` +
        esc(a.name) + '</button>').join('');
      box.querySelectorAll('[data-app]').forEach(b => b.onclick = async () => {
        try { await scanImport({ app: b.dataset.app }); }
        catch (e) { impError.textContent = '读取失败：' + e; impList.innerHTML = ''; }
      });
    })();
    dlg.querySelector('#impPickDir').onclick = async () => {
      const picked = await openFsPicker({ title: '选择云端目录', start: impDir.value.trim() });
      if (picked == null) return;
      impDir.value = picked;
      try { await scanImport({ dir: picked }); }
      catch (e) { impError.textContent = '扫描失败：' + e; impList.innerHTML = ''; }
    };
    dlg.querySelector('#impScan').onclick = async () => {
      const dir = impDir.value.trim();
      if (!dir) { impError.textContent = '请先选择云端目录'; return; }
      try { await scanImport({ dir }); }
      catch (e) { impError.textContent = '扫描失败：' + e; impList.innerHTML = ''; }
    };
    dlg.querySelector('#impPickTorrent').onclick = async () => {
      const sel = await pickCloudFile({ roots: allRoots, title: '选择云端种子文件', accept: '.torrent' });
      if (!sel) return;
      impTorrent = sel;
      impMagnet.value = '';
      setImpTorrentLabel();
    };
    impMagnet.oninput = () => {
      if (impMagnet.value.trim()) { impTorrent = null; setImpTorrentLabel(); }
    };
    const doImport = async () => {
      impError.textContent = '';
      const dir = impDir.value.trim();
      const magnet = impMagnet.value.trim();
      if (!dir) { impError.textContent = '请先选择云端目录'; return; }
      if (!selectedKeys.length && !impTorrent && !magnet) {
        impError.textContent = '没有可导入的任务：请选择目录中的备份种子，或指定云端种子/磁力地址';
        return;
      }
      if (magnet && !/^magnet:\?/i.test(magnet)) {
        impError.textContent = '磁力链接格式不正确';
        return;
      }
      const payload = { dir, dataDir: scanDataDir || '', hashes: selectedKeys.slice() };
      try {
        if (impTorrent && !selectedKeys.length) {
          impImportBtn.textContent = '读取云端种子…';
          payload.torrent = await fetchCloudFileBase64(impTorrent);
        }
        if (magnet && !selectedKeys.length) payload.source = magnet;
      } catch (e) {
        impImportBtn.textContent = '导入所选（原地继续下载）';
        impError.textContent = '读取云端种子失败：' + e;
        return;
      }
      const buttons = [impImportBtn, impSubmit];
      buttons.forEach(b => b.disabled = true);
      try {
        const resp = await (await api('/api/downloads/import', {
          method: 'POST', headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(payload)
        })).json();
        const results = resp.results || [];
        const okN = results.filter(r => r.ok).length;
        const fail = results.filter(r => !r.ok);
        if (fail.length) {
          impError.textContent = '成功 ' + okN + ' 项；失败：' +
            fail.map(r => (r.name || r.hash || '') + '（' + r.error + '）').join('、');
          buttons.forEach(b => { b.disabled = false; });
          impImportBtn.textContent = '导入所选（原地继续下载）';
          return;
        }
        closeDialog();
        notify('已导入 ' + okN + ' 个下载任务');
        openDownloadTasks();
      } catch (e) {
        impError.textContent = '导入失败：' + e;
        buttons.forEach(b => { b.disabled = false; });
        impImportBtn.textContent = '导入所选（原地继续下载）';
      }
    };
    impImportBtn.onclick = doImport;
    impSubmit.onclick = doImport;
    updateImportButtons();
  }

  await picker.load(defaultPath);
}

function dlActionButtons(t) {
  const id = t.id;
  let html = '';
  // 「取消」已并入「删除」：删除同样会停止下载并清理暂存，且顺带移除记录
  if (t.status === 'downloading' || t.status === 'fetching_metadata' ||
      t.status === 'queued') {
    html += `<button data-dl-act="pause" data-id="${id}">暂停</button> `;
  } else if (t.status === 'paused') {
    html += `<button data-dl-act="resume" data-id="${id}">继续</button> `;
  } else if (t.status === 'failed') {
    html += `<button data-dl-act="retry" data-id="${id}">重试</button> `;
  }
  html += `<button data-dl-act="del" data-id="${id}">删除</button>`;
  if (t.finalPath) {
    html += ` <button class="danger" data-dl-act="deldata" data-id="${id}">删数据</button>`;
  }
  return html;
}

function fmtEta(seconds) {
  const s = Math.max(0, Math.round(seconds));
  if (s < 60) return s + ' 秒';
  if (s < 3600) return Math.floor(s / 60) + ' 分 ' + (s % 60) + ' 秒';
  return Math.floor(s / 3600) + ' 小时 ' + Math.floor((s % 3600) / 60) + ' 分';
}

/** 转存任务（挂载 → Linas）：与离线下载共用一张表，只提供数据 */
async function fetchSaveTasks() {
  try {
    return (await (await api('/api/mounts/save/tasks')).json()).tasks || [];
  } catch (e) {
    return [];
  }
}

/** 选中文件口径的百分比：千分位去尾（不四舍五入），未完成绝不显示 100% */
function dlPct(done, total) {
  done = Number(done) || 0;
  total = Number(total) || 0;
  if (total <= 0 || done <= 0) return 0;
  if (done >= total) return 100;
  return Math.floor(done * 1000 / total) / 10;   // 0.1% 步进去尾
}
function dlPctText(pct) { return pct >= 100 ? '100%' : pct.toFixed(1) + '%'; }

/** 统一任务行：类型 / 任务 / 状态 / 进度 / 操作（文件页同款小按钮）。
 *  固定行高 + 单行省略：显示不全的文字悬浮 title 看全文。 */
function taskRowHtml(t) {
  const isDl = t.kind === 'dl';
  const pct = isDl
    ? dlPct(t.downloadedBytes, t.totalBytes)
    : (t.totalBytes > 0
        ? Math.min(100, Math.floor((t.doneBytes || 0) / t.totalBytes * 100)) : 0);
  const totalTxt = t.totalBytes > 0 ? humanSize(t.totalBytes) : '—';
  const doneTxt = isDl ? humanSize(t.downloadedBytes || 0) : humanSize(t.doneBytes || 0);
  const sizeTxt = `${doneTxt} / ${totalTxt}`;
  const status = isDl
    ? dlStatusText(t.status)
    : ({ running: t.kind === 'push' ? '上传中' : '转存中',
         done: '已完成', failed: '失败' }[t.state] || t.state);
  const kind = isDl ? '离线下载' : (t.kind === 'push' ? '上传' : '转存');
  const name = isDl ? (t.name || ('任务 ' + t.id)) : (t.name || '');
  const path = isDl
    ? `${t.destRoot || ''}${t.destPath ? ' / ' + t.destPath : ''}`
    : `${t.source || ''}${t.target ? ' → ' + t.target : ''}`;
  const speedCell = isDl
    ? `↓ ${humanSize(t.downloadRate || 0)}/s` +
      (t.uploadRate ? `<br>↑ ${humanSize(t.uploadRate)}/s` : '')
    : '—';
  const speedTitle = isDl
    ? `↓ ${humanSize(t.downloadRate || 0)}/s` +
      (t.uploadRate ? ` ↑ ${humanSize(t.uploadRate)}/s` : '')
    : '—';
  const selectCell = isDl
    ? `<input type="checkbox" data-dlsel="${t.id}"${dlSel[t.id] ? ' checked' : ''}>`
    : '<span class="muted">—</span>';
  const ratioTxt = isDl && t.ratio ? (t.ratio / 1000).toFixed(2) : '—';
  return `<tr${isDl ? ` data-dlid="${t.id}"` : ''}` +
    `${dlDetailId === String(t.id) ? ' class="dl-selected"' : ''}>` +
    `<td class="col-sel" data-label="选择">${selectCell}</td>` +
    `<td class="size" data-label="类型" title="${esc(kind)}">${kind}</td>` +
    `<td class="name" data-label="任务">` +
      `<div class="ell" title="${esc(name)}">${esc(name)}</div>` +
      `<small class="ell muted" title="${esc(path)}">${esc(path)}</small></td>` +
    `<td class="ell" data-label="状态" title="${esc(status + (t.error ? ' · ' + t.error : ''))}">` +
      `<span data-dl-status>${esc(status)}</span></td>` +
    `<td class="size ell" data-label="大小" title="${esc(sizeTxt)}">${esc(sizeTxt)}</td>` +
    `<td class="col-rate ell" data-label="速度" title="${esc(speedTitle)}">${speedCell}</td>` +
    `<td class="ell" data-label="分享率" title="${esc(ratioTxt)}">${esc(ratioTxt)}</td>` +
    `<td data-label="进度"><div class="dl-prog" title="${dlPctText(pct)}">` +
      `<div class="dl-bar"><span style="width:${pct}%"></span></div>` +
      `<small data-dl-nums>${dlPctText(pct)}</small></div></td>` +
    `<td class="acts" data-label="操作">${isDl ? dlActionButtons(t) : ''}</td></tr>`;
}

async function refreshDownloadTasks() {
  const body = document.getElementById('dlTaskBody');
  if (!body) return;
  let data = { tasks: [] };
  try {
    data = await (await api(dlListQuery())).json();
  } catch (e) {
    body.innerHTML = `<p class="error">${esc(String(e))}</p>`;
    return;
  }
  dlView.total = Number(data.total) || 0;
  const saveTasks = await fetchSaveTasks();
  const all = [
    ...(data.tasks || []).map(t => ({ ...t, kind: 'dl' })),
    ...saveTasks.map(t => ({ ...t, kind: t.kind === 'push' ? 'push' : 'save' })),
  ];
  const sortVal = (t, key) => {
    if (key === 'name') return String(t.name || '').toLowerCase();
    if (key === 'progress') return t.progress || 0;
    if (key === 'size') return t.totalBytes || 0;
    if (key === 'rate') return (t.downloadRate || 0) + (t.uploadRate || 0);
    if (key === 'status') return t.status || '';
    if (key === 'created') return t.createdAt || 0;
    return t.id || 0;
  };
  all.sort((a, b) => {
    const va = sortVal(a, dlView.sort), vb = sortVal(b, dlView.sort);
    const cmp = va < vb ? -1 : va > vb ? 1 : 0;
    return dlView.order === 'asc' ? cmp : -cmp;
  });

  // 统计条（全量合计）
  let sumDl = 0, sumUl = 0;
  for (const t of all) {
    sumDl += t.downloadRate || 0;
    sumUl += t.uploadRate || 0;
  }
  const stats = document.getElementById('dlStats');
  if (stats) stats.innerHTML =
    `<span>↓ ${humanSize(sumDl)}/s</span><span>↑ ${humanSize(sumUl)}/s</span>` +
    `<span>任务 ${all.length} 项</span>`;

  // 前端过滤：状态下拉 / 名称搜索
  const q = (dlView.search || '').trim().toLowerCase();
  const rows = all.filter(t => {
    if (dlView.status && dlTaskBucket(t) !== dlView.status) return false;
    if (q && !String(t.name || '').toLowerCase().includes(q)) return false;
    return true;
  });

  const tbody = document.getElementById('dlTaskTbody');
  const tableAlive = !!tbody;                     // 已有表格 → 只原地更新

  if (!tableAlive) {
    // ---- 首次渲染：完整表格 + 事件委托（后续刷新不重建） ----
    body.innerHTML = '<div class="drive-list"><table class="files mount-files task-table dl-table">' +
      '<colgroup><col class="c-sel"><col class="c-kind"><col><col class="c-status">' +
      '<col class="c-size"><col class="c-rate"><col class="c-ratio">' +
      '<col class="c-prog"><col class="c-acts"></colgroup>' +
      '<thead><tr><th class="col-sel"><input type="checkbox" id="dlSelAll"></th>' +
      '<th class="col-kind">类型</th><th>任务</th><th>状态</th><th>大小</th>' +
      '<th>速度</th><th>分享率</th><th>进度</th><th class="col-acts"></th></tr></thead>' +
      '<tbody id="dlTaskTbody">' +
      rows.map(taskRowHtml).join('') +
      (rows.length ? '' :
        '<tr><td colspan="10"><div class="drive-empty">' +
        '<div class="drive-empty-icon">📥</div><p>' +
        (all.length ? '当前筛选没有任务' : '暂无任务') + '</p>' +
        '<span class="muted">点「新建下载」添加磁力 / 种子 / HTTP 任务</span></div></td></tr>') +
      '</tbody></table></div>';

    // 事件委托：行点击选中（复选框/操作按钮不触发） / 任务操作 / 勾选
    const tbodyEl = document.getElementById('dlTaskTbody');
    tbodyEl.addEventListener('click', async (e) => {
      // 先处理动作按钮（在 acts 列内），再放行勾选框，最后才是行选中
      const btn = e.target.closest('[data-dl-act]');
      if (btn) {
        e.stopPropagation();
        const id = btn.dataset.id;
        const act = btn.dataset.dlAct;
        try {
          if (act === 'pause') await api(`/api/downloads/${id}/pause`, { method: 'POST' });
          else if (act === 'resume') await api(`/api/downloads/${id}/resume`, { method: 'POST' });
          else if (act === 'retry') await api(`/api/downloads/${id}/retry`, { method: 'POST' });
          else if (act === 'cancel') {
            if (!(await modalConfirm('取消该下载？已下载的临时文件会被清理。', { okText: '取消任务' }))) return;
            await api(`/api/downloads/${id}/cancel`, { method: 'POST' });
          } else if (act === 'del') {
            if (!(await modalConfirm('删除任务记录？已完成的数据会保留在网盘中。', { danger: true, okText: '删除' }))) return;
            await api(`/api/downloads/${id}`, { method: 'DELETE' });
          } else if (act === 'deldata') {
            if (!(await modalConfirm('删除任务并同时删除已下载的数据？不可恢复。',
                                     { danger: true, okText: '删除数据' }))) return;
            await api(`/api/downloads/${id}?deleteData=1`, { method: 'DELETE' });
          }
        } catch (err) { notify('操作失败：' + err); }
        refreshDownloadTasks();
        return;
      }
      if (e.target.closest('[data-dlsel]')) return;   // 勾选框：走 change 事件
      if (e.target.closest('td.acts')) return;        // 操作列空白处不选中
      const row = e.target.closest('tr[data-dlid]');
      if (row) showDownloadDetail(row.dataset.dlid);
    });
    tbodyEl.addEventListener('change', (e) => {
      const box = e.target.closest('[data-dlsel]');
      if (!box) return;
      if (box.checked) dlSel[box.dataset.dlsel] = true;
      else delete dlSel[box.dataset.dlsel];
      updateDlSelButtons();
    });
    const selAll = document.getElementById('dlSelAll');
    if (selAll) selAll.onchange = () => {
      document.querySelectorAll('#dlTaskTbody [data-dlsel]').forEach(box => {
        box.checked = selAll.checked;
        if (selAll.checked) dlSel[box.dataset.dlsel] = true;
        else delete dlSel[box.dataset.dlsel];
      });
      updateDlSelButtons();
    };
    updateDlSelButtons();
    return;
  }

  // ---- 原地更新：不重建表格（保住横向滚动 / 勾选 / 详情区） ----
  const existing = {};
  tbody.querySelectorAll('tr[data-dlid]').forEach(tr => existing[tr.dataset.dlid] = tr);
  const seen = {};
  for (const t of rows) {
    const id = String(t.id);
    seen[id] = true;
    let tr = existing[id];
    if (!tr) {
      const frag = document.createElement('tbody');
      frag.innerHTML = taskRowHtml(t);
      tr = frag.firstElementChild;
      tbody.appendChild(tr);
    }
    updateDlTaskRow(tr, t);
  }
  for (const id in existing)
    if (!seen[id]) existing[id].remove();
  // 重排：按目标顺序移动行节点（移动节点不影响容器横向滚动）
  for (const t of rows) {
    const tr = existing[String(t.id)];
    if (tr) tbody.appendChild(tr);
  }
  // 空表提示
  let emptyHint = tbody.querySelector('.drive-empty');
  if (!rows.length && !emptyHint) {
    const hint = document.createElement('tr');
    hint.innerHTML = '<td colspan="10"><div class="drive-empty">' +
      '<div class="drive-empty-icon">📥</div><p>当前筛选没有任务</p></div></td>';
    tbody.appendChild(hint);
  } else if (rows.length && emptyHint) {
    emptyHint.closest('tr').remove();
  }
  clearDownloadDetailIfGone(new Set(Object.keys(seen)));
}

/** 原地更新一行里会变的文字/进度条/按钮，不动整行 DOM（保留滚动与勾选）。 */
function updateDlTaskRow(tr, t) {
  const isDl = t.kind === 'dl';
  const status = isDl
    ? dlStatusText(t.status)
    : ({ running: t.kind === 'push' ? '上传中' : '转存中',
         done: '已完成', failed: '失败' }[t.state] || t.state);
  const st = tr.querySelector('[data-dl-status]');
  if (st && st.textContent !== status) {
    st.textContent = status;
    // 状态变化 → 操作按钮组不同，重绘操作列
    const actCell = tr.querySelector('td.acts');
    if (actCell && isDl) actCell.innerHTML = dlActionButtons(t);
  }
  const stCell = tr.querySelector('td[data-label="状态"]');
  if (stCell) stCell.title = status + (t.error ? ' · ' + t.error : '');

  const pct = isDl
    ? dlPct(t.downloadedBytes, t.totalBytes)
    : (t.totalBytes > 0
        ? Math.min(100, Math.floor((t.doneBytes || 0) / t.totalBytes * 100)) : 0);
  const bar = tr.querySelector('.dl-bar span');
  if (bar) bar.style.width = pct + '%';
  const nums = tr.querySelector('[data-dl-nums]');
  if (nums) {
    nums.textContent = dlPctText(pct);
    const prog = nums.closest('.dl-prog');
    if (prog) prog.title = dlPctText(pct);
  }
  // 大小列：选中文件口径（后端 ListTasks 已合并）
  const sizeCell = tr.querySelector('td[data-label="大小"]');
  if (sizeCell) {
    const totalTxt = t.totalBytes > 0 ? humanSize(t.totalBytes) : '—';
    const doneTxt = isDl ? humanSize(t.downloadedBytes || 0) : humanSize(t.doneBytes || 0);
    const sizeTxt = `${doneTxt} / ${totalTxt}`;
    sizeCell.textContent = sizeTxt;
    sizeCell.title = sizeTxt;
  }
  const rate = tr.querySelector('.col-rate');
  if (rate) {
    rate.innerHTML = isDl
      ? `↓ ${humanSize(t.downloadRate || 0)}/s` +
        (t.uploadRate ? `<br>↑ ${humanSize(t.uploadRate)}/s` : '')
      : '—';
    rate.title = isDl
      ? `↓ ${humanSize(t.downloadRate || 0)}/s` +
        (t.uploadRate ? ` ↑ ${humanSize(t.uploadRate)}/s` : '')
      : '—';
  }
}

/** 批量操作（暂停全部 / 继续全部 / 清空已结束），仅作用于自己的任务。 *//** 批量操作（暂停全部 / 继续全部 / 清空已结束），仅作用于自己的任务。 */
async function dlBatch(action, status, deleteData) {
  try {
    const r = await api('/api/downloads/batch', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action, status, deleteData: !!deleteData })
    });
    const data = await r.json().catch(() => ({}));
    notify(`已处理 ${data.affected || 0} 个任务`);
  } catch (e) { notify('批量操作失败：' + e); }
  refreshDownloadTasks();
}

/*================ 任务详情区（qB 风格：列表下方 tab 化展示） ================*/

/** 端口检测：结果渲染到 box（页面/弹窗共用）。 */
async function runPortTest(box, btn) {
  if (!box) return;
  if (btn) btn.disabled = true;
  box.hidden = false;
  box.innerHTML = '<p class="muted">检测中…（需要已开启 BT 并运行片刻）</p>';
  try {
    const r = await (await api('/api/downloads/session/port-test',
      { method: 'POST' })).json();
    const natText = { public: '公网直连', nat: '路由器后（有公网出口）',
      cgnat: '运营商大内网（CGNAT）', unknown: '未知（稍后再试）' }[r.nat] || r.nat;
    box.innerHTML =
      `<div>观测外部地址：<b>${esc(r.externalIp || '尚未观测到')}</b>` +
      `（本机：${esc((r.lanIps || []).join(', ') || '—')}）</div>` +
      `<div>BT 监听端口：<b>${esc(r.listenPort)}</b>（TCP+UDP）</div>` +
      `<div>NAT 判定：<b>${esc(natText)}</b> · UPnP：${esc(r.upnpLog || '尚无结果')}</div>` +
      `<div>DHT：${r.dht ? '开启' : '关闭'} · 路由表节点 ${r.dhtNodes >= 0 ? r.dhtNodes : '未知'} 个</div>` +
      `<div class="muted">${esc(r.advice || '')}</div>`;
  } catch (e) {
    box.innerHTML = `<p class="error">${esc(String(e))}</p>`;
  }
  if (btn) btn.disabled = false;
}

/** 给所有未完成的 BT 任务批量追加/替换 tracker */
const DL_DEFAULT_TRACKERS = [
  'udp://tracker.opentrackr.org:1337/announce',
  'udp://open.stealth.si:80/announce',
  'udp://tracker.torrent.eu.org:451/announce',
  'udp://open.demonii.com:1337/announce',
  'udp://open.tracker.cl:1337/announce',
  'udp://exodus.desync.com:6969/announce',
  'udp://tracker.qu.ax:6969/announce',
  'udp://tracker.bittor.pw:1337/announce',
  'udp://tracker-udp.gbitt.info:80/announce',
  'http://tracker2.dler.org:80/announce',
  'http://tracker.dler.org:6969/announce',
  'udp://explodie.org:6969/announce',
  'udp://tracker.t-rb.org:6969/announce',
  'udp://tracker.ixuexi.click:6969/announce',
  'udp://tracker.edkj.club:6969/announce'
].join('\n');

function openDlTrackersBatch() {
  const old = document.getElementById('dlTrackersBatch');
  if(old) old.remove();
  const overlay = document.createElement('div');
  overlay.id = 'dlTrackersBatch';
  overlay.className = 'modal';
  overlay.innerHTML = '<div class="modal-box">' +
    '<h3>批量添加 Tracker</h3>' +
    '<p class="muted">给所有未完成的 BT 任务追加/替换 tracker（已完成的不动）。</p>' +
    '<textarea id="dlTrkUrls" rows="10" style="width:100%;font-family:monospace;font-size:12px">' +
      esc(DL_DEFAULT_TRACKERS) + '</textarea>' +
    '<label style="display:inline-flex;align-items:center;gap:6px;margin:10px 0">' +
      '<input id="dlTrkReplace" type="checkbox"> 替换现有 tracker（默认只追加）</label>' +
    '<div class="modal-actions">' +
      '<button id="dlTrkCancel" type="button">取消</button>' +
      '<button id="dlTrkApply" type="button" class="primary">应用到未完成任务</button>' +
    '</div></div>';
  document.body.appendChild(overlay);
  overlay.style.display = 'flex';
  overlay.querySelector('#dlTrkCancel').onclick = () => overlay.remove();
  overlay.onclick = (e) => { if(e.target === overlay) overlay.remove(); };
  overlay.querySelector('#dlTrkApply').onclick = async () => {
    const urls = overlay.querySelector('#dlTrkUrls').value
      .split(/\r?\n/).map(s => s.trim()).filter(s => s && /^\w+:\/\//.test(s));
    if(!urls.length) { notify('请先填写 tracker URL'); return; }
    const replace = overlay.querySelector('#dlTrkReplace').checked;
    const applyBtn = overlay.querySelector('#dlTrkApply');
    applyBtn.disabled = true;
    applyBtn.textContent = '应用中…';
    try {
      const r = await api('/api/downloads/batch', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ action: 'addTrackers', urls, replace })
      });
      const d = await r.json();
      notify(`已为 ${d.affected || 0} 个任务${replace ? '替换' : '追加'} ${urls.length} 个 tracker`);
      overlay.remove();
      refreshDownloadTasks();
    } catch (e) {
      notify('批量添加失败：' + e);
      applyBtn.disabled = false;
      applyBtn.textContent = '应用到未完成任务';
    }
  };
}

/** 任务列表自动刷新（页面/弹窗共用一个定时器；无容器时空转）。 */
function startDlAutoRefresh() {
  if (dlTasksTimer)
    clearInterval(dlTasksTimer);
  dlTasksTimer = setInterval(() => {
    if (!document.getElementById('dlTaskBody')) return;
    refreshDownloadTasks();
  }, 3000);
}

function updateDlSelButtons() {
  const n = Object.keys(dlSel).length;
  ['dlSelResume', 'dlSelPause', 'dlSelDelete'].forEach(id2 => {
    const b = document.getElementById(id2);
    if (b) b.disabled = n === 0;
  });
  const counter = document.getElementById('dlSelCount');
  if (counter) counter.textContent = n ? `已选 ${n} 项` : '';
}

/** 批量操作作用到勾选的任务（继续 / 暂停 / 删除记录）。 */
async function dlSelAction(action) {
  const ids = Object.keys(dlSel);
  if (!ids.length) return;
  for (const id of ids) {
    try {
      if (action === 'resume') await api(`/api/downloads/${id}/resume`, { method: 'POST' });
      else if (action === 'pause') await api(`/api/downloads/${id}/pause`, { method: 'POST' });
      else if (action === 'delete') await api(`/api/downloads/${id}`, { method: 'DELETE' });
    } catch (e) { notify('任务 ' + id + ' 操作失败：' + e); }
    delete dlSel[id];
  }
  notify('已对 ' + ids.length + ' 个任务执行' +
         (action === 'resume' ? '继续' : action === 'pause' ? '暂停' : '删除'));
  updateDlSelButtons();
  refreshDownloadTasks();
}

/**
 * BT 下载页（左侧导航）：qBittorrent WebUI 风格。
 * 工具栏（状态过滤 / 批量 / 搜索 / 新建下载）+ 任务表 + 底部状态条。
 */
async function renderDownloads(panel) {
  let info = { enabled: true, bt: false, engineReady: false, roots: [] };
  try { info = await (await api('/api/downloads/roots')).json(); }
  catch (e) { /* 保持默认，页面显示不可用 */ }
  state.downloadInfo = info;
  state.downloadEnabled = !!info.enabled;
  // 详情区默认隐藏：重进页面时清空选中，点击任务行才展开
  dlDetailId = '';
  dlDetailTask = null;

  const enabled = !!info.enabled && !!info.engineReady;
  const btOn = !!info.bt;
  const statusOptions = DL_STATUS_FILTERS.map(([v, t]) =>
    `<option value="${esc(v)}"${dlView.status === v ? ' selected' : ''}>${esc(t)}</option>`).join('');
  panel.innerHTML =
    '<div class="dl-toolbar-row">' +
      `<button id="dlNew" class="primary" type="button"` +
        `${enabled ? '' : ' disabled title="离线下载未启用"'}>＋ 新建下载</button>` +
      '<label class="task-filter">状态 <select id="dlFilterStatus">' +
        statusOptions + '</select></label>' +
      '<input id="dlSearch" type="search" placeholder="搜索任务名…" ' +
        'autocomplete="off" spellcheck="false" value="' + esc(dlView.search || '') + '">' +
      '<span class="dl-spacer"></span>' +
      '<span id="dlStats" class="dl-stats"></span>' +
      (isAdmin() && btOn ? '<button id="dlPortTest" class="ghost" type="button">端口检测</button>' : '') +
      (isAdmin() && btOn ? '<button id="dlTrackers" class="ghost" type="button" title="给所有未完成的 BT 任务批量追加 tracker">补 Tracker</button>' : '') +
      '<span id="dlSelCount" class="muted"></span>' +
      '<button id="dlSelResume" type="button" disabled>继续</button>' +
      '<button id="dlSelPause" type="button" disabled>暂停</button>' +
      '<button id="dlSelDelete" type="button" disabled>删除</button>' +
    '</div>' +
    '<div id="dlPortWrap" class="dl-port-wrap" hidden>' +
      '<div id="dlPortResult" class="dl-port-result"></div>' +
      '<button id="dlPortClose" class="ghost" type="button" title="关闭端口检测结果">✕</button>' +
    '</div>' +
    '<div class="dl-split">' +
      '<div id="dlTaskBody" class="dl-split-list">' +
        (enabled ? '<p class="muted">加载中…</p>'
                 : '<p class="muted">离线下载未启用：请管理员在配置中开启 [Download] enable。</p>') +
      '</div>' +
      '<div id="dlDetailBox" class="dl-detail-box dl-split-detail" hidden>' +
        '<p class="muted">点击任务行查看详情</p>' +
      '</div>' +
    '</div>';

  const newBtn = panel.querySelector('#dlNew');
  if (newBtn) newBtn.onclick = () => openDownloadDialog();

  const portWrap = panel.querySelector('#dlPortWrap');
  const portBtn = panel.querySelector('#dlPortTest');
  if (portBtn && portWrap) portBtn.onclick = () => {
    portWrap.hidden = false;
    runPortTest(panel.querySelector('#dlPortResult'), portBtn);
  };
  const portClose = panel.querySelector('#dlPortClose');
  if (portClose && portWrap) portClose.onclick = () => { portWrap.hidden = true; };
  const trackersBtn = panel.querySelector('#dlTrackers');
  if(trackersBtn) trackersBtn.onclick = () => openDlTrackersBatch();

  const statusSel = panel.querySelector('#dlFilterStatus');
  if (statusSel) statusSel.onchange = (e) => {
    dlView.status = e.target.value;
    refreshDownloadTasks();
  };
  const search = panel.querySelector('#dlSearch');
  if (search) {
    search.oninput = () => {
      dlView.search = search.value;
      refreshDownloadTasks();
    };
  }
  const selResume = panel.querySelector('#dlSelResume');
  const selPause = panel.querySelector('#dlSelPause');
  const selDelete = panel.querySelector('#dlSelDelete');
  if (selResume) selResume.onclick = () => dlSelAction('resume');
  if (selPause) selPause.onclick = () => dlSelAction('pause');
  if (selDelete) selDelete.onclick = async () => {
    if (!(await modalConfirm('删除所选任务记录？已下载的数据会保留在网盘中。',
                             { danger: true, okText: '删除' }))) return;
    dlSelAction('delete');
  };
  updateDlSelButtons();

  startDlAutoRefresh();
  await refreshDownloadTasks();
}

let dlDetailId = '';        // 当前选中任务（数字 = 下载任务；字符串 = 转存/上传）
let dlDetailTab = 'general';
let dlDetailTask = null;

/** 点击任务行 → 选中并显示详情 */
async function showDownloadDetail(id, force) {
  if (dlDetailId === id && !force) return;
  dlDetailId = id;
  if (!/^(general|files|trackers|peers|http)$/.test(dlDetailTab) ||
      (force && dlDetailTab === ''))
    dlDetailTab = 'general';
  document.querySelectorAll('#dlTaskTbody tr[data-dlid]').forEach(tr =>
    tr.classList.toggle('dl-selected', tr.dataset.dlid === id));
  const box = document.getElementById('dlDetailBox');
  if (!box) return;
  box.hidden = false;
  box.innerHTML = '<p class="muted">加载详情…</p>';
  if (/^\d+$/.test(id)) {
    try {
      const task = await (await api('/api/downloads/' + id)).json();
      dlDetailTask = task;
      renderDownloadDetailTabs(box, task);
    } catch (e) {
      box.innerHTML = `<p class="error">${esc(String(e))}</p>`;
    }
  } else {
    // 转存 / 上传任务：实时状态来自 /api/mounts/save?id=
    try {
      const st = await (await api('/api/mounts/save?id=' +
        encodeURIComponent(id))).json();
      renderSaveDetail(box, id, st);
    } catch (e) {
      box.innerHTML = `<p class="error">${esc(String(e))}</p>`;
    }
  }
}

/** 关闭详情区：隐藏并清除选中行；再次点击任意任务行可重新打开 */
function closeDownloadDetail() {
  dlDetailId = '';
  dlDetailTask = null;
  const box = document.getElementById('dlDetailBox');
  if (box) {
    box.hidden = true;
    box.innerHTML = '<p class="muted">点击任务行查看详情</p>';
  }
  document.querySelectorAll('#dlTaskTbody tr.dl-selected').forEach(tr =>
    tr.classList.remove('dl-selected'));
}

/** 选中行被删除/过滤后清空详情区 */
function clearDownloadDetailIfGone(aliveIds) {
  if (dlDetailId && !aliveIds.has(dlDetailId)) {
    dlDetailId = '';
    dlDetailTask = null;
    const box = document.getElementById('dlDetailBox');
    if (box) {
      box.hidden = true;
      box.innerHTML = '<p class="muted">点击任务行查看详情</p>';
    }
  }
}

function dlTabDefs(task) {
  if (task.kind === 'bt')
    return [['general', '常规'], ['files', '文件'], ['trackers', 'TRACKERS'],
            ['peers', 'PEERS'], ['http', 'HTTP']];
  return [['general', '常规']];
}

function renderDownloadDetailTabs(box, task) {
  const tabs = dlTabDefs(task);
  if (!tabs.some(t => t[0] === dlDetailTab)) dlDetailTab = 'general';
  box.innerHTML =
    '<div class="dl-tabs">' +
      tabs.map(([k, label]) =>
        `<button type="button" class="dl-tab${k === dlDetailTab ? ' active' : ''}"` +
        ` data-dltab="${k}">${esc(label)}</button>`).join('') +
      '<span class="dl-spacer"></span>' +
      '<button type="button" class="dl-tab-refresh" data-dl-refresh-detail>刷新</button>' +
      '<button type="button" class="dl-tab-refresh" data-dl-close-detail title="关闭详情">✕</button>' +
    '</div>' +
    '<div class="dl-tab-body">' + dlTabContent(dlDetailTab, task) + '</div>';
  box.querySelectorAll('[data-dltab]').forEach(b => b.onclick = () => {
    dlDetailTab = b.dataset.dltab;
    renderDownloadDetailTabs(box, task);
  });
  const rb = box.querySelector('[data-dl-refresh-detail]');
  if (rb) rb.onclick = () => showDownloadDetail(dlDetailId, true);
  const cb = box.querySelector('[data-dl-close-detail]');
  if (cb) cb.onclick = closeDownloadDetail;
  wireDownloadDetailTab(box, task, dlDetailTab);
}

function dlTabContent(tab, task) {
  if (tab === 'files') return dlFilesHtml(task);
  if (tab === 'trackers') return dlTrackersHtml(task);
  if (tab === 'peers') return dlPeersHtml(task);
  if (tab === 'http') return '<p class="muted">该种子没有 HTTP Sources（Web 种子）。</p>';
  return dlGeneralHtml(task);
}

/** 常规：状态 / 进度 / 速度 / 分享率 / 时间 / 路径 / 错误 / 限速编辑 */
function dlGeneralHtml(task) {
  const limDown = Math.round((task.downloadLimit || 0) / 1024);
  const limUp = Math.round((task.uploadLimit || 0) / 1024);
  const fmtT = (v) => v ? fmtTime(v) : '—';
  return '<div class="dl-gen">' +
    `<div>状态：<b>${esc(dlStatusText(task.status))}</b>` +
    (task.error ? ` · <span class="error">${esc(task.error)}</span>` : '') + '</div>' +
    `<div>已下载 ${humanSize(task.downloadedBytes || 0)} / ${humanSize(task.totalBytes || 0)} · ` +
    `进度 ${(task.progress / 10).toFixed(1)}% · ` +
    `速度 ↓ ${humanSize(task.downloadRate || 0)}/s · ↑ ${humanSize(task.uploadRate || 0)}/s · ` +
    `分享率 ${(task.ratio || 0) / 1000} · 剩余 ` +
    `${task.etaSeconds > 0 ? fmtEta(task.etaSeconds) : '—'}</div>` +
    `<div>连接 peer ${Array.isArray(task.peers) ? task.peers.length : 0} 个 · ` +
    `tracker ${Array.isArray(task.trackers) ? task.trackers.length : 0} 个` +
    (task.btState ? ` · BT：${esc(task.btState)}` : '') +
    (task.seeding ? ' · 做种中' : '') + '</div>' +
    `<div>来源：${esc(task.source || '（种子文件）')}` +
    (task.infoHash ? ` · info-hash：<code>${esc(task.infoHash)}</code>` : '') + '</div>' +
    (task.stagingPath ? `<div class="muted">暂存：${esc(task.stagingPath)}</div>` : '') +
    (task.finalPath ? `<div class="muted">落点：${esc(task.finalPath)}</div>` : '') +
    `<div class="muted">添加 ${fmtT(task.createdAt)} · 开始 ${fmtT(task.startedAt)} · ` +
    `完成 ${fmtT(task.finishedAt)} · 更新 ${fmtT(task.updatedAt)}</div>` +
    (task.kind === 'http' ?
      `<div>下载地址：${esc(task.source || '')}</div>` +
      (task.userAgent ? `<div>User-Agent：${esc(task.userAgent)}</div>` : '') +
      (task.referer ? `<div>Referer：${esc(task.referer)}</div>` : '') +
      (task.sha256 ? `<div>SHA-256 校验：${esc(task.sha256)}</div>` : '') : '') +
    '</div>' +
    '<h4>限速</h4><div class="dl-opts">' +
    `<label>下载限速 <input id="dlLimDown" type="number" min="0" value="${limDown}">` +
    ' KB/s（0=全局限速）</label>' +
    `<label>上传限速 <input id="dlLimUp" type="number" min="0" value="${limUp}">` +
    ' KB/s（0=全局限速）</label></div>' +
    `<button data-dl-save-limits="${task.id}">保存限速</button>`;
}

/** 文件（本地文件下载情况，可选选择性下载） */
function dlFilesHtml(task) {
  if (!Array.isArray(task.files) || !task.files.length)
    return '<p class="muted">该任务没有文件清单（单文件任务以下载进度为准）。</p>';
  return '<div class="dl-files">' +
    task.files.map(f => {
      // 与任务列表同口径：千分位去尾，未下载完不会进位到 100%
      const fpct = dlPct(f.downloaded, f.size);
      return `<label><input type="checkbox" data-dl-file="${f.index}"` +
        (f.selected ? ' checked' : '') + `> ${esc(f.path)} ` +
        `<small class="muted">${humanSize(f.downloaded || 0)} / ${humanSize(f.size)}（${dlPctText(fpct)}）</small></label>`;
    }).join('') +
    '</div><button data-dl-save-files="' + task.id + '">保存文件选择</button>';
}

/** TRACKERS：列表 + 追加/替换编辑器 */
function dlTrackersHtml(task) {
  const list = Array.isArray(task.trackers) ? task.trackers : [];
  return (list.length
    ? '<div class="dl-trackers">' + list.map(t => '<div>' + esc(t) + '</div>').join('') + '</div>'
    : '<p class="muted">尚无 tracker（磁力任务等待元数据）。</p>') +
    '<h4>追加 Tracker（资源少的种子补 peer，每行一个 URL）</h4>' +
    '<textarea id="dlTrkAdd" rows="4" class="dl-trk-add" ' +
    'placeholder="http://tracker.example.com:6969/announce"></textarea>' +
    '<div class="dl-trk-btns">' +
    `<button data-dl-add-trackers="${task.id}" data-replace="0">追加</button>` +
    `<button data-dl-add-trackers="${task.id}" data-replace="1">替换全部</button>` +
    '</div>';
}

/** PEERS：连接的 peer 列表 */
function dlPeersHtml(task) {
  const peers = Array.isArray(task.peers) ? task.peers : [];
  if (!peers.length)
    return '<p class="muted">当前没有已连接的 peer。</p>';
  return '<table class="dl-peers"><thead><tr><th>地址</th><th>客户端</th>' +
    '<th>进度</th><th>速度</th></tr></thead><tbody>' +
    peers.map(p => '<tr><td>' + esc(p.address) + '</td><td>' + esc(p.client || '') +
      '</td><td>' + p.progress / 10 + '%</td><td>↓' + humanSize(p.downloadRate) +
      '/s ↑' + humanSize(p.uploadRate) + '/s</td></tr>').join('') +
    '</tbody></table>';
}

/** 转存 / 上传任务详情（与 BT/HTTP 不同：来源 → 目标 的复制进度） */
function renderSaveDetail(box, jobId, st) {
  box.innerHTML =
    '<div class="dl-gen">' +
    `<div>状态：<b>${esc(st.state === 'running' ? '进行中'
        : st.state === 'done' ? '已完成' : st.state === 'failed' ? '失败' : st.state)}</b>` +
    (st.error ? ` · <span class="error">${esc(st.error)}</span>` : '') + '</div>' +
    `<div>已复制 ${humanSize(st.doneBytes || 0)} / ` +
    `${st.totalBytes > 0 ? humanSize(st.totalBytes) : '未知'}</div>` +
    (st.source ? `<div>来源：${esc(st.source)}</div>` : '') +
    (st.target ? `<div>目标：${esc(st.target)}</div>` : '') +
    '</div>' +
    '<div class="dl-detail-foot">' +
    '<button data-dl-refresh-save="' + esc(jobId) + '">刷新</button>' +
    ' <button data-dl-close-detail title="关闭详情">✕</button></div>';
  const rb = box.querySelector('[data-dl-refresh-save]');
  if (rb) rb.onclick = () => showDownloadDetail(jobId, true);
  const cb = box.querySelector('[data-dl-close-detail]');
  if (cb) cb.onclick = closeDownloadDetail;
}

/** 详情各 tab 的交互绑定（限速 / 文件选择 / 追加 tracker）。 */
function wireDownloadDetailTab(box, task, tab) {
  if (tab === 'general') {
    const saveLimits = box.querySelector('[data-dl-save-limits]');
    if (saveLimits) saveLimits.onclick = async () => {
      const kb = (sel) => Math.max(0, Number(box.querySelector(sel).value || 0)) * 1024;
      try {
        await api(`/api/downloads/${saveLimits.dataset.dlSaveLimits}/limits`, {
          method: 'POST', headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ downloadLimit: kb('#dlLimDown'),
                                 uploadLimit: kb('#dlLimUp') })
        });
        notify('限速已保存');
        showDownloadDetail(String(task.id), true);
      } catch (e) { notify('保存失败：' + e); }
    };
  }
  if (tab === 'files') {
    const save = box.querySelector('[data-dl-save-files]');
    if (save) save.onclick = async () => {
      const selected = Array.from(box.querySelectorAll('[data-dl-file]:checked'))
        .map(el => Number(el.dataset.dlFile));
      try {
        await api(`/api/downloads/${save.dataset.dlSaveFiles}/files`, {
          method: 'POST', headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ selected })
        });
        notify('文件选择已保存');
        showDownloadDetail(String(task.id), true);
      } catch (e) { notify('保存失败：' + e); }
    };
  }
  if (tab === 'trackers') {
    box.querySelectorAll('[data-dl-add-trackers]').forEach(btn => {
      btn.onclick = async () => {
        const textarea = box.querySelector('#dlTrkAdd');
        const urls = String(textarea.value || '').split(/\r?\n/)
          .map(l => l.trim()).filter(l => l && l.includes('://'));
        if (!urls.length) { notify('请粘贴 tracker URL（每行一个）'); return; }
        const replace = btn.dataset.replace === '1';
        if (replace && !(await modalConfirm('替换将移除现有全部 tracker，确定？',
                                            { danger: true, okText: '替换' }))) return;
        try {
          const resp = await (await api(`/api/downloads/${btn.dataset.dlAddTrackers}/trackers`, {
            method: 'POST', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ urls, replace })
          })).json();
          notify(`已${replace ? '替换' : '追加'} ${urls.length} 个 tracker，现共 ${resp.trackers.length} 个`);
          showDownloadDetail(String(task.id), true);
        } catch (e) { notify('添加失败：' + e); }
      };
    });
  }
}

async function openDownloadTasks() {
  closeDownloadModal('downloadTasksDialog');
  dlView.status = '';
  dlView.sort = 'id';
  dlView.order = 'desc';
  dlView.offset = 0;
  dlView.total = 0;
  const dlg = document.createElement('div');
  dlg.id = 'downloadTasksDialog';
  dlg.innerHTML =
    '<div class="modal-box wide task-dialog">' +
    '<h3>任务</h3>' +
    '<div class="toolbar dl-toolbar task-filterbar">' +
    '<label class="task-filter">状态 <select id="dlFilterStatus">' +
    DL_STATUS_FILTERS.map(([v, t]) => `<option value="${v}"` +
      (dlView.status === v ? ' selected' : '') + `>${t}</option>`).join('') +
    '</select></label>' +
    '<span class="dl-spacer"></span>' +
    '<button id="dlBatchPause" type="button">暂停全部</button>' +
    '<button id="dlBatchResume" type="button">继续全部</button>' +
    '<button id="dlBatchClear" type="button">清空已结束</button>' +
    (isAdmin() ? '<button id="dlPortTest" type="button" title="BT 可连接性检测：外部 IP、端口转发、DHT">端口检测</button>' : '') +
    '</div>' +
    '<div id="dlPortResult" class="dl-port-result" hidden></div>' +
    '<div id="dlTaskBody" class="task-body"><p class="muted">加载中…</p></div>' +
    '</div>';
  openDownloadModal(dlg, 'downloadTasksDialog');
  const onKey = (e) => {
    if (e.key === 'Escape') { e.stopPropagation(); closeDownloadModal('downloadTasksDialog'); }
  };
  document.addEventListener('keydown', onKey);
  dlg.__escHandler = onKey;
  dlg.querySelector('#dlFilterStatus').onchange = (e) => {
    dlView.status = e.target.value;
    refreshDownloadTasks();
  };
  dlg.querySelector('#dlBatchPause').onclick = () => dlBatch('pause');
  dlg.querySelector('#dlBatchResume').onclick = () => dlBatch('resume');
  dlg.querySelector('#dlBatchClear').onclick = async () => {
    if (!(await modalConfirm('清空所有已结束的任务记录（已完成 / 已取消 / 失败）？' +
                             '已下载的数据会保留在网盘中。',
                             { danger: true, okText: '清空记录' }))) return;
    dlBatch('clear');
  };
  const portBtn = dlg.querySelector('#dlPortTest');
  const portBox = dlg.querySelector('#dlPortResult');
  if (portBtn && portBox) portBtn.onclick = () => runPortTest(portBox, portBtn);
  await refreshDownloadTasks();
  startDlAutoRefresh();
}

async function openDownloadTasks() {
  closeDownloadModal('downloadTasksDialog');
  dlView.status = '';
  dlView.sort = 'id';
  dlView.order = 'desc';
  dlView.offset = 0;
  dlView.total = 0;
  const dlg = document.createElement('div');
  dlg.id = 'downloadTasksDialog';
  dlg.innerHTML =
    '<div class="modal-box wide task-dialog">' +
    '<h3>任务</h3>' +
    '<div class="toolbar dl-toolbar task-filterbar">' +
    '<label class="task-filter">状态 <select id="dlFilterStatus">' +
    DL_STATUS_FILTERS.map(([v, t]) => `<option value="${v}"` +
      (dlView.status === v ? ' selected' : '') + `>${t}</option>`).join('') +
    '</select></label>' +
    '<span class="dl-spacer"></span>' +
    '<button id="dlBatchPause" type="button">暂停全部</button>' +
    '<button id="dlBatchResume" type="button">继续全部</button>' +
    '<button id="dlBatchClear" type="button">清空已结束</button>' +
    (isAdmin() ? '<button id="dlPortTest" type="button" title="BT 可连接性检测：外部 IP、端口转发、DHT">端口检测</button>' : '') +
    '</div>' +
    '<div id="dlPortResult" class="dl-port-result" hidden></div>' +
    '<div id="dlTaskBody" class="task-body"><p class="muted">加载中…</p></div>' +
    '</div>';
  openDownloadModal(dlg, 'downloadTasksDialog');
  const onKey = (e) => {
    if (e.key === 'Escape') { e.stopPropagation(); closeDownloadModal('downloadTasksDialog'); }
  };
  document.addEventListener('keydown', onKey);
  dlg.__escHandler = onKey;
  dlg.querySelector('#dlFilterStatus').onchange = (e) => {
    dlView.status = e.target.value;
    refreshDownloadTasks();
  };
  dlg.querySelector('#dlBatchPause').onclick = () => dlBatch('pause');
  dlg.querySelector('#dlBatchResume').onclick = () => dlBatch('resume');
  dlg.querySelector('#dlBatchClear').onclick = async () => {
    if (!(await modalConfirm('清空所有已结束的任务记录（已完成 / 已取消 / 失败）？' +
                             '已下载的数据会保留在网盘中。',
                             { danger: true, okText: '清空记录' }))) return;
    dlBatch('clear');
  };
  const portBtn = dlg.querySelector('#dlPortTest');
  const portBox = dlg.querySelector('#dlPortResult');
  if (portBtn && portBox) portBtn.onclick = () => runPortTest(portBox, portBtn);
  await refreshDownloadTasks();
  startDlAutoRefresh();
}

/** WebSocket 进度：就地更新已打开的任务弹窗（不整表重绘）。 */
async function registerMediaLib() {
  const values = await openFormDialog('登记外部图库', [
    { key: 'name', label: '图库名称', placeholder: '如「家庭照片」「动漫壁纸」' },
    { key: 'path', label: '服务器上的绝对路径', placeholder: '例如 /srv/photos/family', pick: 'dir' },
  ], { okText: '登记',
       validate: (v) => (!v.name.trim() ? '图库名称不能为空'
                        : (!v.path.trim() ? '路径不能为空' : '')) });
  if (!values) return false;
  const name = values.name.trim();
  const path = values.path.trim();
  try {
    const r = await api('/api/media/libs', { method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name, path }) });
    if (!r.ok) {
      const b = await r.json().catch(() => ({}));
      throw new Error(b.error || ('HTTP ' + r.status));
    }
  } catch (e) { notify('登记失败：' + e); return false; }
  notify('已登记，正在扫描（完成后出现在图库下拉里）');
  try { await api('/api/media/scan', { method: 'POST' }); } catch (e) { /* 可能已在扫描 */ }
  return true;
}

/** 把外部图库列表渲染进指定容器（相册设置弹窗内使用） */
async function renderMediaLibsInto(box, refresh) {
  if (!box) return;
  box.innerHTML = '<p class="muted">加载中…</p>';
  let libs = [];
  try { libs = await (await api('/api/media/libs')).json(); }
  catch (e) { box.innerHTML = '<p class="error">加载失败：' + e + '</p>'; return; }
  libs = libs.filter(l => l.id !== 0);
  if (!libs.length) {
    box.innerHTML = '<p class="muted">还没有登记外部图库。点「登记目录」添加本机目录。</p>';
    return;
  }
  let html = '<table><thead><tr><th>名称</th><th>路径</th><th>条目</th><th></th></tr></thead><tbody>';
  for (const l of libs) {
    html += `<tr><td>${esc(l.name)}</td><td class="muted">${esc(l.path || '')}</td><td>${l.count || 0}</td>` +
      `<td><button data-mlib-acl="${l.id}" type="button">授权</button> ` +
      `<button data-mlib-del="${l.id}" type="button">删除索引</button></td></tr>`;
  }
  box.innerHTML = html + '</tbody></table>';
  box.querySelectorAll('[data-mlib-acl]').forEach(b => b.onclick = () => {
    const lib = libs.find(l => String(l.id) === b.dataset.mlibAcl);
    if (lib) editLibAcl(lib);
  });
  box.querySelectorAll('[data-mlib-del]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('删除该图库的索引与授权？磁盘文件不会被删除。', { danger: true, okText: '删除' }))) return;
    try {
      const r = await (await api('/api/media/libs?id=' + b.dataset.mlibDel, { method: 'DELETE' })).json();
      notify('已删除索引条目：' + (r.removed || 0));
    } catch (e) { notify('删除失败：' + e); }
    await renderMediaLibsInto(box, refresh);
    if (refresh) refresh();
  });
}

/** 相册设置：本地库（共享相册扫描）+ 外部图库 + 私有相册说明 */
/** 相册设置（内嵌在设置页）：共享相册扫描 + 外部图库登记/授权 */
/** 相册设置（设置页内嵌）：共享相册扫描参数 + 外部图库登记/授权 */
async function renderMediaSettingsSection(box, ctx) {
  if (!isAdmin()) return;
  let settings = (ctx && ctx.settings) || {};
  if (!ctx) {
    try { settings = await (await api('/api/settings')).json(); }
    catch (e) { box.innerHTML = '<p class="error">读取设置失败：' + esc(String(e)) + '</p>'; return; }
  }
  const md = settings.media || {};
  box.innerHTML =
    '<h3>相册设置</h3>' +
    '<p class="muted">共享相册根目录 + 扫描参数；每个用户的私有相册自动保存在 ' +
      '<code>&lt;相册根&gt;/.users/&lt;用户名&gt;</code>，仅本人可见，' +
      '始终可写（供客户端上传照片）。</p>' +
    '<table><tbody>' +
      `<tr><td>相册根目录</td><td><input id="medScanDir" value="${esc(md.scanDir || './photos')}"></td></tr>` +
      `<tr><td>扫描周期（秒）</td><td><input id="medInterval" type="number" value="${esc(md.scanInterval ?? 300)}"></td></tr>` +
      `<tr><td>缩略图长边（px）</td><td><input id="medThumb" type="number" value="${esc(md.thumbSize ?? 320)}"></td></tr>` +
      '<tr><td>增量扫描</td><td><label class="share-check"><input id="medIncremental" type="checkbox"' +
        `${md.incremental === false ? '' : ' checked'}> 仅处理变化的文件</label></td></tr>` +
    '</tbody></table>' +
    '<h3 class="roots-meta-title">外部图库（本地目录）</h3>' +
    '<p class="muted">登记本机已有的目录做只读索引；可授权给用户/组（授权仅管理员可见）。</p>' +
    '<div id="medLibsList" class="roots-list"></div>' +
    '<div class="add-dir">' +
      '<button id="medLibAddBtn" type="button">＋ 登记目录</button>' +
      '<div id="medLibForm" class="add-dir-form" hidden>' +
        '<label>名称 <input id="medLibName" placeholder="显示名称"></label>' +
        '<label>目录 <input id="medLibPath" placeholder="/mnt/photos"></label>' +
        '<button id="medLibConfirm" type="button" class="primary">确定</button>' +
        '<button id="medLibCancel" type="button">取消</button>' +
      '</div>' +
    '</div>' +
    '<p id="medError" class="error"></p>';
  const errorEl = box.querySelector('#medError');
  const formEl = box.querySelector('#medLibForm');
  addPathBrowseBtn(box.querySelector('#medScanDir'), { title: '选择相册根目录' });
  addPathBrowseBtn(box.querySelector('#medLibPath'), { title: '选择外部图库目录' });
  const closeForm = () => {
    if (formEl) formEl.hidden = true;
    box.querySelector('#medLibName').value = '';
    box.querySelector('#medLibPath').value = '';
    if (errorEl) errorEl.textContent = '';
  };
  box.querySelector('#medLibAddBtn').onclick = () => {
    if (errorEl) errorEl.textContent = '';
    if (formEl && formEl.hidden) {
      formEl.hidden = false;
      box.querySelector('#medLibName').focus();
    } else closeForm();
  };
  box.querySelector('#medLibCancel').onclick = closeForm;
  box.querySelector('#medLibConfirm').onclick = async () => {
    if (errorEl) errorEl.textContent = '';
    const name = box.querySelector('#medLibName').value.trim();
    const root = box.querySelector('#medLibPath').value.trim();
    if (!name || !root) { if (errorEl) errorEl.textContent = '名称和目录不能为空'; return; }
    try {
      await api('/api/media/libs', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name: name, path: root }) });
    } catch (e) {
      if (errorEl) errorEl.textContent = '登记失败：' + e;
      return;
    }
    closeForm();
    notify('已登记，正在扫描（完成后出现在图库下拉里）');
    try { await api('/api/media/scan', { method: 'POST' }); } catch (e) { /* 可能已在扫描 */ }
    await renderMediaLibsInto(box.querySelector('#medLibsList'));
  };
  if (ctx) {
    ctx.collectors.push(() => {
      const scanDir = box.querySelector('#medScanDir').value.trim();
      if (!scanDir) throw new Error('相册根目录不能为空');
      const values = {
        scanDir: scanDir,
        scanInterval: parseInt(box.querySelector('#medInterval').value, 10) || 0,
        thumbSize: parseInt(box.querySelector('#medThumb').value, 10) || 0,
        incremental: box.querySelector('#medIncremental').checked ? 1 : 0,
      };
      const cur = (ctx.settings && ctx.settings.media) || {};
      const changed = values.scanDir !== String(cur.scanDir || './photos')
        || values.scanInterval !== Number(cur.scanInterval ?? 300)
        || values.thumbSize !== Number(cur.thumbSize ?? 320)
        || (values.incremental === 1) !== (cur.incremental !== false);
      return changed ? { settings: values } : {};
    });
  }
  await renderMediaLibsInto(box.querySelector('#medLibsList'));
}

/** 文件设置（设置页内嵌）：网盘根路径 + 本地文件夹登记/授权 */
async function renderFilesSettingsSection(box, ctx) {
  if (!isAdmin()) return;
  let settings = (ctx && ctx.settings) || {};
  if (!ctx) {
    try { settings = await (await api('/api/settings')).json(); }
    catch (e) { box.innerHTML = '<p class="error">读取设置失败：' + esc(String(e)) + '</p>'; return; }
  }
  const files = settings.files || {};
  let mounts = [];
  try { mounts = await (await api('/api/mounts')).json(); }
  catch (e) { mounts = []; }
  const locals = (Array.isArray(mounts) ? mounts : []).filter(m => m.driver === 'local');

  box.innerHTML =
    '<h3>文件设置</h3>' +
    '<p class="muted">网盘只有私有空间：每个用户的目录为 ' +
      '<code>&lt;网盘根&gt;/.users/&lt;用户名&gt;</code>，仅本人可见，' +
      '始终可写（供客户端上传/改名/删除）。</p>' +
    '<table><tbody>' +
      `<tr><td>网盘根目录</td><td><input id="fsRoot" value="${esc(files.root || './files')}"></td></tr>` +
    '</tbody></table>' +
    '<h3 class="roots-meta-title">本地文件夹</h3>' +
    '<p class="muted">登记本机已有的目录，出现在「文件」页的位置列表；' +
      '读写权限按用户分配（「授权」），未授权用户不可见。' +
      '勾选「只读」后仅可浏览；只读文件夹不能作为下载/转存目标。' +
      '包含网盘数据（.users）的目录只能设为只读。' +
      '本地文件夹没有版本/回收站，由操作系统自身管理。</p>' +
    '<div id="fsMountsList" class="roots-list"></div>' +
    '<div class="add-dir">' +
      '<button id="fsMountAddBtn" type="button">＋ 添加目录</button>' +
      '<div id="fsMountForm" class="add-dir-form" hidden>' +
        '<label>名称 <input id="fsMountName" placeholder="如 影视盘"></label>' +
        '<label>目录 <input id="fsMountPath" placeholder="/mnt/disk1/files"></label>' +
        '<label class="share-check"><input id="fsMountReadonly" type="checkbox">' +
          ' 只读（仅浏览，不能上传/下载/转存）</label>' +
        '<button id="fsMountConfirm" type="button" class="primary">确定</button>' +
        '<button id="fsMountCancel" type="button">取消</button>' +
      '</div>' +
    '</div>' +
    '<p id="fsError" class="error"></p>';
  const errorEl = box.querySelector('#fsError');
  const listEl = box.querySelector('#fsMountsList');
  const formEl = box.querySelector('#fsMountForm');
  const nameEl = box.querySelector('#fsMountName');
  const pathEl = box.querySelector('#fsMountPath');
  const readOnlyEl = box.querySelector('#fsMountReadonly');
  const confirmEl = box.querySelector('#fsMountConfirm');
  let editingId = 0;
  const rootOf = (m) => {
    try { return JSON.parse(m.config || '{}').root || m.mountPath; }
    catch (e) { return m.mountPath; }
  };
  const editingMount = () => locals.find(x => Number(x.id) === editingId) || {};
  const renderMounts = () => {
    if (!locals.length) {
      listEl.innerHTML = '<p class="muted">还没有登记本地文件夹</p>';
      return;
    }
    listEl.innerHTML = locals.map(m =>
      `<div class="roots-row"><code>${esc(m.name)}</code>` +
      `<span class="muted">${esc(rootOf(m))}</span>` +
      (m.readOnly ? '<span class="roots-ro">只读</span>' : '') +
      `<button type="button" data-fs-edit="${m.id}">编辑</button>` +
      `<button type="button" data-fs-acl="${m.id}">授权</button>` +
      `<button type="button" data-fs-del="${m.id}" class="danger">删除</button></div>`).join('');
    listEl.querySelectorAll('[data-fs-edit]').forEach(b => {
      b.onclick = () => {
        const m = locals.find(x => String(x.id) === b.dataset.fsEdit);
        if (m) openForm(m);
      };
    });
    listEl.querySelectorAll('[data-fs-acl]').forEach(b => {
      b.onclick = async () => {
        const m = locals.find(x => String(x.id) === b.dataset.fsAcl);
        if (m) await openMountAcl(m);
        renderMounts();
      };
    });
    listEl.querySelectorAll('[data-fs-del]').forEach(b => {
      b.onclick = async () => {
        if (!(await modalConfirm('删除该本地文件夹？不会删除磁盘上的文件。',
                                 { danger: true, okText: '删除' }))) return;
        try {
          await api('/api/mounts?id=' + b.dataset.fsDel, { method: 'DELETE' });
        } catch (e) { if (errorEl) errorEl.textContent = '删除失败：' + e; return; }
        const idx = locals.findIndex(x => String(x.id) === b.dataset.fsDel);
        if (idx >= 0) locals.splice(idx, 1);
        renderMounts();
      };
    });
  };
  const refreshLocals = async () => {
    try { mounts = await (await api('/api/mounts')).json(); }
    catch (e) { /* 忽略 */ }
    locals.length = 0;
    locals.push(...(Array.isArray(mounts) ? mounts : []).filter(m => m.driver === 'local'));
    renderMounts();
  };
  const openForm = (m) => {
    editingId = m ? Number(m.id) : 0;
    if (formEl) formEl.hidden = false;
    nameEl.value = m ? m.name : '';
    pathEl.value = m ? rootOf(m) : '';
    readOnlyEl.checked = !!(m && m.readOnly);
    confirmEl.textContent = m ? '保存' : '确定';
    if (errorEl) errorEl.textContent = '';
    if (nameEl.focus) nameEl.focus();
  };
  addPathBrowseBtn(box.querySelector('#fsRoot'), { title: '选择网盘根目录' });
  addPathBrowseBtn(pathEl, { title: '选择本地文件夹' });
  const closeForm = () => {
    editingId = 0;
    if (formEl) formEl.hidden = true;
    nameEl.value = '';
    pathEl.value = '';
    readOnlyEl.checked = false;
    confirmEl.textContent = '确定';
    if (errorEl) errorEl.textContent = '';
  };
  box.querySelector('#fsMountAddBtn').onclick = () => {
    if (errorEl) errorEl.textContent = '';
    if (formEl && formEl.hidden) openForm(null);
    else closeForm();
  };
  box.querySelector('#fsMountCancel').onclick = closeForm;
  box.querySelector('#fsMountConfirm').onclick = async () => {
    if (errorEl) errorEl.textContent = '';
    const name = nameEl.value.trim();
    const root = pathEl.value.trim();
    if (!name || !root) { if (errorEl) errorEl.textContent = '名称和目录不能为空'; return; }
    const old = editingMount();
    const payload = {
      name: name,
      mountPath: editingId ? old.mountPath : '/local/' + name,
      driver: 'local',
      config: JSON.stringify({ root: root }),
      readOnly: readOnlyEl.checked ? 1 : 0,
      enabled: 1,
      sort: editingId ? (old.sort || 0) : 0
    };
    if (editingId) payload.id = editingId;
    try {
      await api(editingId ? '/api/mounts/update' : '/api/mounts', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload) });
    } catch (e) {
      if (errorEl) errorEl.textContent =
        (editingId ? '保存失败：' : '添加失败：') + e;
      return;
    }
    closeForm();
    await refreshLocals();
  };
  if (ctx) {
    ctx.collectors.push(() => {
      const root = box.querySelector('#fsRoot').value.trim();
      if (!root) throw new Error('网盘根目录不能为空');
      const cur = (ctx.settings && ctx.settings.files) || {};
      const changed = root !== String(cur.root || './files');
      return changed ? { settings: { root: root } } : {};
    });
  }
  renderMounts();
}

/** 图库授权编辑：用户/组 × 可见/可管理（复用共享表单的成对 checkbox 结构） */
async function editLibAcl(lib) {
  await openAclTree({
    scope: 'media',
    resource: String(lib.id),
    title: '授权图库：' + lib.name,
    hint: '图库：未授予「查看」时不可见；上传/删除用于管理图库内容。',
  });
}


/*==================== 存储挂载（OpenList 式） ====================*/

const MOUNT_DRIVERS = {
  local: { label: '本地目录', fields: [
    { key: 'root', label: '根目录（服务器绝对路径）', def: '/mnt/data' },
  ] },
  webdav: { label: 'WebDAV', fields: [
    { key: 'url', label: '地址（http/https，含路径）', def: 'http://127.0.0.1:8090/dav/public' },
    { key: 'username', label: '用户名', def: '' },
    { key: 'password', label: '密码', type: 'password', def: '' },
    { key: 'root', label: '子目录（可选）', def: '' },
  ] },
  aliyun: { label: '阿里云盘', fields: [
    { key: 'refreshToken', label: '刷新令牌（refresh_token）', def: '' },
    { key: 'clientId', label: '应用 client_id', def: '' },
    { key: 'clientSecret', label: '应用 client_secret', type: 'password', def: '' },
    { key: 'redirectUri', label: 'OAuth 回调地址（与开放平台填写一致）',
      ph: 'https://你的域名/oauth/callback', def: '' },
    { key: 'renewApi', label: '令牌刷新服务（无自有应用时用 OpenList）',
      def: 'https://api.oplist.org/alicloud/renewapi',
      ph: 'https://api.oplist.org/alicloud/renewapi' },
    { key: 'accessToken', label: '访问令牌（可选，直接给 access_token）', type: 'password', def: '' },
    { key: 'driveId', label: '资源库 drive_id（可选）', def: '' },
    { key: 'rootFileId', label: '根目录 file_id（默认 root）', def: 'root' },
  ] },
  onedrive: { label: 'OneDrive', fields: [
    { key: 'refreshToken', label: '刷新令牌（refresh_token）', def: '' },
    { key: 'clientId', label: '应用 client_id', def: '' },
    { key: 'clientSecret', label: '应用 client_secret', type: 'password', def: '' },
    { key: 'accessToken', label: '访问令牌（可选）', type: 'password', def: '' },
    { key: 'tenant', label: '租户（默认 common）', def: 'common' },
    { key: 'driveId', label: '驱动器 id（可选，默认个人盘）', def: '' },
    { key: 'root', label: '子目录（可选，如 /Linas）', def: '' },
  ] },
  google: { label: 'Google Drive', fields: [
    { key: 'refreshToken', label: '刷新令牌（refresh_token）', def: '' },
    { key: 'clientId', label: '应用 client_id', def: '' },
    { key: 'clientSecret', label: '应用 client_secret', type: 'password', def: '' },
    { key: 'accessToken', label: '访问令牌（可选）', type: 'password', def: '' },
    { key: 'rootFolderId', label: '根目录 id（默认 root）', def: 'root' },
    { key: 'driveId', label: '共享盘 id（可选）', def: '' },
  ] },
  baidu: { label: '百度网盘', fields: [
    { key: 'clientId', label: 'AppKey（client_id）', ph: '开放平台应用页的 AppKey', def: '' },
    { key: 'clientSecret', label: 'SecretKey（client_secret）', type: 'password', ph: '开放平台应用页的 SecretKey', def: '' },
    { key: 'refreshToken', label: '刷新令牌（refresh_token，授权后获得）', ph: '用下方「换取刷新令牌」自动填入', def: '' },
    { key: 'accessToken', label: '访问令牌（access_token，可选）', type: 'password', def: '' },
    { key: 'rootDir', label: '挂载根目录（默认 /）', def: '/' },
  ] },
  sftp: { label: 'SFTP', fields: [
    { key: 'host', label: '主机', def: '' },
    { key: 'port', label: '端口（默认 22）', def: '22' },
    { key: 'username', label: '用户名', def: '' },
    { key: 'password', label: '密码', type: 'password', def: '' },
    { key: 'root', label: '根目录（可选）', def: '' },
  ] },
  smb: { label: 'SMB', fields: [
    { key: 'host', label: '主机', def: '' },
    { key: 'port', label: '端口（默认 445）', def: '445' },
    { key: 'share', label: '共享名', def: '' },
    { key: 'username', label: '用户名', def: '' },
    { key: 'password', label: '密码', type: 'password', def: '' },
    { key: 'domain', label: '域（可选）', def: '' },
    { key: 'root', label: '共享内子目录（可选）', def: '' },
  ] },
  s3: { label: 'S3 对象存储', fields: [
    { key: 'endpoint', label: 'Endpoint（http/https）', def: 'http://127.0.0.1:9000' },
    { key: 'region', label: 'Region', def: 'us-east-1' },
    { key: 'bucket', label: 'Bucket', def: '' },
    { key: 'accessKey', label: 'Access Key', def: '' },
    { key: 'secretKey', label: 'Secret Key', type: 'password', def: '' },
    { key: 'root', label: '前缀（可选）', def: '' },
    { key: 'pathStyle', label: '使用 Path-Style（MinIO 建议开启）', type: 'checkbox', def: true },
  ] },
  '123pan': { label: '123pan', fields: [
    { key: 'username', label: '账号（手机号/邮箱）', def: '' },
    { key: 'password', label: '密码', type: 'password', def: '' },
    { key: 'token', label: '访问令牌（可选，二选一）', type: 'password', def: '' },
    { key: 'rootParentId', label: '根目录 fileId（默认 0）', def: '0' },
  ] },
  quark: { label: '夸克网盘', fields: [
    { key: 'appId', label: '应用 AppID', def: '' },
    { key: 'signKey', label: '签名密钥 SignKey', type: 'password', def: '' },
    { key: 'refreshToken', label: '刷新令牌（refresh_token）', def: '' },
    { key: 'renewApi', label: '令牌刷新服务', def: 'https://api.oplist.org/quarkyun/renewapi' },
    { key: 'accessToken', label: '访问令牌（可选）', type: 'password', def: '' },
    { key: 'rootParentId', label: '根目录 fid（默认 0）', def: '0' },
  ] },
  '115': { label: '115 网盘（开放平台）', fields: [
    { key: 'accessToken', label: 'access_token', type: 'password', def: '' },
    { key: 'refreshToken', label: 'refresh_token（可选，自动续期）', type: 'password', def: '' },
    { key: 'rootParentId', label: '根目录 cid（默认 0）', def: '0' },
  ] },
  ftp: { label: 'FTP / FTPS', fields: [
    { key: 'host', label: '主机', def: '' },
    { key: 'port', label: '端口', def: '21' },
    { key: 'username', label: '用户名', def: '' },
    { key: 'password', label: '密码', type: 'password', def: '' },
    { key: 'root', label: '根目录（可选）', def: '' },
    { key: 'tls', label: '使用 FTPS（TLS）', type: 'checkbox', def: false },
  ] },
};

/** 聚合页左侧的分组（本地文件夹不在聚合页出现） */
const MOUNT_GROUPS = Object.keys(MOUNT_DRIVERS).filter(k => k !== 'local');
const MOUNT_GROUP_ORDER_KEY = 'linas_mount_group_order';

/** 用户拖拽后的分组顺序（账号级偏好；未加载时回退本机缓存，新增驱动自动追加到末尾） */
function mountGroupOrder() {
  let saved = [];
  if (state.prefsLoaded && Array.isArray(state.mountGroups)) {
    saved = state.mountGroups;
  } else {
    try { saved = JSON.parse(localStorage.getItem(MOUNT_GROUP_ORDER_KEY) || '[]'); }
    catch (e) { saved = []; }
  }
  const order = [];
  if (Array.isArray(saved)) {
    for (const id of saved) {
      if (MOUNT_GROUPS.includes(id) && !order.includes(id)) order.push(id);
    }
  }
  for (const id of MOUNT_GROUPS) if (!order.includes(id)) order.push(id);
  return order;
}

const MOUNT_HELP = {
  local: '填服务器上的绝对路径（如 <code>/mnt/data</code>）；运行 linas-web 的用户需要读写权限。',
  webdav: '填完整 URL（含路径），例如 <code>https://nas:5006/dav</code>；账号密码走 Basic 认证。',
  aliyun: '自 <b>2025-07-01</b> 起阿里云盘开放平台已暂停个人开发者申请（企业需邮件联系）。' +
    '<br>• 有企业/已有应用：填 <b>client_id / client_secret</b>，登记 <b>OAuth 回调地址</b>，' +
    '点「打开阿里云盘授权页」→ 复制回调地址里的 <code>code</code> →「换取刷新令牌」。' +
    '<br>• 个人用户：打开 <a href="https://api.oplist.org/" target="_blank" rel="noopener">OpenList 授权页</a>，' +
    '选「阿里云盘 应用登录」+「使用 OpenList 提供的参数」扫码，把 <code>refresh_token</code> 填到「刷新令牌」，' +
    'client_id/secret 留空，保留默认的令牌刷新服务即可（令牌会经 OpenList 服务器刷新，90 天有效）。',
  onedrive: '在 Azure 应用注册（个人账号可用，tenant=common）并申请 <code>offline_access</code>，授权后换 <code>refresh_token</code>。',
  google: '在 Google Cloud 创建 OAuth 客户端，授权后换 <code>refresh_token</code>；共享盘需填 <code>driveId</code>。',
  baidu: '百度网盘开放平台的应用页给出 <b>AppID / AppKey / SecretKey / SignKey</b>：' +
    '本驱动用 <b>AppKey</b> 与 <b>SecretKey</b>（即 client_id / client_secret），' +
    'AppID 与 SignKey 不需要。<code>refresh_token</code> 不在控制台：' +
    '① 填好 AppKey 后点下面「打开百度授权页」，登录授权（scope 含 basic,netdisk）；' +
    '② 把页面显示的授权码 code 填入「授权码」并点「换取刷新令牌」，会自动回填。',
  sftp: '默认 22 端口，密码认证；<code>root</code> 可限定在服务器上的子目录。',
  smb: '默认 445 端口；共享名必填；域账号时填写域。',
  s3: 'MinIO 建议开启 Path-Style；Endpoint 要带 <code>http://</code> 或 <code>https://</code>。',
  '123pan': '可直接用账号密码登录；<code>token</code> 为网页登录后的 access_token（二选一）。',
  quark: '夸克 Open：自己的应用填 <b>AppID + SignKey</b>（每个请求用 SignKey 签名）；' +
    '个人用户从 OpenList 授权页获取 <code>refresh_token</code>。不再使用 Cookie。',
  '115': '在 115 开放平台创建应用拿 <code>access_token</code>；填 <code>refresh_token</code> 可自动续期。',
  ftp: '默认 21 端口；勾选 FTPS 使用 TLS（不校验证书，适合自签）。',
};
Object.keys(MOUNT_HELP).forEach(k => { if (MOUNT_DRIVERS[k]) MOUNT_DRIVERS[k].help = MOUNT_HELP[k]; });

const MOUNT_FIELD_PH = {
  host: '192.168.1.10', port: '22', url: 'https://host:5006/dav', username: '账号',
  password: '密码', root: '/sub/dir', bucket: 'bucket', region: 'us-east-1',
  endpoint: 'http://127.0.0.1:9000', accessKey: 'AccessKey', secretKey: 'SecretKey',
  cookie: '__pus=...; __puus=...', accessToken: 'access_token',
  refreshToken: 'refresh_token', clientId: 'client_id', clientSecret: 'client_secret',
  share: 'shared', driveId: 'drive_id', rootFileId: 'root', rootFolderId: 'root',
  rootParentId: '0', rootDir: '/', domain: 'DOMAIN', tenant: 'common',
};
Object.keys(MOUNT_DRIVERS).forEach(k => (MOUNT_DRIVERS[k].fields || []).forEach(f => {
  if (!f.ph && MOUNT_FIELD_PH[f.key]) f.ph = MOUNT_FIELD_PH[f.key];
}));

function mountConfigOf(mount) {
  try { return JSON.parse((mount && mount.config) || '{}') || {}; } catch (e) { return {}; }
}

function mountConfigFields(driver, values) {
  const spec = MOUNT_DRIVERS[driver] || MOUNT_DRIVERS.local;
  const rows = spec.fields.map(f => {
    const v = values && values[f.key] !== undefined ? values[f.key] : f.def;
    if (f.type === 'checkbox') {
      return `<tr><td>${esc(f.label)}</td><td><label class="share-check">` +
        `<input class="mf" data-key="${esc(f.key)}" data-type="checkbox" type="checkbox"` +
        `${v ? ' checked' : ''}> 启用</label></td></tr>`;
    }
    return `<tr><td>${esc(f.label)}</td><td><input class="mf" data-key="${esc(f.key)}" ` +
      `type="${f.type === 'password' ? 'password' : 'text'}" value="${esc(v === null || v === undefined ? '' : String(v))}"` +
      `${f.ph ? ` placeholder="${esc(f.ph)}"` : ''}` +
      ` autocomplete="${f.type === 'password' ? 'new-password' : 'off'}" spellcheck="false"></td></tr>`;
  });
  if (driver === 'aliyun') {
    rows.push('<tr><td>获取刷新令牌</td><td>' +
      '<a id="aliyunAuthLink" href="#" class="muted">① 打开阿里云盘授权页（需先填 client_id、secret 与回调地址）</a><br>' +
      '<input id="aliyunCode" placeholder="粘贴授权后回调地址里的 code"> ' +
      '<button id="aliyunTokenBtn" type="button">② 换取刷新令牌</button> ' +
      '<span id="aliyunTokenState" class="muted"></span>' +
      '<div class="muted" style="margin-top:6px">个人开发者已停申（2025-07-01 起）：' +
        '可打开 <a href="https://api.oplist.org/" target="_blank" rel="noopener">OpenList 授权页</a>，' +
        '选「阿里云盘 应用登录」并勾选「使用 OpenList 提供的参数」，扫码后把返回的 ' +
        '<code>refresh_token</code> 填到上面的「刷新令牌」即可（client_id/secret 可留空）。</div>' +
      '</td></tr>');
  }
  if (driver === 'baidu') {
    rows.push('<tr><td>获取刷新令牌</td><td>' +
      '<a id="baiduAuthLink" href="#" class="muted">① 打开百度授权页（需先填 AppKey）</a><br>' +
      '<input id="baiduCode" placeholder="粘贴百度授权后显示的 code"> ' +
      '<button id="baiduTokenBtn" type="button">② 换取刷新令牌</button> ' +
      '<span id="baiduTokenState" class="muted"></span></td></tr>');
  }
  if (spec.help)
    rows.push('<tr><td></td><td><details class="driver-help"><summary>如何获取配置</summary>' +
      '<div class="muted">' + spec.help + '</div></details></td></tr>');
  return rows.join('');
}

/** 存储页：挂载浏览 + 文件操作 */
function mountPreviewKind(name) {
  const dot = String(name || '').lastIndexOf('.');
  const ext = dot < 0 ? '' : name.slice(dot + 1).toLowerCase();
  if (['jpg', 'jpeg', 'png', 'gif', 'webp', 'bmp', 'svg', 'avif'].includes(ext))
    return 'image';
  if (['mp4', 'webm', 'mkv', 'mov', 'm4v', 'ogv'].includes(ext))
    return 'video';
  if (['mp3', 'flac', 'wav', 'm4a', 'aac', 'ogg', 'opus'].includes(ext))
    return 'audio';
  return '';
}

function mountBasename(rel) {
  const s = String(rel || '').replace(/\/+$/, '');
  const i = s.lastIndexOf('/');
  return i < 0 ? s : s.slice(i + 1);
}

/** 分享链接（文件/目录统一弹窗；目录链接打开文件列表页） */
async function openMountShare(mount, rel) {
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML = `<div class="modal-box mount-share"><h3>分享：${esc(rel)}</h3>` +
    '<p class="muted">目录分享会打开一个免登录文件列表页；密码/过期/次数在创建时设置。</p>' +
    '<label>访问密码（留空 = 无密码）' +
      '<input id="shPwd" name="share-access-password" type="password"' +
      ' autocomplete="new-password" spellcheck="false"></label>' +
    '<label>有效期（小时，0 = 永久）' +
      '<input id="shHours" type="number" min="0" value="24"></label>' +
    '<label>最大下载次数（0 = 不限；目录按实际文件下载计）' +
      '<input id="shMax" type="number" min="0" value="0"></label>' +
    '<p id="shResult" class="muted"></p>' +
    '<div class="modal-actions"><button id="shCreate" type="button" class="primary">创建链接</button>' +
    '<button id="shCopy" type="button" hidden>复制链接</button>' +
    '<button id="shClose" type="button">关闭</button></div></div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  const pwdInput = dlg.querySelector('#shPwd');
  if (pwdInput) pwdInput.value = '';
  let linkUrl = '';
  const close = () => {
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  dlg.querySelector('#shClose').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  dlg.querySelector('#shCopy').onclick = async () => {
    if (!linkUrl) return;
    try { await navigator.clipboard.writeText(linkUrl); notify('已复制到剪贴板'); }
    catch (e) { notify('复制失败，请手动复制：' + linkUrl); }
  };
  dlg.querySelector('#shCreate').onclick = async () => {
    const pwd = dlg.querySelector('#shPwd').value;
    const hours = parseInt(dlg.querySelector('#shHours').value, 10);
    const max = parseInt(dlg.querySelector('#shMax').value, 10);
    const result = dlg.querySelector('#shResult');
    if (!isFinite(hours) || hours < 0) { result.textContent = '有效期需为不小于 0 的数字'; return; }
    if (!isFinite(max) || max < 0) { result.textContent = '次数需为不小于 0 的数字'; return; }
    result.textContent = '创建中…';
    try {
      const r = await (await api('/api/mounts/links', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: rel, password: pwd,
                               expireSec: hours * 3600, maxDownloads: max }) })).json();
      linkUrl = location.origin + r.url;
      result.innerHTML = '链接：<a href="' + esc(linkUrl) + '" target="_blank" rel="noopener">' +
        esc(linkUrl) + '</a>';
      dlg.querySelector('#shCopy').hidden = false;
      try { await navigator.clipboard.writeText(linkUrl); notify('链接已复制'); }
      catch (e) { /* 忽略：按钮仍可手动复制 */ }
    } catch (e) {
      result.textContent = '创建分享失败：' + e;
    }
  };
}

/** 本地文件夹/挂载条目详情（stat） */
async function openMountDetail(mount, rel) {
  try {
    const info = await (await api(mountApiUrl('/api/mounts/stat', mount.id, rel))).json();
    const rows = [
      ['位置', esc(mount.name) + ' / ' + esc(rel || '/')],
      ['类型', info.isDir ? '目录' : '文件'],
      ['大小', info.isDir ? '-' : humanSize(info.size)],
      ['修改时间', info.mtime ? fmtTime(info.mtime) : '-'],
      ['版本 / 收藏 / 回收站', '本地文件夹不支持'],
    ];
    modalInfo('详情', '<table class="kv">' +
      rows.map(r => '<tr><th>' + r[0] + '</th><td>' + r[1] + '</td></tr>').join('') +
      '</table>');
  } catch (e) {
    notify('读取详情失败：' + e);
  }
}

/** 文件在线预览（图片/视频/音频；不支持的类型提示下载） */
function openMountPreview(mountId, rel) {
  const kind = mountPreviewKind(rel);
  const name = mountBasename(rel);
  const inlineUrl = mountApiUrl('/api/mounts/download', mountId, rel) +
    '&ticket=' + encodeURIComponent(state.ticket || '') + '&inline=1';
  const dlUrl = mountDownloadUrl(mountId, rel);
  const body = kind === 'image'
    ? `<img class="preview-media" src="${inlineUrl}" alt="${esc(name)}">`
    : kind === 'video'
      ? `<video class="preview-media" controls playsinline src="${inlineUrl}"></video>`
      : kind === 'audio'
        ? `<audio controls src="${inlineUrl}" style="width:100%"></audio>`
        : '<p class="muted">该类型暂不支持在线预览，请下载后查看。</p>';
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML = `<div class="modal-box wide mount-preview"><h3>${esc(name)}</h3>` +
    body +
    `<div class="modal-actions"><a class="btn" href="${dlUrl}" download>下载</a>` +
    '<button id="mpClose" type="button">关闭</button></div></div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  const close = () => {
    const media = dlg.querySelector('video,audio');
    if (media) { try { media.pause(); } catch (e) { /* 忽略 */ } }
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  dlg.querySelector('#mpClose').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
}

/** 是否为绝对路径（/xxx 或 C:\\xxx）——相对路径不能作为浏览起点 */
function isAbsFsPath(p) {
  return /^[A-Za-z]:[\\/]/.test(p) || String(p).startsWith('/');
}

/** 拼子目录路径（兼容 Linux "/" 与 Windows "C:\"） */
function joinFsPath(base, name) {
  if (!base) return name;
  const sep = /^[A-Za-z]:/.test(base) ? '\\' : '/';
  return base.endsWith(sep) ? base + name : base + sep + name;
}

/**
 * 服务器路径选择弹窗（类桌面系统的目录选择器）：浏览并选定一个目录。
 * 返回所选绝对路径；取消返回 null。起始视图由后端 /api/fs/browse 决定：
 * Windows = 「此电脑」（盘符列表），Linux = 用户 home 目录。
 */
function openFsPicker(opts = {}) {
  return new Promise((resolve) => {
    let platform = '', home = '', cur = '', parentOfCur = '';
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide mount-picker path-picker">' +
      '<h3>' + esc(opts.title || '选择服务器目录') + '</h3>' +
      '<div class="picker-row"><input id="ppPath" placeholder="服务器上的绝对路径，如 /mnt/media">' +
        '<button id="ppGo" type="button">转到</button></div>' +
      '<div class="picker-crumb" id="ppCrumb"></div>' +
      '<div class="picker-list" id="ppList"></div>' +
      '<p id="ppError" class="error"></p>' +
      '<div class="modal-actions">' +
        '<button id="ppHome" type="button">主页</button>' +
        '<button id="ppRoot" type="button">根目录</button>' +
        '<button id="ppUp" type="button">上级</button>' +
        '<span style="flex:1"></span>' +
        '<button id="ppCancel" type="button">取消</button>' +
        '<button id="ppOk" type="button" class="primary">选择此目录</button>' +
      '</div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    const errEl = dlg.querySelector('#ppError');
    const listEl = dlg.querySelector('#ppList');
    const crumbEl = dlg.querySelector('#ppCrumb');
    const pathEl = dlg.querySelector('#ppPath');
    const upEl = dlg.querySelector('#ppUp');
    const okEl = dlg.querySelector('#ppOk');
    const close = (val) => {
      document.removeEventListener('keydown', onKey);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(val);
    };
    // Escape 只关本弹窗：监听挂在 dlg 上并在到达 document 前拦截，
    // 避免把底下的表单弹窗（openFormDialog 也监听 Escape）一起关掉。
    const onKey = (e) => {
      if (e.key === 'Escape') { e.stopPropagation(); close(null); }
      else if (e.key === 'Enter' && e.target === pathEl) { e.stopPropagation(); load(pathEl.value.trim()); }
    };
    dlg.addEventListener('keydown', onKey);
    const mkLink = (label, target) => {
      const a = document.createElement('a');
      a.href = '#';
      a.textContent = label;
      a.onclick = (e) => { e.preventDefault(); load(target); };
      return a;
    };
    const renderCrumb = (data) => {
      crumbEl.innerHTML = '';
      if (!data.path) { crumbEl.appendChild(mkLink('此电脑', '')); return; }
      const isWin = /^[A-Za-z]:/.test(data.path);
      const sep = isWin ? '\\' : '/';
      const parts = data.path.split(/[\\/]/).filter(Boolean);
      let acc = isWin ? parts[0] + sep : '';
      crumbEl.appendChild(mkLink(isWin ? parts[0] : '/', acc || sep));
      for (const part of parts.slice(isWin ? 1 : 0)) {
        acc = acc.endsWith(sep) ? acc + part : acc + sep + part;
        crumbEl.appendChild(document.createTextNode(' / '));
        crumbEl.appendChild(mkLink(part, acc));
      }
    };
    let firstLoad = true;
    const load = async (p) => {
      cur = p || '';
      errEl.textContent = '';
      listEl.innerHTML = '<p class="muted">加载中…</p>';
      let data;
      try {
        data = await (await api('/api/fs/browse' +
          (cur ? '?path=' + encodeURIComponent(cur) : ''))).json();
      } catch (e) {
        // 起点可能是相对路径/已失效目录：首次打开时回落到默认视图（home/此电脑），
        // 避免弹窗空白；用户之后手动输入的坏路径仍显示错误。
        if (firstLoad && cur) { firstLoad = false; return load(''); }
        firstLoad = false;
        errEl.textContent = '读取目录失败：' + e;
        listEl.innerHTML = '';
        return;
      }
      firstLoad = false;
      platform = data.platform || platform;
      home = data.home || home;
      parentOfCur = data.parent || '';
      cur = data.path || '';
      pathEl.value = cur;
      okEl.disabled = !cur;
      upEl.hidden = !cur || (!parentOfCur && platform !== 'windows');
      dlg.querySelector('#ppRoot').textContent = platform === 'windows' ? '此电脑' : '根目录';
      dlg.querySelector('#ppHome').hidden = !home;
      renderCrumb(data);
      if (data.drives) {
        listEl.innerHTML = (data.drives || []).map(d =>
          `<button type="button" class="picker-dir" data-ppl="${esc(d.path)}" data-name="${esc(d.name)}">⛖ ${esc(d.name)}</button>`
        ).join('') || '<p class="muted">没有可用磁盘</p>';
      } else {
        const dirs = data.dirs || [];
        listEl.innerHTML = (dirs.length
          ? dirs.map(d => `<button type="button" class="picker-dir" data-ppl="${esc(d)}">📁 ${esc(d)}</button>`).join('')
          : '<p class="muted">没有子目录</p>') +
          (data.truncated ? '<p class="muted">（目录过多，仅显示前 500 个）</p>' : '');
      }
      listEl.querySelectorAll('[data-ppl]').forEach(b => b.onclick = () => {
        const target = cur ? joinFsPath(cur, b.dataset.ppl) : b.dataset.ppl;
        load(target);
      });
    };
    dlg.querySelector('#ppGo').onclick = () => load(pathEl.value.trim());
    dlg.querySelector('#ppHome').onclick = () => load(home);
    dlg.querySelector('#ppRoot').onclick = () => load(platform === 'windows' ? '' : '/');
    upEl.onclick = () => {
      if (parentOfCur) load(parentOfCur);
      else if (platform === 'windows') load('');   // 盘符根的上级 = 此电脑
    };
    okEl.onclick = () => { if (cur) close(cur); };
    dlg.querySelector('#ppCancel').onclick = () => close(null);
    dlg.onclick = (e) => { if (e.target === dlg) close(null); };
    load(opts.start || '');
    if (pathEl.focus) pathEl.focus();
  });
}

/** 在「路径输入框」旁加一个「浏览」按钮：点开服务器目录选择弹窗，选中后回填。
 *  opts.multi = 输入框可含多个路径（逗号分隔，如备份源/目标）→ 追加而非覆盖。 */
function addPathBrowseBtn(input, opts = {}) {
  if (!input || input.dataset.pickBound === '1') return;
  input.dataset.pickBound = '1';
  const btn = document.createElement('button');
  btn.type = 'button';
  btn.textContent = '浏览';
  btn.style.marginLeft = '6px';
  btn.onclick = async () => {
    const first = String(input.value || '').split(/[,;]/)[0].trim();
    const start = isAbsFsPath(first) ? first : '';
    const picked = await openFsPicker({ start: start, title: opts.title });
    if (picked == null) return;
    input.value = (opts.multi && String(input.value || '').trim())
      ? input.value.trim() + ', ' + picked
      : picked;
    input.dispatchEvent(new Event('input', { bubbles: true }));
  };
  input.insertAdjacentElement('afterend', btn);
}

/** 选定目标挂载 + 目录（复制/移动/批量用） */
function pickMountTarget(opts) {
  const options = opts || {};
  return new Promise(async (resolve) => {
    let mounts = [];
    try { mounts = await (await api('/api/mounts')).json(); }
    catch (e) { notify('读取挂载失败：' + e); resolve(null); return; }
    mounts = mounts.filter(m => m.enabled);
    if (!mounts.length) { notify('没有可用的挂载'); resolve(null); return; }
    let targetMount = mounts.find(m => m.id === (options.mountId || state.mountId)) || mounts[0];
    let curPath = '';
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide mount-picker"><h3>' +
      esc(options.title || '选择目标目录') + '</h3>' +
      '<div class="picker-row"><label>目标存储</label><select id="pkMount">' +
        mounts.map(m => `<option value="${m.id}"${m.id === targetMount.id ? ' selected' : ''}` +
          `${m.readOnly ? ' disabled' : ''}>${esc(m.name)}${m.readOnly ? '（只读）' : ''}</option>`).join('') +
      '</select></div>' +
      '<div class="picker-crumb" id="pkCrumb"></div>' +
      '<div class="picker-list" id="pkList"></div>' +
      (options.nameLabel
        ? '<div class="picker-row"><label>' + esc(options.nameLabel) + '</label>' +
          '<input id="pkName" value="' + esc(options.name || '') + '" placeholder="名称"></div>'
        : '') +
      '<p id="pkError" class="error"></p>' +
      '<div class="modal-actions"><button id="pkNewDir" type="button">新建目录</button>' +
      '<button id="pkCancel" type="button">取消</button>' +
      '<button id="pkOk" type="button" class="primary">确定</button></div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    const listEl = dlg.querySelector('#pkList');
    const crumbEl = dlg.querySelector('#pkCrumb');
    const errEl = dlg.querySelector('#pkError');
    const close = (val) => {
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(val);
    };
    const load = async (path) => {
      curPath = path || '';
      errEl.textContent = '';
      crumbEl.innerHTML = '';
      const parts = String(curPath).split('/').filter(Boolean);
      let acc = '';
      const rootA = document.createElement('a');
      rootA.href = '#';
      rootA.textContent = targetMount.name;
      rootA.onclick = (e) => { e.preventDefault(); load(''); };
      crumbEl.appendChild(rootA);
      parts.forEach(part => {
        acc = acc ? acc + '/' + part : part;
        const sep = document.createTextNode(' / ');
        crumbEl.appendChild(sep);
        const a = document.createElement('a');
        a.href = '#';
        a.textContent = part;
        a.onclick = (e) => { e.preventDefault(); load(acc); };
        crumbEl.appendChild(a);
      });
      listEl.innerHTML = '<p class="muted">加载中…</p>';
      let data = { entries: [] };
      try {
        data = await (await api(mountApiUrl('/api/mounts/list', targetMount.id, curPath))).json();
      } catch (e) {
        errEl.textContent = '读取目录失败：' + e;
        listEl.innerHTML = '';
        return;
      }
      if (data.error) {
        errEl.textContent = data.error;
        listEl.innerHTML = '';
        return;
      }
      const dirs = (data.entries || []).filter(e => e.isDir);
      if (!dirs.length) {
        listEl.innerHTML = '<p class="muted">空目录</p>';
        return;
      }
      listEl.innerHTML = dirs.map(e =>
        `<button type="button" class="picker-dir" data-pkdir="${esc(joinRel(curPath, e.name))}">📁 ${esc(e.name)}</button>`
      ).join('');
      listEl.querySelectorAll('[data-pkdir]').forEach(b => b.onclick = () => load(b.dataset.pkdir));
    };
    dlg.querySelector('#pkMount').onchange = (e) => {
      const id = Number(e.target.value);
      const m = mounts.find(x => x.id === id);
      if (!m) return;
      targetMount = m;
      curPath = '';
      load('');
    };
    dlg.querySelector('#pkNewDir').onclick = async () => {
      const name = await modalPrompt('新目录名称', '');
      if (!name) return;
      try {
        await api('/api/mounts/mkdir', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ mount: targetMount.id,
                                 path: joinRel(curPath, name.trim()) }) });
      } catch (e) { errEl.textContent = '创建目录失败：' + e; return; }
      load(curPath);
    };
    dlg.querySelector('#pkCancel').onclick = () => close(null);
    dlg.onclick = (e) => { if (e.target === dlg) close(null); };
    dlg.querySelector('#pkOk').onclick = () => {
      const nameEl = dlg.querySelector('#pkName');
      close({ mountId: targetMount.id, path: curPath,
              name: nameEl ? nameEl.value.trim() : '' });
    };
    await load('');
  });
}

/** 挂载浏览器上下文：存储页与文件页各自维护一份浏览状态。 */
let mountCtx = null;

function mountStateStore() {
  return {
    get id() { return state.mountId; }, set id(v) { state.mountId = v; },
    get path() { return state.mountPath; }, set path(v) { state.mountPath = v; },
    get selected() { return state.mountSelected || (state.mountSelected = {}); },
    set selected(v) { state.mountSelected = v; },
    get query() { return state.mountQuery; }, set query(v) { state.mountQuery = v; },
    get sort() { return state.mountSort; }, set sort(v) { state.mountSort = v; },
    get view() { return state.mountView; }, set view(v) { state.mountView = v; },
    get readOnly() { return state.mountReadOnly; }, set readOnly(v) { state.mountReadOnly = v; },
  };
}

/** 文件页「本地文件夹」浏览状态（与存储页相互独立）。 */
function filesMountStore() {
  return {
    get id() { return state.filesMountId; }, set id(v) { state.filesMountId = v; },
    get path() { return state.filesPath; }, set path(v) { state.filesPath = v; },
    get selected() { return state.filesMountSelected || (state.filesMountSelected = {}); },
    set selected(v) { state.filesMountSelected = v; },
    get query() { return state.filesMountQuery; }, set query(v) { state.filesMountQuery = v; },
    get sort() { return state.filesMountSort; }, set sort(v) { state.filesMountSort = v; },
    get view() { return state.filesMountView; }, set view(v) { state.filesMountView = v; },
    get readOnly() { return state.filesMountReadOnly; }, set readOnly(v) { state.filesMountReadOnly = v; },
  };
}

/**
 * 存储挂载浏览器（renderMounts 的主体）。
 * @param {object} opts
 *   mounts     预取的挂载列表（缺省时请求 /api/mounts）
 *   topBar     顶部工具栏 HTML（文件页传入「位置」下拉等；缺省为存储页工具栏）
 *   shareMode  true = 文件页模式：隐藏存储设置入口与挂载下拉
 *   rerender   重渲染回调（缺省重跑 renderMounts）
 */
/**
 * 聚合页入口：页面内左侧分组 + 右侧内容，不再使用弹窗。
 * 文件页（shareMode）仍复用挂载浏览器。
 */
async function renderMounts(panel, opts = {}) {
  if (opts.shareMode)
    return renderMountBrowser(panel, opts);
  return renderMountsPage(panel);
}

/** 挂载浏览器主体（聚合页右侧 / 文件页的本地文件夹浏览）。 */
async function renderMountBrowser(panel, opts = {}) {
  const shareMode = !!opts.shareMode;
  const rerender = opts.rerender || (() => renderMountBrowser(panel, opts));
  mountCtx = shareMode ? filesMountStore() : mountStateStore();
  let mounts = opts.mounts;
  if (!mounts) {
    try { mounts = await (await api('/api/mounts')).json(); }
    catch (e) { panel.innerHTML = '<p class="error">加载失败：' + e + '</p>'; return; }
  }
  // 聚合页只显示外站驱动；本地文件夹（driver=local）只在文件页出现
  const usable = mounts.filter(m => m.enabled && (shareMode || m.driver !== 'local'));
  if (!usable.length) {
    if (shareMode) {
      panel.innerHTML = (opts.topBar || '') +
        '<p class="muted">还没有可用的本地文件夹，请联系管理员在「存储」页添加。</p>';
      return;
    }
    const anyExternal = mounts.some(m => m.driver !== 'local');
    panel.innerHTML = '<p class="muted">' + (anyExternal
      ? '左侧的外站都已停用：点「编辑」勾选「启用」后即可浏览。'
      : '还没有聚合外站。外站属于你自己的数据（只有本人可见），' +
        '点左侧对应类型分组上的「＋」添加。') + '</p>';
    return;
  }
  if (!usable.some(m => m.id === mountCtx.id)) {
    mountCtx.id = usable[0].id;
    mountCtx.path = '';
    mountCtx.selected = {};
  }
  const mount = usable.find(m => m.id === mountCtx.id);
  mountCtx.readOnly = !!mount.readOnly;
  if (!mount.readOnly && !mountCtx.path)
    mountCtx.path = '';
  let favSet = new Set();
  if (shareMode && !(opts.reuse && state.mountFavSet instanceof Set)) {
    try {
      const f = await (await api('/api/files/favorites')).json();
      favSet = new Set((f.entries || []).map(e => (e.share || '') + '|' + e.path));
      state.mountFavSet = favSet;
    } catch (e) { favSet = new Set(); }
  } else if (shareMode) {
    favSet = state.mountFavSet;
  }

  const listKey = mountCtx.id + '|' + (mountCtx.path || '');
  let data;
  if (opts.reuse && state.filesMountData && state.filesMountData.key === listKey) {
    data = { entries: state.filesMountData.entries, error: '' };
  } else {
    data = { entries: [], error: '' };
    try {
      data = await (await api(mountApiUrl('/api/mounts/list', mountCtx.id, mountCtx.path))).json();
      state.filesMountData = { key: listKey, entries: data.entries || [] };
    } catch (e) {
      data = { entries: [], error: String(e) };
    }
  }
  const parts = String(mountCtx.path || '').split('/').filter(Boolean);
  const crumb = [`<a data-mcrumb="" href="#">${esc(mount.name)}</a>`];
  let acc = '';
  parts.forEach(p => {
    acc = acc ? acc + '/' + p : p;
    crumb.push(`<a data-mcrumb="${esc(acc)}" href="#">${esc(p)}</a>`);
  });

  let entries = (data.entries || []).slice();
  const q = String(mountCtx.query || '').trim().toLowerCase();
  if (q)
    entries = entries.filter(e => e.name.toLowerCase().includes(q));
  const sortSpec = String(mountCtx.sort || 'name_asc').split('_');
  const sortKey = sortSpec[0] || 'name';
  const sortMul = sortSpec[1] === 'desc' ? -1 : 1;
  entries.sort((a, b) => {
    if (!!a.isDir !== !!b.isDir)
      return a.isDir ? -1 : 1;
    let r = 0;
    if (sortKey === 'size')
      r = (a.size || 0) - (b.size || 0);
    else if (sortKey === 'time')
      r = (a.mtime || 0) - (b.mtime || 0);
    else
      r = a.name.localeCompare(b.name, 'zh-CN');
    return r * sortMul;
  });
  const selected = mountCtx.selected || {};
  const selectedCount = Object.keys(selected).length;

  const rootInfo = opts.rootInfo || {};
  const caps = rootInfo.capabilities || {};
  const sharesForSelect = opts.shares || [];
  const writable = shareMode ? (!!rootInfo.writable && !mount.readOnly) : !mount.readOnly;
  const driverLabel = (MOUNT_DRIVERS[mount.driver] || {}).label || mount.driver;
  const filterTools =
    '<div class="drive-search">' +
      '<input id="mountSearch" name="mount-query" type="search" autocomplete="off"' +
      ' spellcheck="false" data-lpignore="true" data-1p-ignore="true"' +
      ' placeholder="搜索当前目录" value="' + esc(mountCtx.query || '') + '">' +
      '<button id="mountSearchClear" class="search-ico" type="button" title="清除" hidden>✕</button>' +
      '<button id="mountSearchGo" class="search-ico" type="button" title="搜索" aria-label="搜索">' +
        '<svg viewBox="0 0 24 24" aria-hidden="true"><circle cx="11" cy="11" r="7"/>' +
        '<path d="m20 20-4-4"/></svg>' +
      '</button>' +
    '</div>' +
    '<select id="mountSort" class="drive-sort" title="排序方式">' +
      [['name_asc', '名称 ↑'], ['name_desc', '名称 ↓'],
       ['size_desc', '大小 ↓'], ['size_asc', '大小 ↑'],
       ['time_desc', '时间 ↓'], ['time_asc', '时间 ↑']]
        .map(([v, label]) => `<option value="${v}"${mountCtx.sort === v ? ' selected' : ''}>${label}</option>`).join('') +
    '</select>' +
    '<button id="mountView" class="icon-btn" type="button" title="' +
      (mountCtx.view === 'grid' ? '列表视图' : '网格视图') + '">' +
      (mountCtx.view === 'grid' ? '☰' : '▦') + '</button>';

  const ghost = (id, label, enabled, reason) =>
    `<button${id ? ` id="${id}"` : ''} class="ghost" type="button"` +
    `${enabled ? '' : ' disabled'}${(!enabled && reason)
      ? ` title="${esc(reason)}"` : ''}>${label}</button>`;

  const shareHead = '<div class="drive-head">' +
      '<div class="drive-title">' +
        '<span class="drive-glyph">' + (mount.readOnly ? '🔒' : '📁') + '</span>' +
        '<div class="drive-title-text">' +
          '<div class="drive-name">' +
            (sharesForSelect.length ? filesLocationPicker(sharesForSelect)
                                    : esc(mount.name)) +
          '</div>' +
          '<div class="drive-sub">本地文件夹' + (writable ? '' : ' · 只读') + '</div>' +
        '</div>' +
        (mount.readOnly ? '<span class="drive-badge">只读</span>' : '') +
      '</div>' +
      '<div class="drive-actions">' +
        (writable
          ? '<label class="upload" title="上传到当前目录">上传<input id="mountUpload" type="file" multiple hidden></label>'
          : '<span class="upload disabled" title="只读位置，无法上传">上传</span>') +
        ghost('mountMkdir', '＋ 新建文件夹', writable, '只读位置，无法新建') +
        ghost('', '重建索引', isAdmin() && !!caps.index, '本地文件夹不支持索引重建') +
      '</div>' +
    '</div>';

  const defaultTopBar = shareMode ? shareHead : ('<div class="drive-head">' +
      '<div class="drive-title">' +
        '<span class="drive-glyph">' + (mount.readOnly ? '🔒' : '☁️') + '</span>' +
        '<div class="drive-title-text">' +
          '<div class="drive-name">' + esc(mount.name) + '</div>' +
          '<div class="drive-sub">' + esc(driverLabel) + '</div>' +
        '</div>' +
        (mount.readOnly ? '<span class="drive-badge">只读</span>' : '') +
      '</div>' +
      '<div class="drive-actions">' +
        (writable
          ? '<label class="upload" title="上传文件">上传<input id="mountUpload" type="file" multiple hidden></label>'
          : '<span class="upload disabled" title="只读位置，无法上传">上传</span>') +
        ghost('mountPush', '从 Linas 上传', writable, '只读位置，无法上传') +
        ghost('mountMkdir', '＋ 新建文件夹', writable, '只读位置，无法新建') +
        ghost('mountLinks', '分享链接', true) +
        ghost('mountOffline', '离线下载', shareMode ? !!state.downloadEnabled : true,
              '离线下载未启用') +
        ghost('mountTasks', '任务', shareMode ? !!state.downloadEnabled : true,
              '离线下载未启用') +
        ghost('mountZip', '打包下载', true) +
      '</div>' +
    '</div>');
  const topBar = opts.topBar !== undefined ? opts.topBar : defaultTopBar;
  const upBtn = '<button id="mountUp" class="icon-btn" type="button" title="上一级">↑</button>';
  const crumbBar = '<div class="drive-crumbs">' +
      crumb.join('<span class="crumb-sep">›</span>') + '</div>';
  const refreshBtn = '<button id="mountRefresh" class="icon-btn" type="button" title="刷新">⟳</button>';
  const pathBar = shareMode
    ? '<div class="drive-bar">' + upBtn + crumbBar +
        '<div class="drive-tools">' + filterTools + refreshBtn + '</div></div>'
    : (opts.topBar !== undefined
        ? '<div class="drive-bar"><div class="drive-tools">' + filterTools + '</div></div>'
        : '<div class="drive-bar">' + upBtn + crumbBar +
            '<div class="drive-tools">' + filterTools + refreshBtn + '</div></div>');

  let html = topBar + pathBar +
    '<div class="drive-batch" id="mountBatch"' + (selectedCount ? '' : ' hidden') + '>' +
      '<span id="mountBatchInfo">已选 ' + selectedCount + ' 项</span>' +
      '<span class="drive-batch-spacer"></span>' +
      (shareMode ? '<button id="mountBatchDownload" class="ghost" type="button">下载</button>' : '') +
      (shareMode ? '<button id="mountBatchFav" class="ghost" type="button">收藏</button>' : '') +
      '<button id="mountBatchCopy" class="ghost" type="button">复制</button>' +
      '<button id="mountBatchMove" class="ghost" type="button">移动</button>' +
      '<button id="mountBatchDelete" class="danger" type="button">删除</button>' +
      '<button id="mountBatchClear" class="ghost" type="button">取消选择</button>' +
    '</div>';

  const actionsHtml = (rel, e, compact) => {
    let out = '';
    if (shareMode) {
      // 与网盘行保持同一组主操作；本地专有的预览/转存/分享/复制/移动收进「⋯」
      const canShare = !!caps.shareLink;
      const fav = favSet.has('mount:' + mount.id + '|' + rel);
      const favBtn = `<button type="button" data-fav="${esc(rel)}"` +
        ` data-fav-share="mount:${mount.id}"${fav ? ' data-fav-on="1"' : ''}>` +
        `${fav ? '取消收藏' : '收藏'}</button>`;
      const transfer = `<button type="button" data-msave="${esc(rel)}"` +
        ` data-msavedir="${e.isDir ? '1' : '0'}"` +
        ` data-msavesize="${e.isDir ? '' : (e.size || 0)}">转存</button>`;
      const shareBtn = (e.isDir && canShare)
        ? `<button type="button" data-mshare="${esc(rel)}">分享</button>` : '';
      if (e.isDir)
        out += `<a class="btn" href="${mountZipUrl(mountCtx.id, rel)}" title="下载文件夹（ZIP）">下载</a>`;
      else
        out += `<a class="btn" href="${mountDownloadUrl(mountCtx.id, rel)}" download title="下载">下载</a>`;
      out += `<button type="button" data-mdetail="${esc(rel)}" title="详情">详情</button>`;
      if (compact) {
        out += transfer + shareBtn + favBtn;
        out += writable
          ? `<button type="button" data-mdel="${esc(rel)}" class="danger" title="删除">删除</button>`
          : '<button type="button" disabled title="只读位置">删除</button>';
        return out;
      }
      out += `<span class="act-more-wrap">` +
        `<button type="button" class="act-more" data-mmore="${esc(rel)}" title="更多操作">⋯</button>` +
        `<span class="act-menu" data-mmenu="${esc(rel)}">` +
          (!e.isDir && mountPreviewKind(rel)
            ? `<button type="button" data-mpreview="${esc(rel)}">预览</button>` : '') +
          favBtn + transfer + shareBtn +
          (writable
            ? `<button type="button" data-mcopy="${esc(rel)}">复制</button>` +
              `<button type="button" data-mmove="${esc(rel)}">移动</button>` +
              `<button type="button" data-mrename="${esc(rel)}">重命名</button>`
            : '') +
        `</span></span>`;
      out += writable
        ? `<button type="button" data-mdel="${esc(rel)}" class="danger" title="删除">删除</button>`
        : '<button type="button" disabled title="只读位置">重命名</button>' +
          '<button type="button" disabled title="只读位置">删除</button>';
      return out;
    }
    if (!e.isDir && !compact)
      out += `<button type="button" data-mpreview="${esc(rel)}" title="预览">预览</button>`;
    if (e.isDir)
      out += `<a class="btn" href="${mountZipUrl(mountCtx.id, rel)}" title="下载文件夹（ZIP）">下载</a>`;
    else
      out += `<a class="btn" href="${mountDownloadUrl(mountCtx.id, rel)}" download title="下载">下载</a>`;
    out += `<button type="button" data-msave="${esc(rel)}"` +
      ` data-msavedir="${e.isDir ? '1' : '0'}"` +
      ` data-msavesize="${e.isDir ? '' : (e.size || 0)}"` +
      ` title="转存到 Linas 文件">转存</button>`;
    if (e.isDir)
      out += `<button type="button" data-mshare="${esc(rel)}" title="分享">分享</button>`;
    if (!writable) {
      out += '<button type="button" disabled title="只读位置">重命名</button>' +
             '<button type="button" disabled title="只读位置">删除</button>';
    } else if (compact) {
      out += `<button type="button" data-mdel="${esc(rel)}" class="danger" title="删除">删除</button>`;
    } else {
      out += `<span class="act-more-wrap">` +
        `<button type="button" class="act-more" data-mmore="${esc(rel)}" title="更多操作">⋯</button>` +
        `<span class="act-menu" data-mmenu="${esc(rel)}">` +
          `<button type="button" data-mcopy="${esc(rel)}">复制</button>` +
          `<button type="button" data-mmove="${esc(rel)}">移动</button>` +
          `<button type="button" data-mrename="${esc(rel)}">重命名</button>` +
        `</span></span>` +
        `<button type="button" data-mdel="${esc(rel)}" class="danger" title="删除">删除</button>`;
    }
    return out;
  };

  if (data.error) {
    html += '<div class="drive-empty error"><div class="drive-empty-icon">⚠️</div>' +
      '<p class="error">' + esc(data.error) + '</p></div>';
  } else if (!entries.length) {
    html += '<div class="drive-empty"><div class="drive-empty-icon">' + (q ? '🔍' : '📂') + '</div>' +
      '<p>' + (q ? '没有匹配的文件' : '这里还是空的') + '</p>' +
      (q ? '' : '<span class="muted">' +
        (writable ? '点右上角「上传」添加文件' : '只读挂载，暂无文件') + '</span>') +
      '</div>';
  } else if (mountCtx.view === 'grid') {
    html += '<div class="mount-grid">' + entries.map(e => {
      const rel = joinRel(mountCtx.path, e.name);
      const kind = e.isDir ? '' : mountPreviewKind(e.name);
      const icon = e.isDir ? '📁'
        : kind === 'image' ? '🖼️' : kind === 'video' ? '🎬'
        : kind === 'audio' ? '🎵' : '📄';
      return `<div class="mount-card" data-mrow="${esc(rel)}">` +
        `<label class="mc-check"><input type="checkbox" data-msel="${esc(rel)}"` +
          `${selected[rel] ? ' checked' : ''}></label>` +
        `<div class="mc-open" data-mopen="${esc(rel)}" data-misdir="${e.isDir ? '1' : '0'}"` +
          ` title="${esc(e.name)}">` +
          `<div class="mc-icon">${icon}</div>` +
          `<div class="mc-name">${esc(e.name)}</div>` +
          `<div class="mc-meta">${e.isDir ? '文件夹' : humanSize(e.size)}` +
            `${e.mtime ? ' · ' + fmtTime(e.mtime) : ''}</div>` +
        `</div>` +
        `<div class="mc-acts">${actionsHtml(rel, e, true)}</div>` +
      `</div>`;
    }).join('') + '</div>';
  } else {
    html += '<div class="drive-list"><table class="files mount-files">' +
      '<thead><tr><th class="sel"><input type="checkbox" id="mountSelAll" title="全选"></th>' +
      '<th class="col-name">名称</th><th class="col-size">大小</th>' +
      '<th class="col-time">修改时间</th><th class="col-acts"></th></tr></thead><tbody>';
    for (const e of entries) {
      const rel = joinRel(mountCtx.path, e.name);
      const isDir = !!e.isDir;
      const kind = isDir ? '' : mountPreviewKind(e.name);
      const icon = isDir ? '📁'
        : kind === 'image' ? '🖼️' : kind === 'video' ? '🎬'
        : kind === 'audio' ? '🎵' : '📄';
      const open = isDir
        ? `<a href="#" data-mdir="${esc(rel)}" title="${esc(e.name)}">`
        : (kind ? `<a href="#" data-mpreview="${esc(rel)}" title="${esc(e.name)}">`
                : `<a href="${mountDownloadUrl(mountCtx.id, rel)}" title="${esc(e.name)}">`);
      html += `<tr data-mrow="${esc(rel)}">` +
        `<td class="sel" data-label="选择"><input type="checkbox" data-msel="${esc(rel)}"` +
          `${selected[rel] ? ' checked' : ''}></td>` +
        `<td class="name" data-label="名称">${open}` +
          `<span class="file-ico${isDir ? ' dir' : ''}">${icon}</span>` +
          `<span class="file-name">${esc(e.name)}</span></a></td>` +
        `<td class="size" data-label="大小">${isDir ? '—' : humanSize(e.size)}</td>` +
        `<td class="time" data-label="修改时间">${e.mtime ? fmtTime(e.mtime) : '—'}</td>` +
        `<td class="acts" data-label="操作">${actionsHtml(rel, e)}</td></tr>`;
    }
    html += '</tbody></table></div>';
  }
  panel.innerHTML = html;
  bindMounts(panel, mount, rerender);
}

function mountApiUrl(path, id, rel) {
  const q = new URLSearchParams({ mount: String(id || ''), path: rel || '' });
  return path + '?' + q.toString();
}

function mountDownloadUrl(id, rel) {
  return mountApiUrl('/api/mounts/download', id, rel) +
    '&ticket=' + encodeURIComponent(state.ticket || '');
}

/** 触发一次浏览器下载（多选批量时逐个调用，中间留间隔避免被拦截） */
function triggerBrowserDownload(url) {
  const a = document.createElement('a');
  a.href = url;
  a.download = '';
  a.style.display = 'none';
  document.body.appendChild(a);
  a.click();
  a.remove();
}

/** 文件夹打包下载：服务端按目录实时打 ZIP 流式返回 */
function mountZipUrl(id, rel) {
  return mountApiUrl('/api/mounts/zip', id, rel) +
    '&ticket=' + encodeURIComponent(state.ticket || '');
}

/**
 * 转存：把挂载里的文件/目录复制进 Linas（我的网盘或本地文件夹）。
 * 目标根下拉选择，目录用浏览的方式挑选（不需要手输路径）。
 */
/**
 * 目录选择器（转存 / 离线下载共用）：网盘、共享或本地文件夹。
 * opts: { roots, rootKey, path, listEl, crumbEl, upEl, currentEl,
 *         prefix, onBusy(busy), onError(msg) }
 * 返回 { load, reload, setRoot, root, path }。
 */
function createMountDirPicker(opts) {
  const roots = opts.roots || [];
  let root = roots.find(r => r.key === opts.rootKey) || roots[0] || null;
  let cur = opts.path || '';
  let seq = 0;
  const listEl = opts.listEl;
  const crumbEl = opts.crumbEl;
  const upEl = opts.upEl;
  const currentEl = opts.currentEl;
  const prefix = opts.prefix || '将保存到：';
  const setBusy = opts.onBusy || (() => {});
  const setError = opts.onError || (() => {});

  const renderCurrent = () => {
    if (!currentEl) return;
    const text = root
      ? root.label + (cur ? ' / ' + cur.split('/').join(' / ') : '') : '';
    currentEl.innerHTML = esc(prefix) + ' <b>' + esc(text) + '</b>';
  };

  const renderCrumb = () => {
    if (!crumbEl || !root) return;
    const parts = String(cur || '').split('/').filter(Boolean);
    let html = '<a href="#" data-crumb="">' + esc(root.label) + '</a>';
    let acc = '';
    parts.forEach(p => {
      acc = acc ? acc + '/' + p : p;
      html += '<span class="sep">›</span><a href="#" data-crumb="' +
        esc(acc) + '">' + esc(p) + '</a>';
    });
    crumbEl.innerHTML = html;
    crumbEl.querySelectorAll('[data-crumb]').forEach(a => {
      a.onclick = (e) => { e.preventDefault(); load(a.dataset.crumb); };
    });
  };

  const load = async (p) => {
    if (!root) return;
    const my = ++seq;
    cur = p || '';
    setError('');
    renderCurrent();
    renderCrumb();
    if (upEl) upEl.disabled = !cur;
    listEl.innerHTML = '<p class="transfer-empty muted">加载中…</p>';
    setBusy(true);
    let data;
    try {
      const key = String(root.key || '');
      if (key.startsWith('mount:')) {
        data = await (await api('/api/mounts/list?mount=' +
          encodeURIComponent(key.slice(6)) +
          '&path=' + encodeURIComponent(cur))).json();
      } else if (key.startsWith('share:')) {
        data = await (await api('/api/files?share=' +
          encodeURIComponent(key.slice(6)) +
          '&path=' + encodeURIComponent(cur))).json();
      } else {
        data = await (await api('/api/files?share=&path=' +
          encodeURIComponent(cur))).json();
      }
    } catch (e) {
      if (my !== seq) return;
      listEl.innerHTML = '<p class="transfer-empty error">读取目录失败：' +
        esc(String(e)) + '</p>';
      setBusy(false);
      return;
    }
    if (my !== seq) return;          // 快速切换时丢弃过期结果
    if (data.error) {
      listEl.innerHTML = '<p class="transfer-empty error">' +
        esc(data.error) + '</p>';
      setBusy(false);
      return;
    }
    const dirs = (data.entries || []).filter(e => e.isDir)
      .sort((a, b) => a.name.localeCompare(b.name, 'zh-CN'));
    listEl.innerHTML = dirs.length
      ? dirs.map(d => '<button type="button" class="transfer-dir" data-dir="' +
          esc(joinRel(cur, d.name)) + '"><span class="ico">📁</span>' +
          '<span class="nm">' + esc(d.name) + '</span></button>').join('')
      : '<p class="transfer-empty muted">' +
        (cur ? '这个目录下没有子文件夹' : '还没有子文件夹') + '</p>';
    listEl.querySelectorAll('[data-dir]').forEach(b =>
      b.onclick = () => load(b.dataset.dir));
    setBusy(false);
  };

  if (upEl) upEl.onclick = () => {
    const parts = String(cur || '').split('/').filter(Boolean);
    parts.pop();
    load(parts.join('/'));
  };

  const setRoot = (key) => {
    root = roots.find(r => r.key === key) || roots[0] || null;
    load('');
  };

  return {
    load, setRoot,
    reload: () => load(cur),
    get root() { return root; },
    get path() { return cur; },
  };
}

async function saveMountEntry(mount, rel, isDir, size) {
  const name = mountBasename(rel);
  const sizeText = isDir ? '文件夹' : (size > 0 ? humanSize(size) : '');
  let allRoots = [];
  try { allRoots = await (await api('/api/files/roots')).json(); }
  catch (e) { notify('读取目标位置失败：' + e); return; }
  allRoots = (allRoots || []).filter(r =>
    r.kind === 'private' || r.kind === 'mount');
  const roots = allRoots.filter(r => r.writable !== false);
  const readOnlyRoots = allRoots.filter(r => r.writable === false);
  if (!roots.length) {
    const names = readOnlyRoots.map(r => r.label).filter(Boolean).join('、');
    notify('没有可写入的位置' + (names ? '（' + names + ' 为只读）' : ''));
    return;
  }
  const readOnlyNames = readOnlyRoots.map(r => r.label).filter(Boolean).join('、');

  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML =
    '<div class="modal-box wide transfer-dialog">' +
      '<h3>转存到 Linas</h3>' +
      '<div class="transfer-source">' +
        '<span class="transfer-ico">' + (isDir ? '📁' : '📄') + '</span>' +
        '<div class="transfer-src-text">' +
          '<div class="transfer-name">' + esc(name) + '</div>' +
          '<div class="transfer-sub">来自 ' + esc(mount.name) +
            (sizeText ? ' · ' + esc(sizeText) : '') +
            ' · ' + esc(rel) + '</div>' +
        '</div>' +
      '</div>' +
      '<label class="transfer-root">保存到' +
        '<select id="svRoot">' + allRoots.map(r => {
          const ro = r.writable === false;
          return '<option value="' + esc(r.key) + '"' + (ro ? ' disabled' : '') +
            (r.key === roots[0].key ? ' selected' : '') + '>' +
            esc(r.label) +
            (ro ? ' · 只读，不可写入' : '') + '</option>';
        }).join('') +
        '</select></label>' +
      (readOnlyNames
        ? '<p class="picker-note muted">' + esc(readOnlyNames) +
          ' 为只读位置，不能作为保存目标；可把其中不含网盘数据的' +
          '可写子目录单独登记为本地文件夹。</p>'
        : '') +
      '<div class="transfer-browse">' +
        '<div class="transfer-pathbar">' +
          '<button id="svUp" class="icon-btn" type="button" title="上一级">↑</button>' +
          '<div class="transfer-crumbs" id="svCrumb"></div>' +
          '<button id="svRefresh" class="icon-btn" type="button" title="刷新">⟳</button>' +
        '</div>' +
        '<div class="transfer-list" id="svList"></div>' +
      '</div>' +
      '<p class="transfer-current" id="svCurrent"></p>' +
      '<p id="svError" class="error"></p>' +
      '<div class="modal-actions">' +
        '<button id="svCancel" type="button">取消</button>' +
        '<button id="svStart" type="button" class="primary">开始转存</button>' +
      '</div>' +
    '</div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  openModalCount++;

  const startEl = dlg.querySelector('#svStart');
  const errEl = dlg.querySelector('#svError');
  let closed = false;
  const close = () => {
    if (closed) return;
    closed = true;
    document.removeEventListener('keydown', onKey);
    openModalCount = Math.max(0, openModalCount - 1);
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  const onKey = (e) => {
    if (e.key === 'Escape') { e.stopPropagation(); close(); }
  };
  document.addEventListener('keydown', onKey);

  const picker = createMountDirPicker({
    roots,
    rootKey: roots[0].key,
    path: '',
    listEl: dlg.querySelector('#svList'),
    crumbEl: dlg.querySelector('#svCrumb'),
    upEl: dlg.querySelector('#svUp'),
    currentEl: dlg.querySelector('#svCurrent'),
    onBusy: (busy) => { startEl.disabled = busy; },
    onError: (msg) => { errEl.textContent = msg; },
  });

  dlg.querySelector('#svRoot').onchange = (e) => picker.setRoot(e.target.value);
  dlg.querySelector('#svRefresh').onclick = () => picker.reload();
  dlg.querySelector('#svCancel').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };

  startEl.onclick = async () => {
    if (!picker.root) return;
    startEl.disabled = true;
    startEl.textContent = '开始中…';
    let job;
    try {
      job = await (await api('/api/mounts/save', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: rel,
                               root: picker.root.key, dir: picker.path }) })).json();
    } catch (e) {
      errEl.textContent = '转存失败：' + e;
      startEl.disabled = false;
      startEl.textContent = '开始转存';
      return;
    }
    close();
    notify('开始转存：' + name);
    const timer = setInterval(async () => {
      let st;
      try {
        st = await (await api('/api/mounts/save?id=' + encodeURIComponent(job.id))).json();
      } catch (e) {
        clearInterval(timer);
        notify('转存状态读取失败：' + e);
        return;
      }
      if (st.state === 'done') {
        clearInterval(timer);
        notify('已转存到' + (st.target ? '：' + st.target : ''));
      } else if (st.state === 'failed') {
        clearInterval(timer);
        notify('转存失败：' + (st.error || st.name));
      }
    }, 1500);
  };

  await picker.load('');
}

/**
 * 从 Linas 上传：把我的网盘/本地文件夹里的文件或目录上传到聚合外站的当前目录。
 * 来源浏览支持多选（文件与文件夹），后端按条目建任务（kind=push），进度在「任务」里看。
 */
async function pushFromLinas(mount, dstDir, onDone) {
  let allRoots = [];
  try { allRoots = await (await api('/api/files/roots')).json(); }
  catch (e) { notify('读取来源位置失败：' + e); return; }
  allRoots = (allRoots || []).filter(r => r.kind === 'private' || r.kind === 'mount');
  if (!allRoots.length) {
    notify('没有可作为来源的位置');
    return;
  }
  const dstText = mount.name + (dstDir ? ' / ' + dstDir.split('/').join(' / ') : '');

  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML =
    '<div class="modal-box wide transfer-dialog">' +
      '<h3>从 Linas 上传到 ' + esc(mount.name) + '</h3>' +
      '<p class="transfer-current">上传到：' + esc(dstText || '/ (根目录)') + '</p>' +
      '<label class="transfer-root">来源' +
        '<select id="puRoot">' + allRoots.map(r =>
          '<option value="' + esc(r.key) + '"' +
          (r.key === allRoots[0].key ? ' selected' : '') + '>' +
          esc(r.label) + '</option>').join('') +
        '</select></label>' +
      '<div class="transfer-browse">' +
        '<div class="transfer-pathbar">' +
          '<button id="puUp" class="icon-btn" type="button" title="上一级">↑</button>' +
          '<div class="transfer-crumbs" id="puCrumb"></div>' +
          '<button id="puRefresh" class="icon-btn" type="button" title="刷新">⟳</button>' +
        '</div>' +
        '<div class="transfer-list" id="puList"></div>' +
      '</div>' +
      '<p class="transfer-current" id="puCurrent"></p>' +
      '<p id="puError" class="error"></p>' +
      '<div class="modal-actions">' +
        '<span class="muted" id="puCount">已选 0 项</span>' +
        '<span style="flex:1"></span>' +
        '<button id="puCancel" type="button">取消</button>' +
        '<button id="puStart" type="button" class="primary" disabled>开始上传</button>' +
      '</div>' +
    '</div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  openModalCount++;

  const startEl = dlg.querySelector('#puStart');
  const errEl = dlg.querySelector('#puError');
  const countEl = dlg.querySelector('#puCount');
  const listEl = dlg.querySelector('#puList');
  let cur = '';
  const sel = new Map();          // rel → {name,isDir}
  let seq = 0;

  const close = () => {
    document.removeEventListener('keydown', onKey);
    openModalCount = Math.max(0, openModalCount - 1);
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  const onKey = (e) => {
    if (e.key === 'Escape') { e.stopPropagation(); close(); }
  };
  document.addEventListener('keydown', onKey);
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  dlg.querySelector('#puCancel').onclick = close;

  const updateCount = () => {
    countEl.textContent = '已选 ' + sel.size + ' 项';
    startEl.disabled = sel.size === 0;
  };
  const renderCrumb = () => {
    const root = allRoots.find(r => r.key === curRoot) || allRoots[0];
    let html = '<a href="#" data-crumb="">' + esc(root.label) + '</a>';
    let acc = '';
    String(cur || '').split('/').filter(Boolean).forEach(p => {
      acc = acc ? acc + '/' + p : p;
      html += '<span class="sep">›</span><a href="#" data-crumb="' +
        esc(acc) + '">' + esc(p) + '</a>';
    });
    const crumbEl = dlg.querySelector('#puCrumb');
    crumbEl.innerHTML = html;
    crumbEl.querySelectorAll('[data-crumb]').forEach(a => {
      a.onclick = (e) => { e.preventDefault(); load(a.dataset.crumb); };
    });
  };
  const renderCurrent = () => {
    const root = allRoots.find(r => r.key === curRoot) || allRoots[0];
    dlg.querySelector('#puCurrent').innerHTML = '来源：' +
      '<b>' + esc(root.label + (cur ? ' / ' + cur.split('/').join(' / ') : '')) + '</b>';
  };
  const renderRow = (e) => {
    const rel = cur ? cur + '/' + e.name : e.name;
    const checked = sel.has(rel);
    const glyph = e.isDir ? '📁' : '📄';
    const sizeText = e.isDir ? '文件夹' : (e.size > 0 ? humanSize(e.size) : '');
    return '<label class="push-item" data-rel="' + esc(rel) + '">' +
      '<input type="checkbox" data-pick="' + esc(rel) + '"' +
        ' data-name="' + esc(e.name) + '" data-dir="' + (e.isDir ? '1' : '0') + '"' +
        (checked ? ' checked' : '') + '>' +
      '<span class="ico">' + glyph + '</span>' +
      '<span class="nm">' + esc(e.name) + '</span>' +
      (e.isDir
        ? '<button type="button" class="push-open" data-open="' + esc(rel) + '">打开</button>'
        : '<span class="muted sz">' + esc(sizeText) + '</span>') +
      '</label>';
  };
  const load = async (p) => {
    const my = ++seq;
    cur = p || '';
    setError('');
    renderCurrent();
    renderCrumb();
    dlg.querySelector('#puUp').disabled = !cur;
    listEl.innerHTML = '<p class="transfer-empty muted">加载中…</p>';
    let data;
    try {
      const key = String(curRoot || '');
      if (key.startsWith('mount:')) {
        data = await (await api('/api/mounts/list?mount=' +
          encodeURIComponent(key.slice(6)) +
          '&path=' + encodeURIComponent(cur))).json();
      } else {
        data = await (await api('/api/files?share=&path=' +
          encodeURIComponent(cur))).json();
      }
    } catch (e) {
      if (my !== seq) return;
      listEl.innerHTML = '<p class="transfer-empty error">读取目录失败：' +
        esc(String(e)) + '</p>';
      return;
    }
    if (my !== seq) return;
    if (data.error) {
      listEl.innerHTML = '<p class="transfer-empty error">' +
        esc(data.error) + '</p>';
      return;
    }
    const entries = (data.entries || []).slice()
      .sort((a, b) => (!!b.isDir - !!a.isDir) ||
        a.name.localeCompare(b.name, 'zh-CN'));
    listEl.innerHTML = entries.length
      ? entries.map(renderRow).join('')
      : '<p class="transfer-empty muted">这个目录是空的</p>';
    listEl.querySelectorAll('[data-pick]').forEach(box => {
      box.addEventListener('click', (e) => e.stopPropagation());
      box.addEventListener('change', () => {
        const rel = box.dataset.pick;
        if (box.checked) {
          sel.set(rel, { name: box.dataset.name, isDir: box.dataset.dir === '1' });
        } else {
          sel.delete(rel);
        }
        updateCount();
      });
    });
    listEl.querySelectorAll('[data-open]').forEach(b => {
      b.onclick = (e) => { e.preventDefault(); e.stopPropagation(); load(b.dataset.open); };
    });
  };
  const setError = (msg) => { errEl.textContent = msg || ''; };
  let curRoot = allRoots[0].key;

  dlg.querySelector('#puRoot').onchange = (e) => {
    curRoot = e.target.value;
    load('');
  };
  dlg.querySelector('#puUp').onclick = () => {
    const parts = String(cur || '').split('/').filter(Boolean);
    parts.pop();
    load(parts.join('/'));
  };
  dlg.querySelector('#puRefresh').onclick = () => load(cur);
  updateCount();

  startEl.onclick = async () => {
    if (!sel.size) return;
    startEl.disabled = true;
    startEl.textContent = '开始中…';
    let resp;
    try {
      resp = await (await api('/api/mounts/push', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: dstDir,
                               root: curRoot, paths: Array.from(sel.keys()) }) })).json();
    } catch (e) {
      setError('上传失败：' + e);
      startEl.disabled = false;
      startEl.textContent = '开始上传';
      return;
    }
    if (resp.error) {
      setError(resp.error);
      startEl.disabled = false;
      startEl.textContent = '开始上传';
      return;
    }
    const n = (resp.jobs || []).length;
    close();
    notify('开始上传 ' + n + ' 项到 ' + mount.name + '，进度见「任务」');
    if (typeof onDone === 'function') onDone();
  };

  await load('');
}

function bindMounts(panel, mount, rerender) {
  bindFilesLocation(panel, state.filesRoots || []);
  panel.querySelectorAll('[data-mdetail]').forEach(b => b.onclick = () => {
    openMountDetail(mount, b.dataset.mdetail);
  });
  panel.querySelectorAll('[data-fav]').forEach(b => b.onclick = async (ev) => {
    ev.stopPropagation();
    const shareKey = b.dataset.favShare || ('mount:' + mount.id);
    const next = b.dataset.favOn !== '1';
    try {
      await api('/api/files/favorite?share=' + encodeURIComponent(shareKey) +
                '&path=' + encodeURIComponent(b.dataset.fav), {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ share: shareKey, path: b.dataset.fav, favorite: next })
      });
    } catch (e) { notify((next ? '收藏' : '取消收藏') + '失败：' + e); return; }
    rerender();
  });
  panel.querySelectorAll('[data-mmore]').forEach(b => b.onclick = (ev) => {
    ev.stopPropagation();
    const wrap = b.closest('.act-more-wrap');
    const menu = wrap && wrap.querySelector('.act-menu');
    if (!menu) return;
    const wasOpen = menu.classList.contains('open');
    panel.querySelectorAll('.act-menu.open').forEach(m => m.classList.remove('open'));
    if (!wasOpen) menu.classList.add('open');
  });
  panel.querySelectorAll('[data-mcrumb]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    mountCtx.path = a.dataset.mcrumb || '';
    rerender();
  });
  panel.querySelectorAll('[data-mdir]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    mountCtx.path = a.dataset.mdir || '';
    rerender();
  });
  const up = panel.querySelector('#mountUp');
  if (up) up.onclick = () => {
    const parts = String(mountCtx.path || '').split('/').filter(Boolean);
    parts.pop();
    mountCtx.path = parts.join('/');
    rerender();
  };
  const refresh = panel.querySelector('#mountRefresh');
  if (refresh) refresh.onclick = () => rerender();
  const zipBtn = panel.querySelector('#mountZip');
  if (zipBtn) zipBtn.onclick = () => {
    location.href = mountZipUrl(mount.id, mountCtx.path);
  };
  const mkdir = panel.querySelector('#mountMkdir');
  if (mkdir) mkdir.onclick = async () => {
    const name = await modalPrompt('新建目录名称');
    if (!name) return;
    try {
      await api('/api/mounts/mkdir', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: joinRel(mountCtx.path, name.trim()) }) });
    } catch (e) { notify('创建失败：' + e); return; }
    rerender();
  };
  const upload = panel.querySelector('#mountUpload');
  if (upload) upload.onchange = async () => {
    const files = Array.from(upload.files || []);
    if (!files.length) return;
    const result = await uploadFilesWithProgress(files,
      f => mountApiUrl('/api/mounts/upload', mount.id, joinRel(mountCtx.path, f.name)));
    if (result.canceled) notify(`已取消上传：成功 ${result.ok} 个`);
    rerender();
  };
  const pushBtn = panel.querySelector('#mountPush');
  if (pushBtn) pushBtn.onclick = () => {
    pushFromLinas(mount, mountCtx.path, rerender);
  };
  panel.querySelectorAll('[data-mrename]').forEach(b => b.onclick = async () => {
    const rel = b.dataset.mrename;
    const oldName = rel.split('/').pop();
    const nn = await modalPrompt('新名称', oldName);
    if (!nn || nn === oldName) return;
    try {
      await api('/api/mounts/rename', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: rel, newName: nn.trim() }) });
    } catch (e) { notify('重命名失败：' + e); return; }
    rerender();
  });
  panel.querySelectorAll('[data-mdel]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('删除 ' + b.dataset.mdel + '？此操作不可恢复。',
                             { danger: true, okText: '删除' }))) return;
    try {
      await api('/api/mounts/delete', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mount: mount.id, path: b.dataset.mdel }) });
    } catch (e) { notify('删除失败：' + e); return; }
    rerender();
  });
  // ---- 搜索（即时过滤当前行，不重拉目录）----
  const search = panel.querySelector('#mountSearch');
  const searchClearBtn = panel.querySelector('#mountSearchClear');
  const applyMountFilter = () => {
    const q = (search ? search.value : '').trim().toLowerCase();
    if (searchClearBtn) searchClearBtn.hidden = !q;
    panel.querySelectorAll('[data-mrow]').forEach(tr => {
      const show = !q || mountBasename(tr.dataset.mrow).toLowerCase().includes(q);
      tr.style.display = show ? '' : 'none';
    });
  };
  if (search) {
    search.oninput = () => { mountCtx.query = search.value; applyMountFilter(); };
    search.onkeydown = (e) => {
      if (e.key === 'Enter') {
        const q = search.value.trim();
        if (!q) return;
        state.filesSearch = q;      // 搜索按钮/回车 = 递归搜索
        refreshFilesView({ resetScroll: true });
      }
    };
  }
  const searchGoBtn = panel.querySelector('#mountSearchGo');
  if (searchGoBtn) searchGoBtn.onclick = () => {
    const q = (search ? search.value : '').trim();
    if (!q) return;
    state.filesSearch = q;
    refreshFilesView({ resetScroll: true });
  };
  if (searchClearBtn) searchClearBtn.onclick = () => {
    if (search) search.value = '';
    mountCtx.query = '';
    if (state.filesSearch) {
      state.filesSearch = '';
      refreshFilesView();
    } else {
      applyMountFilter();
    }
  };
  const sortSel = panel.querySelector('#mountSort');
  if (sortSel) sortSel.onchange = () => {
    mountCtx.sort = sortSel.value;
    if (state.tab === 'files') refreshFilesView({ reuse: true });
    else rerender();
  };

  // ---- 多选 + 批量 ----
  const batchBar = panel.querySelector('#mountBatch');
  const batchInfo = panel.querySelector('#mountBatchInfo');
  const refreshBatch = () => {
    const n = Object.keys(mountCtx.selected).length;
    if (batchBar) batchBar.hidden = n === 0;
    if (batchInfo) batchInfo.textContent = `已选 ${n} 项`;
  };
  panel.querySelectorAll('[data-msel]').forEach(cb => cb.onchange = () => {
    if (cb.checked) mountCtx.selected[cb.dataset.msel] = true;
    else delete mountCtx.selected[cb.dataset.msel];
    refreshBatch();
  });
  const selectVisible = (on) => {
    panel.querySelectorAll('[data-mrow]').forEach(row => {
      if (row.style.display === 'none') return;
      const cb = row.querySelector('[data-msel]');
      if (!cb) return;
      cb.checked = on;
      if (on) mountCtx.selected[cb.dataset.msel] = true;
      else delete mountCtx.selected[cb.dataset.msel];
    });
    refreshBatch();
  };
  const selAll = panel.querySelector('#mountSelAll');
  if (selAll) selAll.onchange = () => selectVisible(selAll.checked);
  const viewBtn = panel.querySelector('#mountView');
  if (viewBtn) viewBtn.onclick = () => {
    mountCtx.view = mountCtx.view === 'grid' ? 'list' : 'grid';
    if (state.tab === 'files') refreshFilesView({ reuse: true });
    else rerender();
  };
  panel.querySelectorAll('[data-mopen]').forEach(el => el.onclick = (ev) => {
    ev.preventDefault();
    const rel = el.dataset.mopen;
    if (el.dataset.misdir === '1') {
      mountCtx.path = rel;
      mountCtx.selected = {};
      rerender();
      return;
    }
    if (mountPreviewKind(rel)) openMountPreview(mount.id, rel);
    else location.href = mountDownloadUrl(mount.id, rel);
  });

  const transferPaths = async (paths, move) => {
    paths = (paths || []).filter(Boolean);
    if (!paths.length) return;
    const single = paths.length === 1;
    const target = await pickMountTarget({
      title: (move ? '移动' : '复制') + (single ? '到' : ` ${paths.length} 项到`),
      mountId: mount.id,
      nameLabel: single ? '目标名称' : '',
      name: single ? mountBasename(paths[0]) : '',
    });
    if (!target) return;
    let ok = 0;
    const failed = [];
    for (const src of paths) {
      const name = (single && target.name) ? target.name : mountBasename(src);
      const dst = joinRel(target.path, name);
      if (target.mountId === mount.id && dst === src) {
        failed.push(src + '：源和目标相同');
        continue;
      }
      try {
        await api('/api/mounts/copy', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ mount: mount.id, fromMount: mount.id,
                                 toMount: target.mountId, from: src, to: dst,
                                 move: move ? 1 : 0 }) });
        ok++;
      } catch (e) {
        failed.push(src + '：' + e);
      }
    }
    mountCtx.selected = {};
    notify(`${move ? '移动' : '复制'}完成：成功 ${ok} 项` +
           (failed.length ? `，失败 ${failed.length} 项（${failed[0]}）` : ''));
    rerender();
  };

  const batchDownloadBtn = panel.querySelector('#mountBatchDownload');
  if (batchDownloadBtn) batchDownloadBtn.onclick = async () => {
    const paths = Object.keys(mountCtx.selected);
    if (!paths.length) return;
    const rows = Array.from(panel.querySelectorAll('[data-mrow]'));
    for (const rel of paths) {
      const row = rows.find(r => r.dataset.mrow === rel);
      const isDir = !!(row && (row.querySelector('[data-mdir]')
        || row.querySelector('[data-misdir="1"]')));
      const url = isDir ? mountZipUrl(mount.id, rel)
                        : mountDownloadUrl(mount.id, rel);
      triggerBrowserDownload(url);
      await new Promise(r => setTimeout(r, 150));
    }
  };

  const batchFavBtn = panel.querySelector('#mountBatchFav');
  if (batchFavBtn) batchFavBtn.onclick = async () => {
    const paths = Object.keys(mountCtx.selected);
    if (!paths.length) return;
    const shareKey = 'mount:' + mount.id;
    let ok = 0;
    const failed = [];
    for (const rel of paths) {
      try {
        await api('/api/files/favorite?share=' + encodeURIComponent(shareKey) +
                  '&path=' + encodeURIComponent(rel), {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ share: shareKey, path: rel, favorite: true })
        });
        ok++;
      } catch (e) { failed.push(rel + '：' + e); }
    }
    mountCtx.selected = {};
    notify(`已收藏 ${ok} 项` + (failed.length ? `，失败 ${failed.length} 项（${failed[0]}）` : ''));
    rerender();
  };

  const batchDelete = async () => {
    const paths = Object.keys(mountCtx.selected);
    if (!paths.length) return;
    if (!(await modalConfirm(`删除选中的 ${paths.length} 项？目录会递归删除，此操作不可恢复。`,
                             { danger: true, okText: '删除' }))) return;
    let ok = 0;
    const failed = [];
    for (const rel of paths) {
      try {
        await api('/api/mounts/delete', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ mount: mount.id, path: rel }) });
        ok++;
      } catch (e) { failed.push(rel + '：' + e); }
    }
    mountCtx.selected = {};
    notify(`删除完成：成功 ${ok} 项` +
           (failed.length ? `，失败 ${failed.length} 项（${failed[0]}）` : ''));
    rerender();
  };

  panel.querySelectorAll('[data-mcopy]').forEach(b =>
    b.onclick = () => transferPaths([b.dataset.mcopy], false));
  panel.querySelectorAll('[data-mmove]').forEach(b =>
    b.onclick = () => transferPaths([b.dataset.mmove], true));
  const batchCopy = panel.querySelector('#mountBatchCopy');
  if (batchCopy) batchCopy.onclick = () => transferPaths(Object.keys(mountCtx.selected), false);
  const batchMove = panel.querySelector('#mountBatchMove');
  if (batchMove) batchMove.onclick = () => transferPaths(Object.keys(mountCtx.selected), true);
  const batchDel = panel.querySelector('#mountBatchDelete');
  if (batchDel) batchDel.onclick = batchDelete;
  const batchClear = panel.querySelector('#mountBatchClear');
  if (batchClear) batchClear.onclick = () => {
    mountCtx.selected = {};
    panel.querySelectorAll('[data-msel]').forEach(cb => { cb.checked = false; });
    const all = panel.querySelector('#mountSelAll');
    if (all) all.checked = false;
    refreshBatch();
  };

  // ---- 预览 ----
  panel.querySelectorAll('[data-mpreview]').forEach(b =>
    b.onclick = (e) => { e.preventDefault(); openMountPreview(mount.id, b.dataset.mpreview); });
  panel.querySelectorAll('[data-mshare]').forEach(b => b.onclick = async () => {
    openMountShare(mount, b.dataset.mshare);
  });
  panel.querySelectorAll('[data-msave]').forEach(b => b.onclick = () => {
    saveMountEntry(mount, b.dataset.msave, b.dataset.msavedir === '1',
                   Number(b.dataset.msavesize || 0));
  });
  const offlineBtn = panel.querySelector('#mountOffline');
  if (offlineBtn) offlineBtn.onclick = () => openDownloadDialog();
  const tasksBtn = panel.querySelector('#mountTasks');
  if (tasksBtn) tasksBtn.onclick = () => openDownloadTasks();
  const linksBtn = panel.querySelector('#mountLinks');
  if (linksBtn) linksBtn.onclick = async () => {
    let links = [];
    try { links = await (await api('/api/mounts/links')).json(); }
    catch (e) { notify('读取分享链接失败：' + e); return; }
    const dlg = document.createElement('div');
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide"><h3>挂载分享链接</h3>' +
      '<p class="muted">免登录下载；密码/过期/次数在创建时设置。</p>' +
      (links.length
        ? '<table><thead><tr><th>路径</th><th>链接</th><th>下载</th><th>过期</th><th></th></tr></thead><tbody>' +
          links.map(l => `<tr><td>${esc(l.path)}</td>` +
            `<td><code>${esc(location.origin + l.url)}</code></td>` +
            `<td>${l.downloads}${l.maxDownloads ? '/' + l.maxDownloads : ''}</td>` +
            `<td>${l.expireAt ? fmtTime(l.expireAt) : '永久'}</td>` +
            `<td><button data-link-del="${esc(l.token)}">删除</button></td></tr>`).join('') +
          '</tbody></table>'
        : '<p class="muted">暂无分享链接</p>') +
      '<div class="modal-actions"><button id="mlClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    const close = () => { dlg.style.display = 'none'; if (dlg.parentNode) dlg.parentNode.removeChild(dlg); };
    dlg.querySelector('#mlClose').onclick = close;
    dlg.onclick = (e) => { if (e.target === dlg) close(); };
    dlg.querySelectorAll('[data-link-del]').forEach(btn => btn.onclick = async () => {
      try { await api('/api/mounts/links?token=' + encodeURIComponent(btn.dataset.linkDel), { method: 'DELETE' }); }
      catch (e) { notify('删除失败：' + e); return; }
      close();
      linksBtn.onclick();
    });
  };
}

/** 挂载授权：用户/组 × 读/写（空 = 所有登录用户可访问） */
/** 细粒度权限列（顺序即表格列顺序） */
const ACL_PERMS = [
  ['view', '查看'],
  ['upload', '上传'],
  ['delete', '删除'],
  ['download', '下载'],
  ['share', '分享'],
];

/**
 * 统一授权树（共享/挂载/图库/影视音乐根路径共用）。
 * 组三态：空 / 允许 / 禁止；组允许或禁止时，组内用户的对应项置灰并跟随组状态；
 * 组的优先级高于用户（数据库仍保留用户自己的勾选，组回到“空”时恢复显示）。
 */
async function openAclTree(opts) {
  let data;
  try {
    data = await (await api('/api/acl/tree?scope=' + encodeURIComponent(opts.scope) +
      '&resource=' + encodeURIComponent(String(opts.resource || '')))).json();
  } catch (e) {
    notify('读取授权失败：' + e);
    return;
  }
  const groups = (data.groups || []).map(g => ({
    name: g.name,
    description: g.description || '',
    members: (g.members || []).slice(),
    allow: new Set(g.allow || []),
    deny: new Set(g.deny || []),
    expanded: true,
  }));
  const users = new Map();
  for (const u of (data.users || [])) {
    users.set(u.name, {
      name: u.name,
      role: u.role || '',
      allow: new Set(u.allow || []),
    });
  }
  const known = new Set(groups.map(g => g.name));
  const loose = Array.from(users.values()).filter(u => !known.has(u.role));

  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML =
    '<div class="modal-box wide acl-tree-dialog">' +
      '<h3>' + esc(opts.title || '授权') + '</h3>' +
      '<p class="muted acl-tree-hint">' +
        '组权限优先于用户：组选「允许」或「禁止」后，组内用户对应项置灰并跟随组状态；' +
        '组回到「空」时恢复用户自己的勾选。点击组的选择框按「空 → 允许 → 禁止」循环。' +
        (opts.hint ? '<br>' + esc(opts.hint) : '') +
      '</p>' +
      '<div class="acl-tree-toolbar">' +
        '<div class="acl-tree-search"><span aria-hidden="true">🔍</span>' +
          '<input id="aclSearch" type="text" placeholder="搜索组或用户" ' +
          'autocomplete="off" spellcheck="false"></div>' +
        '<button id="aclExpand" type="button">展开全部</button>' +
        '<button id="aclCollapse" type="button">折叠全部</button>' +
      '</div>' +
      '<div class="acl-tree-scroll">' +
        '<div class="acl-tree-row acl-tree-head">' +
          '<div class="acl-name">名称</div>' +
          ACL_PERMS.map(([k, label]) => '<div class="acl-perm">' + esc(label) + '</div>').join('') +
        '</div>' +
        '<div id="aclTreeBody"></div>' +
      '</div>' +
      '<p id="aclError" class="error"></p>' +
      '<div class="modal-actions">' +
        '<button id="aclCancel" type="button">取消</button>' +
        '<button id="aclSave" type="button" class="primary">保存</button>' +
      '</div>' +
    '</div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  openModalCount++;
  const body = dlg.querySelector('#aclTreeBody');
  const errEl = dlg.querySelector('#aclError');
  const searchEl = dlg.querySelector('#aclSearch');

  const groupState = (g, perm) =>
    g.deny.has(perm) ? 'deny' : (g.allow.has(perm) ? 'allow' : 'none');
  const stateText = { none: '☐', allow: '☑', deny: '⊘' };
  const stateTitle = { none: '空（不限制）', allow: '允许', deny: '禁止' };

  const groupRow = (g) => {
    const cells = ACL_PERMS.map(([perm]) => {
      const st = groupState(g, perm);
      return '<div class="acl-perm"><button type="button" class="acl-tri state-' + st + '"' +
        ' data-group="' + esc(g.name) + '" data-perm="' + perm + '"' +
        ' title="组「' + esc(g.name) + '」' + esc(stateTitle[st]) + '（点击切换）">' +
        stateText[st] + '</button></div>';
    }).join('');
    return '<div class="acl-tree-row acl-group" data-group-row="' + esc(g.name) + '">' +
      '<div class="acl-name"><button type="button" class="acl-caret" data-caret="' +
        esc(g.name) + '">' + (g.expanded ? '▾' : '▸') + '</button>' +
        '<span class="acl-group-name">' + esc(g.name) + '</span>' +
        '<span class="acl-count">' + g.members.length + ' 人</span>' +
        (g.description ? '<span class="acl-desc">' + esc(g.description) + '</span>' : '') +
      '</div>' + cells + '</div>';
  };

  const userRow = (u, group) => {
    const cells = ACL_PERMS.map(([perm]) => {
      const st = group ? groupState(group, perm) : 'none';
      const disabled = st !== 'none';
      const checked = st === 'allow' || (st === 'none' && u.allow.has(perm));
      return '<div class="acl-perm"><input type="checkbox" class="acl-user-box"' +
        ' data-user="' + esc(u.name) + '" data-perm="' + perm + '"' +
        (group ? ' data-group="' + esc(group.name) + '"' : '') +
        ' data-gstate="' + st + '"' +
        (checked ? ' checked' : '') + (disabled ? ' disabled' : '') + '></div>';
    }).join('');
    return '<div class="acl-tree-row acl-user' + (group ? '' : ' acl-loose') + '"' +
      ' data-user-row="' + esc(u.name) + '"' +
      (group ? ' data-member-of="' + esc(group.name) + '"' : '') + '>' +
      '<div class="acl-name acl-indent"><span class="acl-caret-space"></span>' +
        '<span class="acl-user-name">' + esc(u.name) + '</span>' +
        '<span class="acl-role muted">' + esc(u.role || '') + '</span></div>' +
      cells + '</div>';
  };

  const render = () => {
    let html = '';
    for (const g of groups) {
      const members = g.members.map(n => users.get(n)).filter(Boolean);
      html += groupRow(g);
      html += members.map(u => userRow(u, g)).join('');
    }
    if (loose.length)
      html += loose.map(u => userRow(u, null)).join('');
    body.innerHTML = html;
    bindRows();
    applySearch();
  };

  const bindRows = () => {
    body.querySelectorAll('.acl-tri').forEach(btn => {
      btn.onclick = () => {
        const g = groups.find(x => x.name === btn.dataset.group);
        if (!g) return;
        const perm = btn.dataset.perm;
        const st = groupState(g, perm);
        if (st === 'none') {
          g.allow.add(perm); g.deny.delete(perm);
        } else if (st === 'allow') {
          g.allow.delete(perm); g.deny.add(perm);
        } else {
          g.deny.delete(perm); g.allow.delete(perm);
        }
        const next = groupState(g, perm);
        btn.className = 'acl-tri state-' + next;
        btn.textContent = stateText[next];
        btn.title = '组「' + g.name + '」' + stateTitle[next] + '（点击切换）';
        syncGroupUsers(g.name, perm, next);
      };
    });
    body.querySelectorAll('.acl-caret').forEach(btn => {
      btn.onclick = () => {
        const g = groups.find(x => x.name === btn.dataset.caret);
        if (!g) return;
        setExpanded(g, !g.expanded);
      };
    });
    body.querySelectorAll('.acl-user-box').forEach(box => {
      box.onchange = () => {
        if (box.disabled) return;
        const u = users.get(box.dataset.user);
        if (!u) return;
        if (box.checked) u.allow.add(box.dataset.perm);
        else u.allow.delete(box.dataset.perm);
      };
    });
  };

  const syncGroupUsers = (groupName, perm, state) => {
    const g = groups.find(x => x.name === groupName);
    body.querySelectorAll('.acl-user-box[data-group="' + CSS.escape(groupName) + '"]' +
      '[data-perm="' + perm + '"]').forEach(box => {
      const u = users.get(box.dataset.user);
      if (!u) return;
      if (state === 'allow') {
        box.checked = true;
        box.disabled = true;
      } else if (state === 'deny') {
        box.checked = false;
        box.disabled = true;
      } else {
        box.checked = u.allow.has(perm);
        box.disabled = false;
      }
      box.dataset.gstate = state;
    });
  };

  const setExpanded = (g, expanded) => {
    g.expanded = expanded;
    const caret = body.querySelector('.acl-caret[data-caret="' + CSS.escape(g.name) + '"]');
    if (caret) caret.textContent = expanded ? '▾' : '▸';
    body.querySelectorAll('[data-member-of="' + CSS.escape(g.name) + '"]').forEach(row => {
      row.hidden = !expanded;
    });
  };

  const applySearch = () => {
    const q = String(searchEl.value || '').trim().toLowerCase();
    for (const g of groups) {
      const groupRowEl = body.querySelector('[data-group-row="' + CSS.escape(g.name) + '"]');
      if (!groupRowEl) continue;
      const groupMatch = !q || g.name.toLowerCase().includes(q);
      let any = groupMatch;
      const memberRows = body.querySelectorAll('[data-member-of="' + CSS.escape(g.name) + '"]');
      memberRows.forEach(row => {
        const name = (row.dataset.userRow || '').toLowerCase();
        const show = groupMatch || (!q ? true : name.includes(q));
        row.hidden = !show || !g.expanded;
        if (show) any = true;
      });
      groupRowEl.hidden = !any;
      if (q && any && !g.expanded) setExpanded(g, true);
    }
    body.querySelectorAll('.acl-loose').forEach(row => {
      const name = (row.dataset.userRow || '').toLowerCase();
      row.hidden = !!q && !name.includes(q);
    });
  };

  searchEl.oninput = applySearch;
  dlg.querySelector('#aclExpand').onclick = () => groups.forEach(g => setExpanded(g, true));
  dlg.querySelector('#aclCollapse').onclick = () => groups.forEach(g => setExpanded(g, false));
  const close = () => {
    openModalCount = Math.max(0, openModalCount - 1);
    dlg.style.display = 'none';
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
  };
  dlg.querySelector('#aclCancel').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  dlg.querySelector('#aclSave').onclick = async () => {
    errEl.textContent = '';
    const payload = {
      scope: opts.scope,
      resource: String(opts.resource || ''),
      groups: groups.map(g => ({
        name: g.name,
        allow: ACL_PERMS.map(p => p[0]).filter(p => g.allow.has(p)),
        deny: ACL_PERMS.map(p => p[0]).filter(p => g.deny.has(p)),
      })),
      users: Array.from(users.values()).map(u => ({
        name: u.name,
        allow: ACL_PERMS.map(p => p[0]).filter(p => u.allow.has(p)),
      })),
    };
    try {
      await api('/api/acl/tree?scope=' + encodeURIComponent(opts.scope) +
        '&resource=' + encodeURIComponent(String(opts.resource || '')), { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload) });
    } catch (e) {
      errEl.textContent = '保存失败：' + e;
      return;
    }
    close();
    notify('授权已保存');
    if (opts.onSaved) opts.onSaved();
  };

  render();
}

/**
 * 共享协议授权树（FTP/SMB/SFTP/WebDAV）：按协议只分「读 / 写」两列。
 * 组勾选后组内用户对应项置灰并跟随组；用户自己的勾选仍保留，组取消后恢复。
 */
/**
 * 共享读/写授权树（内嵌在新建/编辑共享弹框里）。
 * 返回 { collect() }：收集 readUsers/writeUsers/readGroups/writeGroups。
 */
function createShareAclTree(container, def, users, groups) {
  const groupRead = new Set(def.readGroups || []);
  const groupWrite = new Set(def.writeGroups || []);
  const userRead = new Set(def.readUsers || []);
  const userWrite = new Set(def.writeUsers || []);
  const groupRows = (groups || []).map(g => ({
    name: g.name, description: g.description || '', expanded: true,
    members: (users || []).filter(u => u.role === g.name).map(u => u.name),
  }));
  const knownGroups = new Set(groupRows.map(g => g.name));
  const loose = (users || []).filter(u => !knownGroups.has(u.role)).map(u => ({
    name: u.name, role: u.role,
  }));

  container.classList.add('acl-share-tree');
  container.innerHTML =
    '<div class="acl-tree-toolbar">' +
      '<div class="acl-tree-search"><span aria-hidden="true">🔍</span>' +
        '<input id="saclSearch" type="text" placeholder="搜索组或用户" ' +
        'autocomplete="off" spellcheck="false"></div>' +
      '<button id="saclExpand" type="button">展开全部</button>' +
      '<button id="saclCollapse" type="button">折叠全部</button>' +
    '</div>' +
    '<div class="acl-tree-scroll">' +
      '<div class="acl-tree-row acl-tree-head">' +
        '<div class="acl-name">名称</div>' +
        '<div class="acl-perm">读</div><div class="acl-perm">写</div>' +
      '</div>' +
      '<div id="saclBody"></div>' +
    '</div>';
  const body = container.querySelector('#saclBody');
  const searchEl = container.querySelector('#saclSearch');

  const box = (cls, kind, name, group) =>
    '<input type="checkbox" class="' + cls + '" data-' + kind + '="' + esc(name) + '"' +
    (group ? ' data-group="' + esc(group) + '"' : '') + '>';

  const groupRow = (g) => {
    return '<div class="acl-tree-row acl-group" data-grow="' + esc(g.name) + '">' +
      '<div class="acl-name"><button type="button" class="acl-caret" data-gcaret="' +
        esc(g.name) + '">' + (g.expanded ? '▾' : '▸') + '</button>' +
        '<span class="acl-group-name">' + esc(g.name) + '</span>' +
        '<span class="acl-count">' + g.members.length + ' 人</span>' +
        (g.description ? '<span class="acl-desc">' + esc(g.description) + '</span>' : '') +
      '</div>' +
      '<div class="acl-perm">' + box('s-g-read', 'group', g.name) + '</div>' +
      '<div class="acl-perm">' + box('s-g-write', 'group', g.name) + '</div>' +
    '</div>';
  };
  const userRow = (u, group) => {
    return '<div class="acl-tree-row acl-user' + (group ? '' : ' acl-loose') + '"' +
      ' data-urow="' + esc(u.name) + '"' + (group ? ' data-member="' + esc(group.name) + '"' : '') + '>' +
      '<div class="acl-name acl-indent"><span class="acl-caret-space"></span>' +
        '<span class="acl-user-name">' + esc(u.name) + '</span>' +
        '<span class="acl-role muted">' + esc(u.role || '') + '</span></div>' +
      '<div class="acl-perm">' + box('s-u-read', 'user', u.name, group ? group.name : '') + '</div>' +
      '<div class="acl-perm">' + box('s-u-write', 'user', u.name, group ? group.name : '') + '</div>' +
    '</div>';
  };

  const syncGroup = (gName) => {
    const gr = groupRead.has(gName), gw = groupWrite.has(gName);
    body.querySelectorAll('.s-u-read[data-group="' + CSS.escape(gName) + '"]').forEach(b => {
      if (gr) { b.checked = true; b.disabled = true; }
      else { b.disabled = false; b.checked = userRead.has(b.dataset.user); }
    });
    body.querySelectorAll('.s-u-write[data-group="' + CSS.escape(gName) + '"]').forEach(b => {
      if (gw) { b.checked = true; b.disabled = true; }
      else { b.disabled = false; b.checked = userWrite.has(b.dataset.user); }
    });
  };

  const syncAll = () => {
    body.querySelectorAll('.s-g-read').forEach(b => { b.checked = groupRead.has(b.dataset.group); });
    body.querySelectorAll('.s-g-write').forEach(b => { b.checked = groupWrite.has(b.dataset.group); });
    body.querySelectorAll('.s-u-read').forEach(b => {
      const g = b.dataset.group;
      if (g && groupRead.has(g)) { b.checked = true; b.disabled = true; }
      else { b.disabled = false; b.checked = userRead.has(b.dataset.user); }
    });
    body.querySelectorAll('.s-u-write').forEach(b => {
      const g = b.dataset.group;
      if (g && groupWrite.has(g)) { b.checked = true; b.disabled = true; }
      else { b.disabled = false; b.checked = userWrite.has(b.dataset.user); }
    });
  };

  const setExpanded = (g, on) => {
    g.expanded = on;
    const caret = body.querySelector('.acl-caret[data-gcaret="' + CSS.escape(g.name) + '"]');
    if (caret) caret.textContent = on ? '▾' : '▸';
    body.querySelectorAll('[data-member="' + CSS.escape(g.name) + '"]').forEach(r => {
      r.hidden = !on;
    });
  };

  const applySearch = () => {
    const q = String(searchEl.value || '').trim().toLowerCase();
    for (const g of groupRows) {
      const grow = body.querySelector('[data-grow="' + CSS.escape(g.name) + '"]');
      if (!grow) continue;
      const gm = !q || g.name.toLowerCase().includes(q);
      let any = gm;
      body.querySelectorAll('[data-member="' + CSS.escape(g.name) + '"]').forEach(r => {
        const show = gm || (!q ? true : (r.dataset.urow || '').toLowerCase().includes(q));
        r.hidden = !show || !g.expanded;
        if (show) any = true;
      });
      grow.hidden = !any;
      if (q && any && !g.expanded) setExpanded(g, true);
    }
    body.querySelectorAll('.acl-loose').forEach(r => {
      r.hidden = !!q && !(r.dataset.urow || '').toLowerCase().includes(q);
    });
  };

  const render = () => {
    let html = '';
    for (const g of groupRows) {
      html += groupRow(g) + g.members.map(n => {
        const u = (users || []).find(x => x.name === n) || { name: n, role: g.name };
        return userRow(u, g);
      }).join('');
    }
    if (loose.length) html += loose.map(u => userRow(u, null)).join('');
    body.innerHTML = html;
    bind();
    syncAll();
    applySearch();
  };

  const bind = () => {
    body.querySelectorAll('.s-g-read').forEach(b => b.onchange = () => {
      const g = b.dataset.group;
      if (b.checked) groupRead.add(g);
      else {
        groupRead.delete(g);
        groupWrite.delete(g);
        const wb = body.querySelector('.s-g-write[data-group="' + CSS.escape(g) + '"]');
        if (wb) wb.checked = false;
      }
      syncGroup(g);
    });
    body.querySelectorAll('.s-g-write').forEach(b => b.onchange = () => {
      const g = b.dataset.group;
      if (b.checked) {
        groupWrite.add(g);
        groupRead.add(g);
        const rb = body.querySelector('.s-g-read[data-group="' + CSS.escape(g) + '"]');
        if (rb) rb.checked = true;
      } else {
        groupWrite.delete(g);
      }
      syncGroup(g);
    });
    body.querySelectorAll('.s-u-read').forEach(b => b.onchange = () => {
      const u = b.dataset.user;
      if (b.checked) userRead.add(u);
      else {
        userRead.delete(u);
        userWrite.delete(u);
        const wb = body.querySelector('.s-u-write[data-user="' + CSS.escape(u) + '"]');
        if (wb) wb.checked = false;
      }
    });
    body.querySelectorAll('.s-u-write').forEach(b => b.onchange = () => {
      const u = b.dataset.user;
      if (b.checked) {
        userWrite.add(u);
        userRead.add(u);
        const rb = body.querySelector('.s-u-read[data-user="' + CSS.escape(u) + '"]');
        if (rb) rb.checked = true;
      } else {
        userWrite.delete(u);
      }
    });
    body.querySelectorAll('.acl-caret').forEach(b => b.onclick = () => {
      const g = groupRows.find(x => x.name === b.dataset.gcaret);
      if (g) setExpanded(g, !g.expanded);
    });
  };

  searchEl.oninput = applySearch;
  container.querySelector('#saclExpand').onclick = () => groupRows.forEach(g => setExpanded(g, true));
  container.querySelector('#saclCollapse').onclick = () => groupRows.forEach(g => setExpanded(g, false));
  render();

  return {
    collect: () => ({
      readUsers: Array.from(userRead),
      writeUsers: Array.from(userWrite),
      readGroups: Array.from(groupRead),
      writeGroups: Array.from(groupWrite),
    }),
  };
}

async function openMountAcl(mount) {
  const local = mount.driver === 'local';
  await openAclTree({
    scope: 'mount',
    resource: String(mount.id),
    title: '挂载授权：' + mount.name,
    hint: local
      ? '本地文件夹：组/用户未授予「查看」时不可见；管理员始终可管理。'
      : '远程挂载：未配置任何组/用户时沿用旧行为（所有登录用户可访问）。',
  });
}

/**
 * 聚合页（外站汇集）：**每个用户自己的**外站，不属于站点配置。
 * 左侧按驱动分组列出自己的外站（分组标题上的「＋」直接进入该类型的配置），
 * 右侧是文件浏览器或配置表单；没有弹窗，也没有驱动下拉框。
 */
async function renderMountsPage(panel, opts = {}) {
  let mounts = [];
  try { mounts = await (await api('/api/mounts')).json(); }
  catch (e) { panel.innerHTML = '<p class="error">读取挂载失败：' + esc(String(e)) + '</p>'; return; }
  const external = mounts.filter(m => m.driver !== 'local');
  mountCtx = mountStateStore();
  const usable = external.filter(m => m.enabled);
  if (opts.selectPath) {
    const hit = external.find(m => m.mountPath === opts.selectPath);
    if (hit) {
      mountCtx.id = hit.id;
      mountCtx.path = '';
      mountCtx.query = '';
      mountCtx.selected = {};
    }
  }
  if (!usable.some(m => m.id === mountCtx.id)) {
    mountCtx.id = usable.length ? usable[0].id : 0;
    mountCtx.path = '';
    mountCtx.query = '';
    mountCtx.selected = {};
  }

  const groupsHtml = () => mountGroupOrder().map(driver => {
    const label = (MOUNT_DRIVERS[driver] || {}).label || driver;
    const items = external.filter(m => m.driver === driver);
    return '<div class="mount-group" data-group="' + esc(driver) + '">' +
      '<div class="mount-group-head">' +
        '<span class="drag-handle" draggable="true" title="拖动排序">⋮⋮</span>' +
        '<span class="mount-group-name">' + esc(label) + '</span>' +
        (items.length ? '<span class="mount-group-count">' + items.length + '</span>' : '') +
        '<button type="button" class="mount-add" data-add-driver="' + esc(driver) + '"' +
          ' title="添加' + esc(label) + '">＋</button>' +
      '</div>' +
      (items.length ? '<ul>' + items.map(m =>
        '<li class="mount-item' + (m.id === mountCtx.id ? ' active' : '') +
            (m.enabled ? '' : ' off') + '" data-mount="' + m.id + '"' +
          ' title="' + esc((MOUNT_DRIVERS[m.driver] || {}).label || m.driver) + '">' +
          '<span class="mount-item-name">' + esc(m.name) + '</span>' +
          '<span class="mount-item-acts">' +
            '<button type="button" data-medit="' + m.id + '">编辑</button>' +
            '<button type="button" data-mdelmount="' + m.id + '" class="danger">删除</button>' +
          '</span>' +
        '</li>').join('') + '</ul>' : '') +
      '</div>';
  }).join('');

  panel.innerHTML = '<div class="mounts-layout">' +
    '<aside class="mounts-side" id="mountsSide">' + groupsHtml() +
      '<div class="mounts-side-tools">' +
        '<button id="mmExport" type="button">导出配置</button>' +
        '<button id="mmImport" type="button">导入配置</button>' +
        '<input id="mmImportFile" type="file" accept="application/json,.json" hidden>' +
      '</div>' +
    '</aside>' +
    '<section class="mounts-main" id="mountsMain"></section>' +
    '</div>';

  const side = panel.querySelector('#mountsSide');
  const main = panel.querySelector('#mountsMain');

  const markActive = () => {
    side.querySelectorAll('.mount-item').forEach(li =>
      li.classList.toggle('active', Number(li.dataset.mount) === mountCtx.id));
  };

  const showBrowse = async () => {
    markActive();
    await renderMountBrowser(main, {
      mounts: external,
      rerender: showBrowse,
    });
  };

  const showForm = (driver, editing) => {
    side.querySelectorAll('.mount-item').forEach(li => li.classList.remove('active'));
    renderMountForm(main, driver, editing, {
      onCancel: () => { mountCtx.query = ''; showBrowse(); },
      onSaved: (mountPath) => { renderMountsPage(panel, { selectPath: mountPath }); },
    });
  };

  side.querySelectorAll('[data-add-driver]').forEach(b => b.onclick = () => {
    showForm(b.dataset.addDriver, null);
  });
  side.querySelectorAll('.mount-item').forEach(li => {
    li.onclick = (ev) => {
      if (ev.target.closest('button')) return;
      const m = external.find(x => String(x.id) === li.dataset.mount);
      if (!m) return;
      if (!m.enabled) { showForm(m.driver, m); return; }   // 停用的外站直接进编辑去启用
      mountCtx.id = m.id;
      mountCtx.path = '';
      mountCtx.query = '';
      mountCtx.selected = {};
      showBrowse();
    };
  });
  side.querySelectorAll('[data-medit]').forEach(b => b.onclick = (ev) => {
    ev.stopPropagation();
    const m = external.find(x => String(x.id) === b.dataset.medit);
    if (m) showForm(m.driver, m);
  });
  side.querySelectorAll('[data-mdelmount]').forEach(b => b.onclick = async (ev) => {
    ev.stopPropagation();
    const m = external.find(x => String(x.id) === b.dataset.mdelmount);
    if (!m) return;
    if (!(await modalConfirm('删除「' + m.name + '」？（不会删除远端文件）',
                             { danger: true, okText: '删除' }))) return;
    try { await api('/api/mounts?id=' + m.id, { method: 'DELETE' }); }
    catch (e) { notify('删除失败：' + e); return; }
    notify('已删除：' + m.name);
    renderMountsPage(panel);
  });

  // 分组拖拽排序：只移动 DOM 节点并保存顺序，不重建侧栏（保留已有事件）
  let dragGroup = null;
  const saveGroupOrder = () => {
    const ids = Array.from(side.querySelectorAll('.mount-group'))
      .map(g => g.dataset.group);
    state.mountGroups = ids;
    try { localStorage.setItem(MOUNT_GROUP_ORDER_KEY, JSON.stringify(ids)); }
    catch (e) { /* ignore */ }
    scheduleSavePreferences();        // 账号级保存（防抖）
  };
  side.querySelectorAll('.drag-handle').forEach(handle => {
    handle.addEventListener('dragstart', (e) => {
      dragGroup = handle.closest('.mount-group');
      if (!dragGroup) return;
      dragGroup.classList.add('dragging');
      e.dataTransfer.effectAllowed = 'move';
      e.dataTransfer.setData('text/plain', dragGroup.dataset.group || '');
      try { e.dataTransfer.setDragImage(dragGroup, 12, 12); } catch (err) { /* ignore */ }
    });
    handle.addEventListener('dragend', () => {
      if (dragGroup) dragGroup.classList.remove('dragging');
      dragGroup = null;
      side.querySelectorAll('.mount-group').forEach(g => g.classList.remove('drag-over'));
    });
  });
  side.querySelectorAll('.mount-group').forEach(group => {
    group.addEventListener('dragover', (e) => {
      e.preventDefault();
      if (dragGroup && group !== dragGroup) group.classList.add('drag-over');
    });
    group.addEventListener('dragleave', () => group.classList.remove('drag-over'));
    group.addEventListener('drop', (e) => {
      e.preventDefault();
      group.classList.remove('drag-over');
      if (!dragGroup || dragGroup === group) return;
      const rect = group.getBoundingClientRect();
      const after = e.clientY > rect.top + rect.height / 2;
      if (after)
        group.parentNode.insertBefore(dragGroup, group.nextSibling);
      else
        group.parentNode.insertBefore(dragGroup, group);
      saveGroupOrder();
    });
  });

  // 导入 / 导出（含凭据，仅本人可导出）
  const exportBtn = side.querySelector('#mmExport');
  if (exportBtn) exportBtn.onclick = () => {
    const payload = { version: 1, exportedAt: new Date().toISOString(),
      mounts: external.map(m => ({
        name: m.name, mountPath: m.mountPath, driver: m.driver,
        config: mountConfigOf(m), readOnly: !!m.readOnly,
        enabled: !!m.enabled, sort: m.sort || 0 })) };
    const blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = 'linas-mounts.json';
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 2000);
    notify('已导出挂载配置（含凭据，请妥善保管）');
  };
  const importBtn = side.querySelector('#mmImport');
  const importFile = side.querySelector('#mmImportFile');
  if (importBtn && importFile) {
    importBtn.onclick = () => importFile.click();
    importFile.onchange = async () => {
      const file = importFile.files && importFile.files[0];
      if (!file) return;
      let data = null;
      try { data = JSON.parse(await file.text()); }
      catch (e) { notify('JSON 解析失败：' + e); return; }
      const list = Array.isArray(data) ? data : (data && data.mounts) || [];
      if (!Array.isArray(list) || !list.length) { notify('没有可导入的挂载'); return; }
      if (!(await modalConfirm(`导入 ${list.length} 个挂载？相同挂载路径会失败并跳过。`,
                               { okText: '导入' }))) {
        importFile.value = '';
        return;
      }
      let ok = 0, fail = 0;
      for (const m of list) {
        if (!m || !m.name || !m.mountPath || !m.driver) { fail++; continue; }
        try {
          await api('/api/mounts', { method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({
              id: 0, name: m.name, mountPath: m.mountPath, driver: m.driver,
              config: typeof m.config === 'string' ? m.config : JSON.stringify(m.config || {}),
              readOnly: m.readOnly ? 1 : 0, enabled: m.enabled === 0 ? 0 : 1,
              sort: m.sort || 0 }) });
          ok++;
        } catch (e) { fail++; }
      }
      notify(`导入完成：成功 ${ok} 个` + (fail ? `，跳过/失败 ${fail} 个` : ''));
      importFile.value = '';
      renderMountsPage(panel);
    };
  }

  await showBrowse();
}

/** 百度网盘「授权码换刷新令牌」的表单接线（仅百度驱动） */
function wireMountBaiduAuth(driver, configBox) {
  if (driver !== 'baidu') return;
  const field = (key) => configBox.querySelector('.mf[data-key="' + key + '"]');
  const link = configBox.querySelector('#baiduAuthLink');
  const btn = configBox.querySelector('#baiduTokenBtn');
  const codeEl = configBox.querySelector('#baiduCode');
  const stateEl = configBox.querySelector('#baiduTokenState');
  const setState = (t) => { if (stateEl) stateEl.textContent = t; };
  if (link) link.onclick = (ev) => {
    ev.preventDefault();
    const appKey = field('clientId') ? field('clientId').value.trim() : '';
    if (!appKey) { setState('请先填写 AppKey'); return; }
    const u = 'https://openapi.baidu.com/oauth/2.0/authorize?response_type=code&client_id='
      + encodeURIComponent(appKey) + '&redirect_uri=oob&scope=basic,netdisk&qrcode=1';
    window.open(u, '_blank');
    setState('授权后把页面上的 code 填到右边');
  };
  if (btn) btn.onclick = async () => {
    const appKey = field('clientId') ? field('clientId').value.trim() : '';
    const secret = field('clientSecret') ? field('clientSecret').value.trim() : '';
    const code = codeEl ? codeEl.value.trim() : '';
    if (!appKey || !secret || !code) { setState('需先填 AppKey、SecretKey 和授权码'); return; }
    btn.disabled = true;
    setState('换取中…');
    try {
      const r = await (await api('/api/mounts/baidu/token', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ appKey, secretKey: secret, code }) })).json();
      const rt = field('refreshToken');
      if (rt) rt.value = r.refreshToken || '';
      const at = field('accessToken');
      if (at && r.accessToken) at.value = r.accessToken;
      setState('已获取刷新令牌（已填入上方）');
    } catch (e) {
      setState('换取失败：' + (e && e.message ? e.message : e));
    }
    btn.disabled = false;
  };
}

/** 阿里云盘专用表单：扫码授权 / 自己的应用两种方式，常用字段之外收进高级选项 */
function aliyunMountFields(values) {
  const v = values || {};
  const own = !!(v.clientId && v.clientSecret);
  const input = (key, opts) => {
    const o = opts || {};
    return `<input class="mf" data-key="${esc(key)}"` +
      (o.id ? ` id="${esc(o.id)}"` : '') +
      (o.type ? ` type="${esc(o.type)}"` : '') +
      (o.ph ? ` placeholder="${esc(o.ph)}"` : '') +
      (o.def !== undefined ? ` value="${esc(o.def)}"` : '') +
      (o.type === 'password' ? ' autocomplete="new-password"' : ' autocomplete="off"') +
      ` spellcheck="false">`;
  };
  return '' +
    '<div class="mount-mode">' +
      '<label class="mount-mode-card"><input type="radio" name="aliyunMode" value="openlist"' +
        (own ? '' : ' checked') + '><span><b>OpenList 授权</b>' +
        '<small>无需开发者应用：扫码获取刷新令牌（推荐）</small></span></label>' +
      '<label class="mount-mode-card"><input type="radio" name="aliyunMode" value="own"' +
        (own ? ' checked' : '') + '><span><b>自己的应用 ID</b>' +
        '<small>企业或已有应用：client_id + client_secret</small></span></label>' +
    '</div>' +
    '<div data-aliyun-panel="openlist"' + (own ? ' hidden' : '') + '>' +
      '<p class="muted">个人用户：打开 ' +
        '<a href="https://api.oplist.org/" target="_blank" rel="noopener">OpenList 授权页</a>' +
        '，选「阿里云盘 应用登录」，勾选「使用 OpenList 提供的参数」，扫码后复制 ' +
        '<code>Refresh Token</code> 粘贴到下面的「刷新令牌」。令牌之后由 OpenList 公共服务续期。' +
        '有企业/已有应用请切到「自己的应用 ID」。</p>' +
    '</div>' +
    '<div data-aliyun-panel="own"' + (own ? '' : ' hidden') + '>' +
      '<table><tbody>' +
        '<tr><td>应用 client_id</td><td>' + input('clientId', { def: v.clientId || '' }) + '</td></tr>' +
        '<tr><td>应用 client_secret</td><td>' +
          input('clientSecret', { def: v.clientSecret || '', type: 'password' }) + '</td></tr>' +
        '<tr><td>OAuth 回调地址</td><td>' +
          input('redirectUri', { def: v.redirectUri || '', ph: 'https://你的域名/oauth/callback' }) +
        '</td></tr>' +
      '</tbody></table>' +
      '<div class="mount-auth-row">' +
        '<a id="aliyunAuthLink" href="#" class="muted">① 打开阿里云盘授权页</a>' +
        '<input id="aliyunCode" placeholder="粘贴回调地址里的 code" autocomplete="off">' +
        '<button id="aliyunTokenBtn" type="button">② 换取刷新令牌</button>' +
        '<span id="aliyunTokenState" class="muted"></span>' +
      '</div>' +
    '</div>' +
    '<table><tbody>' +
      '<tr><td>刷新令牌</td><td>' +
        input('refreshToken', { id: 'aliyunRefreshToken', def: v.refreshToken || '',
                                ph: '扫码/授权后自动填入，也可手动粘贴' }) + '</td></tr>' +
    '</tbody></table>' +
    '';
}

/** 阿里云盘「授权码换刷新令牌」的表单接线 */
function wireMountAliyunAuth(driver, configBox) {
  if (driver !== 'aliyun') return;
  const field = (key) => configBox.querySelector('.mf[data-key="' + key + '"]');
  const link = configBox.querySelector('#aliyunAuthLink');
  const btn = configBox.querySelector('#aliyunTokenBtn');
  const codeEl = configBox.querySelector('#aliyunCode');
  const stateEl = configBox.querySelector('#aliyunTokenState');
  const setState = (t) => { if (stateEl) stateEl.textContent = t; };
  if (link) link.onclick = (ev) => {
    ev.preventDefault();
    const clientId = field('clientId') ? field('clientId').value.trim() : '';
    const redirect = field('redirectUri') ? field('redirectUri').value.trim() : '';
    if (!clientId) { setState('请先填写 client_id'); return; }
    if (!redirect) { setState('请先填写 OAuth 回调地址（要与开放平台登记的一致）'); return; }
    const u = 'https://openapi.alipan.com/oauth/authorize?client_id='
      + encodeURIComponent(clientId)
      + '&redirect_uri=' + encodeURIComponent(redirect)
      + '&scope=' + encodeURIComponent('user:base,file:all:read,file:all:write')
      + '&response_type=code&state=linas';
    window.open(u, '_blank');
    setState('授权后浏览器会跳到回调地址，复制地址栏里的 code');
  };
  if (btn) btn.onclick = async () => {
    const clientId = field('clientId') ? field('clientId').value.trim() : '';
    const secret = field('clientSecret') ? field('clientSecret').value.trim() : '';
    const redirect = field('redirectUri') ? field('redirectUri').value.trim() : '';
    const code = codeEl ? codeEl.value.trim() : '';
    if (!clientId || !secret || !redirect || !code) {
      setState('需先填 client_id、client_secret、回调地址和授权码');
      return;
    }
    btn.disabled = true;
    setState('换取中…');
    try {
      const r = await (await api('/api/mounts/aliyun/token', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ clientId, clientSecret: secret, code, redirectUri: redirect }) })).json();
      const rt = field('refreshToken');
      if (rt) rt.value = r.refreshToken || '';
      const at = field('accessToken');
      if (at && r.accessToken) at.value = r.accessToken;
      setState('已获取刷新令牌（已填入上方）');
    } catch (e) {
      setState('换取失败：' + (e && e.message ? e.message : e));
    }
    btn.disabled = false;
  };
}

/** 阿里云盘：两种添加方式的切换与保存前校验 */
function wireAliyunMode(configBox) {
  const radios = Array.from(configBox.querySelectorAll('input[name="aliyunMode"]'));
  const panelOpen = configBox.querySelector('[data-aliyun-panel="openlist"]');
  const panelOwn = configBox.querySelector('[data-aliyun-panel="own"]');
  const setMode = (mode) => {
    radios.forEach(r => { r.checked = r.value === mode; });
    if (panelOpen) panelOpen.hidden = mode !== 'openlist';
    if (panelOwn) panelOwn.hidden = mode !== 'own';
  };
  radios.forEach(r => r.onchange = () => { if (r.checked) setMode(r.value); });

  configBox.__mountPrepare = (config) => {
    const mode = (radios.find(r => r.checked) || {}).value || 'openlist';
    const val = (k) => String(config[k] == null ? '' : config[k]).trim();
    if (mode === 'openlist') {
      if (!val('refreshToken'))
        return '请先粘贴从 OpenList 获取的刷新令牌';
      config.clientId = '';
      config.clientSecret = '';
      config.redirectUri = '';
      config.renewApi = val('renewApi') || 'https://api.oplist.org/alicloud/renewapi';
    } else {
      if (!val('clientId') || !val('clientSecret'))
        return '请填写自己应用的 client_id 与 client_secret';
      if (!val('refreshToken') && !val('accessToken'))
        return '请先完成授权获取刷新令牌（或填写访问令牌）';
      config.renewApi = '';
    }
    return '';
  };
}

/** 夸克 Open 专用表单：OpenList 授权 / 自己的应用两种方式 */
function quarkMountFields(values) {
  const v = values || {};
  const own = !!(v.appId && v.signKey);
  const input = (key, opts) => {
    const o = opts || {};
    return `<input class="mf" data-key="${esc(key)}"` +
      (o.id ? ` id="${esc(o.id)}"` : '') +
      (o.type ? ` type="${esc(o.type)}"` : '') +
      (o.ph ? ` placeholder="${esc(o.ph)}"` : '') +
      (o.def !== undefined ? ` value="${esc(o.def)}"` : '') +
      (o.type === 'password' ? ' autocomplete="new-password"' : ' autocomplete="off"') +
      ` spellcheck="false">`;
  };
  return '' +
    '<div class="mount-mode">' +
      '<label class="mount-mode-card"><input type="radio" name="quarkMode" value="openlist"' +
        (own ? '' : ' checked') + '><span><b>夸克授权</b>' +
        '<small>无需 AppID/SignKey，打开夸克授权页（推荐）</small></span></label>' +
      '<label class="mount-mode-card"><input type="radio" name="quarkMode" value="own"' +
        (own ? ' checked' : '') + '><span><b>自己的应用 ID</b>' +
        '<small>夸克开放平台 AppID + SignKey，本地刷新</small></span></label>' +
    '</div>' +
    '<div data-quark-panel="openlist"' + (own ? ' hidden' : '') + '>' +
      '<div class="mount-auth-row">' +
        '<button id="quarkAgentStart" type="button" class="primary">生成授权链接</button>' +
        '<a id="quarkAgentLink" href="#" target="_blank" rel="noopener" hidden>打开夸克授权页</a>' +
        '<span id="quarkAgentState" class="muted"></span>' +
      '</div>' +
      '<p class="muted">点「生成授权链接」后在夸克页面登录并确认，刷新令牌和设备 ID 会自动填入；' +
        '不需要填写 AppID/SignKey。</p>' +
    '</div>' +
    '<div data-quark-panel="own"' + (own ? '' : ' hidden') + '>' +
      '<table><tbody>' +
        '<tr><td>AppID</td><td>' +
          input('appId', { def: v.appId || '', ph: 'x-pan-client-id' }) + '</td></tr>' +
        '<tr><td>SignKey</td><td>' +
          input('signKey', { def: v.signKey || '', type: 'password',
                             ph: '请求签名密钥，同时作为 OAuth client_secret' }) + '</td></tr>' +
        '<tr><td>OAuth 回调地址</td><td>' +
          input('redirectUri', { def: v.redirectUri || '',
                                 ph: 'https://你的域名/oauth/callback' }) + '</td></tr>' +
      '</tbody></table>' +
      '<div class="mount-auth-row">' +
        '<a id="quarkAuthLink" href="#" class="muted">① 打开夸克授权页</a>' +
        '<input id="quarkCode" placeholder="粘贴回调地址里的 code" autocomplete="off">' +
        '<button id="quarkTokenBtn" type="button">② 换取刷新令牌</button>' +
        '<span id="quarkTokenState" class="muted"></span>' +
      '</div>' +
    '</div>' +
    '<input class="mf" data-key="deviceId" id="quarkDeviceId" type="hidden"' +
      ' value="' + esc(v.deviceId || '') + '">' +
    '<table><tbody>' +
      '<tr><td>刷新令牌</td><td>' +
        input('refreshToken', { id: 'quarkRefreshToken', def: v.refreshToken || '',
                                ph: '授权后自动填入' }) + '</td></tr>' +
    '</tbody></table>' +
    '';
}

/** 夸克 Open：授权页 + 授权码换刷新令牌 */
function wireQuarkAuth(configBox) {
  const field = (key) => configBox.querySelector('.mf[data-key="' + key + '"]');
  const link = configBox.querySelector('#quarkAuthLink');
  const btn = configBox.querySelector('#quarkTokenBtn');
  const codeEl = configBox.querySelector('#quarkCode');
  const stateEl = configBox.querySelector('#quarkTokenState');
  const setState = (t) => { if (stateEl) stateEl.textContent = t; };
  if (link) link.onclick = (ev) => {
    ev.preventDefault();
    const appId = field('appId') ? field('appId').value.trim() : '';
    const redirect = field('redirectUri') ? field('redirectUri').value.trim() : '';
    if (!appId) { setState('请先填写 AppID'); return; }
    if (!redirect) { setState('请先填写 OAuth 回调地址'); return; }
    const u = 'https://pan.quark.cn/open/v1/oauth/authorize?client_id='
      + encodeURIComponent(appId)
      + '&response_type=code&scope=' + encodeURIComponent('clouddrive.base clouddrive.netdisk')
      + '&redirect_uri=' + encodeURIComponent(redirect)
      + '&state=linas';
    window.open(u, '_blank');
    setState('授权后浏览器会跳到回调地址，复制地址栏里的 code');
  };
  if (btn) btn.onclick = async () => {
    const appId = field('appId') ? field('appId').value.trim() : '';
    const signKey = field('signKey') ? field('signKey').value.trim() : '';
    const redirect = field('redirectUri') ? field('redirectUri').value.trim() : '';
    const code = codeEl ? codeEl.value.trim() : '';
    if (!appId || !signKey || !code) {
      setState('需先填 AppID、SignKey 和授权码');
      return;
    }
    btn.disabled = true;
    setState('换取中…');
    try {
      const r = await (await api('/api/mounts/quark/token', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ appId, signKey, code, redirectUri: redirect }) })).json();
      const rt = field('refreshToken');
      if (rt) rt.value = r.refreshToken || '';
      const at = field('accessToken');
      if (at && r.accessToken) at.value = r.accessToken;
      setState('已获取刷新令牌（已填入上方）');
    } catch (e) {
      setState('换取失败：' + (e && e.message ? e.message : e));
    }
    btn.disabled = false;
  };

  const agentStart = configBox.querySelector('#quarkAgentStart');
  const agentLink = configBox.querySelector('#quarkAgentLink');
  const agentState = configBox.querySelector('#quarkAgentState');
  const deviceInput = configBox.querySelector('#quarkDeviceId');
  const tokenInput = configBox.querySelector('#quarkRefreshToken');
  let agentTimer = null;
  let agentSession = '';
  const setAgent = (t) => { if (agentState) agentState.textContent = t; };
  const stopAgent = () => { if (agentTimer) { clearTimeout(agentTimer); agentTimer = null; } };
  const request = async (url, opts, ms) => {
    const ctrl = new AbortController();
    const timer = setTimeout(() => ctrl.abort(), ms);
    try {
      return await (await api(url, Object.assign({}, opts || {}, { signal: ctrl.signal }))).json();
    } finally {
      clearTimeout(timer);
    }
  };
  const pollAgent = async () => {
    if (!document.body.contains(configBox)) { stopAgent(); return; }
    if (!agentSession) return;
    try {
      const r = await request('/api/mounts/quark/agent/poll?session='
        + encodeURIComponent(agentSession), {}, 12000);
      if (r.status === 'ok') {
        if (tokenInput && r.refreshToken) tokenInput.value = r.refreshToken;
        if (deviceInput && r.deviceId) deviceInput.value = r.deviceId;
        stopAgent();
        agentSession = '';
        if (agentLink) agentLink.hidden = true;
        setAgent('授权成功，刷新令牌和设备 ID 已填入');
        notify('夸克授权成功');
        return;
      }
      if (r.status === 'expired') {
        stopAgent();
        setAgent('授权已过期，请重新生成');
        return;
      }
      setAgent('等待授权…');
      agentTimer = setTimeout(pollAgent, 1500);
    } catch (e) {
      setAgent('状态查询失败，重试中…');
      agentTimer = setTimeout(pollAgent, 2500);
    }
  };
  const startAgent = async () => {
    stopAgent();
    agentSession = '';
    setAgent('正在生成授权链接…');
    if (agentLink) agentLink.hidden = true;
    try {
      const r = await request('/api/mounts/quark/agent/start', { method: 'POST' }, 15000);
      if (!r.session || !r.url) throw new Error('服务未返回授权链接');
      agentSession = r.session;
      if (deviceInput && r.deviceId) deviceInput.value = r.deviceId;
      if (agentLink) { agentLink.href = r.url; agentLink.hidden = false; }
      setAgent('请打开授权链接，登录并确认…');
      agentTimer = setTimeout(pollAgent, 2000);
    } catch (e) {
      setAgent('生成失败：' + (e && e.message ? e.message : e));
    }
  };
  if (agentStart) agentStart.onclick = startAgent;
}

/** 夸克：模式切换与保存前校验 */
function wireQuarkMode(configBox) {
  const radios = Array.from(configBox.querySelectorAll('input[name="quarkMode"]'));
  const panelOpen = configBox.querySelector('[data-quark-panel="openlist"]');
  const panelOwn = configBox.querySelector('[data-quark-panel="own"]');
  const setMode = (mode) => {
    radios.forEach(r => { r.checked = r.value === mode; });
    if (panelOpen) panelOpen.hidden = mode !== 'openlist';
    if (panelOwn) panelOwn.hidden = mode !== 'own';
  };
  radios.forEach(r => r.onchange = () => { if (r.checked) setMode(r.value); });

  configBox.__mountPrepare = (config) => {
    const mode = (radios.find(r => r.checked) || {}).value || 'openlist';
    const val = (k) => String(config[k] == null ? '' : config[k]).trim();
    if (mode === 'openlist') {
      if (!val('refreshToken') || !val('deviceId'))
        return '请先点「生成授权链接」完成夸克授权';
      config.appId = '';
      config.signKey = '';
      config.redirectUri = '';
      config.renewApi = '';
    } else {
      if (!val('appId') || !val('signKey'))
        return '请填写 AppID 与 SignKey';
      if (!val('refreshToken') && !val('accessToken'))
        return '请先完成授权获取刷新令牌（或填写访问令牌）';
      config.deviceId = '';
      config.renewApi = '';
    }
    return '';
  };
}

/** 外站配置表单（内嵌在右侧，驱动由左侧分组决定，不再出现下拉框） */
function renderMountForm(box, driver, editing, hooks) {
  const spec = MOUNT_DRIVERS[driver] || MOUNT_DRIVERS.webdav;
  box.innerHTML = '<div class="mount-form">' +
    '<h3>' + (editing ? '编辑外站' : '添加外站') + ' · ' + esc(spec.label) + '</h3>' +
    '<p class="muted">' + (editing ? '修改「' + esc(editing.name) + '」的配置。' : '') +
      '外站属于你自己的数据，只有本人可见。</p>' +
    '<table><tbody>' +
      '<tr><td>名称</td><td><input id="mmName" name="mount-name" autocomplete="off"></td></tr>' +
    '</tbody></table>' +
    '<div id="mmConfig">' +
      (driver === 'aliyun'
        ? aliyunMountFields(editing ? mountConfigOf(editing) : {})
        : driver === 'quark'
          ? quarkMountFields(editing ? mountConfigOf(editing) : {})
          : '<table><tbody>' +
              mountConfigFields(driver, editing ? mountConfigOf(editing) : {}) +
            '</tbody></table>') +
    '</div>' +
    '<label class="share-check"><input id="mmReadonly" type="checkbox"> 只读挂载</label> ' +
    '<label class="share-check"><input id="mmEnabled" type="checkbox" checked> 启用</label>' +
    '<p id="mmError" class="error"></p>' +
    '<div class="mount-form-actions">' +
      '<button id="mmCancel" type="button">取消</button>' +
      (editing ? '<button id="mmTest" type="button">测试连接</button>' : '') +
      '<button id="mmSave" type="button" class="primary">保存</button>' +
    '</div>' +
  '</div>';

  box.querySelector('#mmName').value = editing ? editing.name : '';
  box.querySelector('#mmReadonly').checked = !!(editing && editing.readOnly);
  box.querySelector('#mmEnabled').checked = editing ? !!editing.enabled : true;
  const errEl = box.querySelector('#mmError');
  const configBox = box.querySelector('#mmConfig');
  wireMountBaiduAuth(driver, configBox);
  wireMountAliyunAuth(driver, configBox);
  if (driver === 'aliyun') {
    wireAliyunMode(configBox);
  } else if (driver === 'quark') {
    wireQuarkAuth(configBox);
    wireQuarkMode(configBox);
  }

  box.querySelector('#mmCancel').onclick = () => hooks.onCancel();

  const testBtn = box.querySelector('#mmTest');
  if (testBtn && editing) testBtn.onclick = async () => {
    testBtn.disabled = true;
    testBtn.textContent = '测试中…';
    try {
      const r = await (await api('/api/mounts/test', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: editing.id }) })).json();
      notify((r.ok ? '连接成功：' : '连接失败：') + (r.detail || ''));
    } catch (e) { notify('测试失败：' + e); }
    testBtn.disabled = false;
    testBtn.textContent = '测试连接';
  };

  box.querySelector('#mmSave').onclick = async () => {
    if (errEl) errEl.textContent = '';
    const name = box.querySelector('#mmName').value.trim();
    if (!name) {
      if (errEl) errEl.textContent = '名称不能为空';
      return;
    }
    // 挂载路径只是数据库里的唯一键（外站访问按 mount id），对用户没有意义：
    // 新建时自动生成，编辑时保留原值。
    const mountPath = editing
      ? editing.mountPath
      : '/m/' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6);
    const config = {};
    configBox.querySelectorAll('.mf').forEach(el => {
      config[el.dataset.key] = el.dataset.type === 'checkbox' ? el.checked : el.value;
    });
    if (typeof configBox.__mountPrepare === 'function') {
      const problem = configBox.__mountPrepare(config);
      if (problem) {
        if (errEl) errEl.textContent = problem;
        return;
      }
    }
    const payload = {
      id: editing ? editing.id : 0,
      name: name,
      mountPath: mountPath,
      driver: driver,
      config: JSON.stringify(config),
      readOnly: box.querySelector('#mmReadonly').checked ? 1 : 0,
      enabled: box.querySelector('#mmEnabled').checked ? 1 : 0,
      sort: editing ? editing.sort : 0,
    };
    try {
      await api(editing ? '/api/mounts/update' : '/api/mounts', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload) });
    } catch (e) {
      if (errEl) errEl.textContent = '保存失败：' + e;
      else notify('保存失败：' + e);
      return;
    }
    notify('挂载已保存');
    hooks.onSaved(mountPath);
  };
}

/*==================== 人物管理（AI 聚类的人工纠正） ====================*/

async function openPeopleDialog() {
  let dlg = document.getElementById('peopleDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'peopleDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide"><h3>人物管理</h3>' +
      '<p class="muted">名字与合并结果只影响 Linas 的展示；AI 侧重跑后仍按人物键聚合。</p>' +
      '<div id="peopleList" class="link-list"></div>' +
      '<div class="modal-actions"><button id="peopleClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#peopleClose').onclick = () => { dlg.style.display = 'none'; };
  }
  dlg.style.display = 'flex';
  await loadPeople();
}

async function loadPeople() {
  const box = document.getElementById('peopleList');
  if (!box) return;
  box.innerHTML = '<p class="muted">加载中…</p>';
  let people = [];
  try { people = await (await api('/api/media/people')).json(); }
  catch (e) { box.innerHTML = '<p class="error">加载失败：' + e + '</p>'; return; }
  if (!people.length) {
    box.innerHTML = '<p class="muted">还没有人物结果（等 AI 回写 face 标注后出现）</p>';
    return;
  }
  let html = '<table><thead><tr><th>封面</th><th>名字</th><th>照片数</th><th>操作</th></tr></thead><tbody>';
  for (const p of people) {
    const cover = p.coverThumb
      ? `/api/media/thumb?path=${encodeURIComponent(p.coverThumb)}&ticket=${encodeURIComponent(state.ticket || '')}`
      : '';
    html += `<tr><td>${cover ? `<img class="people-cover" src="${cover}" alt="">` : '-'}</td>` +
      `<td>${p.name ? esc(p.name) : '<span class="muted">未命名</span>'}</td>` +
      `<td>${p.count}</td>` +
      `<td><button data-rename="${p.id}">改名</button> ` +
      `<button data-merge="${p.id}">合并到…</button></td></tr>`;
  }
  box.innerHTML = html + '</tbody></table>';

  box.querySelectorAll('[data-rename]').forEach(b => b.onclick = async () => {
    const name = await modalPrompt('人物名字', '');
    if (name === null) return;
    try {
      await api('/api/media/people/' + b.dataset.rename, { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name }) });
    } catch (e) { notify('改名失败：' + e); }
    loadPeople();
    loadTab('media');
  });
  box.querySelectorAll('[data-merge]').forEach(b => b.onclick = async () => {
    const others = people.filter(p => String(p.id) !== b.dataset.merge)
      .map(p => `${p.id}:${p.name || '未命名'}(${p.count})`).join('，');
    const input = await modalPrompt('合并到哪个人物？（输入 id）\n' + others, '');
    if (!input) return;
    const target = parseInt(input, 10);
    if (!target || String(target) === b.dataset.merge) { notify('无效的目标 id'); return; }
    try {
      await api('/api/media/people/' + b.dataset.merge, { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ mergeInto: target }) });
    } catch (e) { notify('合并失败：' + e); }
    loadPeople();
    loadTab('media');
  });
}

/*==================== 备份浏览与恢复 ====================*/

const backupBrowse = { task: '', version: '', path: '', targetIndex: 0, targetCount: 1 };

async function openBackupBrowser(task, targetCount) {
  let dlg = document.getElementById('backupBrowseDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'backupBrowseDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide">' +
      '<h3 id="bbTitle">备份内容</h3>' +
      '<div class="row" id="bbVersions"></div>' +
      '<div class="row" id="bbTargets"></div>' +
      '<div class="muted" id="bbCrumb"></div>' +
      '<div id="bbList" class="link-list"></div>' +
      '<div class="row"><button id="bbRestore">恢复到目录…</button>' +
      '<span class="muted">恢复在后台执行；默认不覆盖同名文件</span></div>' +
      '<div class="modal-actions"><button id="bbClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#bbClose').onclick = () => { dlg.style.display = 'none'; };
    dlg.querySelector('#bbRestore').onclick = restoreCurrentBackupPath;
  }
  backupBrowse.task = task;
  backupBrowse.version = '';
  backupBrowse.path = '';
  backupBrowse.targetIndex = 0;
  backupBrowse.targetCount = targetCount || 1;
  dlg.style.display = 'flex';
  dlg.querySelector('#bbTitle').textContent = '备份内容：' + task;
  await loadBackupBrowse();
}

async function loadBackupBrowse() {
  const list = document.getElementById('bbList');
  const crumb = document.getElementById('bbCrumb');
  const versionsBox = document.getElementById('bbVersions');
  if (!list || !crumb || !versionsBox) return;
  list.innerHTML = '<p class="muted">加载中…</p>';
  const q = new URLSearchParams({ task: backupBrowse.task, path: backupBrowse.path });
  if (backupBrowse.version) q.set('version', backupBrowse.version);
  if (backupBrowse.targetIndex) q.set('targetIndex', backupBrowse.targetIndex);
  let data = {};
  try { data = await (await api('/api/backup/browse?' + q.toString())).json(); }
  catch (e) { list.innerHTML = '<p class="error">读取失败：' + e + '</p>'; return; }

  // 多目标：可选择浏览哪一个目标（版本化任务每个目标同一版本名）
  const targetsBox = document.getElementById('bbTargets');
  if (targetsBox) {
    if (backupBrowse.targetCount > 1) {
      targetsBox.innerHTML = '<label>目标：<select id="bbTarget">' +
        Array.from({ length: backupBrowse.targetCount }, (_, i) =>
          `<option value="${i}"${i === backupBrowse.targetIndex ? ' selected' : ''}>目标 ${i + 1}</option>`).join('') +
        '</select></label>';
      targetsBox.querySelector('#bbTarget').onchange = (e) => {
        backupBrowse.targetIndex = Number(e.target.value);
        backupBrowse.version = '';
        backupBrowse.path = '';
        loadBackupBrowse();
      };
    } else {
      targetsBox.innerHTML = '';
    }
  }

  const versions = data.versions || [];
  versionsBox.innerHTML = versions.length
    ? '<label>版本：<select id="bbVersion"><option value="">请选择</option>' +
      versions.map(v => `<option value="${v}"${v === backupBrowse.version ? ' selected' : ''}>${fmtTrashTs(Number(v.replace(/-/g, '')))}</option>`).join('') +
      '</select></label>'
    : '<span class="muted">同步任务（无版本）</span>';
  const vsel = versionsBox.querySelector('#bbVersion');
  if (vsel) vsel.onchange = () => {
    backupBrowse.version = vsel.value;
    backupBrowse.path = '';
    loadBackupBrowse();
  };

  const parts = (backupBrowse.path || '').split('/').filter(Boolean);
  const crumbs = [`<a href="#" data-bb-path="">根</a>`];
  let acc = '';
  for (const part of parts) {
    acc = acc ? acc + '/' + part : part;
    crumbs.push(`<a href="#" data-bb-path="${esc(acc)}">${esc(part)}</a>`);
  }
  crumb.innerHTML = '路径：' + crumbs.join(' / ');
  crumb.querySelectorAll('[data-bb-path]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    backupBrowse.path = a.dataset.bbPath;
    loadBackupBrowse();
  });

  if (data.needsVersion) {
    list.innerHTML = '<p class="muted">请选择要浏览的版本</p>';
    return;
  }
  if (data.error) {
    list.innerHTML = `<p class="error">${esc(data.error)}</p>`;
    return;
  }
  const entries = data.entries || [];
  if (!entries.length) {
    list.innerHTML = '<p class="muted">空目录</p>';
    return;
  }
  let html = '<table><thead><tr><th>名称</th><th>大小</th><th>修改时间</th><th></th></tr></thead><tbody>';
  for (const e of entries) {
    const rel = backupBrowse.path ? backupBrowse.path + '/' + e.name : e.name;
    const dl = `/api/backup/download?task=${encodeURIComponent(backupBrowse.task)}` +
      (backupBrowse.version ? `&version=${encodeURIComponent(backupBrowse.version)}` : '') +
      (backupBrowse.targetIndex ? `&targetIndex=${backupBrowse.targetIndex}` : '') +
      `&path=${encodeURIComponent(rel)}&ticket=${encodeURIComponent(state.ticket || '')}`;
    html += `<tr><td>${e.isDir
        ? `<a href="#" data-bb-dir="${esc(rel)}">📁 ${esc(e.name)}</a>`
        : `📄 ${esc(e.name)}`}</td>` +
      `<td>${e.isDir ? '-' : humanSize(e.size)}</td>` +
      `<td>${e.mtime ? fmtTime(e.mtime) : '-'}</td>` +
      `<td>${e.isDir ? '' : `<a href="${esc(dl)}">下载</a>`}</td></tr>`;
  }
  list.innerHTML = html + '</tbody></table>';
  list.querySelectorAll('[data-bb-dir]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    backupBrowse.path = a.dataset.bbDir;
    loadBackupBrowse();
  });
}

async function restoreCurrentBackupPath() {
  if (!backupBrowse.version && (document.getElementById('bbVersion'))) {
    notify('请先选择一个版本');
    return;
  }
  const target = await modalPrompt('恢复到哪个目录？（可新建）', '/tmp/restore');
  if (!target) return;
  const overwrite = await modalConfirm('覆盖同名文件？', { okText: '覆盖', cancelText: '跳过' });
  try {
    const r = await (await api('/api/backup/restore', { method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ task: backupBrowse.task, version: backupBrowse.version,
                             paths: [backupBrowse.path], target, overwrite,
                             targetIndex: backupBrowse.targetIndex }) })).json();
    notify('已提交后台恢复' + (r.started ? '' : '（未启动）'));
  } catch (e) { notify('提交失败：' + e); }
}

/*==================== 重复文件检测 ====================*/

async function openDedupDialog() {
  let dlg = document.getElementById('dedupDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'dedupDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide">' +
      '<h3>重复文件</h3>' +
      '<p class="muted">扫描范围：相册 + 你的网盘 + 本地文件夹 + 你可读的共享（按大小筛选候选，' +
      '再逐个做 SHA-1 比对；后台执行，不阻塞服务）。删除会移入所在位置的回收站。</p>' +
      '<div class="row"><button id="dedupScan">开始扫描</button> ' +
      '<button id="dedupRefresh">刷新</button> ' +
      '<button id="dedupDelete" class="primary">删除选中的重复项</button> ' +
      '<span id="dedupStatus" class="muted"></span></div>' +
      '<div id="dedupList" class="link-list"></div>' +
      '<div class="modal-actions"><button id="dedupClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#dedupClose').onclick = () => { dlg.style.display = 'none'; };
    dlg.querySelector('#dedupScan').onclick = async () => {
      try { await api('/api/media/dedup/scan', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: '{}' }); }
      catch (e) { notify('启动扫描失败：' + e); }
      pollDedup();
    };
    dlg.querySelector('#dedupRefresh').onclick = () => loadDedup();
    dlg.querySelector('#dedupDelete').onclick = deleteSelectedDuplicates;
  }
  dlg.style.display = 'flex';
  loadDedup();
}

let dedupTimer = null;

async function pollDedup() {
  clearTimeout(dedupTimer);
  await loadDedup();
  const status = document.getElementById('dedupStatus');
  if (status && status.dataset.running === '1')
    dedupTimer = setTimeout(pollDedup, 800);
}

async function loadDedup() {
  const box = document.getElementById('dedupList');
  const status = document.getElementById('dedupStatus');
  if (!box || !status) return;
  let st = { running: false, processed: 0, total: 0, groups: [], scannedAt: 0 };
  try { st = await (await api('/api/media/dedup')).json(); } catch (e) { /* 忽略 */ }
  status.dataset.running = st.running ? '1' : '0';
  status.textContent = st.running
    ? `扫描中… ${st.processed}/${st.total}`
    : (st.scannedAt ? `上次扫描 ${new Date(st.scannedAt * 1000).toLocaleString()}，${st.groups.length} 组重复` : '尚未扫描');

  if (!st.groups.length) {
    box.innerHTML = '<p class="muted">没有发现重复文件</p>';
    return;
  }
  let html = '';
  st.groups.forEach((g, gi) => {
    html += `<div class="dedup-group"><div class="muted">第 ${gi + 1} 组 · ${humanSize(g.size)} · ` +
      `${g.count} 个文件（勾选要删除的，至少保留一个）</div><table><tbody>`;
    g.files.forEach((f, fi) => {
      html += `<tr><td><label><input type="checkbox" data-dedup="${encodeURIComponent(f)}"` +
        `${fi === 0 ? '' : ' checked'}> ${esc(f)}</label></td></tr>`;
    });
    html += '</tbody></table></div>';
  });
  box.innerHTML = html;
}

async function deleteSelectedDuplicates() {
  const boxes = Array.from(document.querySelectorAll('[data-dedup]'));
  const paths = boxes.filter(b => b.checked).map(b => decodeURIComponent(b.dataset.dedup));
  if (!paths.length) { notify('请先勾选要删除的重复文件'); return; }
  if (!(await modalConfirm(`删除 ${paths.length} 个文件？（默认移入回收站，可从回收站还原）`, { danger: true, okText: '删除' }))) return;
  try {
    const r = await (await api('/api/media/dedup/delete', { method: 'POST',
      headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ paths }) })).json();
    notify('已删除 ' + (r.removed || 0) + ' 个文件' + (r.warning ? ('\n' + r.warning) : ''));
  } catch (e) { notify('删除失败：' + e); }
  loadDedup();
  loadTab('media');
}

/*==================== 分享链接 ====================*/

async function openShareLinks(presetShare, presetPath) {
  let dlg = document.getElementById('linksDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'linksDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide">' +
      '<h3>分享链接</h3>' +
      '<p class="muted">对当前共享/路径生成只读公开链接（可设口令与有效期），无需账号即可访问。</p>' +
      '<div class="row"><button id="linkCreate">为当前路径创建链接</button> ' +
      '<button id="linkRefresh">刷新</button></div>' +
      '<div id="linkList" class="link-list"></div>' +
      '<div class="modal-actions"><button id="linkClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#linkClose').onclick = () => { dlg.style.display = 'none'; };
    dlg.querySelector('#linkRefresh').onclick = () => loadShareLinks();
  }
  dlg._presetShare = presetShare !== undefined ? presetShare : state.filesShare;
  dlg._presetPath = presetPath !== undefined ? presetPath : state.filesPath;
  dlg.querySelector('#linkCreate').onclick =
    () => createShareLink(dlg._presetShare, dlg._presetPath);
  dlg.style.display = 'flex';
  loadShareLinks();
}

async function loadShareLinks() {
  const box = document.getElementById('linkList');
  if (!box) return;
  let links = [];
  try { links = await (await api('/api/share-links')).json(); } catch (e) { links = []; }
  if (!links.length) { box.innerHTML = '<p class="muted">暂无链接</p>'; return; }
  const now = Math.floor(Date.now() / 1000);
  let html = '<table><thead><tr><th>共享/路径</th><th>口令</th><th>有效期</th><th>下载</th><th>链接</th><th></th></tr></thead><tbody>';
  for (const l of links) {
    const url = location.origin + l.url;
    const exp = !l.expiresAt ? '永久'
      : (l.expiresAt < now ? '<span class="error">已过期</span>'
                           : Math.round((l.expiresAt - now) / 3600) + ' 小时后');
    html += `<tr><td>${esc(l.share)}/${esc(l.path || '')}</td><td>${l.hasPassword ? '有' : '无'}</td>` +
      `<td>${exp}</td><td>${l.downloads}</td>` +
      `<td><a href="${esc(l.url)}" target="_blank">打开</a> <button data-copy="${encodeURIComponent(url)}">复制</button></td>` +
      `<td><button data-del-link="${l.id}">撤销</button></td></tr>`;
  }
  box.innerHTML = html + '</tbody></table>';
  box.querySelectorAll('[data-copy]').forEach(b => b.onclick = async () => {
    const text = decodeURIComponent(b.dataset.copy);
    if (navigator.clipboard) {
      await navigator.clipboard.writeText(text);
      notify('已复制：' + text);
    } else {
      await modalPrompt('复制链接', text);
    }
  });
  box.querySelectorAll('[data-del-link]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('撤销该分享链接？', { danger: true, okText: '撤销' }))) return;
    try { await api('/api/share-links?id=' + b.dataset.delLink, { method: 'DELETE' }); }
    catch (e) { notify('撤销失败：' + e); }
    loadShareLinks();
  });
}

async function createShareLink(shareKey, relPath) {
  const values = await openFormDialog('创建分享链接', [
    { key: 'pwd', label: '访问口令（留空 = 无口令）', type: 'password' },
    { key: 'hours', label: '有效期（小时，0 = 永久）', type: 'number', value: '0' },
  ], { okText: '创建' });
  if (!values) return;
  const pwd = values.pwd || '';
  const hours = parseInt(values.hours, 10) || 0;
  const payload = { share: shareKey !== undefined ? shareKey : state.filesShare,
                    path: relPath !== undefined ? relPath : state.filesPath,
                    password: pwd, expiresSec: hours * 3600 };
  try {
    const r = await (await api('/api/share-links', { method: 'POST',
      headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(payload) })).json();
    notify('已创建：' + location.origin + r.url);
  } catch (e) { notify('创建失败：' + e); }
  loadShareLinks();
}

/*================ 媒体灯箱：看原图 / 播放视频 / 听音频 ================*/

function mediaFileUrl(path) {
  return `/api/media/file?path=${encodeURIComponent(path)}&ticket=${encodeURIComponent(state.ticket || '')}`;
}

/** 灯箱大图预览（渐进式 JPEG，长边 ≤ previewSize）：先显示缩略图，预览加载完淡入 */
function mediaPreviewOf(f) {
  return `/api/media/preview?src=${encodeURIComponent(f.path)}&ticket=${encodeURIComponent(state.ticket || '')}`;
}

/** 灯箱相邻图片的预加载地址：只取前后各一张图片，视频不预取整文件 */
/*==================== 相册灯箱：单张大图 + 左侧胶卷缩略图 + 右侧分组时间轴 + 缩放 ====================*/

const LB_PAGE = 30;          // 分页大小
const LB = {
  open: false, overlay: null,
  stage: null, stripBody: null, pctEl: null, titleEl: null, textEl: null,
  rail: null, railTrack: null, railThumb: null, railBubble: null,
  by: 'date', cur: -1, curToken: 0,
  list: null,            // 虚拟序列（分组顺序拼平 / 分页流），按需取条目
  zoom: null,            // { img, scale, base, fit, min, max, x, y, natW, natH, ready }
  bubbleTimer: 0, jumpTimer: 0, lastJumpAt: 0,
  stripWin: { from: -1, to: -1 }, stripCurEl: null,   // 胶卷常驻窗口 [from,to]
  lastDragAt: 0, pdOnImg: false,
};

/** 分组数据源 → 拼平的虚拟序列（分组边界与总数已知，条目按需分页取回） */
function lbListFromGrouped(src) {
  const secs = src.sections.map((def, si) => {
    const cnt = Math.max(0, Number(def.count) || 0);
    const seed = (def.seedItems || []).slice();
    return {
      si, key: String(def.key), label: def.label || String(def.key),
      count: Math.max(cnt, seed.length), start: 0,
      items: seed,
      done: !!def.seedDone || !!seed.length && seed.length >= cnt || !def.fetch,
      loading: false, fetch: def.fetch || null,
    };
  });
  let acc = 0;
  secs.forEach(s => { s.start = acc; acc += s.count; });
  const secOf = (i) => {
    let lo = 0, hi = secs.length - 1, si = -1;
    while (lo <= hi) {
      const mid = (lo + hi) >> 1;
      if (secs[mid].start <= i) { si = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return si >= 0 ? secs[si] : null;
  };
  return {
    mode: 'grouped', secs, total: acc,
    itemAt(i) {
      const sec = secOf(i);
      return sec ? (sec.items[i - sec.start] || null) : null;
    },
    async ensure(i) {
      if (i < 0 || i >= this.total) return null;
      const sec = secOf(i);
      if (!sec) return null;
      const within = i - sec.start;
      while (!sec.done && sec.items.length <= within) {
        if (sec.loading) { await new Promise(r => setTimeout(r, 120)); continue; }
        sec.loading = true;
        try {
          const res = await sec.fetch(sec.items.length, LB_PAGE);
          const items = (res && res.items) || [];
          const tot = Number(res && res.total) || 0;
          if (tot > 0) sec.count = Math.max(sec.count, tot);
          sec.items.push.apply(sec.items, items);
          if (items.length < LB_PAGE || sec.items.length >= sec.count) sec.done = true;
        } catch (e) { sec.done = true; } finally { sec.loading = false; }
      }
      return sec.items[within] || null;
    },
    groupAt(i) {
      const sec = secOf(i);
      return sec ? { label: sec.label, count: sec.count, start: sec.start } : null;
    },
    groups() { return secs.map(s => ({ label: s.label, count: s.count, start: s.start })); },
  };
}

/** 分层目录/搜索（分页流）→ 拼平的虚拟序列（分组边界随加载显现） */
function lbListFromStream(src) {
  const st = src.stream;
  return {
    mode: 'flat', items: src.seedItems.slice(),
    total: Math.max(Number(st.total) || 0, src.seedItems.length),
    groupFn: st.groupFn, done: st.done, loading: false,
    nextOffset: st.nextOffset, queryBase: st.queryBase,
    itemAt(i) { return this.items[i] || null; },
    async ensure(i) {
      while (!this.done && i >= this.items.length) {
        if (this.loading) { await new Promise(r => setTimeout(r, 60)); continue; }
        this.loading = true;
        try {
          // 远距跳转（标尺拖到很远处）一次尽量多拉（上限 500/页），
          // 避免 30 条一页串行翻几十轮；相邻推进仍按 LB_PAGE 小页
          const gap = i - this.items.length;
          const want = gap <= LB_PAGE ? LB_PAGE
            : Math.min(500, Math.max(LB_PAGE, gap + 1));
          const q = new URLSearchParams(this.queryBase || '');
          q.set('limit', String(want));
          q.set('offset', String(this.nextOffset));
          const r = await api('/api/media?' + q.toString());
          const arr = await r.json();
          const hdr = parseInt(r.headers.get('X-Total-Count') || '0', 10) || 0;
          if (hdr > 0) this.total = Math.max(this.total, hdr);
          this.items.push.apply(this.items, arr);
          this.nextOffset += arr.length;
          if (arr.length < want || (this.total > 0 && this.nextOffset >= this.total))
            this.done = true;
          if (LB.open) lbRailRebuild();
        } catch (e) { this.done = true; } finally { this.loading = false; }
      }
      return this.items[i] || null;
    },
    groupAt(i) {
      let cur = null, last;
      for (let k = 0; k <= i && k < this.items.length; ++k) {
        const g = this.groupFn(this.items[k]);
        if (g !== last) { cur = { label: g, count: 0, start: k }; last = g; }
        if (cur) cur.count++;
      }
      return cur;
    },
    groups() {
      const arr = [];
      let last = null;
      for (let k = 0; k < this.items.length; ++k) {
        const g = this.groupFn(this.items[k]);
        if (g !== last) { arr.push({ label: g, count: 0, start: k }); last = g; }
        arr[arr.length - 1].count++;
      }
      return arr;
    },
  };
}

/* ---------- 当前条目展示（单张大图，切换即换图） ---------- */

function lbTotal() { return LB.list ? Math.max(0, LB.list.total) : 0; }

/* ---- 预览图下载管理：可中止（快速跳过的下载立即断开）、当前优先、邻图随后预取 ---- */
const LB_PV = { cache: new Map(), order: [], pending: new Map(), max: 30 };
const LB_BLANK_GIF = 'data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7';

/* 预览图尺寸缓存（/api/media/preview-meta，几十字节）：在图片字节到达前就算好铺满比例 */
const LB_META = { cache: new Map(), order: [], pending: new Map(), max: 300 };
function lbMetaOf(f) {
  const p = f.path;
  if (LB_META.cache.has(p)) return Promise.resolve(LB_META.cache.get(p));
  const cur = LB_META.pending.get(p);
  if (cur) return cur;
  const pr = fetch('/api/media/preview-meta?src=' + encodeURIComponent(p) +
      '&ticket=' + encodeURIComponent(state.ticket || ''))
    .then((r) => r.ok ? r.json() : { w: 0, h: 0 })
    .then((m) => {
      LB_META.pending.delete(p);
      const v = { w: Number(m && m.w) || 0, h: Number(m && m.h) || 0 };
      if (v.w > 0 && v.h > 0) {
        LB_META.cache.set(p, v);
        LB_META.order.push(p);
        while (LB_META.order.length > LB_META.max) {
          const oldP = LB_META.order.shift();
          LB_META.cache.delete(oldP);
        }
      }
      return v;
    })
    .catch(() => { LB_META.pending.delete(p); return { w: 0, h: 0 }; });
  LB_META.pending.set(p, pr);
  return pr;
}

function lbPvUrl(path) { return LB_PV.cache.get(path) || ''; }

function lbPvEvict() {
  while (LB_PV.order.length > LB_PV.max) {
    const p = LB_PV.order.shift();
    const u = LB_PV.cache.get(p);
    LB_PV.cache.delete(p);
    if (u && typeof URL !== 'undefined' && URL.revokeObjectURL) {
      try { URL.revokeObjectURL(u); } catch (e) { /* 忽略 */ }
    }
  }
}

/** 中止挂起的预览下载：keepFn(path, rec) 返回 true 的保留，其余立刻 abort */
function lbPvAbort(keepFn) {
  for (const [path, rec] of Array.from(LB_PV.pending)) {
    if (keepFn && keepFn(path, rec)) continue;
    try { if (rec.ctrl) rec.ctrl.abort(); } catch (e) { /* 忽略 */ }
    LB_PV.pending.delete(path);
  }
}

/** 取一张预览（blob URL）：内存命中直接返回；下载中复用；否则新开可中止请求 */
function lbPvLoad(f, kind) {
  const path = f.path;
  if (LB_PV.cache.has(path)) return Promise.resolve(LB_PV.cache.get(path));
  const cur = LB_PV.pending.get(path);
  if (cur) {
    if (kind === 'cur') cur.kind = 'cur';
    return cur.promise;
  }
  const ctrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
  const rec = { ctrl, kind: kind || 'pre', promise: null };
  const opts = {};
  if (ctrl) opts.signal = ctrl.signal;
  if (kind === 'cur') opts.priority = 'high';
  rec.promise = fetch(mediaPreviewOf(f), opts)
    .then((r) => {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.blob();
    })
    .then((blob) => {
      LB_PV.pending.delete(path);
      if (typeof URL === 'undefined' || !URL.createObjectURL) return mediaPreviewOf(f);
      const url = URL.createObjectURL(blob);
      LB_PV.cache.set(path, url);
      LB_PV.order.push(path);
      lbPvEvict();
      return url;
    })
    .catch((err) => {
      LB_PV.pending.delete(path);
      throw err;
    });
  LB_PV.pending.set(path, rec);
  return rec.promise;
}

/** 立刻中止不再需要的挂起下载（当前项与已加载的前后邻图除外） */
function lbPvKeepNear(i, total) {
  const keep = new Set();
  for (const d of [1, -1, 2, -2, 3]) {
    const k = i + d;
    if (k < 0 || k >= total) continue;
    const f = LB.list.itemAt(k);
    if (f) keep.add(f.path);
  }
  lbPvAbort((path) => keep.has(path));
}

/** 邻图预取（固定数量滑动窗口）：当前图加载完成后调用；前 3 后 2 共 5 张，
 *  每移动一格只新增最前面那一张、中止跳过的，保持预加载列表始终 5 张 */
const LB_PREFETCH_OFFSETS = [1, 2, 3, -1, -2];
function lbPrefetchNeighbors(i, token) {
  if (!LB.open || token !== LB.curToken || !LB.list) return;
  const offsets = LB_PREFETCH_OFFSETS;
  const get = (k) => {
    if (k < 0 || k >= lbTotal()) return Promise.resolve(null);
    const f = LB.list.itemAt(k);
    if (f) return Promise.resolve(f);
    return LB.list.ensure(k).catch(() => null);
  };
  Promise.all(offsets.map(d => get(i + d))).then((res) => {
    if (!LB.open || token !== LB.curToken) return;
    const cur = LB.list.itemAt(i);
    const want = new Set();
    if (cur && cur.kind === 'image') want.add(cur.path);
    res.forEach(f => { if (f && f.kind === 'image') want.add(f.path); });
    lbPvAbort((path) => want.has(path));      // 跳过的位置立刻断开
    for (const d of offsets) {
      const k = i + d;
      if (k < 0 || k >= lbTotal()) continue;
      const f = LB.list.itemAt(k);
      if (!f || f.kind !== 'image') continue;
      if (!LB.open || token !== LB.curToken) return;
      if (!(Number(f.previewWidth) > 0 && Number(f.previewHeight) > 0))
        lbMetaOf(f);                        // 仅老记录缺尺寸时回退查尺寸
      if (LB_PV.cache.has(f.path) || LB_PV.pending.has(f.path)) continue;
      lbPvLoad(f, 'pre').catch(() => {});
    }
  }).catch(() => {});
}

function lbShow(i, opts = {}) {
  if (!LB.open || !LB.list) return;
  const total = lbTotal();
  if (total <= 0) return;
  i = Math.max(0, Math.min(total - 1, i));
  const token = ++LB.curToken;
  LB.cur = i;
  if (!LB.stage.firstChild) LB.stage.innerHTML = '<div class="lb-loading">加载中…</div>';
  lbUpdateChrome(i, LB.list.itemAt(i));
  lbPvKeepNear(i, total);          // 快速跳转：先断开跳过的挂起下载
  const cached = LB.list.itemAt(i);
  if (cached) {
    lbRenderItem(cached, i, opts);
    lbRenderStrip();
    lbRailUpdate();
    return;
  }
  lbRenderStrip();
  lbRailUpdate();
  LB.list.ensure(i).then(f => {
    if (!LB.open || token !== LB.curToken) return;
    if (f) {
      lbRenderItem(f, i, opts);
    } else if (LB.textEl) LB.textEl.textContent = '加载失败';
  }).catch(() => {
    if (LB.open && token === LB.curToken && LB.textEl) LB.textEl.textContent = '加载失败';
  });
}

function lbRenderItem(f, i, opts = {}) {
  const stg = LB.stage;
  stg.innerHTML = '';
  LB.zoom = null;
  const src = mediaFileUrl(f.path);
  if (f.kind === 'video') {
    stg.innerHTML =
      '<div class="lb-media-video">' +
        '<video src="' + esc(src) + '" controls playsinline preload="metadata"></video>' +
        '<div class="lb-remux">' +
          '<button type="button" data-lb-remux>生成兼容 mp4（转封装）</button>' +
          '<button type="button" data-lb-compress>压缩为 H.264 720p</button>' +
          '<span class="muted" data-lb-hint></span>' +
        '</div>' +
      '</div>';
    stg.querySelector('[data-lb-remux]').onclick = (e) => {
      e.stopPropagation();
      lbSubmitRemux(f, false, stg);
    };
    stg.querySelector('[data-lb-compress]').onclick = (e) => {
      e.stopPropagation();
      lbSubmitRemux(f, true, stg);
    };
    // 视频同样支持放大缩小/平移：以视频原始像素尺寸建立与图片一致的 zoom 状态
    lbZoomTools(true);
    const vid = stg.querySelector('video');
    if (vid) {
      vid.draggable = false;
      LB.zoom = { img: vid, scale: 1, base: 1, fit: 1, min: 0.05, max: 8, x: 0, y: 0,
                  natW: 0, natH: 0, ready: false, userSet: false };
      vid.style.visibility = 'hidden';
      const token = LB.curToken;
      const onMeta = () => {
        if (!LB.open || token !== LB.curToken) return;
        const z = LB.zoom;
        if (!z || z.img !== vid) return;
        const vw = vid.videoWidth || 0, vh = vid.videoHeight || 0;
        if (vw <= 0 || vh <= 0) return;
        vid.style.maxWidth = 'none';
        vid.style.maxHeight = 'none';
        vid.style.flex = 'none';
        vid.style.width = vw + 'px';
        vid.style.height = vh + 'px';
        lbZoomInitDims(vw, vh);
        vid.style.visibility = '';
      };
      vid.addEventListener('loadedmetadata', onMeta);
      if (vid.readyState >= 1 && vid.videoWidth) onMeta();
    }
  } else if (f.kind === 'audio') {
    stg.innerHTML =
      '<div class="lb-media-audio"><div class="lb-audio-name">' + esc(f.name) + '</div>' +
      '<audio src="' + esc(src) + '" controls preload="metadata"></audio></div>';
    lbZoomTools(false);
  } else {
    // 当前图：直接 <img src=预览URL> 流式加载——渐进式 JPEG 随字节到达逐层清晰
    // （fetch→blob 会等整包下载完才显示，破坏渐进渲染）；
    // 已预取到内存的相邻图用 blob 秒开；拖动经过（scrub）先用缩略图占位、停稳再拉预览
    const token = LB.curToken;
    const img = document.createElement('img');
    img.className = 'lb-img';
    img.decoding = 'async';
    img.alt = '';
    img.draggable = false;
    LB.zoom = { img, scale: 1, base: 1, fit: 1, min: 0.05, max: 8, x: 0, y: 0,
                natW: 0, natH: 0, ready: false, userSet: false };
    img.style.visibility = 'hidden';         // 尺寸就绪前不显示，避免以原始像素大小闪一下
    // 尺寸直接来自扫描入库的列表字段（previewWidth/Height）；老记录缺失时才回退 preview-meta
    const knownW = Number(f.previewWidth) || 0, knownH = Number(f.previewHeight) || 0;
    if (knownW > 0 && knownH > 0) {
      lbZoomInitDims(knownW, knownH);
      img.style.visibility = '';
    } else {
      lbMetaOf(f).then((m) => {
        if (!LB.open || token !== LB.curToken) return;
        const z = LB.zoom;
        if (!z || z.img !== img || z.ready) return;
        if (m && m.w > 0 && m.h > 0) {
          lbZoomInitDims(m.w, m.h);
          img.style.visibility = '';
        }
      });
    }
    // 切走时中止上一张仍在下载的图片（改为空白 data URI 取消网络请求）
    if (LB.curImg && LB.curImg !== img) {
      try { LB.curImg.src = LB_BLANK_GIF; } catch (e) { /* 忽略 */ }
    }
    LB.curImg = img;
    const blur = document.createElement('div');
    blur.className = 'lb-blur';
    if (f.thumb) blur.style.backgroundImage = 'url("' + mediaThumbOf(f) + '")';
    const onLoaded = () => {
      if (!LB.open || token !== LB.curToken) return;
      blur.classList.remove('lb-show');
      img.classList.add('lb-loaded');
      if (LB.zoom && LB.zoom.img === img) {
        lbZoomInit();                       // 用真实尺寸校正 base/fit；userSet 保留用户缩放
        img.style.visibility = '';
      }
      lbPrefetchNeighbors(i, token);        // 当前图加载完再预取前后邻图
    };
    img.addEventListener('load', onLoaded);
    img.addEventListener('error', () => {
      if (!LB.open || token !== LB.curToken) return;
      blur.classList.remove('lb-show');
      img.classList.add('lb-loaded');
      img.style.visibility = '';
    });
    const blobUrl = lbPvUrl(f.path);
    if (blobUrl) {
      img.src = blobUrl;                    // 已预取到内存：秒开清晰图
    } else if (opts.scrub) {
      blur.classList.add('lb-show');        // 拖动中：缩略图即时占位
      stg.appendChild(blur);
      setTimeout(() => {
        if (!LB.open || token !== LB.curToken) return;
        img.src = mediaPreviewOf(f);        // 停稳 160ms 才拉当前预览
      }, 160);
    } else {
      // 当前预览若有对同一路径的挂起预取，先中止避免重复下载
      const pend = LB_PV.pending.get(f.path);
      if (pend) {
        try { if (pend.ctrl) pend.ctrl.abort(); } catch (e) { /* 忽略 */ }
        LB_PV.pending.delete(f.path);
      }
      img.src = mediaPreviewOf(f);
    }
    if (img.complete && img.naturalWidth) onLoaded();
    stg.appendChild(img);
    lbZoomTools(true);
  }
  lbUpdateChrome(i, f);
}

/* ---------- 缩放：默认铺满/100%，按钮 + 双击 + Ctrl+滚轮，放大后拖拽平移 ---------- */

/** 用已知像素尺寸初始化缩放：fit=完整铺满比例，base=默认（大图铺满/小图 100%）。
 *  用户加载过程中已手动改过缩放（userSet）时保留其缩放与平移，不被重新铺满覆盖。 */
function lbZoomInitDims(natW, natH) {
  const z = LB.zoom;
  if (!z || !z.img) return;
  z.natW = natW || 0;
  z.natH = natH || 0;
  const st = LB.stage.getBoundingClientRect();
  const fit = (z.natW > 0 && z.natH > 0 && st.width > 20 && st.height > 20)
    ? Math.min(st.width / z.natW, st.height / z.natH) : 1;
  z.fit = Math.max(z.min, Math.min(z.max, fit));
  z.base = Math.min(1, fit);
  if (!z.userSet) {
    z.scale = z.base;
    z.x = 0; z.y = 0;
  }
  z.ready = true;
  lbZoomApply();
}

function lbZoomInit() {
  const z = LB.zoom;
  if (!z || !z.img) return;
  lbZoomInitDims(z.img.naturalWidth || z.natW || 0,
                 z.img.naturalHeight || z.natH || 0);
}

function lbZoomApply() {
  const z = LB.zoom;
  if (!z || !z.img || !z.ready) return;
  z.img.style.transform = 'translate(' + z.x.toFixed(1) + 'px,' + z.y.toFixed(1) + 'px) scale(' + z.scale.toFixed(4) + ')';
  z.img.style.cursor = z.scale > z.base + 0.001 ? 'grab'
    : (z.img.tagName === 'VIDEO' ? '' : 'zoom-in');
  if (LB.pctEl) LB.pctEl.textContent = Math.round(z.scale * 100) + '%';
}

/** 平移范围：整块显示区都可查看，只保证图片不会整体甩出视野 */
function lbZoomClampPan(z) {
  const st = LB.stage.getBoundingClientRect();
  const w = z.natW * z.scale, h = z.natH * z.scale;
  const mx = Math.max(0, (w - st.width) / 2 + 40);
  const my = Math.max(0, (h - st.height) / 2 + 40);
  z.x = Math.max(-mx, Math.min(mx, z.x));
  z.y = Math.max(-my, Math.min(my, z.y));
}

function lbZoomSetScale(ns, cx, cy) {
  const z = LB.zoom;
  if (!z || !z.img || !z.ready) return;
  ns = Math.max(z.min, Math.min(z.max, ns));
  z.userSet = true;
  const rc = z.img.getBoundingClientRect();
  if (rc.width < 1 || rc.height < 1) {         // 图片头尚未解析完成：先设缩放
    z.scale = ns;
    lbZoomApply();
    return;
  }
  const ccx = rc.left + rc.width / 2 - z.x;   // 布局中心（屏幕坐标）
  const ccy = rc.top + rc.height / 2 - z.y;
  if (typeof cx !== 'number') { cx = ccx + z.x; cy = ccy + z.y; }
  const lx = ccx + (cx - (ccx + z.x)) / z.scale;
  const ly = ccy + (cy - (ccy + z.y)) / z.scale;
  z.x = cx - ccx - (lx - ccx) * ns;
  z.y = cy - ccy - (ly - ccy) * ns;
  z.scale = ns;
  lbZoomClampPan(z);
  lbZoomApply();
}

function lbZoomStep(factor, cx, cy) {
  const z = LB.zoom;
  if (!z || !z.ready) return;
  if (typeof cx !== 'number') {
    const r = LB.stage.getBoundingClientRect();
    cx = r.left + r.width / 2;
    cy = r.top + r.height / 2;
  }
  lbZoomSetScale(z.scale * factor, cx, cy);
}

function lbZoomTo(scale, cx, cy) { lbZoomSetScale(scale, cx, cy); }

function lbZoomResetCurrent() {
  const z = LB.zoom;
  if (!z || !z.ready) return;
  z.x = 0; z.y = 0;
  lbZoomSetScale(z.base);
}

function lbZoomTools(on) {
  ['lbZoomOut', 'lbZoomIn', 'lbFit', 'lbActual'].forEach(id => {
    const b = document.getElementById(id);
    if (b) b.disabled = !on;
  });
  if (LB.pctEl) {
    LB.pctEl.style.visibility = on ? 'visible' : 'hidden';
    LB.pctEl.textContent = on ? '—' : '';
  }
}

/* ---------- 顶部/底部信息 ---------- */

function lbUpdateChrome(i, f) {
  const g = LB.list ? LB.list.groupAt(i) : null;
  if (LB.titleEl)
    LB.titleEl.textContent = g ? (g.label + ' · ' + (Number(g.count) || 0) + ' 项') : '';
  if (LB.textEl) {
    const total = lbTotal() || i + 1;
    LB.textEl.textContent = f ? lightboxCaption(f, i, total) : '加载中…';
  }
  const star = document.getElementById('lbStar');
  if (star) {
    const fav = f ? !!f.favorite : false;
    star.textContent = fav ? '★' : '☆';
    star.classList.toggle('on', fav);
    star.disabled = !f;
  }
}

async function lbToggleStar() {
  const f = (LB.list && LB.cur >= 0) ? LB.list.itemAt(LB.cur) : null;
  if (!f) return;
  if (f.favorite) {
    try {
      await api('/api/media/favorite', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ path: f.path, favorite: false }) });
      f.favorite = false; f.tags = [];
    } catch (err) { notify('取消收藏失败：' + err); return; }
  } else {
    const tags = await openFavoriteTagsDialog(f.tags || []);
    if (tags === null) return;
    try {
      await api('/api/media/favorite', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ path: f.path, favorite: true, tags }) });
      f.favorite = true; f.tags = tags.slice();
    } catch (err) { notify('收藏失败：' + err); return; }
  }
  const star = document.getElementById('lbStar');
  if (star) {
    star.textContent = f.favorite ? '★' : '☆';
    star.classList.toggle('on', !!f.favorite);
  }
  syncMediaCardStar(f);
}

/* ---------- 左侧胶卷缩略图（上下箭头可长按连续切换） ---------- */

/** 单张胶卷缩略图（已缓存的图直接出 <img>；未取到的条目补取后插图） */
function lbMakeThumb(k) {
  const f = LB.list.itemAt(k);
  const d = document.createElement('div');
  d.className = 'lb-thumb';
  d.title = '第 ' + (k + 1) + ' 张';
  const isVid = !!(f && f.kind === 'video');
  const ph = document.createElement('span');
  ph.className = 'lb-thumb-ph' + (isVid ? ' lb-thumb-play' : '');
  ph.textContent = f ? (f.kind === 'video' ? '▶' : f.kind === 'audio' ? '♪' : '·') : '···';
  d.appendChild(ph);
  const setImg = (g) => {
    // 与相册网格/缩略图接口一致：图片与视频封面只要有 thumb 就显示
    if (!g || !g.thumb || d.querySelector('img')) return;
    const img = document.createElement('img');
    img.loading = 'lazy';                // 只加载滚到可见附近的，移动一格新加载一张
    img.decoding = 'async';
    img.src = mediaThumbOf(g);
    d.insertBefore(img, d.firstChild);
    if (g.kind === 'video') {
      // 视频封面保留 ▶ 播放角标
      ph.className = 'lb-thumb-ph lb-thumb-play';
      ph.textContent = '▶';
    } else if (ph.parentNode) {
      ph.remove();                       // 图片有缩略图后去掉占位点
    }
  };
  d.onclick = () => lbShow(k);
  if (f) setImg(f);
  else LB.list.ensure(k).then(setImg).catch(() => {});
  return d;
}

function lbRenderStrip() {
  const box = LB.stripBody;
  if (!box || !LB.list) return;
  const i = LB.cur;
  const total = lbTotal();
  if (total <= 0) {
    box.innerHTML = '';
    LB.stripWin = { from: -1, to: -1 };
    LB.stripCurEl = null;
    return;
  }
  // 连续胶卷：窗口以当前为中心建立，移动接近边缘时增量延伸（只追加/裁剪少量 DOM，
  // 不整段重建），并始终把选中项滚动到中间（到列表最上/最下才贴边）
  const CHUNK = 16;            // 一次延伸的张数
  const EDGE = 4;              // 距窗口边缘还剩几张就延伸
  const MAX_BACK = 36;         // 距当前超过此值的另一端缩略图裁掉，保持 DOM 有界
  const win = LB.stripWin;
  if (win.from < 0 || win.to >= total || !box.firstChild) {
    const from = Math.max(0, i - CHUNK);
    const to = Math.min(total - 1, i + CHUNK);
    const frag = document.createDocumentFragment();
    for (let k = from; k <= to; ++k) frag.appendChild(lbMakeThumb(k));
    box.innerHTML = '';
    box.appendChild(frag);
    LB.stripWin = { from, to };
    LB.stripCurEl = null;
  } else {
    if (i > win.to - EDGE) {
      const newTo = Math.min(total - 1, i + CHUNK);
      const frag = document.createDocumentFragment();
      for (let k = win.to + 1; k <= newTo; ++k) frag.appendChild(lbMakeThumb(k));
      box.appendChild(frag);
      win.to = newTo;
    }
    if (i < win.from + EDGE) {
      const newFrom = Math.max(0, i - CHUNK);
      const frag = document.createDocumentFragment();
      for (let k = newFrom; k < win.from; ++k) frag.appendChild(lbMakeThumb(k));
      box.insertBefore(frag, box.firstChild);
      win.from = newFrom;
    }
    while (win.from < i - MAX_BACK && win.from < win.to) {
      if (box.firstChild) box.removeChild(box.firstChild);
      win.from++;
    }
    while (win.to > i + MAX_BACK && win.to > win.from) {
      if (box.lastChild) box.removeChild(box.lastChild);
      win.to--;
    }
  }
  const curEl = box.children[i - win.from] || null;
  if (LB.stripCurEl !== curEl) {
    if (LB.stripCurEl) LB.stripCurEl.classList.remove('cur');
    if (curEl) curEl.classList.add('cur');
    LB.stripCurEl = curEl;
  }
  if (curEl) {
    const target = curEl.offsetTop - (box.clientHeight - curEl.offsetHeight) / 2;
    box.scrollTop = Math.max(0, Math.min(box.scrollHeight - box.clientHeight, target));
  }
}

/** 胶卷箭头：点击切换；按住 400ms 后每 220ms 连续切换 */
function lbBindArrow(btn, dir) {
  if (!btn) return;
  let hold = 0, rep = 0;
  const stop = () => { clearTimeout(hold); clearInterval(rep); hold = 0; rep = 0; };
  btn.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    lbStep(dir);
    hold = setTimeout(() => { rep = setInterval(() => lbStep(dir), 220); }, 420);
  });
  ['pointerup', 'pointercancel', 'pointerleave'].forEach(ev => btn.addEventListener(ev, stop));
  btn.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); lbStep(dir); }
  });
}

/* ---------- 右侧分组时间轴（拖动预览 + 实时跳转；点击刻度定位分组开头） ---------- */

function lbRailRebuild() {
  if (!LB.railTrack || !LB.list) return;
  const gs = LB.list.groups();
  LB.railTrack.querySelectorAll('.lb-rail-tick').forEach(t => t.remove());
  const total = Math.max(1, lbTotal());
  gs.forEach((g, gi) => {
    const t = document.createElement('i');
    t.className = 'lb-rail-tick';
    t.dataset.lbI = String(gi);
    t.style.top = (Math.max(0, Math.min(1, g.start / total)) * 100).toFixed(2) + '%';
    LB.railTrack.insertBefore(t, LB.railThumb);
  });
}

function lbRailUpdate() {
  if (!LB.list || !LB.railThumb) return;
  const total = Math.max(1, lbTotal());
  const frac = Math.max(0, Math.min(1, LB.cur / Math.max(1, total - 1)));
  LB.railThumb.style.top = (frac * 100).toFixed(2) + '%';
}

function lbRailShowBubble(text) {
  if (!LB.railBubble || !text) return;
  LB.railBubble.textContent = text;
  LB.railBubble.hidden = false;
  clearTimeout(LB.bubbleTimer);
  LB.bubbleTimer = setTimeout(() => { if (LB.railBubble) LB.railBubble.hidden = true; }, 1200);
}

function lbWireRail() {
  const track = LB.railTrack;
  if (!track || track.dataset.bound) return;
  track.dataset.bound = '1';
  let dragging = false;
  let lastIdx = -1, lastAt = 0, trail = 0;
  const fracAt = (clientY) => {
    const r = track.getBoundingClientRect();
    return Math.max(0, Math.min(1, (clientY - r.top) / Math.max(1, r.height)));
  };
  const idxAt = (frac) => {
    const total = lbTotal();
    if (total <= 0) return -1;
    return Math.max(0, Math.min(total - 1, Math.round(frac * (total - 1))));
  };
  const apply = (idx) => {
    if (idx < 0 || LB.cur === idx) return;
    LB.lastJumpAt = Date.now();
    lbShow(idx, { scrub: true });
  };
  // 拖动中按 80ms 节流实时切换（松手时立即落到最终位置）
  const liveApply = (idx) => {
    if (idx < 0 || idx === lastIdx) return;
    lastIdx = idx;
    const now = Date.now();
    const wait = 80 - (now - lastAt);
    if (wait <= 0) {
      lastAt = now;
      clearTimeout(trail);
      trail = 0;
      apply(idx);
    } else if (!trail) {
      trail = setTimeout(() => {
        trail = 0;
        lastAt = Date.now();
        if (dragging) apply(lastIdx);
      }, wait);
    }
  };
  const preview = (clientY, live) => {
    if (!LB.list) return -1;
    const frac = fracAt(clientY);
    const idx = idxAt(frac);
    if (idx < 0) return -1;
    const g = LB.list.groupAt(idx);
    if (LB.railBubble) {
      LB.railBubble.style.top = (frac * 100).toFixed(2) + '%';
      lbRailShowBubble(g ? (g.label + ' · ' + (Number(g.count) || 0) + ' 项') : '第 ' + (idx + 1) + ' 张');
    }
    if (live) liveApply(idx);
    return idx;
  };
  track.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    dragging = true;
    lastIdx = -1;
    lastAt = 0;
    track.classList.add('dragging');
    try { track.setPointerCapture(e.pointerId); } catch (_) { /* 忽略 */ }
    preview(e.clientY, true);
  });
  track.addEventListener('pointermove', (e) => { if (dragging) preview(e.clientY, true); });
  const end = (e) => {
    if (!dragging) return;
    dragging = false;
    track.classList.remove('dragging');
    clearTimeout(trail);
    trail = 0;
    const idx = preview(e && e.clientY != null ? e.clientY : null, false);
    if (idx >= 0) {
      LB.lastJumpAt = Date.now();
      lbShow(idx);                        // 松手：立即加载当前预览
    }
  };
  track.addEventListener('pointerup', end);
  track.addEventListener('pointercancel', end);
}

/* ---------- 切换（方向键 / 箭头 / 滚轮 / 滑动） ---------- */

function lbStep(dir) {
  if (!LB.list || !LB.open) return;
  const total = lbTotal();
  const n = LB.cur + dir;
  if (n < 0 || n > total - 1) return;
  lbShow(n);
}

/* ---------- 覆盖层 ---------- */

function lbEnsureOverlay() {
  if (LB.overlay) return LB.overlay;
  const ov = document.createElement('div');
  ov.id = 'lightbox';
  ov.innerHTML =
    '<div class="lb-top">' +
      '<div class="lb-title" id="lbTitle"></div>' +
      '<div class="lb-tools">' +
        '<button type="button" id="lbZoomOut" title="缩小">−</button>' +
        '<span class="lb-pct" id="lbPct">—</span>' +
        '<button type="button" id="lbZoomIn" title="放大（Ctrl+滚轮 / 单击图片）">＋</button>' +
        '<button type="button" id="lbFit" title="铺满（完整显示，小图也放大）">铺满</button>' +
        '<button type="button" id="lbActual" title="原始尺寸 100%">100%</button>' +
        '<button type="button" class="lb-star" id="lbStar" title="收藏">☆</button>' +
        '<button type="button" id="lbClose" title="关闭 (Esc)">×</button>' +
      '</div>' +
    '</div>' +
    '<div class="lb-stage" id="lbStage"></div>' +
    '<div class="lb-strip" id="lbStrip">' +
      '<button type="button" class="lb-strip-btn" id="lbStripPrev" title="上一张（长按连续切换）">▲</button>' +
      '<div class="lb-strip-body" id="lbStripBody"></div>' +
      '<button type="button" class="lb-strip-btn" id="lbStripNext" title="下一张（长按连续切换）">▼</button>' +
    '</div>' +
    '<div class="lb-bottom"><span id="lbText"></span></div>' +
    '<div class="lb-rail" id="lbRail">' +
      '<div class="lb-rail-track"><div class="lb-rail-line"></div>' +
      '<div class="lb-rail-thumb"></div></div>' +
      '<div class="lb-rail-bubble" hidden></div>' +
    '</div>';
  document.body.appendChild(ov);
  LB.overlay = ov;
  LB.stage = ov.querySelector('#lbStage');
  LB.stripBody = ov.querySelector('#lbStripBody');
  LB.pctEl = ov.querySelector('#lbPct');
  LB.titleEl = ov.querySelector('#lbTitle');
  LB.textEl = ov.querySelector('#lbText');
  LB.rail = ov.querySelector('#lbRail');
  LB.railTrack = ov.querySelector('.lb-rail-track');
  LB.railThumb = ov.querySelector('.lb-rail-thumb');
  LB.railBubble = ov.querySelector('.lb-rail-bubble');

  ov.querySelector('#lbClose').onclick = closeLightbox;
  ov.querySelector('#lbZoomIn').onclick = () => lbZoomStep(1.25);
  ov.querySelector('#lbZoomOut').onclick = () => lbZoomStep(1 / 1.25);
  ov.querySelector('#lbFit').onclick = () => { const z = LB.zoom; if (z && z.ready) lbZoomTo(z.fit); };
  ov.querySelector('#lbActual').onclick = () => lbZoomTo(1);
  ov.querySelector('#lbStar').onclick = lbToggleStar;
  lbBindArrow(ov.querySelector('#lbStripPrev'), -1);
  lbBindArrow(ov.querySelector('#lbStripNext'), 1);

  // 滚轮：普通滚轮切换图片（整层可触发）；Ctrl+滚轮缩放当前图片
  ov.addEventListener('wheel', (e) => {
    if (e.ctrlKey) {
      const z = LB.zoom;
      if (!z || !z.ready) return;
      e.preventDefault();
      lbZoomStep(e.deltaY < 0 ? 1.25 : 1 / 1.25, e.clientX, e.clientY);
      return;
    }
    // 滚轮始终切换上一张/下一张（视频/音频打开时同样切换）；
    // 阻止默认滚动，避免胶卷栏被滚轮单独滚走、选中项偏离居中
    e.preventDefault();
    const now = Date.now();
    if (now < (LB.wheelLock || 0)) return;
    // deltaMode：0=像素 1=行（Firefox 每格 deltaY≈3）2=页
    const unit = e.deltaMode === 1 ? 33 : e.deltaMode === 2 ? 120 : 1;
    LB.wheelAcc = (LB.wheelAcc || 0) + (e.deltaY || 0) * unit;
    if (Math.abs(LB.wheelAcc) >= 20) {
      lbStep(LB.wheelAcc > 0 ? 1 : -1);
      LB.wheelAcc = 0;
      LB.wheelLock = now + 140;
    }
  }, { passive: false });

  // 单击图片：放大（约 2.5 倍或 100%）/ 已放大则还原默认；拖拽（平移/滑动）后不触发
  LB.stage.addEventListener('click', (e) => {
    const onImg = (e.target.classList && e.target.classList.contains('lb-img'))
                  || LB.pdOnImg;
    if (!onImg) return;
    if (Date.now() - (LB.lastDragAt || 0) < 250) return;
    const z = LB.zoom;
    if (!z || !z.ready) return;
    e.preventDefault();
    if (z.scale > z.base + 0.001) lbZoomResetCurrent();
    else lbZoomTo(Math.max(1, z.base * 2.5), e.clientX, e.clientY);
  });

  // 双击视频：放大/还原（单击保留播放/暂停等原生控件交互）
  LB.stage.addEventListener('dblclick', (e) => {
    if (!e.target || e.target.tagName !== 'VIDEO') return;
    const z = LB.zoom;
    if (!z || !z.ready) return;
    e.preventDefault();
    if (z.scale > z.base + 0.001) lbZoomResetCurrent();
    else lbZoomTo(Math.max(1, z.base * 2.5), e.clientX, e.clientY);
  });

  // 拖拽：放大后平移；未放大时左右滑动切换、下滑关闭
  let pd = null;
  LB.stage.addEventListener('pointerdown', (e) => {
    if (e.target.closest && e.target.closest('audio,button,.lb-remux,.lb-rail,.lb-strip,.lb-top,.lb-bottom')) return;
    const z = LB.zoom;
    const zoomed = !!(z && z.ready && z.scale > z.base + 0.001);
    if (e.target.tagName === 'VIDEO') {
      if (!zoomed) return;                       // 未放大：交给原生视频控件
      const r = e.target.getBoundingClientRect();
      if (e.clientY > r.bottom - 52) return;     // 底部控制条区域：交给控件
    }
    LB.pdOnImg = !!(e.target.classList && e.target.classList.contains('lb-img'));
    if (zoomed) {
      pd = { mode: 'pan', x: e.clientX, y: e.clientY, ox: z.x, oy: z.y };
      LB.stage.classList.add('panning');
      try { LB.stage.setPointerCapture(e.pointerId); } catch (_) { /* 忽略 */ }
      e.preventDefault();
    } else {
      pd = { mode: 'swipe', x: e.clientX, y: e.clientY, t: Date.now() };
    }
  });
  LB.stage.addEventListener('pointermove', (e) => {
    if (!pd) return;
    if (Math.abs(e.clientX - pd.x) > 5 || Math.abs(e.clientY - pd.y) > 5)
      LB.lastDragAt = Date.now();
    if (pd.mode !== 'pan' || !LB.zoom) return;
    const z = LB.zoom;
    z.x = pd.ox + e.clientX - pd.x;
    z.y = pd.oy + e.clientY - pd.y;
    lbZoomClampPan(z);
    lbZoomApply();
  });
  const pdUp = (e) => {
    if (!pd) return;
    const p = pd;
    pd = null;
    LB.stage.classList.remove('panning');
    if (p.mode !== 'swipe') return;
    const dx = e.clientX - p.x, dy = e.clientY - p.y;
    const dt = Date.now() - p.t;
    if (dy > 120 && Math.abs(dy) > Math.abs(dx) * 1.5 && dt < 700) { closeLightbox(); return; }
    if (Math.abs(dx) > 80 && Math.abs(dx) > Math.abs(dy) * 1.2 && dt < 700) {
      LB.lastDragAt = Date.now();
      lbStep(dx < 0 ? 1 : -1);
    }
  };
  LB.stage.addEventListener('pointerup', pdUp);
  LB.stage.addEventListener('pointercancel', pdUp);

  document.addEventListener('keydown', (e) => {
    if (!LB.open) return;
    if (openModalCount > 0) return;
    if (e.key === 'Escape') { e.preventDefault(); closeLightbox(); }
    else if (e.key === 'ArrowDown' || e.key === 'ArrowRight') { e.preventDefault(); lbStep(1); }
    else if (e.key === 'ArrowUp' || e.key === 'ArrowLeft') { e.preventDefault(); lbStep(-1); }
    else if (e.key === '+' || e.key === '=') { e.preventDefault(); lbZoomStep(1.25); }
    else if (e.key === '-') { e.preventDefault(); lbZoomStep(1 / 1.25); }
    else if (e.key === '0') { e.preventDefault(); lbZoomResetCurrent(); }
  });

  // 窗口尺寸变化：重新按新视口计算铺满比例
  window.addEventListener('resize', () => {
    if (!LB.open) return;
    if (LB.zoom && LB.zoom.ready) lbZoomInit();
    lbRenderStrip();
  });

  lbWireRail();
  return ov;
}

/** 打开灯箱（从当前页数据源进入：单页=全部图片；分层=当前目录/搜索/收藏） */
function openLightbox(index, fromEl) {
  const items = state.mediaItems || [];
  if (!items.length) return;
  index = Math.max(0, Math.min(items.length - 1, index));
  state.lightboxIndex = index;
  const f0 = items[index];
  const by = state.albumBy || 'date';
  const src = lbBuildSource(f0, fromEl, by);
  const ov = lbEnsureOverlay();
  LB.list = src.kind === 'grouped' ? lbListFromGrouped(src) : lbListFromStream(src);
  ov.style.display = 'flex';
  LB.open = true;
  LB.by = by;
  LB.cur = -1;
  LB.curToken++;
  LB.zoom = null;
  LB.wheelAcc = 0;
  LB.stage.innerHTML = '';
  LB.stripBody.innerHTML = '';
  LB.stripWin = { from: -1, to: -1 };
  LB.stripCurEl = null;
  LB.curImg = null;
  if (LB.railBubble) LB.railBubble.hidden = true;
  lbRailRebuild();
  const startIdx = src.kind === 'grouped'
    ? (LB.list.secs[src.start.si] ? LB.list.secs[src.start.si].start + src.start.off : 0)
    : src.start.index;
  lbShow(startIdx);
}

function closeLightbox() {
  LB.open = false;
  LB.curToken++;
  LB.zoom = null;
  LB.list = null;
  LB.cur = -1;
  lbPvAbort(null);                    // 关灯箱：中止全部挂起的预览下载
  if (LB.curImg) {
    try { LB.curImg.src = LB_BLANK_GIF; } catch (e) { /* 忽略 */ }
    LB.curImg = null;
  }
  clearTimeout(LB.jumpTimer);
  if (LB.stage) LB.stage.innerHTML = '';
  if (LB.stripBody) LB.stripBody.innerHTML = '';
  LB.stripWin = { from: -1, to: -1 };
  LB.stripCurEl = null;
  if (LB.overlay) LB.overlay.style.display = 'none';
  if (LB.railTrack) LB.railTrack.querySelectorAll('.lb-rail-tick').forEach(t => t.remove());
  if (LB.railThumb) LB.railThumb.style.top = '0%';
  if (LB.railBubble) LB.railBubble.hidden = true;
}


/** 条目所属分组名（按当前分组方式：时间/格式/类型/路径/位置/AI 标注） */
function lbGroupOf(f, by) {
  const t = ((f.taken || f.mtime || 0) * 1000) || 0;
  const d = t ? new Date(t) : new Date();
  const pad = (n) => String(n).padStart(2, '0');
  if (by === 'day') return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
  if (by === 'date') return `${d.getFullYear()}-${pad(d.getMonth() + 1)}`;
  if (by === 'format') return String(f.format || '未知').toUpperCase();
  if (by === 'type') return ({ image: '照片', video: '视频', audio: '音频' }[f.kind] || f.kind || '其他');
  if (by === 'path') {
    const p = String(f.path || '');
    const i = p.lastIndexOf('/');
    return i > 0 ? p.slice(0, i) : p;
  }
  if (by === 'place') {
    if (f.latitude || f.longitude)
      return `${Number(f.latitude).toFixed(2)},${Number(f.longitude).toFixed(2)}`;
    return '未知位置';
  }
  const ai = Array.isArray(f.ai) ? f.ai : [];
  if (by === 'person') {
    const hit = ai.find(x => String(x).startsWith('face:'));
    return hit ? hit.slice(5) : '未知人物';
  }
  if (by === 'object' || by === 'scene' || by === 'label') {
    const pre = (by === 'label' ? 'object' : by) + ':';
    const hit = ai.find(x => String(x).startsWith(pre));
    return hit ? hit.slice(pre.length) : '未分类';
  }
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}`;
}

/** 分层模式（目录内）细分：date 分组按天细分，其余沿用分组字段 */
function lbGroupOfLayered(f, by) {
  return lbGroupOf(f, by === 'date' ? 'day' : by);
}

/** 解析灯箱数据源：单页=全部分组；分层=当前目录/搜索/收藏 */
function lbBuildSource(item, fromEl, by) {
  // 1) 相册单页：数据源 = 全部分组（按当前分组方式，分组清单来自相册分组接口）
  const sp = state.mediaSinglePage;
  if (state.mediaLay === 'single' && !state.mediaFav && !(state.mediaQ || '').trim()
      && sp && sp.by === by && Array.isArray(sp.groups) && sp.groups.length) {
    const sections = sp.groups.map((g, gi) => {
      const st = sp.sts[gi];
      return {
        key: String(g.key), label: g.label || String(g.key),
        count: Number(g.count) || 0,
        fetch: (offset, limit) => sp.fetchPage(g, offset, limit),
        seedItems: (st && Array.isArray(st.items)) ? st.items.slice() : [],
        seedDone: !!(st && st.done),
      };
    });
    let si = -1, off = 0;
    const secEl = fromEl && fromEl.closest ? fromEl.closest('.sp-group') : null;
    const keyStr = secEl ? String(secEl.dataset.spKey || '') : '';
    if (keyStr) si = sections.findIndex(s => s.key === keyStr);
    if (si >= 0) {
      off = sections[si].seedItems.indexOf(item);
      if (off < 0) off = 0;
    }
    if (si < 0) {
      si = sections.findIndex(s => s.seedItems.indexOf(item) >= 0);
      if (si >= 0) off = sections[si].seedItems.indexOf(item);
    }
    if (si < 0) { si = 0; off = 0; }
    return { kind: 'grouped', by, sections, start: { si, off, item } };
  }

  const content = state.mediaContent || null;
  const seedItems = (state.mediaItems || []).slice();

  // 2) 收藏：静态列表，按当前分组方式切块
  if (content && content.static) {
    const groups = [];
    const map = new Map();
    seedItems.forEach((it) => {
      const key = lbGroupOfLayered(it, by);
      let g = map.get(key);
      if (!g) {
        g = { key, label: key, count: 0, fetch: null, seedItems: [], seedDone: true };
        map.set(key, g);
        groups.push(g);
      }
      g.seedItems.push(it);
      g.count++;
    });
    const startIndex = Math.max(0, seedItems.indexOf(item));
    let si = 0, off = 0, acc = 0;
    for (let i = 0; i < groups.length; ++i) {
      const n = groups[i].seedItems.length;
      if (startIndex >= acc && startIndex < acc + n) { si = i; off = startIndex - acc; break; }
      acc += n;
    }
    return { kind: 'grouped', by, sections: groups, start: { si, off, item } };
  }

  // 3) 当前内容视图（目录/搜索）：分页流 + 动态分组
  const qb = content && content.queryBase
    ? content.queryBase
    : albumQuery(by, '', { lib: String(state.mediaLib || ''),
                           order: state.mediaOrder || 'time_desc' }).toString();
  const total = Math.max(Number(state.mediaTotal) || 0, seedItems.length);
  const stream = {
    queryBase: qb,
    nextOffset: seedItems.length,
    total,
    loading: false,
    done: seedItems.length >= total || total <= 0,
    groupFn: (f) => lbGroupOfLayered(f, by),
  };
  const startIndex = Math.max(0, seedItems.indexOf(item));
  return { kind: 'stream', by, seedItems, stream, start: { index: startIndex, item } };
}

async function lbSubmitRemux(f, compress, el) {
  const hint = el.querySelector('[data-lb-hint]');
  if (hint) hint.textContent = compress ? '已提交压缩任务…' : '已提交后台处理…';
  try {
    const body = { path: f.path };
    if (compress) body.compress = true;
    const r = await (await api('/api/media/remux', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    })).json();
    if (hint) hint.textContent = (compress
      ? '压缩中（较慢），完成后出现在媒体库：'
      : '后台处理中，完成后出现在媒体库：') + (r.output || '');
  } catch (e) {
    if (hint) hint.textContent = '提交失败：' + e;
  }
}

/** 灯箱收藏状态变化后，同步网格卡片上的星标（不整页重绘） */
function syncMediaCardStar(f) {
  const idx = (state.mediaItems || []).indexOf(f);
  if (idx < 0) return;
  const card = document.querySelector('[data-media-idx="' + idx + '"]');
  if (!card) return;
  const star = card.querySelector('.star');
  if (star) {
    star.classList.toggle('on', !!f.favorite);
    star.textContent = f.favorite ? '★' : '☆';
    star.title = f.favorite ? '取消收藏' : '收藏';
  }
}

/** 后台预热图片；Node 交互测试没有 Image，直接跳过 */
function preloadImage(url) {
  if (typeof Image === 'undefined') return;
  const img = new Image();
  img.decoding = 'async';
  img.src = url;
  if (img.decode) img.decode().catch(() => {});
}

/** 灯箱底部说明（当前条目） */
function lightboxCaption(f, index, total) {
  return `${f.name} · ${f.format} · ${humanSize(f.size || 0)}` +
    (f.duration ? ` · ${humanDuration(f.duration)}` : '') +
    `（${index + 1}/${total}）`;
}

function bindMediaToolbar(panel, by) {
  const sel = panel.querySelector('#albumBy');
  if (sel) sel.onchange = () => {
    state.albumBy = sel.value;
    state.albumKey = '';
    scrollPageTop();
    refreshMedia({ focusId: 'albumBy' });
  };
  const locOptions = [
    { key: '', label: '全部' },
    { key: 'lib:0', label: '相册' },
    { key: '@fav', label: '收藏' },
    ...(state.mediaLibs || []).filter(l => Number(l.id) !== 0)
      .map(l => ({ key: 'lib:' + l.id, label: l.name })),
  ];
  bindMediaLocation(panel, locOptions);
  const viewBtn = panel.querySelector('#mediaView');
  if (viewBtn) viewBtn.onclick = () => {
    state.mediaView = state.mediaView === 'list' ? 'grid' : 'list';
    refreshMedia({ reuse: true });
  };
  const layBtn = panel.querySelector('#mediaLay');
  if (layBtn) layBtn.onclick = () => {
    state.mediaLay = state.mediaLay === 'single' ? 'layers' : 'single';
    setLayPref('linas_media_lay', state.mediaLay);
    state.albumKey = '';
    scrollPageTop();
    refreshMedia();
  };
  const refreshBtn = panel.querySelector('#mediaRefresh');
  if (refreshBtn) refreshBtn.onclick = () => refreshMedia();
  const mkdirBtn = panel.querySelector('#mediaMkdir');
  if (mkdirBtn && !mkdirBtn.disabled) mkdirBtn.onclick = async () => {
    const libId = Number(String(state.mediaLoc || '').slice(4));
    if (!libId) return;
    const name = await modalPrompt('文件夹名称（可含子路径，如 2026/春节）');
    if (!name || !name.trim()) return;
    try {
      await api('/api/media/libs/folder', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ lib: libId, name: name.trim() }) });
      notify('文件夹已创建，媒体扫描会自动收录其中的媒体');
      try { await api('/api/media/scan', { method: 'POST' }); } catch (e) { /* 忽略 */ }
      refreshMedia();
    } catch (e) { notify('创建失败：' + e); }
  };
  const order = panel.querySelector('#mediaOrder');
  if (order) order.onchange = () => {
    state.mediaOrder = order.value;
    refreshMedia({ focusId: 'mediaOrder' });
  };
  const multi = panel.querySelector('#multiSelectBtn');
  if (multi) multi.onclick = () => toggleMediaSelectMode(panel);
  // 面包屑点击跳转：''=回位置根（清相册与搜索），@search=只清搜索，其它=跳到该相册
  panel.querySelectorAll('[data-mcrumb]').forEach(a => a.onclick = (e) => {
    e.preventDefault();
    const v = a.dataset.mcrumb;
    if (v === '@search') {
      state.mediaQ = '';
      refreshMedia({ focusId: 'mediaSearch' });
      return;
    }
    state.albumKey = v;
    state.mediaQ = '';
    scrollPageTop();
    refreshMedia();
  });
  const up = panel.querySelector('#mediaUp');
  if (up && !up.disabled) up.onclick = () => {
    if ((state.mediaQ || '').trim()) {
      state.mediaQ = '';          // 搜索结果 → 回到相册内容
      refreshMedia({ focusId: 'mediaSearch' });
      return;
    }
    state.albumKey = '';          // 相册内容 → 回到相册列表
    scrollPageTop();
    refreshMedia();
  };
  const search = panel.querySelector('#mediaSearch');
  const searchGo = panel.querySelector('#mediaSearchGo');
  const searchClear = panel.querySelector('#mediaSearchClear');
  if (search) {
    const apply = () => {
      const v = String(search.value || '').trim();
      if (searchClear) searchClear.hidden = !v;
      if (v === (state.mediaQ || '')) return;
      state.mediaQ = v;
      if (v) state.albumKey = '';
      refreshMedia({ focusId: 'mediaSearch' });
    };
    search.oninput = debounce(apply, 300);
    search.onkeydown = (e) => {
      if (e.key === 'Enter') apply();
      else if (e.key === 'Escape') { search.value = ''; apply(); }
    };
    if (searchGo) searchGo.onclick = apply;
    if (searchClear) searchClear.hidden = !(state.mediaQ || '').trim();
  }
}

/** 磁盘健康缓存（渲染磁盘页时懒加载一次），供表格显示 */
const diskHealth = new Map();
async function loadDiskHealth() {
  try {
    for (const h of await (await api('/api/storage/health')).json())
      diskHealth.set(h.device, h.available ? h.health : '不可测');
  } catch (e) { /* 忽略：健康信息不可用不影响磁盘列表 */ }
}
function diskHealthOf(device) { return diskHealth.get(device) || '—'; }

function bindScan(panel) {
  bindMediaToolbar(panel, state.albumBy || 'date');
}

async function renderShares(panel) {
  const admin = isAdmin();
  const shares = await (await api('/api/shares')).json();
  let users = [];
  let groups = [];
  if (admin) {
    try { users = await (await api('/api/users')).json(); } catch (e) { users = []; }
    try { groups = await (await api('/api/groups')).json(); } catch (e) { groups = []; }
  }
  const types = [['ftp', 'FTP'], ['smb', 'SMB'], ['sftp', 'SFTP'], ['webdav', 'WebDAV']];
  let html = '<div class="toolbar">' +
    '<span class="muted">每个共享只启用一种协议；未出现在授权列表中的用户/组没有任何访问权限。</span></div>';
  for (const [type, label] of types) {
    const list = shares.filter(s => s.protocol === type);
    const tip = type === 'webdav'
      ? '（内嵌在 Web 服务：http://主机:8090/dav/）' : '';
    html += `<h3>${label} 共享 <small class="muted">${tip}</small> ` +
      (admin ? `<button data-new-share="${type}">新建 ${label} 共享</button>` : '') + '</h3>';
    if (!list.length) {
      html += `<p class="muted">暂无 ${label} 共享。</p>`;
      continue;
    }
    html += '<table><thead><tr><th>名称</th><th>路径</th>' +
      '<th>加密</th><th>目录</th><th></th></tr></thead><tbody>';
    for (const s of list) {
      const pathCell = admin
        ? (esc(s.path || '') + (s.pathExists ? '' : ' <span class="error">（目录不存在）</span>'))
        : '<span class="muted">—</span>';
      html += `<tr><td>${esc(s.name)}</td>` +
        `<td>${pathCell}</td>` +
        `<td>${type === 'smb' ? (s.smbEncrypt ? '要求加密' : '可选') : '—'}</td>` +
        `<td>${s.pathExists ? '正常' : '<span class="error">缺失</span>'}</td>` +
        `<td>` + (admin ? `<button data-edit-share="${s.id}" data-share-type="${type}">编辑</button> ` +
                          `<button data-del-share="${s.id}">删除</button>` : '') + '</td></tr>';
    }
    html += '</tbody></table>';
  }
  panel.innerHTML = html;
  bindShares(panel, shares, users, groups);
}

const SHARE_TYPE_LABELS = { ftp: 'FTP', smb: 'SMB', sftp: 'SFTP', webdav: 'WebDAV' };

/**
 * 共享编辑表单的 HTML。协议由所在分区决定（每个共享只启用一种协议）；
 * 授权是显式白名单：用户/组 × 读/写，什么都不勾 = 无人可访问。
 */
function shareFormHtml(def, type, users, groups) {
  const d = def || {};
  const isEdit = !!def;
  const t = type || d.protocol || 'ftp';
  const label = SHARE_TYPE_LABELS[t] || String(t).toUpperCase();
  return '<div class="modal-box wide share-form share-editor">' +
    `<h3>${isEdit ? '编辑' : '新建'} ${esc(label)} 共享</h3>` +
    '<div class="share-editor-fields">' +
      '<label class="share-field-row"><span>共享名</span>' +
        `<input id="sfName" maxlength="32" value="${esc(d.name || '')}"` +
        ' placeholder="字母/数字/_- .$，1-32 字符">' +
      '</label>' +
      '<label class="share-field-row"><span>路径</span>' +
        '<span class="pick-group">' +
          `<input id="sfPath" value="${esc(d.path || '')}"` +
          ' placeholder="/srv/media 或 ./share/name">' +
          '<button id="sfPathPick" type="button">浏览…</button>' +
        '</span>' +
      '</label>' +
    '</div>' +
    '<div class="share-editor-checks">' +
      (t === 'smb'
        ? '<label class="share-check"><input id="sfSmbEncrypt" type="checkbox"' +
          `${d.smbEncrypt ? ' checked' : ''}> 要求 SMB 3.x 加密</label>`
        : '') +
      '<label class="share-check"><input id="sfCreateDir" type="checkbox"' +
        `${isEdit ? '' : ' checked'}> 目录不存在时自动创建</label>` +
    '</div>' +
    '<div class="share-editor-acl">' +
      '<div class="share-editor-acl-head"><b>授权</b>' +
        '<span class="muted">按协议：读 / 写（组优先，组勾选后成员置灰跟随）</span></div>' +
      '<div id="sfAclTree"></div>' +
    '</div>' +
    '<p id="sfError" class="error share-form-error"></p>' +
    '<div class="modal-actions">' +
      '<button id="sfCancel" type="button">取消</button>' +
      '<button id="sfSave" type="button" class="primary">保存</button>' +
    '</div></div>';
}

/** 共享新建/编辑表单：返回提交给 /api/shares 的对象，取消返回 null */
async function askShare(def, type, users, groups) {
  let defaultRoot = '';
  if (!def) {
    try { defaultRoot = (await (await api('/api/shares/defaults')).json()).root || ''; }
    catch (e) { defaultRoot = ''; }
  }
  return new Promise((resolve) => {
    const isEdit = !!def;
    const t = type || (def && def.protocol) || 'ftp';
    const dlg = document.createElement('div');
    dlg.id = 'shareFormDialog';
    dlg.className = 'modal';
    dlg.innerHTML = shareFormHtml(def, t, users, groups);
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    let done = false;
    const finish = (value) => {
      if (done) return;
      done = true;
      document.removeEventListener('keydown', onKey);
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(value);
    };
    const tree = createShareAclTree(dlg.querySelector('#sfAclTree'), def || {},
                                    users || [], groups || []);
    const submit = () => {
      const nameEl = dlg.querySelector('#sfName');
      const pathEl = dlg.querySelector('#sfPath');
      const name = nameEl && nameEl.value ? nameEl.value.trim() : '';
      const path = pathEl && pathEl.value ? pathEl.value.trim() : '';
      const errorEl = dlg.querySelector('#sfError');
      if (!name || !/^[A-Za-z0-9_.$-]{1,32}$/.test(name)) {
        if (errorEl) errorEl.textContent = '共享名需 1-32 个字符，只允许字母/数字/下划线/中划线/点/$';
        return;
      }
      if (name === 'IPC$') {
        if (errorEl) errorEl.textContent = 'IPC$ 为系统保留名';
        return;
      }
      if (!path) {
        if (errorEl) errorEl.textContent = '共享路径不能为空';
        return;
      }
      const acl = tree.collect();
      if (!acl.readUsers.length && !acl.writeUsers.length
          && !acl.readGroups.length && !acl.writeGroups.length) {
        if (errorEl) errorEl.textContent = '至少给一个用户或组授权，否则无人能访问该共享';
        return;
      }
      const smbEl = dlg.querySelector('#sfSmbEncrypt');
      const createEl = dlg.querySelector('#sfCreateDir');
      finish({
        id: isEdit ? def.id : 0,
        name: name,
        path: path,
        protocol: t,
        readUsers: acl.readUsers,
        writeUsers: acl.writeUsers,
        readGroups: acl.readGroups,
        writeGroups: acl.writeGroups,
        smbEncrypt: t === 'smb' ? !!(smbEl && smbEl.checked) : false,
        createDir: !!(createEl && createEl.checked),
      });
    };
    const onKey = (e) => {
      if (e.key === 'Escape') finish(null);
      else if (e.key === 'Enter' && e.target && e.target.tagName !== 'BUTTON') {
        e.preventDefault();
        submit();
      }
    };
    dlg.querySelector('#sfSave').onclick = submit;
    dlg.querySelector('#sfCancel').onclick = () => finish(null);
    dlg.onclick = (e) => { if (e.target === dlg) finish(null); };
    document.addEventListener('keydown', onKey);
    openModalCount++;
    const nameEl = dlg.querySelector('#sfName');
    const pathEl = dlg.querySelector('#sfPath');
    const pickBtn = dlg.querySelector('#sfPathPick');
    if (pickBtn) pickBtn.onclick = async () => {
      const start = isEdit && def.path ? def.path : defaultRoot;
      const picked = await openFsPicker({ start, title: '选择共享目录' });
      if (picked == null) return;
      pathEl.value = picked;
      pathEl.dispatchEvent(new Event('input', { bubbles: true }));
    };
    const focusEl = isEdit ? pathEl : nameEl;
    if (focusEl && focusEl.focus) focusEl.focus();
    if (focusEl && focusEl.select) focusEl.select();
  });
}

function bindShares(panel, shares, users, groups) {
  panel.querySelectorAll('[data-new-share]').forEach(b => b.onclick = async () => {
    const def = await askShare(null, b.dataset.newShare, users, groups);
    if (!def) return;
    try {
      await api('/api/shares', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                                 body: JSON.stringify(def) });
    } catch (e) { notify('创建失败：' + e); }
    loadTab('shares');
  });
  panel.querySelectorAll('[data-edit-share]').forEach(b => b.onclick = async () => {
    const def = await askShare(shares.find(x => String(x.id) === b.dataset.editShare),
                               b.dataset.shareType, users, groups);
    if (!def) return;
    try {
      await api('/api/shares/update', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                                        body: JSON.stringify(def) });
    } catch (e) { notify('保存失败：' + e); }
    loadTab('shares');
  });
  panel.querySelectorAll('[data-del-share]').forEach(b => b.onclick = async () => {
    const def = shares.find(x => String(x.id) === b.dataset.delShare);
    if (!def) return;
    if (!(await modalConfirm('删除共享定义 ' + def.name + '（' + def.protocol + '）？（不会删除目录内容）',
                             { danger: true, okText: '删除' }))) return;
    try {
      await api('/api/shares?id=' + encodeURIComponent(b.dataset.delShare), { method: 'DELETE' });
    } catch (e) { notify('删除失败：' + e); }
    loadTab('shares');
  });
}

const SETTINGS_SPECS = {
  notify: {
    title: '通知与告警',
    fields: [
      { key: 'silenceSec', section: 'notify', label: '同一通知静默期（秒，0=不静默）', type: 'number', def: 3600 },
      { key: 'historyRetentionDays', section: 'notify', label: '通知历史保留（天，0=永久）', type: 'number', def: 30 },
      { key: 'diskFreePercent', section: 'notify', label: '磁盘可用空间告警阈值（%，0=不检查）', type: 'number', def: 10 },
      { key: 'smartFail', section: 'notify', label: 'SMART FAILED 时告警', type: 'checkbox', def: true },
      { key: 'smartWarn', section: 'notify', label: 'SMART 温度/重映射阈值告警', type: 'checkbox', def: true },
      { key: 'backupFail', section: 'notify', label: '备份失败时告警', type: 'checkbox', def: true },
    ],
  },
  storage: {
    title: '存储与磁盘',
    fields: [
      { key: 'pollInterval', section: 'storage', label: '容量采集周期（秒）', type: 'number', def: 30 },
      { key: 'smartInterval', section: 'storage', label: 'SMART 采样周期（秒，0=关闭）', type: 'number', def: 0 },
    ],
  },
  download: {
    title: 'BT 下载（保存后立即热应用）',
    hint: '监听端口变化仍需重启，见下方「监听端口」小节',
    fields: [
      { key: 'dlEnable', section: 'download', label: '启用离线下载', type: 'checkbox', def: false },
      { key: 'dlMaxActive', section: 'download', label: '全局并发任务数（0=不限）', type: 'number', def: 3 },
      { key: 'dlMaxActivePerUser', section: 'download', label: '每用户并发任务数（0=不限）', type: 'number', def: 1 },
      { key: 'dlDownloadLimitKbps', section: 'download', label: '全局下载限速（KB/s，0=不限）', type: 'number', def: 0 },
      { key: 'dlUploadLimitKbps', section: 'download', label: '全局上传限速（KB/s，0=不限）', type: 'number', def: 0 },
      { key: 'dlAltSpeedEnabled', section: 'download', label: '启用备用限速', type: 'checkbox', def: false },
      { key: 'dlAltDownloadLimitKbps', section: 'download', label: '备用下载限速（KB/s，0=不限）', type: 'number', def: 0 },
      { key: 'dlAltUploadLimitKbps', section: 'download', label: '备用上传限速（KB/s，0=不限）', type: 'number', def: 0 },
      { key: 'dlDht', section: 'download', label: 'DHT（无 tracker 也能找 peer）', type: 'checkbox', def: true },
      { key: 'dlPex', section: 'download', label: 'PEX（与连接的 peer 互换节点）', type: 'checkbox', def: true },
      { key: 'dlLsd', section: 'download', label: 'LSD（局域网发现）', type: 'checkbox', def: true },
      { key: 'dlUpnp', section: 'download', label: 'UPnP 端口映射', type: 'checkbox', def: true },
      { key: 'dlNatpmp', section: 'download', label: 'NAT-PMP 端口映射', type: 'checkbox', def: true },
      { key: 'dlEncryption', section: 'download', label: '加密策略', type: 'select',
        options: [['preferred', '优先加密'], ['forced', '强制加密'], ['disabled', '禁用加密']] },
      { key: 'dlSeedAfterComplete', section: 'download', label: '完成后继续做种', type: 'checkbox', def: false },
      { key: 'dlSeedRatioLimit', section: 'download', label: '做种分享率上限（0=不按分享率）', type: 'text', def: '1.00' },
      { key: 'dlSeedTimeLimitMin', section: 'download', label: '做种时间上限（分钟，0=不按时间）', type: 'number', def: 60 },
      { key: 'dlDefaultSequential', section: 'download', label: '新任务默认顺序下载', type: 'checkbox', def: false },
      { key: 'dlNotify', section: 'download', label: '完成/失败时发送通知', type: 'checkbox', def: true },
      { key: 'dlAutoIndexMedia', section: 'download', label: '落点在媒体库根时自动入库/刮削', type: 'checkbox', def: true },
    ],
  },
  security: {
    title: '用户与安全',
    fields: [
      { key: 'sessionTtl', section: 'web', label: '登录会话有效期（秒）', type: 'number', def: 86400 },
      { key: 'auditRetentionDays', section: 'auth', label: '审计记录保留（天，0=永久）', type: 'number', def: 90 },
    ],
  },
  video: {
    title: '元数据刮削',
    fields: [
      { key: 'provider', section: 'metadata', label: '元数据提供方', type: 'select', def: 'off',
        options: [['off', '关闭'], ['tmdb', 'TMDB'], ['bangumi', 'Bangumi']] },
      { key: 'tmdbAccessToken', section: 'metadata', label: 'TMDB 访问令牌（Bearer Token）', type: 'password', def: '' },
      { key: 'tmdbApiKey', section: 'metadata', label: 'TMDB API Key（与令牌二选一）', type: 'password', def: '' },
      { key: 'tmdbLanguage', section: 'metadata', label: '刮削语言', type: 'text', def: 'zh-CN' },
      { key: 'autoScrape', section: 'metadata', label: '扫描到新片目后自动刮削', type: 'checkbox', def: true },
    ],
  },
  memory: {
    title: '内存占用',
    hint: '面向受限设备（路由器/小内存 NAS）。策略：任务（媒体扫描/备份/下载）进行中允许内存增长，'
      + '任务结束静默 trimQuietSec 秒后把空闲内存归还系统，空闲期保持很小占用，不影响任务性能。'
      + 'arena 上限 0=自动（推荐，按 CPU 核数）。Core 各项保存后需重启 linas-web 进程生效；'
      + '静态流式阈值重启 Web 监听即可。arena 限制仅对 Linux/glibc 有效，Windows 等平台自动忽略。',
    fields: [
      { key: 'mallocArenaMax', section: 'core', label: 'malloc arena 数上限（0=自动；低配设备可 1~2）', type: 'number', def: 0 },
      { key: 'trimIntervalSec', section: 'core', label: '内存归还检查周期（秒，0=关闭归还）', type: 'number', def: 15 },
      { key: 'trimQuietSec', section: 'core', label: '静默阈值（秒：任务结束后等待多久才归还内存）', type: 'number', def: 30 },
      { key: 'threadPoolSize', section: 'core', label: '工作线程池大小（1~64；越小内存越省）', type: 'number', def: 8 },
      { key: 'staticStreamMinBytes', section: 'web', label: '静态文件流式阈值（字节，0=全部流式；大文件不整读进内存）', type: 'number', def: 1048576 },
    ],
  },
};

function settingsFieldValue(settings, field) {
  const section = settings && settings[field.section] ? settings[field.section] : {};
  return section[field.key] === undefined ? field.def : section[field.key];
}

function settingsFieldHtml(field, settings) {
  const id = 'settings_' + field.key;
  const value = settingsFieldValue(settings, field);
  if (field.type === 'checkbox') {
    return `<label class="share-check"><input id="${id}" type="checkbox"${value ? ' checked' : ''}> ` +
      esc(field.label) + '</label>';
  }
  if (field.type === 'select') {
    const opts = (field.options || []).map(([v, text]) =>
      `<option value="${esc(v)}"${String(value) === v ? ' selected' : ''}>${esc(text)}</option>`).join('');
    return `<select id="${id}">${opts}</select>`;
  }
  return `<input id="${id}" type="${field.type || 'text'}" value="${esc(value === null || value === undefined ? '' : String(value))}"` +
    (field.type === 'password' ? ' autocomplete="off"' : '') + '>';
}

/**
 * 简单键值设置（通知/磁盘/存储/用户与安全/备份）：每个模块一节，
 * 值由设置页底部的「保存设置」统一提交。
 */
function renderSpecSection(box, kind, ctx) {
  const spec = SETTINGS_SPECS[kind];
  if (!spec) { box.innerHTML = ''; return; }
  let rows = '';
  for (const field of spec.fields)
    rows += `<tr><td>${esc(field.label)}</td><td>${settingsFieldHtml(field, ctx.settings)}</td></tr>`;
  box.innerHTML = `<h3>${esc(spec.title)}</h3><table><tbody>${rows}</tbody></table>` +
    (spec.hint ? `<p class="muted">${esc(spec.hint)}</p>` : '');
  if (!ctx) return;
  ctx.collectors.push(() => {
    const values = {};
    for (const field of spec.fields) {
      const el = box.querySelector('[id="settings_' + field.key + '"]');
      if (!el) continue;
      const initial = settingsFieldValue(ctx.settings, field);
      if (field.type === 'checkbox') {
        const v = el.checked ? 1 : 0;
        if ((initial ? 1 : 0) !== v) values[field.key] = v;
      } else if (field.type === 'number') {
        const v = parseInt(el.value, 10) || 0;
        if (Number(initial) !== v) values[field.key] = v;
      } else if (String(el.value) !== String(initial === undefined || initial === null ? '' : initial)) {
        values[field.key] = el.value;
      }
    }
    return Object.keys(values).length ? { settings: values } : {};
  });
}

/**
 * 端口定义：按模块分组。设置页各模块只渲染自己那一组端口，
 * 不再把所有端口堆在一个「网络端口」里。
 */
const PORT_GROUPS = {
  web: {
    title: '监听端口', hint: '修改后需重启 Web 监听',
    items: [
      { key: 'webPort', label: 'Web 服务端口', def: 8080, group: 'web', live: 'web' },
      { key: 'tlsRedirectPort', label: 'HTTPS 跳转端口', def: 0, zero: true, group: 'web', live: 'web' },
    ],
  },
  share: {
    title: '监听端口', hint: '修改后需重启共享服务',
    note: '445/21/137 等 <1024 端口需要系统级 unit 授予 CAP_NET_BIND_SERVICE' +
          '（systemd --user 无法绑定）；若本机 Samba 占用 445，需先停用 smbd/nmbd。',
    items: [
      { key: 'ftpPort', label: 'FTP 端口', def: 2121, group: 'share', live: 'ftp' },
      { key: 'webdavPort', label: 'WebDAV 独立端口（0=仅内嵌 /dav）', def: 0, zero: true, group: 'share', live: 'webdav' },
      { key: 'sftpPort', label: 'SFTP 端口', def: 2022, zero: true, group: 'share', live: 'sftp' },
      { key: 'smbPort', label: 'SMB 端口', def: 445, zero: true, group: 'share', live: 'smb' },
    ],
  },
  discover: {
    title: '发现端口', hint: '修改后需重启共享服务',
    note: '由独立共享服务（linas-share）提供：让 Windows 资源管理器「网络」自动列出本机' +
          '（WSD 设备发现 + NBNS 名称应答）。linas-web 内嵌共享不监听这些端口；' +
          '关闭「启用局域网发现」时三个端口都不会监听（NBNS 标准端口 137 需 root）。',
    custom: 'discover',
    items: [
      { key: 'wsdPort', label: 'WSD 端口（UDP）', def: 3702, zero: true, group: 'share' },
      { key: 'nbnsPort', label: 'NBNS 端口（UDP，需 root）', def: 137, zero: true, group: 'share' },
      { key: 'discoverMetaPort', label: 'WSD 元数据端口', def: 5357, zero: true, group: 'share' },
    ],
  },
  rdesk: {
    title: '端口', hint: '修改后需重启 linas-web',
    note: 'RustDesk 客户端会同时连接多个端口：信令、NAT 测试/在线查询、中继、WS 信令/中继。' +
          '后三个（NAT 测试、WS 信令、WS 中继）由前两个自动派生，不能单独设置；' +
          '网页端也可只经 Web 服务端口的 /ws/id、/ws/relay 访问。',
    items: [
      { key: 'rdeskPort', label: '信令端口（UDP + TCP）', def: 21116, group: 'app' },
      { key: 'rdeskRelayPort', label: '中继端口（TCP）', def: 21117, group: 'app' },
      { key: 'rdeskApiPort', label: '客户端 API 端口', def: 21114, zero: true, group: 'app' },
      { derived: true, id: 'portDerivedNat', label: 'NAT 测试 / 在线查询端口',
        formula: '信令 − 1', from: 'rdeskPort', def: 21116, offset: -1 },
      { derived: true, id: 'portDerivedWs', label: 'WS 信令端口',
        formula: '信令 + 2', from: 'rdeskPort', def: 21116, offset: 2 },
      { derived: true, id: 'portDerivedWsRelay', label: 'WS 中继端口',
        formula: '中继 + 2', from: 'rdeskRelayPort', def: 21117, offset: 2 },
    ],
  },
  bt: {
    title: '监听端口', hint: '修改后需重启 linas-web',
    items: [
      { key: 'btPort', label: 'BT 监听起始端口', def: 6881, zero: true, group: 'app' },
      { key: 'btPortMax', label: 'BT 监听端口上限', def: 6891, zero: true, group: 'app' },
    ],
  },
  db: {
    title: '连接端口', hint: '修改后需重启 linas-web',
    note: '仅在数据库后端为 MySQL/MariaDB 时生效；SQLite 忽略此项。',
    items: [
    ],
  },
  mail: {
    title: '邮件服务器', hint: '修改后需重启 linas-web',
    items: [
      { key: 'smtpPort', label: 'SMTP 端口（0=不发送邮件）', def: 0, zero: true, group: 'app' },
    ],
  },
};

/**
 * 渲染某个模块的端口设置（只含 PORT_GROUPS 中指定的一组或几组）。
 * 返回的收集器把改动并入设置页的统一保存；端口变化按所属服务提示重启。
 */
function renderPortSection(box, ctx, ids, heading) {
  const settings = (ctx && ctx.settings) || {};
  const pp = settings.ports || {};
  const live = (settings.restartRequired && settings.restartRequired.shareLive) || {};
  const liveWeb = (settings.restartRequired && settings.restartRequired.web) || {};
  const groups = ids.map(id => Object.assign({ id }, PORT_GROUPS[id])).filter(g => g.items);
  if (!groups.length) { box.innerHTML = ''; return; }
  const items = groups.flatMap(g => g.items);

  const liveHint = (p, val) => {
    if (p.live === 'web') {
      if (liveWeb.port !== undefined && Number(liveWeb.port) !== Number(val))
        return `<span class="muted">（当前生效 ${esc(liveWeb.port)}）</span>`;
      return '';
    }
    if (p.live && live[p.live] !== undefined && Number(live[p.live]) !== Number(val))
      return `<span class="muted">（当前生效 ${esc(live[p.live])}）</span>`;
    return '';
  };
  const row = (p) => {
    const val = pp[p.key] === undefined ? p.def : pp[p.key];
    return `<tr><td>${esc(p.label)}${p.zero ? '<span class="muted">（0 = 禁用）</span>' : ''}</td><td>` +
      `<input id="port_${p.key}" type="number" min="0" max="65535" value="${esc(val)}">` +
      liveHint(p, val) + '</td></tr>';
  };
  const derivedRow = (p) => {
    const base = pp[p.from] === undefined ? p.def : Number(pp[p.from]);
    return `<tr><td>${esc(p.label)}<span class="muted">（自动 = ${esc(p.formula)}）</span></td><td>` +
      `<input id="${p.id}" type="number" value="${base + p.offset}" disabled>` +
      '<span class="muted">随上面修改的端口自动变化，不能单独设置</span></td></tr>';
  };

  let html = '<h3>' + esc(heading || '监听端口') + '</h3>';
  for (const g of groups) {
    const showGroupTitle = groups.length > 1 || (g.title !== '监听端口' && g.title !== heading);
    if (showGroupTitle)
      html += `<h4 class="set-subtitle">${esc(g.title)}` +
        (g.hint ? `<span class="restart-hint">${esc(g.hint)}</span>` : '') + '</h4>';
    else if (g.hint)
      html += `<p class="muted ports-note"><span class="restart-hint">${esc(g.hint)}</span></p>`;
    if (g.note) html += `<p class="muted ports-note">${esc(g.note)}</p>`;
    const extra = g.custom === 'discover'
      ? '<tr><td>启用局域网发现</td><td><label class="share-check">' +
        `<input id="port_discover" type="checkbox"${pp.discover ? ' checked' : ''}> ` +
        '在 Windows「网络」中自动出现本机</label></td></tr>'
      : '';
    html += '<table><tbody>' + extra +
      g.items.map(p => p.derived ? derivedRow(p) : row(p)).join('') + '</tbody></table>';
  }
  box.innerHTML = html;

  // 派生端口：随基端口输入实时刷新（只读，不参与提交）
  const derivedItems = items.filter(p => p.derived);
  const syncDerived = () => {
    for (const d of derivedItems) {
      const baseEl = box.querySelector('#port_' + d.from);
      const outEl = box.querySelector('#' + d.id);
      if (!baseEl || !outEl) continue;
      const base = parseInt(baseEl.value, 10);
      outEl.value = Number.isFinite(base) ? String(base + d.offset) : '';
    }
  };
  items.filter(p => !p.derived).forEach(p => {
    const el = box.querySelector('#port_' + p.key);
    if (el) el.oninput = syncDerived;
  });
  syncDerived();

  if (!ctx) return;
  const collect = () => {
    const values = {};
    const changedGroups = new Set();
    for (const p of items) {
      if (p.derived) continue;
      const el = box.querySelector('#port_' + p.key);
      if (!el) continue;
      const v = parseInt(el.value, 10);
      if (!Number.isFinite(v) || v < (p.zero ? 0 : 1) || v > 65535)
        throw new Error(p.label + (p.zero ? ' 需为 0-65535' : ' 需为 1-65535'));
      const init = Number(pp[p.key] === undefined ? p.def : pp[p.key]);
      if (v !== init) { values[p.key] = v; changedGroups.add(p.group); }
    }
    const disc = box.querySelector('#port_discover');
    if (disc) {
      const cur = disc.checked ? 1 : 0, init = pp.discover ? 1 : 0;
      if (cur !== init) { values.discover = cur; changedGroups.add('share'); }
    }
    const eff = (key, def) => values[key] !== undefined ? values[key]
      : Number(pp[key] === undefined ? def : pp[key]);
    // 远程桌面固定占用 6 个监听端口（信令±1/2、中继+2、API），派生值不能与其它端口冲突
    if (ids.includes('rdesk') && (values.rdeskPort !== undefined
        || values.rdeskRelayPort !== undefined || values.rdeskApiPort !== undefined)) {
      const rp = eff('rdeskPort', 21116), rrp = eff('rdeskRelayPort', 21117);
      const rap = eff('rdeskApiPort', 21114);
      if (rp < 2 || rp > 65533)
        throw new Error('远程桌面信令端口需为 2-65533（自动占用 信令−1 与 信令+2）');
      if (rrp < 1 || rrp > 65533)
        throw new Error('远程桌面中继端口需为 1-65533（自动占用 中继+2）');
      const listeners = [rap, rp, rp - 1, rrp, rp + 2, rrp + 2].filter(v => v > 0);
      if (new Set(listeners).size !== listeners.length)
        throw new Error('远程桌面各监听端口不能重复（含自动派生的 信令−1/+2、中继+2）');
    }
    if (ids.includes('bt') && (values.btPort !== undefined || values.btPortMax !== undefined)) {
      const bt = eff('btPort', 6881), btMax = eff('btPortMax', 6891);
      if (bt > 0 && btMax > 0 && btMax < bt)
        throw new Error('BT 端口上限不能小于起始端口');
    }
    return Object.keys(values).length
      ? { settings: values, restart: [...changedGroups] } : {};
  };
  ctx.collectors.push(collect);
}

/** 服务操作：重启共享 / Web 监听 / linas-web（与端口分散在各模块后仍集中在一处） */
function renderServiceActions(box, ctx) {
  box.innerHTML = '<h3>服务操作</h3>' +
    '<p class="muted">修改端口或需要重新加载服务时在此重启；保存设置本身不会重启服务。' +
    '重启会短暂中断对应服务，进行中的连接/传输会断开。</p>' +
    '<div class="ports-actions">' +
    '<button id="settingsRestartShare" type="button">重启共享服务</button> ' +
    '<button id="settingsRestartWeb" type="button">重启 Web 监听</button> ' +
    '<button id="settingsRestartApp" type="button" class="danger">重启 linas-web</button>' +
    '</div>';
  const restart = async (target, label) => {
    if (!(await modalConfirm(`重启${label}？正在进行中的连接/传输会中断。`,
                             { danger: true, okText: '重启' }))) return;
    try {
      await api('/api/settings/restart', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ target }) });
      if (target === 'share' && ctx && ctx.reload) {
        ctx.reload();
      } else {
        setTimeout(() => location.reload(), target === 'app' ? 3000 : 1500);
      }
    } catch (e) { notify('重启失败：' + e); }
  };
  box.querySelector('#settingsRestartShare').onclick = () => restart('share', '共享服务');
  box.querySelector('#settingsRestartWeb').onclick = () => restart('web', ' Web 监听');
  box.querySelector('#settingsRestartApp').onclick = () => restart('app', ' linas-web');
}

/**
 * 远程桌面服务设置（设置页内嵌；远程桌面页的按钮经弹窗包装调用）。
 * 传 ctx 时由设置页统一保存（仅在端口/Key 变化时才提交并重启）。
 */
async function renderRdeskSection(box, ctx, data) {
  if (!isAdmin()) { box.innerHTML = ''; return; }
  let cfg = {};
  try { cfg = await (await api('/api/rdesk/config')).json(); } catch (e) { cfg = {}; }
  if (!data || !data.key) {
    try { const pd = await (await api('/api/rdesk/peers')).json(); data = { key: pd.key || '' }; }
    catch (e) { data = { key: (cfg.key || '') }; }
  }
  box.innerHTML =
    '<h3>远程桌面服务设置</h3>' +
    '<table><tbody>' +
    '<tr><td>Key</td><td><code style="word-break:break-all" id="rdeskCfgKey">' +
      esc(data.key || cfg.key || '-') + '</code> ' +
      '<button id="rdeskCfgCopyKey" type="button">复制</button> ' +
      '<button id="rdeskCfgRegenKey" type="button" class="danger">重新生成（重置所有客户端）</button>' +
      '<span class="restart-hint">重新生成后需重启 linas-web</span></td></tr>' +
    '</tbody></table>' +
    '<p class="muted">信令 / 中继 / API 端口在下方「端口」中管理（已归入本模块）；' +
      '修改端口后需重启 linas-web。</p>';
  box.querySelector('#rdeskCfgCopyKey').onclick = () => {
    try { navigator.clipboard.writeText(cfg.key || ''); notify('Key 已复制'); } catch (e) {}
  };
  box.querySelector('#rdeskCfgRegenKey').onclick = async () => {
    if (!(await modalConfirm('重新生成 Key 后，所有已配置的 RustDesk 客户端都要重新填 Key，确认继续？'))) return;
    try {
      const r = await (await api('/api/rdesk/regen-key', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ restart: 1 }) })).json();
      box.querySelector('#rdeskCfgKey').textContent = r.key || '';
      notify('新 Key 已生成，约 2 秒后服务自动重启');
      setTimeout(() => location.reload(), 2500);
    } catch (e) { alert('重生成失败：' + e.message); }
  };
}

/** 远程桌面页的「服务设置」仍以弹窗打开（内容与设置页一致） */
async function openRdeskServiceDialog(data) {
  const dlg = document.createElement('div');
  dlg.id = 'rdeskCfgDialog';
  dlg.className = 'modal';
  dlg.style.display = 'flex';
  dlg.innerHTML = '<div class="modal-box settings-dialog"><div id="rdeskCfgBox"></div>' +
    '<div class="modal-actions"><button id="rdeskCfgCloseBtn" type="button">关闭</button></div></div>';
  document.body.appendChild(dlg);
  dlg.onclick = (e) => { if (e.target === dlg) dlg.remove(); };
  dlg.querySelector('#rdeskCfgCloseBtn').onclick = () => dlg.remove();
  await renderRdeskSection(dlg.querySelector('#rdeskCfgBox'), null, data);
}

/**
 * 设置页（仅管理员）：左侧模块导航 + 右侧按模块分节的配置。
 * 每节只包含本模块的设置（端口也归到各自模块），底部「保存设置」常驻、
 * 一次提交全部修改。
 */
const SETTINGS_NAV = [
  ['setAppearance', '外观与主题'],
  ['setNotify', '通知与告警'],
  ['setWeb', 'Web 服务'],
  ['setSecurity', '用户与安全'],
  ['setShare', '文件共享'],
  ['setFiles', '文件与网盘'],
  ['setDiscover', '局域网发现'],
  ['setStorage', '存储与磁盘'],
  ['setMemory', '内存占用'],
  ['setMedia', '相册'],
  ['setVideo', '影视库'],
  ['setAudio', '音乐库'],
  ['setRdesk', '远程桌面'],
  ['setBt', '下载（BT）'],
  ['setDb', '数据库'],
  ['setActions', '服务操作'],
];

/** 设置页「外观与主题」：只影响当前浏览器，立即生效，不参与服务端保存 */
function renderAppearanceSection(box) {
  const cur = themeById(currentTheme());
  box.innerHTML = '<h3>外观与主题</h3>' +
    '<p class="muted">主题只影响当前浏览器；强调色用于按钮、链接和选中态。</p>' +
    '<div class="appearance-current">' +
      '<span class="appearance-dot"></span>' +
      '<span>当前：<b>' + esc(cur.name) + '</b>（' + (cur.mode === 'dark' ? '深色' : '浅色') + '）</span>' +
      '<button type="button" class="primary" data-theme-open>更改主题与配色</button>' +
    '</div>';
  const btn = box.querySelector('[data-theme-open]');
  if (btn) btn.onclick = openThemeDialog;
}

async function renderSettings(panel) {
  let settings = {};
  try { settings = await (await api('/api/settings')).json(); }
  catch (e) { panel.innerHTML = '<p class="error">读取设置失败：' + esc(String(e)) + '</p>'; return; }
  const ctx = { settings: settings, collectors: [], afterSave: [] };
  const navHtml = SETTINGS_NAV.map(([id, label], i) =>
    `<a href="#${id}" data-target="${id}"${i === 0 ? ' class="active"' : ''}>${esc(label)}</a>`).join('');
  panel.innerHTML =
    '<div class="settings-layout">' +
      '<nav class="settings-nav" aria-label="设置导航">' +
        '<div class="settings-nav-title">设置</div>' + navHtml +
      '</nav>' +
      '<div class="settings-main">' +
        '<div class="settings-page">' +
          SETTINGS_NAV.map(([id]) => `<section class="set-section" id="${id}"></section>`).join('') +
        '</div>' +
        '<div class="set-savebar">' +
          '<button id="setSaveAll" type="button" class="primary">保存设置</button>' +
          '<span id="setSaveState" class="save-state">修改后点此保存</span>' +
        '</div>' +
      '</div>' +
    '</div>';

  const box = (id) => panel.querySelector('#' + id);
  // 每个模块可包含多个渲染块：给每块分配一个子容器，避免互相覆盖
  const part = (id) => {
    const d = document.createElement('div');
    d.className = 'set-block';
    box(id).appendChild(d);
    return d;
  };

  renderAppearanceSection(part('setAppearance'));
  renderSpecSection(part('setNotify'), 'notify', ctx);
  renderPortSection(part('setNotify'), ctx, ['mail'], '邮件服务器');
  renderPortSection(part('setWeb'), ctx, ['web'], 'Web 服务');
  renderSpecSection(part('setSecurity'), 'security', ctx);
  renderPortSection(part('setShare'), ctx, ['share'], '文件共享');
  renderPortSection(part('setDiscover'), ctx, ['discover'], '局域网发现');
  renderSpecSection(part('setStorage'), 'storage', ctx);
  renderSpecSection(part('setMemory'), 'memory', ctx);
  // 影视模块的「元数据刮削」由 renderRootsSection 一并渲染（含库路径与授权），此处不再重复
  renderSpecSection(part('setBt'), 'download', ctx);
  renderPortSection(part('setBt'), ctx, ['bt'], 'BT 下载 · 监听端口（需重启）');
  renderPortSection(part('setDb'), ctx, ['db'], '数据库');
  renderServiceActions(part('setActions'), ctx);
  panel.querySelector('#setSaveAll').onclick = () => saveSettingsPage(ctx);

  // 服务重启后刷新设置页（保留导航位置）
  ctx.reload = () => renderSettings(panel);

  // 左侧导航：点击平滑定位 + 滚动时高亮当前模块
  const links = [...panel.querySelectorAll('.settings-nav a')];
  const setActive = (id) => links.forEach(a => a.classList.toggle('active', a.dataset.target === id));
  links.forEach(a => {
    a.onclick = (ev) => {
      ev.preventDefault();
      const el = panel.querySelector('#' + a.dataset.target);
      if (el) el.scrollIntoView({ behavior: 'smooth', block: 'start' });
      setActive(a.dataset.target);
    };
  });
  if (panel._settingsObserver) panel._settingsObserver.disconnect();
  if ('IntersectionObserver' in window) {
    const io = new IntersectionObserver((entries) => {
      const vis = entries.filter(e => e.isIntersecting)
        .sort((a, b) => a.boundingClientRect.top - b.boundingClientRect.top)[0];
      if (vis) setActive(vis.target.id);
    }, { rootMargin: '-10% 0px -75% 0px', threshold: 0 });
    panel.querySelectorAll('.set-section').forEach(sec => io.observe(sec));
    panel._settingsObserver = io;
  }

  await Promise.all([
    renderFilesSettingsSection(part('setFiles'), ctx),
    renderMediaSettingsSection(part('setMedia'), ctx),
    renderRootsSection(part('setVideo'), 'video', ctx),
    renderRootsSection(part('setAudio'), 'audio', ctx),
  ]);
  // 远程桌面：Key 在上、端口在下
  await renderRdeskSection(part('setRdesk'), ctx);
  renderPortSection(part('setRdesk'), ctx, ['rdesk'], '端口');
}

/** 设置页统一保存：普通设置 → 库路径（含重新扫描）→ 远控端口（需重启） */
async function saveSettingsPage(ctx) {
  const btn = document.getElementById('setSaveAll');
  const stateEl = document.getElementById('setSaveState');
  const setState = (text, cls) => {
    if (!stateEl) return;
    stateEl.textContent = text;
    stateEl.className = 'save-state' + (cls ? ' ' + cls : '');
  };
  const payload = {};
  let roots = null;
  let rdesk = null;
  const restartGroups = new Set();
  try {
    for (const collect of ctx.collectors) {
      const out = collect();
      if (!out) continue;
      if (out.settings) Object.assign(payload, out.settings);
      if (out.roots) roots = out.roots;
      if (out.rdesk) rdesk = out.rdesk;
      if (out.restart) out.restart.forEach(g => restartGroups.add(g));
    }
  } catch (e) {
    setState('保存失败：' + (e && e.message ? e.message : e), 'error');
    return;
  }
  if (btn) btn.disabled = true;
  setState('保存中…');
  const applied = [];
  try {
    if (Object.keys(payload).length) {
      const r = await (await api('/api/settings', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload) })).json();
      applied.push(...(r.applied || []));
      if (payload.scanDir !== undefined) {
        try { await api('/api/media/scan', { method: 'POST' }); } catch (e) { /* 可能已在扫描 */ }
      }
    }
    if (roots) {
      await api('/api/videos/roots', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(roots) });
      applied.push('影视/音乐库路径');
      try { await api('/api/videos/rescan', { method: 'POST' }); } catch (e) { /* 可能已在扫描 */ }
    }
    if (rdesk) {
      await api('/api/rdesk/config', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(Object.assign({ restart: 1 }, rdesk)) });
      setState('已保存，服务约 2 秒后自动重启…', 'ok');
      notify('设置已保存，服务约 2 秒后自动重启');
      setTimeout(() => location.reload(), 2500);
      return;
    }
    // 端口类设置：保存后按需重启对应服务（app 会由 systemd 拉起）
    const wantApp = restartGroups.has('app');
    const wantWeb = restartGroups.has('web');
    const restartService = async (target) => {
      try {
        await api('/api/settings/restart', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ target }) });
      } catch (e) { /* 重启时连接会断开，忽略 */ }
    };
    if(wantApp || wantWeb) {
      if(restartGroups.has('share'))
        await restartService('share');
      if(wantApp) {
        setState('已保存，linas-web 正在重启（约 3 秒后恢复）…', 'ok');
        notify('设置已保存，linas-web 正在重启');
        await restartService('app');
        setTimeout(() => location.reload(), 3500);
      } else {
        setState('已保存，Web 监听正在重启…', 'ok');
        notify('设置已保存，Web 监听正在重启');
        await restartService('web');
        setTimeout(() => location.reload(), 2500);
      }
      return;
    }
    if(restartGroups.has('share')) {
      await restartService('share');
      applied.push('共享服务已重启');
    }
    // 刷新基线，使「再次保存」能正确判断无改动
    try { ctx.settings = await (await api('/api/settings')).json(); } catch (e) { /* 忽略 */ }
    (ctx.afterSave || []).forEach(fn => { try { fn(); } catch (e) { /* 忽略 */ } });
    setState('已保存：' + (applied.join('、') || '无变化'), 'ok');
    notify('设置已保存' + (applied.length ? '：' + applied.join('、') : ''));
  } catch (e) {
    setState('保存失败：' + (e && e.message ? e.message : e), 'error');
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function renderSystem(panel) {
  const sys = await (await api('/api/system')).json();
  let logs = { lines: [] };
  try {
    logs = await (await api('/api/logs?lines=200')).json();   // 日志文件缺失时服务端返回错误
  } catch (e) {
    logs = { lines: ['（日志不可用：' + e + '）'] };
  }
  const cfg = sys.config || {};
  const rt = sys.runtime || {};
  const sh = cfg.share || {};
  const md = cfg.media || {};
  let health = { status: '-', issues: [] };
  try { health = await (await api('/api/health')).json(); } catch (e) { /* 忽略 */ }
  let db = null;
  try { db = await (await api('/api/system/db')).json(); } catch (e) { /* 忽略 */ }
  const badge = health.status === 'ok' ? '正常'
    : (health.status === 'degraded' ? `<span class="error">降级</span>` : health.status);
  let html = '<div class="toolbar">' +
    '<button id="reloadLogs">刷新日志</button> ' +
    '<button id="sysExport">导出系统状态</button> ' +
    '<button id="sysImport">恢复系统状态</button></div>';
  html += '<h3>运行状态</h3><table><tbody>' +
    `<tr><td>健康状态</td><td>${badge}` +
    ((health.issues && health.issues.length) ? `（${esc(health.issues.join('；'))}）` : '') +
    ((health.warnings && health.warnings.length) ? `（警告：${esc(health.warnings.join('；'))}）` : '') + '</td></tr>' +
    `<tr><td>程序</td><td>${esc(sys.app)} v${esc(sys.version)}</td></tr>` +
    `<tr><td>运行时长</td><td>${Math.floor(sys.uptime / 60)} 分 ${sys.uptime % 60} 秒</td></tr>` +
    `<tr><td>监听</td><td>${esc(sys.host)}:${sys.port}（鉴权：${sys.authRequired ? '开' : '关'}）</td></tr>` +
    `<tr><td>本进程模块</td><td>${esc((sys.modules || []).join(', '))}</td></tr>` +
    `<tr><td>数据库</td><td>${esc(cfg.database)}</td></tr>` +
    `<tr><td>日志文件</td><td>${esc(cfg.logFile || '(未配置)')}</td></tr>` +
    `<tr><td>媒体库</td><td>扫描目录 ${esc(md.scanDir)}，周期 ${md.scanInterval}s，缩略图 ${md.thumbSize}px，` +
      `已索引 ${rt.media}</td></tr>` +
    `<tr><td>存储</td><td>磁盘 ${(rt.disks || []).length} 个</td></tr>` +
    `<tr><td>共享服务端口</td><td>FTP ${sh.ftpPort} · WebDAV ${sh.webdavPort} · SFTP ${sh.sftpPort} · SMB ${sh.smbPort}` +
      `（加密 ${sh.smbEncrypt ? '要求' : '可选'}，oplock ${sh.smbOplocks ? '开' : '关'}）</td></tr>` +
    `<tr><td>局域网发现</td><td>${sh.discover ? `开（WSD ${sh.wsdPort} / NBNS ${sh.nbnsPort}）` : '关'}</td></tr>` +
    '</tbody></table>';
  // 数据库维护：概要来自缓存；「检查完整性」同时刷新 quick_check 与缩略图统计
  if (db) {
    const qc = db.quickCheck || 'pending';
    const qcText = qc === 'ok' ? '通过' : qc === 'pending' ? '等待首次检查'
      : qc === 'n/a' ? '不适用（MySQL）' : `<span class="error">${esc(qc)}</span>`;
    const thumbText = (db.missingThumbs === undefined || db.missingThumbs < 0) ? '未检查'
      : `${db.missingThumbs} 个缺失 / 共 ${db.thumbsChecked || 0} 个`;
    html += '<h3>数据库维护</h3><table><tbody>' +
      `<tr><td>后端</td><td>${esc(db.backend || '-')}` +
        (db.path ? ` · <code>${esc(db.path)}</code>` : '') + '</td></tr>' +
      `<tr><td>文件大小</td><td>${humanSize(db.fileBytes || 0)}` +
        (db.walBytes ? `（WAL ${humanSize(db.walBytes)}）` : '') +
        (db.shmBytes ? `（SHM ${humanSize(db.shmBytes)}）` : '') + '</td></tr>' +
      `<tr><td>页 / 空闲页</td><td>${db.pageCount || 0} / ${db.freelist || 0}` +
        (db.pageSize ? `（每页 ${db.pageSize} B）` : '') + '</td></tr>' +
      `<tr><td>journal</td><td>${esc(db.journalMode || '-')}</td></tr>` +
      `<tr><td>完整性检查</td><td>${qcText}` +
        (db.quickCheckAt ? `（${fmtTime(db.quickCheckAt)}）` : '') + '</td></tr>' +
      `<tr><td>缩略图</td><td>${thumbText}` +
        (db.thumbsCheckedAt ? `（${fmtTime(db.thumbsCheckedAt)}）` : '') + '</td></tr>' +
      '<tr><td>维护</td><td><button id="dbCheck">检查完整性</button> ' +
      '<button id="dbOptimize">优化统计</button> ' +
      '<button id="dbVacuum">VACUUM 压缩</button> ' +
      '<span class="muted">VACUUM 会短暂独占数据库，建议低峰执行（仅 SQLite）。</span></td></tr>' +
      '</tbody></table>';
  }
  // 容量/索引趋势（服务端按周期采样并落库）
  let trend = null;
  try { trend = await (await api('/api/metrics/history?hours=24&points=72')).json(); } catch (e) { trend = null; }
  const series = (trend && trend.series) || [];
  html += '<h3>容量/索引趋势（近 24 小时，采样间隔 ' + ((trend && trend.interval) || 0) + ' 秒）</h3>';
  html += '<div class="trends">' +
    '<div><div class="muted">媒体条目数</div>' +
    svgTrend(series.map(p => ({ ts: p.ts, value: p.mediaFiles })), { fmt: (v) => Math.round(v) }) + '</div>' +
    '<div><div class="muted">媒体容量</div>' +
    svgTrend(series.map(p => ({ ts: p.ts, value: p.mediaBytes })), { color: '#10b981', fmt: humanSize }) + '</div>' +
    '<div><div class="muted">磁盘使用率</div>' +
    svgTrend(series.map(p => ({ ts: p.ts, value: p.diskTotal ? p.diskUsed / p.diskTotal * 100 : 0 })),
             { color: '#f59e0b', fmt: (v) => v.toFixed(0) + '%' }) + '</div>' +
    '</div>';

  // 通知历史（长期存储）：事后追查「告警了什么、有没有送达」
  let notifyHistory = [];
  try {
    notifyHistory = await (await api('/api/notify/history?limit=50')).json();
  } catch (e) { notifyHistory = []; }
  if (!Array.isArray(notifyHistory)) notifyHistory = [];
  html += '<h3>通知历史（最近 50 条）</h3>' +
    '<p><button id="reloadNotify">刷新</button> ' +
    '<span class="muted">通知入队即记录，发送完成后回填结果；保留期可在上方「通知设置」中调整。</span></p>';
  if (!notifyHistory.length) {
    html += '<p class="muted">暂无通知记录（备份失败、健康降级等会记在这里）。</p>';
  } else {
    html += '<table><thead><tr><th>时间</th><th>级别</th><th>标题 / 内容</th>' +
      '<th>结果</th><th>说明</th></tr></thead><tbody>';
    for (const n of notifyHistory) {
      html += `<tr><td>${esc(fmtTime(n.ts))}</td><td>${esc(n.level)}</td>` +
        `<td>${esc(n.title)}` +
        (n.body ? `<br><span class="muted">${esc(n.body)}</span>` : '') + '</td>' +
        `<td>${n.ok ? '已送达' : '未送达'}</td><td>${esc(n.error || '')}</td></tr>`;
    }
    html += '</tbody></table>';
  }

  html += '<h3>日志（尾部 200 行）</h3>' +
    `<pre class="logs">${(logs.lines || []).map(l => esc(l)).join('\n')}</pre>`;
  // 磁盘与存储管理（原独立页签并入系统页）
  html += '<h3>磁盘管理</h3><div id="sysDisks"></div>' +
    '<h3>RAID 状态</h3><div id="sysStorage"></div>';
  panel.innerHTML = html;
  renderDisks(panel.querySelector('#sysDisks'), (await api('/api/disks')).json()).catch(() => {});
  renderStorage(panel.querySelector('#sysStorage')).catch(() => {});
  const btn = panel.querySelector('#reloadLogs');
  if (btn) btn.onclick = () => renderSystem(panel);
  const notifyBtn = panel.querySelector('#reloadNotify');
  if (notifyBtn) notifyBtn.onclick = () => renderSystem(panel);
  // 数据库维护按钮：check/optimize/vacuum，完成后重渲染刷新概要
  const dbAction = async (action) => {
    if (action === 'vacuum' && !(await modalConfirm(
        'VACUUM 会重建数据库文件，期间接口可能短暂不可用。继续？', { danger: true, okText: '开始' }))) return;
    const ids = ['dbCheck', 'dbOptimize', 'dbVacuum'];
    const btns = ids.map(id => panel.querySelector('#' + id)).filter(Boolean);
    const labels = btns.map(b => b.textContent);
    btns.forEach(b => { b.disabled = true; b.textContent = '维护中…'; });
    try {
      const out = await (await api('/api/system/db/maintain', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ action }) })).json();
      if (action === 'check') {
        notify(out.quickCheck === 'ok' && (out.missingThumbs || 0) <= 0
          ? '完整性检查通过'
          : `检查完成：${out.quickCheck}${(out.missingThumbs || 0) > 0 ? `，缩略图缺失 ${out.missingThumbs}` : ''}`);
      } else {
        notify(action === 'vacuum' ? 'VACUUM 完成' : '数据库优化完成');
      }
    } catch (e) {
      notify('数据库维护失败：' + e);
    }
    btns.forEach((b, i) => { b.disabled = false; b.textContent = labels[i]; });
    renderSystem(panel);
  };
  [['dbCheck', 'check'], ['dbOptimize', 'optimize'], ['dbVacuum', 'vacuum']].forEach(([id, action]) => {
    const b = panel.querySelector('#' + id);
    if (b) b.onclick = () => dbAction(action);
  });
  const sysExport = panel.querySelector('#sysExport');
  if (sysExport) sysExport.onclick = async () => {
    const target = await modalPrompt('导出到哪个目录？（会生成 linas-system-<时间戳>/ 子目录）',
      '/mnt/backup/system');
    if (!target) return;
    try {
      const r = await api('/api/backup/system/export', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ target }) });
      const d = await r.json();
      notify('已导出到：\n' + (d.dir || target));
    } catch (e) { notify('导出失败：' + e); }
  };
  const sysImport = panel.querySelector('#sysImport');
  if (sysImport) sysImport.onclick = async () => {
    const dir = await modalPrompt('从哪个导出目录恢复？（将在下次启动 linas 时生效）');
    if (!dir) return;
    if (!(await modalConfirm('恢复会覆盖当前的数据库与配置（下次启动生效），继续？', { danger: true, okText: '恢复' }))) return;
    try {
      await api('/api/backup/system/import', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ dir }) });
      notify('已就绪：重启 linas 后生效。');
    } catch (e) { notify('恢复失败：' + e); }
  };

}

let auditChartDays = 14;                   // 审计图表统计范围（天，7/14/30/90）
let backupPollTimer = null;                // 备份运行进度轮询

async function renderAudit(panel) {
  let rows = [];
  try { rows = await (await api('/api/audit?limit=200')).json(); } catch (e) { rows = []; }
  let stats = null;
  try {
    stats = await (await api('/api/audit/stats?days=' + auditChartDays)).json();
  } catch (e) { stats = null; }
  let html = '<div class="toolbar"><button id="reloadAudit">刷新</button> ' +
    '<button id="exportAudit">导出 CSV</button> ' +
    '<label class="muted">统计范围：<select id="auditDays">' +
      [7, 14, 30, 90].map(d =>
        `<option value="${d}"${d === auditChartDays ? ' selected' : ''}>${d} 天</option>`).join('') +
    '</select></label> ' +
    '<span class="muted">最近 200 条：登录（成功/失败/锁定）与管理操作（共享/备份/存储/用户）。' +
    '他人私有数据（外站/网盘/私有相册/下载）只显示动作与时间，对象与细节仅本人可见。</span></div>';
  if (stats && Array.isArray(stats.daily) && stats.daily.length) {
    const points = stats.daily.map(d => ({
      label: String(d.date || '').slice(5),
      total: d.total || 0, ok: d.ok || 0, fail: d.fail || 0,
    }));
    const topText = (items) => (items || []).slice(0, 5)
      .map(x => `${esc(String(x.name || '-'))} ${x.count}`).join('、');
    const actions = topText(stats.actions);
    const users = topText(stats.users);
    html += '<h3>操作趋势（最近 ' + (stats.days || auditChartDays) + ' 天）</h3>' +
      '<div class="chart">' + svgBars(points, { height: 140 }) + '</div>' +
      '<p class="muted">共 ' + (stats.total || 0) + ' 次（成功 ' + (stats.ok || 0) +
      ' / 失败 ' + (stats.fail || 0) + '）' +
      (actions ? '；高频动作：' + actions : '') +
      (users ? '；高频用户：' + users : '') + '</p>';
  }
  if (!rows.length) {
    panel.innerHTML = html + '<p>暂无审计记录</p>';
    bindAudit(panel);
    return;
  }
  html += '<table><thead><tr><th>时间</th><th>用户</th><th>来源</th><th>动作</th>' +
    '<th>对象</th><th>结果</th><th>详情</th></tr></thead><tbody>';
  for (const r of rows) {
    html += `<tr><td>${fmtTime(r.ts)}</td><td>${esc(r.user || '-')}</td><td>${esc(r.ip || '-')}</td>` +
      `<td>${esc(r.action)}</td><td>${esc(r.target || '-')}</td>` +
      `<td>${r.ok ? '成功' : '<span class="error">失败</span>'}</td>` +
      `<td>${esc(r.detail || '')}</td></tr>`;
  }
  panel.innerHTML = html + '</tbody></table>';
  bindAudit(panel);
}

function bindAudit(panel) {
  const days = panel.querySelector('#auditDays');
  if (days) days.onchange = () => {
    auditChartDays = Number(days.value) || 14;
    renderAudit(panel);
  };
  const exp = panel.querySelector('#exportAudit');
  if (exp) exp.onclick = () => {
    api('/api/audit/export?limit=100000')
      .then(r => r.blob()).then(b => {
        const a = document.createElement('a');
        a.href = URL.createObjectURL(b);
        a.download = 'linas-audit.csv';
        a.click();
        URL.revokeObjectURL(a.href);
      }).catch(e => notify('导出失败：' + e));
  };
  const btn = panel.querySelector('#reloadAudit');
  if (btn) btn.onclick = () => renderAudit(panel);
}

/** 完整校验里真正算失败的条目数（多出/无摘要只提示） */
function verifyBadCount(v) {
  return (Number(v.mismatch) || 0) + (Number(v.missing) || 0) +
         (Number(v.sizeMismatch) || 0) + (Number(v.unreadable) || 0);
}

function verifyDuration(ms) {
  const seconds = Math.round((Number(ms) || 0) / 1000);
  if (seconds < 60) return seconds + 's';
  const minutes = Math.floor(seconds / 60);
  if (minutes < 60) return minutes + 'm ' + (seconds % 60) + 's';
  return Math.floor(minutes / 60) + 'h ' + (minutes % 60) + 'm';
}

/** 校验详情：问题条目按 kind\tpath 存储 */
function openVerifyDetail(v) {
  const labels = { mismatch: '摘要不一致', missing: '文件缺失', size: '尺寸不一致',
                   unreadable: '无法读取', extra: '目标多出', block: '坏块' };
  let dlg = document.getElementById('verifyDetailDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'verifyDetailDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide">' +
      '<h3 id="vdTitle">完整校验</h3>' +
      '<p class="muted" id="vdWhen"></p>' +
      '<div id="vdSummary"></div>' +
      '<div id="vdProblems" class="link-list verify-problems"></div>' +
      '<div class="modal-actions"><button id="vdClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#vdClose').onclick = () => { dlg.style.display = 'none'; };
  }
  dlg.style.display = 'flex';
  dlg.querySelector('#vdTitle').textContent = '完整校验：' + v.task;
  const verdict = v.error ? '失败' : (v.okAll ? '通过' : '发现异常');
  dlg.querySelector('#vdWhen').textContent =
    `${fmtTime(v.finished)} 完成 · ${verdict} · 耗时 ${verifyDuration(v.durationMs)}`;
  dlg.querySelector('#vdSummary').innerHTML =
    `<p>已核对 <b>${v.checked}</b>/${v.total} 项，一致 <b>${v.ok}</b> 项；` +
    `摘要不一致 <b>${v.mismatch}</b>，缺失 <b>${v.missing}</b>，` +
    `尺寸异常 <b>${v.sizeMismatch}</b>，无法读取 <b>${v.unreadable}</b>；` +
    `目标多出 ${v.extra}，无摘要 ${v.noDigest}；` +
    `坏块 <b>${v.badBlocks || 0}</b>（比对 ${v.blockChecked || 0} 块` +
    `${v.blockSize ? '，块大小 ' + humanSize(v.blockSize) : ''}），` +
    `缺块清单 ${v.blockNoDigest || 0}；读取 ${humanSize(v.bytes || 0)}。</p>` +
    (v.error ? `<p class="error">${esc(v.error)}</p>` : '');
  const problems = v.problems || [];
  let list = '';
  if (!problems.length) {
    list = '<p class="muted">没有记录到问题条目</p>';
  } else {
    list = '<table><thead><tr><th>类型</th><th>文件</th></tr></thead><tbody>';
    for (const p of problems) {
      const tab = p.indexOf('\t');
      const kind = tab >= 0 ? p.slice(0, tab) : p;
      const path = tab >= 0 ? p.slice(tab + 1) : '';
      const fields = path.split('\t');
      const shownPath = fields[0] || '';
      const blockInfo = (kind === 'block' && fields.length >= 3)
        ? `（偏移 ${fields[1]}，${fields[2]} 字节）` : '';
      const cls = kind === 'extra' ? 'muted' : 'error';
      list += `<tr><td class="${cls}">${esc(labels[kind] || kind)}</td>` +
        `<td>${esc(shownPath + blockInfo)}</td></tr>`;
    }
    list += '</tbody></table>';
  }
  if (v.problemsTruncated) {
    list += `<p class="muted">另有 ${v.problemsTruncated} 条未列出（最多保留 200 条）</p>`;
  }
  dlg.querySelector('#vdProblems').innerHTML = list;
}

async function renderBackup(panel) {
  const admin = isAdmin();
  if (backupPollTimer) { clearTimeout(backupPollTimer); backupPollTimer = null; }
  let tasks = [];
  try { tasks = await (await api('/api/backup/tasks')).json(); } catch (e) { tasks = []; }
  let history = [];
  try { history = await (await api('/api/backup/history?limit=20')).json(); } catch (e) { history = []; }
  let verifies = [];
  try { verifies = await (await api('/api/backup/verify/history?limit=20')).json(); } catch (e) { verifies = []; }
  const lastVerify = {};
  for (const v of verifies) {
    if (!lastVerify[v.task]) lastVerify[v.task] = v;   // 新→旧，取每个任务最近一次
  }
  let raid = { count: 0, arrays: [], note: '' };
  try { raid = await (await api('/api/storage/raid')).json(); } catch (e) { /* 忽略 */ }
  let html = '<div class="toolbar">' +
    (admin ? '<button id="newBackup">新建任务</button> ' : '') +
    '<span class="muted">备份/同步：把源目录覆盖同步到目标目录（目标可多个，便于异地容灾）；' +
    '镜像模式会删除目标中源已不存在的文件。任务在后台线程执行，不阻塞服务。</span></div>';

  if (!tasks.length) {
    panel.innerHTML = html + '<p>暂无备份任务</p>';
    bindBackupToolbar(panel, tasks, verifies);
    return;
  }
  html += '<table><thead><tr><th>名称</th><th>源 → 目标</th><th>周期</th><th>模式</th><th>启用</th>' +
    '<th>上次执行</th><th>结果</th><th></th></tr></thead><tbody>';
  for (const t of tasks) {
    const targetCount = String(t.target || '').split(/[,;]/)
      .map(x => x.trim()).filter(Boolean).length;
    const wasCancelled = t.error && String(t.error).startsWith('已取消');
    const result = t.running
      ? `<span data-run-info="${esc(t.name)}">${backupRunText(t)}</span>`
      : (t.error ? (wasCancelled ? '<span class="muted">已取消</span>'
                                : `<span class="error">失败：${esc(t.error)}</span>`)
                 : (t.lastRun ? `复制 ${t.copied}${t.skipped ? ' / 跳过 ' + t.skipped : ''}` +
                     `${t.deleted ? ' / 清理 ' + t.deleted : ''}` +
                     `${t.verified ? ' / 校验 ' + t.verified : ''}` +
                     `${t.bytes ? ' / ' + humanSize(t.bytes) : ''}（${(t.lastDurationMs / 1000).toFixed(1)}s）`
                   : '未执行'));
    const v = lastVerify[t.name];
    let verifyBadge = '';
    if (t.verifying) {
      verifyBadge = '<br><span class="muted">校验中…</span>';
    } else if (v) {
      verifyBadge = '<br>' + (v.okAll
        ? `<span class="good">✓ 校验通过</span> <span class="muted">${fmtTime(v.finished)}</span>`
        : (v.error
            ? `<span class="error">✗ 校验失败</span> <span class="muted" title="${esc(v.error)}">${fmtTime(v.finished)}</span>`
            : `<span class="error">✗ 校验异常 ${verifyBadCount(v)} 处</span> <span class="muted">${fmtTime(v.finished)}</span>`));
    }
    html += `<tr><td>${esc(t.name)}</td>` +
      `<td>${esc(t.source)} → ${esc(t.target)}` +
        (targetCount > 1 ? `<br><span class="muted">共 ${targetCount} 个目标（逐个写入）</span>` : '') +
        '</td>' +
      `<td>${t.interval ? t.interval + 's' : '仅手动'}</td>` +
      `<td>${t.snapshot ? ('版本化' + (t.keepCount ? `（保留 ${t.keepCount} 份）` : '（不限份数）'))
                        : (t.mirror ? '镜像' : '同步')}</td>` +
      `<td>${t.enabled ? '是' : '否'}</td>` +
      `<td>${t.lastRun ? fmtTime(t.lastRun) : '-'}${t.retryCount ? `（重试 ${t.retryCount} 次` +
          (t.maxBytesPerSec ? `，限速 ${(t.maxBytesPerSec / 1048576).toFixed(0)}MB/s` : '') + '）' : 
          (t.maxBytesPerSec ? `（限速 ${(t.maxBytesPerSec / 1048576).toFixed(0)}MB/s）` : '')}</td>` +
      `<td>${result}${verifyBadge}</td><td>` +
      (t.running
         ? `<button data-cancel-task="${esc(t.name)}"${t.cancelling ? ' disabled' : ''}>` +
           `${t.cancelling ? '取消中…' : '取消'}</button> `
         : '') +
      `<button data-browse-task="${esc(t.name)}" data-snapshot="${t.snapshot ? 1 : 0}" ` +
        `data-target-count="${targetCount}">浏览/恢复</button> ` +
      `<button data-run-task="${esc(t.name)}"${t.running ? ' disabled' : ''}>执行</button> ` +
      (t.snapshot ? '' :
        `<button data-verify-task="${esc(t.name)}"${t.verifying ? ' disabled' : ''}>` +
        `${t.verifying ? '校验中…' : '校验'}</button> `) +
      (admin ? `<button data-edit-task="${esc(t.name)}">编辑</button> ` +
               `<button data-del-task="${esc(t.name)}">删除</button>` : '') +
      '</td></tr>';
  }
  html += '</tbody></table>';
  html += '<h3>执行历史（最近 20 次）</h3>';
  if (!history.length) {
    html += '<p class="muted">暂无执行记录</p>';
  } else {
    html += '<table><thead><tr><th>任务</th><th>完成时间</th><th>结果</th><th>复制</th>' +
      '<th>跳过</th><th>清理</th><th>校验</th><th>字节</th><th>耗时</th><th>错误</th></tr></thead><tbody>';
    for (const h of history) {
      const dur = h.finished && h.started ? (h.finished - h.started) : 0;
      const hCancelled = String(h.error || '').startsWith('已取消');
      const verdict = h.ok ? '成功'
        : (hCancelled ? '<span class="muted">已取消</span>' : '<span class="error">失败</span>');
      html += `<tr><td>${esc(h.task)}</td><td>${fmtTime(h.finished)}</td>` +
        `<td>${verdict}</td>` +
        `<td>${h.copied}</td><td>${h.skipped}</td><td>${h.deleted}</td>` +
        `<td>${h.verified}</td><td>${humanSize(h.bytes || 0)}</td>` +
        `<td>${dur ? dur + 's' : '-'}</td>` +
        `<td>${h.error ? (hCancelled ? '<span class="muted">已取消</span>'
                                     : `<span class="error">${esc(h.error)}</span>`) : ''}</td></tr>`;
    }
    html += '</tbody></table>';
  }
  html += '<h3>完整校验（只读目标）</h3>' +
    '<p class="muted">读取目标目录与备份清单里的 SHA-1 逐个比对，并在有块级清单时' +
    '定位坏块；不访问源目录。摘要不一致、文件缺失或读取失败会通知管理员。' +
    '版本化任务没有差异清单，暂不支持。</p>';
  if (!verifies.length) {
    html += '<p class="muted">暂无校验记录</p>';
  } else {
    html += '<table><thead><tr><th>任务</th><th>完成时间</th><th>结果</th><th>已核对</th>' +
      '<th>一致</th><th>异常</th><th>坏块</th><th>多出</th><th>无摘要</th>' +
      '<th>耗时</th><th></th></tr></thead><tbody>';
    for (const v of verifies) {
      const bad = verifyBadCount(v);
      const verdict = v.error ? '<span class="error">失败</span>'
        : (v.okAll ? '<span class="good">通过</span>' : `<span class="error">异常 ${bad}</span>`);
      html += `<tr><td>${esc(v.task)}</td><td>${fmtTime(v.finished)}</td><td>${verdict}</td>` +
        `<td>${v.checked}/${v.total}</td><td>${v.ok}</td><td>${bad}</td>` +
        `<td>${v.badBlocks || 0}</td><td>${v.extra}</td><td>${v.noDigest}</td>` +
        `<td>${verifyDuration(v.durationMs)}</td>` +
        `<td><button data-verify-detail="${esc(v.task)}" data-verify-finished="${v.finished}">详情</button></td></tr>`;
    }
    html += '</tbody></table>';
  }
  panel.innerHTML = html;
  bindBackupToolbar(panel, tasks, verifies);
  if (tasks.some(t => t.running))
    backupPollTimer = setTimeout(() => refreshBackupProgress(panel), 2000);
}

/** 运行中任务的进度文案（文件数 / 字节 / 当前文件） */
function backupRunText(t) {
  const parts = [];
  if (t.runFiles !== undefined && t.runFiles !== null) parts.push(`${t.runFiles} 个文件`);
  if (t.runBytes) parts.push(humanSize(t.runBytes));
  let text = '运行中…' + (parts.length ? ' ' + parts.join(' / ') : '');
  if (t.runCurrent) {
    const cur = String(t.runCurrent);
    const short = cur.length > 48 ? '…' + cur.slice(-47) : cur;
    text += ` <span class="muted" title="${esc(cur)}">${esc(short)}</span>`;
  }
  if (t.cancelling) text += ' <span class="muted">（正在取消…）</span>';
  return text;
}

/** 轮询运行中任务：只更新结果单元格与取消按钮，避免整页重绘 */
async function refreshBackupProgress(panel) {
  backupPollTimer = null;
  if (!panel || !panel.querySelector('[data-run-info]')) return;   // 已离开备份页
  let tasks = [];
  try {
    tasks = await (await api('/api/backup/tasks')).json();
  } catch (e) {
    backupPollTimer = setTimeout(() => refreshBackupProgress(panel), 5000);
    return;
  }
  let any = false;
  panel.querySelectorAll('[data-run-info]').forEach(info => {
    const t = tasks.find(x => x.name === info.dataset.runInfo);
    if (!t || !t.running) return;
    any = true;
    info.innerHTML = backupRunText(t);
  });
  panel.querySelectorAll('[data-cancel-task]').forEach(btn => {
    const t = tasks.find(x => x.name === btn.dataset.cancelTask);
    if (!t || !t.running) return;
    btn.disabled = !!t.cancelling;
    btn.textContent = t.cancelling ? '取消中…' : '取消';
  });
  if (any) {
    backupPollTimer = setTimeout(() => refreshBackupProgress(panel), 2000);
  } else if (state.tab === 'backup') {
    loadTab('backup');            // 已结束（漏掉 WS 事件时兜底刷新一次）
  }
}

/** 备份任务的统一新建/编辑弹窗（替代原来的连环 modalPrompt / modalConfirm）。 */
async function openBackupTaskDialog(panel, task, tasks) {
  const t = task || {};
  const isEdit = !!task;
  const values = await openFormDialog(isEdit ? '编辑备份任务：' + t.name : '新建备份任务', [
    ...(isEdit ? [] : [{ key: 'name', label: '任务名（唯一）', placeholder: '如 media-daily' }]),
    { key: 'source', label: '源目录（多个用 , 或 ; 分隔）',
      value: t.source || '', placeholder: './media', pick: 'dir', pickMulti: true },
    { key: 'target', label: '目标目录（多个用 , 或 ; 分隔，逐个写入）',
      value: t.target || '', placeholder: './backup/<任务名>', pick: 'dir', pickMulti: true },
    { key: 'mode', label: '模式', type: 'select',
      value: t.snapshot ? 'snapshot' : 'sync',
      options: [
        { v: 'sync', label: '普通同步（保留目标已有文件）' },
        { v: 'mirror', label: '镜像（删除目标中源已不存在的文件）' },
        { v: 'snapshot', label: '版本化（每次复制到 target/<时间戳>/）' },
      ] },
    { key: 'keepCount', label: '版本化保留份数（0 = 不限）', type: 'number',
      value: String(t.keepCount != null ? t.keepCount : 7),
      hint: '仅版本化模式生效' },
    { key: 'interval', label: '周期（秒，0 = 仅手动）', type: 'number',
      value: String(t.interval != null ? t.interval : 3600) },
    { key: 'retryCount', label: '失败自动重试次数（0 = 不重试）', type: 'number',
      value: String(t.retryCount || 0) },
    { key: 'retryDelaySec', label: '重试间隔（秒）', type: 'number',
      value: String(t.retryDelaySec || 60) },
    { key: 'maxMB', label: '写入限速（MB/s，0 = 不限）', type: 'number',
      value: String(Math.round((t.maxBytesPerSec || 0) / 1048576)) },
    { key: 'verify', label: '复制后 SHA-1 校验', type: 'select',
      value: t.verify ? '1' : '0',
      options: [{ v: '0', label: '不校验（更快）' }, { v: '1', label: '校验（较慢，可确认一致）' }] },
  ], {
    wide: true,
    okText: isEdit ? '保存' : '创建',
    validate: (v) => {
      if (!isEdit && !v.name.trim()) return '任务名不能为空';
      if (!v.source.trim()) return '源目录不能为空';
      if (!v.target.trim()) return '目标目录不能为空';
      const rc = parseInt(v.retryCount, 10) || 0;
      if (rc > 0 && (parseInt(v.retryDelaySec, 10) || 0) < 0) return '重试间隔不能为负数';
      return '';
    },
  });
  if (!values) return;
  const snapshot = values.mode === 'snapshot';
  const mirror = values.mode === 'mirror';
  const retryCount = parseInt(values.retryCount, 10) || 0;
  const payload = {
    source: values.source.trim(),
    target: values.target.trim(),
    interval: parseInt(values.interval, 10) || 0,
    mirror, snapshot,
    keepCount: snapshot ? (parseInt(values.keepCount, 10) || 0) : 0,
    retryCount,
    retryDelaySec: retryCount ? (parseInt(values.retryDelaySec, 10) || 60) : 60,
    maxBytesPerSec: (parseInt(values.maxMB, 10) || 0) * 1024 * 1024,
    verify: values.verify === '1',
    enabled: isEdit ? t.enabled : true,
  };
  try {
    await api(isEdit ? '/api/backup/tasks/update' : '/api/backup/tasks', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(isEdit ? Object.assign({ name: t.name }, payload) : Object.assign({ name: values.name.trim() }, payload))
    });
  } catch (e) { notify(isEdit ? '保存失败：' + e : '创建失败：' + e); return; }
  loadTab('backup');
}

function bindBackupToolbar(panel, tasks, verifies) {
  verifies = verifies || [];
  const newBtn = panel.querySelector('#newBackup');
  if (newBtn) newBtn.onclick = () => openBackupTaskDialog(panel, null, tasks);

  panel.querySelectorAll('[data-browse-task]').forEach(b => b.onclick = () =>
    openBackupBrowser(b.dataset.browseTask, Number(b.dataset.targetCount) || 1));
  panel.querySelectorAll('[data-run-task]').forEach(b => b.onclick = async () => {
    await api('/api/backup/run', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name: b.dataset.runTask })
    });
    setTimeout(() => loadTab('backup'), 600);
  });
  panel.querySelectorAll('[data-cancel-task]').forEach(b => b.onclick = async () => {
    const name = b.dataset.cancelTask;
    if (!(await modalConfirm(`取消备份任务「${name}」？\n已复制完的文件保留；未完成的文件会删除，不会破坏已有备份。`,
        { danger: true, okText: '取消任务', cancelText: '继续备份' }))) return;
    try {
      await api('/api/backup/cancel', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name })
      });
      b.disabled = true;
      b.textContent = '取消中…';
      notify('已请求取消：' + name);
      if (backupPollTimer) clearTimeout(backupPollTimer);
      backupPollTimer = setTimeout(() => refreshBackupProgress(panel), 1000);
    } catch (e) {
      notify('取消失败：' + e);
    }
  });
  panel.querySelectorAll('[data-verify-task]').forEach(b => b.onclick = async () => {
    const name = b.dataset.verifyTask;
    if (!(await modalConfirm(`对「${name}」做完整校验？\n只读目标文件并与备份清单比对 SHA-1，不读取源目录；大库可能耗时较长。`,
        { okText: '开始校验' }))) return;
    try {
      await api('/api/backup/verify', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name })
      });
      notify('已开始后台校验：' + name);
      setTimeout(() => loadTab('backup'), 600);
    } catch (e) {
      notify('校验启动失败：' + e);
    }
  });
  panel.querySelectorAll('[data-verify-detail]').forEach(b => b.onclick = () => {
    const row = verifies.find(v => v.task === b.dataset.verifyDetail &&
                                   String(v.finished) === b.dataset.verifyFinished);
    if (row) openVerifyDetail(row);
  });
  panel.querySelectorAll('[data-edit-task]').forEach(b => b.onclick = () => {
    const t = tasks.find(x => x.name === b.dataset.editTask);
    if (t) openBackupTaskDialog(panel, t, tasks);
  });
  panel.querySelectorAll('[data-del-task]').forEach(b => b.onclick = async () => {
    if (!(await modalConfirm('删除任务 ' + b.dataset.delTask + '？（不删除已备份数据）', { danger: true, okText: '删除' }))) return;
    await api('/api/backup/tasks?name=' + encodeURIComponent(b.dataset.delTask), { method: 'DELETE' });
    loadTab('backup');
  });
}

/**
 * 统一的 ACL 勾选编辑：用户组 + 用户 checkbox（功能权限 / 影视音乐路径共用）。
 * 都不勾 = 不限（所有登录用户可用）；管理员始终可用。
 */
async function editAcl(title, acl) {
  const a = acl || {};
  let groups = [];
  let users = [];
  try { groups = await (await api('/api/groups')).json(); } catch (e) { groups = []; }
  try { users = await (await api('/api/users')).json(); } catch (e) { users = []; }
  const selGroups = new Set(a.groups || []);
  const selUsers = new Set(a.users || []);
  const checks = (values, cls, selected) => {
    if (!values.length) return '';
    return '<div class="share-users">' + values.map(v =>
      `<label class="share-check"><input class="${cls}" type="checkbox" value="${esc(v)}"` +
      `${selected.has(v) ? ' checked' : ''}> ${esc(v)}</label>`).join('') + '</div>';
  };
  const groupHtml = groups.length
    ? checks(groups.map(g => g.name), 'aclGroup', selGroups)
    : '<label>允许的组（逗号分隔，空 = 不限）' +
      `<input id="aclGroups" value="${esc((a.groups || []).join(','))}" placeholder="user,guest"></label>`;
  const userHtml = users.length
    ? checks(users.map(u => u.name), 'aclUser', selUsers)
    : '<label>允许的用户（逗号分隔，空 = 不限）' +
      `<input id="aclUsers" value="${esc((a.users || []).join(','))}" placeholder="alice,bob"></label>`;
  return new Promise((resolve) => {
    const dlg = document.createElement('div');
    dlg.id = 'aclDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide share-form"><h3>' + esc(title) + '</h3>' +
      '<p class="muted">勾选允许访问的用户组或用户；都不勾 = 不限（所有登录用户可用），' +
      '管理员始终可用。</p>' +
      '<p class="muted">用户组</p>' + groupHtml +
      '<p class="muted">用户</p>' + userHtml +
      '<div class="modal-actions"><button id="aclCancel" type="button">取消</button>' +
      '<button id="aclSave" type="button" class="primary">保存</button></div></div>';
    document.body.appendChild(dlg);
    dlg.style.display = 'flex';
    let done = false;
    const finish = (value) => {
      if (done) return;
      done = true;
      openModalCount = Math.max(0, openModalCount - 1);
      dlg.style.display = 'none';
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      resolve(value);
    };
    const split = (id) => {
      const el = dlg.querySelector('#' + id);
      const text = el && el.value ? el.value : '';
      return text.split(/[,，;；]+/).map(x => x.trim()).filter(Boolean);
    };
    dlg.querySelector('#aclSave').onclick = () => {
      const gb = Array.from(dlg.querySelectorAll('.aclGroup'));
      const ub = Array.from(dlg.querySelectorAll('.aclUser'));
      finish({
        groups: gb.length ? gb.filter(b => b.checked).map(b => b.value) : split('aclGroups'),
        users: ub.length ? ub.filter(b => b.checked).map(b => b.value) : split('aclUsers'),
      });
    };
    dlg.querySelector('#aclCancel').onclick = () => finish(null);
    dlg.onclick = (e) => { if (e.target === dlg) finish(null); };
    openModalCount++;
  });
}

async function saveResourceAcl(feature, resource, acl) {
  await api('/api/permissions/resource', {
    method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ feature: feature, resource: resource,
                           groups: acl.groups, users: acl.users }),
  });
}

async function openFeaturePermissions() {
  let data = { features: [] };
  try { data = await (await api('/api/permissions')).json(); }
  catch (e) { notify('读取权限失败：' + e); return; }
  const dlg = document.createElement('div');
  dlg.className = 'modal';
  dlg.innerHTML = '<div class="modal-box wide share-form"><h3>功能权限</h3>' +
    '<p class="muted">未配置（组和用户都为空）= 所有登录用户可用；管理员始终可用。' +
    '组名来自「用户组」，用户名为登录名。</p><div class="roots-list">' +
    (data.features || []).map(f => {
      const a = f.acl || {};
      return `<div class="roots-row" data-feature-row="${esc(f.key)}">` +
        `<code>${esc(f.label)}（${esc(f.key)}）</code>` +
        `<span class="muted">${esc((a.groups || []).join(',') || '全部')} / ` +
        `${esc((a.users || []).join(',') || '全部')}</span>` +
        `<button type="button" data-feature-acl="${esc(f.key)}">配置</button></div>`;
    }).join('') + '</div><div class="modal-actions">' +
    '<button id="fpClose" type="button">关闭</button></div></div>';
  document.body.appendChild(dlg);
  dlg.style.display = 'flex';
  const close = () => { dlg.style.display = 'none'; if (dlg.parentNode) dlg.parentNode.removeChild(dlg); };
  dlg.querySelector('#fpClose').onclick = close;
  dlg.onclick = (e) => { if (e.target === dlg) close(); };
  dlg.querySelectorAll('[data-feature-acl]').forEach(btn => {
    btn.onclick = async () => {
      const key = btn.dataset.featureAcl;
      const f = (data.features || []).find(x => x.key === key) || { label: key, acl: {} };
      const acl = await editAcl('功能权限：' + f.label, f.acl);
      if (!acl) return;
      try {
        await api('/api/permissions', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ feature: key, groups: acl.groups, users: acl.users }) });
        notify('已保存 ' + f.label + ' 权限');
        close(); openFeaturePermissions();
      } catch (e) { notify('保存失败：' + e); }
    };
  });
}

/* 远程桌面：RustDesk 设备列表 + 客户端配置提示（信令/中继由 linas-rdesk 提供） */
/* RustDesk 官方 formatID：从左侧起首组 1~3 位，其后每 3 位一组（1 855 444 069） */
function formatRdeskId(id) {
  const d = String(id == null ? '' : id).replace(/\s/g, '');
  if (!/^\d+$/.test(d) || d.length <= 3) return d;
  const a = d.length % 3 || 3;
  let out = d.slice(0, a);
  for (let i = a; i < d.length; i += 3) out += ' ' + d.slice(i, i + 3);
  return out;
}

/* 官方历史的 tm 在不同版本里有毫秒/秒两种，统一换算为毫秒 */
function rdeskTimeMs(v) {
  const n = Number(v) || 0;
  if (!n) return 0;
  return n < 1e12 ? n * 1000 : n;
}

/* 官方 RustDesk web 客户端把"最近设备"存进 IndexedDB：
     db=wc-database, store=wc-store, key=wc-peers
   值形如 { "<id>": { tm, alias, info:{ username, hostname, platform, ... } } }。
   管理页与 rdesk-web 同源，可直接复用官方数据（卡片上的 BigPig@bighp / OS 图标）。 */
function loadRdeskHistory() {
  return new Promise((resolve) => {
    const done = (v) => { try { resolve(v || {}); } catch (e) {} };
    try {
      // 必须确认 DB 已存在再打开：若用 open(name, 1) 凭空创建了空库，
      // 引擎之后再打开时 onupgradeneeded 不会触发，会因缺 objectStore 初始化失败。
      if (!indexedDB.databases) { done({}); return; }
      indexedDB.databases().then((list) => {
        if (!list || !list.some((d) => d.name === 'wc-database')) { done({}); return; }
        const req = indexedDB.open('wc-database');
        req.onerror = () => done({});
        req.onsuccess = () => {
          const db = req.result;
          try {
            if (!db.objectStoreNames.contains('wc-store')) { db.close(); done({}); return; }
            const rq = db.transaction(['wc-store'], 'readonly').objectStore('wc-store').get('wc-peers');
            rq.onsuccess = () => {
              let m = {};
              try { m = JSON.parse(rq.result || '{}') || {}; } catch (e) { m = {}; }
              db.close(); done(m);
            };
            rq.onerror = () => { db.close(); done({}); };
          } catch (e) { try { db.close(); } catch (_) {} done({}); }
        };
      }).catch(() => done({}));
    } catch (e) { done({}); }
  });
}

/* 把别名写回官方 IndexedDB 历史（wc-peers 的 alias 字段），与 rdesk-web 保持一致 */
function saveRdeskHistoryAlias(id, alias) {
  return new Promise((resolve) => {
    const done = (v) => { try { resolve(!!v); } catch (e) {} };
    try {
      if (!indexedDB.databases) { done(false); return; }
      indexedDB.databases().then((list) => {
        if (!list || !list.some((d) => d.name === 'wc-database')) { done(false); return; }
        const req = indexedDB.open('wc-database');
        req.onerror = () => done(false);
        req.onsuccess = () => {
          const db = req.result;
          try {
            if (!db.objectStoreNames.contains('wc-store')) { db.close(); done(false); return; }
            const tx = db.transaction(['wc-store'], 'readwrite');
            const store = tx.objectStore('wc-store');
            const rq = store.get('wc-peers');
            rq.onsuccess = () => {
              let m = {};
              try { m = JSON.parse(rq.result || '{}') || {}; } catch (e) { m = {}; }
              m[id] = Object.assign({}, m[id] || {}, { alias: alias });
              store.put(JSON.stringify(m), 'wc-peers');
              tx.oncomplete = () => { db.close(); done(true); };
              tx.onerror = () => { db.close(); done(false); };
            };
            rq.onerror = () => { db.close(); done(false); };
          } catch (e) { try { db.close(); } catch (_) {} done(false); }
        };
      }).catch(() => done(false));
    } catch (e) { done(false); }
  });
}

/* 从官方 IndexedDB 历史（wc-peers）中删除设备（管理页历史多选「删除」） */
function saveRdeskHistoryDelete(ids) {
  return new Promise((resolve) => {
    const done = (v) => { try { resolve(!!v); } catch (e) {} };
    try {
      if (!indexedDB.databases) { done(false); return; }
      indexedDB.databases().then((list) => {
        if (!list || !list.some((d) => d.name === 'wc-database')) { done(false); return; }
        const req = indexedDB.open('wc-database');
        req.onerror = () => done(false);
        req.onsuccess = () => {
          const db = req.result;
          try {
            if (!db.objectStoreNames.contains('wc-store')) { db.close(); done(false); return; }
            const tx = db.transaction(['wc-store'], 'readwrite');
            const store = tx.objectStore('wc-store');
            const rq = store.get('wc-peers');
            rq.onsuccess = () => {
              let m = {};
              try { m = JSON.parse(rq.result || '{}') || {}; } catch (e) { m = {}; }
              (ids || []).forEach((id) => { delete m[id]; });
              store.put(JSON.stringify(m), 'wc-peers');
              tx.oncomplete = () => { db.close(); done(true); };
              tx.onerror = () => { db.close(); done(false); };
            };
            rq.onerror = () => { db.close(); done(false); };
          } catch (e) { try { db.close(); } catch (_) {} done(false); }
        };
      }).catch(() => done(false));
    } catch (e) { done(false); }
  });
}

/* 官方 assets/{win,linux,mac,android}.svg（白色），与 getPlatformImage 一致 */
const RD_OS_SVG = {"Windows": "<svg preserveAspectRatio=\"xMidYMid meet\" viewBox=\"0 0 448 512\"><path fill=\"#fff\" d=\"m0 93.7 183.6-25.3v177.4H0V93.7zm0 324.6 183.6 25.3V268.4H0v149.9zm203.8 28L448 480V268.4H203.8v177.9zm0-380.6v180.1H448V32L203.8 65.7z\"/></svg>","Linux": "<svg preserveAspectRatio=\"xMidYMid meet\" xmlns=\"http://www.w3.org/2000/svg\" width=\"441\" height=\"512\" style=\"isolation:isolate\"><path fill=\"#FFF\" fill-rule=\"evenodd\" d=\"M220.499 479.926c-74.052 0-136.663-53.729-147.853-118.13-.591-3.404-3.789-5.476-7.137-4.626l-50.683 12.879C3.107 373.027-2.913 366.27 1.39 354.971q26.627-69.911 87.656-131.908c30.862-31.352 41.876-59.308 43.591-106.328 1.715-47.02 40.427-84.661 87.862-84.661 47.435 0 86.149 37.641 87.864 84.661 1.715 47.02 12.729 74.976 43.591 106.328q61.027 61.997 87.656 131.908c4.303 11.299-1.717 18.056-13.436 15.078l-50.683-12.879c-3.348-.85-6.546 1.222-7.137 4.626-11.192 64.401-73.801 118.13-147.855 118.13Zm0-251.676c-1.591.049-3.181-.338-4.393-1.113l-50.912-32.578c-6.324-4.004-7.244-11.629-2.051-17.02 5.194-5.388 29.297-12.27 57.356-12.27 28.061 0 52.162 6.882 57.356 12.27 5.193 5.391 4.275 13.016-2.049 17.02l-50.912 32.578c-1.214.775-2.804 1.162-4.395 1.113Zm-44.627-7.73c-38.185 15.381-67.218 55.636-67.218 102.62 0 61.729 50.116 111.847 111.845 111.847s111.845-50.118 111.845-111.847c0-46.986-29.035-87.243-67.225-102.622-1.601-.647-4.082-.416-5.538.516l-27.383 17.52c-.03.021-.062.043-.083.064a20.762 20.762 0 0 1-5.705 2.473c-1.848.49-3.755.73-5.676.73h-.177l-.062-.011-.054.011h-.175c-1.921 0-3.83-.24-5.686-.73a20.7 20.7 0 0 1-5.697-2.473 3.83 3.83 0 0 0-.094-.064l-27.376-17.516c-1.456-.931-3.937-1.165-5.541-.518Z\"/></svg>","Mac OS": "<svg preserveAspectRatio=\"xMidYMid meet\" viewBox=\"0 0 384 512\"><path fill=\"#fff\" d=\"M318.7 268.7c-.2-36.7 16.4-64.4 50-84.8-18.8-26.9-47.2-41.7-84.7-44.6-35.5-2.8-74.3 20.7-88.5 20.7-15 0-49.4-19.7-76.4-19.7C63.3 141.2 4 184.8 4 273.5q0 39.3 14.4 81.2c12.8 36.7 59 126.7 107.2 125.2 25.2-.6 43-17.9 75.8-17.9 31.8 0 48.3 17.9 76.4 17.9 48.6-.7 90.4-82.5 102.6-119.3-65.2-30.7-61.7-90-61.7-91.9zm-56.6-164.2c27.3-32.4 24.8-61.9 24-72.5-24.1 1.4-52 16.4-67.9 34.9-17.5 19.8-27.8 44.3-25.6 71.9 26.1 2 49.9-11.4 69.5-34.3z\"/></svg>","Android": "<svg preserveAspectRatio=\"xMidYMid meet\" width=\"553\" height=\"553\"><path fill=\"#fff\" d=\"M77 179a33 33 0 0 0-25 10 33 33 0 0 0-9 24v143a33 33 0 0 0 10 24 33 33 0 0 0 24 10c9 0 17-3 24-10a33 33 0 0 0 10-24V213c0-9-4-17-10-24a33 33 0 0 0-24-10zM352 51l24-44c1-3 1-5-2-6-3-2-5-1-7 2l-24 43a163 163 0 0 0-133 0L186 3c-2-3-4-4-7-2-2 1-3 3-1 6l23 44c-24 12-43 29-57 51a129 129 0 0 0-21 72h307c0-26-7-50-21-72a146 146 0 0 0-57-51zm-136 63a13 13 0 0 1-10 4 13 13 0 0 1-12-13c0-4 1-7 3-9 3-3 6-4 9-4s7 1 10 4c2 2 3 5 3 9s-1 7-3 9zm140 0a12 12 0 0 1-9 4c-4 0-7-1-9-4a12 12 0 0 1-4-9c0-4 1-7 4-9 2-3 5-4 9-4a12 12 0 0 1 9 4c2 2 3 5 3 9s-1 7-3 9zM124 407c0 10 4 19 11 26s15 10 26 10h24v76c0 9 4 17 10 24s15 10 24 10c10 0 18-3 25-10s10-15 10-24v-76h45v76c0 9 4 17 10 24s15 10 25 10c9 0 17-3 24-10s10-15 10-24v-76h25a35 35 0 0 0 25-10c7-7 11-16 11-26V185H124v222zm352-228a33 33 0 0 0-24 10 33 33 0 0 0-10 24v143a34 34 0 0 0 34 34c10 0 18-3 25-10s10-15 10-24V213c0-9-4-17-10-24a33 33 0 0 0-25-10z\"/></svg>"};
function rdeskPlatformKey(platform) {
  if (platform === 'Mac OS') return 'Mac OS';
  if (platform === 'Linux' || platform === 'Android') return platform;
  return 'Windows';
}

async function renderRdesk(panel) {
  const data = await (await api('/api/rdesk/peers')).json();
  const sessions = data.sessions || [];
  const history = await loadRdeskHistory();
  const host = (typeof location !== 'undefined' && location.hostname) ? location.hostname : '';
  const port = data.port || 21116;
  const apiPort = data.apiPort || 21114;
  const relayPort = data.relayPort || 21117;
  const relay = (data.relayServer || '').trim();
  const localIp = (data.localIp || '').trim();
  const me = state.user || '';

  // 部署前缀自适应（管理页可能挂 /linas/ 子路径或根路径）
  const rdeskBase = (() => {
    const p = location.pathname || '/';
    if (p.startsWith('/linas')) return '/linas';
    if (p === '/' || p === '') return '';
    const m = p.match(/^\/[^/.]+\//);
    return m ? m[0].replace(/\/+$/, '') : '';
  })();

  // 视图偏好（本地记忆）
  const prefs = (() => {
    let p = {
      view: 'grid', sort: 'id', search: '', searchOpen: false,
      tagsPanel: true, tagFilter: '', mine: false, tab: 'history'
    };
    try { Object.assign(p, JSON.parse(localStorage.getItem('rdeskUiPrefs') || '{}')); } catch (e) {}
    if (['grid', 'tile', 'list'].indexOf(p.view) < 0) p.view = 'grid';
    if (['id', 'host', 'username', 'status'].indexOf(p.sort) < 0) p.sort = 'id';
    if (['history', 'discovered', 'addressbook', 'accessible'].indexOf(p.tab) < 0) p.tab = 'history';
    if (typeof p.searchOpen !== 'boolean') p.searchOpen = false;
    if (!p.searchOpen) p.search = '';   // 搜索框未展开时不应残留过滤条件
    if (typeof p.tagsPanel !== 'boolean') p.tagsPanel = true;
    if (!p.tagsPanel) p.tagFilter = '';
    if (typeof p.tagFilter !== 'string') p.tagFilter = '';
    return p;
  })();
  const savePrefs = () => { try { localStorage.setItem('rdeskUiPrefs', JSON.stringify(prefs)); } catch (e) {} };
  // 多选（官方标签栏的「选择」按钮，只在历史标签可用）
  let selMode = false;
  const sel = new Set();
  let lastList = [];

  const peers = (data.peers || []).map(p => {
    let info = {};
    try { info = JSON.parse(p.info || '{}') || {}; } catch (e) {}
    // 官方 web 客户端的历史（IndexedDB）优先补全 username/hostname/platform
    const h = history[p.id] || {};
    const hi = h.info || {};
    return Object.assign({}, p, {
      info: p.info,
      username: hi.username || info.username || '',
      hostname: hi.hostname || info.hostname || '',
      platform: hi.platform || info.platform || '',
      alias: p.alias || h.alias || '',
      tm: Number(h.tm) || 0
    });
  });

  /* 官方 Web 客户端「最近」历史（IndexedDB wc-peers）。
     与信令注册表合并：已注册的设备补上在线/会话中状态，未注册的历史设备也照样展示。 */
  const historyPeers = Object.keys(history || {})
    .filter(id => /^\d+$/.test(id))
    .map(id => {
      const h = history[id] || {};
      const hi = h.info || {};
      const p = peers.find(x => x.id === id) || null;
      return {
        id: id,
        alias: (p && p.alias) || h.alias || '',
        username: hi.username || (p && p.username) || '',
        hostname: hi.hostname || (p && p.hostname) || '',
        platform: hi.platform || (p && p.platform) || '',
        owner: (p && p.owner) || '',
        ip: (p && p.ip) || '',
        online: !!(p && p.online),
        busy: !!(p && p.busy),
        lastSeen: (p && p.lastSeen) || 0,
        tm: Number(h.tm) || 0,
        localOnly: !p,
        source: 'history'
      };
    });

  /* 官方地址簿：客户端登录后把整本通讯录同步到服务端（rdesk_ab），
     /api/rdesk/addressbook 返回其中 peers（并已合并在线/会话中状态）。 */
  let abRows = [];
  try {
    const ab = await (await api('/api/rdesk/addressbook')).json();
    abRows = Array.isArray(ab.peers) ? ab.peers : [];
  } catch (e) { abRows = []; }
  const seenAb = {};
  const abPeers = abRows.map(a => {
    const id = String(a.id == null ? '' : a.id);
    if (!id || seenAb[id]) return null;
    seenAb[id] = 1;
    const p = peers.find(x => x.id === id) || null;
    return {
      id: id,
      alias: a.alias || (p && p.alias) || '',
      username: a.username || (p && p.username) || '',
      hostname: a.hostname || (p && p.hostname) || '',
      platform: a.platform || (p && p.platform) || '',
      note: a.note || '',
      tags: Array.isArray(a.tags) ? a.tags.filter(t => typeof t === 'string') : [],
      owner: (p && p.owner) || '',
      ip: (p && p.ip) || '',
      online: !!(a.online || (p && p.online)),
      busy: !!(a.busy || (p && p.busy)),
      lastSeen: (a.lastSeen || (p && p.lastSeen) || 0),
      tm: (p && p.tm) || 0,
      source: 'ab'
    };
  }).filter(Boolean);

  /* 所有标签页共用的设备索引 */
  const findPeer = (id) =>
    peers.find(p => p.id === id) || historyPeers.find(p => p.id === id) ||
    abPeers.find(p => p.id === id) || { id: id };

  /* 打开指定模式的远控：
     connect   → 新标签自动连接
     file/term → 引擎主页（顶部切页签后输入 ID），需桌面客户端不介入 */
  const openRD = (id, mode) => {
    if (!id) { notify('请先输入远程 ID'); return; }
    // 直接打开引擎会话页（rdesk.html，旧地址 rdesk-web/remote.html 仍兼容），
    // 不经过跳转器/主页：
    //  - connect   : 自动连接（远控）
    //  - file      : 自动发起文件传输
    //  - terminal  : 自动发起远程终端
    // 会话结束后引擎自动 window.close()，回到管理页卡片列表（不再显示 RustDesk 主页）。
    let url = rdeskBase + '/rdesk.html?id=' + encodeURIComponent(id);
    // rdesk WS 用 Linas 票据鉴权：票据经 localStorage（rdeskTicket）共享给
    // 引擎页，由壳页每 5 分钟刷新——不进地址栏（票据/key 都不外泄）。
    if (['file', 'terminal', 'camera', 'terminal-admin'].indexOf(mode) >= 0) {
      url += '&mode=' + mode;
    }
    const w = window.open(url, '_blank');
    if (!w) notify('浏览器拦截了弹窗，请允许弹窗后重试');
  };

  // 官方 web_id_input_tip 的中文文案（rustdesk src/lang/cn.rs），悬浮在帮助图标下方
  const RD_WEB_ID_TIP =
    '可以输入同一个服务器内的 ID，web 客户端不支持直接 IP 访问。\n' +
    '要访问另一台服务器上的设备，请附加服务器地址（<ID>@<服务器地址>?key=<密钥>）。比如，\n' +
    '9123456234@192.168.16.1:21117?key=5Qbwsde3unUcJBtrx9ZkvUmwFNoExHzpryHuPUdqlWM=。\n' +
    '要访问公共服务器上的设备，请输入 "<ID>@public"，无需密钥。';

  panel.innerHTML =
    '<div id="rdeskRoot">' +
    // 官方 Web 客户端 V2 连接组件（main.dart.js aFN）：Align(topCenter) +
    // Container(maxWidth 600) + 标题行(padding 12/15/0/10) + 高 84 的输入条
    // （灰底 #EFEFF2 圆角 13、内边距 2/8/2/8、文字区左右 16），
    // 右侧 ✕ 清除（有文字时出现，0xE168 灰）+ 60x60 箭头连接（0xE09B 45px 灰）
    '<div class="rdconn-wrap">' +
    '<div class="rdconn">' +
      '<div class="rdconn-title">控制远程桌面' +
        '<span class="rdconn-help" data-tip="' + esc(RD_WEB_ID_TIP) + '">' +
          String.fromCodePoint(0xF0F7) + '</span>' +
      '</div>' +
      '<div class="rdconn-box">' +
        '<div class="rdconn-field" id="rdeskConnField">' +
          '<input id="rdeskDirectId" inputmode="numeric" autocomplete="off" placeholder="输入远程 ID">' +
          '<button type="button" class="rdconn-clear" id="rdeskDirectClear" title="清空">' +
            String.fromCodePoint(0xE168) + '</button>' +
          '<button type="button" class="rdconn-go" id="rdeskDirectGo" title="连接">' +
            String.fromCodePoint(0xE09B) + '</button>' +
        '</div>' +
      '</div>' +
    '</div>' +
    '</div>' +
    '<div id="rdeskTabs" class="rdtabs">' +
      '<span id="rdeskTabBtns" class="rdtabbtns"></span>' +
      '<span id="rdeskTools" class="rdtools"></span>' +
    '</div>' +
    '<div id="rdeskTagsBar"></div>' +
    '<div id="rdeskSelBar"></div>' +
    '<div id="rdeskTabBody"></div>' +

    '</div>';

  // —— 四个标签页共用：筛选、排序、列表/卡片渲染 ——
  const matchKw = (p, kw) => {
    if (!kw) return true;
    const hay = (p.id + ' ' + (p.alias || '') + ' ' + (p.hostname || '') + ' ' +
                 (p.username || '') + ' ' + (p.ip || '') + ' ' + (p.owner || '') + ' ' +
                 (p.tags || []).join(' ')).toLowerCase();
    return hay.indexOf(kw) >= 0;
  };
  // 最近活动：心跳时间与官方历史 tm 取较新者
  const stampActive = (p) =>
    Math.max(Number(p.lastSeen || 0) * 1000, rdeskTimeMs(p.tm));
  // 排序键与 rdesk-web 一致（peer-sorting：Remote ID / Remote Host / Username / Status）
  const sortPeers = (list, sort) => {
    const aliasOrId = (p) => String(p.alias || p.id);
    const cmp = (x, y) => String(x).toLowerCase().localeCompare(String(y).toLowerCase());
    if (sort === 'host')
      list.sort((a, b) => cmp(a.hostname || '', b.hostname || '') ||
        aliasOrId(a).localeCompare(aliasOrId(b)));
    else if (sort === 'username')
      list.sort((a, b) => cmp(a.username || '', b.username || '') ||
        aliasOrId(a).localeCompare(aliasOrId(b)));
    else if (sort === 'status')
      list.sort((a, b) => (Number(!!b.busy) - Number(!!a.busy)) ||
        (Number(!!b.online) - Number(!!a.online)) ||
        aliasOrId(a).localeCompare(aliasOrId(b)));
    else
      list.sort((a, b) => aliasOrId(a).localeCompare(aliasOrId(b)));
    return list;
  };
  const filteredList = (arr) => {
    const kw = (prefs.search || '').trim().toLowerCase();
    return sortPeers(arr.filter(p =>
      (!prefs.mine || (p.owner && p.owner === me)) && matchKw(p, kw)), prefs.sort);
  };

  // —— 列表视图：官方 PeerUiType.list = 高 45px 的通栏行（peers_view.dart
  //    里 Container(height:45) 包住小图标 makeChild），左 42px 平台色块 +
  //    右侧「在线点 + 别名 / username@hostname」，右侧 ⋮（多选时复选框）——
  const peerRowHtml = (p) => {
    const dot = p.busy ? '#f59e0b' : p.online ? '#4caf50' : '#f5853b';
    const name = (p.username && p.hostname) ? (p.username + '@' + p.hostname)
               : (p.username || p.hostname || '');
    const alias = p.alias || formatRdeskId(p.id);
    const offline = (!p.online && !p.busy) ? '1' : '0';
    const osSvg = RD_OS_SVG[rdeskPlatformKey(p.platform)] || RD_OS_SVG['Windows'];
    const more = selMode
      ? '<span class="rdcheck' + (sel.has(p.id) ? ' on' : '') + '" data-check="' + esc(p.id) + '"></span>'
      : '<span class="rdrow-more" data-menu="' + esc(p.id) + '" title="更多操作">' +
          '<svg width="18" height="18" viewBox="0 0 24 24" fill="rgba(32,33,36,.5)">' +
          '<circle cx="12" cy="5" r="2"/><circle cx="12" cy="12" r="2"/><circle cx="12" cy="19" r="2"/></svg>' +
        '</span>';
    return '<div class="rdrow" data-peer="' + esc(p.id) + '" offline="' + offline + '">' +
      '<div class="rdrow-logo" style="background:' + headBg(p) + '">' + osSvg + '</div>' +
      '<div class="rdrow-main">' +
        '<div class="rdrow-line1">' +
          '<span class="rdrow-dot" style="background:' + dot + '"></span>' +
          '<span class="rdrow-alias">' + esc(alias) + '</span>' +
        '</div>' +
        (name ? '<div class="rdrow-line2" title="' + esc(name) + '">' + esc(name) + '</div>' : '') +
      '</div>' + more + '</div>';
  };

  // —— 卡片视图：精确复刻 RustDesk Flutter PeerCard ——
  // 尺寸/圆角/配色/字体全部对齐引擎源码 peer_card.dart：
  //   Card 220x140、圆角 16（内部 14）、2px 透明描边（hover 主色）
  //   头图色 = str2color(id + platform, 0x7f) 叠在白卡上
  //   底条 = 主题背景 #EFEFF2，在线点 Colors.green / 离线 kColorWarn
  //   ID 用官方 formatID 三位分组
  const str2color = (str) => {
    let r = 0;   // 与 dart2js 编译产物一致：种子 0，32 位回绕
    for (let i = 0; i < str.length; i++) r = str.charCodeAt(i) + (((r << 5) >>> 0) - r);
    let m = r % 16777216; if (m < 0) m += 16777216;
    m = m & 0xFF7FFF;   // 官方 Color((hash & 0xFF7FFF) | alpha<<24)
    return [(m >>> 16) & 255, (m >>> 8) & 255, m & 255];
  };
  const headBg = (p) => {
    const c = str2color(String(p.id) + (p.platform || 'Windows'));
    return 'rgba(' + c[0] + ',' + c[1] + ',' + c[2] + ',0.498)';
  };
  const peerCardHtml = (p) => {
    const dot = p.busy ? '#f59e0b' : p.online ? '#4caf50' : '#f5853b'; // green / kColorWarn
    // 官方：username@hostname（两者都有才加 @）；无历史时退回别名
    const name = (p.username && p.hostname) ? (p.username + '@' + p.hostname)
               : (p.username || p.hostname || p.alias || '');
    const offline = (!p.online && !p.busy) ? '1' : '0';
    const osKey = rdeskPlatformKey(p.platform);
    const osSvg = RD_OS_SVG[osKey] || RD_OS_SVG['Windows'];
    // 多选模式下 ⋮ 换成复选框（与官方 checkBoxOrActionMore 一致）
    const more = selMode
      ? '<span class="rdcheck' + (sel.has(p.id) ? ' on' : '') + '" data-check="' + esc(p.id) + '"></span>'
      : '<span class="rdcard-more" data-menu="' + esc(p.id) + '" title="更多操作">' +
          '<svg width="18" height="18" viewBox="0 0 24 24" fill="rgba(32,33,36,.5)">' +
          '<circle cx="12" cy="5" r="2"/><circle cx="12" cy="12" r="2"/><circle cx="12" cy="19" r="2"/></svg>' +
        '</span>';
    return '<div class="rdcard" data-peer="' + esc(p.id) + '" offline="' + offline + '"' +
      (offline === '1' ? ' title="离线设备"' : '') + '>' +
      '<div class="rdcard-head" style="background:' + headBg(p) + '">' +
        '<div class="rdcard-logo">' + osSvg + '</div>' +
        (name ? '<div class="rdcard-name" title="' + esc(name) + '">' + esc(name) + '</div>' : '') +
      '</div>' +
      '<div class="rdcard-bar">' +
        '<span class="rdcard-dot" style="background:' + dot + '"></span>' +
        '<span class="rdcard-id">' + esc(formatRdeskId(p.id)) + '</span>' +
        more +
      '</div></div>';
  };

  // 小图标（tile）：官方 makeChild —— 220x42，左侧 42px 平台色块 + 30px 图标，
  // 右侧上排「在线点 + 别名/ID」，下排 username@hostname（11px 灰）
  const peerTileHtml = (p) => {
    const dot = p.busy ? '#f59e0b' : p.online ? '#4caf50' : '#f5853b';
    const name = (p.username && p.hostname) ? (p.username + '@' + p.hostname)
               : (p.username || p.hostname || '');
    const alias = p.alias || formatRdeskId(p.id);
    const offline = (!p.online && !p.busy) ? '1' : '0';
    const osSvg = RD_OS_SVG[rdeskPlatformKey(p.platform)] || RD_OS_SVG['Windows'];
    const more = selMode
      ? '<span class="rdcheck' + (sel.has(p.id) ? ' on' : '') + '" data-check="' + esc(p.id) + '"></span>'
      : '<span class="rdtile-more" data-menu="' + esc(p.id) + '" title="更多操作">' +
          '<svg width="18" height="18" viewBox="0 0 24 24" fill="rgba(32,33,36,.5)">' +
          '<circle cx="12" cy="5" r="2"/><circle cx="12" cy="12" r="2"/><circle cx="12" cy="19" r="2"/></svg>' +
        '</span>';
    return '<div class="rdtile" data-peer="' + esc(p.id) + '" offline="' + offline + '">' +
      '<div class="rdtile-logo" style="background:' + headBg(p) + '">' + osSvg + '</div>' +
      '<div class="rdtile-main">' +
        '<div class="rdtile-line1">' +
          '<span class="rdtile-dot" style="background:' + dot + '"></span>' +
          '<span class="rdtile-alias">' + esc(alias) + '</span>' +
        '</div>' +
        (name ? '<div class="rdtile-line2" title="' + esc(name) + '">' + esc(name) + '</div>' : '') +
      '</div>' + more + '</div>';
  };

  const paintPeers = (wrap, list, emptyText) => {
    if (!wrap) return;
    if (!list.length) {
      // 官方空态：sentiment_very_dissatisfied 图标 + 提示文字（居中）
      wrap.innerHTML = '<div class="rdempty"><span class="rdempty-ico">' +
        String.fromCodePoint(0xE814) + '</span>' + esc(emptyText) + '</div>';
      return;
    }
    if (prefs.view === 'grid' || prefs.view === 'tile') {
      wrap.innerHTML = '<div style="display:grid;grid-template-columns:repeat(auto-fill,220px);gap:5px 10px">' +
        list.map(prefs.view === 'tile' ? peerTileHtml : peerCardHtml).join('') + '</div>';
    } else {
      // 官方列表：通栏行，右 12px、行距 6px（peers_view.dart marginOnly）
      wrap.innerHTML = '<div class="rdrows">' + list.map(peerRowHtml).join('') + '</div>';
    }

    // 深链定位：#rdesk?id=<设备ID> 打开时，滚动并高亮目标设备
    const focusId = state.rdeskFocusId;
    if (focusId) {
      let target = null;
      wrap.querySelectorAll('[data-peer]').forEach(el => {
        if (el.dataset.peer === focusId) target = el;
      });
      if (target) {
        target.scrollIntoView({ behavior: 'smooth', block: 'center' });
        target.style.background = 'rgba(37,99,235,0.10)';
        setTimeout(() => { target.style.background = ''; }, 3000);
      }
      // 定位只做一次，之后切标签不再强制跳回
      setTimeout(() => { state.rdeskFocusId = ''; }, 4000);
    }
  };

  // —— 顶部标签页：与 rdesk-web 一致（纯图标 + 悬浮提示，去掉收藏）——
  // 图标码位取自引擎 IconFont（main.dart.js 的 peer tab / 工具栏图标表）：
  //   历史 Icons.history 0xE03B / 发现 0xE248 / 地址簿 AddressBook 0xE602 /
  //   可访问的设备 DeviceGroup 0xE748（字体由 style.css 的 @font-face 引入）
  //   工具栏：搜索 0xF013D / 刷新 0xE514 / 排序 0xF01A8 / 切换标签 0xF0216
  //          视图 0xF7C4(大图标) 0xF0281(小图标) 0xF028A(列表)
  //   选择按钮用引擎资源 assets/checkbox-outline.svg（官方同款）
  const RD_TABS = [
    ['history', '历史', String.fromCodePoint(0xE03B)],
    ['discovered', '发现', String.fromCodePoint(0xE248)],
    ['addressbook', '地址簿', String.fromCodePoint(0xE602)],
    ['accessible', '可访问的设备', String.fromCodePoint(0xE748)]
  ];
  const RD_GLYPH = {
    search: String.fromCodePoint(0xF013D),
    refresh: String.fromCodePoint(0xE514),
    sort: String.fromCodePoint(0xF01A8),
    tags: String.fromCodePoint(0xF0216),
    viewGrid: String.fromCodePoint(0xF7C4),
    viewTile: String.fromCodePoint(0xF0281),
    viewList: String.fromCodePoint(0xF028A)
  };
  // 与 rdesk-web 标签栏右侧按钮逐标签一致（来源 main.dart.js 的
  // `aXL` / `brc.$0`；顺序：搜索在最左，其余依次向右）：
  //   历史=搜索+选择+切换视图；发现=搜索+刷新+切换视图+排序；
  //   地址簿=搜索+刷新+切换视图+排序+切换标签；
  //   可访问的设备=搜索+刷新+切换视图+排序
  const RD_TAB_TOOLS = {
    history: ['search', 'select', 'view'],
    discovered: ['search', 'refresh', 'view', 'sort'],
    addressbook: ['search', 'refresh', 'view', 'sort', 'tags'],
    accessible: ['search', 'refresh', 'view', 'sort']
  };
  const RD_VIEW_LABEL = { grid: '大图标', tile: '小图标', list: '列表' };
  const RD_SORT_LABEL = { id: '远程 ID', host: '远程主机', username: '用户名', status: '状态' };
  const viewGlyph = () => prefs.view === 'list' ? RD_GLYPH.viewList
    : prefs.view === 'tile' ? RD_GLYPH.viewTile : RD_GLYPH.viewGrid;

  const renderTabs = () => {
    const tabBar = panel.querySelector('#rdeskTabBtns');
    const toolsBar = panel.querySelector('#rdeskTools');
    if (!tabBar || !toolsBar) return;
    tabBar.innerHTML = RD_TABS.map(t =>
      '<button type="button" class="rdtab' + (prefs.tab === t[0] ? ' active' : '') +
      '" data-rdesk-tab="' + t[0] + '" data-tip="' + t[1] +
      '" aria-label="' + t[1] + '">' + t[2] + '</button>').join('');
    const tools = (RD_TAB_TOOLS[prefs.tab] || []).map(k => {
      if (k === 'search')
        return '<button type="button" class="rdtool" data-rdtool="search" data-tip="搜索" aria-label="搜索">' +
          RD_GLYPH.search + '</button>';
      if (k === 'refresh')
        return '<button type="button" class="rdtool" data-rdtool="refresh" data-tip="刷新" aria-label="刷新">' +
          RD_GLYPH.refresh + '</button>';
      if (k === 'sort')
        return '<button type="button" class="rdtool" data-rdtool="sort" data-tip="排序方式" aria-label="排序方式">' +
          RD_GLYPH.sort + '</button>';
      if (k === 'select')
        return '<button type="button" class="rdtool' + (selMode ? ' on' : '') +
          '" data-rdtool="select" data-tip="选择" aria-label="选择">' +
          '<span class="rdtool-mask rdtool-select"></span></button>';
      if (k === 'tags')
        return '<button type="button" class="rdtool' + (prefs.tagsPanel ? ' on' : '') +
          '" data-rdtool="tags" data-tip="切换标签" aria-label="切换标签">' +
          RD_GLYPH.tags + '</button>';
      return '<button type="button" class="rdtool" data-rdtool="view" data-tip="切换视图" aria-label="切换视图">' +
        viewGlyph() + '</button>';
    }).join('');
    toolsBar.innerHTML =
      '<span class="rdsearch-box">' +
        '<span class="rdsearch-ico">' + RD_GLYPH.search + '</span>' +
        '<input id="rdeskSearch" type="text" autocomplete="off" ' +
          'placeholder="搜索 ID / 别名 / 主机名 / 用户名">' +
        '<button type="button" class="rdsearch-clear" data-rdsearch="clear" title="关闭搜索">✕</button>' +
      '</span>' + tools;
    toolsBar.classList.toggle('searching', !!prefs.searchOpen);
    const inp = toolsBar.querySelector('#rdeskSearch');
    inp.value = prefs.search || '';
    inp.addEventListener('input', () => {
      prefs.search = inp.value; savePrefs(); applyTab();
    });
    inp.addEventListener('keydown', (e) => {
      if (e.key === 'Escape') {
        prefs.searchOpen = false; prefs.search = '';
        savePrefs(); renderTabs(); applyTab();
      }
    });
  };

  // 工具栏弹出菜单（视图三选一 / 排序四选一），样式复用卡片 ⋮ 的浮动菜单
  const closeToolMenus = () => {
    panel.querySelectorAll('[data-toolmenu]').forEach(x => x.remove());
  };
  const openToolMenu = (btn, kind) => {
    const existed = panel.querySelector('[data-toolmenu="' + kind + '"]');
    wrapAll();
    if (existed) return;
    const menu = document.createElement('div');
    menu.className = 'rdesk-float-menu';
    menu.setAttribute('data-toolmenu', kind);
    menu.style.cssText = 'position:fixed;z-index:250;background:#fff;color:#1f2937;' +
      'border:1px solid #e3e8ef;border-radius:8px;box-shadow:0 6px 20px rgba(0,0,0,.14);' +
      'min-width:168px;padding:4px 0;text-align:left';
    const choice = (icon, label, val, on) =>
      '<div class="rdmenu-item rdmenu-choice" data-settool="' + kind + '" data-val="' + val + '">' +
      (icon ? '<span class="rdmenu-ico">' + icon + '</span>' : '') +
      '<span>' + label + '</span>' + (on ? '<span class="rdmenu-check">✓</span>' : '') + '</div>';
    if (kind === 'view') {
      menu.innerHTML = '<div class="rdmenu-head">切换视图</div>' +
        choice(RD_GLYPH.viewGrid, RD_VIEW_LABEL.grid, 'grid', prefs.view === 'grid') +
        choice(RD_GLYPH.viewTile, RD_VIEW_LABEL.tile, 'tile', prefs.view === 'tile') +
        choice(RD_GLYPH.viewList, RD_VIEW_LABEL.list, 'list', prefs.view === 'list');
    } else {
      // 官方排序菜单没有图标，只有文字 + 右侧勾选
      menu.innerHTML = '<div class="rdmenu-head">排序方式</div>' +
        Object.keys(RD_SORT_LABEL).map(k =>
          choice('', RD_SORT_LABEL[k], k, prefs.sort === k)).join('');
    }
    const r = btn.getBoundingClientRect();
    const w = 168;
    menu.style.left = Math.max(8, Math.min(r.right - w, window.innerWidth - w - 8)) + 'px';
    menu.style.top = (r.bottom + 4) + 'px';
    root.appendChild(menu);
    setTimeout(() => document.addEventListener('click', function off(e) {
      if (!menu.isConnected) { document.removeEventListener('click', off); return; }
      if (menu.contains(e.target)) return;
      menu.remove();
      document.removeEventListener('click', off);
    }), 0);
  };

  // 进行中的远控会话（只在「历史」页顶部展示，没有则整块隐藏）
  const sessionsHtml = sessions.length
    ? '<div style="margin:0 0 10px">' +
      '<div class="muted" style="font-size:12px;margin-bottom:4px">进行中的远控会话</div>' +
      '<table><thead><tr><th>被控设备</th><th>主控端</th><th>开始时间</th></tr></thead><tbody>' +
      sessions.map(s => {
        const st = s.started ? new Date(s.started * 1000).toLocaleString() : '-';
        return '<tr><td><code>' + esc(s.peerId) + '</code></td><td>' +
          esc(s.requester || '-') + '</td><td>' + esc(st) + '</td></tr>';
      }).join('') + '</tbody></table></div>'
    : '';

  // —— 地址簿「切换标签」：标签筛选条（官方 hideAbTagsPanel 的对应功能）——
  const renderTagsBar = () => {
    const bar = panel.querySelector('#rdeskTagsBar');
    if (!bar) return;
    if (prefs.tab !== 'addressbook' || !prefs.tagsPanel) { bar.innerHTML = ''; return; }
    const tags = [];
    abPeers.forEach(p => (p.tags || []).forEach(t => {
      if (tags.indexOf(t) < 0) tags.push(t);
    }));
    tags.sort();
    const hasUntagged = abPeers.some(p => !(p.tags || []).length);
    if (!tags.length) { bar.innerHTML = ''; return; }
    const chip = (val, label, on) =>
      '<button type="button" class="rdtag' + (on ? ' on' : '') + '" data-rdtag="' +
      esc(val) + '">' + esc(label) + '</button>';
    bar.innerHTML = '<div class="rdtags">' +
      chip('', '全部', !prefs.tagFilter) +
      tags.map(t => chip(t, t, prefs.tagFilter === t)).join('') +
      (hasUntagged ? chip('__untagged__', '未标记', prefs.tagFilter === '__untagged__') : '') +
      '</div>';
  };

  // —— 历史多选：与官方 multiSelectionMode 一致（⋮ 位置换成复选框）——
  const renderSelBar = () => {
    const bar = panel.querySelector('#rdeskSelBar');
    if (!bar) return;
    if (!selMode) { bar.innerHTML = ''; return; }
    const n = sel.size;
    bar.innerHTML = '<div class="rdselbar">' +
      '<span class="rdsel-count">已选 ' + n + ' 个</span>' +
      '<button type="button" class="rdsel-btn" data-rdsel="connect"' + (n === 1 ? '' : ' disabled') + '>连接</button>' +
      '<button type="button" class="rdsel-btn" data-rdsel="file"' + (n === 1 ? '' : ' disabled') + '>传输文件</button>' +
      '<button type="button" class="rdsel-btn danger" data-rdsel="delete"' + (n ? '' : ' disabled') + '>删除</button>' +
      '<span class="rdsel-sp"></span>' +
      '<button type="button" class="rdsel-btn" data-rdsel="all">全选</button>' +
      '<button type="button" class="rdsel-btn" data-rdsel="cancel">取消</button>' +
      '</div>';
  };
  const refreshSelUi = () => {
    panel.querySelectorAll('[data-check]').forEach(el => {
      el.classList.toggle('on', sel.has(el.dataset.check));
    });
    renderSelBar();
  };
  const toggleSel = (id) => {
    if (sel.has(id)) sel.delete(id); else sel.add(id);
    refreshSelUi();
  };

  // 搜索/排序/视图/标签切换只重画当前页，保住搜索框焦点
  const applyTab = () => {
    const body = panel.querySelector('#rdeskTabBody');
    if (!body) return;
    // 选择只在历史标签可用，切走后自动退出
    if (prefs.tab !== 'history' && selMode) { selMode = false; sel.clear(); }
    let list, empty;
    if (prefs.tab === 'discovered') {
      list = filteredList(peers.filter(p => p.online || p.busy));
      empty = '当前没有在线设备（客户端启动并连上本服务器后会出现在这里）';
    } else if (prefs.tab === 'addressbook') {
      list = filteredList(abPeers);
      const tf = prefs.tagFilter || '';
      if (tf) {
        list = list.filter(p => tf === '__untagged__'
          ? !(p.tags || []).length : (p.tags || []).indexOf(tf) >= 0);
      }
      empty = tf ? '该标签下没有设备'
        : '地址簿为空（在 RustDesk 客户端登录并同步地址簿后自动出现）';
    } else if (prefs.tab === 'accessible') {
      list = filteredList(peers);
      empty = '暂无设备注册（客户端填好 ID 服务器并启动后自动出现）';
    } else {
      // 官方「最近」不参与排序菜单，固定按最近活动倒序
      const kw = (prefs.search || '').trim().toLowerCase();
      list = historyPeers.filter(p =>
        (!prefs.mine || (p.owner && p.owner === me)) && matchKw(p, kw))
        .sort((a, b) => (stampActive(b) - stampActive(a)) ||
          String(a.alias || a.id).localeCompare(String(b.alias || b.id)));
      empty = '暂无历史设备（在 RustDesk 客户端连接过的设备会自动出现在这里）';
    }
    lastList = list;
    renderTagsBar();
    renderSelBar();
    body.innerHTML = (prefs.tab === 'history' ? sessionsHtml : '') +
      '<div id="rdeskListWrap"></div>';
    paintPeers(body.querySelector('#rdeskListWrap'), list, empty);
  };

  // —— 事件委托：整个 rdeskRoot 内一次性生效，不怕局部重绘 ——
  const root = panel.querySelector('#rdeskRoot');
  root.addEventListener('click', async (ev) => {
    const t = ev.target;
    const menuBtn = t.closest('[data-menu]');
    if (menuBtn) {
      ev.stopPropagation();
      const id = menuBtn.dataset.menu;
      wrapAll();
      const mp = root.querySelector('[data-menupanel="' + id + '"]');
      if (mp) { mp.style.display = mp.style.display === 'none' ? 'block' : 'none'; return; }
      // 卡片上的 ⋮：卡片 overflow:hidden，用 fixed 浮动菜单复用同一套 menuit 事件
      const fm = document.createElement('div');
      fm.className = 'rdesk-float-menu';
      fm.setAttribute('data-menupanel', id);
      fm.style.cssText = 'position:fixed;z-index:200;background:#fff;color:#1f2937;' +
        'border:1px solid #e3e8ef;border-radius:8px;box-shadow:0 6px 20px rgba(0,0,0,.14);' +
        'min-width:170px;padding:6px 0;text-align:left';
      // 与 rdesk-web 卡片 ⋮ 菜单一致：
      //   连接 / 传输文件 / 查看摄像头 / 终端 /（Windows）终端（以管理员）/ 重命名
      //   /（分隔线）删除（官方 _removeAction：红色，带确认框）
      const peer = findPeer(id);
      const isWin = (peer.platform || 'Windows') === 'Windows';
      const mi = (act, label) =>
        '<div class="rdmenu-item" data-menuit="' + act + '" data-mid="' + esc(id) + '">' + label + '</div>';
      fm.innerHTML =
        mi('connect', '连接') +
        mi('file', '传输文件') +
        mi('camera', '查看摄像头') +
        mi('terminal', '终端') +
        (isWin ? mi('terminal-admin', '终端（以管理员）') : '') +
        '<div class="rdmenu-sep"></div>' +
        mi('rename', '重命名') +
        '<div class="rdmenu-sep"></div>' +
        '<div class="rdmenu-item rdmenu-danger" data-menuit="delete" data-mid="' + esc(id) + '">删除</div>';
      const r = menuBtn.getBoundingClientRect();
      fm.style.left = Math.max(8, Math.min(r.left, window.innerWidth - 170)) + 'px';
      fm.style.top = Math.min(r.bottom + 4, window.innerHeight - 90) + 'px';
      root.appendChild(fm);
      setTimeout(() => document.addEventListener('click', function off(e) {
        if (fm.contains(e.target)) return;
        fm.remove();
        document.removeEventListener('click', off);
      }), 0);
      return;
    }
    const menuit = t.closest('[data-menuit]');
    if (menuit) {
      const it = menuit.dataset.menuit, id = menuit.dataset.mid;
      wrapAll();
      if (it === 'connect') return openRD(id, 'connect');
      if (it === 'file') return openRD(id, 'file');
      if (it === 'camera') return openRD(id, 'camera');
      if (it === 'terminal') return openRD(id, 'terminal');
      if (it === 'terminal-admin') return openRD(id, 'terminal-admin');
      if (it === 'copyid') {
        try { await navigator.clipboard.writeText(id); notify('已复制 ID ' + id); }
        catch (e) { await modalPrompt('设备 ID', id); }
        return;
      }
      if (it === 'alias' || it === 'rename') {
        const cur = findPeer(id).alias || '';
        const v = await modalPrompt('别名 / 备注（留空清除）', cur);
        if (v === null) return;
        const alias = v.trim();
        const registered = peers.some(p => p.id === id);
        const inHistory = historyPeers.some(p => p.id === id);
        if (registered) {
          try {
            await api('/api/rdesk/alias', { method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ id: id, alias: alias }) });
          } catch (e) { alert('保存别名失败：' + e.message); return; }
        } else if (inHistory) {
          // 只存在于官方历史的设备：把别名写回 IndexedDB wc-peers，与 rdesk-web 同步
          const ok = await saveRdeskHistoryAlias(id, alias);
          if (!ok) notify('浏览器未允许写入历史库，别名仅在本次页面内生效');
        } else {
          notify('该设备来自官方地址簿，请在 RustDesk 客户端里修改别名');
          return;
        }
        peers.forEach(p => { if (p.id === id) p.alias = alias; });
        historyPeers.forEach(p => { if (p.id === id) p.alias = alias; });
        abPeers.forEach(p => { if (p.id === id) p.alias = alias; });
        applyTab();
        return;
      }
      // 官方 _removeAction：红色「删除」+ 确认框，按设备所在标签走各自删除路径
      if (it === 'delete') {
        const peer = findPeer(id);
        const label = peer.alias || id;
        const inAb = abPeers.some(p => p.id === id);
        const inHistory = historyPeers.some(p => p.id === id);
        if (inAb) {
          if (!confirm('从地址簿删除 "' + label + '"？')) return;
          try {
            await api('/api/rdesk/addressbook/delete', { method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ ids: [id] }) });
          } catch (e) { alert('删除失败：' + e.message); return; }
        } else if (inHistory) {
          // 只存在于本地历史的设备：从官方 IndexedDB wc-peers 移除
          if (!confirm('从历史记录删除 "' + label + '"？')) return;
          const ok = await saveRdeskHistoryDelete([id]);
          if (!ok) { notify('删除失败：浏览器未允许写入历史库'); return; }
        } else {
          if (!confirm('从服务器删除设备 "' + label + '"？\n（免密凭据一并清除；设备重新上线会自动重新注册）')) return;
          try {
            await api('/api/rdesk/peers/delete', { method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ ids: [id] }) });
          } catch (e) { alert('删除失败：' + e.message); return; }
        }
        try { await renderRdesk(panel); } catch (e) { notify('刷新失败：' + e.message); }
        return;
      }
      if (it === 'owner') {
        const cur = (peers.find(p => p.id === id) || {}).owner || '';
        const v = await modalPrompt('绑定 Linas 用户名（留空解绑）', cur);
        if (v === null) return;
        try {
          await api('/api/rdesk/owner', { method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ id: id, owner: v.trim() }) });
          peers.forEach(p => { if (p.id === id) p.owner = v.trim(); });
          historyPeers.forEach(p => { if (p.id === id) p.owner = v.trim(); });
          abPeers.forEach(p => { if (p.id === id) p.owner = v.trim(); });
          applyTab();
        } catch (e) { alert('绑定失败：' + e.message); }
        return;
      }
    }
    const tabBtn = t.closest('[data-rdesk-tab]');
    if (tabBtn) {
      closeToolMenus();
      const next = tabBtn.dataset.rdeskTab;
      if (next !== 'history') { selMode = false; sel.clear(); }
      prefs.tab = next; savePrefs(); renderTabs(); applyTab();
      return;
    }
    // 多选
    const checkEl = t.closest('[data-check]');
    if (checkEl) {
      ev.stopPropagation();
      toggleSel(checkEl.dataset.check);
      return;
    }
    const selAct = t.closest('[data-rdsel]');
    if (selAct) {
      const act = selAct.dataset.rdsel;
      if (act === 'connect' || act === 'file') {
        if (sel.size !== 1) return;
        openRD(Array.from(sel)[0], act === 'connect' ? 'connect' : 'file');
        return;
      }
      if (act === 'delete') {
        if (!sel.size) return;
        if (!confirm('从本地历史中移除选中的 ' + sel.size + ' 个设备？')) return;
        const ok = await saveRdeskHistoryDelete(Array.from(sel));
        if (!ok) { notify('删除失败：浏览器未允许写入历史库'); return; }
        selMode = false; sel.clear();
        try { await renderRdesk(panel); } catch (e) { notify('刷新失败：' + e.message); }
        return;
      }
      if (act === 'all') {
        lastList.forEach(p => sel.add(p.id));
        refreshSelUi();
        return;
      }
      if (act === 'cancel') {
        selMode = false; sel.clear(); renderTabs(); applyTab();
        return;
      }
      return;
    }
    // 地址簿标签筛选
    const tagBtn = t.closest('[data-rdtag]');
    if (tagBtn) {
      prefs.tagFilter = tagBtn.dataset.rdtag || '';
      savePrefs(); applyTab();
      return;
    }
    // 搜索框关闭按钮
    if (t.closest('[data-rdsearch="clear"]')) {
      prefs.search = ''; prefs.searchOpen = false;
      savePrefs(); renderTabs(); applyTab();
      return;
    }
    const toolBtn = t.closest('[data-rdtool]');
    if (toolBtn) {
      const kind = toolBtn.dataset.rdtool;
      if (kind === 'refresh') {
        wrapAll();
        try { await renderRdesk(panel); } catch (e) { notify('刷新失败：' + e.message); }
        return;
      }
      if (kind === 'search') {
        prefs.searchOpen = !prefs.searchOpen;
        if (!prefs.searchOpen) prefs.search = '';
        savePrefs(); renderTabs(); applyTab();
        if (prefs.searchOpen) {
          const inp = panel.querySelector('#rdeskSearch');
          if (inp) inp.focus();
        }
        return;
      }
      if (kind === 'select') {
        selMode = !selMode;
        sel.clear();
        renderTabs(); applyTab();
        return;
      }
      if (kind === 'tags') {
        prefs.tagsPanel = !prefs.tagsPanel;
        if (!prefs.tagsPanel) prefs.tagFilter = '';
        savePrefs(); renderTabs(); applyTab();
        return;
      }
      openToolMenu(toolBtn, kind);
      return;
    }
    const setTool = t.closest('[data-settool]');
    if (setTool) {
      const kind = setTool.dataset.settool, val = setTool.dataset.val;
      wrapAll();
      if (kind === 'view') prefs.view = val; else prefs.sort = val;
      savePrefs();
      renderTabs();
      applyTab();
      return;
    }
    const openBtn = t.closest('[data-rdesk-open]');
    if (openBtn) {
      if (openBtn.disabled) return;
      openRD(openBtn.dataset.mid, openBtn.dataset.rdeskOpen);
      return;
    }
    if (t.closest('#rdeskCfgBtn')) openRdeskServiceDialog();
    // 卡片/行主体点击 = 远程连接（多选模式下 = 切换选中；菜单/按钮/输入框除外）
    const card = t.closest('.rdcard, .rdtile, .rdrow');
    if (card
        && !t.closest('[data-rdesk-open]')
        && !t.closest('[data-menu]')
        && !t.closest('[data-menupanel]')
        && !t.closest('button')
        && !t.closest('input')) {
      const mid = card.dataset.peer
                  || card.querySelector('[data-rdesk-open="connect"]')?.dataset.mid
                  || card.querySelector('[data-menu]')?.dataset.menu;
      if (!mid) return;
      if (selMode) { toggleSel(mid); return; }
      if (card.getAttribute('offline') !== '1') openRD(mid, 'connect');
    }
  });
  root.addEventListener('change', async (ev) => {
    const t = ev.target;
    if (t.dataset && t.dataset.ownerId) {
      const id = t.dataset.ownerId;
      try {
        await api('/api/rdesk/owner', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: id, owner: t.value.trim() }) });
        peers.forEach(p => { if (p.id === id) p.owner = t.value.trim(); });
        applyTab();
      } catch (e) { alert('绑定失败：' + e.message); }
    }
  });
  const dirInp = root.querySelector('#rdeskDirectId');
  const fmtId = (v) => formatRdeskId(v.replace(/\D/g, '').slice(0, 12));
  // 官方：清除按钮只在有输入时出现（bhC 里 e = text.isEmpty 驱动 Offstage）
  const syncClearBtn = () => {
    const f = root.querySelector('#rdeskConnField');
    if (f) f.classList.toggle('has-text', dirInp.value.length > 0);
  };
  dirInp.addEventListener('input', () => { dirInp.value = fmtId(dirInp.value); syncClearBtn(); });
  dirInp.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') {
      const id = dirInp.value.replace(/\s/g, '');
      if (id) openRD(id, 'connect');
    }
  });
  root.querySelector('#rdeskDirectClear').onclick = () => {
    dirInp.value = ''; syncClearBtn(); dirInp.focus();
  };
  root.querySelector('#rdeskDirectGo').onclick = () => {
    const id = dirInp.value.replace(/\s/g, '');
    if (id) openRD(id, 'connect');
  };

  function wrapAll() {
    root.querySelectorAll('[data-menupanel]').forEach(x => { x.style.display = 'none'; });
    root.querySelectorAll('.rdesk-float-menu').forEach(x => x.remove());
  }

  // 深链 #rdesk?id=<ID>：自动切到包含该设备的标签页（优先可访问的设备）
  if (state.rdeskFocusId) {
    const fid = state.rdeskFocusId;
    if (peers.some(p => p.id === fid)) prefs.tab = 'accessible';
    else if (abPeers.some(p => p.id === fid)) prefs.tab = 'addressbook';
    else if (historyPeers.some(p => p.id === fid)) prefs.tab = 'history';
  }

  renderTabs();
  applyTab();
}

async function renderUsers(panel, promise) {
  const users = await promise;
  let groups = [];
  try { groups = await (await api('/api/groups')).json(); } catch (e) { groups = []; }
  let html = '<div class="toolbar">' +
    '<button id="newUser">新建用户</button> ' +
    '<button id="newGroup">新建组</button> ' +
    '<button id="featurePerms">功能权限</button></div>';
  html += '<h3>用户组</h3><table><thead><tr><th>组名</th><th>说明</th><th>用户数</th>' +
    '<th>默认</th><th></th></tr></thead><tbody>';
  for (const g of groups) {
    html += `<tr><td>${esc(g.name)}</td><td>${esc(g.description || '')}</td>` +
      `<td>${g.users || 0}</td><td>${g.isDefault ? '是' : '否'}</td>` +
      `<td>${(g.name === 'admin' || g.name === 'user') ? '<span class="muted">系统组</span>' :
        `<button data-del-group="${esc(g.name)}">删除</button>`}</td></tr>`;
  }
  html += '</tbody></table>';
  html += '<h3>用户</h3><table><thead><tr><th>ID</th><th>用户名</th><th>组</th>' +
    '<th>私人空间配额</th><th>上传限速</th><th>下载限速</th><th>操作</th></tr></thead><tbody>';
  for (const u of users) {
    const quota = Number(u.quota || 0);
    const quotaText = quota > 0 ? humanSize(quota) : '不限';
    const speedText = (v) => Number(v || 0) > 0 ? Number(v) + ' KB/s' : '不限';
    html += `<tr><td>${u.id}</td><td>${esc(u.name)}</td><td>${esc(u.role)}</td>` +
      `<td data-quota-of="${esc(u.name)}">${quotaText}</td>` +
      `<td>${speedText(u.uploadKbps)}</td>` +
      `<td>${speedText(u.downloadKbps)}</td>` +
      `<td><button data-set-group="${esc(u.name)}">改组</button> ` +
      `<button data-set-quota="${esc(u.name)}">设置配额</button> ` +
      `<button data-set-limits="${esc(u.name)}">限速</button> ` +
      `${u.name === 'admin' ? '' : `<button data-del-user="${esc(u.name)}">删除</button>`}</td></tr>`;
  }
  panel.innerHTML = html + '</tbody></table>';
  const groupNames = groups.map(g => g.name);

  panel.querySelector('#newGroup').onclick = async () => {
    const values = await openFormDialog('新建用户组', [
      { key: 'name', label: '组名称', placeholder: '字母/数字/下划线/中划线' },
      { key: 'desc', label: '组说明', placeholder: '选填' },
    ], {
      validate: (v) => v.name.trim() ? '' : '组名称不能为空',
      okText: '创建',
    });
    if (!values) return;
    try { await api('/api/groups', { method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name: values.name.trim(), description: values.desc }) }); }
    catch (e) { notify('创建组失败：' + e); return; }
    loadTab('users');
  };
  panel.querySelectorAll('[data-del-group]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.delGroup;
      if (!(await modalConfirm('删除组 ' + name + '？（组内不能有用户）', { danger: true }))) return;
      try { await api('/api/groups?name=' + encodeURIComponent(name), { method: 'DELETE' }); }
      catch (e) { notify('删除组失败：' + e); return; }
      loadTab('users');
    };
  });
  panel.querySelector('#newUser').onclick = async () => {
    const values = await openFormDialog('新建用户', [
      { key: 'username', label: '用户名',
        placeholder: '字母/数字/下划线/中划线/点' },
      { key: 'password', label: '初始口令', type: 'password',
        placeholder: '必填；无复杂度限制',
        hint: '口令只要求非空（复杂度校验已移除）' },
      { key: 'role', label: '用户组', type: 'select',
        value: groupNames.includes('user') ? 'user' : (groupNames[0] || 'user'),
        options: groupNames.map(g => ({ v: g, label: g === 'user' ? g + '（普通用户）' : g })) },
    ], {
      validate: (v) => {
        if (!v.username.trim()) return '用户名不能为空';
        if (!v.password) return '初始口令不能为空';
        return '';
      },
    });
    if (!values) return;
    try { await api('/api/users', { method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ username: values.username.trim(),
                             password: values.password, role: values.role }) }); }
    catch (e) { notify('创建用户失败：' + e); return; }
    loadTab('users');
  };
  panel.querySelectorAll('[data-set-group]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.setGroup;
      const old = (users.find(u => u.name === name) || {}).role || 'user';
      const values = await openFormDialog('修改用户组：' + name, [
        { key: 'role', label: '所属组', type: 'select', value: old,
          options: groupNames.map(g => ({ v: g, label: g === 'user' ? g + '（普通用户）' : g })) },
      ], { okText: '保存' });
      if (!values || values.role === old) return;
      if (!groupNames.includes(values.role)) { notify('组不存在'); return; }
      try { await api('/api/users/role', { method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ username: name, role: values.role }) }); }
      catch (e) { notify('改组失败：' + e); return; }
      loadTab('users');
    };
  });
  panel.querySelectorAll('[data-del-user]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.delUser;
      if (!(await modalConfirm('删除用户 ' + name + '？', { danger: true }))) return;
      try { await api('/api/users?name=' + encodeURIComponent(name), { method: 'DELETE' }); }
      catch (e) { notify('删除失败：' + e); return; }
      loadTab('users');
    };
  });
  // 重置口令（管理员）：只改 Linas 用户表，同步更新 SMB 的 ntHash，不改 Linux 系统口令
  panel.querySelectorAll('[data-reset-pwd]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.resetPwd;
      const values = await openFormDialog('重置口令：' + name, [
        { key: 'password', label: '新口令', type: 'password', placeholder: '不能为空' },
        { key: 'password2', label: '确认新口令', type: 'password', placeholder: '再输入一次' },
      ], {
        validate: (v) => {
          if (!v.password) return '新口令不能为空';
          if (v.password !== v.password2) return '两次输入的口令不一致';
          return '';
        },
        okText: '重置',
      });
      if (!values) return;
      try {
        await api('/api/users/password', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ username: name, password: values.password }) });
      } catch (e) { notify('重置失败：' + e); return; }
      notify('已重置 ' + name + ' 的口令（Web/SMB/FTP 同步生效，Linux 口令不变）');
    };
  });

  panel.querySelector('#featurePerms').onclick = () => openFeaturePermissions();

  // 设置配额：先看当前用量，再让管理员输入（单位 GB，支持小数）
  panel.querySelectorAll('[data-set-quota]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.setQuota;
      let used = 0;
      let quota = 0;
      try {
        const u = await (await api('/api/users/usage?username=' + encodeURIComponent(name))).json();
        used = Number(u.used || 0);
        quota = Number(u.quota || 0);
      } catch (e) { /* 用量查询失败：仍允许设置 */ }
      const cur = quota > 0 ? (quota / 1073741824).toFixed(2) : '0';
      const input = await modalPrompt('设置 ' + name + ' 的私人空间配额（单位 GB，0 = 不限）\n'
        + '仅统计「我的网盘」与私人相册，不含共享目录。\n'
        + '当前已用：' + humanSize(used) + '\n当前配额：' + (quota > 0 ? humanSize(quota) : '不限'), cur);
      if (input === null) return;
      const gb = Number(input);
      if (!isFinite(gb) || gb < 0) { notify('请输入不小于 0 的数字（GB）'); return; }
      const bytes = Math.round(gb * 1073741824);
      try {
        await api('/api/users/quota', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ username: name, quota: bytes }) });
      } catch (e) { notify('设置失败：' + e); return; }
      loadTab('users');
    };
  });

  // 设置限速：上传/下载各一个数字（KB/s，0 = 不限）
  panel.querySelectorAll('[data-set-limits]').forEach(btn => {
    btn.onclick = async () => {
      const name = btn.dataset.setLimits;
      const cur = users.find(u => u.name === name) || {};
      const values = await openFormDialog('设置限速：' + name, [
        { key: 'up', label: '上传限速（KB/s，0 = 不限）', type: 'number',
          value: String(Number(cur.uploadKbps || 0)) },
        { key: 'down', label: '下载限速（KB/s，0 = 不限）', type: 'number',
          value: String(Number(cur.downloadKbps || 0)) },
      ], { okText: '保存' });
      if (!values) return;
      const uploadKbps = parseInt(values.up, 10);
      const downloadKbps = parseInt(values.down, 10);
      if (!isFinite(uploadKbps) || uploadKbps < 0 || !isFinite(downloadKbps) || downloadKbps < 0) {
        notify('请输入不小于 0 的整数（KB/s）');
        return;
      }
      try {
        await api('/api/users/limits', { method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ username: name, uploadKbps, downloadKbps }) });
      } catch (e) { notify('设置限速失败：' + e); return; }
      loadTab('users');
    };
  });
}

$('loginForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  $('loginError').textContent = '';
  if (state.bootstrap) {
    const pwd = $('password').value;
    if (pwd !== $('password2').value) {
      $('loginError').textContent = '两次输入的口令不一致';
      return;
    }
    try {
      const res = await fetch('/api/bootstrap', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ username: $('username').value, password: pwd })
      });
      if (!res.ok) {
        const body = await res.json().catch(() => ({}));
        throw new Error(body.error || ('设置失败（HTTP ' + res.status + '）'));
      }
      state.bootstrap = false;
      await login($('username').value, pwd);
      showMain();
    } catch (err) {
      $('loginError').textContent = err.message;
    }
    return;
  }
  try {
    await login($('username').value, $('password').value);
    showMain();
  } catch (err) {
    $('loginError').textContent = err.message;
  }
});

$('logoutBtn').addEventListener('click', logout);
$('themeBtn').addEventListener('click', openThemeDialog);
const shellEl = $('mainView');
if (shellEl) shellEl.addEventListener('click', (e) => {
  if (window.innerWidth <= 900 && shellEl.classList.contains('sidebar-open')
      && e.target === shellEl)
    shellEl.classList.remove('sidebar-open');
});
const sidebarToggleBtn = $('sidebarToggle');
if (sidebarToggleBtn) sidebarToggleBtn.addEventListener('click', () => {
  const shell = $('mainView');
  if (!shell) return;
  if (window.innerWidth <= 900) {
    shell.classList.remove('sidebar-hidden');
    shell.classList.toggle('sidebar-open');
  } else {
    shell.classList.remove('sidebar-open');
    shell.classList.toggle('sidebar-hidden');
  }
  sidebarToggleBtn.setAttribute('aria-expanded',
    String(!shell.classList.contains('sidebar-hidden')
           && !(window.innerWidth <= 900 && !shell.classList.contains('sidebar-open'))));
});
if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
  window.addEventListener('resize', () => {
    const shell = $('mainView');
    if (!shell) return;
    if (window.innerWidth > 900) shell.classList.remove('sidebar-open');
    else shell.classList.remove('sidebar-hidden');
  });
}

/**
 * 媒体图片用短时票据（ticket）放在 URL 里：票据过期或服务重启后，
 * 已渲染的 <img> 会拿到 401。这里捕获一次错误、续期票据后重试一次。
 * 重试后仍失败（如封面文件已不存在）→ 影视/音乐卡片换成 ♪ 占位图，
 * 避免留下破图图标或错位的卡片高度。
 */
document.addEventListener('error', async (e) => {
  const el = e.target;
  if (!el || el.tagName !== 'IMG') return;
  const src = el.getAttribute('src') || '';
  if (!src.includes('ticket=') || el.dataset.ticketRetry === '1') {
    if (el.closest && el.closest('.vcard')) {
      const ph = document.createElement('div');
      ph.className = 'noimg';
      ph.textContent = '♪';
      el.replaceWith(ph);
    }
    return;
  }
  el.dataset.ticketRetry = '1';
  await refreshTicket();
  if (!state.ticket) return;
  el.src = src.replace(/ticket=[^&]*/, 'ticket=' + encodeURIComponent(state.ticket));
}, true);
applyTheme(currentTheme(), false);   // 首屏主题已由 theme-init.js 设置，这里同步按钮/强调色
initDropUpload();
document.addEventListener('keydown', handleShortcut);

// bfcache：页面进入后退/前进缓存前主动断开 WS，恢复时刷新票据并重连。
window.addEventListener('pagehide', (e) => {
  if (!e.persisted) return;
  wsSuspended = true;
  disconnectWS();
});
window.addEventListener('pageshow', (e) => {
  if (!e.persisted) return;
  wsSuspended = false;
  if (state.token || state.ticket)
    refreshTicket().then(connectWS).catch(connectWS);
});
// 移动端切后台/回来：没有连接时补一次（票据可能已过期）
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState !== 'visible' || ws || wsSuspended) return;
  if (!state.token && !state.ticket) return;
  refreshTicket().then(connectWS).catch(connectWS);
});

/*==================== 个人资料 / 修改密码 ====================*/

async function loadProfile() {
  try {
    const p = await (await api('/api/profile')).json();
    state.user = p.username;
    state.role = p.role || state.role;      // 以服务端为准
    $('userName').textContent = p.username
      + (isAdmin() ? '（管理员）' : '');
  } catch (e) {
    $('userName').textContent = '';
  }
}

function openPasswordDialog() {
  let dlg = document.getElementById('pwdDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'pwdDialog';
    dlg.className = 'modal';
    dlg.innerHTML =
      '<div class="modal-box">' +
      '<h3>修改密码</h3>' +
      '<label>原密码<input id="pwdOld" type="password" autocomplete="current-password"></label>' +
      '<label>新密码<input id="pwdNew" type="password" autocomplete="new-password"></label>' +
      '<label>确认新密码<input id="pwdNew2" type="password" autocomplete="new-password"></label>' +
      '<p class="muted" id="pwdHint"></p>' +
      '<div class="modal-actions"><button id="pwdCancel">取消</button>' +
      '<button id="pwdOk" class="primary">确定</button></div>' +
      '</div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#pwdCancel').onclick = () => { dlg.style.display = 'none'; };
  }
  dlg.style.display = 'flex';
  dlg.querySelector('#pwdOld').value = '';
  dlg.querySelector('#pwdNew').value = '';
  dlg.querySelector('#pwdNew2').value = '';
  dlg.querySelector('#pwdHint').textContent = '';
  dlg.querySelector('#pwdOk').onclick = async () => {
    const hint = dlg.querySelector('#pwdHint');
    const oldPwd = dlg.querySelector('#pwdOld').value;
    const newPwd = dlg.querySelector('#pwdNew').value;
    const again = dlg.querySelector('#pwdNew2').value;
    if (!oldPwd || !newPwd) { hint.textContent = '请填写原密码与新密码'; return; }
    if (newPwd !== again) { hint.textContent = '两次输入的新密码不一致'; return; }
    try {
      const res = await api('/api/password', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ oldPassword: oldPwd, newPassword: newPwd })
      });
      if (!res.ok) {
        const body = await res.json().catch(() => ({}));
        hint.textContent = body.error || ('修改失败（HTTP ' + res.status + '）');
        return;
      }
      dlg.style.display = 'none';
      notify('密码已修改');
    } catch (e) {
      hint.textContent = '修改失败：' + e;
    }
  };
}

$('pwdBtn').addEventListener('click', openPasswordDialog);
$('secBtn').addEventListener('click', openSecurityDialog);

/*==================== 安全设置（会话 / API Token / 2FA） ====================*/

async function openSecurityDialog(tab = 'sessions') {
  let dlg = document.getElementById('secDialog');
  if (!dlg) {
    dlg = document.createElement('div');
    dlg.id = 'secDialog';
    dlg.className = 'modal';
    dlg.innerHTML = '<div class="modal-box wide"><h3>安全设置</h3>' +
      '<div class="row" id="secTabs">' +
      '<button data-sec="sessions">登录会话</button>' +
      '<button data-sec="tokens">API Token</button>' +
      '<button data-sec="2fa">两步验证</button></div>' +
      '<div id="secBody" class="link-list"></div>' +
      '<div class="modal-actions"><button id="secClose">关闭</button></div></div>';
    document.body.appendChild(dlg);
    dlg.onclick = (e) => { if (e.target === dlg) dlg.style.display = 'none'; };
    dlg.querySelector('#secClose').onclick = () => { dlg.style.display = 'none'; };
    dlg.querySelectorAll('[data-sec]').forEach(b => b.onclick = () => renderSecurity(b.dataset.sec));
  }
  dlg.style.display = 'flex';
  renderSecurity(tab);
}

async function renderSecurity(tab) {
  const body = document.getElementById('secBody');
  if (!body) return;
  document.querySelectorAll('[data-sec]').forEach(b =>
    b.classList.toggle('active', b.dataset.sec === tab));
  body.innerHTML = '<p class="muted">加载中…</p>';
  try {
    if (tab === 'sessions') {
      const rows = await (await api('/api/sessions')).json();
      let html = '<table><thead><tr><th>用户</th><th>来源</th><th>最近活动</th><th>过期</th><th></th></tr></thead><tbody>';
      for (const s of rows) {
        html += `<tr><td>${esc(s.user)}${s.current ? '（当前）' : ''}</td><td>${esc(s.ip || '-')}</td>` +
          `<td>${s.lastSeenAt ? fmtTime(s.lastSeenAt) : '-'}</td>` +
          `<td>${s.expiresAt ? fmtTime(s.expiresAt) : '-'}</td>` +
          `<td><button data-kick="${s.id}">退出该会话</button></td></tr>`;
      }
      body.innerHTML = html + '</tbody></table>';
      body.querySelectorAll('[data-kick]').forEach(b => b.onclick = async () => {
        if (!(await modalConfirm('终止该登录会话？', { danger: true, okText: '终止' }))) return;
        try { await api('/api/sessions?id=' + b.dataset.kick, { method: 'DELETE' }); }
        catch (e) { notify('失败：' + e); }
        renderSecurity('sessions');
      });
    } else if (tab === 'tokens') {
      const rows = await (await api('/api/api-tokens')).json();
      let html = '<div class="row"><button id="tokNew">新建 Token</button>' +
        '<span class="muted">只读 Token 仅允许 GET 接口；令牌只在创建时显示一次</span></div>';
      html += '<table><thead><tr><th>名称</th><th>用户</th><th>范围</th><th>前缀</th><th>最近使用</th><th></th></tr></thead><tbody>';
      for (const t of rows) {
        html += `<tr><td>${esc(t.name)}</td><td>${esc(t.user)}</td><td>${t.scope === 'read' ? '只读' : '完整'}</td>` +
          `<td><code>${esc(t.prefix)}…</code></td>` +
          `<td>${t.lastUsedAt ? fmtTime(t.lastUsedAt) : '未使用'}</td>` +
          `<td><button data-tokdel="${t.id}">撤销</button></td></tr>`;
      }
      body.innerHTML = html + '</tbody></table>';
      const create = body.querySelector('#tokNew');
      if (create) create.onclick = async () => {
        const values = await openFormDialog('新建 API Token', [
          { key: 'name', label: 'Token 名称', value: '', placeholder: '如 tv-client' },
          { key: 'scope', label: '权限', type: 'select', value: 'read',
            options: [{ v: 'read', label: '只读（仅 GET）' }, { v: 'full', label: '完整权限' }] },
          { key: 'days', label: '有效期（天，0 = 永久）', type: 'number', value: '30' },
        ], { okText: '创建',
             validate: (v) => v.name.trim() ? '' : 'Token 名称不能为空' });
        if (!values) return;
        try {
          const r = await (await api('/api/api-tokens', { method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ name: values.name.trim(), scope: values.scope,
                                   expiresSec: (parseInt(values.days, 10) || 0) * 86400 }) })).json();
          await modalPrompt('请立即保存该 Token（只显示一次）：', r.token, { title: 'Token' });
        } catch (e) { notify('创建失败：' + e); }
        renderSecurity('tokens');
      };
      body.querySelectorAll('[data-tokdel]').forEach(b => b.onclick = async () => {
        if (!(await modalConfirm('撤销该 Token？使用它的客户端会立即失效。', { danger: true, okText: '撤销' }))) return;
        try { await api('/api/api-tokens?id=' + b.dataset.tokdel, { method: 'DELETE' }); }
        catch (e) { notify('失败：' + e); }
        renderSecurity('tokens');
      });
    } else {
      const st = await (await api('/api/2fa/status', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: '{}' })).json();
      if (!st.enabled) {
        body.innerHTML = '<p class="muted">未启用。启用后登录需要输入验证器 App 的 6 位验证码。</p>' +
          '<div class="row"><button id="tfSetup">获取密钥并启用</button></div><div id="tfBox"></div>';
        body.querySelector('#tfSetup').onclick = async () => {
          const r = await (await api('/api/2fa/setup', { method: 'POST',
            headers: { 'Content-Type': 'application/json' }, body: '{}' })).json();
          const box = body.querySelector('#tfBox');
          box.innerHTML = `<p>在验证器 App 中添加以下密钥（Base32）：</p><p><code>${esc(r.secret)}</code></p>` +
            `<p class="muted">或使用链接：<code>${esc(r.otpauth)}</code></p>` +
            '<p><input id="tfCode" maxlength="6" placeholder="输入 6 位验证码"> ' +
            '<button id="tfEnable">确认启用</button></p>';
          box.querySelector('#tfEnable').onclick = async () => {
            try {
              const e = await (await api('/api/2fa/enable', { method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ code: box.querySelector('#tfCode').value }) })).json();
              notify('已启用。恢复码（请离线保存，仅显示一次）：\n\n' + (e.recoveryCodes || []).join('\n'));
            } catch (err) { notify('启用失败：' + err); }
            renderSecurity('2fa');
          };
        };
      } else {
        body.innerHTML = '<p>已启用两步验证。</p>' +
          '<div class="row"><input id="tfPwd" type="password" placeholder="当前口令"> ' +
          '<input id="tfCode2" maxlength="6" placeholder="6 位验证码"> ' +
          '<button id="tfDisable">关闭两步验证</button></div>';
        body.querySelector('#tfDisable').onclick = async () => {
          try {
            await api('/api/2fa/disable', { method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ password: body.querySelector('#tfPwd').value,
                                     code: body.querySelector('#tfCode2').value }) });
          } catch (e) { notify('关闭失败：' + e); }
          renderSecurity('2fa');
        };
      }
    }
  } catch (e) {
    body.innerHTML = '<p class="error">加载失败：' + e + '</p>';
  }
}
$('refreshBtn').addEventListener('click', () => loadTab(state.tab));
// 网盘文件行的「⋯」菜单：点击其它位置关闭
document.addEventListener('click', () => {
  document.querySelectorAll('.act-menu.open').forEach(m => m.classList.remove('open'));
  document.querySelectorAll('.vmore-menu').forEach(m => {
    m.hidden = true;
    const btn = document.getElementById('vMoreActions');
    if(btn) btn.setAttribute('aria-expanded', 'false');
  });
  document.querySelectorAll('.loc-menu').forEach(m => { m.hidden = true; });
});
document.querySelectorAll('.tab').forEach(b => {
  b.addEventListener('click', () => goTab(b.dataset.tab));
  const label = b.querySelector('span');
  if (label && !b.title) b.title = label.textContent;   // 收起时图标靠 tooltip 识别
});

// 外部修改 hash（书签/手输地址/前进后退）时应用视图状态
if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
  window.addEventListener('hashchange', () => {
    if (!state.token) return;
    if (!applyHash(location.hash)) { syncHash(); return; }
    loadTab(state.tab);
  });
}

/** 检查是否需要首次引导（无任何用户时启用引导表单） */
async function checkBootstrap() {
  try {
    const info = await (await fetch('/api/bootstrap')).json();
    state.bootstrap = !!info.needed;
    $('loginTitle').textContent = state.bootstrap ? '首次设置' : '登录';
    $('bootstrapHint').hidden = !state.bootstrap;
    $('password2').hidden = !state.bootstrap;
    $('loginSubmit').textContent = state.bootstrap ? '创建管理员并登录' : '登录';
    if (state.bootstrap)
      $('password').placeholder = '设置管理员口令';
  } catch (e) {
    state.bootstrap = false;
  }
}

/** 音乐页工具栏右侧的播放条：绑定按钮并刷新状态（每次渲染工具栏后调用） */
function apBindBar() {
  const toggle = document.getElementById('apToggle');
  const meta = document.getElementById('apMeta');
  if(toggle) toggle.onclick = apToggle;
  if(meta) meta.onclick = () => {
    if(AP.item) openAudioDetail(AP.item.id, AP.queue, AP.index);
  };
  apUpdateBar();
}

// 登录前先应用 URL 里的页签/筛选，登录后直接打开书签目标
if (typeof location !== 'undefined' && location.hash) applyHash(location.hash);
if (state.token) {
  showMain();
} else {
  showLogin();
  checkBootstrap();
}

/* 顶层初始化全部完成：放行 index.html 守卫拦截的表单提交 */
window.__linasReady = true;
