# HNS5 DPDK 使用指南

## 目录

- [一、概述与特性列表](#一概述与特性列表)
  - [概述](#概述)
  - [特性列表](#特性列表)
  - [使用约束](#使用约束)
- [二、安装方式](#二安装方式)
  - [1. 方式 A：DPDK 20.11.10 源码树（dpdk-stable-20.11.10）](#1-方式-adpdk-201110-源码树dpdk-stable-201110)
  - [2. 方式 B：DPDK 20.11.10 + Patch（已过期）](#2-方式-bdpdk-201110--patch已过期)
  - [3. 方式 C：DPDK 22.11.11 源码树（dpdk-stable-22.11.11）](#3-方式-cdpdk-221111-源码树dpdk-stable-221111)
  - [4. 三种方式对比](#4-三种方式对比)
- [三、编译](#三编译)
  - [1. 编译环境要求](#1-编译环境要求)
  - [2. 获取与放置 BSP SDK](#2-获取与放置-bsp-sdk)
  - [3. 执行编译](#3-执行编译)
  - [4. 编译选项（22.11.11）](#4-编译选项221111)
  - [5. 编译产物与打包](#5-编译产物与打包)
- [四、部署与运行](#四部署与运行)
  - [1. 部署到模组环境](#1-部署到模组环境)
  - [2. 配置大页内存](#2-配置大页内存)
  - [3. vdev 参数说明](#3-vdev-参数说明)
  - [4. 支持的端口模式](#4-支持的端口模式)
  - [5. 运行 test-pmd](#5-运行-test-pmd)
  - [6. 多端口运行](#6-多端口运行)
  - [7. 运行注意事项](#7-运行注意事项)
  - [8. 常见启动失败排查](#8-常见启动失败排查)
- [五、清理与验证（22.11.11）](#五清理与验证221111)
  - [1. 清理脚本](#1-清理脚本)
  - [2. crypto 验证](#2-crypto-验证)

> [!NOTE]
> 本指南将**安装方式**与**编译、运行方式**解耦：无论使用源码树还是 Patch，本质只是获取源码的方式不同；编译流程与运行方式通用，差异处单独标注。

---

## 一、概述与特性列表

### 概述

本仓库提供以下获取 hns5 支持的方式（详见[二、安装方式](#二安装方式)，方式 B 已过期，推荐使用方式 A 或 C）：

- **DPDK 20.11.10 源码树** (`dpdk-stable-20.11.10/`)：已内置 hns5 支持及后续修复，开箱即编
- **DPDK 20.11.10 + Patch** (`DPDK_20.11_patch/hns5_20_11.patch`)：在官方 20.11.10 源码上打 patch（**已过期，不再维护**，仅作历史参考）
- **DPDK 22.11.11 源码树** (`dpdk-stable-22.11.11/`)：已内置 hns5 的 net / mempool / crypto 驱动

hns5 支持主要包括：

- **新增 `hns5` 网卡驱动** (`drivers/net/hns5/`)：包含以太网收发、RSS、FDIR、Hairpin 等功能
- **新增 `hns5` 内存池驱动** (`drivers/mempool/hns5/`)：提供 BMU 内存池管理
- **新增 `hns5` crypto 驱动** (`drivers/crypto/hns5/`，仅 22.11.11 树提供)：hns5 SEC 加解密 PMD（POE 模式，SM4-CBC/SM3-HMAC 验收）
- **修改 test-pmd**：适配 hns5 网卡的内存池操作；20.11.10 另外适配了 RETA 表大小（22.11.11 树内 test-pmd 未适配 RETA 上限，见[使用约束](#使用约束)第 3 条）
- **修改 l3fwd 示例**（20.11.10）**/ l2fwd-crypto 示例**（22.11.11）：适配 hns5 网卡
- **修改 librte_mempool**：20.11.10 新增内存池 ops 标志位支持；22.11.11 补充 `hns5_bmu` 相关适配
- **编译/打包/清理脚本**：`hns5_compile.sh`、`hns5_pack.sh`（20.11.10）；`buildtools/hns5_compile.sh`、`usertools/hns5_clean.sh`（22.11.11）

---

### 特性列表

> 以下特性列表基于 hns5 驱动源码分析得出，参考了 [hinic3 PMD 特性列表](https://atomgit.com/openeuler/dpdk/tree/hinic3_master#4-特性列表) 的格式。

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
| Checksum | Y | 支持 IP/L4 checksum 结果上报（RX 路径写 `PKT_RX_*_CKSUM_GOOD/BAD`） |
| LRO | - | 不支持 |
| Jumbo Frame | Y | 支持，最大 MTU 9000 |


### 使用约束

1. **必须使用 hns5_bmu 内存池**：网卡驱动依赖自有的 BMU 内存池驱动（`drivers/mempool/hns5/`），不能使用标准 `rte_pktmbuf_pool_create`。test-pmd 已修改为调用 `rte_pktmbuf_pool_create_by_ops(..., "hns5_bmu")`。
2. **MAC 地址数量限制**：`max_mac_addrs = 1`，仅支持单播 MAC 设置（`mac_addr_set`），不支持多播 MAC 增删（`mac_addr_add`/`mac_addr_remove`）。
3. **RSS RETA 超大**：RETA 表大小为 1024 项，超过 DPDK 原生 512 项上限。**20.11.10** 的 test-pmd 中已移除 `ETH_RSS_RETA_SIZE_512` 的限制检查，并将 `reta_conf` 数组从 8 扩展到 16；**22.11.11** 树内 test-pmd 未做该适配，`show port ... rss reta` / `port config ... rss reta` 仍受 512 上限约束（驱动 API 本身支持 1024 项）。
4. **需 SDK 依赖，运行需 BSP**：编译时需要 `S920L18_SDK_004.zip` 提供 uDriver（hidrv/ndrv）头文件，脚本自动解压到 `drivers/net/hns5/dependency/`；链接期使用自动生成的**桩库** `libhidrv_api.so`（空实现），运行期由模组 BSP 提供的真实 `/lib64/libhidrv_api.so` 接管（驱动 RUNPATH 自动回退）。
5. **不支持 VLAN Filter**：仅支持 VLAN strip/insert offload，不支持 VLAN ID 过滤。
6. **不支持 Tx Traffic Manager API**：驱动内部使用 TM 进行 Tx 队列绑定，但未对外暴露 `rte_tm` API。
7. **混杂模式下不支持 VLAN 剥离**：开启混杂模式（promiscuous mode）时，VLAN strip offload 不生效。
8. **报文类型解析（PTYPE）范围有限**：RX 路径支持 L3（IPv4/IPv6 及带扩展头）、L4（TCP/UDP），其他协议类型识别为 `RTE_PTYPE_UNKNOWN`。
9. **xstats 统计口径**：xstats 包含 **MAC 层 MIB 计数**（`mac_*`）、队列计数（`ipackets`/`ibytes`/`opackets`/`obytes` 及错误细分）以及 PPE/POE/TM 丢弃计数（`ppe_*`/`tm_vf_tail_drop`/`poe_add_fail_drop` 等）；基础 `rte_eth_stats` 的 `imissed`/`rx_nombuf` 未统计（恒为 0）。
10. **非混杂模式下 MAC 地址随机生成**：非混杂模式下 MAC 地址为随机生成，每次启动都会变化，不固定。
11. **Hairpin 模式限制**：Hairpin 功能目前仅支持 mode 0，即本端口转发。
12. **单进程互斥与 BMU 复位约束**：
    - **主锁**：net/mempool/crypto 共用 `/run/hns5-bmu/bmu0.owner` 主锁，同一服务器同一时刻仅允许一个进程持有；锁目录 `/run/hns5-bmu` 必须由 root 或管理员预创建并 chown 给运行用户、权限 0700，锁文件权限 0600。
    - **复位**：每个新进程首次使用 BMU 前执行一次 PF/VF reset（crypto 先初始化则 net 建池跳过）。crypto 关闭时若同进程 net/mempool 仍在使用，`defer_reset` 会跳过关闭阶段 reset，推迟到下一个新进程启动时执行。
    - **限制**：同进程内 crypto 关闭后不能再次 acquire（返回 `-EBUSY`）；运行期热插拔 crypto 与多线程并发初始化不属于支持范围。
    - **secondary**：secondary 进程不参与该跨进程独占保证。

---

## 二、安装方式

以下方式任选其一（方式 B 已过期，推荐方式 A 或 C），目标都是得到一份带 hns5 支持的 DPDK 源码目录，后续编译与运行步骤完全相同。

### 1. 方式 A：DPDK 20.11.10 源码树（dpdk-stable-20.11.10）

本仓库自带 DPDK 20.11.10 完整源码树，位于 `dpdk-stable-20.11.10/`，与 `DPDK_20.11_patch/` 同级。该树已内置 hns5 支持（在 Patch 基础上继续合入了后续修复），可直接编译，无需再打 patch。

源码树内容：

- `drivers/net/hns5/`：hns5 POE 网卡驱动（收发、RSS、FDIR、流表、Hairpin、统计）
- `drivers/mempool/hns5/`：BMU 内存池驱动
- `app/test-pmd/`、`examples/l3fwd/`、`lib/librte_mempool/`：20.11.10 的 test-pmd / l3fwd / mempool 适配修改已内置
- `config/arm/arm64_hns5_linux_gcc`：aarch64 编译配置
- `hns5_compile.sh`、`hns5_pack.sh`：编译与打包脚本（位于源码树根目录）

> [!NOTE]
> 20.11.10 源码树**不含** `drivers/crypto/hns5/`（crypto PMD 仅在 22.11.11 树提供），
> 因此不涉及 `test-crypto-perf` 与 `sm4_sm3_verify.vec` 验证流程。

### 2. 方式 B：DPDK 20.11.10 + Patch（已过期）

> [!WARNING]
> **⚠️ 已过期，不再维护**：该 Patch 为早期基线快照，后续 hns5 修复均只合入 `dpdk-stable-20.11.10/` 源码树。
> 请优先使用方式 A（20.11.10 源码树）或方式 C（22.11.11 源码树）；本节仅保留作为历史参考。

从官方下载 DPDK 20.11.10 源码，再应用本仓库的 patch。

#### 2.1 下载 DPDK 源码

```bash
wget https://fast.dpdk.org/rel/dpdk-20.11.10.tar.xz
```

#### 2.2 解压源码

```bash
tar -xf dpdk-20.11.10.tar.xz
```

解压后得到目录 `dpdk-stable-20.11.10`（官方 stable 发布包顶层目录带 `stable` 前缀），进入该目录：

```bash
cd dpdk-stable-20.11.10
```

#### 2.3 应用 Patch

patch 文件位于**本仓库** `DPDK_20.11_patch/hns5_20_11.patch`（即本 README 同级目录下的 `DPDK_20.11_patch/` 子目录，非 DPDK 官方发布内容）。由 `diff -ruN` 生成（非 git format-patch 格式），将其复制到源码根目录，在 `dpdk-stable-20.11.10` 目录内执行：

```bash
patch -p1 < hns5_20_11.patch
```

> [!NOTE]
> **注意**：如遇空白差异导致失败，可加 `--ignore-whitespace -l` 重试；仍失败则手动处理生成的 `.rej` 文件。
>
> Patch 为基线快照；如需最新 hns5 修复（如 BMU 进程锁、mempool 校验等），建议直接使用方式 A 的源码树。

### 3. 方式 C：DPDK 22.11.11 源码树（dpdk-stable-22.11.11）

本仓库同时维护 DPDK 22.11.11 的完整源码树，位于 `dpdk-stable-22.11.11/`，
与 `DPDK_20.11_patch/` 同级。该树在 22.11.11 发布版基础上包含 hns5 的完整支持：

- `drivers/net/hns5/`：hns5 POE 网卡驱动（收发、RSS、FDIR、流表、统计）
- `drivers/mempool/hns5/`：BMU 内存池驱动
- `drivers/crypto/hns5/`：hns5 SEC 加解密 PMD（POE 模式，SM4-CBC/SM3-HMAC 验收）
- `doc/guides/nics/hns5.rst`、`doc/guides/cryptodevs/hns5.rst`：用户指南（树内版本较早，vdev/运行参数以本 README 为准）
- `buildtools/`：编译脚本
- `usertools/hns5_clean.sh`：大页与池残留清理脚本

### 4. 三种方式对比

| 对比项 | 方式 A：20.11.10 源码树 | 方式 B：20.11.10 + Patch（已过期） | 方式 C：22.11.11 源码树 |
|---|---|---|---|
| 源码位置 | `dpdk-stable-20.11.10/` | 自行下载官方 20.11.10 | `dpdk-stable-22.11.11/` |
| 是否需要打 patch | 否（已内置） | 是 | 否（已内置） |
| 驱动范围 | net + mempool | net + mempool | net + mempool + crypto |
| 编译脚本 | `./hns5_compile.sh` | `./hns5_compile.sh`（patch 带入） | `./buildtools/hns5_compile.sh` |
| 打包脚本 | `./hns5_pack.sh` | `./hns5_pack.sh`（patch 带入） | 无 |
| 清理脚本 | 无 | 无 | `usertools/hns5_clean.sh` |
| 源码状态 | 含后续修复，持续维护 | 基线快照，**已过期不再维护** | 含 crypto 及最新修复，持续维护 |

---

## 三、编译

### 1. 编译环境要求

| 项 | 要求 | 说明 |
|---|---|---|
| 架构 | aarch64；x86_64（仅 22.11.11 支持交叉编译） | 22.11.11 交叉编译需 `aarch64-linux-gnu-gcc` 及 sysroot（`/usr/aarch64-linux-gnu`） |
| 工具 | `cc`/`gcc`、`meson`、`ninja`、`pkg-config`、`nm`、`unzip`、`python3`（22.11.11） | 脚本启动时检查工具链，`unzip` 在解压 SDK zip 时按需检查；`python3` 由 meson 使用 |
| 依赖库 | libnuma 开发头文件 | 本机需 `/usr/include/numa.h`；交叉需 `/usr/aarch64-linux-gnu/include/numa.h` |
| BSP SDK | `S920L18_SDK_004.zip` | 厂商专有代码，**不入库**，需自行获取 |

openEuler/CentOS 系依赖包安装：

```bash
dnf install -y gcc meson ninja-build pkgconf-pkg-config numactl-devel unzip
```

### 2. 获取与放置 BSP SDK

从[华为支持网站](https://support.huawei.com/enterprise/zh/edge-computing-and-server/s920l18-pid-267076760/software/267397720?idAbsPath=fixnode01|23710424|251364417|261608284|262279635|267076760)下载 `S920L18_SDK_004.zip`，放到**源码目录的上层**（与 `dpdk-stable-20.11.10` / `dpdk-stable-22.11.11` 同级）：

```text
.
├── S920L18_SDK_004.zip
└── dpdk-stable-20.11.10/    ← 源码目录（已打 patch 或源码树）
```

SDK 提供驱动所依赖的 uDriver（hidrv/ndrv）API 头文件。

S920L18_SDK_004.zip 不在默认位置时，可通过以下三种传参方式指定（任选其一）。

**方式 A / B（20.11.10，脚本位于源码根目录）**：

```bash
./hns5_compile.sh /path/to/S920L18_SDK_004.zip
SDK_ZIP=/path/to/S920L18_SDK_004.zip ./hns5_compile.sh
SDK_DIR=/path/to/extracted_sdk ./hns5_compile.sh
```

**方式 C（22.11.11，脚本位于 `buildtools/`）**：

```bash
./buildtools/hns5_compile.sh /path/to/S920L18_SDK_004.zip
SDK_ZIP=/path/to/S920L18_SDK_004.zip ./buildtools/hns5_compile.sh
SDK_DIR=/path/to/extracted_sdk ./buildtools/hns5_compile.sh
```

可选环境变量：`CHIP`（20.11.10 脚本有内置默认值，可通过环境变量覆盖；22.11.11 不传则自动探测 SDK 内唯一 SoC 目录）、`BD_VERSION`（默认 `v400`）。

### 3. 执行编译

**方式 A / B（20.11.10，源码树或已打 patch 的源码）**：默认 release 构建，输出到 `build/`；`hns5_pack.sh` 为可选打包步骤：

```bash
cd dpdk-stable-20.11.10
./hns5_compile.sh
./hns5_pack.sh
```

**方式 C（22.11.11）**：默认 release 构建，输出到 `build/`：

```bash
cd dpdk-stable-22.11.11
./buildtools/hns5_compile.sh
```

> [!NOTE]
> - 上述命令执行 release 构建，产物在 `build/`。
> - 如需 `debugoptimized` 构建，可执行 `./buildtools/hns5_compile.sh --debug`，产物在 `build-debug/`，与 release 构建并列且可并存（按需二选一或都执行）。


打包产物（`build.tgz`、`dpdk-testpmd`、`dpdk-symmetric_mp`）及 `test-crypto-perf` 等产物位置见 [3.5 编译产物与打包](#5-编译产物与打包)。

脚本通用流程：

1. **检查工具链**：校验 aarch64 架构（20.11.10）及 gcc/meson/ninja/pkg-config/numactl-devel
2. **解压 SDK 头文件**：提取 uDriver 的 hidrv/native 头文件到 `drivers/net/hns5/dependency/{hidrv,native}`
3. **生成桩库**：自动生成只含空实现的 `libhidrv_api.so` 供链接期使用（真实库在模组上运行时加载）
4. **meson/ninja 构建**：先单独编出 hns5 目标文件，按实际被引用的符号重建精确桩库，再完成全量构建

各基线编译行为：

| 项 | 20.11.10（方式 A/B） | 22.11.11（方式 C） |
|---|---|---|
| meson 构建类型 | `release` + 动态库 | 默认 `release`，可用 `--debug` 切 `debugoptimized` |
| 链接方式 | 脚本显式传 `-Ddefault_library=shared`，核心库与 hns5 驱动均为动态库 | 使用 meson 默认 `default_library=static`，应用（testpmd/test-crypto-perf/l2fwd-crypto）静态链接核心库与 hns5 驱动 |
| 启用驱动 | 启用 `net/hns5`、`mempool/hns5` | 启用 `net/hns5`、`mempool/hns5`、`crypto/hns5` |
| 应用(app) | 全部构建（含 `test-pmd`） | 仅 `test-pmd`、`test-crypto-perf` |
| 示例(examples) | `l3fwd`、`symmetric_mp` | `l2fwd-crypto` |
| 其他 | `tests=true`、`enable_kmods=false` | `-DHNS5_BUILD_ID` 编入 git 短哈希与构建时间（当前由 crypto PMD probe 日志打印 `build=...`） |

### 4. 编译选项（22.11.11）

22.11.11 脚本支持以下选项（`--help` 列出全部）：

| 选项 | 作用 |
|---|---|
| `--debug` / `-d` | `debugoptimized` 构建，输出到 `build-debug/`；默认 release 到 `build/`，两者可并存 |
| `--frame-pointers` | 保留帧指针（`-fno-omit-frame-pointer`），使 `perf record -g fp` 能逐级回溯调用栈；不开时每个样本只有一层栈。火焰图定位每 op 固定开销时必开 |
| `--chip=NAME` | 取 SDK 内哪个 SoC 的头文件目录（`nativedrv/soc/<NAME>`）；不传则自动探测，SDK 内只有一个该目录时直接采用 |
| `--bd-version=VER` | 取哪套 BD 描述符头（`module_type_api/bd_<VER>`），默认 `v400` |

环境变量 `SDK_ZIP` / `SDK_DIR` / `CHIP` / `BD_VERSION` / `HNS5_FRAME_POINTERS=1`
仍然有效（等价于对应选项），便于在 CI 里注入。

> [!NOTE]
> `meson setup` 之后脚本会核对 `build/build.ninja` 里这些 flag 是否真的落地，
> 没落地就直接报错退出 —— 早期版本因为重复传两次 `-Dc_args` 而把帧指针静默丢掉，
> 却照样打印"已开启"，这类问题现在会被自检拦住。

### 5. 编译产物与打包

产物位置：

| 产物 | 20.11.10（方式 A/B） | 22.11.11（方式 C） |
|---|---|---|
| testpmd | `build/app/dpdk-testpmd` | `build/app/dpdk-testpmd` |
| crypto 压测/校验 | - | `build/app/dpdk-test-crypto-perf` |
| Example apps | `build/examples/dpdk-l3fwd`、`build/examples/dpdk-symmetric_mp` | `build/examples/dpdk-l2fwd-crypto` |
| hns5 驱动库 | `build/drivers/`（`librte_net_hns5` / `librte_mempool_hns5`） | `build/drivers/`（`librte_net_hns5` / `librte_mempool_hns5` / `librte_crypto_hns5`，各含 `.so` 与 `.a`） |
| 核心库 | `build/lib/` | `build/lib/` |

> [!NOTE]
> **链接方式差异（影响运行方式）**：
> - **20.11.10**：动态库构建，运行时需加载 `build/lib` 下的核心库与 `build/drivers` 下的驱动 `.so`，因此需要设置 `LD_LIBRARY_PATH`，并用 `-d build/drivers` 指定 PMD 目录。
> - **22.11.11**：静态链接构建，`dpdk-testpmd` / `dpdk-test-crypto-perf` / `dpdk-l2fwd-crypto` 可执行文件已内置 DPDK 核心库与 hns5 驱动（`net`/`mempool`/`crypto`），运行时**不需要** `-d build/drivers`，也**不需要**为 DPDK 库设置 `LD_LIBRARY_PATH`（`build/drivers` 中仍会产出 `.so`/`.a`，但应用不依赖其运行）。

**20.11.10 打包**：编译成功后，在源码根目录执行：

```bash
./hns5_pack.sh
```

在当前目录生成：

| 文件 | 内容 |
|------|------|
| `build.tgz` | `build/drivers/*so*` + `build/lib/*so*`（DPDK 核心库 + hns5 驱动库） |
| `dpdk-testpmd` | test-pmd 可执行文件 |
| `dpdk-symmetric_mp` | symmetric_mp 示例可执行文件 |

22.11.11 未提供打包脚本，无需打包，直接拷贝 `build/app` 与 `build/examples` 下的可执行文件即可。

---

## 四、部署与运行

编译产物与模组运行环境是分离的，模组运行依赖：

- BSP 提供的真实 `/lib64/libhidrv_api.so`
- 22.11.11 crypto 另需 SEC/BMU/POE 的 `/dev` 设备节点
- 32 MiB 大页挂载（net 示例使用 `/mnt/huge`；crypto 池默认在 `/mnt/huge32m/hns5-engine.pool`，示例中使用 `--huge-dir /dev/hugepages-32M`，按实际挂载路径传入 `--huge-dir`）

### 1. 部署到模组环境

将编译产物传输到模组（aarch64 目标板），例如通过 scp，然后在模组上准备运行环境。以下编译机命令在对应源码树根目录执行（方式 A/B 为 `dpdk-stable-20.11.10/`，方式 C 为 `dpdk-stable-22.11.11/`），模组命令在 `/root/hns5` 目录执行。

**20.11.10（动态库）**

在编译机上拷贝打包产物：

```bash
scp build.tgz dpdk-testpmd dpdk-symmetric_mp root@<模组IP>:/root/hns5/
```

在模组上解压 `build.tgz`（得到 `build/drivers/*.so` 和 `build/lib/*.so`）并设置 `LD_LIBRARY_PATH`：

```bash
mkdir -p /root/hns5 && cd /root/hns5
tar -xzvf build.tgz
chmod +x dpdk-testpmd
export LD_LIBRARY_PATH=/root/hns5/build/lib:/root/hns5/build/drivers:$LD_LIBRARY_PATH
```

**22.11.11（静态链接）**

在编译机上只拷贝可执行文件即可：

```bash
scp build/app/dpdk-testpmd build/app/dpdk-test-crypto-perf root@<模组IP>:/root/hns5/
```

在模组上无需解压库，也无需设置 `LD_LIBRARY_PATH`：

```bash
chmod +x dpdk-testpmd dpdk-test-crypto-perf
```

可以通过 U 盘、TFTP 等方式传输文件到模组环境。

> [!NOTE]
> **须知**：
> - **找不到 rte 库（librte_*.so）时（仅 20.11.10 动态库构建）**：必须将 `build/lib` 和 `build/drivers` 加入 `LD_LIBRARY_PATH`，程序启动时会从中加载 DPDK 核心库和 hns5 驱动库。典型报错：`error while loading shared libraries: librte_eal.so.21.0: cannot open shared object file`。22.11.11 为静态链接，不会报此类错误。
> - 编译产物中的 `libhidrv_api.so` 是**桩库**（空实现），仅用于链接；运行时驱动 RUNPATH 会回退加载模组 BSP 提供的真实 `/lib64/libhidrv_api.so`，请确认模组 BSP 已正确安装（20.11.10/22.11.11 均依赖该运行期库）。
> - 建议将 `export LD_LIBRARY_PATH=...` 写入 `/etc/profile` 或启动脚本（仅 20.11.10 需要），避免每次手动设置：
>   ```bash
>   echo 'export LD_LIBRARY_PATH=/root/hns5/build/lib:/root/hns5/build/drivers:$LD_LIBRARY_PATH' >> /etc/profile
>   source /etc/profile
>   ```
> - 可用以下命令验证依赖是否齐全（主要确认 `libhidrv_api.so`、`libnuma.so.1` 等运行期库），无输出即正常：
>   ```bash
>   ldd dpdk-testpmd | grep "not found"
>   ```

**模组运行期依赖**：

| 依赖库 | 必需性 | 缺失时典型报错 |
|---|---|---|
| `libnuma.so.1` | 必须（DPDK EAL 依赖 numactl 用户态库） | `error while loading shared libraries: libnuma.so.1: cannot open shared object file` |
| `libsecurec.so` | 视模组 BSP 而定 | `error while loading shared libraries: libsecurec.so: cannot open shared object file` |

若存在其他依赖库在模组上缺失，可直接从**编译环境**（aarch64 编译机）拷贝这两个库到模组 `/lib64/`（在编译机上执行）：

```bash
scp /usr/lib64/libnuma.so.1 root@<模组IP>:/lib64/
scp <libsecurec.so所在路径>/libsecurec.so root@<模组IP>:/lib64/
```

> [!NOTE]
> **建议：关注 glibc 版本**。编译环境的 glibc 版本需**低于或等于**目标模组环境的 glibc 版本，否则产物在模组上运行时会因符号版本缺失而报错：
> ```output
> /lib64/libc.so.6: version `GLIBC_2.xx' not found
> ```
> 查看与验证方法：
>
> - 编译机：执行 `ldd --version` 查看编译环境 glibc 版本
> - 模组：执行 `ldd --version` 查看模组 glibc 版本（需 >= 编译机版本），并执行 `objdump -T dpdk-testpmd | grep GLIBC_ | sort -u` 查看产物实际依赖的 GLIBC 符号版本
>
> 若编译机 glibc 高于模组，请在与模组同版本或更低版本的系统环境中编译。

### 2. 配置大页内存

hns5 驱动依赖大页内存，需在模组上配置 **32M 大页**并挂载（以 256 个大页、共 8G 为例，按实际内存调整）：

1. 确认模组支持的 32M 大页（应看到 `hugepages-32768kB` 目录）：

   ```bash
   ls /sys/kernel/mm/hugepages/
   ```

2. 配置大页数量（运行时生效，重启失效）：

   ```bash
   echo 256 > /sys/kernel/mm/hugepages/hugepages-32768kB/nr_hugepages
   ```

3. 挂载大页文件系统（指定 `pagesize=32M`）：

   ```bash
   mkdir -p /mnt/huge
   mount -t hugetlbfs -o pagesize=32M nodev /mnt/huge
   ```

4. 验证：读取 sysfs 计数（`nr_hugepages` 为配置总量，`free_hugepages` 为当前剩余），并确认 `/mnt/huge` 为空目录（运行时会动态创建文件）：

   ```bash
   cat /sys/kernel/mm/hugepages/hugepages-32768kB/nr_hugepages
   cat /sys/kernel/mm/hugepages/hugepages-32768kB/free_hugepages
   ls /mnt/huge
   ```

如需重启后保留配置，将大页数量写入内核启动参数（如 GRUB：`hugepagesz=32M hugepages=256`），并将挂载项加入 `/etc/fstab`：

```text
nodev  /mnt/huge  hugetlbfs  pagesize=32M  0  0
```

> [!NOTE]
> 22.11.11 的 crypto 池文件默认位于 `/mnt/huge32m/hns5-engine.pool`（可用 `HNS5_ENGINE_POOL_FILE` 覆盖），
> `l2fwd-crypto` 示例中的 `--huge-dir` 使用 `/dev/hugepages-32M`；net 与 crypto 的大页目录按实际挂载路径传入即可
> （使用 `test-crypto-perf` 时如系统默认大页目录不是 32M，也需显式加 `--huge-dir`）。

### 3. vdev 参数说明

hns5 驱动注册为 **vdev 虚拟设备驱动**（`RTE_PMD_REGISTER_VDEV(net_hns5, ...)`），不通过 PCI 扫描发现网卡，必须在 EAL 参数中通过 `--vdev` 显式创建端口。

| 参数 | 必填 | 取值范围 | 默认值 | 说明 |
|------|:----:|---------|--------|------|
| `port` | 是 | 0~31 | 无 | CPU 侧端口 ID（cport），用于 POE 转发绑定 |
| `share_group` | 是 | 0~23（1 除外；22.11.11 树还禁用 12） | 无 | RX 共享组 ID，需外部人工分配以避免多端口冲突。group 1 被控制网口占用，group 12 在 22.11.11 树中被 crypto/hns5 的 SEC completion 占用；实际还需落在 BSP 报告的 CPU 可达范围内且不与加速器（ACC）区间重叠（本文示例统一使用 2、3） |
| `mode` | 是 | 见 [4.4 节](#4-支持的端口模式) | 无 | MAC 端口模式（物理接口协议类型） |
| `macport` | 否 | 0~31 | `port` 值 | MAC 侧端口 ID（mport） |
| `rxq_mode` | 否 | `0`（queue）或 `1`（group） | `0` | RX 队列模式：`0` 按队列配置 POE input（支持队列级 start/stop）；`1` 按组配置 POE input（不支持队列级 start/stop） |
| `fw_tnl` | 否 | 0 或 1 | 1 | 硬件隧道分发表开关，`fw_tnl=0` 关闭 |
| `base_tnl` | 否 | 0~248 | `port * 8` | 隧道分发表基址（每 cport 占 8 项） |

> [!NOTE]
> **注意**：`port` 和 `macport` 均必须小于 32（驱动内部用于 `1U << id` 位图索引）。TX 队列数固定为 8（与 TM 每端口队列数一致），不支持通过 devarg 调整。

### 4. 支持的端口模式

`mode` 参数取值：

```text
100BASE_FX | 1000BASE_X | SGMII | QSGMII | 2G5BASE_X | 10GBASE_R |
FLEXMII_5G2P | FLEXMII_10G2P | FLEXMII_20G2P | FLEXMII_10G4P | FLEXMII_20G4P |
5GBASE_R | 5GBASE_KR | XAUI | 25GBASE_R | 40GBASE_R | 50GBASE_R | 100GBASE_R
```

### 5. 运行 test-pmd

环境就绪后即可运行 test-pmd（以下命令在模组 `/root/hns5` 目录执行），启动时需通过 `--huge-dir` 指定大页目录：

**20.11.10（动态库，需 `-d` 指定驱动目录）**：

```bash
./dpdk-testpmd -l 0-3 \
    --huge-dir /mnt/huge \
    -d build/drivers \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=2 --forward-mode=io
```

**22.11.11（静态链接，不需要 `-d`）**：

```bash
./dpdk-testpmd -l 0-3 \
    --huge-dir /mnt/huge \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=2 --forward-mode=io
```

> [!NOTE]
> 若在源码树中直接运行，可将 `./dpdk-testpmd` 换为 `./build/app/dpdk-testpmd`。

参数说明：

- `--huge-dir /mnt/huge`：指定大页目录（见 [4.2 节](#2-配置大页内存)，需先配置并挂载 32M 大页）
- `-d build/drivers`：**仅 20.11.10 动态库构建需要**，指定 PMD 驱动库目录，EAL 从中加载 `librte_net_hns5.so`、`librte_mempool_hns5.so` 等驱动（缺失时的报错见 [4.8 节](#8-常见启动失败排查)）；22.11.11 静态链接无需该参数
- `--vdev "net_hns5,..."`：创建 hns5 端口，必填 `port`/`share_group`/`mode` 三项
- `--rxq=4 --txq=4`：收发队列数（最大 8，收队列受 `HNS5_POE_CPU_GRP_QUE_NUM` 限制，发队列受 TM 每端口队列数限制）
- `--forward-mode=io`：IO 转发模式（同口收发）

> [!NOTE]
> **为什么 20.11.10 必须加 `-d build/drivers`，22.11.11 不用**：
> - **20.11.10** 使用 `-Ddefault_library=shared`，hns5 网卡驱动与内存池驱动是独立动态库（`librte_net_hns5.so`、`librte_mempool_hns5.so`）。EAL 默认只从安装路径（如 `/usr/lib64/dpdk/`）加载 PMD 库，需用 `-d build/drivers` 让 EAL 从该目录加载并注册 `net_hns5` vdev 类型和 `hns5_bmu` 内存池 ops。缺少该参数时启动报错：
>   ```output
>   EAL: failed to parse device "net_hns5_0"
>   EAL: no driver found for device net_hns5_0
>   Cannot get mempool ops
>   ```
>   （最后一条表示内存池 ops 同样无法注册。）
>   注意：`build/drivers` 为相对路径，需在解压出 `build/` 的目录（如 `/root/hns5`）下执行；否则请改用绝对路径 `-d /root/hns5/build/drivers`。
> - **22.11.11** 使用 meson 默认 `default_library=static`，hns5 驱动已静态链接进 `dpdk-testpmd` / `dpdk-test-crypto-perf`，直接运行即可，不需要 `-d`。

进入交互模式后常用命令：

| 命令 | 说明 |
|---|---|
| `show port info 0` | 查看端口信息（offload 能力、队列数、速率） |
| `show port 0 rss-hash` | 查看 RSS hash 配置 |
| `set promisc all on` | 开启混杂模式 |
| `set fwd io` | 设置转发模式 |
| `start` | 开始转发 |
| `show port stats 0` | 查看收发统计 |
| `stop` | 停止转发 |
| `quit` | 退出 |

### 6. 多端口运行

每个物理端口需要单独的 `--vdev`，`port` 和 `share_group` 不能重复（下例为 20.11.10 动态库构建；22.11.11 静态构建去掉 `-d build/drivers` 即可）：

```bash
./dpdk-testpmd -l 0-7 \
    --huge-dir /mnt/huge \
    -d build/drivers \
    --vdev "net_hns5_0,port=0,share_group=2,mode=10GBASE_R" \
    --vdev "net_hns5_1,port=1,share_group=3,mode=10GBASE_R" \
    -- -i --rxq=4 --txq=4 --nb-cores=4
```

### 7. 运行注意事项

1. **内存池已固定为 hns5_bmu**：
   - **20.11.10**：testpmd 默认内存池分支（`MP_ALLOC_NATIVE`）改为 `rte_pktmbuf_pool_create_by_ops(..., "hns5_bmu")`，内存池名固定为 `bmu_pool6`（secondary 进程按同名查找）。
   - **22.11.11**：`MP_ALLOC_NATIVE` 同样固定使用 `hns5_bmu`，但池名按 socket 正常生成（非 `bmu_pool6`）。
   - 两者均**无需**（也不支持）再指定 `--mp-alloc` 的其他模式（ANON/XMEM/XBUF 等创建的池不是 BMU 池，hns5 无法使用）。
2. **RSS RETA 查询/设置**：RETA 表为 1024 项。**20.11.10** 的 test-pmd 已适配，按 DPDK 20.11.10 语法使用：
   ```bash
   testpmd> show port 0 rss reta 64 (0xffffffffffffffff)
   testpmd> port config 0 rss reta (0,1)(1,2)(2,3)
   ```
   前者查询 RETA 表项（64 位十六进制掩码），后者设置 RETA 表项（索引,队列）。
   **22.11.11** 的 test-pmd 仍受 512 上限约束（`dev_info.reta_size > 512` 时会拒绝并提示 `Currently do not support more than 512 entries`），如需操作全部 1024 项需改 test-pmd 或直接使用 `rte_eth_dev_rss_reta_update/query` API。
3. **MTU 设置**：
   ```bash
   testpmd> port config mtu 0 9000
   ```
   支持范围：最小 42，最大 9578（对应最大帧长 9600）；超上限会告警并取最大值。
4. **启动/打流时的历史包残留报错**：启动或开始打流时可能出现部分地址相关报错，属**历史包残留**所致，不影响正常转发，可直接忽略；必要时 `stop` 后重新 `start` 即可。

### 8. 常见启动失败排查

| 现象（日志关键字） | 原因 | 处理 |
|---|---|---|
| `no args:mode` | vdev 缺少 `mode` 参数 | 检查 `--vdev` 参数完整性 |
| `invalid mode:xxx` | `mode` 拼写不在 [4.4 节](#4-支持的端口模式) 列表内 | 核对取值 |
| `invalid cport_id/mport_id, must be < 32` | 端口号超界 | 使用 0~31 |
| `unsupport port speed:0x%x for port mode:%u` | 速率与模式不匹配 | 核对模式支持的速率 |
| `failed to hns5_tm_platform_dev_probe` | TM 平台设备初始化失败 | 检查 BSP/内核驱动加载状态 |
| `failed to hidrv_ppe_vf_open_pool` | PPE 内存池打开失败 | 检查 BMU 依赖与固件状态 |
| `share_group must be specified` / `invalid share_group` / `share_group:%u is forbidden` / `share_group:%u out of the CPU-accessible range` | `share_group` 缺失或非法（1、22.11.11 中的 12、>=24，或超出 BSP 报告的 CPU 可达区间） | 必填且需人工分配；使用 0~23 中除 1/12 外、且落在 BSP CPU 区间的空闲组 |
| `invalid rxq_mode:%u, expect 0(queue) or 1(group)` | `rxq_mode` 取值非法 | 仅使用 `0` 或 `1` |
| `invalid base_tnl:%u, must be 0..248` | `base_tnl` 超界 | 使用 0~248（每 cport 占 8 项） |
| `failed to acquire BMU owner lock` | 同一服务器已有其他 primary 进程持有 BMU 主锁，或 `/run/hns5-bmu` 权限/属主不正确 | 停止占用进程；确认 `/run/hns5-bmu` 为 0700、属主为运行用户（见[使用约束](#使用约束) #12） |
| `failed to parse device` / `no driver found for device net_hns5_0` / `Cannot get mempool ops` | **仅 20.11.10 动态库构建**：启动命令缺少 `-d build/drivers`，EAL 未加载 hns5 驱动库（22.11.11 静态链接不会出现） | 补加 `-d build/drivers`（见 [4.5 节](#5-运行-test-pmd) 说明） |

---

## 五、清理与验证（22.11.11）

以下内容仅针对 22.11.11 源码树（方式 C）。

### 1. 清理脚本

大页与池残留清理脚本在 `usertools/`，默认 `/mnt/huge32m/hns5-engine.pool`、`/dev/hugepages-32M`（可用 `HNS5_ENGINE_POOL_FILE`、`HNS5_HUGE_DIR` 覆盖）。在源码树根目录（`dpdk-stable-22.11.11/`）执行：

```bash
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --status
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --clean
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --hugepages
./dpdk-stable-22.11.11/usertools/hns5_clean.sh --full
```

| 参数 | 说明 |
|---|---|
| `--status` | 只读查看：锁文件、pool 文件、DPDK runtime、`rtemap_*` 与大页计数 |
| `--clean` | 删除 pool 文件（保留锁文件）并复查 |
| `--hugepages` | 执行 `--clean`，并删除 `/dev/hugepages-32M/rtemap_*` |
| `--full` | 执行 `--hugepages`，并清理 `/var/run/dpdk/rte` |

> [!NOTE]
> 清理会先检查 owner lock（`/run/hns5-bmu/bmu0.owner`）是否被存活进程持有，持有时拒绝清理；锁文件本身不会被删除或改写。

### 2. crypto 验证

正确性验证材料放在仓库根 `test/`：`hns5_crypto_verify_guide.md` 为验证指南（用例、判据与
排查），`sm4_sm3_verify.vec` 为单文件多段测试向量（`--test-name` 选择）：

| 测试段 | `--buffer-sz` | 说明 |
|---|---|---|
| `sm4_sm3_chain_64` | 64 | 含 GM/T 0002-2012 国标 SM4-CBC 向量，4 个分组链式加密 + HMAC-SM3 |
| `sm4_sm3_multiseg_2048` | 2048 | 多段（配 `--segment-sz 1024`） |
| `sm4_sm3_multiseg_15424` | 15424 | 多段，拷贝路径最大单 op 载荷 |
| `sm4_sm3_64000` | 64000 | 单段大包 |

`sm4_sm3_chain_64` 的 verify 命令（在 `dpdk-stable-22.11.11/` 目录下执行，需 `cipher-then-auth`，
`--buffer-sz` 必须与向量长度一致，`total-ops/burst-sz` 用 1000/32 以覆盖 completion 归属）：

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev crypto_hns5 -- \
    --devtype crypto_hns5 \
    --ptest verify --optype cipher-then-auth \
    --cipher-algo sm4-cbc --cipher-op encrypt \
    --cipher-key-sz 16 --cipher-iv-sz 16 \
    --auth-algo sm3-hmac --auth-op generate \
    --auth-key-sz 16 --digest-sz 32 \
    --buffer-sz 64 --total-ops 1000 --burst-sz 32 \
    --test-name sm4_sm3_chain_64 --test-file ../test/sm4_sm3_verify.vec
```

判据：`Failed Ops = 0`；密文与 digest 应与测试向量文件中的对应值一致。

> [!NOTE]
> 其他用例（SM4-CBC/SM3-HMAC throughput、链式、多段、l2fwd-crypto）见 `test/hns5_crypto_verify_guide.md`。
> `crypto_hns5` 支持 `qps`、`vcpu`、`pool_mb`、`cap`、`stats`、`bsp_log`、`reap*`、`smooth`、`zero_copy_out` 等运行期
> vdev 参数，完整列表与默认值见 `dpdk-stable-22.11.11/doc/guides/cryptodevs/hns5.rst`。
