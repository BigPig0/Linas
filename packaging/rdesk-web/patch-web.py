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

BUILD = "20261210d"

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
    "_id=_u.get('id');if(_id){window.__rdeskAuto=1;window.__rdeskNoHome=1;try{"
    + BD5_CALL_NEW +
    "}catch(_e){window.__rdeskAuto=0;console.warn('[rdesk-web] auto connect failed',_e);"
    "setTimeout(function(){try{window.close()}catch(_e){}},800)}"
    "return}}}catch(_e){}\nif(c.length===0)return"
)
BD5_MARKER = "_m==='terminal-admin'"
# P1 单功能窗口：?id= 直连时置 __rdeskNoHome，主页构建（ajj.B）直接返回空
# Scaffold——首页（连接框 + 四标签）不再渲染；会话是压在根 Navigator 上的
# 整页路由 + 全局对话框浮层，均不受影响。
# 已打 bd5 旧补丁的安装原地升级：在 window.__rdeskAuto=1 后补 NoHome 标记。
NOHOME_FLAG_OLD = "window.__rdeskAuto=1;try{"
NOHOME_FLAG_NEW = "window.__rdeskAuto=1;window.__rdeskNoHome=1;try{"
NOHOME_FLAG_MARKER = "window.__rdeskNoHome=1;try{"
# bd5 兜底：A.pW 同步抛错（罕见）→ 空首页会永远挂着，直接关窗。
AUTOFAIL_OLD = "catch(_e){window.__rdeskAuto=0;console.warn('[rdesk-web] auto connect failed',_e)}"
AUTOFAIL_NEW = ("catch(_e){window.__rdeskAuto=0;console.warn('[rdesk-web] auto connect failed',_e);"
                "setTimeout(function(){try{window.close()}catch(_e){}},800)}")
