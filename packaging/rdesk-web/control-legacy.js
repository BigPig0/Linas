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
    function setInput(i, v) {
      var el = document.getElementById(i);
      if (el) el.value = v;
    }
    var tries = 0;
    var timer = setInterval(function () {
      setInput('host', server);
      setInput('id', id);
      setInput('key', key);
      var hostEl = document.getElementById('host');
      var idEl = document.getElementById('id');
      var keyEl = document.getElementById('key');
      if (typeof window.connect === 'function' && hostEl && idEl && keyEl) {
        try { window.connect(); } catch (e) { console.error(e); }
        clearInterval(timer);
        var loading = document.getElementById('loading');
        if (loading) loading.style.display = 'none';
      } else if (++tries > 120) {
        clearInterval(timer);
        var loading = document.getElementById('loading');
        if (loading) loading.style.display = 'none';
      }
    }, 500);
  } catch (e) { console.error(e); }
})();
