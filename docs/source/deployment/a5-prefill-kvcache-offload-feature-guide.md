# A5 Parameter-Plane Prefill KV Cache Offload Guide

Reuse prefill KV cache on Ascend A5 with LMCache host memory and remote NVMe
SSDs. Build the inference stack in containers and run the SPDK targets on
storage hosts. The four scenarios show how to verify local cache hits, direct
SSD reads into HBM, DDR staging, and prefill/decode handoff.

```{contents}
:local:
:depth: 2
```

## Feature Description

### Overview

Inference services can reuse the KV cache for a shared input prefix across long-context requests, reducing repeated prefill computation. LMCache manages the DDR cache on each inference node. When remote SSD storage is enabled, Mooncake Store manages object metadata and SSD replicas, and SPDK reads and writes the SSDs over NVMe over Fabrics (NVMe-oF, or NoF). A direct parameter-plane read places cached KV from SSD into the NPU HBM pages already allocated by vLLM, eliminating the DDR staging and copy on the read path.

### How it works

1. vLLM looks up the input prefix in chunks. With tiered caching, LMCache first matches the contiguous prefix in local DDR, then checks remote replicas.
2. On a cache miss, vLLM runs prefill. To save an SSD replica, LMCache copies KV from HBM into its DDR buffers, and the Mooncake SPDK initiator sends it to the target over the selected network.
3. For a local hit, LMCache copies KV from DDR back into HBM. A parameter-plane SSD hit transfers the KV directly into HBM over RDMA. A data-plane SSD hit stages it in DDR, then copies it into HBM one window at a time.
4. In a disaggregated prefill and decode (PD) deployment, the prefill node (P) can load KV from local memory or SSD first. Mooncake Ascend Direct then hands off the KV needed for decode to the decode node (D) over UB. SSD reads and P-to-D transfers use separate connections and routes.

| Scenario | SSD write path | KV read and handoff path |
| --- | --- | --- |
| 1. LMCache memory only | None | LMCache DDR → HBM |
| 2. LMCache memory + parameter-plane Mooncake NoF SSD | HBM → LMCache DDR → parameter-plane RDMA → SSD | Local DDR → HBM, or SSD → parameter-plane RDMA → HBM |
| 3. LMCache memory + data-plane Mooncake NoF SSD | HBM → LMCache DDR → data-plane RDMA → SSD | Local DDR → HBM, or SSD → data-plane RDMA → LMCache DDR → HBM |
| 4. Disaggregated PD + LMCache memory + parameter-plane Mooncake NoF SSD | The P node uses the write path from scenario 2 | The P node uses the read path from scenario 2. P-to-D handoff uses UB. |

### Architecture

```mermaid
flowchart LR
    subgraph "A5 inference node"
        V["vLLM Ascend · HBM"]
        L["LMCache / LMCache-Ascend · DDR"]
        I["Mooncake Store · SPDK initiator"]
        V <-->|Save and restore KV| L
        L <-->|Read and write remote KV| I
        I -->|Direct parameter-plane read| V
    end
    I <-->|Metadata RPC| M["Mooncake Master"]
    I <-->|NVMe-oF / RDMA| T["SPDK target · NVMe SSD"]
```

| Component | Deployment location | Responsibility |
| --- | --- | --- |
| vLLM / vLLM Ascend | A5 inference container | Serves inference requests, manages paged HBM, and schedules KV loads and saves |
| LMCache / LMCache-Ascend | A5 inference container | Manages local DDR and prefixes, adapts the NPU KV layout, and supports KV restore and direct parameter-plane reads into HBM |
| Mooncake Store client / SPDK initiator | A5 inference container | Looks up remote KV, registers I/O buffers, and issues NoF I/O to the target |
| Mooncake Master | Management container | Tracks KV replica locations and NoF namespaces |
| SPDK target / NVMe SSD | Storage host | Exposes dedicated NVMe bdevs as namespaces through an RDMA listener |
| PD proxy | Service node with access to P and D | Dispatches each request to P and D and returns the decode result |

### Constraints and limitations

- The examples use eight A5 NPUs per instance with TP=8, DP=1, and expert parallelism enabled. The PD scenario runs a separate instance on each of the P and D nodes.
- To reuse an existing KV cache, keep the model, weights, tokenizer, quantization, KV data type, parallel layout, chunk size, rank keys, and `PYTHONHASHSEED` consistent. The parameter-plane example reads full chunks synchronously and uses separate cache keys for each rank.
- The parameter plane and data plane use different Mooncake builds. Build separate inference containers so each Python environment loads the correct extension.
- For a cold SSD read, restart only the inference processes. Keep the Mooncake Master and SPDK targets running. A cache hit depends on both the key metadata in the Master and the data on SSD.

### Use cases

| Scenario | When to use it |
| --- | --- |
| LMCache memory only | Establish a local cache reuse baseline when the hot prefixes fit in each worker's DDR pool |
| Memory + parameter-plane SSD | Extend cache capacity beyond local memory when parameter-plane RDMA and direct NPU HBM access are available |
| Memory + data-plane SSD | Use the two data-plane RDMA NICs, or compare DDR staging with direct parameter-plane reads |
| Disaggregated PD + memory + parameter-plane SSD | Run prefill and decode separately. The P node reuses existing prefixes and hands off KV to D over UB. |

## Installation and Deployment

### System requirements

| Item | Requirement |
| --- | --- |
| Inference node | An A5 server with compatible drivers, firmware, and CANN. `npu-smi info` must report all eight NPUs inside the container. |
| Inference container base image | `quay.io/ascend/vllm-ascend:v0.30.0rc1-a5-openeuler` |
| Parameter-plane network | Each inference node uses four dual-port 400 Gb/s NICs. Every pair of NPUs shares one NIC, with one port per NPU. Record the RDMA device and source IP for each physical NPU and verify that the interface can reach the target's RDMA listener. |
| Data-plane network | The example uses two 400 Gb/s NICs. Assign each rank a nearby NIC based on the NPU and CPU NUMA topology. |
| Storage node | An RDMA-capable Linux host with dedicated NVMe SSDs, hugetlbfs, compatible VFIO/UIO drivers, and `numactl` |
| DDR | Budget for the configured pool per worker, vLLM, SPDK huge pages, and system overhead. In this example, `max_local_cpu_size: 64` across eight independent workers gives a configured budget of 512 GiB. Adjust it to the available memory. |
| PD network | Both P and D need working UB/UBC connectivity. The proxy must be able to reach both HTTP endpoints. |
| Tools | Docker, Git, Python, a build toolchain, and RDMA development libraries. Use `curl` for verification and optionally `ais_bench` for benchmarking. |

The management IP carries Master RPC, SSH, and HTTP traffic. The SSD listener IP is the destination for NoF data traffic. Before configuring the nodes, record their management and listener IP addresses, RDMA source IP addresses, CPU cores, and NVMe PCI BDFs. Replace the example IP addresses, BDFs, paths, and NIC names with the values for your environment.

