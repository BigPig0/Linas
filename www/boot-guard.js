/* 登录表单就绪守卫：app.js 未加载完时拦截表单原生提交。
 * 慢链路（穿透隧道）下 600KB+ 的 app.js 迟迟未完，而登录表单（HTML/CSS 先渲染）
 * 已可交互：此时提交会触发原生 GET 跳转到 «?» 并整页重载，表现为
 * 「登录后弹回登录页」循环。就绪前统一拦截并提示；app.js 顶层初始化
 * 完成后置 window.__linasReady = true 放行。
 * 注意：管理页 CSP 为 script-src 'self'，禁止内联脚本，故必须是外链文件。 */
window.__linasReady = false;
document.addEventListener('submit', function (e) {
  if (window.__linasReady) return;
  e.preventDefault();
  var el = document.getElementById('loginError');
  if (el) el.textContent = '系统资源加载中，请稍候片刻再登录…';
}, true);
