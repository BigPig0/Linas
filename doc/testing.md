# 测试与回归

Linas 的自动化回归分三层，一条命令可跑完：

| 层 | 位置 | 覆盖 | 耗时 |
|---|---|---|---|
| 单元测试 | `tests/test_*.cpp`（`linas_test_runner`，169 例） | 纯逻辑：配置写回、SQL 方言、权限矩阵、回收站、分享链接、文件签名、地理索引、备份差异清单/块级清单与完整校验、坏块定位、多目标备份校验、审计统计分桶、口令强度、元数据代理模式解析、相册日期分组与 v8→v9 升级回填、缩略图 seek/时长、数据库维护（quick_check/optimize/vacuum/缺失缩略图） | < 2s |
| 端到端冒烟 | `tests/e2e/smoke.py`（455 项） | 真实 `linas-share` + `linas-web` 进程：API、Range、文件管理器、回收站、分享链接、备份浏览/恢复/完整校验/坏块定位、用户组/功能权限/影视路径 ACL、用户组默认值与权限控制、WebDAV 同端口 `/dav`（PROPFIND/PUT/GET/DELETE/无凭据）、重复检测、转封装与可选压缩、**WebDAV（PROPFIND/PUT/GET/Range/MKCOL/DELETE/COPY/MOVE/鉴权/越界/服务白名单/软链边界/暂存文件拦截）**、**SFTP（上传/下载/删除/软链边界/回收站与临时文件隐藏）**、**FTP（登录/上传/覆盖/删除/软链边界/REST 断点续传/暂存文件拦截）**、**SMB（登录/上传/下载/删除/回收站/软链边界/暂存前缀）**、数据库诊断/维护、多目标备份（浏览/恢复/镜像清理/校验标注/取消与实时进度/原子写入）、审计统计（分桶/排行/越权）、**元数据刮削经 mock HTTP 代理（绝对 URI/Basic 认证）** | ~25s |
| 前端冒烟 | `scripts/frontend_smoke.js`（12 页） | 在 Node 里加载 `www/app.js` 并渲染各页面，抓未声明变量/渲染异常 | < 2s |
| 前端交互 | `scripts/frontend_interact.js`（239 项） | Node + 最小 DOM 桩驱动真实交互：登录成功/失败、401 回登录页、相册查询参数（按月/日/地点/类型/格式/人物/AI 标注）、无限滚动第二页、媒体搜索/排序、空状态、收藏就地更新、toast/异步确认框、备份校验徽标/详情、共享编辑完整表单/字段回填、用户组/功能 ACL、影视/音乐库多路径增删与路径权限、TMDB 令牌/Key 设置、上传进度/失败/取消、灯箱手势、多选/Shift 范围/批量更新、主题切换/持久化、时间轴聚合、灯箱预加载、拖拽上传、URL 状态/滚动记忆、全局快捷键、骨架屏、HTML 转义 | < 2s |
| 备份高级分支 | e2e | 镜像（源删→目标删）、版本化轮转（keepCount）、SHA-1 校验计数、失败原因与执行历史 |
| 刮削/转码对拍 | e2e 内置 mock provider + 真实 libx264 | mock 按**真实 TMDB 响应格式**返回搜索/详情/海报，刮削请求经 mock HTTP 代理并校验绝对 URI/Basic 认证，校验写回的简介/题材/评分/海报；转码校验 fMP4 盒结构与按 maxHeight 缩放 | ~10s |
| MySQL 后端 e2e | `tests/e2e/smoke.py --db-backend mysql` | 同一套 455 项用例跑在 MySQL/MariaDB 后端上 | ~25s |
| 通知通道 | `tests/e2e/notify.py` | 内置假 Webhook/假 SMTP：备份失败与健康降级通知的 JSON 与邮件头/正文 | ~20s |
| 依赖回归 | `uvnetplus/test_runner` | 网络库 147 个用例（uvnetplus 自带） | ~4 分钟 |

## 常用命令

```bash
# 全量（构建 -j1 + uvnetplus + 单测 + 端到端）
bash scripts/ci.sh

# 快速：跳过端到端与 uvnetplus
SKIP_E2E=1 SKIP_UVNETPLUS=1 bash scripts/ci.sh

# 只跑单元测试（ctest）
ctest --test-dir ../build/Linas --output-on-failure

# 只跑某个用例
../build/Linas/bin/linas_test_runner Share        # 名字含 Share
../build/Linas/bin/linas_test_runner --filter Trash
```

## 写测试的约定

- 用例放在 `tests/test_*.cpp`，用 `TEST_CASE(名字)` 静态注册；断言用
  `CHECK/CHECK_EQ/CHECK_NE/CHECK_CONTAINS/CHECK_NOT_CONTAINS`（失败即返回）。
- 临时文件统一放 `/tmp/linas_test_*`，用例结束前删除；数据库用独立 sqlite 文件。
- 需要「真实样张」的用例放 `tests/fixtures/`（如 `exif_gps.jpg`：320×240 JPEG，含
  Make/Model/DateTimeOriginal 与 GPS 31°13′48″N / 121°28′12″E，已被 PIL 与 easyexif
  两方独立读取验证；`sample.mp4` 供转封装用例）。路径通过编译期宏
  `LINAS_TEST_FIXTURES_DIR` 注入，不要写死绝对路径。
- 纯逻辑优先：需要启动进程的验证放到 `tests/e2e/smoke.py`。
- 新增对外能力时**同时**补一条单测或一条 e2e 断言（提交信息里写明"实测/用例"）。

