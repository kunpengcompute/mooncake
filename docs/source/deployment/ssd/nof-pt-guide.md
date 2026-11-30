# Mooncake Store NoF-SSD PT 副本视图介绍与使能

Mooncake Store 可以把分布在多台主机、多个机架上的 NVMe-oF（NoF）SSD 组成存储池。写入一个对象时，Master 需要决定把它的副本放在哪些盘上。即使两个副本写到了不同的 SSD，如果这两块盘位于同一台主机或同一机架，一次主机故障或机架断电仍可能让两个副本同时不可访问。选盘时还要考虑容量差异：如果大小盘长期承接相同的写入量，小盘会更早写满；扩容后，新盘使用率低，也需要让后续写入更多地利用这部分空间。

为此，Mooncake Store 引入放置表（Placement Table，PT）。Master 在后台根据主机和机架拓扑、各盘容量及已用空间，预先算出满足故障域隔离要求的候选组合。写请求到达时，Master 从表中选择目标并分配空间，避免每次写入都遍历整个存储池。盘上线、下线或利用率发生变化后，Master 可以重建视图，调整后续新写入的分布。

后面的示例使用两个 SSD namespace 建立 **512 行、每行 2 个目标**的 PT，并写入 60,000 个对象。通过查询视图、比较写入前后的盘用量和回读校验，可以分别验证候选目标如何组合、数据实际写到了哪些盘，以及写入的内容能否正确读回。

## PT 如何决定对象写到哪块盘

Master 在后台为新写入生成候选位置。每行表示一组可一起使用的 NoF 副本目标，每个目标对应一个已注册的 segment。同一块盘可以出现在很多行。表里记录的是目标身份，实际空间在写入时才分配。

1. **采集拓扑与空间。** Master 读取挂载状态、盘容量、已分配空间以及注册时提供的 `host_id`、`rack_id`。建表要求同一行的目标来自不同 host 和不同故障域。提供 rack 时按 rack 区分故障域，缺少 rack 时按 host 回退。
2. **计算每块盘的出现次数。** 稳态下按容量加权。当各盘利用率相差较大时，按各盘距离目标利用率（90%）的剩余空间加权，让后续写入倾向于有更多余量的盘。如果按该目标无法满足放置约束，算法可按 100% 容量目标再计算。权重转换成整数配额后，还要满足 host 和故障域的上限，再排入各行。
3. **发布视图。** 挂载、卸载会触发异步检查，后台也会周期检查空间变化。成功建表后，Master 一次性发布完整的新视图。重建改变后续新分配的位置，已有对象继续使用原副本位置。
4. **按请求分配。** 写入时，Master 随机选一行。请求 1 个 NoF 副本时，再随机选该行中的一个目标；请求与表宽相同数量的副本时，使用整行。分配时会核实目标仍然挂载且能分配所需空间。部分目标分配失败会回滚本次已分配的空间，最多尝试 3 个不同的行。

**本例的两块盘怎样分担写入？** 两块合格盘构成两列时，每一行都必须包含这两块盘。单副本写每个对象只占一块盘，大量等长对象的写入量预计接近各半；双副本写则每个对象在两盘各占一份。512 行提供候选组合，并不代表 512 块盘或 512 次写入。

## 启用 PT 并启动 Master

部署前按 [NoF SSD 部署指南](nvmf-ssd-deployment-guide.md) 准备 SPDK 依赖，并用 `-DUSE_NOF=ON` 编译带 Store 的 Mooncake。部署与该版本匹配的 Master、Python 包和注册工具。执行注册的节点需能连接 Master RPC、通过 SSH 访问 target；执行 bench 的客户端需具备可用的 RDMA 网卡和访问存储网络的条件。

使用下列配置和命令前，请将 `<MASTER_IP>` 替换为 Master 的服务地址，`<TARGET_IP>` 替换为 SPDK target 的地址，`<CLIENT_IP>` 替换为运行 bench 的客户端本机地址。

将以下内容保存为 Master 节点上的 `/home/pt-master.json`。

```json
{
  "rpc_address": "<MASTER_IP>",
  "rpc_port": 50051,
  "enable_metric_reporting": true,
  "metrics_host": "<MASTER_IP>",
  "metrics_port": 9003,
  "enable_nof_pt_allocation": true,
  "nof_pt_count": 512,
  "nof_pt_replica_num": 2,
  "nof_pt_host_increment_skew_k": 1.5,
  "nof_pt_normal_rebuild_interval_ms": 60000,
  "nof_pt_fast_rebuild_interval_ms": 5000
}
```

