# linas-privd：特权助手

> 版本：0.1.0 ｜ 状态：P1 实现（mount/umount/mkfs/mdadm/smart/sleep/led）
> 关联：`doc/design.md` §6「进程与权限模型」

## 1. 定位

`linas-privd` 是 Linas 唯一的 root 进程，只负责**少量必须特权的磁盘/存储动作**：

| 动词 | 作用 | 依赖 |
|---|---|---|
| `ping` | 健康检查，返回版本与 uid | — |
| `mount` | `mount(2)` 挂载设备到目录 | — |
| `umount` | `umount2(2)` 卸载 | — |
| `mkfs` | 格式化块设备（必须带确认令牌） | `mkfs.<fstype>` |
| `mdadm` | 组装/停止软 RAID | `mdadm` |
| `smart` | 读取 SMART 健康与属性 | `smartctl` |
| `sleep` | 磁盘休眠 `hdparm -y` | `hdparm` |
| `led` | 磁盘定位灯（写 sysfs `locate`） | 机箱支持 |

它**不做**业务：不监听 TCP、不读写配置文件、不连接数据库、不处理 FTP/SMB/HTTP、
不扫描媒体、不转码。所有审计由 `linas-web` 记录。

## 2. 运行方式

```ini
# packaging/systemd/linas-privd.service
[Service]
Type=simple
User=root
ExecStart=/usr/local/bin/linas-privd \
    --socket /run/linas/priv.sock \
    --socket-mode 0660 \
    --allow-uid <服务账号 uid> \
    --log-config /etc/linas/uvlogplus.properties
Restart=on-failure
NoNewPrivileges=yes
PrivateTmp=yes
ProtectHome=read-only
ProtectSystem=full
```

- 启动时创建 `/run/linas`（`0755 root:linas`）与套接字文件（`0660 root:linas`）；
- 非 root 启动时默认拒绝运行；测试/开发可用 `--allow-nonroot`（仅用于协议测试，
  特权动作会按系统错误失败）；
- 支持 `--socket <path>`、`--socket-mode <octal>`、`--allow-uid <uid>`（可重复）、
  `--allow-gid <gid>`、`--log-config <file>`。

## 3. 协议

- 传输：Unix 域套接字，**按行分隔的 JSON**（UTF-8，一行一个请求/应答）。
- 连接：持久连接；请求可流水线发送，应答按请求顺序返回（服务端串行执行）。
- 请求字段：

```json
{"id":"42","op":"mount","device":"/dev/sdb1","target":"/mnt/data","fstype":"ext4","options":""}
```

- 应答字段：

```json
{"id":"42","ok":true,"data":{"device":"/dev/sdb1","target":"/mnt/data"}}
{"id":"42","ok":false,"error":"mount: Permission denied"}
```

- 单行上限 64 KiB；超长直接断开；未知动词返回 `ok:false`。

### 3.1 动词参数

| op | 参数 | 说明 |
|---|---|---|
| `ping` | — | `data: {version, uid}` |
| `mount` | `device`, `target`, `fstype?`, `options?` | `fstype` 空 = 内核探测；`options` 只允许 `[A-Za-z0-9=,._:-]*` |
| `umount` | `target` | 先普通卸载，`EBUSY` 不强制 |
| `mkfs` | `device`, `fstype`, `confirm` | `confirm` 必须等于 `device`（防误触）；fstype ∈ ext4/xfs/btrfs/vfat/exfat/ntfs |
| `mdadm` | `action`(assemble\|stop), `device?`, `uuid?`, `level?`, `devices?` | `devices` 为设备数组 |
| `smart` | `device` | 返回 `health/detail/temperature/powerOnHours/reallocatedSectors/pendingSectors/crcErrors/mediaErrors/model` |
| `sleep` | `device` | `hdparm -y` |
| `led` | `device`, `on`(bool) | 写 `/sys/class/block/<dev>/device/enclosure*/locate` |

### 3.2 校验（拒绝即返回 `ok:false`，不执行任何命令）

- **设备**：`/dev/<name>`，`<name>` 必须能在 `/sys/block` 找到（含分区：
  `sdX1`、`nvme0n1p1`、`mmcblk0p1`），且 `stat` 为块设备；拒绝软链与 `..`。
- **挂载点**：绝对路径、已存在目录、`realpath` 后不得是 `/`、`/etc`、`/usr`、
  `/boot`、`/proc`、`/sys`、`/dev`、`/bin`、`/sbin`、`/lib*`、`/root` 等系统目录本身。
- **选项/类型**：白名单字符集；fstype 白名单。
- **对端**：`SO_PEERCRED` 的 uid 必须为 root 或在 `--allow-uid` 列表中，
  或 gid 等于套接字文件所属组；否则关闭连接。

## 4. 失败与降级

- 助手未启动/套接字不可用：`linas-web` 的存储接口返回 **503「权限服务离线」**，
  前端提示「特权服务离线」，其余功能不受影响；
- 助手执行失败：返回结构化错误（含 `errno` 文本），web 记审计 `storage.priv.*`；
- 助手无状态：重启后无需恢复任何内存状态，正在执行的请求由客户端超时处理。

## 5. 测试

- 单元测试直接实例化 `CPrivServer`（临时套接字），覆盖：
  - `ping` 往返；
  - 非法设备（`/dev/../etc/passwd`、不存在、非块设备）被拒；
  - 挂载点越界（`/`、`/etc`）被拒；
  - `mkfs` 缺少确认令牌被拒；
  - 未授权 uid 连接被拒（通过 `SO_PEERCRED` 注入模拟）。
- 真机验收（root）：`mount/umount` 回环设备、`smart -H` 读系统盘、
  `sleep` 后读块触发唤醒。
