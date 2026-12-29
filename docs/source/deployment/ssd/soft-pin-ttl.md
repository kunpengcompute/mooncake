# Soft Pin TTL 续期与到期回收使能指南

## 1. 概述

Soft Pin 用于保护对象在保留窗口内不被驱逐。本特性在 Soft Pin 基础上新增读访问续期与到期立即回收两项能力，均仅作用于 NoF-only 对象，即全部副本均为 NoF 副本的对象。

- **读访问续期**：读命中 NoF-only 对象时更新最近访问时间，保留窗口随访问滑动；
- **到期立即回收**：Soft Pin 到期的 NoF-only 对象无需等待水位压力，由后台直接物理回收。

两项能力各由一个启动期开关控制，默认关闭，可独立启用。

## 2. 配置方法

两项能力要求 master 以 `-DUSE_NOF=ON` 构建并完成 NoF 段挂载，部署流程见 NVMe-oF SSD 池部署指南。

### 2.1 master 配置

| 配置项 | 默认值 | 说明 |
| ------- | ------ | ---- |
| `enable_nof_soft_pin_access_renewal` | `false` | 读访问续期开关 |
| `enable_soft_pin_ttl_reclaim` | `false` | 到期立即回收开关 |
| `default_kv_soft_pin_ttl` | `1800000` ms | 写入请求未指定 `soft_pin_ttl_ms` 时采用的保留时长 |
| `max_kv_soft_pin_ttl` | `604800000` ms | 写入请求可指定的最大保留时长 |
| `allow_evict_soft_pinned_objects` | `true` | 水位驱逐是否允许驱逐处于保护期的对象 |

- `default_kv_soft_pin_ttl` 与 `max_kv_soft_pin_ttl` 支持毫秒数值或带 `ms`、`s`、`m`、`h` 后缀的时长字符串；
- `default_kv_soft_pin_ttl` 大于 `max_kv_soft_pin_ttl` 时 master 启动失败；
- 两项开关仅启动时生效，修改后需重启 master。

配置文件示例，同时启用两项能力：

```json
{
  "enable_nof_soft_pin_access_renewal": true,
  "enable_soft_pin_ttl_reclaim": true,
  "default_kv_soft_pin_ttl": 1800000,
  "max_kv_soft_pin_ttl": 604800000
}
```

```bash
mooncake_master --config_path=/etc/mooncake/master.json
```

- 配置文件支持 JSON 与 YAML，配置项名称与命令行参数一致，完整示例见 `mooncake-store/conf/master.json`；命令行显式指定的参数优先于配置文件。

### 2.2 客户端写入配置

通过 `ReplicateConfig` 的以下字段设置 Soft Pin：

| 字段 | 取值 | 说明 |
| ---- | ---- | ---- |
| `soft_pin_action` | `SoftPinAction.ENABLE` | 启用 Soft Pin，进入本特性的处理范围 |
| `soft_pin_action` | `SoftPinAction.PRESERVE` | 默认值，保持对象原有的 Soft Pin 状态 |
| `soft_pin_action` | `SoftPinAction.DISABLE` | 解除对象的 Soft Pin 保护 |
| `soft_pin_ttl_ms` | 整数，单位毫秒 | 保留时长，仅 `SoftPinAction.ENABLE` 时允许设置 |

```python
config = ReplicateConfig()
config.soft_pin_action = SoftPinAction.ENABLE
config.soft_pin_ttl_ms = 600000  # 保留 10 分钟
```

- `soft_pin_ttl_ms` 超过 `max_kv_soft_pin_ttl`，或在 `SoftPinAction.PRESERVE`、`SoftPinAction.DISABLE` 下设置时，写入请求返回 `INVALID_PARAMS`；
- NoF 副本的配置方式见 NVMe-oF SSD 池部署指南。

## 3. 特性行为

含内存、local disk 或 DFS 副本的对象不参与续期，到期后仅解除保护。

### 3.1 读访问续期

- 保留截止时刻为最近访问时间加保留时长，写入时最近访问时间取写入时刻；
- 开关开启时，`GetReplicaList`/`BatchGetReplicaList` 命中 NoF-only 对象即更新最近访问时间，保留窗口自该次访问重新计算；
- 读命中仅更新对象上的访问时间，新的截止时刻由后台线程在清理周期内写回索引，该间隔内不产生误驱逐。

### 3.2 到期立即回收

| 阶段 | 执行线程 | 周期 | 行为 |
| ---- | -------- | ---- | ---- |
| 到期筛选 | 清理线程 | 30 秒 | 弹出到期对象，解除 Soft Pin 保护，将 NoF-only 对象加入候选队列 |
| 物理回收 | 驱逐线程 | 驱逐线程轮询周期 | 重新校验保护条件，擦除 NoF 副本 |

- 每轮筛选最多处理 1024 个到期对象，超出部分保留在索引中递延至下一轮，以缓解过期风暴；
- 物理回收前重新校验 hard pin、读租约、Soft Pin 与副本类型：读租约未到期或处于 hard pin 的对象递延至下一轮重新校验，Soft Pin 重新生效或对象不再满足 NoF-only 的对象由常规路径处理；
- 对象被回收后，读取返回 `OBJECT_NOT_FOUND`，依赖到期后数据仍可读取的业务需在启用前评估。

### 3.3 开关组合

| `enable_nof_soft_pin_access_renewal` | `enable_soft_pin_ttl_reclaim` | 行为 |
| ------------------------------------ | ----------------------------- | ---- |
| 关闭 | 关闭 | 到期仅解除保护，等待水位压力释放空间 |
| 开启 | 关闭 | 读命中续期，到期仅解除保护 |
| 关闭 | 开启 | 保留窗口固定，到期的 NoF-only 对象被物理回收 |
| 开启 | 开启 | 读命中续期，停止访问且到期后 NoF-only 对象被物理回收 |

## 4. 监控

| 指标 | 说明 |
| ---- | ---- |
| `master_soft_pin_key_count` | 处于 Soft Pin 保护期的对象数 |
| `master_soft_pin_reclaimed_keys_total` | 到期回收的对象累计数 |
| `master_soft_pin_reclaimed_bytes_total` | 到期回收释放的字节累计数 |

- 两项 `_reclaimed` 指标仅统计到期立即回收的量，不含水位驱逐；
- 每轮回收后输出日志 `action=soft_pin_ttl_reclaim_round`，包含 `evicted_count`、`freed_bytes`、`deferred`、`failed` 字段；单对象回收日志 `action=nof_soft_pin_reclaim` 为 `VLOG(1)` 级别，常规日志级别下不可见。