### PT 参数说明

| PT 参数 | 默认值 | 取值范围 | 作用 |
| --- | ---: | --- | --- |
| `enable_nof_pt_allocation` | `false` | `true` 或 `false` | 控制是否启用 NoF PT 分配。 |
| `nof_pt_count` | 128 | 1 到 2³¹ 之间的 2 的幂（含两端），如 128、256、512 | 指定 PT 行数。行数越多，视图占用的内存越大。 |
| `nof_pt_replica_num` | 2 | 2 到 2³² − 1 的整数（含两端），建表时还受拓扑限制 | 指定每行的目标数。本例共排布 512 × 2 = 1,024 个目标位置。 |
| `nof_pt_host_increment_skew_k` | 1.5 | 大于或等于 1.0 的有限浮点数 | 控制单个 host 的配额上限。取 1.0 时按平均配额向上取整，增大该值可放宽上限。 |
| `nof_pt_normal_rebuild_interval_ms` | 60000 | 正整数，单位为毫秒，不能小于快速间隔 | 正常模式下每 60 秒检查一次，状态无明显变化时可跳过建表。 |
| `nof_pt_fast_rebuild_interval_ms` | 5000 | 正整数，单位为毫秒，不能超过正常间隔 | 本例在快速模式下每 5 秒检查一次，适用于利用率失衡且状态持续变化的阶段。 |


启动 Master，并开启 bench 需要的 HTTP 元数据服务。

```bash
mooncake_master \
  --rpc_address="<MASTER_IP>" \
  --enable_http_metadata_server=true \
  --http_metadata_server_host="<MASTER_IP>" \
  --http_metadata_server_port=8080 \
  --config_path=/home/pt-master.json
```

本例三个端口的用途分别是：`50051` 用于注册工具和客户端访问 Master RPC，`8080/metadata` 用于传输元数据，`9003` 用于查询 PT 视图和 Prometheus 指标。

## 注册 SSD 并标记故障域

每个 `--spdk_target_info` 描述一块盘。下面沿用单 target IP 的实验配置。若这两个 PCI 设备确实位于同一台物理机，给它们填写不同的 host 和 rack 只能模拟两个故障域。验证物理容灾时应使用两台位于不同机架的 target，并填写各自真实的 IP、host 和 rack。

```bash
python3 -m mooncake.mooncake_ssd_create_and_register \
  --master_server_address "<MASTER_IP>:50051" \
  --spdk_target_info "ip:<TARGET_IP> path:/home/mooncake/extern/spdk pci:0000:26:00.0 host_id:hosta rack_id:rack1" \
  --spdk_target_info "ip:<TARGET_IP> path:/home/mooncake/extern/spdk pci:0000:a3:00.0 host_id:hostb rack_id:rack2"
```

`path` 是 target 上 SPDK 的目录，`pci` 指定盘的 PCI 地址。工具创建或复用 target 资源，并把对应 namespace 及其拓扑标签注册给 Master。记录注册日志中的 **target IP、NQN、NSID**，后续按这三个值选择要解注册的 namespace。盘注册成功后，等后台发布视图再开始写入。

## 查看 PT 视图和写入前的盘用量

```bash
curl -fsS "http://<MASTER_IP>:9003/api/v1/pt_view" |
  jq '{has_active_view,epoch,pt_count,configured_replica_num,entries:.entries[:16]}'
```

准备好写入时应看到 `has_active_view: true`、`pt_count: 512`、`configured_replica_num: 2`。`epoch` 是当前发布的视图版本；截取前 16 项只影响显示。每项有一个 `pt_id` 和一个 `replicas` 数组。在本例中，展开同一行的两个目标，应看到不同的 `segment_id`，以及对应的 `hosta/rack1` 和 `hostb/rack2`。

若刚启动时看到 `has_active_view: false`，先确认两块盘都已注册，再查询一次。若持续为空，查 Master 的 `PtViewBuilder: no feasible view` 日志，对照 `eligible` 和 `topology_incomplete` 检查可用盘数和标签。即使单次写入只要求一个副本，后台仍要先构建满足两列约束的视图。

在 bench 开始前执行以下命令，记录每个 segment 的基线值。写入暂停时重复同一命令。

