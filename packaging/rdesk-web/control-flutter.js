(function () {
  try {
    var q = new URLSearchParams(window.location.search);
    var host = window.location.host;
    var id = q.get('id') || '';
    var key = q.get('key') || '';
    var api = q.get('api') || ('https://' + host);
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
