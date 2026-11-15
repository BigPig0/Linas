# 离线下载收尾计划（P2.1 / P2.2）

> 版本：1.0 ｜ 更新时间：2026-11-15 ｜ 对应设计：`doc/download_design.md`
>
> 背景：离线下载（HTTP 直链 + BT/libtorrent）主功能已交付并通过 e2e。
> 本计划列出 v1 验收前必须补齐的收尾项（P2.1）与体验增强项（P2.2），
> 按优先级执行；每完成一项更新本文件的「状态」列并随代码一起提交。

## 0. 现状

已实现（见 `download_design.md` §17）：

- HTTP(S) 直链：Range 续传、重定向、暂停/取消、单任务限速（uvnetplus 客户端令牌桶）。
- BT：磁力 / `.torrent`、元数据落库、文件选择、顺序下载、单任务限速、
  做种与分享率/时间上限（全局 + 单任务覆盖）、resume 持久化与重启恢复。
- 任务状态机、持久化、并发槽位、目标根白名单、配额/磁盘检查、完成后移动并写文件索引。
- Web：文件页入口、创建弹窗（含限速/做种上限）、任务列表/详情（Tracker/Peer/文件选择）、
  BT 全局设置、WebSocket `download.task` 实时进度。

P2.2 已完成 #1–#5（自动入库、列表增强、批量操作、HTTP 高级项、SHA-256 校验；
每任务代理受限于 uvnetplus 客户端级代理），#6–#7 见下表。
工作量按单人估算，仅用于排序。

## 1. P2.1 v1 收尾（本会话完成）

| # | 任务 | 现状 / 缺口 | 估算 | 状态 |
|---|---|---|---|---|
| 1 | 完成/失败通知 | `download.done/error` 只进事件总线，未接 `CNotifier` | 0.5d | 已完成 |
| 2 | 单任务限速 UI | 后端 `/limits` 已有，Web 详情无入口；详情也不返回当前限速 | 0.5d | 已完成 |
| 3 | 失败任务重试 | 失败后无显式重试入口（`resume` 虽能把 failed 置回队列，但语义不清） | 1d | 已完成 |
| 4 | 删除任务清理完整性 | 暂存/resume/`.torrent` 已清；缺「`.linas-downloads` 空目录回收」与回归用例 | 0.5d | 已完成 |
| 5 | 测试补齐 | 重定向、失败重试、限速 API、超配额失败、通知、删除清理 | 1.5–2d | 已完成 |
| 6 | 文档与事件契约 | `download.done/error` 字段、重试语义、配置项未固化 | 0.5d | 已完成 |

### 1.1 验收标准

1. 任务完成/失败时，若配置了 `[Notify]` 通道，会收到一条通知
   （标题含任务名、正文含落点或错误原因）；未配置通道时静默，不影响下载。
2. Web 任务详情可查看并修改该任务的上/下行限速（KB/s），保存后立即生效；
   HTTP 与 BT 任务都支持，0 表示回落到全局限速。
3. `failed` 任务可「重试」：HTTP 从 `.part` 续传，BT 重新加种（保留 resume 进度）；
   重试后状态回到 `queued`，错误信息清空；非失败任务调用返回 409。
4. 删除任务后不再残留暂存目录、resume、`.torrent`；`.linas-downloads` 为空时一并回收；
   删除已完成任务的数据时仍严格限制在目标根内。
5. e2e 覆盖上述路径；单测保持全绿。
6. `download_design.md` 与本文档的配置/接口/事件说明和实现一致。

## 2. P2.2 体验与可靠性（后续迭代）

> P2.1 六项已全部落地：单测 224/224，下载 e2e 90/90。
> P2.2 #1–#5 已落地（#4 的每任务代理除外）：单测 225/225、下载 e2e 120/120、
> 全量 smoke 630 通过（仅宿主机 `linas-web` 占用端口导致的已知失败
> `linas-web HTTPS 监听`）。

| # | 任务 | 说明 | 估算 | 状态 |
|---|---|---|---|---|
| 1 | 完成后自动入库 | 落点在媒体库根下时立即索引/刮削（`[Download] autoIndexMedia`，复用 `CMediaLibrary::IndexFile`，非媒体根为空操作） | 1d | 已完成 |
| 2 | 任务列表增强 | 服务端排序（白名单列）/状态筛选/分页 + `total`；Web 下拉与翻页；自动刷新越界回退 | 1–1.5d | 已完成 |
| 3 | 批量操作 | 暂停全部 / 继续全部 / 清空已结束（`POST /api/downloads/batch`，仅本人任务，单次 ≤500 条） | 1d | 已完成 |
| 4 | HTTP 高级选项 | User-Agent / Referer 可按任务设置（Web 创建弹窗已提供）；每任务代理仍需先扩展 uvnetplus（当前代理为客户端级），暂不做 | 1.5–2d | 已完成（代理除外） |
| 5 | 完整性校验 | 可选 `sha256`，落位前比对，失败置 `failed` 并保留现场；多文件种子跳过 | 1d | 已完成 |
| 6 | HTTP/2 下载限速 | 当前仅 HTTP/1.x 生效（H2 需窗口控制）；离线下载默认走 1.1，暂不影响使用 | 1d | 暂缓 |
| 7 | 每用户独立 BT session | v1 明确不做；多用户隔离更强、资源开销更大 | 3–5d | 不做（v1） |

