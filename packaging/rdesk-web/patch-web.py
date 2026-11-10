#!/usr/bin/env python3
"""对 RustDesk 官方 Web 客户端做 Linas 自托管所需的**最小补丁**。

只改两处运行时逻辑，不重写 UI：
1. main.dart.js
   - 主界面构建时（bd5）读取当前 URL 的 ?id=<设备ID>，直接用主界面自己
     的 BuildContext 调官方 A.pW(...) 打开该设备的远控页，跳过官方首页。
   - Web 端的 MainService.aoz() 原本抛 mainUriPrefixSync；改为返回
     rustdesk://，让兜底的 on_url_scheme_received 事件可用。
2. js/dist/index.js
   - Yr() 的许可证检查只适用于 rustdesk.com/localhost；自托管域名会被
     拦截（/api/lic/wc 也不存在）。改为 false，自托管不弹许可证警告。

脚本可重复执行；补丁后自动重建 .gz（服务端对 /rdesk-web/ 直出预压缩文件）。
用法：
    python3 Linas/packaging/rdesk-web/patch-web.py <web-root> [<web-root> ...]
"""
from __future__ import annotations

import gzip
import re
import shutil
import sys
from pathlib import Path

BUILD = "20261108n"

BD5_OLD = (
    "bd5(a){var s,r,q,p,o,n,m,l,k,j,i,h,g,f,e,d=null,c=$.bRD\n"
    "if(c.length===0)return"
)
# 曾经用过的两版自动连接补丁，保留识别以便升级时替换。
BD5_HASH = (
    "bd5(a){var s,r,q,p,o,n,m,l,k,j,i,h,g,f,e,d=null,c=$.bRD;"
    "try{if(!window.__rdeskAuto){var _u=new URLSearchParams(window.location.search),"
    "_id=_u.get('id');if(_id){window.__rdeskAuto=1;c='#/'+_id;$.bRD=c;}}}"
    "catch(_e){}\nif(c.length===0)return"
)
BD5_CPO = (
    "bd5(a){var s,r,q,p,o,n,m,l,k,j,i,h,g,f,e,d=null,c=$.bRD;"
    "try{if(!window.__rdeskAuto){var _u=new URLSearchParams(window.location.search),"
    "_id=_u.get('id');if(_id){window.__rdeskAuto=1;setTimeout(function(){"
    "A.cpO(null,null,'rustdesk://'+_id)},0);return}}}"
    "catch(_e){}\nif(c.length===0)return"
)
BD5_CALL_OLD = "A.pW(a,_id,null,!1,!1,!1,null,!1,!1,!1,null)"
# 上一版（仅 file/terminal）已打补丁的调用：安装升级时原地替换
BD5_CALL_MODEV1 = (
    "A.pW(a,_id,null,!1,"
    "(new URLSearchParams(window.location.search).get('mode')||'')==='file',!1,null,!1,"
    "(new URLSearchParams(window.location.search).get('mode')||'')==='terminal',!1,null)"
)
# 官方 pW 参数位：第5=isFileTransfer、第9=isTerminal、第10=isViewCamera。
# terminal-admin 需先置 IS_TERMINAL_ADMIN=Y，再走 terminal 流程。
BD5_CALL_NEW = (
    "(function(){var _m=new URLSearchParams(window.location.search).get('mode')||'';"
    'if(_m==="terminal-admin"){try{$.u().b.aox("IS_TERMINAL_ADMIN","Y")}catch(_e){}}'
    "A.pW(a,_id,null,!1,_m==='file',!1,null,!1,"
    "(_m==='terminal'||_m==='terminal-admin'),_m==='camera',null)})()"
)
BD5_NEW = (
    "bd5(a){var s,r,q,p,o,n,m,l,k,j,i,h,g,f,e,d=null,c=$.bRD;"
    "try{if(!window.__rdeskAuto){var _u=new URLSearchParams(window.location.search),"
    "_id=_u.get('id');if(_id){window.__rdeskAuto=1;try{"
    + BD5_CALL_NEW +
    "}catch(_e){window.__rdeskAuto=0;console.warn('[rdesk-web] auto connect failed',_e)}"
    "return}}}catch(_e){}\nif(c.length===0)return"
)
BD5_MARKER = "_m==='terminal-admin'"
Aoz_OLD = 'aoz(){throw A.m(A.bC("mainUriPrefixSync"))}'
Aoz_NEW = 'aoz(){return"rustdesk://"}'
Yr_OLD = (
    'function Yr(){return ho.indexOf(new TextDecoder().decode(Y0("cnVzdGRlc2suY29t")))<0'
    '&&ho.indexOf(new TextDecoder().decode(Y0("bG9jYWxob3N0")))!=0}'
)
Yr_NEW = "function Yr(){return!1}"
# 版本检查会把设备信息 POST 到 api.rustdesk.com；自托管必须断开外呼，
# 返回 null 让应用走"未知最新版本"路径即可。
H6_OLD = (
    "async function h6(){try{const[u,e]=await v6(p6);"
    "return await(await fetch(e,{method:\"POST\","
    "headers:{\"Content-Type\":\"application/json\"},body:JSON.stringify(u)}))"
    ".json()}catch{return null}}"
)
H6_NEW = "async function h6(){return null}"
# 密码框不再预填：
# 1) setSessionInfo 不再接收 Flutter 注入的 preset/shared password；
# 2) handleHash 不再从 shared / option(password) / 地址簿来源取密码；
# 3) handle_login_from_ui 的 option(password) 回退同样移除。
# （浏览器内保留的旧密码值不再被使用，也无需清除。）
PRESET_OLD = (
    "e.is_shared_password?this._sharedPassword=e.password:"
    "this._presetPassword=e.password"
)
PRESET_NEW = "0;void e&&void 0"
HASH_SHARED_OLD = (
    "let o=this._sharedPassword;this._sharedPassword=void 0,"
    "o&&(i=Yu([o,e.salt]),this._passwordSource={type:\"SharedAb\",value:o})"
)
HASH_SHARED_NEW = "let o=this._sharedPassword;this._sharedPassword=void 0;i=void 0"
HASH_OPT_OLD = (
    "const o=this.getOption(\"password\");"
    "typeof o==\"string\"&&o.length>0&&(i=e0(o),this._passwordSource={type:\"Undefined\"})"
)
HASH_OPT_NEW = "const o=this.getOption(\"password\");i=void 0;void 0"
HASH_AB_OLD = (
    "let o=Su(\"access_token\"),D=await nr();"
    "if(o&&o===D.access_token){let l=D.ab_entries.find(B=>lD(B));if(l){"
    "let B=l.peers.find(A=>A.id==this._id);if(B){let A=e0(B.hash);"
    "A.length>0&&(i=A,this._passwordSource={type:\"PersonalAb\",value:A})}}}"
)
HASH_AB_NEW = "let o=Su(\"access_token\"),D=await nr();if(o&&o===D.access_token){}i=void 0"
LOGIN_OPT_OLD = (
    "let D=this._password;if(!D||D.length===0){const l=this.getOption(\"password\");"
    "typeof l==\"string\"&&l.length>0&&(D=e0(l),this._passwordSource={type:\"Undefined\"})}t=D"
)
LOGIN_OPT_NEW = (
    "let D=this._password;if(!D||D.length===0){"
    "const l=this.getOption(\"password\");void l;}t=D"
)
# index.html 的 CSP meta：connect-src 需要放行 data:/blob:（zstd 内联 WASM）。
CSP_OLD = "connect-src 'self' wss://31486rn260.qicp.vip:27080 wss://192.168.2.150:27080;"
CSP_NEW = (
    "connect-src 'self' wss://31486rn260.qicp.vip:27080 "
    "wss://192.168.2.150:27080 data: blob:;"
)
# secure() 在等 signed_id；老协议桌面端次根消息是 hash(salt/challenge) 经典登录
# 流（网页本身已实现 handleHash）。首帧为 hash 时跳过加密直接进入该流程，
# 不可用时仍保留官方的"拒绝"分支。
SEC_OLD = (
    "let o=t==null?void 0:t.signed_id;if(!o){if(a)throw"
    '"WebRTC handshake received an unexpected message type";'
    'console.error("Handshake failed: invalid message type");'
    "const q=su.fromPartial({});(y=this._ws)==null||y.sendMessage({public_key:q});return}"
)
SEC_NEW = (
    "let o=t==null?void 0:t.signed_id;"
    "if(!o){if(a)throw\"WebRTC handshake received an unexpected message type\";"
    "if(t&&t.hash){console.log(new Date+\": Classic hash login (peer without signed_id)\");"
    "await this.handleHash(t.hash);return!1}"
    "console.error(\"Handshake failed: invalid message type\");"
    "const q=su.fromPartial({});(y=this._ws)==null||y.sendMessage({public_key:q});return}"
)
# 自托管只连自家桌面端，非加密 session 也直接放行（避免重复确认弹框）。
INSEC_OLD = (
    "async confirmInsecureConnection(){return this.msgbox("
    '"insecure-connection-nocancel-hasclose","Insecure Connection",n6),'
    "new Promise(e=>{this._continueInsecureConnection=e})}"
)
INSEC_NEW = (
    "async confirmInsecureConnection(){"
    "if(window.__rdeskAuto){console.log(new Date+\": auto-confirm insecure classic session\");"
    "return true}"
    "return this.msgbox(\"insecure-connection-nocancel-hasclose\","
    "\"Insecure Connection\",n6),"
    "new Promise(e=>{this._continueInsecureConnection=e})}"
)


