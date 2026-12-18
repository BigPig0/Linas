(function () {
    'use strict';
    var q = new URLSearchParams(window.location.search);
    var id = (q.get('id') || '').trim();
    if (id) {
        var url = 'rdesk.html?id=' + encodeURIComponent(id);
        var mode = (q.get('mode') || '').trim();
        if (mode) url += '&mode=' + encodeURIComponent(mode);
        window.location.replace(url);
        return;
    }
    var path = window.location.pathname.replace(/\/+$/, '');
    var cut = path.indexOf('/rdesk-web');
    window.location.replace((cut > 0 ? path.slice(0, cut) : '') + '/');
})();
