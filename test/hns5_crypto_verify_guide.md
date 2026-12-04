# hns5 crypto 验证指南

验证 hns5 crypto 驱动的 SM4-CBC 和 SM3-HMAC（含链式模式）正确性。

## 平台约束

> **POE group 分配约束**（平台规格：CPU 侧 group 0~31、每组 8 队列；ACC 侧 group 32~63、每组 4 队列）
>
> - **group 1 禁止使用**（内核 SSH 走它）：`share_group=1` 会在参数解析阶段直接报错并退出探测。
> - **CPU group 24~31 禁止使用**：`share_group` 落在该区间同样报错退出，所以合法的 `share_group` 是 0~23 去掉 1 和 12。
> - **CPU group 12 被 crypto/hns5 占用**（作为 SEC completion group），收包路径不得使用。
> - **ACC group 50~63 禁止使用**：SEC 引擎可用的 ACC 组只有 32~49，且与加速器绑定的虚拟 group 必须从 32 起；`hns5_sec_platform_inspect()` 会校验 BSP 报出的 ACC 窗口必须落在 `[32, 50)`。
> - 与逻辑 CPU 绑定的虚拟 group 编号必须从 0 开始。
> - 探测阶段还会用 BSP 的 `ndrv_poe_pf_get_grp_range()` 交叉校验：`share_group` 必须落在 CPU 可访问区间内，且不能落在加速器（SEC）区间内。通过时日志形如
>   `share_group:3 accepted (cpu range [0, 24), acc range [32, 50))`。

---

## 1. SM4-CBC throughput

验证 SEC 引擎能处理 SM4-CBC 加密，无错误完成。

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev crypto_hns5 -- \
    --devtype crypto_hns5 \
    --ptest throughput --optype cipher-only \
    --cipher-algo sm4-cbc --cipher-op encrypt \
    --cipher-key-sz 16 --cipher-iv-sz 16 \
    --buffer-sz 64,128,256,512,1024,2048,4096,8192 \
    --total-ops 1000 --burst-sz 32
```

**通过标准**：`Dequeued = 1000`, `Failed Enq = 0`, `Failed Deq = 0`

---

## 2. SM3-HMAC 验证

SM3-HMAC 单独验证（auth-only throughput）：

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev crypto_hns5 -- \
    --devtype crypto_hns5 \
    --ptest throughput --optype auth-only \
    --auth-algo sm3-hmac --auth-op generate \
    --auth-key-sz 16 --digest-sz 32 \
    --buffer-sz 64,128,256,512,1024,2048,4096,8192 \
    --total-ops 1000 --burst-sz 32
```

**通过标准**：`Dequeued = 1000`, `Failed Enq = 0`, `Failed Deq = 0`

> SM3-HMAC 的 verify 模式需要测试向量文件（包含正确的 digest 值）。
> 可先跑 throughput 生成 MAC，再用 SM3 参考实现比对。

---

## 3. SM4-CBC + SM3-HMAC 链式 throughput

验证 chain 模式 BD（双 key、双地址、CIPHER_AUTH 序列）正确。

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev 'crypto_hns5' -- \
    --devtype crypto_hns5 \
    --ptest throughput --optype cipher-then-auth \
    --cipher-algo sm4-cbc --cipher-op encrypt \
    --cipher-key-sz 16 --cipher-iv-sz 16 \
    --auth-algo sm3-hmac --auth-op generate \
    --auth-key-sz 16 --digest-sz 32 \
    --buffer-sz 64,128,256,512,1024,2048,4096,8192 \
    --total-ops 100000 --burst-sz 32
```

---

## 4. SM4-CBC + SM3-HMAC 链式 verify（国标比对）

用 GM/T 0002-2012 SM4 标准测试向量验证密文正确性，同时比对 HMAC-SM3 摘要。

### 测试向量

取 `test/sm4_sm3_verify.vec` 的 `[sm4_sm3_chain_64]` 段：载荷 64 字节 = 同一个 16 字节明文重复 4 次。

| 字段 | 值 |
|------|-----|
| cipher_key | `0123456789abcdeffedcba9876543210` |
| cipher_iv | `00000000000000000000000000000000` |
| auth_key | `101112131415161718191a1b1c1d1e1f` |
| plaintext（首块） | `0123456789abcdeffedcba9876543210` |
| **期望密文（首块）** | `681edf34d206965e86b3e94f536e4246` |
| digest | `08ff033c6e74b6008b0e061cae6aba500fde60b482dae959d157c067265a33f3` |

IV 全零时首块 CBC = ECB，密文应等于 SM4 单块标准结果；后 3 个分组按 CBC 链接，完整 64 字节密文见向量文件。

### 命令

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

`--buffer-sz` 必须与 `--test-name` 的后缀一致（向量长度 ≥ buffer-sz），改成 16 就只校验首块、链式后 3 块不覆盖。

用 1000/32 而不是 1/1：verify 会按 burst 收发，32 个 in-flight 才能压出 completion 归属错乱；而 throughput 用例只数数、不比对内容，数据错了也会报 PASS。

### 判读

- **PASS**：密文 = GM/T 0002-2012 国标值且 digest 匹配，密码学正确
- **FAIL（密文不符）**：检查 BD 中 `cipher_alg`(0x3)/`mode`(0x1)/`keylen` 设置
- **FAIL（密文对、digest 不符）**：检查 `auth_key_addr`、`auth_data_in_addr`，以及 `ai_gen` 是否为 0（用硬件内置 IVIN，由 auth_key 自行派生；置 1 会改从 `auth_iv_in_addr` 读完整 IVIN）

---

## 5. 多段验证

不支持零拷贝。

### 5.1 正向：多段聚合

向量固定 15424 字节（`sm4_sm3_multiseg_15424`），只换 `--segment-sz` 就能覆盖不同段数：

| segment-sz | 段数 | 对象大小 |
|---|---|---|
| 1024 | 16 | 24320 |
| 2048 | 8 | 20736 |
| 4096 | 4 | 18944 |
| 8192 | 2 | 18048 |

以 1024 为例：

```bash
./build/app/dpdk-test-crypto-perf -l 0-1 --vdev 'crypto_hns5' -- \
    --devtype crypto_hns5 \
    --ptest verify --optype cipher-then-auth \
    --cipher-algo sm4-cbc --cipher-op encrypt \
    --cipher-key-sz 16 --cipher-iv-sz 16 \
    --auth-algo sm3-hmac --auth-op generate \
    --auth-key-sz 16 --digest-sz 32 \
    --buffer-sz 15424 --segment-sz 1024 \
    --total-ops 1000 --burst-sz 32 \
    --test-name sm4_sm3_multiseg_15424 --test-file ../test/sm4_sm3_verify.vec