def replace_once(path: Path, old: str, new: str, marker: str) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    if marker in text:
        print(f"  [skip] {path.name}: 已打过补丁")
        return True
    if text.count(old) != 1:
        print(f"  [FAIL] {path.name}: 找不到唯一匹配（count={text.count(old)}）", file=sys.stderr)
        return False
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    print(f"  [ok]   {path.name}: 已打补丁")
    return True


def patch_bd5(path: Path) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    if BD5_MARKER in text:
        print(f"  [skip] {path.name}: bd5 已打补丁")
        return True
    # 旧版已打补丁：原地升级为完整 mode（file/camera/terminal/terminal-admin）
    for old_call, label in ((BD5_CALL_MODEV1, "file/terminal 旧补丁"),
                            (BD5_CALL_OLD, "connect-only 旧补丁")):
        if text.count(old_call) == 1:
            text = text.replace(old_call, BD5_CALL_NEW, 1)
            path.write_text(text, encoding="utf-8")
            print(f"  [ok]   {path.name}: bd5 升级为完整 mode（{label}）")
            return True
    for old, label in ((BD5_CPO, "cpO 旧补丁"), (BD5_HASH, "hash 旧补丁"), (BD5_OLD, "官方原版")):
        if text.count(old) == 1:
            path.write_text(text.replace(old, BD5_NEW, 1), encoding="utf-8")
            print(f"  [ok]   {path.name}: bd5 自动连接（{label} -> pW）")
            return True
    print(f"  [FAIL] {path.name}: 找不到可替换的 bd5 片段", file=sys.stderr)
    return False


