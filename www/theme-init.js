// 在样式表之前决定主题，避免首屏闪白；默认浅色「纸感」。
(function () {
  try {
    var themes = {
      paper:    { mode: 'light', bg: '#f7f6f3' },
      cinema:   { mode: 'dark',  bg: '#0b0b0c' },
      midnight: { mode: 'dark',  bg: '#0a0f18' },
      ember:    { mode: 'dark',  bg: '#120e0b' }
    };
    var saved = localStorage.getItem('linas_theme');
    if (saved === 'dark') saved = 'cinema';
    if (saved === 'light') saved = 'paper';
    // 未显式选择过主题时跟随系统偏好（prefers-color-scheme）
    if (!saved) {
      saved = (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches)
        ? 'cinema' : 'paper';
    }
    if (!themes[saved]) saved = 'paper';
    var theme = themes[saved];
    var root = document.documentElement;
    root.setAttribute('data-theme', saved);
    root.setAttribute('data-mode', theme.mode);

    var accent = localStorage.getItem('linas_accent') || '';
    if (accent) {
      root.style.setProperty('--accent', accent);
      root.style.setProperty('--accent-action', accent);
      var m = /^#?([0-9a-f]{6})$/i.exec(accent);
      var ink = '#ffffff';
      if (m) {
        var n = parseInt(m[1], 16);
        var r = (n >> 16) & 255, g = (n >> 8) & 255, b = n & 255;
        var lum = (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255;
        ink = lum > 0.58 ? '#111111' : '#ffffff';
      }
      root.style.setProperty('--accent-ink', ink);
    }

    var meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', theme.bg);
  } catch (e) {
    document.documentElement.setAttribute('data-theme', 'paper');
    document.documentElement.setAttribute('data-mode', 'light');
  }
})();
