# Experimental IGRP for FRRouting

本目录是 Cisco IGRP（Interior Gateway Routing Protocol）的实验性重现：
`igrpd` 以原始 IPv4 协议号 **9** 广播发送 update/request，通过 ZAPI 把
学到的路由交给 zebra（路由类型 `igrp`、显示码 **`J`**、管理距离
**141**），由 zebra 解析下一跳并写入内核；`igrpd` 不直接改内核路由表。

IGRP 没有 IETF RFC。线格式与行为以 Charles Hedrick 的
*An Introduction to IGRP*（Rutgers，1991 年版，Cisco 官方转载：
<https://www.cisco.com/c/en/us/support/docs/ip/interior-gateway-routing-protocol-igrp/26825-5.html>）为主，
并与现有解码器（Wireshark/tcpdump 的 IGRP 解析）交叉核对。
实现范围、简化与未实现项的账本见 [docs/FIDELITY.md](../../docs/FIDELITY.md)
的 IGRP 一节；本文只讲使用者需要知道的配置与观察方法。

两个与 Cisco 原生实现不同的编号，先说清：

- **管理距离 141**（Cisco 原生 IGRP 是 100）。本项目按协议登记顺序
  递增分配（EGP 140、IGRP 141），避免与 FRR 里其它协议的默认距离打架。
- **显示码 `J`**（Cisco 用 `I`）。FRR 的 `show ip route` 里 `I` 已被
  IS-IS 占用，所以 IGRP 路由显示为 `J>* ... [141/<metric>]`。

## 协议要点（使用者视角）

- **有类距离向量**：不带掩码。路由分三类通告——interior（与发出接口
  同属一个主网络的子网，线上只带后 3 字节，首字节由源地址补）、
  system（其它主网络，带前 3 字节、尾字节补零）、exterior（被标记为
  默认网络的路由）。接收端按有类规则与接收接口掩码重构前缀。
- **无显式邻居配置**：在启用 IGRP 的接口上广播 update（opcode 1），
  启动时可发 request（opcode 2）请求对端立即通告；同 AS 的对端自动
  成为邻居。AS 是进程域编号，**两端必须相同**。
- **复合度量**：默认只用带宽与延迟，
  `metric = 10^7 / 最小带宽(kbps) + 累计延迟(10µs 单位)`；
  线上带宽字段就是缩放后的倒数 `10^7/kbps`（如 1000 表示 10000 kbps），
  延迟字段以 10µs 为单位。`delay = 0xFFFFFF` 表示不可达（毒性通告）。
- **定时器**（秒）：update 90、invalid 270、holddown 280、flush 630。
  路由在 invalid 到期后进入 holddown 并以不可达通告，flush 到期后删除。
- 报文头 12 字节（version/opcode 各 4 位、edition、AS、三类路由计数、
  校验和），每条路由向量 14 字节（3 字节网络、3 字节延迟、3 字节
  带宽、2 字节 MTU、reliability、load、hop count）。
  抓包解析见 [wireshark/](../../wireshark/) 的 `igrp_custom` 解析器。

## 配置

命令位于配置顶层。先设 `local-as`，再用 `igrp network` 按**有类主网络**
启用接口：凡地址落在该主网络内的接口都会参与 IGRP（发送广播、
通告其直连子网/主网络）。例如互联段 `10.99.0.0/24` 与 stub
`10.1.0.0/24` 同属 `10.0.0.0/8`，一条 `igrp network 10.0.0.0` 同时
启用两个接口；前者在对端看来是 interior 子网通告的来源接口，
后者本身作为 interior 路由被通告。

```text
! r1：eth0 10.99.0.1/24，stub0 172.16.0.1/16，stub1 10.1.0.1/24
igrp local-as 100
igrp timers 90 270 280 630
igrp metric weights 1 0 1 0 0
igrp network 10.0.0.0
igrp network 172.16.0.0
igrp interface eth0 bandwidth 10000
igrp interface eth0 delay 100
```

```text
! r2：eth0 10.99.0.2/24，stub0 192.168.1.1/24，stub1 10.2.0.1/24
igrp local-as 100
igrp network 10.0.0.0
igrp network 192.168.1.0
```

命令说明：