def patch_versions(path: Path) -> None:
    """改引擎页的查询版本号，强制浏览器丢弃旧的 main/index.js。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    old = text
    text = re.sub(r"main\.dart\.js\?v=[0-9a-z]+", f"main.dart.js?v={BUILD}", text)
    text = re.sub(r"js/dist/index\.js\?v=[0-9a-z]+", f"js/dist/index.js?v={BUILD}", text)
    text = re.sub(r"control\.js\?v=[0-9a-z]+", f"control.js?v={BUILD}", text)
    text = text.replace('src="control.js"', f'src="control.js?v={BUILD}"')
    if text != old:
        path.write_text(text, encoding="utf-8")
        print(f"  [ok]   {path.name}: 资源版本 -> {BUILD}")


def patch_insecure(path: Path) -> bool:
    """confirmInsecureConnection：__rdeskAuto 时显式返回 true（真"已确认"）。
    兼容两代：官方原版 / 早一版（裸 return 的旧补丁）。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    if "if(window.__rdeskAuto){console.log" in text:
        print(f"  [skip] {path.name}: confirmInsecure 已打好补丁")
        return True
    if "if(window.__rdeskAuto)return;" in text:
        text = text.replace(
            "if(window.__rdeskAuto)return;",
            'if(window.__rdeskAuto){console.log(new Date+": auto-confirm insecure classic session");return true}',
            1,
        )
        path.write_text(text, encoding="utf-8")
        print(f"  [ok]   {path.name}: confirmInsecure 旧补丁 -> return true")
        return True
    return replace_once(path, INSEC_OLD, INSEC_NEW, "if(window.__rdeskAuto){console.log")


