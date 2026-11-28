# 云端同步：每用户云盘 + 数据库备份（预留设计）

状态：**预留设计；§9 的预留项 R1–R4 已实现**（SQLite schema v2 与核心 `SyncScope`），备份引擎、存储与加密尚未实现。依赖 [storage.md](storage.md) 的 SQLite 存储。已确定：支持多设备同时使用；存储为自建或第三方 S3 兼容对象存储；密钥由用户口令保护并支持新建。

## 1. 结论

不在服务端维护汇总所有用户记录的数据库，也不做记录级同步协议。每个用户在对象存储中有一个**私有前缀（云盘）**，盘中存放各设备的**加密数据库备份**：

```text
<bucket>/users/<user_id>/
  keys/wrapped_key.json                 # 被口令保护的数据密钥（§8）
  devices/<device_id>/agent.db.enc      # 设备的最新备份，只有该设备写
  devices/<device_id>/agent.db.prev.enc # 上一版，供回退
  devices/<device_id>/meta.json.enc     # 该设备备份的版本号、时间、校验和、key_id
```

- 每个文件只有一个写入方（`keys/` 除外，见 §8），**不需要条件写，也没有共享清单**：设备列表通过列出 `devices/` 前缀得到。这样任何 S3 兼容存储都能用，不依赖各家对 `If-Match` 的支持差异。
- 多设备同时使用：每台设备上传自己的备份，下载其他设备的备份在本地合并（§6）。
- 服务端/存储只负责鉴权与按用户隔离，看不到明文。

代价：同步延迟为“下一次备份上传”（分钟级），云端不提供检索。

## 2. 目标与非目标

目标：离线优先、不阻塞 `AgentCore::tick()`；默认不上传；多设备最终一致；换机可恢复；擦除跨设备生效；存储供应商可替换。

非目标：实时协作；MCU 直连云盘（经手机/网关）；云端检索；服务端读取内容。

## 3. 哪些数据进备份

备份是**过滤后的导出**，不是原样拷贝本地库。新增一维许可（与只管本地归档的 `RetentionPolicy` 独立）：

```cpp
enum class SyncScope : std::uint8_t {
    local_only,   // 默认：永不离开本设备
    cloud,        // 允许进入用户云盘备份
};
```

| 数据 | 是否进备份 |
| --- | --- |
| `sync_scope = cloud` 的任务及其中 `cloud` 记录、归档 | 是 |
| 受保护事实 | 默认否，逐条显式开启 |
| `compacted_recent`、`compactions` 日志、近期窗口、`active` 状态 | 否（设备本地视图） |
| `local_only` 的一切、凭据 | 否 |

## 4. 备份生成与上传

`CloudBackupEngine`（`platform/sync/`）与 `RealtimeAgentBridge` 同一模式：在驱动 `tick()` 的线程上于 tick 之间调用 `pump(now_ms, wall_ms)`，每次只做有界的一步；与存储共用同一连接，无锁竞争。

1. **触发**：有允许同步的写入后标记 dirty；空闲且距上次上传超过最小间隔（例如 5 分钟）时开始。擦除后立即触发（§7）。
2. **导出**：新建临时库，`ATTACH` 后按 `sync_scope = cloud` 分批 `INSERT ... SELECT`。不复制活跃库文件，不受 WAL 状态影响。导出库带 `user_version`、`device_id`。
3. **封装**：压缩 → 用数据密钥 AEAD 加密（§8）→ 计算校验和。文件头：格式版本、`key_id`、`device_id`、nonce。
4. **上传**：先 PUT `agent.db.enc.tmp`，成功后复制为 `agent.db.enc`（旧的复制为 `.prev`），最后写 `meta.json.enc`。读方以 `meta` 中的校验和验证备份完整，不匹配则改读 `.prev`。任一步失败，云端仍有一份完整备份。
5. **体量**：按配额上限（1 万条归档 × 约 200 B）压缩前约数 MB，整份上传可接受；需要增量时可在设备目录增加序号化增量文件，不改布局。

### 存储抽象