### Obtain software

| Component | Source and version | A5 support |
| --- | --- | --- |
| SPDK | [BoostKit SPDK](https://gitcode.com/boostkit/spdk), `dev_main` | The branch includes A5 support. Build with `--with-rdma`. |
| Mooncake | [BoostKit Mooncake](https://gitcode.com/boostkit/mooncake), `dev-main` | The branch includes both NoF modes. Select the build for your scenario. |
| LMCache | [LMCache](https://github.com/LMCache/LMCache), `v0.4.5` | `lmcache-v0.4.5-a5-ndr.patch` from the `master` branch of the [BoostKit LMCache patch repository](https://gitcode.com/boostkit/LMCache) |
| LMCache-Ascend | [LMCache-Ascend](https://github.com/LMCache/LMCache-Ascend), `dsv4_support_045` at commit `39f2b040dad4b0b8a5b8e0a0f41282b3a700e43c` | Patches for the main repository and the `kvcache-ops` submodule from the `main` branch of the [A5 KV Cache patch repository](https://gitcode.com/boostkit/kvcache_patch) |
| vLLM Ascend | [vLLM Ascend](https://github.com/vllm-project/vllm-ascend), `v0.30.0rc1` | The independent RDMA Store and A5 KV compatibility patch from the same A5 KV Cache patch repository |

### Verify software versions and integrity

Record `RepoDigests` after pulling the base image. Use the same recorded image digest when deploying to other nodes. Clone the source and patches at the branches or tags listed below, and use the specified commit for LMCache-Ascend. Run `git apply --check` before applying each patch. Record the source and submodule revisions used for the build so you can reproduce the tests.

```bash
export IMAGE=quay.io/ascend/vllm-ascend:v0.30.0rc1-a5-openeuler
docker pull "$IMAGE"
docker image inspect --format '{{range .RepoDigests}}{{println .}}{{end}}' "$IMAGE"
```

### Deploy A5 Prefill KV Cache offload

(a5-create-inference-containers)=
#### Create the inference containers

1. Configure huge pages as root on each A5 inference host. The example allocates 4,096 pages of 2 MiB on each of four NUMA nodes, for 8 GiB per node. Adjust the allocation for your NUMA layout and SPDK concurrency, then verify the allocated page counts and mount.

   ```bash
   for node in 0 1 2 3; do
     page_file="/sys/devices/system/node/node$node/hugepages/hugepages-2048kB/nr_hugepages"
     echo 4096 > "$page_file"
     printf 'node%s: ' "$node"
     cat "$page_file"
   done
   findmnt /dev/hugepages
   ```

2. Create the container on the inference host. Use `a5-kvcache-direct` for
   scenarios 1, 2, and 4. For scenario 3, set `NAME` to `a5-kvcache-staging`
   and repeat this step. Run the privileged containers on trusted deployment
   hosts. Run instances that share NPUs and service ports one at a time.

   ```bash
   export IMAGE=quay.io/ascend/vllm-ascend:v0.30.0rc1-a5-openeuler
   export NAME=a5-kvcache-direct
   optional_mounts=()
   for path in /usr/local/dcmi /usr/local/bin/npu-smi /etc/ascend_install.info \
               /etc/hccn.conf /etc/hccl_rootinfo.json /usr/bin/hccn_tool \
               /usr/lib64/libhrn5-rdmav34.so /usr/lib64/libibv_extend.so.4 \
               /etc/libibverbs.d; do
     if [[ -e "$path" ]]; then
       optional_mounts+=(-v "$path:$path:ro")
     fi
   done

   docker run -itd --name "$NAME" --privileged --net=host --ipc=host \
     --ulimit memlock=-1:-1 \
     -v /dev/hugepages:/dev/hugepages \
     -v /dev/infiniband:/dev/infiniband \
     -v /usr/local/Ascend/driver:/usr/local/Ascend/driver:ro \
     -v /data2:/data2 \
     "${optional_mounts[@]}" "$IMAGE" bash

   docker exec -it "$NAME" bash
   ```

3. On the inference host, run `hinicadm5 info` to identify the parameter-plane and data-plane NICs. Run `hiroce5 gids` to verify the mappings among IB devices, network devices, IP addresses, and GIDs.

   ```bash
   hinicadm5 info
   hiroce5 gids
   ```

4. In the inference container, check that the NPUs are visible and prepare the source, configuration, and log directories.

   ```bash
   npu-smi info
   mkdir -p /workspace /data2/a5-kvcache/conf /data2/a5-kvcache/log
   ```

#### Build from source

Run the build steps in order and resolve any build or patch errors before
continuing to installation.

1. Build SPDK in the inference container for the Mooncake initiator. Build the
   storage-side SPDK separately on the host. See
   [Deploy the SPDK target](#a5-deploy-spdk-target).

   ```bash
   cd /workspace
   git clone -b dev_main https://gitcode.com/boostkit/spdk.git
   cd spdk
   git submodule update --init --recursive
   python3 -m pip install uv
   ./scripts/pkgdep.sh --rdma
   ./configure --max-lcores=384 --with-rdma
   make -j 32
   make install
   ```

2. Clone Mooncake and install its dependencies. CMake uses `SPDK_ROOT_DIR` to locate the SPDK build and its pkg-config dependencies.

   ```bash
   cd /workspace
   git clone -b dev-main https://gitcode.com/boostkit/mooncake.git
   cd mooncake
   ./dependencies.sh
   ```

   Run the following commands in the parameter-plane container. `USE_ASCEND_DIRECT=ON` also enables P-to-D transfer for scenario 4.

   ```bash
   cd /workspace/mooncake
   cmake -S . -B build-direct \
     -DCMAKE_BUILD_TYPE=Release \
     -DPython3_EXECUTABLE="$(command -v python3)" \
     -DSPDK_ROOT_DIR=/workspace/spdk \
     -DUSE_NOF=ON -DUSE_TENT=OFF \
     -DBUILD_UNIT_TESTS=OFF -DBUILD_BENCHMARK=OFF \
     -DUSE_ASCEND_STAGING=OFF -DUSE_ASCEND_NDR=ON \
     -DUSE_SPDK_NPU_UB=ON -DUSE_ASCEND_DIRECT=ON
   cmake --build build-direct -j 32
   cmake --install build-direct
   ```

   Run the following commands in the data-plane container.

   ```bash
   cd /workspace/mooncake
   cmake -S . -B build-staging \
     -DCMAKE_BUILD_TYPE=Release \
     -DPython3_EXECUTABLE="$(command -v python3)" \
     -DSPDK_ROOT_DIR=/workspace/spdk \
     -DUSE_NOF=ON -DUSE_TENT=OFF \
     -DBUILD_UNIT_TESTS=OFF -DBUILD_BENCHMARK=OFF \
     -DUSE_ASCEND_STAGING=ON -DUSE_ASCEND_NDR=OFF \
     -DUSE_SPDK_NPU_UB=OFF -DUSE_ASCEND_DIRECT=OFF
   cmake --build build-staging -j 32
   cmake --install build-staging
   ```

3. Clone LMCache and both patch repositories. Apply the LMCache patch before installing.

   ```bash
   cd /workspace
   git clone --branch v0.4.5 https://github.com/LMCache/LMCache.git
   git clone --branch master https://gitcode.com/boostkit/LMCache.git LMCache-patch
   git clone --branch main https://gitcode.com/boostkit/kvcache_patch.git

   cd /workspace/LMCache
   LM_PATCH=/workspace/LMCache-patch/lmcache-v0.4.5-a5-ndr.patch
   git apply --check "$LM_PATCH" && git apply "$LM_PATCH"
   python3 -m pip install -r requirements/build.txt pybind11 cmake
   NO_CUDA_EXT=1 python3 -m pip install -e . --no-build-isolation --no-deps -v
   python3 -m pip install sortedcontainers aiofile
   ```

4. Clone LMCache-Ascend and initialize its submodules. Apply each patch from the root of its respective repository, then build and install LMCache-Ascend.

   ```bash
   cd /workspace
   git clone --branch dsv4_support_045 https://github.com/LMCache/LMCache-Ascend.git
   cd LMCache-Ascend
   git checkout --detach 39f2b040dad4b0b8a5b8e0a0f41282b3a700e43c
   git submodule update --init --recursive

   ASCEND_PATCH=/workspace/kvcache_patch/a5_ndr_prefill_kvcache/lmcache-ascend/lmcache-ascend-dsv4_support_045_a5_ndr.patch
   OPS_PATCH=/workspace/kvcache_patch/a5_ndr_prefill_kvcache/lmcache-ascend/kvcache-ops-a5-ndr.patch
   git apply --check "$ASCEND_PATCH" && git apply "$ASCEND_PATCH"
   git -C third_party/kvcache-ops apply --check "$OPS_PATCH" &&
     git -C third_party/kvcache-ops apply "$OPS_PATCH"
   python3 -m pip install -e . --no-build-isolation --no-deps -v
   ```

5. Clone vLLM Ascend `v0.30.0rc1` to match the base image. Apply the patch, then rebuild and install the plugin. Keep the vLLM core, PyTorch, torch_npu, and CANN from the base image. If the build tools cannot detect the A5 SoC, set `SOC_VERSION` using the model reported by `npu-smi info` and the values supported by CANN, then rebuild.

   ```bash
   cd /workspace
   git clone --branch v0.30.0rc1 https://github.com/vllm-project/vllm-ascend.git
   cd vllm-ascend
   VLLM_PATCH=/workspace/kvcache_patch/a5_ndr_prefill_kvcache/vllm-ascend/0001-feat-enable-independent-RDMA-Store-for-Ascend-KV-cache.patch
   git apply --check "$VLLM_PATCH" && git apply "$VLLM_PATCH"
   python3 -m pip install -e . --no-build-isolation --no-deps -v
   ```

6. Check which modules each inference container loads. `lmcache`, `lmcache_ascend`, and `vllm_ascend` should resolve to the newly installed source directories. `mooncake.store` should load from that container's Python installation directory.

   ```bash
   cd /workspace
   export EXPECTED_PLANE=parameter_direct  # Use data_staging in the data-plane container.
   python3 - <<'PY'
   import importlib.util
   import os

   from mooncake.store import MooncakeDistributedStore

   for name in ("vllm", "vllm_ascend", "lmcache", "lmcache_ascend", "mooncake.store"):
       spec = importlib.util.find_spec(name)
       assert spec is not None, name
       print(name, spec.origin)
   store = MooncakeDistributedStore()
   caps = store.get_ascend_transfer_capabilities()
   print(caps)
   plane = os.environ["EXPECTED_PLANE"]
   assert caps.get("nof") is True and caps.get(plane) is True, caps
   if plane == "data_staging":
       assert caps.get("data_staging_nof_host_buffers") is True, caps
   assert callable(getattr(store, "register_host_pool", None))
   PY
   ```

   If the patch check fails, verify the base commit, the submodule commit, and whether the patch is already applied. Switch to a clean worktree at the matching revision and rerun the component's patch check.

(a5-deploy-spdk-target)=
#### Deploy the SPDK target

Scenarios 2, 3, and 4 use these steps. Run the commands as root on each storage host. The example uses `/opt/spdk` as the source directory. Each host runs two target processes, with CPU cores, one 400 Gb/s NIC port, and four NVMe drives assigned to each process from the same NUMA domain. Four such hosts provide eight target processes. Each process has its own RPC socket and exposes its own namespaces.

1. Clone and build SPDK on the storage host.

   ```bash
   git clone -b dev_main https://gitcode.com/boostkit/spdk.git /opt/spdk
   cd /opt/spdk
   git submodule update --init --recursive
   ./scripts/pkgdep.sh --rdma
   ./configure --max-lcores=384 --with-rdma
   make -j 32
   ```

2. Follow the huge-page procedure under
   [Create the inference containers](#a5-create-inference-containers) using
   the storage host's NUMA node IDs. Confirm that `/dev/hugepages` is mounted
   and that the RDMA provider works on the storage host. Verify the CPU cores,
   listener IP, and associated NIC. Start the target in the same shell so it
   inherits the memlock setting.

   ```bash
   findmnt /dev/hugepages
   mkdir -p /var/tmp/a5-nof
   ulimit -l unlimited
   numactl --hardware
   hinicadm5 info
   hiroce5 gids
   ```

3. On the storage host, check `lsblk -o NAME,TYPE,SIZE,MOUNTPOINTS`, `nvme list`,
   and the NUMA placement of the drives. Replace the example BDFs with those
   of dedicated cache drives that are already out of service.

   :::{warning}
   Binding a drive detaches it from the Linux NVMe driver. Mooncake uses the
   registered namespaces from offset zero and can overwrite existing data.
   Exclude system drives, mounted drives, and drives used by other services.
   :::

   ```bash
   cd /opt/spdk
   PCI_ALLOWED='0000:57:00.0 0000:58:00.0 0000:59:00.0 0000:5a:00.0 0000:d6:00.0 0000:d7:00.0 0000:d8:00.0 0000:d9:00.0' \
     ./scripts/setup.sh
   ```

4. On the storage host, replace the NUMA IDs, core lists, NVMe PCI BDFs, and listener IP addresses to match the local topology. In this example, `-a` allows any initiator on the isolated test storage network.

   Start both target processes and wait for their RPC sockets to become available.

   ```bash
   cd /opt/spdk
   nohup numactl -N 0 -m 0 ./build/bin/nvmf_tgt -m '[32-39]' \
     -r /var/tmp/a5-nof/target-0.sock > /var/tmp/a5-nof/target-0.log 2>&1 &
   nohup numactl -N 2 -m 2 ./build/bin/nvmf_tgt -m '[160-167]' \
     -r /var/tmp/a5-nof/target-1.sock > /var/tmp/a5-nof/target-1.log 2>&1 &
   ```

   Configure the target on NUMA node 0. The example listens on `192.168.1.61:4420`.

   ```bash
   cd /opt/spdk
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_create_transport -t RDMA -q 128 -m 127 -c 4096 \
     -i 131072 -u 131072 -a 128 -n 256
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock bdev_nvme_attach_controller -b Nvme0 -t PCIe -a 0000:57:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock bdev_nvme_attach_controller -b Nvme1 -t PCIe -a 0000:58:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock bdev_nvme_attach_controller -b Nvme2 -t PCIe -a 0000:59:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock bdev_nvme_attach_controller -b Nvme3 -t PCIe -a 0000:5a:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_create_subsystem nqn.2016-06.io.spdk:a5-nof-0 -a -s A5NOF0000000000000 -m 8
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-0 Nvme0n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-0 Nvme1n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-0 Nvme2n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-0 Nvme3n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_subsystem_add_listener nqn.2016-06.io.spdk:a5-nof-0 -t RDMA -a 192.168.1.61 -s 4420
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock nvmf_get_subsystems
   ```

   Configure the target on NUMA node 2. The example listens on `192.168.1.71:4420`.

   ```bash
   cd /opt/spdk
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_create_transport -t RDMA -q 128 -m 127 -c 4096 \
     -i 131072 -u 131072 -a 128 -n 256
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock bdev_nvme_attach_controller -b Nvme0 -t PCIe -a 0000:d6:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock bdev_nvme_attach_controller -b Nvme1 -t PCIe -a 0000:d7:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock bdev_nvme_attach_controller -b Nvme2 -t PCIe -a 0000:d8:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock bdev_nvme_attach_controller -b Nvme3 -t PCIe -a 0000:d9:00.0
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_create_subsystem nqn.2016-06.io.spdk:a5-nof-1 -a -s A5NOF0000000000001 -m 8
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-1 Nvme0n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-1 Nvme1n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-1 Nvme2n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_subsystem_add_ns nqn.2016-06.io.spdk:a5-nof-1 Nvme3n1
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_subsystem_add_listener nqn.2016-06.io.spdk:a5-nof-1 -t RDMA -a 192.168.1.71 -s 4420
   ./scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock nvmf_get_subsystems
   ```

   `bdev_nvme_attach_controller` prints the actual bdev names. Each example NVMe drive provides one `n1` bdev. If a drive has a different namespace layout, pass the reported bdev name to `nvmf_subsystem_add_ns`. Check the NQN, listener address, port, and number of namespaces returned for each RPC socket.

#### Start Mooncake Master and register SSD namespaces

1. Start the Master in a management container with the parameter-plane Mooncake build installed. The example uses management address `192.0.2.10` and port `50088`. Use the same Master address for all inference instances in the scenario.

   ```bash
   /workspace/mooncake/build-direct/mooncake-store/src/mooncake_master --rpc_port=50088
   ```

2. Enter the management container in a separate terminal. Set up SSH key authentication from this container to each storage host using `root`, the registration tool's default account. Verify that the account can run `/opt/spdk/scripts/rpc.py` on the host and access the corresponding socket. In `--spdk_target_info`, `ip` is the storage host's management IP and `path` is its SPDK source directory. If you use a different directory, update the registration and statistics commands to match. The tool queries the socket for the RDMA listener address.

   ```bash
   python3 -m pip install paramiko
   export MASTER_ADDR=192.0.2.10:50088
   export TARGET_MGMT_IP=192.0.2.21

   python3 -m mooncake.mooncake_ssd_create_and_register \
     --master_server_address "$MASTER_ADDR" \
     --spdk_target_info "ip:$TARGET_MGMT_IP path:/opt/spdk sock:/var/tmp/a5-nof/target-0.sock" \
     --spdk_target_info "ip:$TARGET_MGMT_IP path:/opt/spdk sock:/var/tmp/a5-nof/target-1.sock" \
     --skip-create
   ```

   Repeat registration for each storage host. Check the output for each
   expected `(NQN, NSID, listener IP, port)` and confirm it was registered with
   the intended master. Before sending requests, verify the source address and
   NIC route from each inference node to each listener. For scenario 1, skip
   storage setup and go to [Enable KV cache offload](#a5-enable-kv-cache-offload).

## Use the Feature

(a5-enable-kv-cache-offload)=
### Enable KV cache offload

#### Prepare the LMCache configuration

Run the following commands in each inference container. For the SSD
scenarios, set `MASTER_ADDR` to the master address and `CLIENT_IP` to the
inference node's management IP. Keep these variables in the same shell when
generating the Mooncake routes. LMCache provides local DDR in both SSD
configurations.

```bash
export CONF_DIR=/data2/a5-kvcache/conf
export LOG_DIR=/data2/a5-kvcache/log
export MASTER_ADDR=192.0.2.10:50088
export CLIENT_IP=192.0.2.11
mkdir -p "$CONF_DIR" "$LOG_DIR"

cat > "$CONF_DIR/lmcache-memory.yaml" <<'YAML'
chunk_size: 256
local_cpu: true
max_local_cpu_size: 64
local_disk: null
remote_url: null
remote_serde: naive
use_layerwise: false
enable_blending: false
enable_async_loading: false
enable_pd: false
enable_p2p: false
save_unfull_chunk: false
store_async: true
store_location: LocalCPUBackend
retrieve_locations: [LocalCPUBackend]
ascend_flatten_multi_spec: true
ascend_bundle_multi_spec: true
extra_config:
  mooncake_ndr_read: false
  save_chunk_meta: false
  save_only_first_rank: false
  remote_enable_mla_worker_id_as0: false
YAML

python3 - <<'PY'
import os
from pathlib import Path

import yaml

conf = Path(os.environ["CONF_DIR"])
base = yaml.safe_load((conf / "lmcache-memory.yaml").read_text())
for mode in ("parameter-direct", "data-staging"):
    cfg = {
        **base,
        "remote_url": f"mooncakestore://{os.environ['MASTER_ADDR']}",
        "store_location": None,
        "retrieve_locations": ["LocalCPUBackend", "RemoteBackend"],
        "extra_config": {**base["extra_config"]},
    }
    cfg["extra_config"]["mooncake_ndr_read"] = mode == "parameter-direct"
    if mode == "data-staging":
        cfg["enable_scheduler_bypass_lookup"] = False
        cfg["extra_config"].update(
            mooncake_nof_only=True, mooncake_nof_read_batch_chunks=16
        )
    (conf / f"lmcache-{mode}.yaml").write_text(yaml.safe_dump(cfg, sort_keys=False))
    cfg["retrieve_locations"] = ["RemoteBackend"]
    (conf / f"lmcache-{mode}-cold.yaml").write_text(yaml.safe_dump(cfg, sort_keys=False))
PY
```

The `*-cold.yaml` files isolate SSD reads by restricting lookups to the remote backend while keeping the local DDR allocator available. Normal startup uses the configuration with both `LocalCPUBackend` and `RemoteBackend`. In scenario 4, the vLLM `MultiConnector` manages the PD handoff, and `enable_pd: false` remains set in the LMCache YAML.

#### Prepare the Mooncake routing configuration

Skip this section for scenario 1. On the inference host, run `hinicadm5 info` to identify the NICs. Use `hiroce5 gids` to match IB devices, network devices, source IPs, and GIDs, then run `ip route get <listener-IP> from <source-IP>` to verify the route to the target. The example keys the routes by physical NPU ID for `ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7`. Set `CLIENT_IP` and the routes separately on P and D. Adjust the data-plane mappings to match the local NUMA topology.

```bash
python3 - <<'PY'
import json
import os
from pathlib import Path

conf = Path(os.environ["CONF_DIR"])
master = os.environ["MASTER_ADDR"]
common = {
    "metadata_server": "P2PHANDSHAKE",
    "protocol": "rdma",
    "device_name": "",
    "master_server_address": master,
    "mooncake_master_server_addr": master,
    "local_hostname": os.environ["CLIENT_IP"],
    "global_segment_size": 0,
    "local_buffer_size": 0,
    "preferred_segment": False,
    "prefer_alloc_in_same_node": False,
    "replica_num": 0,
    "nof_replica_num": 1,
    "enable_ssd_offload": False,
    "tenant_id": "default",
}
parameter_routes = [
    ("hrn5_6", "192.168.1.141"), ("hrn5_7", "192.168.1.140"),
    ("hrn5_8", "192.168.1.151"), ("hrn5_9", "192.168.1.150"),
    ("hrn5_4", "192.168.1.171"), ("hrn5_5", "192.168.1.170"),
    ("hrn5_3", "192.168.1.161"), ("hrn5_2", "192.168.1.160"),
]
data_routes = [("hrn5_1", "192.168.1.13")] * 4 + [("hrn5_0", "192.168.1.12")] * 4

for mode, plane, routes in (
    ("parameter_direct", "parameter_plane", parameter_routes),
    ("data_staging", "data_plane", data_routes),
):
    options = {
        "schema_version": 1,
        "network": "rdma",
        "strict_route": True,
        "devices": {
            str(i): {"rdma_device": device, "rdma_ip": addr}
            for i, (device, addr) in enumerate(routes)
        },
    }
    if mode == "parameter_direct":
        options["memory_registration"] = "ub"
    cfg = {**common, "ascend_transfer": {"mode": mode}, plane: options}
    path = conf / f"mooncake-{mode.replace('_', '-')}.json"
    path.write_text(json.dumps(cfg, indent=2) + "\n")
PY
```

Set `global_segment_size` and `local_buffer_size` to `0`. With `replica_num: 0` and `nof_replica_num: 1`, each remote object has only a NoF SSD replica. `enable_ssd_offload` controls Mooncake's local file-based SSD offload and stays set to `false` in this example.

Scenarios 1 through 3 use the same model and parallel settings. Keep vLLM's built-in prefix cache disabled during verification. Open a new Bash shell in the inference container for the scenario and adjust the model, configuration, and log paths to match your environment. After startup, run `curl -fsS http://127.0.0.1:8000/v1/models` from another terminal and verify that the response includes the `glm` model.

#### Start scenario 1 - LMCache memory only

Run the following command in the `a5-kvcache-direct` container. It uses `lmcache-memory.yaml` and stores the cache in local DDR.

```bash
MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
CONF_DIR=/data2/a5-kvcache/conf
LOG_DIR=/data2/a5-kvcache/log

export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
export PYTHONHASHSEED=0
export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
export HCCL_OP_EXPANSION_MODE=AIV
export HCCL_BUFFSIZE=400
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
export TASK_QUEUE_ENABLE=1
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-memory.yaml"
unset MOONCAKE_CONFIG_PATH MOONCAKE_STORE_BACKEND MC_NOF_BACKEND MC_STORE_MEMCPY
unset MC_NOF_SKIP_TE_HBM_MR MC_NOF_DISABLE_HBM_IN_CAPSULE
unset MC_NOF_INFLIGHT_BYTES_LIMIT MC_NOF_DEBUG

vllm serve "$MODEL_PATH" \
  --host 0.0.0.0 --port 8000 --api-server-count 1 \
  --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
  --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
  --served-model-name glm --gpu-memory-utilization 0.9 --no-enable-prefix-caching \
  --trust-remote-code --enforce-eager --quantization ascend \
  --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
  --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
  --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
  --kv-transfer-config '{"kv_connector":"LMCacheAscendConnector","kv_role":"kv_both","kv_connector_module_path":"lmcache_ascend.integration.vllm.lmcache_ascend_connector"}' \
  2>&1 | tee "$LOG_DIR/memory.log"
```

#### Start scenario 2 - LMCache memory + parameter-plane Mooncake NoF SSD

Run the following command in the `a5-kvcache-direct` container. `MC_NOF_SKIP_TE_HBM_MR=1` lets the NoF path manage HBM registration for direct SSD reads.

```bash
MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
CONF_DIR=/data2/a5-kvcache/conf
LOG_DIR=/data2/a5-kvcache/log

export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
export PYTHONHASHSEED=0
export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
export HCCL_OP_EXPANSION_MODE=AIV
export HCCL_BUFFSIZE=400
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
export TASK_QUEUE_ENABLE=1
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-parameter-direct.yaml"
export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-parameter-direct.json"
export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
export MC_NOF_SKIP_TE_HBM_MR=1 MC_NOF_DISABLE_HBM_IN_CAPSULE=1
export MC_NOF_INFLIGHT_BYTES_LIMIT=1048576
export MC_NOF_DEBUG=0

vllm serve "$MODEL_PATH" \
  --host 0.0.0.0 --port 8000 --api-server-count 1 \
  --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
  --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
  --served-model-name glm --gpu-memory-utilization 0.9 --no-enable-prefix-caching \
  --trust-remote-code --enforce-eager --quantization ascend \
  --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
  --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
  --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
  --kv-transfer-config '{"kv_connector":"LMCacheAscendConnector","kv_role":"kv_both","kv_connector_module_path":"lmcache_ascend.integration.vllm.lmcache_ascend_connector"}' \
  2>&1 | tee "$LOG_DIR/parameter-direct.log"
```

#### Start scenario 3 - LMCache memory + data-plane Mooncake NoF SSD

Run the following command in the `a5-kvcache-staging` container. NoF reads and writes use the data-plane routes and LMCache's registered DDR pool.

```bash
MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
CONF_DIR=/data2/a5-kvcache/conf
LOG_DIR=/data2/a5-kvcache/log

export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
export PYTHONHASHSEED=0
export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
export HCCL_OP_EXPANSION_MODE=AIV
export HCCL_BUFFSIZE=400
export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
export TASK_QUEUE_ENABLE=1
export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-data-staging.yaml"
export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-data-staging.json"
export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
unset MC_NOF_SKIP_TE_HBM_MR MC_NOF_DISABLE_HBM_IN_CAPSULE MC_NOF_INFLIGHT_BYTES_LIMIT
export MC_NOF_DEBUG=0

vllm serve "$MODEL_PATH" \
  --host 0.0.0.0 --port 8000 --api-server-count 1 \
  --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
  --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
  --served-model-name glm --gpu-memory-utilization 0.9 --no-enable-prefix-caching \
  --trust-remote-code --enforce-eager --quantization ascend \
  --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
  --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
  --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
  --kv-transfer-config '{"kv_connector":"LMCacheAscendConnector","kv_role":"kv_both","kv_connector_module_path":"lmcache_ascend.integration.vllm.lmcache_ascend_connector"}' \
  2>&1 | tee "$LOG_DIR/data-staging.log"
```

#### Start scenario 4 - Disaggregated PD + LMCache memory + parameter-plane Mooncake NoF SSD

Use the parameter-plane container on each of the two A5 nodes, with the Mooncake routes for that host. Keep the model and KV layout consistent between P and D. `28000` and `28100` are the base KV transfer ports for the connectors. `8101` and `8201` are the HTTP ports.

1. In the inference container on the P node, save the prefill connector configuration and start vLLM.

   ```bash
   MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
   CONF_DIR=/data2/a5-kvcache/conf
   LOG_DIR=/data2/a5-kvcache/log

   cat > "$CONF_DIR/pd-offload-prefill.json" <<'JSON'
   {
     "kv_connector": "MultiConnector",
     "kv_role": "kv_producer",
     "kv_connector_extra_config": {
       "connectors": [
         {
           "kv_connector": "MooncakeConnectorV1",
           "kv_role": "kv_producer",
           "kv_port": "28000",
           "kv_connector_extra_config": {
             "use_ascend_direct": true,
             "prefill": {"dp_size": 1, "tp_size": 8},
             "decode": {"dp_size": 1, "tp_size": 8}
           }
         },
         {
           "kv_connector": "LMCacheAscendConnector",
           "kv_role": "kv_producer",
           "kv_connector_module_path": "lmcache_ascend.integration.vllm.lmcache_ascend_connector"
         }
       ]
     }
   }
   JSON

   export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
   export PYTHONHASHSEED=0
   export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
   export HCCL_OP_EXPANSION_MODE=AIV
   export HCCL_BUFFSIZE=400
   export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
   export TASK_QUEUE_ENABLE=1
   export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
   export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
   unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
   unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

   export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-parameter-direct.yaml"
   export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-parameter-direct.json"
   export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
   export MC_NOF_SKIP_TE_HBM_MR=1 MC_NOF_DISABLE_HBM_IN_CAPSULE=1
   export MC_NOF_INFLIGHT_BYTES_LIMIT=1048576
   export MC_NOF_DEBUG=0
   export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'
   unset ASCEND_GLOBAL_RESOURCE_CONFIG

   vllm serve "$MODEL_PATH" \
     --host 0.0.0.0 --port 8101 --api-server-count 1 \
     --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
     --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
     --served-model-name glm --gpu-memory-utilization 0.9 --enable-prefix-caching \
     --trust-remote-code --enforce-eager --quantization ascend \
     --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
     --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
     --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
     --kv-transfer-config "$(cat "$CONF_DIR/pd-offload-prefill.json")" \
     2>&1 | tee "$LOG_DIR/prefill.log"
   ```

2. In the inference container on the D node, save the decode connector configuration and start vLLM.

   ```bash
   MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
   CONF_DIR=/data2/a5-kvcache/conf
   LOG_DIR=/data2/a5-kvcache/log

   cat > "$CONF_DIR/pd-offload-decode.json" <<'JSON'
   {
     "kv_connector": "MultiConnector",
     "kv_role": "kv_consumer",
     "kv_connector_extra_config": {
       "connectors": [
         {
           "kv_connector": "MooncakeConnectorV1",
           "kv_role": "kv_consumer",
           "kv_port": "28100",
           "kv_connector_extra_config": {
             "use_ascend_direct": true,
             "prefill": {"dp_size": 1, "tp_size": 8},
             "decode": {"dp_size": 1, "tp_size": 8}
           }
         },
         {
           "kv_connector": "LMCacheAscendConnector",
           "kv_role": "kv_consumer",
           "kv_connector_module_path": "lmcache_ascend.integration.vllm.lmcache_ascend_connector"
         }
       ]
     }
   }
   JSON

   export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
   export PYTHONHASHSEED=0
   export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
   export HCCL_OP_EXPANSION_MODE=AIV
   export HCCL_BUFFSIZE=400
   export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
   export TASK_QUEUE_ENABLE=1
   export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
   export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
   unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
   unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

   export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-parameter-direct.yaml"
   export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-parameter-direct.json"
   export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
   export MC_NOF_SKIP_TE_HBM_MR=1 MC_NOF_DISABLE_HBM_IN_CAPSULE=1
   export MC_NOF_INFLIGHT_BYTES_LIMIT=1048576
   export MC_NOF_DEBUG=0
   export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'
   unset ASCEND_GLOBAL_RESOURCE_CONFIG

   vllm serve "$MODEL_PATH" \
     --host 0.0.0.0 --port 8201 --api-server-count 1 \
     --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
     --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
     --served-model-name glm --gpu-memory-utilization 0.9 --enable-prefix-caching \
     --trust-remote-code --enforce-eager --quantization ascend \
     --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
     --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
     --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
     --kv-transfer-config "$(cat "$CONF_DIR/pd-offload-decode.json")" \
     2>&1 | tee "$LOG_DIR/decode.log"
   ```

Start the proxy in a container that can reach both P and D. If it shares a host with scenarios 1 through 3, free port `8000` first.

```bash
export P_IP=192.0.2.11
export D_IP=192.0.2.12
curl -fsS "http://$P_IP:8101/v1/models"
curl -fsS "http://$D_IP:8201/v1/models"
cd /workspace/vllm-ascend
python3 examples/disaggregated_prefill_v1/load_balance_proxy_server_example.py \
  --host 0.0.0.0 --port 8000 \
  --prefiller-hosts "$P_IP" --prefiller-ports 8101 \
  --decoder-hosts "$D_IP" --decoder-ports 8201
```

### Verify KV cache offload

#### Prepare a test request and collect counters

From the client, generate a request whose input spans multiple KV chunks. Use a new prefix for each scenario's initial write, then replay the same request file byte for byte within that scenario. Set `API` to the single-instance service or PD proxy. Check the HTTP response and `usage.prompt_tokens`. Wait for the asynchronous save to finish and confirm it in the storage tier's logs and counters before replaying the request.

```bash
export API=http://127.0.0.1:8000
export CASE_ID=a5-case1-run01   # Change the ID for each scenario and each new cold write.
python3 - <<'PY' > a5-cache-request.json
import json
import os

text = os.environ["CASE_ID"] + "\n" + "This is an A5 prefix cache test. Keep this test context in mind.\n" * 768
print(json.dumps({
    "model": "glm",
    "messages": [{"role": "user", "content": text + "\nSummarize this in one sentence."}],
    "temperature": 0,
    "max_tokens": 32,
}))
PY

curl -fsS "$API/v1/chat/completions" -H 'Content-Type: application/json' \
  --data-binary @a5-cache-request.json
```

For the SSD scenarios, capture the target's bdev counters before and after
each cold write and cold read. Run these commands on each target host and
adjust the socket list for that host. Set `SNAPSHOT` to `before-write`,
`after-write`, `before-read`, or `after-read` for each sample.

```bash
export SNAPSHOT=before-read
python3 /opt/spdk/scripts/rpc.py -s /var/tmp/a5-nof/target-0.sock bdev_get_iostat \
  > "$SNAPSHOT-target-0.json"
python3 /opt/spdk/scripts/rpc.py -s /var/tmp/a5-nof/target-1.sock bdev_get_iostat \
  > "$SNAPSHOT-target-1.json"
```

Sum the `bytes_written` and `bytes_read` deltas across the test bdevs. Take
an idle baseline over a comparable interval. Mooncake's NoF heartbeat
probes can increase `bytes_read` between requests. Compare the read delta
with that baseline and correlate it with the worker's NoF completion log.
Use `hinicadm5` or the driver's RDMA byte counters to identify the ports
that carried traffic. Compare physical-port measurements over the same
sampling interval.

#### Scenario 1 - LMCache memory only

1. Start with the memory configuration and `kv_both`. Send a request with a new prefix and wait for LMCache to log `Stored ... tokens` for that request.
2. Keep vLLM running and replay the same request. In `Retrieved X out of Y required tokens`, verify that `X = Y` and `Y > 0`. Compare the hit token count at chunk boundaries.
3. Check the startup logs for the configured backends. Hits in this scenario come from the running process's `LocalCPUBackend`. Populate the cache again after restarting the process.

#### Scenario 2 - LMCache memory + parameter-plane Mooncake NoF SSD

1. Run the scenario 2 startup command and send a new prefix. Verify that `RemoteBackend` initializes, that `Mooncake NDR registered ... HBM regions` appears, and that the SSD target's write byte count increases. To diagnose the write path, set `MC_NOF_DEBUG` to `1` in the startup command. Use `NoF first host write` to verify that the write source buffer is in LMCache DDR.
2. Wait for the cold write to finish and stop vLLM. Keep the Master and target running. Restart vLLM with the parameter-plane cold-read configuration and `kv_consumer`.

   ```bash
   MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
   CONF_DIR=/data2/a5-kvcache/conf
   LOG_DIR=/data2/a5-kvcache/log

   export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
   export PYTHONHASHSEED=0
   export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
   export HCCL_OP_EXPANSION_MODE=AIV
   export HCCL_BUFFSIZE=400
   export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
   export TASK_QUEUE_ENABLE=1
   export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
   export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
   unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
   unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

   export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-parameter-direct-cold.yaml"
   export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-parameter-direct.json"
   export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
   export MC_NOF_SKIP_TE_HBM_MR=1 MC_NOF_DISABLE_HBM_IN_CAPSULE=1
   export MC_NOF_INFLIGHT_BYTES_LIMIT=1048576
   export MC_NOF_DEBUG=1

   vllm serve "$MODEL_PATH" \
     --host 0.0.0.0 --port 8000 --api-server-count 1 \
     --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
     --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
     --served-model-name glm --gpu-memory-utilization 0.9 --no-enable-prefix-caching \
     --trust-remote-code --enforce-eager --quantization ascend \
     --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
     --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
     --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
     --kv-transfer-config '{"kv_connector":"LMCacheAscendConnector","kv_role":"kv_consumer","kv_connector_module_path":"lmcache_ascend.integration.vllm.lmcache_ascend_connector"}' \
     2>&1 | tee "$LOG_DIR/parameter-direct-cold.log"
   ```

3. Replay the original request. Check the worker logs for `NoF HBM read completed` and verify that LMCache retrieved the full required token count. Confirm that the target's read byte count and parameter-plane port RX both increased. The registration log confirms that HBM is available for I/O. The read completion log confirms that this read landed in HBM.

#### Scenario 3 - LMCache memory + data-plane Mooncake NoF SSD

1. Run the scenario 3 startup command and send a new prefix. Verify the startup route `mode=data_staging`, the source IP assignments for both data-plane NICs, and the increase in the target's write byte count.
2. Wait for the save to finish, then restart only vLLM. Use the data-plane cold-read configuration and `kv_consumer`.

   ```bash
   MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
   CONF_DIR=/data2/a5-kvcache/conf
   LOG_DIR=/data2/a5-kvcache/log

   export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
   export PYTHONHASHSEED=0
   export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
   export HCCL_OP_EXPANSION_MODE=AIV
   export HCCL_BUFFSIZE=400
   export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
   export TASK_QUEUE_ENABLE=1
   export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
   export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
   unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
   unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

   export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-data-staging-cold.yaml"
   export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-data-staging.json"
   export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
   unset MC_NOF_SKIP_TE_HBM_MR MC_NOF_DISABLE_HBM_IN_CAPSULE MC_NOF_INFLIGHT_BYTES_LIMIT
   export MC_NOF_DEBUG=1

   vllm serve "$MODEL_PATH" \
     --host 0.0.0.0 --port 8000 --api-server-count 1 \
     --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
     --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
     --served-model-name glm --gpu-memory-utilization 0.9 --no-enable-prefix-caching \
     --trust-remote-code --enforce-eager --quantization ascend \
     --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
     --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
     --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
     --kv-transfer-config '{"kv_connector":"LMCacheAscendConnector","kv_role":"kv_consumer","kv_connector_module_path":"lmcache_ascend.integration.vllm.lmcache_ascend_connector"}' \
     2>&1 | tee "$LOG_DIR/data-staging-cold.log"
   ```

3. Replay the request used for the cold write. Verify that the buffer address in `NoF host read completed` falls within the same worker's registered LMCache DDR range, that target read bytes and data-plane port RX increase, and that LMCache retrieves all required tokens. To measure the DDR-to-HBM copy, capture Host-to-Device copy time with the Ascend profiler.
4. If `Mooncake SSD read reserved CPU buffers for X/Y chunks` appears, check whether the worker continued with a smaller window and finished restoring the KV. Use the actual token count in `Retrieved` and the client response to determine the outcome.

#### Scenario 4 - Disaggregated PD + LMCache memory + parameter-plane Mooncake NoF SSD

1. Send a new prefix through the proxy. Use the request ID to verify that P ran prefill, D completed decode, and the client received the generated response. Wait for P to finish saving the cache and confirm that the target's write byte count increased.
2. Keep the Master and target running. Stop both P and D instances to clear their in-process caches. Restart D with the scenario 4 decode command. Keep `pd-offload-prefill.json` on P and use the following command to start a parameter-plane cold read.

   ```bash
   MODEL_PATH=/data2/modelscope/models/GLM-5.2-w4a4c8-mxfp4
   CONF_DIR=/data2/a5-kvcache/conf
   LOG_DIR=/data2/a5-kvcache/log

   export ASCEND_RT_VISIBLE_DEVICES=0,1,2,3,4,5,6,7
   export PYTHONHASHSEED=0
   export LMCACHE_ASCEND_CPU_ALLOCATOR=mmap
   export HCCL_OP_EXPANSION_MODE=AIV
   export HCCL_BUFFSIZE=400
   export PYTORCH_NPU_ALLOC_CONF=expandable_segments:False
   export TASK_QUEUE_ENABLE=1
   export VLLM_ASCEND_ENABLE_FLASHCOMM1=1
   export VLLM_ASCEND_ENABLE_PREFETCH_MLP=1
   unset MOONCAKE_MASTER MOONCAKE_GLOBAL_SEGMENT_SIZE MOONCAKE_ENABLE_EMBEDDED_MASTER
   unset MC_FORCE_TCP MC_FORCE_SHM MC_USE_TENT MC_USE_TEV1

   export LMCACHE_CONFIG_FILE="$CONF_DIR/lmcache-parameter-direct-cold.yaml"
   export MOONCAKE_CONFIG_PATH="$CONF_DIR/mooncake-parameter-direct.json"
   export MOONCAKE_STORE_BACKEND=cpp MC_NOF_BACKEND=spdk MC_STORE_MEMCPY=1
   export MC_NOF_SKIP_TE_HBM_MR=1 MC_NOF_DISABLE_HBM_IN_CAPSULE=1
   export MC_NOF_INFLIGHT_BYTES_LIMIT=1048576
   export MC_NOF_DEBUG=1
   export ASCEND_LOCAL_COMM_RES='{"version":"1.3"}'
   unset ASCEND_GLOBAL_RESOURCE_CONFIG

   vllm serve "$MODEL_PATH" \
     --host 0.0.0.0 --port 8101 --api-server-count 1 \
     --data-parallel-size 1 --tensor-parallel-size 8 --enable-expert-parallel \
     --max-model-len 200000 --max-num-batched-tokens 16384 --max-num-seqs 20 \
     --served-model-name glm --gpu-memory-utilization 0.9 --enable-prefix-caching \
     --trust-remote-code --enforce-eager --quantization ascend \
     --enable-auto-tool-choice --tool-call-parser glm47 --reasoning-parser glm47 \
     --kv-cache-dtype fp8 --attention_config.indexer_kv_dtype fp8 \
     --additional-config '{"enable_flashcomm1":true,"enable_cpu_binding":true,"multistream_overlap_shared_expert":true,"enable_dsa_cp":true}' \
     --kv-transfer-config "$(cat "$CONF_DIR/pd-offload-prefill.json")" \
     2>&1 | tee "$LOG_DIR/prefill-cold.log"
   ```

3. Replay the same request through the proxy. Verify that P retrieved the full remote prefix and logged the HBM read completion. Confirm that target read bytes and RX on P's parameter-plane port increased. For the same request, verify the P-to-D KV handoff, decode completion on D, and a successful client response. Check the SSD and P-to-D paths independently because an HTTP success can also result from recomputation.

### Measure performance

After functional verification, run `ais_bench` with the same input lengths, request order, output length, and concurrency. For cold-read comparisons, keep the model, target count, thresholds, and log level consistent across SSD configurations. To measure the effect of populating local memory after a read, use the same requests and read path. Record the write-back setting, local LMCache hits, and actual SSD read volume.

| Metric | How to record it |
| --- | --- |
| Request success rate | Count successful and failed client requests, and track requests with short reads or recomputation separately |
| External prefix cache hits | Record vLLM's external prefix cache hit rate alongside the actual number of tokens LMCache retrieved |
| TTFT | Record mean, P50, P95, and P99, together with concurrency and request input length |
| SSD throughput | Record the bdev byte deltas per target and report aggregate throughput in GB/s |
| NIC bandwidth | Measure client RX for reads and TX for writes. Report individual port peaks and the aggregate over the same interval. |
| PD handoff | Verify SSD read completion on P and successful KV handoff and decode on D |

Save one result set for each of the four scenarios. Verify the SSD read and write paths with logs, byte counters, and device mappings. Compare TTFT under the same test conditions.

## Maintenance

To switch scenarios, stop the client benchmark and wait for asynchronous cache saves to finish. Then stop the current vLLM instance or PD proxy. Select the container, routing JSON, and LMCache YAML for the next scenario. Keep the Master and SPDK targets for the data you plan to replay running until cold-read verification completes.

## Troubleshooting

| Symptom | Diagnosis and resolution |
| --- | --- |
| `data_staging_nof_host_buffers` is missing from the capability dictionary or is `false` | Check the path from which Python loads `mooncake.store`. Verify that the build used the correct mode, reinstall the Mooncake artifacts in the container, and restart the workers. |
| A cold SSD read hits the cache, but `NoF HBM read completed` is missing | Restart the workers with the parameter-plane cold-read command for the scenario, verify `MC_NOF_DEBUG=1`, and replay the request. Check the log interval, NDR registration, target read bytes, and parameter-plane route. |
| `remote access error`, `ABORTED - SQ DELETION`, or a qpair disconnect | Find the first error on both the initiator and target. Verify the qpair source address, RDMA provider, registered DDR/HBM buffer ranges, and runtime component versions. |
| A DDR allocation warning accompanies a short read | Check `reserved CPU buffers`, `Mooncake staged read stopped`, and the number of tokens retrieved for the same worker. For the data plane, try a smaller `mooncake_nof_read_batch_chunks` value. Check available DDR and in-flight saves for each rank, then rerun the test. |
| PD requests fail or inference runs on a single node | Check HTTP connectivity from the proxy to P and D, connector roles, and KV ports. Verify UB connectivity, `ASCEND_LOCAL_COMM_RES`, and the independent NoF routes. |

## Change History

| Version | Date | Description |
| --- | --- | --- |
| 01 | 2026-12-30 | This issue is the first official release. |
