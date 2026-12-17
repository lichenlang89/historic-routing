# historic-routing

在现代 Linux 上重现历史路由协议，观察邻居建立、路由交换和实际转发。

项目基于 FRRouting，独立维护协议实现和适配补丁。目前实现 **EGP（RFC 904）**
与 **IGRP（Hedrick 文档，无 RFC）**：`egpd` / `igrpd` 负责协议通信，
通过 Zebra 将学到的路由写入内核，并由 `vtysh` 提供配置和查询。
适合协议学习、抓包分析和隔离网络实验。

当前发布版：[v0.1.1（预发布版）](https://github.com/lichenlang89/historic-routing/releases/tag/v0.1.1)，
提供 RPM、DEB 和包含 FRR 离线镜像的源码包。

> **发布版与 main 的区别**：`main` 分支包含 v0.1.1 之后尚未发布的改动
> （EGP reload 修复、多网关 Update、`show ip egp neighbors detail`、Error 报文、
> 可选 SELinux profile 包，以及实验性 IGRP 实现等，
> 见 [CHANGELOG 的 Unreleased](CHANGELOG.md#unreleased)）。
> 下文标注「main 未发布」的内容在 v0.1.1 安装包中不可用；从源码构建 `main` 才能使用。
> IGRP 目前只在未发布源码中，v0.1.1 安装包不包含 `igrpd`。

## 它支持什么

| 协议 | 规范 | 状态 |
| --- | --- | --- |
| EGP | [RFC 904](https://www.rfc-editor.org/rfc/rfc904.html) | 已实现实验性 stub gateway，可建立邻居、交换路由并验证转发 |
| IGRP | Hedrick *An Introduction to IGRP*（无 RFC） | 实验实现（main 未发布）：广播发现邻居、interior/system 分类通告、复合度量；验证范围见 [忠实度矩阵](docs/FIDELITY.md) |
| GGP | [RFC 823](https://www.rfc-editor.org/rfc/rfc823.html) | 计划中，尚无实现 |
| HELLO | [RFC 891](https://www.rfc-editor.org/rfc/rfc891.html) | 计划中，尚无实现 |

EGP 使用 IPv4 协议号 **8**，路由在 `show ip route` 中显示为 **G**，管理距离为 **140**。
当前实现支持 IPv4 A/B/C 类网络、默认 VRF，最多 16 个邻居；不支持 CIDR、IPv6、
认证或 RFC 904 的 core gateway 功能。接收公共有类网络上的内部/外部多网关 Update，逐网关维护候选，
不跨 AS 比较距离，也不转告学到的路由。具体行为见 [实现范围](docs/FIDELITY.md)。

IGRP 使用 IPv4 协议号 **9**，路由显示为 **J**（Cisco 原生用 `I`，但 FRR 里
`I` 已被 IS-IS 占用），管理距离为 **141**（Cisco 原生为 100，本项目按登记顺序
递增）。它是有类距离向量协议：无显式邻居配置、两端 AS 必须相同、默认复合度量
为带宽倒数加延迟、variance 固定为 1、无认证，未与 Cisco IOS 互通验证。
配置与限制见 [IGRP 说明](protocols/igrp/README.md)，双路由器实验见
[lab/igrp](lab/igrp/)。

## 安装（发布版 v0.1.1）

从 [v0.1.1 发布页](https://github.com/lichenlang89/historic-routing/releases/tag/v0.1.1)
下载对应平台的 `historic-routing-runtime` 和 `historic-routing-egp`，两个包需要一起安装。

**Debian 13 / amd64：**

```sh
sudo apt install ./historic-routing-runtime_0.1.1-1_amd64.deb \
                 ./historic-routing-egp_0.1.1-1_amd64.deb
```

**RHEL 10.1 / x86_64：**

```sh
sudo dnf install ./historic-routing-runtime-0.1.1-1.el10.x86_64.rpm \
                 ./historic-routing-egp-0.1.1-1.el10.x86_64.rpm
```

安装目录为 `/opt/historic-routing/27f287be9/`，配置在其 `etc/frr/` 下。
安装包提供 systemd 服务，默认不启动。准备好实验配置后启动：

```sh
sudo systemctl start historic-routing-zebra.service historic-routing-egpd.service
sudo /opt/historic-routing/27f287be9/bin/vtysh
```

以下 reload 行为与 `show ip egp neighbors detail` 是 **main 未发布**的改动，
v0.1.1 安装包不包含；从源码构建 `main` 时适用。配置文件修改后，
`systemctl reload historic-routing-egpd.service` 使用同树脚本重载
`egpd.conf`；network 增删保持进程和邻接，全局 AS/timers 变更会重建邻接。
语法错误返回失败且保留运行配置；语义错误可能部分应用，需修正或重载备份配置。
服务模板修复与本轮验证范围见 [Issue #14 交接](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/plan/issue-14-handoff.md)。

进入后可以查看：

```text
show daemons
show version
show ip egp neighbors
show ip egp neighbors detail
show ip route
show ip route egp
show running-config
```

未配置 EGP 时，本地 AS 为 0，邻居列表为空。配置示例见
[EGP 配置说明](protocols/egp/README.md#configuration)。

`show ip route egp`、`show ip route json` 里的 `"protocol": "egp"` 和
`redistribute egp` 名字映射在默认构建里都可用（`lib/log.c` 的 `proto_redistnum` 映射随
`0001` 补丁一起应用）。这让其它 daemon 能识别 EGP 路由；egpd 仍只显式宣告
`egp network`，不从本地 RIB 导入其它协议路由。文本 `show ip route` 里的 `G` 行仍然是最直观的查看方式。

程序和配置文件使用独立路径，但 Zebra 会修改所在网络命名空间的内核路由。
请在实验机上运行，避免与系统 FRR 的 Zebra 同时管理同一张路由表；
`egpd`、`zebra`、`libfrr` 和 `vtysh` 也必须来自同一次构建。
安装、升级和卸载细节见 [v0.1.1 发行说明](docs/RELEASE_NOTES_v0.1.1.md)。

## 运行双路由器实验

仓库提供两台隔离 Podman 容器：各运行 `zebra + egpd`，互相宣告一个 stub 网络。
实验覆盖邻居建立、双向路由学习、UDP 转发、撤路，以及守护进程重启后的恢复。

在 RHEL 10.1 实验机上，使用匹配的 RPM 安装产物，运行以下命令。
需要 rootful Podman 和 Python 3；以下以 root 身份执行：

```sh
git clone https://github.com/lichenlang89/historic-routing.git
cd historic-routing/lab/egp

export LAB_PREFIX=/opt/historic-routing/27f287be9
./lab.sh build
./lab.sh up
./lab.sh status
./lab.sh vty 1       # 进入第一台路由器；exit 退出
./lab.sh test
./lab.sh down
```

`test` 会修改实验配置、重启实验中的守护进程，并在结束时检查恢复状态；
结束后用 `down` 清理容器与网络。容器需要 `NET_ADMIN`、`NET_RAW` 和 `SYS_ADMIN`。
地址、AS、镜像和安装前缀均可配置，见 [实验手册](lab/README.md)；
容器权限及隔离边界见 [实验环境说明](docs/LAB_SAFETY.md)。

## 从源码构建

仓库保存协议源码和 FRR 适配补丁，构建脚本会获取
[固定的 FRR 提交](patches/frr/BASELINE)，应用补丁后一起编译。
先安装 FRR 的 Linux 构建依赖，以及 Python 的 `pytest`、`pytest-xdist`；
构建选项与验证流程见 [构建脚本说明](scripts/README.md)。

在仓库根目录执行：

```sh
./scripts/build.sh --jobs 4
```

默认构建目录为 `build/`，安装产物在 `build/prefix/`，日志和构建指纹也保存在构建目录中。
可用 `--prefix /absolute/path` 指定安装位置。
`--with-optional` 仍保留给未来的协议（各协议可自带 `0005` 可选补丁）；EGP 的
`redistribute egp` 支持已并入必需补丁 `0001`，不需要该开关。

构建、测试和双路由器实验的统一验证入口：

```sh
./scripts/verify.sh --all --build-root "$PWD/build"
```

离线构建可使用发布页提供的 `historic-routing-<commit>-src.tar.xz`，
其中包含固定提交的 FRR 镜像及校验清单。打包命令见
[发行说明中的源码构建步骤](docs/RELEASE_NOTES_v0.1.1.md#从源码构建)。

## 验证情况与已知限制

- **RPM / DEB（main 候选源码）**：候选源码 `50c81b1` 已在 RHEL 10.1 x86_64 与
  Debian 13.7 amd64 独立 KVM 来宾（Debian 内核、systemd 为 PID 1）实装复验：
  正常 dnf/apt 依赖解析安装、默认不自动启动、显式起停、不匹配包组合被拒绝、
  安装 unit 的 `systemctl reload` 全场景、成套升级/回退/卸载与配置保留、
  双向邻接与内核路由恢复；RHEL Enforcing 下可选 SELinux profile 使两个 daemon
  运行于 `frr_t`。证据见
  [x86 安装包实机验收](docs/evidence/package-x86-20261111/README.md)。
  边界：RHEL 依赖来自 CentOS Stream 10 + EPEL 软件源，非 RHEL 订阅源；
  升级/回退验证的是同一源码的两个开发包修订，跨发布版本升级尚未复验。
- **RPM / DEB（v0.1.1）**：发布版已在 RHEL 10.1 x86_64 与 Debian 13 amd64
  用户态容器验证安装、systemd 起停、升级、降级和卸载，并通过双路由器实验的
  13 项检查。
- **测试**：EGP 报文单元测试通过。完整 FRR `make check` 的记录为
  14 failed / 514 passed / 5 skipped；失败证据指向已禁用的 `isisd`、`pimd`
  缺少可执行文件，尚未通过启用它们的对照构建确认。见 [失败记录](docs/known-failures.md)。
- **互通范围**：已与历史实现 GateD 3.6 做双向互通验收（active/passive、AS 互换、
  timers 协商、双向内核装表与端点转发、显式撤路、遗漏老化、Cease 与重建），
  并完成固定种子 1%/5%/10% 丢包（各 20 分钟）、延迟/乱序与 1→16 邻居扩容验收；
  证据索引见 [验收记录](docs/VALIDATION.md)。边界：多邻居对端为独立原始报文
  peer，不是 16 台真实 egpd/GateD；陈旧 Update 只验证了接收窗口关闭后的拒收。
  当前版本用于实验，不建议部署到生产网络。

## 文档与源码

| 路径 | 内容 |
| --- | --- |
| [protocols/egp/](protocols/egp/) | EGP 守护进程、报文编解码和单元测试 |
| [protocols/igrp/](protocols/igrp/) | IGRP 守护进程、配置说明和限制（main 未发布） |
| [patches/frr/](patches/frr/) | FRR 固定基线与集成补丁 |
| [scripts/](scripts/) | 构建、验证和打包脚本 |
| [lab/](lab/) | 双路由器容器实验 |
| [wireshark/](wireshark/) | EGP / IGRP Lua 报文解析器、安装说明和离线回归 |
| [架构说明](docs/ARCHITECTURE.md) | 协议如何接入 FRR |
| [新增协议指南](docs/ADD_A_PROTOCOL.md) | 目录约定、资源登记和接入步骤 |
| [AI 协作指南](AGENTS.md) | 编码助手的项目边界、验证流程和交付要求；Claude 入口见 [CLAUDE.md](CLAUDE.md) |
| [开发历史](docs/HISTORY.md) | 仓库迁移过程及历史验证记录 |
| [版本记录](CHANGELOG.md) | 各版本变更 |

## 许可

[GPL-2.0-or-later](LICENSE)。本项目独立维护，不隶属于 FRRouting 官方项目。
源码来源和分发说明见 [许可审计](docs/LICENSE_AUDIT.md)。

历史验收报告、抓包和原始日志见 [验收记录索引](docs/VALIDATION.md)。