```bash
curl -fsS "http://<MASTER_IP>:9003/metrics" |
  grep -E '^nof_segment_(allocated|total_capacity)_bytes'
```

`nof_segment_allocated_bytes` 表示已分配字节数，`nof_segment_total_capacity_bytes` 表示总容量。按相同 segment 比较写入前后的 allocated 差值，可以看到两块盘各承接了多少新增分配。allocated 除以 total capacity 是该盘的分配利用率。

## 用 bench 写入并回读校验

在有 RDMA 网卡的客户端、Mooncake 仓库根目录运行。示例使用 Bash 的算术展开。`--local-hostname` 和 `--device-name` 按实际客户端填写；跨机部署时使用对端可达的客户端地址。

```bash
python3 mooncake-store/benchmarks/store_kv_bench.py \
  --scenario verify_write \
  --io-api plain \
  --local-hostname "<CLIENT_IP>:50072" \
  --metadata-server "http://<MASTER_IP>:8080/metadata" \
  --master-server "<MASTER_IP>:50051" \
  --protocol rdma \
  --global-segment-size $((16*1024*1024*1024)) \
  --nr-objects 60000 --batch-size 8 \
  --key-prefix verify --key-size 200 --value-size 4194304 \
  --memory-replica-num 0 --nof-replica-num 1 \
  --verify --pattern 0xab --device-name rocep42s0f1 \
  --phase-gap-mode manual
```

| 参数 | 本例的含义 |
| --- | --- |
| `--scenario verify_write --io-api plain` | 使用普通读写接口，先写指定对象，再顺序回读校验。 |
| `--global-segment-size` | 客户端全局内存 segment 配置为 16 GiB。对象的存储副本类型由副本参数决定。 |
| `--nr-objects 60000 --batch-size 8` | 共 60,000 个对象，每批 8 个。 |
| `--key-prefix verify --key-size 200` | 用前缀、填充字符及对象序号生成 key。本例每个 key 为 200 个 ASCII 字符。重复测试如需写入一批新对象，应使用不同的前缀；只改 pattern 或客户端地址仍会生成同名 key。 |
| `--value-size 4194304 --pattern 0xab` | 每个 value 为 4 MiB，按字节模式 `0xab` 填充。 |
| `--memory-replica-num 0 --nof-replica-num 1` | 每个新对象申请一个 NoF 副本、零个内存副本。要验证双副本，将 NoF 副本数改为 2，并换一组 key。 |
| `--phase-gap-mode manual --verify` | 写阶段结束后在终端等待输入，此时从另一终端查盘用量；按回车继续回读，检查返回内容。 |

若所有 key 都是新增、写入全部成功且无并发删除或驱逐，单副本对象的逻辑数据总量是 `60000 × 4194304 = 251658240000` 字节，约 **234.38 GiB**。比较两盘 allocated 增量之和，并查看 bench 的成功和失败计数。单副本随机抽样允许两盘增量略有差异。改成双副本后，每个对象在两盘各占一份，逻辑副本总量约 **468.75 GiB**。PT 接口展示候选布局，实际写入分布以盘指标为准，数据完整性以回读校验为准。

## 完成验证后解注册

回读结束、确认目标上的测试数据可以下线后，使用注册日志里的 NQN 和 NSID 执行解注册。下面仅选择 `cnode1` 子系统中的 namespace 1。

```bash
python3 -m mooncake.mooncake_ssd_unregister_and_remove \
  --master_server_address "<MASTER_IP>:50051" \
  --spdk_target_info "ip:<TARGET_IP> path:/home/mooncake/extern/spdk ns:1 nqn:nqn.2016-06.io.spdk:cnode1"
```

这条命令只从 Master 解注册选定的 namespace。若还要移除 SPDK target 侧的 namespace，工具提供单独的 `--remove-target-namespace` 选项。要解注册第二块盘，应按其实际 NQN 和 NSID 再执行一次。

在本例只有两个合格目标的情况下，解注册任意一块后就无法构建双列视图。在当前分支，后台确认无法建表时会清除旧视图。重复第 4 节的查询，应看到 `has_active_view: false` 和空的 `entries`。重新注册并恢复可行拓扑后，等待新视图发布即可再次验证写入。

## 修订记录

| 文档版本 | 发布日期  | 修改说明 |
| ------- | -------|----------|
| 01 | 2026-12-30 | 第一次正式发布。 |
