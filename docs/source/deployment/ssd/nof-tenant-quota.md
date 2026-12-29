# NoF 租户配额使能指南

## 1. 概述

NoF 租户配额为 NoF 池提供与内存池对等的租户配额能力：每个租户拥有独立的 NoF 配额账户，NoF 副本写入按租户计量并受配额准入约束，配额回收由后台租户级水位驱逐完成。

- 计量范围仅覆盖 `ReplicaType::NOF_SSD` 副本，内存、local disk、DFS 副本不计入 NoF 配额；
- 内存池配额体系沿用既有实现，与 NoF 池的账户、账本及生效配额互不影响；
- 特性受 `enable_multi_tenants` 控制，默认关闭。

## 2. 配置方法

本特性要求 master 以 `-DUSE_NOF=ON` 构建，否则 NoF 配置项与接口字段不生效。

### 2.1 master 配置

| 配置项 | 默认值 | 说明 |
| ------ | ------ | ---- |
| `enable_multi_tenants` | `false` | 多租户开关，同时控制内存配额与 NoF 配额；关闭时不创建 NoF 账户，NoF 写入不做配额准入 |
| `tenant_quota_connector_type` | `file` | 策略连接器类型，取 `file` 或 `etcd` |
| `tenant_quota_connector_uri` | 空 | 策略文件路径或 etcd 地址 |
| `nof_tenant_eviction_high_watermark_ratio` | `0.90` | NoF 租户水位驱逐阈值，取值范围 `[0.0, 1.0]`，`0.0` 表示关闭；取值越界时 master 启动失败 |

配置文件示例：

```json
{
  "enable_multi_tenants": true,
  "tenant_quota_connector_type": "file",
  "tenant_quota_connector_uri": "/etc/mooncake/tenant_quotas.yaml",
  "nof_tenant_eviction_high_watermark_ratio": 0.9
}
```

```bash
mooncake_master --config_path=/etc/mooncake/master.json
```

- 配置文件支持 JSON 与 YAML，配置项名称与命令行参数一致，完整示例见 `mooncake-store/conf/master.json`；命令行显式指定的参数优先于配置文件。

### 2.2 内存段与 NoF 段挂载

挂载顺序为 master、元数据服务、store 服务、NoF 段注册。以下命令以 `<master_ip>` 表示 master 与元数据服务所在节点地址，`<ssd_node_ip>` 表示 SSD 节点地址。

**启动 master 与元数据服务**

```bash
mooncake_master --rpc_address=<master_ip> --config_path=/etc/mooncake/master.json
python3 -m mooncake.http_metadata_server --host=<master_ip> --port=8080
```

**挂载内存段**

创建 `/home/store_service.json`：

```json
{
  "local_hostname": "localhost",
  "metadata_server": "http://<master_ip>:8080/metadata",
  "master_server_address": "<master_ip>:50051",
  "protocol": "rdma",
  "device_name": "mlx5_0",
  "global_segment_size": "50gb",
  "local_buffer_size": 0
}
```

- `device_name` 为服务节点的 RDMA 设备名，通过 `ibv_devices` 查询；
- `global_segment_size` 为该客户端挂载的内存段容量；
- store 服务在首次 NoF 操作时初始化 SPDK 环境，启动前须在服务节点配置大页。

```bash
echo 512 > /proc/sys/vm/nr_hugepages
python3 -m mooncake.mooncake_store_service --config=/home/store_service.json --port=8081
```

**挂载 NoF 段**

前置条件：

- 服务节点到 SSD 节点已配置 SSH 免密登录；
- SSD 节点已完成 SPDK 构建；
- 服务节点已安装 SSH 依赖：`python3 -m pip install "paramiko>=3.4.0"`。

执行注册命令：

```bash
python3 -m mooncake.ssd_create_and_register \
  --master_server_address <master_ip>:50051 \
  --spdk_target_info "ip:<ssd_node_ip> path:/home/spdk pci:0000:01:00.0,0000:02:00.0"
```

- `--spdk_target_info` 描述一个 target 节点，格式为 `ip:<target_ip> path:<spdk_path> [pci:<pci1>,<pci2>]`，多个节点重复指定该参数；
- 命令分两步执行：经 SSH 连接 target 节点，启动或复用 SPDK `nvmf_tgt` 并创建 transport、subsystem、bdev、namespace 与 listener；随后发现活跃 namespace 并注册至 master，构成 NoF 池；
- 扩容时以新增盘的 PCI 地址重新执行该命令，已有 namespace 与 listener 会被跳过；
- 注册至 master 的 namespace 容量构成 NoF 池可分配容量，租户 NoF 生效配额按该容量等比折算。

### 2.3 租户策略

租户配置大于 0 的 NoF 配额后，NoF 写入受配额准入约束；未配置的租户 NoF 写入放行，仅计量用量。

策略文件中 `quota` 为内存配额，`nof_quota` 为 NoF 配额，数值支持 `B`、`KB`、`MB`、`GB`、`TB` 单位：

```yaml
version: 2
tenants:
  - name: tenant-a
    quota: 200GB
    nof_quota: 1TB
  - name: tenant-b
    quota: 500GB
    nof_quota: 2TB
```

- `file` 连接器的策略文件须在 master 启动前存在且格式合法，否则 master 启动失败。

通过管理接口配置时，`nof_quota_bytes` 的取值范围为 `[1, 2^63 - 1]` 字节。取 0 时按租户类型区分处理：

