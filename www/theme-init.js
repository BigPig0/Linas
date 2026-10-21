// 在样式表之前决定主题，避免首屏闪白；无记录时跟随系统
(function () {
  try {
    var saved = localStorage.getItem('linas_theme');
    var dark = saved ? saved === 'dark'
      : !!(window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches);
    var theme = dark ? 'dark' : 'light';
    document.documentElement.setAttribute('data-theme', theme);
    var meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', dark ? '#14161a' : '#f4f5f7');
  } catch (e) { /* 隐私模式/旧浏览器：退回浅色 */ }
})();
