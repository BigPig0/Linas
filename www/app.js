'use strict';

const TOKEN_KEY = 'linas_token';
const ROLE_KEY = 'linas_role';
const state = {
  token: localStorage.getItem(TOKEN_KEY) || '',
  role: localStorage.getItem(ROLE_KEY) || '',
  tab: 'disks'
};
const isAdmin = () => state.role === 'admin';

const $ = (id) => document.getElementById(id);

function api(path, options = {}) {
  const headers = Object.assign({ 'Authorization': 'Bearer ' + state.token },
                                options.headers || {});
  return fetch(path, Object.assign({}, options, { headers }));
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

function logout() {
  api('/api/logout', { method: 'POST' }).catch(() => {});
  state.token = '';
  state.role = '';
  localStorage.removeItem(TOKEN_KEY);
  localStorage.removeItem(ROLE_KEY);
  showLogin();
}

function showLogin() {
  $('loginView').hidden = false;
  $('mainView').hidden = true;
  $('logoutBtn').hidden = true;
  $('status').textContent = '';
}

function showMain() {
  $('loginView').hidden = true;
  $('mainView').hidden = false;
  $('logoutBtn').hidden = false;
  document.querySelector('[data-tab="users"]').hidden = !isAdmin();
  if (!isAdmin() && state.tab === 'users') state.tab = 'disks';
  $('status').textContent = '已登录（' + (isAdmin() ? '管理员' : '普通用户') + '）';
  loadTab(state.tab);
}

function humanSize(bytes) {
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let v = bytes, i = 0;
  while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
  return v.toFixed(i === 0 ? 0 : 1) + ' ' + units[i];
}

function fmtTime(epoch) {
  return epoch ? new Date(epoch * 1000).toLocaleString() : '-';
}

async function loadTab(tab) {
  state.tab = tab;
  document.querySelectorAll('.tab').forEach(b => b.classList.toggle('active', b.dataset.tab === tab));
  const panel = $('panel');
  panel.innerHTML = '加载中…';
  try {
    if (tab === 'disks') return renderDisks(panel, (await api('/api/disks')).json());
    if (tab === 'storage') return renderStorage(panel);
    if (tab === 'media') return renderMedia(panel, (await api('/api/media?limit=60')).json());
    if (tab === 'users') return renderUsers(panel, (await api('/api/users')).json());
  } catch (e) {
    if (String(e).includes('401')) { logout(); return; }
    panel.innerHTML = '<p class="error">加载失败</p>';
  }
}

async function renderDisks(panel, promise) {
  const disks = await promise;
  let html = '<table><thead><tr><th>设备</th><th>挂载点</th><th>类型</th><th>总量</th><th>可用</th><th>可移动</th></tr></thead><tbody>';
  for (const d of disks) {
    const pct = d.total ? Math.round((d.free / d.total) * 100) : 0;
    html += `<tr><td>${d.name}</td><td>${d.mountPoint}</td><td>${d.fsType}</td>` +
            `<td>${humanSize(d.total)}</td><td>${humanSize(d.free)} (${pct}%)</td>` +
            `<td>${d.removable ? '是' : '否'}</td></tr>`;
  }
  panel.innerHTML = html + '</tbody></table>';
}

async function renderStorage(panel) {
  const pools = await (await api('/api/storage/pools')).json();
  const volumes = await (await api('/api/storage/volumes')).json();

  const admin = isAdmin();

  let html = '<h3>存储池 ' + (admin ? '<button id="newPool">新建池</button>' : '') + '</h3>';
  html += '<table><thead><tr><th>名称</th><th>路径</th><th>总量</th><th>可用</th><th></th></tr></thead><tbody>';
  for (const p of pools) {
    html += `<tr><td>${p.name}</td><td>${p.path}</td><td>${humanSize(p.total)}</td>` +
            `<td>${humanSize(p.free)}</td><td>` +
            (admin ? `<button data-del-pool="${p.name}">删除</button>` : '') + '</td></tr>';
  }
  html += '</tbody></table>';

  html += '<h3>存储卷 ' + (admin ? '<button id="newVolume">新建卷</button>' : '') + '</h3>';
  html += '<table><thead><tr><th>名称</th><th>池</th><th>路径</th><th>可用</th><th></th></tr></thead><tbody>';
  for (const v of volumes) {
    html += `<tr><td>${v.name}</td><td>${v.pool}</td><td>${v.path}</td>` +
            `<td>${humanSize(v.free)}</td><td>` +
            (admin ? `<button data-del-vol="${v.name}">删除</button>` : '') + '</td></tr>';
  }
  panel.innerHTML = html + '</tbody></table>';

  const newPoolBtn = panel.querySelector('#newPool');
  if (newPoolBtn) newPoolBtn.onclick = async () => {
    const name = prompt('池名称'); if (!name) return;
    const path = prompt('池路径', './data/pool/' + name); if (!path) return;
    await api('/api/storage/pools', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name, path })
    });
    loadTab('storage');
  };
  const newVolumeBtn = panel.querySelector('#newVolume');
  if (newVolumeBtn) newVolumeBtn.onclick = async () => {
    const pool = prompt('所属池'); if (!pool) return;
    const name = prompt('卷名称'); if (!name) return;
    await api('/api/storage/volumes', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ pool, name })
    });
    loadTab('storage');
  };
  panel.querySelectorAll('[data-del-pool]').forEach(b => b.onclick = async () => {
    if (confirm('删除存储池 ' + b.dataset.delPool + ' ?')) {
      await api('/api/storage/pools?name=' + encodeURIComponent(b.dataset.delPool), { method: 'DELETE' });
      loadTab('storage');
    }
  });
  panel.querySelectorAll('[data-del-vol]').forEach(b => b.onclick = async () => {
    if (confirm('删除存储卷 ' + b.dataset.delVol + ' ?')) {
      await api('/api/storage/volumes?name=' + encodeURIComponent(b.dataset.delVol), { method: 'DELETE' });
      loadTab('storage');
    }
  });
}

async function renderMedia(panel, promise) {
  const files = await promise;
  if (!files.length) { panel.innerHTML = '<p>暂无媒体文件</p>'; return; }
  let html = '<div class="gallery">';
  for (const f of files) {
    const thumb = f.thumb
      ? `/api/media/thumb?path=${encodeURIComponent(f.thumb)}&token=${encodeURIComponent(state.token)}`
      : '';
    html += '<figure class="item">' +
      (thumb ? `<img src="${thumb}" loading="lazy" alt="">` : '<div class="noimg">无预览</div>') +
      `<figcaption>${f.name}<br><small>${f.format} · ${humanSize(f.size)}</small></figcaption>` +
      '</figure>';
  }
  panel.innerHTML = html + '</div>';
}

async function renderUsers(panel, promise) {
  const users = await promise;
  let html = '<table><thead><tr><th>ID</th><th>用户名</th><th>角色</th></tr></thead><tbody>';
  for (const u of users)
    html += `<tr><td>${u.id}</td><td>${u.name}</td><td>${u.role}</td></tr>`;
  panel.innerHTML = html + '</tbody></table>';
}

$('loginForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  $('loginError').textContent = '';
  try {
    await login($('username').value, $('password').value);
    showMain();
  } catch (err) {
    $('loginError').textContent = err.message;
  }
});

$('logoutBtn').addEventListener('click', logout);
$('refreshBtn').addEventListener('click', () => loadTab(state.tab));
document.querySelectorAll('.tab').forEach(b => b.addEventListener('click', () => loadTab(b.dataset.tab)));

if (state.token) showMain(); else showLogin();