```

**通过标准**：`Failed Ops = 0`。只看 `Enqueued = Dequeued` 查不出数据错——聚合拷贝把段序或偏移搞反了，计数照样相等。

两条约束：

- `--segment-sz` 只接受单个值，上表 4 行要跑 4 次。
- `--buffer-sz` 必须等于向量长度。verify 逐个 buffer-sz 迭代，密文比的是前缀（CBC 前缀一致所以能过），但 digest 比的是整段 HMAC——给 4096/8192 会让摘要必然不符。小尺寸另用 `sm4_sm3_multiseg_2048`（`--buffer-sz 2048 --segment-sz 1024`）。

---

## 6. l2fwd-crypto

l2fwd-crypto 做 L2 转发 + 加密：收包 → SM4-CBC 加密 + SM3-HMAC → 转发。

### 运行

```bash
./build/examples/dpdk-l2fwd-crypto -l 0-1 \
    --vdev 'crypto_hns5' \
    --vdev 'net_hns5_0,port=2,mode=10GBASE_R,hw_txq_id=32,share_group=2' \
    --huge-dir /dev/hugepages-32M \
    -- \
    --cdev_type HW \
    --chain CIPHER_HASH \
    --cipher_algo sm4-cbc \
    --cipher_op ENCRYPT \
    --cipher_key 01:23:45:67:89:ab:cd:ef:fe:dc:ba:98:76:54:32:10 \
    --cipher_iv 00:01:02:03:04:05:06:07:08:09:0a:0b:0c:0d:0e:0f \
    --auth_algo sm3-hmac \
    --auth_op GENERATE \
    --auth_key ff:ee:dd:cc:bb:aa:99:88:77:66:55:44:33:22:11:00 \
    --digest_size 32
```

### 验证

用抓包工具（tcpdump / Wireshark）捕获转发出的包：
- 检查 payload 是否为 SM4-CBC 密文
- 检查包尾是否附加了 32 字节 SM3-HMAC MAC

---

## 参数说明

### test-crypto-perf（连字符参数）

| 参数 | SM4-CBC | SM3-HMAC | 说明 |
|------|---------|----------|------|
| `--cipher-algo` | sm4-cbc | — | 国密分组加密 |
| `--cipher-key-sz` | 16 | — | SM4 固定 128 位 |
| `--cipher-iv-sz` | 16 | — | CBC IV = 分组大小 |
| `--auth-algo` | — | sm3-hmac | 国密 HMAC |
| `--auth-key-sz` | — | 16 | HMAC 密钥 |
| `--digest-sz` | — | 32 | SM3 摘要 256 位 |
| `--optype` | cipher-only | auth-only | cipher-then-auth = 链式 |
| `--ptest` | throughput/verify | throughput/verify | verify 需测试向量 |
| `--buffer-sz` | 16 的倍数 | 不限 | 单 op 载荷长度；拷贝路径 ≤15424，零拷贝单段 ≤65535（PPE data_length 是 16 位） |
| `--segment-sz` | 可选 | 可选 | 给了就是多段 mbuf → 强制走拷贝路径（见第 5 节）；实际段长会再加 320 headroom |

### l2fwd-crypto（下划线参数，注意区别）

| 参数 | 值 | 说明 |
|------|-----|------|
| `--cdev_type` | HW | 硬件加速器 |
| `--chain` | CIPHER_HASH | 先加密后认证（= cipher-then-auth） |
| `--cipher_algo` | sm4-cbc | 国密分组加密 |
| `--cipher_op` | ENCRYPT/DECRYPT | 加密/解密 |
| `--cipher_key` | 01:23:... | 冒号分隔十六进制 |
| `--cipher_iv` | 00:01:... | 冒号分隔十六进制 |
| `--auth_algo` | sm3-hmac | 国密 HMAC |
| `--auth_op` | GENERATE/VERIFY | 生成/验证 |
| `--auth_key` | ff:ee:... | 冒号分隔十六进制 |
| `--digest_size` | 32 | SM3 摘要 256 位 |
