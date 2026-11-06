(function () {
  try {
    var q = new URLSearchParams(window.location.search);
    var host = window.location.host;
    var id = q.get('id') || '';
    var server = q.get('server') || ('wss://' + host);
    var key = q.get('key') || '';
    var api = q.get('api') || ('https://' + host);
    var P = 'wc-custom-';
    function set(k, v) { try { if (v) localStorage.setItem(P + k, v); } catch (e) {} }
    set('custom-rendezvous-server', server);
    set('key', key);
    set('id', id);
    set('api-server', api);
    // 网页端中继必须走同源 WSS（/ws/relay），不能填 native 的 host:21117。
    set('relay-server', 'wss://' + host + '/ws/relay');
    // 不再调用旧版 window.connect（当前 index.js 是 Flutter 引擎，
    // 旧 setPeerId/YUVCanvas API 已不存在）；由 Flutter 页面自己的 UI 发起连接。
  } catch (e) { console.error(e); }
})();
