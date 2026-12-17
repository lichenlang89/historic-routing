# 忠实度矩阵（EGP / IGRP）

本文是账本：**我们到底实现了规范的哪一部分、哪些是实验性简化、哪些根本没做**。
EGP 在 IETF 的状态是 **Historic**；这里的实现是实验性的 **stub gateway**，
**不是** RFC 904 意义上的 core gateway，也不是生产可用的路由协议。
IGRP 没有 IETF RFC，规格以 Hedrick 的 *An Introduction to IGRP* 为主（见 §8）；
同样是实验实现，不是生产可用的路由协议。

新增历史协议前，必须先在本文登记它占用的**不可再生资源**（路由类型编号、显示码、vtysh 位）。

---

## 1. 报文覆盖

线格式按 [RFC 904 附录 A](https://www.rfc-editor.org/rfc/rfc904.html#appendix-A)；
版本号 2，固定 10 字节头，校验和覆盖整个报文（含非对齐访问，单元测试有金样本）。

| 类型 | 编号 | 发送 | 接收 | 说明 |
| --- | --- | --- | --- | --- |
| Update | 1 | 是 | 是 | 携带 `(网络, 网关, distance)`；255 立即撤路，连续三次遗漏后老化 |
| Poll | 2 | 是 | 是 | 双方在 Up 时按 `poll` 间隔询问；收到 Poll 用 Update 回答 |
| Acquisition | 3 | 是（code 0/1/3/4） | 是 | 邻居获取：Request/Confirm/Cease/Cease-ack；**code 2 = Refuse 能解码并处理，但本实现不主动发送**（原因见 §4） |
| Reachability | 5 | 是（code 0/1） | 是 | 本实现用作邻居存活探询（code 0）与确认（code 1） |
| Error | 8 | 是（reason 1–4） | 是 | 长度/头部错误（1）、数据域错误（2）、Poll 指到未知网络（3）、Hello 间隔过小（4）；reason 5 不生成；Error 生成限速（突发 8、之后 1/s）；Poll 超频按 RFC 904 §4.1.1 直接丢弃、不回 Error；收到 Error 只计数、不改状态、不回复 |

### 报文级简化

- 每条 `struct egp_route` 只带**有类网络号**（A/B/C 首字节判定），不支持 CIDR、超网、默认路由。
- `distance == 255` 视为"不可达"，用于表达撤路。
- Update 编码按实际 distance 分组（RFC 904 附录 A.4）；本机配置的 network 使用
  distance 1。接收端按 RFC 888 第 5 节合并新通告并保留尚未达到遗漏次数的旧网络；
  一份报文可以同时撤销 distance 255 的网络并学习其它可达网络；0–254 均视为可达。
- 按 RFC 888 §5，连续遗漏需要多次确认；本实现选择三次有效 Update（RFC 未指定次数）。
  第一次、第二次遗漏保留路由，第三次移除；网络重新出现会清零其遗漏次数。
  空 Update 同样计入遗漏，显式 255 不等待老化。相同网络/网关的重复声明或超过 255 条候选容量的
  更新被原子拒绝，不改变现有路由和遗漏次数。
- 单包上限 `EGP_MAX_PKT = 1500`，单包路由上限 `EGP_MAX_ROUTES = 255`。
- 接收公共有类网络上的内部和外部网关列表，逐候选保留列表来源；拒绝本网关自身、
  网络地址和广播地址作为下一跳。本机检查覆盖默认 VRF 的所有 IPv4（含 secondary/loopback），
  通过 ZAPI 地址增删通知维护 FRR 精确地址表，不仅比较邻接的 local-address。RFC 904 §4.4/A.4、RFC 888 §5/§8 的多网关接收
  不等于 core 中继。每个 `(network, gateway)` 独立撤路/老化，同前缀取第一个存活候选，
  不跨 AS 比较距离；任一无效网关或容量溢出均不部分更新路由、遗漏次数及接收额度。

## 2. 邻居状态机

CLI 里可见的五个状态（`show ip egp neighbors`）：

| 状态 | 进入条件 | 离开条件 |
| --- | --- | --- |
| Idle | 配置了邻居但还没发过请求 | 发送 Acquisition Request |
| Acquisition | 已发 Request，等 Confirm | 收到 Confirm → Down/Up；超时重试 |
| Down | 邻居确认但可达性不足 | active 窗口内 3 次有效指示、passive 1 次有效 Up 指示 → Up |
| Up | 双方就 AS、timers 达成一致 | 对端 Cease、连续无响应、配置删除 |
| Cease | 在 Down/Up 收到本地 Stop（删邻居或 SIGTERM） | 匹配 Cease-ack、对端 Cease、第二次 Stop 或 P5 到期 → Idle |

- **active / passive** 由 AS 号决定（`local_as < peer_as` 的一方为 active），
  也接受对端在报文中声明的角色。
- Refuse 将 Acquisition 变为 Idle，停止获取；用 `clear ip egp neighbor <ip>` 显式重新 Start。
- 删除邻居时先撤路，保留 socket 等待 Cease-ack；每 P3=30s 重发相同序列号 Cease，
  P5=120s 无确认则释放资源。收到 Cease 总是回 Cease-ack 并进入 Idle，Idle 也能确认重复 Cease。
- Acquisition 同样用 P3=30s 重发 Request、P5=120s 终止。完成获取进入 Down 后，
  初始 abort hold 为 `MAX(P5, 4*T1)`，给慢 Hello 留出完整可达性窗口；Down/Up
  收到有效可达性指示时延至 `MAX(P4, 4*T1)`，其中 P4=3600s。
  Cease 仍使用 P5；默认定时器下的 hold 不变。
- SIGTERM 继续事件循环完成停止握手，第二次信号强制退出；外部服务管理器的退出期限仍适用。
- 对端 AS 与本端一致时不建立邻居；这是本实现的配置限制，RFC 904 也讨论同 AS 邻居。

### 可达性窗口（RFC 904 §3.3 / §4.3）

- active：Confirm、匹配且未消费的 I-H-U/Poll Update 响应计入窗口。
- passive：Hello/Poll 的 Up 状态以及有效 Update 的 Up 状态计入窗口。
- 使用四个 T1 的移动时间窗口，每 T1 最多接受一个指示；active 3 次进入 Up、
  降至 1 次进入 Down；passive 首次进入 Up、四个 T1 无指示后进入 Down。
- 重复 I-H-U、错误序列号和无效 Update 不刷新窗口；延迟的 event-loop tick 不延长旧指示寿命。
- `lab.sh test-protocol` 在 `LAB_TIMERS="1 1"` 的隔离实验中验证只有 Update 或
  Poll 时的存活、错误响应和指示过期；codec 单测包含可控时钟边界。

### 主动 Update（RFC 904 §4.1.1 / §4.4）

- 进入 Up 或本地 network 改变时标记更新；在发送预算允许时发送带 128 位的 Update。
  相同内容已由普通 Poll 响应发送后，不额外补发主动更新。
- 发送端记录最后一个有效命令的序列号 R，主动更新使用 R；两个不同 Poll 之间
  最多发送一次额外 Update。重复相同序列号 Poll 的第二次回复也消费此预算，
  与主动 Update 共用；预算已用时忽略后续重复 Poll，被限速接受的新 Poll 才重置预算。
- 接收端检查当前发送序列号 S、共享网络、报文格式、网关与容量；每个发出的 Poll
  区间最多接收一次主动更新。主动更新不消费仍未收到的普通 Poll 响应。
- Hello 复用当前 S，发送新 Poll 时递增 S（包括 16 位回绕），与 RFC 建议一致。
- Down 状态不处理主动 Update（RFC 允许此项可选）；无认证的限制仍在。

### 限速（RFC 904 §3.2 P2 / §4.1.1 / A.5 reason 4）

EGP 无认证，命令只靠源地址识别邻居，因此对每个邻居的输入做速率限制，
状态不随 `reset()` 清零（重获取不能刷新额度），抑制计数见
`show ip egp neighbors detail` / `json` 的 `*Suppressed` 字段：

- **Poll**：新序列号 Poll 用令牌桶接受——突发 4 个，之后每
  `max(1, poll/2)` 秒补充一个（`poll` 为协商间隔；默认 120s 时持续
  接受率约每 60s 一个，lab 的 1s 间隔下为每秒一个，不误伤正常节奏）。
  同序列号重复 Poll 是 RFC 904 §4.4 的重传流程，始终放行，其回复仍受
  主动更新预算约束（最多两次）。超频的新 Poll 按 §4.1.1「T2 小于 S2 时
  可丢弃 Poll」静默丢弃：不回 Error reason 4（Error 本身也是反射流量），
  不重置 Update 预算，不计可达性指示；被抑制的序列号不记录，稍后重试
  仍可被接受。16 字节 Poll 换大 Update 的放大因此被限制在突发额度内。
- **Error 生成**：每邻居令牌桶，突发 8 个、之后 1/s，覆盖 AS 检查前的
  畸形报文报告与全部 reason 1–4 生成点；发送失败的 warn 日志每邻居
  每分钟至多一条，抑制数在下一条日志中报告。
- **Request**：首次 Request 始终按状态表重置；之后的重置型 Request 走
  令牌桶（突发 2 次、之后每 P3=30s 补充一次），对端重启或重新协商定时器
  不会被延迟，但 Request/Cease 循环不能更快地抖动状态与路由。邻接已获取
  （Down/Up）时，同序列号 Request 视为 P3 重传，只重发 Confirm、永不重置；
  被抑制的 Request 在 Down/Up 同样只重发 Confirm，不重置状态、路由与
  定时器（A.5 reason 4 的「短时间内多次 Request」），在 Idle/Acquisition
  则丢弃，靠对端 P3 重传重试。本端 Request 的 Confirm 不受限速。
- **Cease**：状态表行为不变，收到即拆除；只有 Cease-ack 限速
  （突发 4、之后每 5s 一个），重复 Cease 不能无限一对一反射。
- **残余风险**：限速只收窄滥用面，不构成认证。共享网段上伪造邻居源
  地址仍可发出单个 Cease 拆除邻接、用 Request 以令牌桶速率触发重置、
  或在合法窗口内注入 Update。部署时应靠网段隔离、入站 ACL 或 TTL 检查
  等外部手段约束来源；本实现不默认强制 TTL=255，以免打断使用默认 TTL
  的历史实现。

## 3. 定时器

| 参数 | 默认 | 实验值 | 行为 |
| --- | --- | --- | --- |
| Hello（`egp timers <hello> <poll>` 的第一个） | 30s | 2s | active 方周期发 Reachability 探询 |
| Poll | 120s | 6s | 双方在 Up 时周期发 Poll 拉取完整 Update |
| 邻居协商 | — | — | 收到对方 timers 时取 `MAX(本端, 对端)` |

Hello/Poll 最小间隔独立验证、协商，不要求 Poll 大于等于 Hello。

## 4. 已支持 / 简化 / 未实现

**已支持**

- `egp local-as`、`egp timers`、`egp network`、`egp neighbor <ip> local-address <ip> remote-as <as>`
- `no egp local-as [AS]` 复位到 0，`no egp timers [HELLO POLL]` 复位到 30/120。
  直接修改须无邻居（包括待完成的 Cease）；相同值幂等。frr-reload 在全局变化时先清理邻居，
  等待握手/120 秒 abort，再应用全局参数和目标邻居；纯 network 修改保持邻接。
  服务 reload 使用显式路径的同树脚本，不使用 HUP。语法失败先拒绝，运行期语义失败可部分应用，
  需修正文件或重载备份配置；不会隐式重启。
- 路由学习与撤销（空 Update、distance=255、删除 network、删除邻居、进程退出）
- ZAPI 下发（类型 `ZEBRA_ROUTE_EGP`=32、显示码 `G`、管理距离 **140**），由 zebra 装内核
- zebra 重连后重放路由；egpd 重启后邻居与路由重建
- `show ip egp neighbors`（含 `detail` / `json` / 单邻居查询，见 `protocols/egp/README.md`）、
  `clear ip egp neighbor <ip>|*`；配置持久化（`write memory` 到集成 `frr.conf`）
- `show ip route egp` 与 `redistribute egp`（`lib/log.c` 的 `proto_redistnum` 映射随 `0001` 应用，
  默认构建即生效；该映射不代表 egpd 能从本地 RIB 导入其它协议）
- Error（`type 8`，reason 1/2/3/4）：严重程度按 RFC 904 A.5 区分——**长度错误与非法
  Type/Code/Status 归 reason 1**，数据域问题（如零间隔、无法解析的 Update 体）归 reason 2，
  Poll 指到本网关不服务的网络归 reason 3，Hello 间隔小于 `max(1, hello/2)` 秒归 reason 4。
  Poll 超频（新序列号）按上文「限速」一节静默丢弃，不生成 reason 4；
  同序列号重复 Poll 是 §4.4 合法重传，不受限速影响。Error 生成本身限速
  （突发 8、之后 1/s）。收到的 Error 只计数，不改状态也不回复（RFC 904 §4.5）。
- Refuse（`Acquisition` code 2）**只接收不生成**：能解码并让邻居回 Idle，但本实现不主动发。
  原因是"资源不足"在 CLI 层就被 16 邻居上限挡住，未配置来源的 Request 又根本收不到；
  剩下的唯一可发场景是给定时器加一个上限，而 RFC 904 没有这个上限，加了会让
  `egp timers 30 3601` 这类仍然合法的配置无法完成获取（评审指出后已回退）。
- vtysh 集成（`VTYSH_EGPD = 0x400000`）

**实验性简化（有意为之，改动需单独提交）**

- 只支持**默认 VRF**、IPv4、**有类网络**；无 IPv6、无 CIDR、无 VRF 感知
- 每进程最多 **16 个邻居**（`MAX_PEERS`），每邻居最多 255 条网络/网关候选
- 同前缀不做跨 AS metric 比较，按稳定邻居/候选顺序取第一个仍存活的宣告
- 无认证、无 route-map（`redistribute egp` 自 S9 起默认可用，不再依赖可选补丁）
- Request/Cease 有重传及 abort timer；Poll 丢失后等待下一个周期，未实现可选的 T1 快速重试
- 日志走文件/stdout，未接 FRR 的结构化日志与 YANG northbound

**未实现**

- core gateway 行为：第三方路由的中继、EGP 邻居之间的路由再分发、距离/度量比较
- Error reason 5（no response）：本实现不主动生成，靠 Poll 超时与遗漏老化处理
- 与系统 FRR 服务（`frrinit`/`watchfrr`）的集成：`daemons` 文件里有条目，
  本项目提供独立的 historic-routing systemd unit，不接管系统 frr.service。
  （独立 unit 本身已实装验证，见下「验证状态」；SELinux `frr_t` 域运行已由
  可选 profile 包实现并在 RHEL Enforcing 下实测，不再属于未实现。）

## 5. 验证状态

Issue #16 的实测结果见 [GateD 互通补验](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/evidence/issue16-interop/follow-up-20261107.md)
和 [链路与多邻居验收](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/evidence/issue16-stress/README.md)。测试覆盖独立历史对端的
双向内核装表、端点转发、撤路与恢复，以及 16 邻居的并发状态与下一跳隔离。

下表保留原有阶段证据；本轮执行结果与未验证项见 [Issue #14 交接](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/plan/issue-14-handoff.md)。

| 项目 | 状态 | 证据 |
| --- | --- | --- |
| 报文编解码 + 校验和（金样本/边界/非对齐） | 通过（现场执行） | `egpd/test_packet`：`verify.sh` B5/B6 |
| 双路由器邻接、双向学习、类型 G、距离 140 | 通过（容器实跑） | `protocols/egp/evidence/lab-test-20261024.log`（13/13） |
| 内核路由、Stub 间 UDP 双向通信 | 通过 | 同上（检查 05/06） |
| 撤宣告/重宣告、egpd 异常退出、egpd 重启、zebra 重启、删邻居 | 通过 | 同上（检查 07–12） |
| 完整 `make check` | 14 项失败，逐条证据为"被 `--disable` 的模块缺少可执行文件" | `docs/known-failures.md` |
| 跨发行版 / 全新机器 | 已验证（main 候选源码） | RHEL 10.1 x86_64 与 Debian 13.7 amd64 独立 KVM 实装复验，见 [x86 安装包验收](evidence/package-x86-20261111/README.md)；RHEL 依赖来自 CentOS Stream 10 + EPEL 源，跨发布版本升级未复验 |
| 系统服务 / SELinux 域 | 已验证 | 安装 unit 起停/reload/升级回退/卸载实测；可选 SELinux profile 下两个 daemon 运行于 `frr_t`（Enforcing），证据同上 |

### RFC Update 回归入口

在 `lab/egp` 下执行 `./lab.sh up` 后，运行 `./lab.sh test-updates`。
测试临时暂停实验 R2 的 egpd，用独立 Python 原始报文对端响应 Hello/Poll，
检查非默认 distance、混合可达/不可达、全不可达、distance 0 与空 Update 的 RIB/内核结果；
finally 恢复原 daemon 并确认双向路由恢复。显式撤路断言在两个 Poll 周期内完成，
小于三个 Poll 周期的旧路由过期时间，避免把超时撤路当成显式撤路成功。
`test-protocol` 另逐包检查首次/二次遗漏保留、重新出现复位、第三次遗漏撤路。
同时检查重复 Poll 回复与主动 Update 两种次序共享额度，以及 Hello=3/Poll=1 的获取。
单元测试覆盖慢 Hello 的 abort hold 下界和最大 16 位 Hello 值。
`./lab.sh test-timers` 另外实跑两端 `3/1` 和 `90/120`，检查超过旧 120 秒期限仍保持
获取状态、最终双端 Up 与路由交换，以及原定时器恢复；该项约需 5 分钟。
使用快速实验 timers（默认 `2 6`），结束后执行 `./lab.sh down`。

`test-protocol` 同时检查混合内部/外部网关、无效下一跳原子拒绝、备用候选切换及老化。
普通响应须匹配未决 Poll，主动更新须匹配当前 S 并满足上述次数限制。

## 6. 已占用的不可再生资源

登记处是 `protocols/<name>/PROTOCOL.meta`（机器可读，`scripts/check-allocations.sh` 校验）；
分配规则见 `docs/ARCHITECTURE.md`「多协议」。

| 资源 | EGP 占用 | 下一个可用的值 | 说明 |
| --- | --- | --- | --- |
| 路由类型编号 | **32**（IGRP 占 **33** 后 `ZEBRA_ROUTE_ALL`=34、`MAX`=35） | 34（`ALL`/`MAX` 随之后移） | 编号由 `lib/route_types.txt` 的**插入位置**决定；只能追加在已发布协议之后 |
| 路由类型名字串 | `egp` | 自定，需唯一 | `show ip route <name>` / `proto_redistnum` 用它 |
| 显示码 | `G`（IGRP 用 `J`；`I` 已被 FRR 基线的 IS-IS 占用） | 任意未被基线占用的字母 | `show ip route` 里的单字母 |
| 管理距离 | 140（IGRP 用 141） | 142…（建议按协议递增） | zebra 选路优先级 |
| vtysh 位 | `0x400000`（IGRP 用 `0x800000`） | `0x1000000` | 保留区间 `0x400000`..`0x3FFFFFF`；上游每加 daemon 都可能抢用 |
| CLI 节点 | `EGP_NODE`（IGRP 用 `IGRP_NODE`） | 任意唯一名 | `lib/command.h`，插在 `NODE_TYPE_MAX` 之前 |
| daemon 名 | `egpd`（IGRP 用 `igrpd`） | 任意唯一名 | 也是源码目录与可执行文件名 |

## 7. 后续协议

| 协议 | 状态 | 备注 |
| --- | --- | --- |
| IGRP（Hedrick，无 RFC） | 实验实现（main 未发布），见 §8 | 资源占用已在 §8 登记；验证边界见 §8，未与 Cisco IOS 互通、打包未包含 igrpd |
| GGP（RFC 823） | 规划中，无代码 | 加入前必须在此登记新的路由类型编号/显示码/vtysh 位 |
| HELLO（RFC 891） | 规划中，无代码 | 同上 |

## 8. IGRP

> 本节随 IGRP 实现加入（main 未发布）。验证状态见本节末表：
> 本地只实跑了编解码/决策单元测试、补丁顺序应用与资源登记校验；
> 完整 FRR 构建、Wireshark 回归与 lab 双节点实验**尚未实跑**，
> 不应把本节条目读作「已在真实 FRR/lab 中通过」。

### 规格来源

IGRP 是 Cisco 私有协议，**没有 IETF RFC**。本实现以 Charles Hedrick
*An Introduction to IGRP*（Rutgers，1991 年版，Cisco 官方转载，
<https://www.cisco.com/c/en/us/support/docs/ip/interior-gateway-routing-protocol-igrp/26825-5.html>）
为主要规格，并逐项对照该文核对：IP 协议号 9；12 字节头
（version/opcode 各 4 位、edition、AS、interior/system/exterior
计数、校验和，校验和为 IP 校验和且不含伪头）；version=1、
opcode 1=update / 2=request，request 只有头、其余字段为零；
edition 随路由表变化递增、接收端忽略（与 Hedrick 所述 Cisco
实现一致）；14 字节向量（3 字节网络、3 字节延迟（10µs 单位）、
3 字节带宽、2 字节 MTU、reliability、load（均以 255 为满量程）、
hop count），interior 后 3 字节 / system 与 exterior 前 3 字节，
`delay=0xFFFFFF`（24 位全 1）表示不可达；一条 update 最多
104 条目（连 IP 头装进 1500 字节）；广播 update；定时器默认
update 90s、invalid 为 3 倍 update（270s）、holddown 为
3 倍 update 加 10s（280s）、flush 为 7 倍 update（630s）；
复合度量
`[K1*BW + K2*BW/(256-load) + K3*delay] * [K5/(reliability+K4)]`
（K5=0 时不乘可靠性项，默认 K1=K3=1、其余为 0，BW 为缩放倒数
`10^7/kbps`）；接收端按 Hedrick 图 8 叠加接口参数（delay 相加、
带宽编码取大、reliability 取小、load 取大、MTU 取小）；
variance 自 Cisco 8.2 起固定为 1，本实现亦然。线格式细节另与
Wireshark/tcpdump 的既有 IGRP 解码器交叉核对。与 EGP 不同，
这里没有可引用的 RFC 章节；凡与 Hedrick 不一致或其未规定而
本实现自选的行为，都在下文「实验性简化」中逐项标明。

### 资源占用

登记处是 `protocols/igrp/PROTOCOL.meta`（机器可读，
`scripts/check-allocations.sh` 校验）；下表已与登记处逐项核对一致。

| 资源 | IGRP 占用 | 说明 |
| --- | --- | --- |
| 路由类型编号 | **33**（`ZEBRA_ROUTE_IGRP`；`ALL`/`MAX` 随之后移为 34/35） | 追加在 EGP（32）之后 |
| 路由类型名字串 | `igrp` | `show ip route igrp` / `proto_redistnum` 用它 |
| 显示码 | **`J`** | Cisco 原生 IGRP 用 `I`，但 FRR 基线里 `I` 已被 IS-IS 占用，故改用 `J` |
| 管理距离 | **141** | Cisco 原生 IGRP 是 100；本项目按登记顺序递增（EGP 140、IGRP 141），不与基线协议默认距离冲突 |
| vtysh 位 | `0x800000` | EGP 的下一位；下一个可用 `0x1000000` |
| CLI 节点 | `IGRP_NODE` | 插在 `NODE_TYPE_MAX` 之前 |
| daemon 名 | `igrpd` | 也是源码目录与可执行文件名 |
| IP 协议号 | 9 | IGRP 的既定协议号（IGP），非本项目分配 |

### 已支持（验证边界见本节末表）

- 配置面：`igrp local-as N`、`igrp timers <update> <invalid> <holddown> <flush>`
  （默认 90/270/280/630）、`igrp metric weights K1 K2 K3 K4 K5`
  （默认 `1 0 1 0 0`）、`igrp network A.B.C.D`（按有类主网络启用接口）、
  `igrp interface NAME bandwidth KBPS` / `delay TENS`（延迟单位 10µs）。
- 查询面：`show ip igrp neighbors [detail] [json]`、
  `show ip igrp routes [json]`，以及 zebra 的 `show ip route igrp`
  与文本显示码 `J`、距离 141。
- 报文面：广播 update（opcode 1）与 request（opcode 2）、edition、
  interior/system/exterior 三段分类与地址重构、校验和、
  `delay=0xFFFFFF` 毒性通告与撤路。
- 路由面：复合度量（默认 `10^7/最小带宽(kbps) + 累计延迟(10µs)`，
  K 权重可调）、invalid/holddown/flush 老化、ZAPI 下发
  （类型 33、显示码 `J`、距离 141）由 zebra 装内核。
- 工具面：Wireshark Lua 解析器 `wireshark/igrp_dissector.lua`
  （`igrp_custom`，注册 IP 协议号 9，含三段分类、地址重构、
  不可达标注、带宽 kbps 换算与校验和校验）及
  `wireshark/test_dissector.py` 的 IGRP 离线夹具；
  双路由器容器实验 `lab/igrp/`（独立容器名/网段/镜像，
  interior 与 system 分类拓扑、ping 数据面、撤 network 撤路）。

### 实验性简化与对 Hedrick 的偏差（有意为之，改动需单独提交）

- **有类 IPv4**：无 CIDR/超网/VLSM 任意掩码；interior 子网按接收
  接口掩码理解，同一主网络内应使用一致掩码。跨主网络通告时自动
  汇总为 system 主网络。
- **variance 固定为 1**：只装最优路由，不做不等价负载均衡；
  度量相同时按跳数、下一跳地址、接口号确定性 tiebreak
  （Hedrick 允许保留多条等价路径，本实现只装一条）。
- **holddown 简化**：Hedrick 原规则是 holddown 期内一律不接受
  新路径；本实现拒绝更差度量的新信息，但同邻居刷新（原路径
  恢复）与不差于旧最优度量的信息可接受并结束 holddown。
  Hedrick 的 1.1 倍度量毒化规则（route poisoning）**未实现**，
  以免改接口参数触发 holddown；陌生毒性通告不制造 holddown。
- **split horizon 用毒性逆转**：Hedrick 图 7 步骤 E 是省略指向
  出口接口的路由；本实现改为以 `delay=0xFFFFFF` 毒性通告
  （poisoned reverse），request 单播应答只毒请求者本人的路径。
- **exterior 只保留标记**：接收 exterior 段路由并继续以 exterior
  通告，但不做 Hedrick 所述 candidate-default 选择（不按最小
  度量选默认路由），也没有把本地网络声明为 exterior 的配置面。
- **reliability/load 不测量**：Hedrick 要求按接口实测；本实现
  本地固定通告 reliability=255、load=1，转发时按图 8 与收到值
  取小/取大。MTU 通告封顶 1500，不读接口实际 MTU。
- **空 update 也发送**：Hedrick 图 7 步骤 J 是无条目不发；
  本实现空表时也发空 update 表明存活。
- **本项目选择**：周期 update 带 -15%..0 抖动、triggered update
  200ms 合并并按接口令牌桶限速（突发 4、之后 1/s，桶空延后
  重试）、接收与 request 应答限速、最大跳数 100、严格整包
  解码拒绝（畸形包不部分修改状态）。Hedrick 未规定这些。
- 只支持默认 VRF；无认证、无 route-map、无重分发配置面，
  通告范围由 `igrp network` 启用的接口决定。

### 未实现

- 与 Cisco IOS 的互通验证（无真实设备对测），不宣称兼容；
  与 EIGRP 不兼容。
- IPv6、VRF 感知、认证、variance/不等价负载均衡、
  `maximum-paths` 类配置、candidate-default 选择、
  1.1 倍度量毒化、reliability/load 实测、多 AS 并行实例
  （Hedrick 所述 Cisco 可多 AS，本实现单 AS）。
- **打包/系统服务集成未随本轮交付**：RPM/DEB 子包、systemd
  unit、SELinux profile 仍只有 EGP，安装包不包含 `igrpd`；
  需后续单独提交。

### 验证状态（2026-12-18 本地实跑，分支 `muse/igrp`）

| 项目 | 状态 |
| --- | --- |
| 报文编解码/决策单元测试 | `./scripts/test-igrp.sh` 通过：补丁与源码哈希 OK、资源登记校验通过（2 协议 0 冲突）、ASan/UBSan 单测 `IGRP codec: 203 tests passed`（含手工金样本校验和 `0xe6f4`、畸形整包拒绝、度量/老化/holddown/毒性逆转/限速） |
| EGP 回归 | `./scripts/test-egp.sh` 通过（EGP codec 单测通过，含新增 IGRP 补丁哈希校验） |
| 资源登记与基线比对 | `./scripts/check-allocations.sh --frr build/frr-src` 通过：与基线 `27f287be` 比对，显示码/路由类型/vtysh 位未被上游占用 |
| 补丁顺序应用 | 在干净基线 worktree 上 EGP 0001–0004 + IGRP 0001–0004 共 8 个补丁 `git apply` 全部成功；`route_types.txt` 中 EGP/IGRP/ALL 顺序为 32/33/34 |
| 静态检查 | 改动脚本 `bash -n`、改动 Python `py_compile`、workflow YAML 解析、`git diff --check` 均通过 |
| 完整 FRR 双协议构建 | **未实跑**：本机缺 autoconf/automake/libtool/bison/flex 及 libyang/json-c（环境限制，非已证代码失败）；`igrpd.c` 仅做过 stub 头文件语法/类型自查，FRR API 名称对照 `egpd.c`，需 CI/具备工具链环境实跑确认 |
| clang-format | **未实跑**：本机无此工具，代码按仓库 tabs 风格手写 |
| Wireshark IGRP 解析器离线回归 | 夹具已加入 `test_dissector.py`（IGRP 12 例，EGP 51 例保留）；本机无 tshark/lua，未实跑，待 CI 实跑（需确认 Lua 能覆盖内置 IGRP 解析器） |
| lab/igrp 双路由器实验 | 脚本已做 `bash -n` / `py_compile` 静态检查；本机无 podman/docker，未实跑，待具备 rootful Podman 与匹配安装前缀的环境验证（广播 raw socket 收发亦待此确认） |
| 与 Cisco IOS 互通 | 未验证（无设备），不宣称兼容 |