### 2.1 本轮落点（P2.2 #1–#3）

- 自动入库：`CDownloadManager::IndexMedia` 在两条落位路径后调用；
  `CMediaLibrary::IndexFile` 自带「非媒体扩展名 / 不在媒体根 / 扫描器忙」保护，
  对普通下载目标是安全空操作。e2e 用真实 1×1 PNG + `media` 表断言。
- 列表：`CDownloadStore::ListFiltered`（排序字段白名单、`total` 计数、
  `limit ≤ 500`、`offset` 上限 1e6），旧 `List` 委托给它保持兼容。
- 批量：`CDownloadManager::BatchAction`；`clear` 的 `status` 为空 = 全部终态，
  指定时仅允许 `done/cancelled/failed`；只读令牌 403。
- HTTP 高级项：`userAgent` / `referer` 写入 `options_json`，请求时设置；
  API 校验长度与 CR/LF。uvnetplus 修正：自定义 `User-Agent` 不再重复追加默认头。
- 完整性校验：`sha256`（64 hex）落位前比对，不匹配 `failed`（保留 `.part`/
  暂存目录便于排查）；e2e 覆盖匹配/不匹配/非法参数。

## 3. 明确不做 / 远期（保持设计 §1.2）

- RSS 自动订阅、做种计划、WebSeed 优化、私有站点认证插件。
- `file://`、FTP/SFTP 来源；服务端代抓种子 URL（SSRF 风险）。
- 多 session / 每用户独立监听端口（如需再做，见 P2.2 #7）。

## 4. 客户端配合（另一 agent）

服务端已提供、客户端可直接接入：

- `GET /api/downloads/roots`：目标位置下拉（含剩余空间）。
- `GET /api/downloads/<id>`：进度、限速、文件清单、Tracker、Peer、`finalPath`。
- `POST /api/downloads/<id>/retry`：失败重试。
- `POST /api/downloads/<id>/limits`：单任务限速。
- `GET /api/downloads?...&sort=&order=&limit=&offset=`：服务端排序/分页，
  返回 `{tasks,total,limit,offset}`（客户端可直接做虚拟列表）。
- `POST /api/downloads/batch`：批量 pause/resume/clear（客户端「全部暂停」等入口）。
- `download.done` / `download.error`：通知中心与「打开所在文件夹」。

## 5. 验证方式

```bash
ROOT=/home/user/code; INSTALL=$HOME/install
cmake -S $ROOT/Linas -B $ROOT/build/Linas \
      -DCMAKE_INSTALL_PREFIX=$INSTALL -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/Linas            # 不加 -j
cd $ROOT/Linas
../build/Linas/bin/linas_test_runner        # 单测
python3 tests/e2e/download.py \
  --web ../build/Linas/bin/linas-web --conf /tmp/opencode/e2e_conf/linas.conf --www www
python3 tests/e2e/smoke.py \
  --web ../build/Linas/bin/linas-web --share ../build/Linas/bin/linas-share \
  --conf /tmp/opencode/e2e_conf/linas.conf --www www --skip-ftp
```

## 6. 进度记录

| 日期 | 内容 | 提交 |
|---|---|---|
| 2026-11-15 | 计划落盘 | — |
| 2026-11-15 | P2.1-1 完成/失败通知 | 见 git log |
| 2026-11-15 | P2.1-2 单任务限速 UI | 见 git log |
| 2026-11-15 | P2.1-3 失败重试 | 见 git log |
| 2026-11-15 | P2.1-4 清理完整性 | 见 git log |
| 2026-11-15 | P2.1-5 测试补齐 | 见 git log |
| 2026-11-15 | P2.1-6 文档与事件契约 | 见 git log |
| 2026-11-15 | P2.2-1 完成后自动入库（媒体） | 见 git log |
| 2026-11-15 | P2.2-2 任务列表排序/筛选/分页 + Web 翻页 | 见 git log |
| 2026-11-15 | P2.2-3 批量暂停/继续/清空 + 测试与文档 | 见 git log |
| 2026-11-15 | P2.2-4 按任务 User-Agent / Referer（代理除外） | 见 git log |
| 2026-11-15 | P2.2-5 可选 SHA-256 完整性校验 | 见 git log |