```cpp
// S3 兼容实现覆盖自建（MinIO 等）与第三方（AWS S3、阿里云 OSS、腾讯云 COS、
// Cloudflare R2）；也可另写 iCloud/Google Drive 实现。submit/poll、可取消。
class ICloudDrive {
public:
    virtual bool submit_put(const char* key, const Bytes& data, RequestId& id) noexcept = 0;
    virtual bool submit_get(const char* key, RequestId& id) noexcept = 0;
    virtual bool submit_copy(const char* from, const char* to, RequestId& id) noexcept = 0;
    virtual bool submit_list(const char* prefix, RequestId& id) noexcept = 0;
    virtual bool submit_delete(const char* key, RequestId& id) noexcept = 0;
    virtual PollStatus poll(RequestId id, DriveResult& result) noexcept = 0;
    virtual void cancel(RequestId id) noexcept = 0;
};
```

**访问凭据**（两种部署都支持，均由平台凭据提供器注入，不进数据库与日志）：

- 自建/托管服务：一个很小的鉴权服务验证用户登录后，签发**只限 `users/<user_id>/` 前缀**的短时效凭据（STS 临时凭据或预签名 URL）。客户端永远不持有桶的长期密钥。
- 用户自带存储：用户填入自己桶的 endpoint 与访问密钥，存于 Keychain/Keystore。

存储侧要求：关闭对象版本历史，或由实现负责在擦除时删除历史版本（§7）。

## 5. 恢复（新设备 / 重装）

1. 登录后输入口令解开数据密钥（§8）；本机生成自己的 `device_id`。
2. 列出 `devices/`，下载各设备的 `meta` 与备份，校验、解密、检查 `user_version`（新于本机构建则拒绝）。
3. 本机为空则以第一份为基底建库，其余按 §6 合并；恢复的任务均为暂停态。
4. 此后本机只写自己的目录。

## 6. 多设备合并（客户端）

周期性（例如每次上传后、启动时）列出 `devices/`，对 `meta` 版本有变化的其他设备下载备份，`ATTACH` 后在本地分批合并：

| 实体 | 规则 |
| --- | --- |
| `memory`、`archive` | 正文不可变、只追加：按 `uuid` 求并集 |
| 事实失效（`invalidated_at_ms`，schema v3） | 只会从空变为有值：合并取非空者，两边都有值时取较早的时间；本地同时把该记录的 `protected` 置 0 |
| 任务元数据（标题、摘要、完成） | 字段级“后写者胜”，比较 `(updated_at_ms, device_id)`；`completed` 不回退 |
| 删除 | 墓碑优先：对方的 `sync_tombstones` 使本地执行 `erase_task()`；本地墓碑进入本机备份 |

- 任务 ID：备份中以 `uuid` 标识；合并时本地分配 `TaskId` 并记录映射，核心只认 `TaskId`。
- 配额：合并后超出本地配额则**失败而不淘汰**，该份备份暂不合并，状态置 `blocked_by_quota`。
- 合并结果写入本地库后成为本机数据的一部分，随本机下一次备份上传；各设备备份因此逐步收敛到同一内容。合并按 `uuid` 幂等，重复合并无副作用。
- 同一任务在两台设备上同时改标题/摘要的冲突罕见，`(updated_at_ms, device_id)` 足够（时间戳已是 64 位 Unix 毫秒），不引入混合逻辑时钟。

## 7. 擦除

- 本地 `erase_task()` 后写墓碑，立即重新导出上传，并删除 `.prev`；其他设备下次合并时读到墓碑，删除本地副本，其后它们的备份也不再包含该数据。
- 墓碑保留期（例如 90 天）。超过保留期仍未上线的设备再上线时丢弃本地同步数据并全量恢复，防止把已擦除数据带回。
- 注销账号：删除 `users/<user_id>/` 整个前缀。
- 对象存储若开启版本历史，旧版本仍含已擦除数据：部署时关闭，或 `ICloudDrive` 实现负责删除历史版本。

## 8. 密钥：口令保护 + 可新建

两层密钥，口令只用来保护数据密钥，不直接加密数据：

```text
数据密钥 DEK（32 字节随机，key_id 标识）── AEAD 加密 ──> 各设备备份、meta
口令 ──Argon2id(salt, 参数)──> KEK ── AEAD 包裹 DEK ──> keys/wrapped_key.json
```

`wrapped_key.json`（明文 JSON，仅含密文与参数）：

```json
{ "version": 1, "key_id": "k-2026-11-28-01",
  "kdf": { "alg": "argon2id", "salt": "<base64>", "m_kib": 65536, "t": 3, "p": 1 },
  "wrapped_dek": "<base64>", "nonce": "<base64>" }
```