AUTOFAIL_MARKER = "window.close()}catch(_e){}},800)"
# 空白首页：ajj.B 是主窗口「首页」的构建（Scaffold(标题栏 + 连接页)）。
NOHOME_B_OLD = (
    "B(a){var s,r=null\n"
    "$.cN().Q=!0\n"
    "this.bd5(a)\n"
    "$.u()\n"
    "s=this.c\n"
    "return A.Cb(A.bTb(s.e,!0,A.N($.ai().W(\"getByName\",[\"app-name\"])+\" (Preview)\""
    ",r,r,r,r,r,r,r,r,r,r,r,r,r,r,r)),r,s,r)}"
)
NOHOME_B_NEW = (
    "B(a){var s,r=null\n"
    "$.cN().Q=!0\n"
    "this.bd5(a)\n"
    "$.u()\n"
    "if(window.__rdeskNoHome)return A.Cb(r,r,r,r)\n"
    "s=this.c\n"
    "return A.Cb(A.bTb(s.e,!0,A.N($.ai().W(\"getByName\",[\"app-name\"])+\" (Preview)\""
    ",r,r,r,r,r,r,r,r,r,r,r,r,r,r,r)),r,s,r)}"
)
NOHOME_B_MARKER = "if(window.__rdeskNoHome)return A.Cb"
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
CSP_OLD = "connect-src 'self' wss://nas.example.com:27080 wss://192.0.2.10:27080;"
CSP_NEW = (
    "connect-src 'self' wss://nas.example.com:27080 "
    "wss://192.0.2.10:27080 data: blob:;"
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
# __rdeskSessionOpened / __rdeskPeerInfoTs 由 AUTO_SUCCESS 置位（真实进过会话/
# 最近一次会话建立时间戳）。
# V3（重连保护）：连接断开弹框的 close() 同时也是「重连倒计时」弹框的关闭路径——
# 倒计时到点引擎开始自动重连时同样会调 close()，V2 一律关窗会把重连中的标签
# 一起关掉。V3 区分两种情况：进过会话（SessionOpened）时不再立即关窗，而是
# 观察 6 秒——期间出现新的 PeerInfo（__rdeskPeerInfoTs 刷新）= 重连成功，保留
# 标签继续远控；否则判定真结束 → 关窗 + 兜底提示页。未进过会话（密码取消/
# 连接失败）保持原 2 秒关窗（留出错弹窗阅读时间）。
# window.close() 无效（地址栏直开的窗口）时，再把 body 换成极简提示页，
# 绝不回落引擎首页。
AUTO_CLOSE_OLD = ("close(){var e,i,n,a,t;this._trustedDevice=void 0,")
_FALLBACK_PAGE = ('<div style="display:flex;height:100vh;align-items:center;'
                  'justify-content:center;font-family:system-ui,sans-serif;'
                  'font-size:14px;color:#666;background:#fff">\u4f1a\u8bdd\u5df2\u7ed3\u675f\uff0c\u53ef\u5173\u95ed\u6b64\u6807\u7b7e\u9875\u3002'
                  '</div>')
_CLOSE_FALLBACK_JS = ("try{window.close()}catch(_e){}"
                      "setTimeout(function(){try{document.body.innerHTML='" +
                      _FALLBACK_PAGE + "'}catch(_e){}},300);")
AUTO_CLOSE_V2 = ("close(){var e,i,n,a,t;"
                 "if(window.__rdeskAutoClose)setTimeout(function(){"
                 + _CLOSE_FALLBACK_JS +
                 "},window.__rdeskSessionOpened?600:2000);"
                 "this._trustedDevice=void 0,")
_AUTO_V3_GUARD = ("if(window.__rdeskAutoClose){"
                  "if(window.__rdeskSessionOpened){"
                  "var t0=Date.now();"
                  "var iv=setInterval(function(){"
                  "if((window.__rdeskPeerInfoTs||0)>t0){clearInterval(iv);return;}"
                  "if(Date.now()-t0>6000){clearInterval(iv);" + _CLOSE_FALLBACK_JS + "}"
                  "},500);}"
                  "else{setTimeout(function(){" + _CLOSE_FALLBACK_JS + "},2000);}}")
AUTO_CLOSE_V3 = ("close(){var e,i,n,a,t;" + _AUTO_V3_GUARD + "this._trustedDevice=void 0,")
AUTO_CLOSE_MARKER = "__rdeskPeerInfoTs"
# V3 首版缺陷升级源：守卫少一个函数闭合大括号（},300);},500);} → },300);}},500);}）
_AUTO_V3_BROKEN_SEG = ("if(Date.now()-t0>6000){clearInterval(iv);try{window.close()}catch(_e){}"
                       "setTimeout(function(){try{document.body.innerHTML='" + _FALLBACK_PAGE +
                       "'}catch(_e){}},300);},500);}")
_AUTO_V3_FIXED_SEG = ("if(Date.now()-t0>6000){clearInterval(iv);try{window.close()}catch(_e){}"
                      "setTimeout(function(){try{document.body.innerHTML='" + _FALLBACK_PAGE +
                      "'}catch(_e){}},300);}},500);}")
# 历史形态升级源（1）UP_NEW 变体：},300)},window...（无分号）
AUTO_CLOSE_UP2_OLD = ("if(window.__rdeskAutoClose)setTimeout(function(){"
                      "try{window.close()}catch(_e){}"
                      "setTimeout(function(){try{document.body.innerHTML='" + _FALLBACK_PAGE +
                      "'}catch(_e){}},300)"
                      "},window.__rdeskSessionOpened?600:2000);")
# 历史形态升级源（2）V2 变体：},300);},window...（_CLOSE_FALLBACK_JS 生成）
AUTO_CLOSE_V2SEG_OLD = ("if(window.__rdeskAutoClose)setTimeout(function(){"
                        + _CLOSE_FALLBACK_JS +
                        "},window.__rdeskSessionOpened?600:2000);")
# 已打上一版自动关窗补丁的安装原地升级
AUTO_CLOSE_UP_OLD = ("if(window.__rdeskAutoClose&&window.__rdeskSessionOpened)"
                     "setTimeout(function(){try{window.close()}catch(_e){}},600);")
AUTO_SUCCESS_NEW = (
    "else e.peer_info&&(this._firstFrame=!1,this.handlePeerInfo(e.peer_info));"
    "try{window.__rdeskSessionOpened=!0;window.__rdeskPeerInfoTs=Date.now()}catch(_e){}"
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
    # V3 首版缺陷修复升级：守卫缺函数闭合大括号（先于其它分支判断——
    # 缺陷版已含 __rdeskPeerInfoTs 标记，否则会被幂等跳过）
    text2 = path.read_text(encoding="utf-8", errors="replace")
    if ('}},500);}' not in text2 and _AUTO_V3_BROKEN_SEG in text2):
        path.write_text(text2.replace(_AUTO_V3_BROKEN_SEG, _AUTO_V3_FIXED_SEG, 1),
                        encoding="utf-8")
        print(f"  [ok]   {path.name}: 自动关窗修复（守卫缺右括号）")
    # 注入文本转义升级：裸 UTF-8 中文 → \uXXXX（该文件既有非 ASCII 均为转义
    # 形式，裸中文在非 UTF-8 解码路径下乱码；替换后 '会话已结束' 消失，幂等）
    if '会话已结束' in text2:
        esc = ''.join('\\u%04x' % ord(c) for c in '会话已结束，可关闭此标签页。')
        path.write_text(text2.replace('会话已结束，可关闭此标签页。', esc),
                        encoding="utf-8")
        print(f"  [ok]   {path.name}: 兜底提示文本转义（防乱码）")
    # PeerInfoTs 时间戳升级：已打 SessionOpened 版 → 增加时间戳（V3 重连保护依赖）
    # 注意：标记用「PeerInfoTs=Date.now()」（写侧唯一）——close 守卫里有
    # __rdeskPeerInfoTs 读侧引用，不能用作幂等标记。
    text0 = path.read_text(encoding="utf-8", errors="replace")
    if ('__rdeskPeerInfoTs=Date.now()' not in text0
            and 'try{window.__rdeskSessionOpened=!0}catch(_e){}' in text0):
        path.write_text(text0.replace(
            'try{window.__rdeskSessionOpened=!0}catch(_e){}',
            'try{window.__rdeskSessionOpened=!0;'
            'window.__rdeskPeerInfoTs=Date.now()}catch(_e){}', 1), encoding="utf-8")
        print(f"  [ok]   {path.name}: 自动关窗升级（PeerInfoTs 时间戳）")
    # 老安装升级：saveHash 已打但无 SessionOpened/PeerInfoTs（现场形态）——
    # 在 handlePeerInfo 之后注入两个标记（替换后 marker 变化，幂等）
    text1 = path.read_text(encoding="utf-8", errors="replace")
    if ('__rdeskPeerInfoTs=Date.now()' not in text1
            and 'this.handlePeerInfo(e.peer_info));try{window.__rdeskSaveHash' in text1):
        path.write_text(text1.replace(
            'this.handlePeerInfo(e.peer_info));try{window.__rdeskSaveHash',
            'this.handlePeerInfo(e.peer_info));try{window.__rdeskSessionOpened=!0;'
            'window.__rdeskPeerInfoTs=Date.now()}catch(_e){}try{window.__rdeskSaveHash', 1),
            encoding="utf-8")
        print(f"  [ok]   {path.name}: 自动关窗升级（SessionOpened+PeerInfoTs 注入）")
    # 自动关窗升级链：V3（重连保护；任一历史形态 → 原地升级）→ 官方原版
    if AUTO_CLOSE_MARKER in path.read_text(encoding="utf-8", errors="replace"):
        print(f"  [skip] {path.name}: 自动关窗已是 V3（重连保护）")
    elif AUTO_CLOSE_UP2_OLD in path.read_text(encoding="utf-8", errors="replace"):
        ok &= replace_once(path, AUTO_CLOSE_UP2_OLD, _AUTO_V3_GUARD, AUTO_CLOSE_MARKER)
    elif AUTO_CLOSE_V2SEG_OLD in path.read_text(encoding="utf-8", errors="replace"):
        ok &= replace_once(path, AUTO_CLOSE_V2SEG_OLD, _AUTO_V3_GUARD, AUTO_CLOSE_MARKER)
    else:
        ok &= replace_once(path, AUTO_CLOSE_OLD, AUTO_CLOSE_V3, AUTO_CLOSE_MARKER)
    return ok


def patch_single_window(path: Path) -> bool:
    """P1 单功能窗口：?id= 直连时不渲染引擎首页（连接框 + 四标签）。
    - bd5 已有补丁：补 __rdeskNoHome 标记（原地升级）
    - bd5 原版：直接打含标记的新补丁
    - ajj.B 主页构建：__rdeskNoHome 时返回空 Scaffold
    - bd5 自动连接同步失败：关窗兜底"""
    ok = True
    text = path.read_text(encoding="utf-8", errors="replace")
    if NOHOME_B_MARKER not in text:
        ok &= replace_once(path, NOHOME_B_OLD, NOHOME_B_NEW, NOHOME_B_MARKER)
    else:
        print(f"  [skip] {path.name}: 空白首页已打好补丁")
    if NOHOME_FLAG_MARKER not in text:
        if NOHOME_FLAG_OLD in text:
            ok &= replace_once(path, NOHOME_FLAG_OLD, NOHOME_FLAG_NEW, NOHOME_FLAG_MARKER)
        else:
            # 原版 bd5 由 patch_bd5 处理（BD5_NEW 已含标记）
            print(f"  [skip] {path.name}: bd5 未打补丁，NoHome 标记随 patch_bd5 一起打")
    else:
        print(f"  [skip] {path.name}: NoHome 标记已存在")
    if AUTOFAIL_MARKER not in text:
        if AUTOFAIL_OLD in text:
            ok &= replace_once(path, AUTOFAIL_OLD, AUTOFAIL_NEW, AUTOFAIL_MARKER)
    else:
        print(f"  [skip] {path.name}: bd5 关窗兜底已存在")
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
REDIRECT_MARKER = "rdesk-web 入口跳转器"

def ensure_layout(root: Path) -> Path:
    """引擎页定位（兼容两种部署形态）：
    部署树：www/rdesk.html 与资产同层（root 本身）；
    仓库树：Linas/rdesk.html 在 www 上级（root.parent），资产仍在 www/rdesk-web/。
    唯一入口是 /rdesk.html；rdesk-web/index.html 是退役文件，一律清除。"""
    here = Path(__file__).resolve().parent
    engine = (root / "rdesk.html") if (root / "rdesk.html").is_file() \
        else (root.parent / "rdesk.html")
    if not engine.is_file():
        # 旧安装：引擎页在 rdesk-web/remote.html → 移到根上的 rdesk.html
        old = root / "remote.html"
        old_index = root / "index.html"
        old_index_text = (old_index.read_text(encoding="utf-8", errors="replace")
                          if old_index.is_file() else "")
        if old.is_file():
            old.replace(engine)
            print("  [ok]   rdesk-web/remote.html -> rdesk.html（引擎页迁到根）")
        elif old_index.is_file() and (CONSOLE_MARKER not in old_index_text
                                      and REDIRECT_MARKER not in old_index_text):
            old_index.replace(engine)
            print("  [ok]   index.html -> rdesk.html（引擎页改名）")
    # 退役清理（迁移残留 + 官方 Service Worker：0 引用，残留 SW 会缓存
    # 旧版引擎资源，造成更新不生效/回退）——两形态都执行
    for stale in ("remote.html", "remote.html.gz",
                  "flutter_service_worker.js", "flutter_service_worker.js.gz"):
        # 退役文件可能位于 www 根（部署形态）或 rdesk-web/ 下（仓库形态）
        for base in (root, root / "rdesk-web"):
            stale_path = base / stale
            if stale_path.is_file():
                stale_path.unlink()
                print(f"  [ok]   已移除退役文件 {base.name + '/' if base != root else ''}{stale}")
    shutil.copy2(here / "control-flutter.js", root / "control.js")  # 引擎引导脚本
    # 退役的壳页（早期 iframe 标签控制台），不再属于安装清单
    for stale in ("console.html", "console.js"):
        stale_path = root / stale
        if stale_path.is_file():
            stale_path.unlink()
            gz = stale_path.with_name(stale + ".gz")
            if gz.is_file():
                gz.unlink()
            print(f"  [ok]   已移除退役壳页 {stale}")
    # 旧入口页已退役：远程桌面唯一入口是 /rdesk.html。
    # 不能重建跳转页，也不能让 rdesk-web 安装覆盖 Linas 管理首页。
    def remove_retired_entry(path: Path, require_marker: bool = False) -> None:
        if not path.is_file():
            return
        if require_marker:
            text = path.read_text(encoding="utf-8", errors="replace")
            if REDIRECT_MARKER not in text:
                return
        path.unlink()
        gz = path.with_name(path.name + ".gz")
        if gz.is_file():
            gz.unlink()
        print(f"  [ok]   已清除退役入口 {path}")

    if root.name == "rdesk-web":
        remove_retired_entry(root / "index.html")
        remove_retired_entry(root / "rdesk-entry.js")
    else:
        remove_retired_entry(root / "rdesk-web" / "index.html")
        remove_retired_entry(root / "rdesk-web" / "rdesk-entry.js")
        polluted = root / "index.html"
        if polluted.is_file() and REDIRECT_MARKER in polluted.read_text(
                encoding="utf-8", errors="replace"):
            remove_retired_entry(polluted, require_marker=True)
            raise RuntimeError(
                "www/index.html 被 rdesk-web 跳转器污染；已删除错误页，"
                "请重新安装 Linas 管理前端 www/index.html")

    # 官方引擎页引用的 firebase（无外呼占位实现），缺失时引擎启动报错
    for src, dst in (("firebase-app.stub.js", "firebase-app.js"),
                     ("firebase-analytics.stub.js", "firebase-analytics.js"),
                     ("firebase-app.stub.js", "libs/firebase-app.js"),
                     ("firebase-analytics.stub.js", "libs/firebase-analytics.js")):
        if (here / src).is_file():
            shutil.copy2(here / src, root / dst)
    print(f"  [ok]   rdesk.html: 引擎页（/linas/rdesk.html）")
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
    for src, dst in (("favicon.svg", "favicon.svg"),     # rdesk.html 的 ./favicon.svg 引用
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


# ---- 强制被控端编 VP8（防 wasm 软解 H265@1080p 内存暴胀 OOM；control.js 原方案的结构化版本）----
# control.js 置 window.__rdeskForceVp8=1（默认）；此补丁让 getSupportedDecoding()
# 宣布 prefer=VP8 且只保留 vp8 解码能力 ⇒ 被控端必然 VP8 编码（?codec= 参数仍可覆盖）。
FORCE_CODEC_OLD = (
    'getSupportedDecoding(){let e=this.getOption("codec-preference");'
    'e=="vp8"?e=n0.VP8:'
)
FORCE_CODEC_NEW = (
    'getSupportedDecoding(){let e=this.getOption("codec-preference");'
    'if(window.__rdeskForceVp8)e="vp8";'
    'e=="vp8"?e=n0.VP8:'
)
FORCE_CODEC_MARKER = "if(window.__rdeskForceVp8)e="

FORCE_ABILITY_OLD = (
    "ability_vp9:n||a0(1)?1:0,ability_av1:n||a0(2)?1:0,"
    "ability_h264:n||a0(3)?1:0,ability_h265:n||a0(4)?1:0"
)
FORCE_ABILITY_NEW = (
    "ability_vp9:window.__rdeskForceVp8?0:n||a0(1)?1:0,"
    "ability_av1:window.__rdeskForceVp8?0:n||a0(2)?1:0,"
    "ability_h264:window.__rdeskForceVp8?0:n||a0(3)?1:0,"
    "ability_h265:window.__rdeskForceVp8?0:n||a0(4)?1:0"
)
FORCE_ABILITY_MARKER = "window.__rdeskForceVp8?0:n||a0(1)"

def patch_force_vp8(path: Path) -> bool:
    ok = True
    text = path.read_text(encoding="utf-8", errors="replace")
    if FORCE_CODEC_MARKER not in text:
        if FORCE_CODEC_OLD in text:
            path.write_text(text.replace(FORCE_CODEC_OLD, FORCE_CODEC_NEW, 1), encoding="utf-8")
            print("  [ok]   main.dart.js: 强制 VP8（prefer 注入）")
        else:
            print("  [FAIL] main.dart.js: 找不到 getSupportedDecoding 锚点", file=sys.stderr)
            ok = False
    else:
        print("  [skip] main.dart.js: 强制 VP8 已打补丁")
    text = path.read_text(encoding="utf-8", errors="replace")
    if FORCE_ABILITY_MARKER not in text:
        if FORCE_ABILITY_OLD in text:
            path.write_text(text.replace(FORCE_ABILITY_OLD, FORCE_ABILITY_NEW, 1), encoding="utf-8")
            print("  [ok]   main.dart.js: 非 VP8 解码能力按需关闭")
        else:
            print("  [FAIL] main.dart.js: 找不到 ability 锚点", file=sys.stderr)
            ok = False
    else:
        print("  [skip] main.dart.js: ability 补丁已存在")
    return ok


def patch_engine_page(engine: Path) -> None:
    """引擎页 rdesk.html：标题/白标 app-name/CSP/版本号/加载屏去官方化。"""
    text = engine.read_text(encoding="utf-8", errors="replace")
    old = text
    # ---- 加载屏去 RustDesk 化（logo/转圈/文案）----
    text = re.sub(r'<img src="\./favicon\.svg\?v=[0-9a-f]+" alt="logo" width="256" />',
                  '<img src="rdesk-web/favicon.svg" alt="Linas" width="96" />', text)
    text = re.sub(r'<img src="\./favicon\.svg\?v=[0-9a-f]+" width="32"',
                  '<img src="rdesk-web/favicon.svg" width="20"', text)
    SPIN_OLD = "\n".join([
        '        <div class="page-loading-warp">',
        '          <div class="ant-spin ant-spin-lg ant-spin-spinning">',
        '            <span class="ant-spin-dot ant-spin-dot-spin">',
        '              <i class="ant-spin-dot-item"></i>',
        '              <i class="ant-spin-dot-item"></i>',
        '              <i class="ant-spin-dot-item"></i><i class="ant-spin-dot-item"></i>',
        '            </span>',
        '          </div>',
        '        </div>'])
    SPIN_NEW = "\n".join([
        '        <div class="page-loading-warp">',
        '          <div style="width:34px;height:34px;'
        'border:3px solid rgba(37,99,235,.25);'
        'border-top-color:#2563eb;border-radius:50%;'
        'animation:lrdspin .8s linear infinite"></div>',
        '          <style>@keyframes lrdspin{to{transform:rotate(360deg)}}</style>',
        '        </div>'])
    if SPIN_OLD in text:
        text = text.replace(SPIN_OLD, SPIN_NEW, 1)
    text = text.replace('>RustDesk Web Client V2 Preview<', '>Linas 远程桌面 · 加载中<')
    # 官方 spinner 的死 CSS/动画（加载屏已换自绘圆环，这些规则不再被使用）
    text = re.sub(r'\n\s*\.ant-spin[^{]*\{[^}]*\}', '', text)
    text = re.sub(r'\n\s*@(?:-webkit-)?keyframes antRotate\s*\{(?:[^{}]*\{[^}]*\})*[^{}]*\}', '', text)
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
    # nginx /linas/ 通道的 sub_filter 会把 '/s/' 改写成 '/linas/s/'，误伤
    # Google 字体探测 URL（https://fonts.gstatic.com/s/...）。拆开字面量避开。
    PROBE_OLD = 'probe("https://fonts.gstatic.com/s/" + robotoFontPath)'
    PROBE_NEW = 'probe("https://fonts.gstatic.com/" + "s/" + robotoFontPath)'
    if PROBE_NEW not in text and PROBE_OLD in text:
        text = text.replace(PROBE_OLD, PROBE_NEW, 1)
    if text != old:
        engine.write_text(text, encoding="utf-8")
        print("  [ok]   rdesk.html: 标题/app-name/CSP 白标")
    if CSP_OLD in text:
        engine.write_text(text.replace(CSP_OLD, CSP_NEW, 1), encoding="utf-8")
        print("  [ok]   rdesk.html: connect-src 放行 data:/blob:")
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
        ok &= patch_single_window(main)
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
        ok &= patch_force_vp8(index_js)
    else:
        print("  [FAIL] 缺少 js/dist/index.js", file=sys.stderr)
        ok = False

    debrand(root, main, index_js)
    if engine.is_file():
        patch_engine_page(engine)

    for p in (main, index_js, engine, root / "control.js"):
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