## 前端一致性检查

```bash
python3 scripts/check_frontend.py
```

- **DOM id**：`app.js` 里 `$('x')` / `getElementById('x')` / `querySelector('#x')` 引用的 id，
  必须存在于 `index.html` 或由 `app.js` 动态创建（`el.id = 'x'` / 模板里的 `id="x"`）。
- **API 路径**：`api('/api/...')` 的字面量路径必须命中后端路由（规则同 `doc/api.md` 校验）。
- 已做「注入错误 → 必须报错 → 还原 → 必须通过」的自检；接入 `scripts/ci.sh`。
- 注意：这是**静态**检查，不能替代浏览器里的交互验证（本机无桌面会话时用它兜底）。

## CSP / 安全响应头检查

```bash
python3 scripts/check_csp.py
```

- 管理页在 `script-src 'self'` 下运行：禁止内联 `<script>` 与内联事件处理器，
  首屏主题必须是外部脚本 `www/theme-init.js`。
- 检查 `api_server_util.h` 的安全头/CSP 定义、请求入口的 `SetSecurityHeaders()`，
  以及每个原始 `WriteHead` 附近是否追加了 `SecurityHeaders()`。
- 接入 `scripts/ci.sh`；运行时另有 e2e 对首页与 JSON 接口做头部断言。

## 覆盖率（gcov，零外部依赖）

```bash
bash scripts/coverage.sh            # 构建（Debug+--coverage）→ 跑单测+e2e → 报告 + 门槛
bash scripts/coverage.sh --html     # 另生成 build/Linas/coverage/report.html
bash scripts/coverage.sh --no-gate  # 只报告，不执行门槛检查
SKIP_E2E=1 bash scripts/coverage.sh # 只跑单测（更快）
MIN_TOTAL=60 MIN_FILE=30 bash scripts/coverage.sh   # 自定义门槛
```

- 脚本会自动选用与 `g++` **同版本**的 `gcov-N`（版本不匹配时 gcov 会拒绝读取 `.gcno`）。
- 报告按源文件列出「行覆盖」，按覆盖率升序、最差在前，末尾给合计与分档分布。
- **门槛（硬门禁）**：合计行覆盖率 < `MIN_TOTAL`（默认 55%）或任一文件 < `MIN_FILE`
  （默认 20%）时以非 0 退出；`--no-gate` 仅报告。GitHub Actions 的 `coverage` job
  每周一 03:00 UTC 定时跑 `coverage.sh --html`（也可手动触发），不达标即任务失败，
  并归档 HTML 报告。
- 当前基线：**13618/18967 = 71.8%**（44 个实现文件；169 单测 + 455 项 e2e 之后），
  已无 <30% 的文件。覆盖率低的主要是
  `api_server.cpp` 的边角分支、`exif_parser`（薄封装）与 `backup/storage` 的
  运维分支；纯逻辑模块（`sql`/`bandwidth`/`share_access`/`metrics_bucket`/`event_bus`）为 100%。
  加入 WebDAV/SFTP 的 e2e 后，`share/webdav_share.cpp` 从 0% 提升到 72.7%。
- 覆盖率构建是 `-O0`，**不要**用它做性能测试或安装产物；`ci.sh` 与 `package.sh`
  已显式传 `-DLINAS_COVERAGE=OFF`，避免复用覆盖率缓存。

## 发行包

```bash
bash scripts/package.sh              # 产物 dist/linas-<版本>-<日期>-<arch>.tar.xz
bash scripts/package.sh --skip-build # 复用现有构建（需为 Release）
```

包内含 `prefix/`（标准安装布局）、`install.sh`、`SHA256SUMS`、`README`。
自检方式：解压 → `sha256sum -c SHA256SUMS` → `./install.sh --prefix <临时目录> --no-user`
→ 用安装后的 conf 启动 → `curl /api/bootstrap` 应返回 `{"needed":true,...}`；
再次安装同一前缀时 conf 必须保留。

## pre-push 钩子

```bash
git config core.hooksPath scripts/hooks
chmod +x scripts/hooks/pre-push
```

推送 `master/main` 前自动跑"构建 + 单测"（`SKIP_PRE_PUSH=1 git push` 跳过，
`E2E=1 git push` 连端到端一起跑）。

## GitHub Actions

`.github/workflows/ci.yml` 为模板：仓库镜像到 GitHub 后可直接使用；步骤与
`scripts/ci.sh` 一致。Gitee 侧请用 `scripts/ci.sh`（或自建 runner 调用它）。

### CI 依赖准备

`scripts/ci.sh` 假定依赖已安装到 `$HOME/install`（`INSTALL_PREFIX` 可覆盖）。
依赖构建顺序（各仓库单独构建，均单线程）：

```bash
for p in libuv pugixml cJSON mbedtls zlib util crypto uvlogplus uvnetplus ludb; do
    cmake -S /path/to/$p -B ../build/$p -DCMAKE_INSTALL_PREFIX=$HOME/install \
          -DCMAKE_BUILD_TYPE=Release
    cmake --build ../build/$p -j1
    cmake --install ../build/$p
done
```

## 已知限制

- 端到端脚本在缺少 `impacket`/`paramiko` 时自动跳过 SMB/SFTP 段（本机已安装，默认执行）。
- `tests/e2e/smoke.py` 使用随机端口，可与正在运行的本机实例共存。
- 需要 root/真机的功能（RAID、磁盘休眠、SMART 自检）只做解析层与接口验证，
  详见 `doc/design.md` 对应章节的"实测"备注。
