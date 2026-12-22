# HNS5 DPDK 使用指南

## 目录

- [一、DPDK 20.11 Patch 使用指南](#一dpdk-2011-patch-使用指南)
  - [概述](#概述)
  - [特性列表](#特性列表)
  - [1. 下载 DPDK 源码](#1-下载-dpdk-源码)
  - [2. 解压源码](#2-解压源码)
  - [3. 应用 Patch](#3-应用-patch)
  - [4. 编译](#4-编译)
  - [5. 打包](#5-打包)
  - [6. 部署到模组环境运行](#6-部署到模组环境运行)
  - [7. 运行参数详解](#7-运行参数详解)
- [二、DPDK 22.11.11 源码树（dpdk-stable-22.11.11）](#二dpdk-221111-源码树dpdk-stable-221111)
  - [1. 编译环境要求](#1-编译环境要求)
  - [2. BSP SDK 的放置位置](#2-bsp-sdk-的放置位置)
  - [3. 执行编译](#3-执行编译)
  - [4. 编译与运行的区别（重要）](#4-编译与运行的区别重要)
  - [5. 清理与验证](#5-清理与验证)

> 第一部分为 **DPDK 20.11.10 + Patch** 的使用流程；第二部分为仓库内附带的 **DPDK 22.11.11 完整源码树**（`dpdk-stable-22.11.11/`），两套基线各自独立，按需选用。

---

## 一、DPDK 20.11 Patch 使用指南

### 概述

本 patch 为 DPDK 20.11.10 添加 HNS5 网卡驱动支持，主要包括：

- **新增 `hns5` 网卡驱动** (`drivers/net/hns5/`)：包含以太网收发、RSS、FDIR、流量管理等功能
- **新增 `hns5` 内存池驱动** (`drivers/mempool/hns5/`)：提供 BMU 内存池管理
- **修改 test-pmd**：适配 hns5 网卡的 RETA 表大小和内存池操作
- **修改 l3fwd 示例**：适配 hns5 网卡的 offload 特性
- **修改 librte_mempool**：新增内存池 ops 标志位支持
- **新增编译脚本** `hns5_compile.sh`（aarch64 本地编译，自动解压 SDK 头文件、生成桩库）和打包脚本 `hns5_pack.sh`
- **附带 DPDK 22.11.11 完整源码树** (`dpdk-stable-22.11.11/`)：已内置 hns5 的 net / mempool / crypto 驱动，无需再打 patch，详见第二部分

---

### 特性列表

> 以下特性列表基于 patch 源码分析得出，参考了 [hinic3 PMD 特性列表](https://atomgit.com/openeuler/dpdk/tree/hinic3_master#4-特性列表) 的格式。

#### 通用特性

| Feature | 支持 | Feature | 支持 | Feature | 支持 |
|---------|:----:|---------|:----:|---------|:----:|
| Speed capabilities | - | RSS hash | Y | Rx descriptor status | - |
| Link speed configuration | - | RSS key update | Y | Tx descriptor status | - |
| Link status | Y | RSS reta update | Y | FW version | - |
| Tx queue count | - | VMDq | - | Stats per queue | Y |
| Link status event | - | Basic stats | Y |Queue status event | - |
| Removal event | - | Extended stats | Y | FW version | - |
| Rx interrupt | - | VLAN filter | - | Lock-free Tx queue | - |
| DCB | - | EEPROM dump | - | Flow control | - |
| SR-IOV | - | Module EEPROM dump | - | Hairpin | Y |
| Fast mbuf free | - | Registers dump | - | | |
| Rate limitation | - | Traffic manager | - | | |
| Free Tx mbuf on demand | - | Congestion management | - | | |
| Multiprocess aware | - | Queue start/stop | - | | |
| Runtime Rx queue setup | - | Inline crypto | - | | |
| Runtime Tx queue setup | - | Inline protocol | - | LED | - |
| Shared Rx queue | - | CRC offload | Y |  Linux | Y |
| Burst mode info | - | VLAN offload | Y | FreeBSD | - |
| Power mgmt address monitor | - | QinQ offload | - |Windows | - |
| MTU update | Y | FEC | - | ARMv8 | Y |
| Buffer split on Rx | - | IP reassembly | - |  ARMv7 | - |
| Scattered Rx | Y | L3 checksum offload | Y | Power8 | - |
| LRO | - | L4 checksum offload | Y | rv64 | - |
| TSO | - | Timestamp offload | - |  x86-32 | - |
| Promiscuous mode | Y | MACsec offload | - | x86-64 | - |
| Allmulticast mode | Y | Inner L3 checksum | - | Usage doc | - |
| Unicast MAC filter | Y | Inner L4 checksum | - |Design doc | - |
| Multicast MAC filter | - | Packet type parsing | Y |Perf doc | - |

#### Rx Offload 能力

| Offload | 支持 | 说明 |
|---------|:----:|------|
| Scattered Rx | Y | 支持分散接收 |
| RSS Hash | Y | 接收报文带 RSS hash 值 |
| Keep CRC | Y | 保留 CRC（可选关闭 CRC 校验） |
| VLAN Strip | Y | 接收侧 VLAN 剥离 |
| Checksum | - | **不支持 RX Checksum 卸载**，请求会导致 `dev_configure` 失败 |
| LRO | - | 不支持 |
| Jumbo Frame | - | 不支持（MTU 受限） |


#### 使用约束

1. **必须使用 hns5_bmu 内存池**：网卡驱动依赖自有的 BMU 内存池驱动（`drivers/mempool/hns5/`），不能使用标准 `rte_pktmbuf_pool_create`。test-pmd 已修改为调用 `rte_pktmbuf_pool_create_by_ops(..., "hns5_bmu")`。
2. **MAC 地址数量限制**：`max_mac_addrs = 1`，仅支持单播 MAC 设置（`mac_addr_set`），不支持多播 MAC 增删（`mac_addr_add`/`mac_addr_remove`）。
3. **RSS RETA 超大**：RETA 表大小为 1024，超过 DPDK 原生 512 上限。test-pmd 中已移除 `ETH_RSS_RETA_SIZE_512` 的限制检查，并将 `reta_conf` 数组从 8 扩展到 16。
4. **需 SDK 依赖，运行需 BSP**：编译时需要 `S920L18_SDK_004.zip` 提供 uDriver（hidrv/ndrv）头文件，脚本自动解压到 `drivers/net/hns5/dependency/`；链接期使用自动生成的**桩库** `libhidrv_api.so`（空实现），运行期由模组 BSP 提供的真实 `/lib64/libhidrv_api.so` 接管（驱动 RUNPATH 自动回退）。
5. **不支持 VLAN Filter**：仅支持 VLAN strip/insert offload，不支持 VLAN ID 过滤。
6. **不支持 Tx Traffic Manager API**：驱动内部使用 TM 进行 Tx 队列绑定，但未对外暴露 `rte_tm` API。
7. **混杂模式下不支持 VLAN 剥离**：开启混杂模式（promiscuous mode）时，VLAN strip offload 不生效。
8. **报文类型解析（PTYPE）范围有限**：报文解析目前仅支持 IPv4 / IPv6 / TCP / UDP，其他协议类型不识别。
9. **xstats 统计口径**：xstats 目前统计的是 **MAC 层**的计数，非以太网端口级统计，数据口径与预期可能不一致。
10. **非混杂模式下 MAC 地址随机生成**：非混杂模式下 MAC 地址为随机生成，每次启动都会变化，不固定。
11. **Hairpin模式限制**：Hairpin功能目前仅支持mode 0，即本端口转发。
12. **单进程互斥与 BMU 复位约束**：net/mempool/crypto 共用 `/run/hns5-bmu/bmu0.owner` 主锁，同一服务器同一时刻仅允许一个进程持有；每个新进程首次使用 BMU 前执行一次 PF/VF reset（crypto 先初始化则 net 建池跳过）。crypto 关闭时若同进程 net/mempool 仍在使用，`defer_reset` 会跳过关闭阶段 reset，推迟到下一个新进程启动时执行；同进程内 crypto 关闭后不能再次 acquire（返回 `-EBUSY`），运行期热插拔 crypto 与多线程并发初始化不属于支持范围。锁目录 `/run/hns5-bmu` 必须由 root 或管理员预创建并 chown 给运行用户、权限 0700，锁文件权限 0600；secondary 进程不参与该跨进程独占保证。

---

### 1. 下载 DPDK 源码

```bash
wget https://fast.dpdk.org/rel/dpdk-20.11.10.tar.xz
```

### 2. 解压源码

```bash
tar -xf dpdk-20.11.10.tar.xz
```

解压后得到目录 `dpdk-stable-20.11.10`（官方 stable 发布包顶层目录带 `stable` 前缀），进入该目录：

```bash
cd dpdk-stable-20.11.10
```

### 3. 应用 Patch

patch 文件位于**本仓库** `DPDK_20.11_patch/hns5_20_11.patch`（即本 README 同级目录下的 `DPDK_20.11_patch/` 子目录，非 DPDK 官方发布内容）。由 `diff -ruN` 生成（非 git format-patch 格式），将其复制到源码根目录，在 `dpdk-stable-20.11.10` 目录内执行：

```bash
patch -p1 < hns5_20_11.patch
```

> **注意**：如遇空白差异导致失败，可加 `--ignore-whitespace -l` 重试；仍失败则手动处理生成的 `.rej` 文件。

### 4. 编译

#### 4.1 环境要求

编译脚本 `hns5_compile.sh` **仅支持在 aarch64 主机上本地编译**（x86 交叉编译已移除）。在 aarch64 服务器（openEuler/CentOS 系）上安装工具链：

```bash
dnf install -y gcc meson ninja-build pkgconf-pkg-config numactl-devel unzip
```

要求：`/usr/include/numa.h` 存在（numactl-devel），`gcc`/`meson`/`ninja`/`pkg-config`/`nm`/`unzip` 可用。

#### 4.2 获取 SDK

从[华为支持网站](https://support.huawei.com/enterprise/zh/edge-computing-and-server/s920l18-pid-267076760/software/267397720?idAbsPath=fixnode01|23710424|251364417|261608284|262279635|267076760)下载 `S920L18_SDK_004.zip`，放到 **dpdk 源码目录的上层**（与 `dpdk-stable-20.11.10` 同级）：

```
.
├── S920L18_SDK_004.zip
└── dpdk-stable-20.11.10/    ← 应用过 patch 的源码目录
```

SDK 提供驱动所依赖的 uDriver（hidrv/ndrv）API 头文件。

#### 4.3 执行编译

在 dpdk 源码根目录执行：

```bash
./hns5_compile.sh
```

SDK zip 不在默认位置时，三种方式任选其一：

```bash
./hns5_compile.sh /path/to/S920L18_SDK_004.zip        # 方式一：位置参数
SDK_ZIP=/path/to/S920L18_SDK_004.zip ./hns5_compile.sh  # 方式二：环境变量
SDK_DIR=/path/to/extracted_sdk ./hns5_compile.sh       # 方式三：已解压的 SDK 目录
```

可选环境变量：`CHIP`（默认S920L18 的 SoC）、`BD_VERSION`（默认 `v400`，单板版本）。

#### 4.4 编译过程说明

脚本自动完成以下步骤，无需手动干预：

1. **检查工具链**：校验 aarch64 架构及 gcc/meson/ninja/pkg-config/numactl-devel
2. **解压 SDK 头文件**：提取 uDriver 的 hidrv/native 头文件到 `drivers/net/hns5/dependency/{hidrv,native}`
3. **生成桩库**：自动生成只含空实现的 `libhidrv_api.so` 供链接期使用（真实库在模组上运行时加载）
4. **meson/ninja 构建**：release + 动态库，构建 test-pmd、l3fwd 示例及 hns5 驱动；随后按 hns5 实际引用的符号重新生成精确桩库并完成全量链接

编译产物：

- `build/app/dpdk-testpmd` — test-pmd 可执行文件
- `build/drivers/*so*` — 各驱动动态库（含 `librte_net_hns5.so`、`librte_mempool_hns5.so`）
- `build/lib/*so*` — DPDK 核心动态库

### 5. 打包

编译成功后，在源码根目录执行：

```bash
./hns5_pack.sh
```

在当前目录生成两个文件：

| 文件 | 内容 |
|------|------|
| `build.tgz` | `build/drivers/*so*` + `build/lib/*so*`（DPDK 核心库 + hns5 驱动库） |
| `dpdk-testpmd` | test-pmd 可执行文件 |

### 6. 部署到模组环境运行

#### 6.1 拷贝产物到模组

将 `build.tgz` 和 `dpdk-testpmd` 传输到模组（aarch64 目标板），例如通过 scp：

```bash
scp build.tgz dpdk-testpmd root@<模组IP>:/root/hns5/
```

也可通过 U 盘、TFTP 等方式拖动文件到模组环境。

#### 6.2 解压并配置运行环境

在模组上执行：

```bash
mkdir -p /root/hns5 && cd /root/hns5
tar -xzvf build.tgz          # 解压出 build/drivers/*.so 和 build/lib/*.so
chmod +x dpdk-testpmd
export LD_LIBRARY_PATH=/root/hns5/build/lib:/root/hns5/build/drivers:$LD_LIBRARY_PATH
```

> **重要**：
> - **找不到 rte 库（librte_*.so）时**：必须将 `build/lib` 和 `build/drivers` 加入 `LD_LIBRARY_PATH`，程序启动时会从中加载 DPDK 核心库和 hns5 驱动库。典型报错：`error while loading shared libraries: librte_eal.so.21.11: cannot open shared object file`。
> - 编译产物中的 `libhidrv_api.so` 是**桩库**（空实现），仅用于链接；运行时驱动 RUNPATH 会回退加载模组 BSP 提供的真实 `/lib64/libhidrv_api.so`，请确认模组 BSP 已正确安装。
> - 建议将 `export LD_LIBRARY_PATH=...` 写入 `/etc/profile` 或启动脚本，避免每次手动设置：
>   ```bash
>   echo 'export LD_LIBRARY_PATH=/root/hns5/build/lib:/root/hns5/build/drivers:$LD_LIBRARY_PATH' >> /etc/profile
>   source /etc/profile
>   ```
> - 可用以下命令验证库路径是否生效：
>   ```bash
>   ldd dpdk-testpmd | grep "not found"      # 无输出即正常
>   ```

**模组运行期依赖**：

| 依赖库 | 必需性 | 缺失时典型报错 |
|---|---|---|
| `libnuma.so.1` | 必须（DPDK EAL 依赖 numactl 用户态库） | `error while loading shared libraries: libnuma.so.1: cannot open shared object file` |
| `libsecurec.so` | 视模组 BSP 而定 | `error while loading shared libraries: libsecurec.so: cannot open shared object file` |

若存在其他依赖库在模组上缺失，可直接从**编译环境**（aarch64 编译机）拷贝这两个库到模组 `/lib64/`：

```bash
# 在编译机上执行
scp /usr/lib64/libnuma.so.1 root@<模组IP>:/lib64/
scp <libsecurec.so所在路径>/libsecurec.so root@<模组IP>:/lib64/
```

> **建议：关注 glibc 版本**。编译环境的 glibc 版本需**低于或等于**目标模组环境的 glibc 版本，否则产物在模组上运行时会因符号版本缺失而报错：
> ```
> /lib64/libc.so.6: version `GLIBC_2.xx' not found
> ```
> 查看与验证方法：
>
> ```bash
> # 编译机
> ldd --version            # 查看编译环境 glibc 版本
> # 模组
> ldd --version            # 查看模组 glibc 版本，需 >= 编译机版本
> objdump -T dpdk-testpmd | grep GLIBC_ | sort -u   # 查看产物实际依赖的 GLIBC 符号版本
> ```
>
> 若编译机 glibc 高于模组，请在与模组同版本或更低版本的系统环境中编译。

#### 6.3 配置大页内存

hns5 驱动依赖大页内存，需在模组上配置 **32M 大页**并挂载（以 256 个大页、共 8G 为例，按实际内存调整）：

```bash
# 0. 确认模组支持的 32M 大页（应看到 hugepages-32768kB 目录）
ls /sys/kernel/mm/hugepages/

# 1. 配置大页数量（运行时生效，重启失效）
echo 256 > /sys/kernel/mm/hugepages/hugepages-32768kB/nr_hugepages

# 2. 挂载大页文件系统（指定 pagesize=32M）
mkdir -p /mnt/huge
mount -t hugetlbfs -o pagesize=32M nodev /mnt/huge

# 3. 验证：读取 sysfs 计数（nr_hugepages 为配置总量，free_hugepages 为当前剩余）
cat /sys/kernel/mm/hugepages/hugepages-32768kB/nr_hugepages
cat /sys/kernel/mm/hugepages/hugepages-32768kB/free_hugepages
ls /mnt/huge                # 空目录即为正常，运行时会动态创建文件
```

如需重启后保留配置，将大页数量写入内核启动参数（如 GRUB：`hugepagesz=32M hugepages=256`），并将挂载项加入 `/etc/fstab`：

```
nodev  /mnt/huge  hugetlbfs  pagesize=32M  0  0
```

#### 6.4 运行

环境就绪后即可运行 test-pmd，启动时需通过 `--huge-dir` 指定大页目录、`-d` 指定驱动库目录，命令与参数详见第 7 章：

```bash
./dpdk-testpmd -l 0-3 \
    --huge-dir /mnt/huge \
    -d build/drivers \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=2 --forward-mode=io
```

> **为什么必须加 `-d build/drivers`**：hns5 网卡驱动与内存池驱动以动态库形式提供（`librte_net_hns5.so`、`librte_mempool_hns5.so`）。EAL 启动时只从默认安装路径（如 `/usr/lib64/dpdk/`）加载 PMD 库，`-d build/drivers` 让 EAL 从该目录加载驱动库并注册 `net_hns5` vdev 类型和 `hns5_bmu` 内存池 ops。缺少该参数时启动报错：
> ```
> EAL: failed to parse device "net_hns5_0"
> EAL: no driver found for device net_hns5_0
> Cannot get mempool ops          # 内存池 ops 同样无法注册
> ```
> 注意：`build/drivers` 为相对路径，需在解压出 `build/` 的目录（如 `/root/hns5`）下执行；否则请改用绝对路径 `-d /root/hns5/build/drivers`。

---

### 7. 运行参数详解

hns5 驱动注册为 **vdev 虚拟设备驱动**（`RTE_PMD_REGISTER_VDEV(net_hns5, ...)`），不通过 PCI 扫描发现网卡，必须在 EAL 参数中通过 `--vdev` 显式创建端口。

#### 7.1 vdev 参数说明

| 参数 | 必填 | 取值范围 | 默认值 | 说明 |
|------|:----:|---------|--------|------|
| `port` | 是 | 0~31 | 无 | CPU 侧端口 ID（cport），用于 POE 转发绑定 |
| `share_group` | 是 | 0~23（1 除外） | 无 | RX 共享组 ID，需外部人工分配以避免多端口冲突。group 1 被控制网口占用，不可使用（本文示例统一使用 2、3） |
| `mode` | 是 | 见 7.2 节 | 无 | MAC 端口模式（物理接口协议类型） |
| `macport` | 否 | 0~31 | `port` 值 | MAC 侧端口 ID（mport） |
| `fw_tnl` | 否 | 0 或 1 | 1 | 硬件隧道分发表开关，`fw_tnl=0` 关闭 |
| `base_tnl` | 否 | 0~248 | `port * 8` | 隧道分发表基址（每 cport 占 8 项） |

> **注意**：`port` 和 `macport` 均必须小于 32（驱动内部用于 `1U << id` 位图索引）。TX 队列数固定为 8（与 TM 每端口队列数一致），不支持通过 devarg 调整。

#### 7.2 支持的端口模式（`mode` 参数取值）

```
100BASE_FX | 1000BASE_X | SGMII | QSGMII | 2G5BASE_X | 10GBASE_R |
FLEXMII_5G2P | FLEXMII_10G2P | FLEXMII_20G2P | FLEXMII_10G4P | FLEXMII_20G4P |
5GBASE_R | 5GBASE_KR | XAUI | 25GBASE_R | 40GBASE_R | 50GBASE_R | 100GBASE_R
```

#### 7.3 运行 test-pmd（基础收发测试）

```bash
./dpdk-testpmd -l 0-3 \
    --huge-dir /mnt/huge \
    -d build/drivers \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=2 --forward-mode=io
```

参数说明：
- `--huge-dir /mnt/huge`：指定大页目录（见 6.3 节，需先配置并挂载 32M 大页）
- `-d build/drivers`：指定 PMD 驱动库目录，EAL 从中加载 `librte_net_hns5.so`、`librte_mempool_hns5.so` 等驱动（缺失时的报错见 6.4 节）
- `--vdev "net_hns5,..."`：创建 hns5 端口，必填 `port`/`share_group`/`mode` 三项
- `--rxq=4 --txq=4`：收发队列数（最大 8，收队列受 `HNS5_POE_CPU_GRP_QUE_NUM` 限制，发队列受 TM 每端口队列数限制）
- `--forward-mode=io`：IO 转发模式（同口收发）

进入交互模式后常用命令：

```
testpmd> show port info 0          # 查看端口信息（offload 能力、队列数、速率）
testpmd> show port 0 rss-hash      # 查看 RSS hash 配置
testpmd> set promisc all on        # 开启混杂模式
testpmd> set fwd io                # 设置转发模式
testpmd> start                     # 开始转发
testpmd> show port stats 0         # 查看收发统计
testpmd> stop                      # 停止转发
testpmd> quit                      # 退出
```

#### 7.4 多端口运行

每个物理端口需要单独的 `--vdev`，`port` 和 `share_group` 不能重复：

```bash
./dpdk-testpmd -l 0-7 \
    --huge-dir /mnt/huge \
    -d build/drivers \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    --vdev "net_hns5_1,port=1,share_group=3,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=4
```

#### 7.5 test-pmd 运行注意事项

1. **内存池已固定为 hns5_bmu**：patch 将 testpmd 默认内存池分支（`MP_ALLOC_MEMZONE`）改为 `rte_pktmbuf_pool_create_by_ops(..., "hns5_bmu")`，内存池名固定为 `bmu_pool6`。**无需**（也不支持）再指定 `--mp-alloc` 其他模式。
2. **RSS RETA 查询/设置**：RETA 表为 1024 项，test-pmd 已适配，按 DPDK 20.11 语法使用：
   ```
   testpmd> show port 0 rss reta 64 (0xffffffffffffffff)     # 查询 RETA 表项（64 位十六进制掩码）
   testpmd> port config 0 rss reta (0,1)(1,2)(2,3)           # 设置 RETA 表项（索引,队列）
   ```
3. **MTU 设置**：
   ```
   testpmd> port config mtu 0 9000    # 需硬件支持，超限会告警并取最大值
   ```
4. **启动/打流时的历史包残留报错**：启动或开始打流时可能出现部分地址相关报错，属**历史包残留**所致，不影响正常转发，可直接忽略；必要时 `stop` 后重新 `start` 即可。

#### 7.6 常见启动失败排查

| 现象（日志关键字） | 原因 | 处理 |
|---|---|---|
| `no args:mode` | vdev 缺少 `mode` 参数 | 检查 `--vdev` 参数完整性 |
| `share_group must be specified` | 缺少 `share_group` 参数 | 必填项，需人工分配 |
| `invalid mode:xxx` | `mode` 拼写不在 7.2 列表内 | 核对取值 |
| `invalid cport_id/mport_id, must be < 32` | 端口号超界 | 使用 0~31 |
| `unsupport port speed:0x%x for port mode:%u` | 速率与模式不匹配 | 核对模式支持的速率 |
| `failed to hns5_tm_platform_dev_probe` | TM 平台设备初始化失败 | 检查 BSP/内核驱动加载状态 |
| `failed to hidrv_ppe_vf_open_pool` | PPE 内存池打开失败 | 检查 BMU 依赖与固件状态 |
| `failed to parse device` / `no driver found for device net_hns5_0` / `Cannot get mempool ops` | 启动命令缺少 `-d build/drivers`，EAL 未加载 hns5 驱动库 | 补加 `-d build/drivers`（见 6.4 节说明） |

---

## 二、DPDK 22.11.11 源码树（dpdk-stable-22.11.11）

本仓库同时维护 DPDK 22.11.11 的完整源码树，位于 `dpdk-stable-22.11.11/`，
与 `DPDK_20.11_patch/` 同级。该树在 22.11.11 发布版基础上包含 hns5 的完整支持：

- `drivers/net/hns5/`：hns5 POE 网卡驱动（收发、RSS、FDIR、流表、统计）
- `drivers/mempool/hns5/`：BMU 内存池驱动
- `drivers/crypto/hns5/`：hns5 SEC 加解密 PMD（POE 模式，SM4-CBC/SM3-HMAC 验收）
- `doc/guides/nics/hns5.rst`、`doc/guides/cryptodevs/hns5.rst`：用户指南
- `buildtools/`：编译脚本

### 1. 编译环境要求

| 项 | 要求 | 说明 |
|---|---|---|
| 架构 | aarch64 本机编译 | 在 x86_64 上则走交叉编译，需 `aarch64-linux-gnu-gcc` 及 sysroot |
| 工具 | `cc`、`meson`、`ninja`、`pkg-config`、`nm`、`unzip`、`python3` | 脚本启动即检查，缺哪个报哪个 |
| 依赖库 | libnuma 开发头文件 | 本机需 `/usr/include/numa.h`；交叉需 `/usr/aarch64-linux-gnu/include/numa.h` |
| BSP SDK | `S920L18_SDK_004.zip` | 厂商专有代码，**不入库**，需自行获取 |

### 2. BSP SDK 的放置位置

脚本默认在**仓库根目录**（`dpdk-stable-22.11.11/` 的上一级）找 `S920L18_SDK_004.zip`。
zip 放在别处时，用下面任一方式告知，不必改脚本：

```bash
./buildtools/hns5_compile.sh /absolute/path/S920L18_SDK_004.zip   # 位置参数
SDK_ZIP=/absolute/path/S920L18_SDK_004.zip ./buildtools/hns5_compile.sh
SDK_DIR=/already/extracted/sdk  ./buildtools/hns5_compile.sh      # 已解压，跳过 unzip
```

### 3. 执行编译

```bash
cd dpdk-stable-22.11.11
./buildtools/hns5_compile.sh              # release，输出到 build/
./buildtools/hns5_compile.sh --debug      # debugoptimized，输出到 build-debug/
```

脚本按固定顺序做四件事：

1. 从 SDK zip 中取出 uDriver（hidrv/ndrv）API 头文件，按 BSP 的安装布局摊平到
   `drivers/net/hns5/dependency/{hidrv,native}/`；
2. 生成**链接期桩库** `dependency/lib64/libhidrv_api.so`（空实现），使 `-lhidrv_api`
   在只有目标文件时也能解析；
3. `meson setup`：只启用 `net/hns5`、`mempool/hns5`、`crypto/hns5` 三类驱动，应用取
   `test-pmd` 与 `test-crypto-perf`，示例取 `l2fwd-crypto`，并把 git 短哈希与构建时间
   编成 build id（probe 时打印，可据此确认二进制来自哪份源码）；
4. `ninja`：先单独编出 hns5 的目标文件，按**实际被引用的符号**重建桩库，再做全量构建。

产物位置：

| 产物 | 路径 |
|---|---|
| testpmd | `build/app/dpdk-testpmd` |
| crypto 压测/校验 | `build/app/dpdk-test-crypto-perf` |
| hns5 驱动库 | `build/drivers/`（`librte_net_hns5` / `librte_mempool_hns5` / `librte_crypto_hns5`，各含 `.so` 与 `.a`）|

构建选项（`--help` 列出全部）：

| 选项 | 作用 |
|---|---|
| `--debug` / `-d` | `debugoptimized` 构建，输出到 `build-debug/`；默认 release 到 `build/`，两者可并存 |
| `--frame-pointers` | 保留帧指针（`-fno-omit-frame-pointer`），使 `perf record -g fp` 能逐级回溯调用栈；不开时每个样本只有一层栈。火焰图定位每 op 固定开销时必开 |
| `--chip=NAME` | 取 SDK 内哪个 SoC 的头文件目录（`nativedrv/soc/<NAME>`）；不传则自动探测，SDK 内只有一个该目录时直接采用 |
| `--bd-version=VER` | 取哪套 BD 描述符头（`module_type_api/bd_<VER>`），默认 `v400` |

环境变量 `SDK_ZIP` / `SDK_DIR` / `CHIP` / `BD_VERSION` / `HNS5_FRAME_POINTERS=1`
仍然有效（等价于对应选项），便于在 CI 里注入。

> `meson setup` 之后脚本会核对 `build/build.ninja` 里这些 flag 是否真的落地，
> 没落地就直接报错退出 —— 早期版本因为重复传两次 `-Dc_args` 而把帧指针静默丢掉，
> 却照样打印"已开启"，这类问题现在会被自检拦住。

### 4. 编译与运行的区别（重要）

运行依赖：
- BSP 提供的真实 `/lib64/libhidrv_api.so`
- SEC/BMU/POE 的 `/dev` 设备节点
- 32 MiB 大页挂载 `/mnt/huge32m`。

### 5. 清理与验证

大页与池残留清理脚本在 `usertools/`：

```bash
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --status       # 查看 rtemap_* 残留与大页占用
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --hugepages    # 只清 EAL 大页文件
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --full         # 校验锁文件 + 清 pool + DPDK runtime + 大页
```

正确性验证材料放在仓库根 `test/`：`hns5_crypto_verify_guide.md` 为验证指南（用例、判据与
排查），`sm4_sm3_verify.vec` 为单文件多段测试向量（`--test-name` 选择），其中
`sm4_sm3_chain_64` 段含 GM/T 0002-2012 国标 SM4-CBC 向量，供 test-crypto-perf
直接消费，无需额外脚本：

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev crypto_hns5 -- \
    --devtype crypto_hns5 --ptest verify --optype cipher-only \
    --cipher-algo sm4-cbc --cipher-op encrypt --cipher-key-sz 16 --cipher-iv-sz 16 \
    --buffer-sz 16 --total-ops 1 --burst-sz 1 \
    --test-name sm4_sm3_chain_64 --test-file ../test/sm4_sm3_verify.vec
# 判据：Failed Ops = 0，密文应为 681edf34d206965e86b3e94f536e4246
```