| 命令 | 说明 |
| --- | --- |
| `igrp local-as N` | 本进程的 AS（进程域）编号；邻居必须同号才互认 |
| `igrp timers <update> <invalid> <holddown> <flush>` | 四个定时器（秒）；默认 `90 270 280 630`。实验可等比缩小，如 `2 6 7 14` |
| `igrp metric weights K1 K2 K3 K4 K5` | 复合度量权重；默认 `1 0 1 0 0`（只用带宽+延迟）。改权重时全域必须一致 |
| `igrp network A.B.C.D` | 按有类主网络启用接口（如 `10.0.0.0`、`172.16.0.0`、`192.168.1.0`）；`no` 形式撤销，撤销后对端应收到毒性通告或老化撤路 |
| `igrp interface NAME bandwidth KBPS` | 该接口参与度量计算的带宽（kbps）；不设时用接口默认估计 |
| `igrp interface NAME delay TENS` | 该接口延迟，单位 10µs（如 `100` = 1000µs）；不设时用默认估计 |

`igrpd` 在 Linux 上需要 `CAP_NET_RAW`（原始套接字，协议号 9）。
`igrpd`、`zebra`、`libfrr`、`vtysh` 必须来自同一次构建。

## 查看状态

```text
show ip igrp neighbors
show ip igrp neighbors detail
show ip igrp neighbors json
show ip igrp routes
show ip igrp routes json
show ip route igrp
show ip route
show running-config
```

- `show ip igrp neighbors`：已发现的邻居（对端地址、接口、AS、
  最近一次收到 update 的时间等）。IGRP 没有邻居状态机——表里出现对端
  就表示收到了它的广播；长时间无 update 的邻居会被老化掉。
  `detail` 给出更完整的计数/定时信息，`json` 为机器可读形式。
- `show ip igrp routes`：igrpd 自己的路由表，包括学到的前缀、
  下一跳、出口接口、复合度量及其分量、跳数，以及处于
  holddown/不可达状态的条目。`json` 同理。
- `show ip route igrp` / `show ip route`：zebra 视角。IGRP 路由
  显示码为 `J`、管理距离 141，如 `J>* 192.168.1.0/24 [141/1100] via ...`。
  只有被 zebra 选中的路由才会进内核。

预期在上面的双机例子里：r1 学到 system 路由 `192.168.1.0/24` 与
interior 路由 `10.2.0.0/24`，r2 学到 `172.16.0.0/16` 与
`10.1.0.0/24`。可直接跑的容器实验见 [lab/igrp/](../../lab/igrp/)。

## 与 EGP 的区别

| | EGP（本项目已有） | IGRP（本目录） |
| --- | --- | --- |
| 定位 | AS 之间的外部网关协议（RFC 904） | AS 内部的内部网关协议（无 RFC，Hedrick 文档） |
| IP 协议号 | 8 | 9 |
| 邻居 | 显式配置对端 IP 与 remote-as，Acquisition/Hello/Poll 状态机 | 无显式配置，广播发现；两端 AS 必须相同 |
| 通告方式 | Poll 拉取 + 受限主动 Update | 周期广播 update（默认 90s）+ request |
| 度量 | distance（跳数式，255 不可达） | 复合度量（带宽/延迟为主，`0xFFFFFF` 延迟不可达） |
| 路由分类 | 内部/外部网关列表 | interior / system / exterior 三段 |
| 显示码 / 管理距离 | `G` / 140 | `J` / 141 |
| 定时器 | Hello 30s / Poll 120s（协商取大） | update 90 / invalid 270 / holddown 280 / flush 630 |

## 限制

- **有类、无掩码**：不支持 CIDR、超网、VLSM 任意子网划分；
  interior 子网按接收接口掩码理解，规划时同一主网络内应使用一致掩码。
- **variance 固定为 1**：只装最优路由，不做 IGRP 的不等价负载均衡；
  也没有 `maximum-paths` 类配置。
- **无认证**：广播 update 只靠源地址与 AS 识别，共享网段上可被伪造；
  只应在隔离实验网段使用（见 [docs/LAB_SAFETY.md](../../docs/LAB_SAFETY.md)）。
- **未与 Cisco IOS 互通验证**：线格式按 Hedrick 文档与公开解码器实现，
  但没有真实 Cisco 设备对测；与 EIGRP 不兼容（那是另一个协议）。
- IPv4、默认 VRF 的实验实现；无 route-map、无重分发配置面，
  通告范围由 `igrp network` 启用的接口决定。
- 管理距离 141、显示码 `J` 与 Cisco 原生值（100 / `I`）不同，
  原因见本文开头；与其它协议共存选路时请按 141 预期。

维护源码在 `protocols/igrp/src/`；构建树中的副本由脚本生成，
不要只改构建目录。