# 「登录即控」：control.js 挂 window.__rdeskCreds（本用户免密 hash 表）与
# window.__rdeskSaveHash（登录成功回传钩子），引擎侧四处接线（各自幂等）：
#   1) handleHash 优先用已存 hash → 不弹密码框；
#   2) 手输密码登录 → 捕获 salt-hash 交给钩子（成功后由 control.js 回传服务端）；
#   3) 密码错误（fs=要求密码 / _s=重输）→ 删本地缓存，防错误 hash 死循环；
#   4) 登录成功路径（peer_info 到达）→ 触发回传。
AUTO_INJECT_OLD = "async handleHash(e){this._hash=e;let i=this._password;"
AUTO_INJECT_NEW = (
    "async handleHash(e){this._hash=e;let i=this._password;"
    'if((!i||i.length===0)&&window.__rdeskCreds&&window.__rdeskCreds[this._id]){'
    "try{i=e0(window.__rdeskCreds[this._id])}catch(_e){i=void 0}"
    'if(i&&i.length>0)this._passwordSource={type:"Undefined"};}'
)
AUTO_CAPTURE_OLD = "this._remember=a;this._password=t;let o="
AUTO_CAPTURE_NEW = (
    "this._remember=a;this._password=t;"
    "try{window.__rdeskSaveHash&&window.__rdeskSaveHash(this._id,"
    't==null?void 0:q6(t),typeof n=="string"&&n.length>0)}catch(_e){}let o='
)
AUTO_ERR_PWD_OLD = (
    'if(n==fs)return this._password=void 0,this.msgbox("input-password",'
    '"Password Required","",""),!0;'
)
AUTO_ERR_PWD_NEW = (
    "if(n==fs)return this._password=void 0,"
    "window.__rdeskCreds&&delete window.__rdeskCreds[this._id],"
    'this.msgbox("input-password","Password Required","",""),!0;'
)
AUTO_ERR_REP_OLD = (
    'if(n==_s)return this._password=void 0,this.msgbox("re-input-password",n,'
    '"Do you want to enter again?"),!0;'
)
AUTO_ERR_REP_NEW = (
    "if(n==_s)return this._password=void 0,"
    "window.__rdeskCreds&&delete window.__rdeskCreds[this._id],"
    'this.msgbox("re-input-password",n,"Do you want to enter again?"),!0;'
)
AUTO_SUCCESS_OLD = (
    "else e.peer_info&&(this._firstFrame=!1,this.handlePeerInfo(e.peer_info));return!0"
)
# 会话结束自动关窗：__rdeskAutoClose 由 control.js 在 ?id= 直连时置位；
# __rdeskSessionOpened 由 AUTO_SUCCESS 置位（真实进过会话）。两者都真时，
# 连接关闭后延时 window.close()——回到管理页卡片页，不再见 RustDesk 主页。
AUTO_CLOSE_OLD = ("close(){var e,i,n,a,t;this._trustedDevice=void 0,")
AUTO_CLOSE_NEW = ("close(){var e,i,n,a,t;"
                  "if(window.__rdeskAutoClose&&window.__rdeskSessionOpened)"
                  "setTimeout(function(){try{window.close()}catch(_e){}},600);"
                  "this._trustedDevice=void 0,")
AUTO_SUCCESS_NEW = (
    "else e.peer_info&&(this._firstFrame=!1,this.handlePeerInfo(e.peer_info));"
    "try{window.__rdeskSessionOpened=!0}catch(_e){}"
    "try{window.__rdeskSaveHash&&window.__rdeskSaveHash(null)}catch(_e){}return!0"
)


def patch_autologin(path: Path) -> bool:
    ok = True
    ok &= replace_once(path, AUTO_INJECT_OLD, AUTO_INJECT_NEW,
                       'window.__rdeskCreds&&window.__rdeskCreds[this._id]')
    ok &= replace_once(path, AUTO_CAPTURE_OLD, AUTO_CAPTURE_NEW,
                       "window.__rdeskSaveHash&&window.__rdeskSaveHash(this._id")
    ok &= replace_once(path, AUTO_ERR_PWD_OLD, AUTO_ERR_PWD_NEW,
                       'delete window.__rdeskCreds[this._id],this.msgbox("input-password')
    ok &= replace_once(path, AUTO_ERR_REP_OLD, AUTO_ERR_REP_NEW,
                       "delete window.__rdeskCreds[this._id],this.msgbox(\"re-input")
    ok &= replace_once(path, AUTO_SUCCESS_OLD, AUTO_SUCCESS_NEW,
                       "window.__rdeskSaveHash&&window.__rdeskSaveHash(null)")
    ok &= replace_once(path, AUTO_CLOSE_OLD, AUTO_CLOSE_NEW,
                       "window.__rdeskAutoClose&&window.__rdeskSessionOpened")
    return ok


