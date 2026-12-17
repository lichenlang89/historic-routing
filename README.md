# historic-routing

在现代 Linux 上重现历史路由协议，观察邻居建立、路由交换和实际转发。
基于 FRRouting：协议 daemon 负责通信，通过 Zebra 将学到的路由写入内核，
由 `vtysh` 提供配置和查询。适合协议学习、抓包分析和隔离网络实验。

当前发布版：[v0.1.1（预发布版）](https://github.com/lichenlang89/historic-routing/releases/tag/v0.1.1)，
提供 RPM、DEB 和包含 FRR 离线镜像的源码包。`main` 含 v0.1.1 之后未发布的改动
（见 [CHANGELOG 的 Unreleased](CHANGELOG.md#unreleased)），下文标注「未发布」的内容
不在 v0.1.1 安装包中。

## 协议

| 协议 | 规范 | 状态 |
| --- | --- | --- |
| EGP | [RFC 904](https://www.rfc-editor.org/rfc/rfc904.html) | 实验性 stub gateway：邻居、路由交换、转发已验证 |
| IGRP | Hedrick *An Introduction to IGRP*（无 RFC） | 实验实现，未发布；安装包不含 `igrpd` |
| GGP | [RFC 823](https://www.rfc-editor.org/rfc/rfc823.html) | 计划中 |
| HELLO | [RFC 891](https://www.rfc-editor.org/rfc/rfc891.html) | 计划中 |

- EGP：IPv4 协议号 8，路由显示码 `G`，管理距离 140。有类 IPv4、默认 VRF、
  最多 16 个邻居；不支持 CIDR、IPv6、认证和 core gateway。
  配置见 [protocols/egp](protocols/egp/README.md)，行为边界见
  [忠实度矩阵](docs/FIDELITY.md)。
- IGRP：IPv4 协议号 9，显示码 `J`（`I` 已被 FRR 的 IS-IS 占用），管理距离 141
  （Cisco 原生 100）。有类距离向量、广播发现邻居、复合度量、variance 固定 1、
  无认证，未与 Cisco IOS 互通验证。配置与限制见
  [protocols/igrp](protocols/igrp/README.md)，实验见 [lab/igrp](lab/igrp/)。

## 安装（v0.1.1）

从[发布页](https://github.com/lichenlang89/historic-routing/releases/tag/v0.1.1)
下载 `historic-routing-runtime` 与 `historic-routing-egp`，两个包一起安装：

```sh
# Debian 13 / amd64
sudo apt install ./historic-routing-runtime_0.1.1-1_amd64.deb \
                 ./historic-routing-egp_0.1.1-1_amd64.deb
# RHEL 10.1 / x86_64
sudo dnf install ./historic-routing-runtime-0.1.1-1.el10.x86_64.rpm \
                 ./historic-routing-egp-0.1.1-1.el10.x86_64.rpm
```

安装在 `/opt/historic-routing/27f287be9/`，systemd 服务默认不启动：

```sh
sudo systemctl start historic-routing-zebra.service historic-routing-egpd.service
sudo /opt/historic-routing/27f287be9/bin/vtysh
```

`show ip egp neighbors [detail]`、`show ip route [egp]` 查看状态；
配置示例见 [EGP 配置说明](protocols/egp/README.md#configuration)。
安装、升级、卸载与 reload 细节见 [v0.1.1 发行说明](docs/RELEASE_NOTES_v0.1.1.md)。

> Zebra 会修改所在网络命名空间的内核路由。请在实验机上运行，不要与系统 FRR
> 的 Zebra 同时管理同一张路由表；`egpd`、`zebra`、`libfrr`、`vtysh` 必须来自
> 同一次构建。

## 双路由器实验

两台隔离 Podman 容器各运行 `zebra + egpd`，覆盖邻居建立、双向路由学习、
UDP 转发、撤路和重启恢复。需 rootful Podman 与 Python 3：

```sh
git clone https://github.com/lichenlang89/historic-routing.git
cd historic-routing/lab/egp
export LAB_PREFIX=/opt/historic-routing/27f287be9
./lab.sh build && ./lab.sh up && ./lab.sh status
./lab.sh vty 1       # 进入第一台路由器；exit 退出
./lab.sh test
./lab.sh down
```

参数与权限边界见 [实验手册](lab/README.md) 和
[实验环境说明](docs/LAB_SAFETY.md)。

## 从源码构建

构建脚本获取[固定的 FRR 提交](patches/frr/BASELINE)、应用补丁后一起编译；
需 FRR 的 Linux 构建依赖与 Python `pytest`、`pytest-xdist`：

```sh
./scripts/build.sh --jobs 4
./scripts/verify.sh --all --build-root "$PWD/build"   # 统一验证入口
```

产物在 `build/prefix/`。选项、离线构建与打包见
[构建脚本说明](scripts/README.md) 和
[发行说明](docs/RELEASE_NOTES_v0.1.1.md#从源码构建)。

## 验证与限制

- EGP 已与 GateD 3.6 双向互通验收，并完成丢包、延迟/乱序与 1→16 邻居
  扩容验收；边界与证据见 [验收记录](docs/VALIDATION.md)。
- RPM/DEB 已在 RHEL 10.1 x86_64 与 Debian 13 amd64 验证安装、起停、
  升级/回退与卸载；RHEL 依赖来自 CentOS Stream 10 + EPEL，非 RHEL 订阅源。
- 实验项目，不建议部署到生产网络。

## 目录

| 路径 | 内容 |
| --- | --- |
| [protocols/](protocols/egp/) | 各协议 daemon、编解码与单元测试（egp / igrp） |
| [patches/frr/](patches/frr/) | FRR 固定基线与集成补丁 |
| [scripts/](scripts/) | 构建、验证、打包脚本 |
| [lab/](lab/) | 双路由器容器实验 |
| [wireshark/](wireshark/) | EGP / IGRP Lua 报文解析器 |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 协议如何接入 FRR |
| [docs/ADD_A_PROTOCOL.md](docs/ADD_A_PROTOCOL.md) | 新增协议的登记与接入步骤 |
| [docs/FIDELITY.md](docs/FIDELITY.md) | 与规范的偏差和实现范围 |
| [AGENTS.md](AGENTS.md) | AI 协作边界与验证流程 |
| [CHANGELOG.md](CHANGELOG.md) | 版本记录 |

## 许可

[GPL-2.0-or-later](LICENSE)。独立维护，不隶属于 FRRouting 官方项目；
来源与分发说明见 [许可审计](docs/LICENSE_AUDIT.md)。
