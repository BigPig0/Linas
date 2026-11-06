/* 本地空实现：RustDesk 页面只需要 firebase.initializeApp()/analytics()，
   不访问任何外部服务（CSP 也禁止）。 */
(function () {
  var app = function () { return { name: '[DEFAULT]', options: {}, delete: function () { return Promise.resolve(); } }; };
  window.firebase = {
    initializeApp: app,
    app: app,
    analytics: function () { return { logEvent: function () {}, setCurrentScreen: function () {} }; },
    apps: []
  };
})();