def regzip(path: Path) -> None:
    if not path.is_file():
        return
    with path.open("rb") as src, gzip.open(str(path) + ".gz", "wb", compresslevel=9) as dst:
        shutil.copyfileobj(src, dst)
    print(f"  [gz]   {path.name}.gz")


def replace_all(path: Path, pattern: str, new: str, label: str, regex: bool = False) -> bool:
    """全量替换（UI 文本/外链去品牌用）；无匹配视为已处理，幂等。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    if regex:
        text2, n = re.subn(pattern, new, text)
    else:
        n = text.count(pattern)
        text2 = text.replace(pattern, new) if n else text
    if n == 0:
        print(f"  [skip] {path.name}: {label}（无匹配）")
        return True
    path.write_text(text2, encoding="utf-8")
    print(f"  [ok]   {path.name}: {label} ×{n}")
    return True


CONSOLE_MARKER = "linas-console"

def ensure_layout(root: Path) -> Path:
    """入口 = 自研控制台壳页（index.html）；官方引擎页改名 remote.html 供 iframe 内嵌。"""
    shell = root / "index.html"
    engine = root / "remote.html"
    here = Path(__file__).resolve().parent
    if not engine.is_file():
        text = shell.read_text(encoding="utf-8", errors="replace") if shell.is_file() else ""
        if CONSOLE_MARKER not in text:
            shell.rename(engine)
            print("  [ok]   index.html -> remote.html（引擎页改名）")
    # 壳页与脚本每次安装覆盖，与仓库版本一致
    shell_html = (here / "console.html").read_text(encoding="utf-8")
    shell.write_text(shell_html.replace("__BUILD__", BUILD), encoding="utf-8")
    shutil.copy2(here / "console.js", root / "console.js")
    shutil.copy2(here / "control-flutter.js", root / "control.js")  # 引擎引导脚本
    # 官方引擎页引用的 firebase（无外呼占位实现），缺失时引擎启动报错
    for src, dst in (("firebase-app.stub.js", "firebase-app.js"),
                     ("firebase-analytics.stub.js", "firebase-analytics.js"),
                     ("firebase-app.stub.js", "libs/firebase-app.js"),
                     ("firebase-analytics.stub.js", "libs/firebase-analytics.js")):
        if (here / src).is_file():
            shutil.copy2(here / src, root / dst)
    print(f"  [ok]   index.html: Linas 控制台壳页")
    return engine


# ---- 去品牌化（白标）----
# app-name 走官方 custom-config 白标机制（引擎自动进入 custom client 模式）；
# 其余是纯 UI 文本与外链（运行时闭环：外链一律换成 #，不许跳出外部网站）。
DART_BRAND = [
    ('"About RustDesk"', '"关于 Linas 远程桌面"', False),
    ("[RustDeskTerminal]", "[LinasTerminal]", False),
    (r'"https://rustdesk\.com[^"]*"', '"#"', True),
    (r'"https://github\.com/rustdesk[^"]*"', '"#"', True),
]
JS_BRAND = [
    (r'"https://rustdesk\.com[^"]*"', '"#"', True),
    (r'"https://admin\.rustdesk\.com[^"]*"', '"#"', True),
    (r'"https://github\.com/rustdesk[^"]*"', '"#"', True),
    ('"rustdesk docs home"', '"帮助文档"', False),
]

def debrand(root: Path, main: Path, index_js: Path) -> None:
    manifest = root / "manifest.json"
    if manifest.is_file():
        try:
            m = manifest.read_text(encoding="utf-8", errors="replace")
            m2 = m.replace('"name": "rustdesk"', '"name": "Linas 远程桌面"') \
                   .replace('"short_name": "rustdesk"', '"short_name": "远程桌面"')
            if m2 != m:
                manifest.write_text(m2, encoding="utf-8")
                print("  [ok]   manifest.json: 名称改 Linas")
        except Exception as e:
            print(f"  [warn] manifest.json: {e}", file=sys.stderr)
    # 图标（自绘 monitor 图形；生成的文件在本脚本目录）
    here = Path(__file__).resolve().parent
    for src, dst in (("favicon.svg", "favicon.svg"),
                     ("icon-192.png", "icons/Icon-192.png"),
                     ("icon-512.png", "icons/Icon-512.png")):
        p = here / src
        if p.is_file() and (root / dst).parent.is_dir():
            shutil.copy2(p, root / dst)
    print("  [ok]   favicon/icons: Linas 图标")
    if main.is_file():
        for old, new, is_re in DART_BRAND:
            replace_all(main, old, new, f"main.dart.js 去品牌 {old[:24]!r}", is_re)
    if index_js.is_file():
        for old, new, is_re in JS_BRAND:
            replace_all(index_js, old, new, f"index.js 去品牌 {old[:24]!r}", is_re)


def patch_engine_page(engine: Path) -> None:
    """remote.html：标题/白标 app-name/CSP/版本号。"""
    text = engine.read_text(encoding="utf-8", errors="replace")
    old = text
    # 清理旧版本误注入注释的 app-name（幂等修复）
    text = text.replace("local-assets = Y\napp-name = Linas` (or", "local-assets = Y` (or", 1)
    text = text.replace("<title>RustDesk</title>", "<title>远程桌面</title>")
    text = text.replace('content="RustDesk"', 'content="远程桌面"')
    # CSP meta：放行 data: 的 WebCodecs 探测样本（无此会永远掉进 wasm ffmpeg 软解）
    if "media-src 'self' blob:''" not in text and "media-src 'self' blob: data:" not in text:
        text = text.replace("media-src 'self' blob:;", "media-src 'self' blob: data:;", 1)
    # 官方白标机制：custom-config 增加 app-name → 引擎所有 app-name 判断进入自定义模式
    if "app-name = Linas" not in text:
        text = text.replace("local-assets = Y", "local-assets = Y\napp-name = Linas", 1)
    if text != old:
        engine.write_text(text, encoding="utf-8")
        print("  [ok]   remote.html: 标题/app-name/CSP 白标")
    if CSP_OLD in text:
        engine.write_text(text.replace(CSP_OLD, CSP_NEW, 1), encoding="utf-8")
        print("  [ok]   remote.html: connect-src 放行 data:/blob:")
    patch_versions(engine)


def patch_root(root: Path) -> bool:
    print(f"== {root}")
    if not root.is_dir():
        print(f"  [FAIL] 目录不存在", file=sys.stderr)
        return False

    ok = True
    engine = ensure_layout(root)
    main = root / "main.dart.js"
    index_js = root / "js/dist/index.js"
    if main.is_file():
        ok &= patch_bd5(main)
        ok &= replace_once(main, Aoz_OLD, Aoz_NEW, Aoz_NEW)
    else:
        print("  [warn] 没有 main.dart.js（legacy/engine-only 安装，跳过 Flutter 补丁）")

    if index_js.is_file():
        ok &= replace_once(index_js, Yr_OLD, Yr_NEW, Yr_NEW)
        ok &= replace_once(index_js, H6_OLD, H6_NEW, H6_NEW)
        ok &= replace_once(index_js, SEC_OLD, SEC_NEW, "await this.handleHash(t.hash)")
        ok &= patch_insecure(index_js)
        ok &= replace_once(index_js, PRESET_OLD, PRESET_NEW, PRESET_NEW)
        ok &= replace_once(index_js, HASH_SHARED_OLD, HASH_SHARED_NEW, HASH_SHARED_NEW)
        ok &= replace_once(index_js, HASH_OPT_OLD, HASH_OPT_NEW, HASH_OPT_NEW)
        ok &= replace_once(index_js, HASH_AB_OLD, HASH_AB_NEW, HASH_AB_NEW)
        ok &= replace_once(index_js, LOGIN_OPT_OLD, LOGIN_OPT_NEW, LOGIN_OPT_NEW)
        ok &= patch_autologin(index_js)
    else:
        print("  [FAIL] 缺少 js/dist/index.js", file=sys.stderr)
        ok = False

    debrand(root, main, index_js)
    if engine.is_file():
        patch_engine_page(engine)

    for p in (main, index_js, engine, root / "index.html", root / "control.js",
              root / "console.js"):
        regzip(p)
    return ok


def main() -> int:
    roots = [Path(p).resolve() for p in sys.argv[1:]]
    if not roots:
        print(__doc__, file=sys.stderr)
        return 2
    ok = True
    for root in roots:
        ok &= patch_root(root)
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