| 操作 | 过程 | 对已有备份的影响 |
| --- | --- | --- |
| **首次启用** | 生成 DEK；用户设定口令；上传 `wrapped_key.json` | — |
| **新设备加入** | 下载 `wrapped_key.json`，输入口令解出 DEK，存入 Keychain/Keystore，之后不再询问 | 无 |
| **修改口令** | 已解锁设备用新口令重新包裹同一 DEK，覆盖 `wrapped_key.json` | 无需重新加密 |
| **忘记口令 → 新建** | 生成新 DEK（新 `key_id`）与新口令，上传新的 `wrapped_key.json`。任何仍持有旧 DEK 的已解锁设备检测到 `key_id` 变化后，用新 DEK 重新导出上传自己的备份；其余设备需输入新口令 | 有在线的已解锁设备：数据不丢。**没有任何已解锁设备：旧备份无法解密，只能从空开始**——产品须在设定口令时明确告知 |
| **怀疑泄露 → 轮换** | 同“新建”，但由已解锁设备发起，所有设备用新 DEK 重新上传，删除旧 `key_id` 的文件 | 全部重新加密 |

要点：

- 口令与 DEK 明文永不上传；服务端只见密文。云盘泄露时，攻击者只能离线暴力破解口令，故用 Argon2id（参数写入文件，日后可提高），并要求最低口令强度。
- `keys/wrapped_key.json` 是唯一可能被多设备写的文件（改口令/新建）。不依赖条件写：写入前后读取比对 `key_id`，发现被其他设备抢先更新时放弃本次操作并提示用户。
- 实现建议用 libsodium（`crypto_pwhash` Argon2id + XChaCha20-Poly1305），放在 `platform/sync/`，`agent_core` 不引入依赖。平台原生加密库（CryptoKit、Android Keystore）缺少 Argon2id，仅用于本机保存 DEK。

## 9. 预留项（已实现）

越晚做越贵（需回填已有数据或改核心类型），已在 schema v2 中完成：

| # | 预留项 | 位置 | 理由 |
| --- | --- | --- | --- |
| R1 | `tasks/memory/archive` 增加 `uuid BLOB UNIQUE`（UUIDv7） | schema v2 | 多设备合并的唯一身份；迁移时为已有行回填 |
| R2 | `SyncScope` 枚举；`AgentEvent`/`MemoryEntry`/`TaskSnapshot` 增加 `sync` 字段（默认 `local_only`），表增加 `sync_scope` 列 | `types.hpp`、schema v2 | 上云许可必须在写入时随记录落盘，事后无法补判 |
| R3 | `meta` 增加 `device_id`（首次打开随机生成） | schema v2 | 设备目录与合并平局判定 |
| R4 | 擦除时写 `sync_tombstones(uuid, erased_at_ms)` | schema v2 | 否则擦除无法传播到其他设备 |

实现细节：

- 核心：`SyncScope` 位于 `AgentEvent`、`MemoryEntry`、`TaskSnapshot`，默认 `local_only`。`AgentCore` 写记忆时沿用事件的 `sync`；新任务继承创建它的事件的 `sync`；`AgentCore::set_task_sync_scope()`（仅空闲时）开关任务级云同步；`RealtimeAgentBridge::set_sync_scope()` 设置实时转写与回复的许可。
- 存储：schema 见 [storage.md](storage.md) “Schema v2”；`SqliteAgentStore::device_id()` 读取设备身份。
- 测试：v1 库带数据升级到 v2（回填 uuid、归档沿用记录 uuid、设备 id 稳定）、许可在任务/记录/归档上的传递、擦除墓碑、无 uuid 行被拒绝。

实现同步时再加：`CloudBackupEngine`、`ICloudDrive` 及 S3 实现、鉴权服务、加密封装与密钥管理；墓碑保留期清理也在那时实现。

## 10. 待决事项

1. 默认同步粒度：当前实现为“任务级开启 + 记录级许可”，两者都为 `cloud` 才进备份；若改为全局开关加逐条排除，只需调整导出过滤条件。
2. 首个落地的存储：建议先做 S3 兼容实现并用本地 MinIO 做端到端测试，再接具体供应商。