| 租户类型 | `nof_quota_bytes` 取 0 |
| ------- | ---------------------- |
| 新租户 | 不允许，返回 `INVALID_PARAMS` |
| 已配置 NoF 配额的租户 | 不允许，返回 `INVALID_PARAMS`，配额保持不变 |
| 升级前已存在且未配置 NoF 配额的租户 | 允许，保持 NoF 不限额度 |

## 3. 管理接口

接口与 master 指标端口共用，完整说明见 HTTP 服务接口文档。

### 3.1 创建或更新租户策略

`PUT /api/v1/tenant_quotas`，请求体携带 `nof_quota_bytes`：

```bash
curl -s -X PUT "http://<master_host>:9003/api/v1/tenant_quotas?tenant_id=tenant-a" \
  -H 'Content-Type: application/json' \
  -d '{"requested_quota_bytes":2147483648,"nof_quota_bytes":107374182400}'
```

`tenant_id` 为必填查询参数，成功时 `data` 返回更新后的配额快照。

### 3.2 获取租户配额

`GET /api/v1/tenant_quotas`，未指定 `tenant_id` 时返回全部租户的配额快照：

```bash
curl -s "http://<master_host>:9003/api/v1/tenant_quotas"
```

指定 `tenant_id` 时仅返回该租户的配额快照：

```bash
curl -s "http://<master_host>:9003/api/v1/tenant_quotas?tenant_id=tenant-a"
```

- 未指定 `tenant_id` 时 `data` 为快照数组，指定时为单个快照对象；
- `tenant_id` 不合法时返回 `INVALID_PARAMS`。

快照中的 NoF 字段：

| 字段 | 说明 |
| ---- | ---- |
| `nof_requested_quota_bytes` | NoF 申请配额 |
| `nof_effective_quota_bytes` | NoF 生效配额 |
| `nof_charged_bytes` | NoF 已计费字节数 |
| `nof_admission_closed` | NoF 准入状态 |
| `nof_over_quota` | NoF 用量是否超过生效配额 |

- 未配置 NoF 配额的租户，`nof_admission_closed` 为 `false`。

### 3.3 删除租户策略

`DELETE /api/v1/tenant_quotas`，删除租户的内存配额与 NoF 配额策略并持久化：

```bash
curl -s -X DELETE "http://<master_host>:9003/api/v1/tenant_quotas?tenant_id=tenant-a"
```

- `tenant_id` 为必填查询参数，缺失或不合法时返回 `INVALID_PARAMS`；
- 租户名下仍有对象时不允许删除，返回 `TENANT_NOT_EMPTY`，策略保持不变；
- 租户不存在显式策略时返回 `OBJECT_NOT_FOUND`；
- 策略持久化失败时返回 `PERSISTENT_FAIL`，策略恢复至删除前状态。

## 4. 写入行为

- 每次写入按 `value_length × nof_replica_num` 预扣 NoF 配额，写入完成后按已完成的 NoF 副本结算；
- 预扣失败时写入被拒绝并返回 `TENANT_QUOTA_EXCEEDED`，同一请求的内存预扣同步回退；
- 写入路径不执行内联驱逐，空间回收由后台驱逐完成；
- NoF 副本因驱逐、删除或覆盖而移除时，同步释放对应的 NoF 用量。

生效配额按 NoF 池可分配容量等比折算，申请总量超出可分配容量时按比例缩减，与内存生效配额的计算相互独立。

## 5. 后台驱逐

| 驱逐 | 触发条件 | 驱逐范围 | 相关配置项 |
| ---- | -------- | -------- | ---------- |
| 池级 NoF 驱逐 | NoF 池使用率超过池级高水位 | 全部租户的 NoF 副本 | `nof_eviction_high_watermark_ratio`、`nof_eviction_ratio` |
| 租户级 NoF 驱逐 | 租户 NoF 用量占其 NoF 生效配额的比例超过阈值 | 该租户的 NoF 副本 | `nof_tenant_eviction_high_watermark_ratio`、`nof_eviction_ratio` |

租户级 NoF 驱逐每 1 秒检查一次全部租户，对超过阈值的租户，仅驱逐该租户的 NoF 副本，目标用量为 `nof_tenant_eviction_high_watermark_ratio - nof_eviction_ratio` 乘以该租户的 NoF 生效配额。处于 hard pin、读租约或 Soft Pin 保护期的对象不参与驱逐。

## 6. 监控

`/metrics` 输出的 NoF 租户配额指标：

| 指标 | 维度 | 说明 |
| ---- | ---- | ---- |
| `mooncake_tenant_quota_nof_requested_bytes` | 租户 | 申请配额 |
| `mooncake_tenant_quota_nof_effective_bytes` | 租户 | 生效配额 |
| `mooncake_tenant_quota_nof_charged_bytes` | 租户 | 已计费字节数 |
| `mooncake_tenant_quota_nof_admission_closed` | 租户 | 准入关闭标记 |
| `mooncake_tenant_quota_nof_over_quota` | 租户 | 超配额标记 |
| `mooncake_tenant_quota_nof_explicit_policy` | 租户 | 是否配置显式策略 |
| `mooncake_tenant_quota_nof_allocatable_capacity_bytes` | 全局 | 池可分配给租户配额的容量 |
| `mooncake_tenant_quota_nof_requested_bytes_sum` | 全局 | 全部租户的申请配额之和 |
| `mooncake_tenant_quota_nof_effective_bytes_sum` | 全局 | 全部租户的生效配额之和 |

租户级 NoF 驱逐日志 `[TENANT-NOF-EVICT-TRIGGER]`、`[TENANT-NOF-EVICT-DONE]` 为 `VLOG(1)` 级别，常规日志级别下不可见。
