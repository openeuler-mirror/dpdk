# Release Notes
## hns5-26.3.0-1230.r1
### 更新说明

* 新增 crypto 加解密驱动（crypto_hns5），支持 SM4-CBC 加解密与 SM3-HMAC 认证。
  - 支持 DPDK l2fwd-crypto 应用场景，多端口可共享一个 crypto 设备，按端口分配独立 queue pair。
  - 支持结果零拷贝直写 mbuf、多队列对（qps=1~16）等 devargs 参数配置。
  - 约束：
    - 本版本验收算法为 SM4-CBC + SM3-HMAC，其余算法未验证。
    - 单条报文需在一个 SEC 段内，最大负载 15424 字节，暂不支持分段处理。
    - 运行依赖模组 BSP（libhidrv_api、SEC/BMU/POE 设备节点及 32MiB 大页）。
    - crypto 驱动当前仅提供 DPDK 22.11.11 源码树版本。

* 新增网卡驱动功能增强。
  - 控制面：支持 link 状态变更事件上送、RX/TX 单队列启停、主从进程（多进程）及 hairpin。
  - 新增 xstats 丢包统计，补齐 PPE（PPP/LSW/SSU/RPU）、TM、POE 丢包计数。
  - 支持 MTU 配置、混杂/全多播配置、多队列 RSS 及 hash key 配置、CRC offload、VLAN offload（剥离/插入）、L3/L4 csum 卸载（IPv4/IPv6 + UDP/TCP）、报文类型解析及队列级/端口级收发包统计。
  - 驱动同步至 DPDK 20.11 与 22.11.11 两套源码树。
  - 约束：
    - hairpin 仅支持本端口转发（mode 0）。
    - 混杂模式下 VLAN strip 不生效。
    - 必须使用 hns5_bmu 内存池；TX 队列数固定为 8。
    - 仅支持单播 MAC 设置；ptype 仅解析 IPv4/IPv6/TCP/UDP。
    - 多进程场景下 secondary 进程仅负责数据面转发，配置类接口由 primary 下发。

### 已解决问题
无

### 遗留问题
无