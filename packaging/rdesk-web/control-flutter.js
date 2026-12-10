(function () {
  try {
    var q = new URLSearchParams(window.location.search);
    var host = window.location.host;
    // 协议自适应：https 页面走 wss，http（局域网明文口）走 ws，避免混合内容被拦。
    var wsProto = window.location.protocol === 'https:' ? 'wss' : 'ws';
    // 子路径部署自适应：页面形如 <prefix>/rdesk.html（旧路径
    // <prefix>/rdesk-web/remote.html 同理兼容）时，信令/中继挂在同一前缀下
    // （<prefix>/ws/id / /ws/relay）。
    var prefix = (function () {
      var p = window.location.pathname.replace(/\/+$/, '');
      var i = p.indexOf('/rdesk-web');
      if (i >= 0) return p.slice(0, i);
      // 引擎页在根上：/linas/rdesk.html
      i = p.indexOf('/rdesk.html');
      return i > 0 ? p.slice(0, i) : '';
    })();
    var id = q.get('id') || '';
    // ?id= 直连模式：会话结束（连接关闭）后自动关闭该标签页，回到管理页卡片页
    // —— 不再显示 RustDesk 主页（用户要求 web 入口只留 远控/文件传输/终端）。
    if (id) { try { window.__rdeskAutoClose = true; } catch (e) {} }
    var api = q.get('api') || window.location.origin;
    // 引擎的 localStorage 前缀是 `wc-`：custom-rendezvous-server 的实际键是
    // `wc-custom-rendezvous-server`。这里写正确键，并保留旧脚本的
    // `wc-custom-*`（双重前缀）一份，兼容早期版本/手工配置。
    function set(k, v) {
      if (!v) return;
      try { localStorage.setItem('wc-' + k, v); } catch (e) {}
      try { localStorage.setItem('wc-custom-' + k, v); } catch (e) {}
    }
    // 引擎的 Ye() 对以 ws://、wss:// 开头的地址会原样返回，不会补 /ws/id。
    // 管理页通常只传 wss://host，这里必须补成同源信令路径，否则会连到根路径。
    function wsUrl(v, suffix) {
      v = (v || '').trim();
      // 无 server 参数：兜底 = 同源 + 部署前缀 + 尾段（/linas/ws/id）
      if (!v) return wsProto + '://' + host + prefix + suffix;
      if (/^wss?:\/\//i.test(v)) {
        v = v.replace(/\/+$/, '');
        if (/\/ws\/(id|relay)$/i.test(v)) return v;
        // 带路径的 ws(s) 地址假定已含前缀，只补路径；纯 host（旧行为）才补前缀
        return v + suffix;
      }
      // 纯 host:port 形式（旧式 server 参数）
      return wsProto + '://' + v + prefix + suffix;
    }
    // 票据来源：壳页每 5 分钟刷新并写入 localStorage（同源跨标签共享），
    // 引擎每次建 WS 都取当前票——长开页面重连也不会用到过期票。
    // 不走 URL：地址栏/历史记录不出现票据。
    var ticket = '';
    try { ticket = localStorage.getItem('rdeskTicket') || ''; } catch (e) {}
    var server = wsUrl(q.get('server'), '/ws/id');
    var relay = wsProto + '://' + host + prefix + '/ws/relay';
    if (ticket) {
      server += (server.indexOf('?') >= 0 ? '&' : '?') + 'ticket=' + encodeURIComponent(ticket);
      relay += '?ticket=' + encodeURIComponent(ticket);
    }
    set('custom-rendezvous-server', server);
    set('relay-server', relay);
    // 兜底自刷新：若引擎在连接时才读配置，定时重取当前票重建 URL，
    // 避免页面长开后票过期（壳页 5 分钟写一次 1h 长票，此循环 4 分钟跟进）。
    var ticketBase = { idSrv: server.split('?')[0], relaySrv: relay.split('?')[0] };
    setInterval(function () {
      try {
        var tk = localStorage.getItem('rdeskTicket') || '';
        if (!tk) return;
        set('custom-rendezvous-server', ticketBase.idSrv + '?ticket=' + encodeURIComponent(tk));
        set('relay-server', ticketBase.relaySrv + '?ticket=' + encodeURIComponent(tk));
      } catch (e) {}
    }, 4 * 60 * 1000);
    set('id', id);
    set('api-server', api);
    // 不再调用旧版 window.connect（当前 index.js 是 Flutter 引擎，
    // 旧 setPeerId/YUVCanvas API 已不存在）；由 Flutter 页面自己的 UI 发起连接。
    // ---- 登录令牌提前读取：异步取 key / 免密凭据都依赖它。
    // （曾经声明在下方、使用在上方——var 提升后取值为 undefined，
    //   导致「新电脑上异步取 key 分支从不执行」，表现为 Key 不符。）
    var linasToken = '';
    try { linasToken = localStorage.getItem('linas_token') || ''; } catch (e) {}
    // ---- 无嫌疑网页 ffmpeg 软解 H265@1080p 内存暴胀(OOM)：默认把解码端限制为
    // VP8（RustDesk 引擎握手时把 supported_decoding 告诉被控端，被控端配合编码）。
    // ?codec=auto / h264 / h265 / vp8 / vp9 可覆盖。
    var codecPref = '';
    try { codecPref = sessionStorage.getItem('rdeskCodec') || ''; } catch (e) {}
    if (!codecPref) {
      var qc = new URLSearchParams(window.location.search).get('codec') || '';
      codecPref = (['auto', 'vp8', 'vp9', 'h264', 'h265'].indexOf(qc) >= 0) ? qc : 'vp8';
    }
    set('override:codec-preference', codecPref);
    // 结构化强制（配合 patch-web.py 的 getSupportedDecoding 补丁）：
    // 默认 vp8 ⇒ 主控端向被控端宣布 prefer=VP8 且只保留 vp8 解码能力，
    // 被控端必然 VP8 编码——杜绝 wasm 软解 H265@1080p 内存暴胀（OOM）。
    // ?codec=auto/h264/h265 等显式指定时不强制（自担软解 OOM 风险）。
    window.__rdeskForceVp8 = (codecPref === 'vp8');
    window.__rdeskCodecPreference = codecPref;
    console.log('[rdesk-web] force-vp8:', window.__rdeskForceVp8, 'codec-preference:', codecPref);
    console.log('[rdesk-web] codec-preference:', codecPref);
    // ---- 登录即控：拉取本用户（Linas 账号）的免密凭据并挂到引擎钩子上 ----
    // 凭据来源：webapi /api/rdesk/credentials（linasToken 已在上方读取）。
    // 引擎侧补丁（patch-web.py）：
    //   1) handleHash 有存 hash → 直接免密登录，不再弹密码框；
    //   2) 用户手动输对密码登录成功 → 回传保存，下次免密；
    //   3) 密码错误 → 清掉本地缓存，防死循环。
    window.__rdeskCreds = {};
    window.__rdeskSaveHash = null;
    if (linasToken) {
      var pendingCred = null;
      window.__rdeskSaveHash = function (pid, hashB64, fresh) {
        if (!pid) {
          // 登录成功信号：把刚输入的密码 hash 回传服务端（兼容模式无 token 时跳过）
          if (pendingCred && linasToken) {
            try {
          fetch(prefix + '/api/rdesk/credentials', {
            method: 'POST',
                headers: {
                  'Content-Type': 'application/json',
                  'Authorization': 'Bearer ' + linasToken
                },
                body: JSON.stringify({ peerId: pendingCred.id, hash: pendingCred.hash })
              }).catch(function () {});
            } catch (e) {}
          }
          pendingCred = null;
          return;
        }
        pendingCred = fresh ? { id: pid, hash: hashB64 } : null;
      };
      try {
        fetch(prefix + '/api/rdesk/credentials', {
          headers: { 'Authorization': 'Bearer ' + linasToken }
        }).then(function (r) { return r.ok ? r.json() : null; }).then(function (j) {
          if (j && j.credentials) window.__rdeskCreds = j.credentials;
        }).catch(function () {});
      } catch (e) {}
    }
    // Flutter 初始化完成后移除页面自带的 loading 层，避免它盖在应用界面之上。
    (function () {
      function hideLoading() {
        var bg = document.getElementById('div-background');
        if (bg) bg.remove();
      }
      function wrap(fn) {
        return function () {
          hideLoading();
          if (id) console.log('[rdesk-web] target id: ' + id);
          return fn.apply(this, arguments);
        };
      }
      if (typeof window.onInitFinished === 'function') {
        window.onInitFinished = wrap(window.onInitFinished);
      } else {
        var stored;
        Object.defineProperty(window, 'onInitFinished', {
          configurable: true,
          get: function () { return stored; },
          set: function (fn) {
            stored = typeof fn === 'function' ? wrap(fn) : fn;
          }
        });
      }
    })();
  } catch (e) { console.error(e); }
})();
