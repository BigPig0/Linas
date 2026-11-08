/* Linas 远程桌面控制台（壳页）：设备列表 + 会话标签（iframe 内嵌同源引擎页 remote.html）。
 * 引擎补丁与本页约定：
 *   remote.html?id=<ID>          引擎自动连接该设备（bd5 补丁）
 *   免密凭据由引擎页 control.js 自行拉取/回传（同源 localStorage 共享 linas_token）
 */
(function () {
  'use strict';
  var TOKEN_KEY = 'linas_token';
  var token = '';
  try { token = localStorage.getItem(TOKEN_KEY) || ''; } catch (e) {}

  var tabs = {};          // id → {li, iframe}
  var activeId = null;
  // 部署前缀自适应（/linas/rdesk-web/… → /linas）；API 一律用前缀拼接的绝对路径，
  // 不依赖 nginx sub_filter 文本改写（改写会破坏引擎的 wasm 数据）。
  var apiPrefix = (function () {
    var p = window.location.pathname.replace(/\/+$/, '');
    var i = p.indexOf('/rdesk-web');
    return i > 0 ? p.slice(0, i) : '';
  })();

  function api(path, options) {
    options = options || {};
    options.headers = Object.assign(
      { 'Authorization': 'Bearer ' + token }, options.headers || {});
    return fetch(apiPrefix + path, options).then(function (res) {
      if (res.status === 401) throw new Error('未登录或登录已过期，请回到管理页重新登录');
      if (!res.ok) throw new Error('HTTP ' + res.status);
      return res.json();
    });
  }

  function esc(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
  }

  function fmtTime(ts) {
    return ts ? new Date(ts * 1000).toLocaleString() : '从未';
  }

  function showError(msg) {
    var el = document.getElementById('error');
    el.textContent = msg || '';
    el.style.display = msg ? 'block' : 'none';
  }

  function renderDevices(data) {
    var peers = (data && data.peers) || [];
    var rows = document.getElementById('rows');
    if (!peers.length) {
      rows.innerHTML = '<tr><td colspan="5" class="muted">暂无设备注册（客户端填好 ID 服务器并启动后自动出现）</td></tr>';
      return;
    }
    rows.innerHTML = peers.map(function (p) {
      var state = p.busy
        ? '<span class="dot-busy">◉ 会话中</span>'
        : p.online
          ? '<span class="dot-ok">● 在线</span>'
          : '<span class="dot-off">○ 离线</span>';
      var op = (p.online && !p.busy)
        ? '<button data-open="' + esc(p.id) + '">打开远控</button>'
        : '<span class="muted">' + (p.busy ? '已在本页打开' : '离线') + '</span>';
      return '<tr><td><code>' + esc(p.id) + '</code></td><td>' + state +
        '</td><td>' + esc(p.ip || '-') + '</td><td>' + esc(fmtTime(p.lastSeen)) +
        '</td><td>' + op + '</td></tr>';
    }).join('');
    Array.prototype.forEach.call(rows.querySelectorAll('[data-open]'), function (btn) {
      btn.onclick = function () { openSession(btn.getAttribute('data-open')); };
    });
  }

  function loadDevices() {
    if (document.body.classList.contains('in-session')) return;
    api('/api/rdesk/peers').then(function (data) {
      showError('');
      // 服务器公钥同步给引擎 iframe：console 与 remote 同源同 tab，sessionStorage 共享，
      // control.js 在引擎启动前同步读取（见 control.js），杜绝异步竞态。
      try {
        if (data.key) sessionStorage.setItem('rdeskKey', data.key);
      } catch (e) {}
      renderDevices(data);
    }).catch(function (e) {
      showError('设备列表获取失败：' + e.message);
    });
  }

  /** 等 key 元信息就位（首次加载 /api 响应），最长 ~1.5s 后放行。 */
  function requestKeyReady() {
    if (typeof window.__rdeskKeyReady === 'undefined') {
      window.__rdeskKeyReady = api('/api/rdesk/peers').then(function (d) {
        try { if (d.key) sessionStorage.setItem('rdeskKey', d.key); } catch (e) {}
        return d.key || '';
      }).catch(function () { return ''; });
    }
    return Promise.race([
      window.__rdeskKeyReady,
      new Promise(function (res) { setTimeout(res, 1500); })
    ]);
  }

  /* ---- 会话标签 ---- */
  function activate(id) {
    activeId = id;
    Object.keys(tabs).forEach(function (k) {
      tabs[k].li.classList.toggle('active', k === id);
      tabs[k].iframe.classList.toggle('active', k === id);
    });
  }

  function openSession(id) {
    if (!id) return;
    if (tabs[id]) { activate(id); return; }
    // 引擎连接前必须让 sessionStorage['rdeskKey'] 就位（引擎注册时校验服务器公钥）
    requestKeyReady().then(function () { realOpenSession(id); });
  }

  function realOpenSession(id) {
    if (!id) return;
    if (tabs[id]) { activate(id); return; }
    var li = document.createElement('span');
    li.className = 'tab';
    li.innerHTML = '<code>' + esc(id) + '</code>';
    var close = document.createElement('button');
    close.className = 'close';
    close.textContent = '×';
    close.title = '关闭会话';
    close.onclick = function (ev) { ev.stopPropagation(); closeSession(id); };
    li.appendChild(close);
    li.onclick = function () { activate(id); };

    var iframe = document.createElement('iframe');
    iframe.src = 'remote.html?id=' + encodeURIComponent(id);

    document.getElementById('tabs').appendChild(li);
    document.getElementById('frames').appendChild(iframe);
    tabs[id] = { li: li, iframe: iframe };
    document.body.classList.add('in-session');
    document.getElementById('back').hidden = false;
    activate(id);
  }

  function closeSession(id) {
    var t = tabs[id];
    if (!t) return;
    t.iframe.src = 'about:blank';
    t.iframe.remove();
    t.li.remove();
    delete tabs[id];
    var rest = Object.keys(tabs);
    if (!rest.length) {
      document.body.classList.remove('in-session');
      document.getElementById('back').hidden = true;
      loadDevices();
    } else if (activeId === id) {
      activate(rest[rest.length - 1]);
    }
  }

  function showDevices() {
    // 不关闭会话：回到列表可继续打开其他设备，标签保留
    document.body.classList.remove('in-session');
    document.getElementById('back').hidden = true;
    loadDevices();
  }

  /* ---- 启动 ---- */
  document.getElementById('back').onclick = showDevices;
  if (!token) {
    document.getElementById('rows').innerHTML =
      '<tr><td colspan="5"><a href="/" target="_blank">请先登录 Linas 管理页</a>，' +
      '再回到本页（登录后可免密远控已绑定的设备）。</td></tr>';
  } else {
    loadDevices();
    setInterval(loadDevices, 5000);
    // ?id= 直接进入指定设备的会话（保持 /rdesk-web/index.html?id=<ID> 入口契约）
    var q = new URLSearchParams(window.location.search);
    var target = (q.get('id') || '').trim();
    if (target) openSession(target);
  }
})();
