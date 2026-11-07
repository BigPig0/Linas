(function () {
  try {
    var q = new URLSearchParams(window.location.search);
    var host = window.location.host;
    var id = q.get('id') || '';
    var key = q.get('key') || '';
    var api = q.get('api') || ('https://' + host);
    var P = 'wc-custom-';
    function set(k, v) { try { if (v) localStorage.setItem(P + k, v); } catch (e) {} }
    // 引擎的 Ye() 对以 ws://、wss:// 开头的地址会原样返回，不会补 /ws/id。
    // 管理页通常只传 wss://host，这里必须补成同源信令路径，否则会连到根路径。
    function wsUrl(v, suffix) {
      v = (v || '').trim();
      if (!v) v = 'wss://' + host;
      if (/^wss?:\/\//i.test(v)) {
        v = v.replace(/\/+$/, '');
        if (!/\/ws\/(id|relay)$/i.test(v)) v += suffix;
        return v;
      }
      if (v.indexOf('/') === -1) return 'wss://' + v + suffix;
      return v;
    }
    var server = wsUrl(q.get('server'), '/ws/id');
    set('custom-rendezvous-server', server);
    set('key', key);
    set('id', id);
    set('api-server', api);
    // 网页端中继必须走同源 WSS（/ws/relay），不能填 native 的 host:21117。
    set('relay-server', 'wss://' + host + '/ws/relay');
    // 不再调用旧版 window.connect（当前 index.js 是 Flutter 引擎，
    // 旧 setPeerId/YUVCanvas API 已不存在）；由 Flutter 页面自己的 UI 发起连接。
    // Flutter 初始化完成后移除页面自带的 loading 层，避免它盖在应用界面之上。
    (function () {
      var fallbackTimer = null;
      var fallbackAttempts = 0;
      // 兜底：如果 Flutter 主界面没有消费 ?id=（或版本升级后 bd5 变了），
      // 用官方 URL scheme 事件直接打开该设备的远控页。主路径由 main.dart.js
      // 的 bd5 把 ?id= 映射成 #/<id> 完成；这里只在主路径未触发时补一刀。
      function fallbackConnect() {
        fallbackTimer = null;
        if (!id || window.__rdeskAuto) return;
        if (typeof window.onGlobalEvent !== 'function') {
          if (++fallbackAttempts < 12) fallbackTimer = setTimeout(fallbackConnect, 800);
          return;
        }
        try {
          window.__rdeskAuto = 1;
          window.onGlobalEvent(JSON.stringify({
            name: 'on_url_scheme_received',
            url: 'rustdesk://' + id
          }));
          console.log('[rdesk-web] fallback connect: ' + id);
        } catch (e) {
          window.__rdeskAuto = 0;
          console.warn('[rdesk-web] fallback connect failed', e);
          if (++fallbackAttempts < 12) fallbackTimer = setTimeout(fallbackConnect, 1500);
        }
      }
      function scheduleFallback() {
        if (!id || fallbackTimer) return;
        fallbackTimer = setTimeout(fallbackConnect, 2500);
      }
      function hideLoading() {
        var bg = document.getElementById('div-background');
        if (bg) bg.remove();
      }
      function wrap(fn) {
        return function () {
          hideLoading();
          if (id) console.log('[rdesk-web] target id: ' + id);
          scheduleFallback();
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
