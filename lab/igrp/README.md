# lab/igrp — IGRP 双路由器实验

两台隔离的 Podman 容器，各自运行 `zebra` + `igrpd`，在互联段
`10.99.0.0/24` 上以广播方式用 **IPv4 协议号 9** 交换 IGRP。资源名、
网段、镜像与 [lab/egp](../egp/) 完全独立，两套实验可以并行运行；
清理只作用于本实验自己的容器与网络。

> 状态：本目录随 IGRP 实现一同加入。脚本已做静态检查
> （`bash -n`、`python3 -m py_compile`）；容器实跑结果以 CI / 协调者
> 在具备 rootful Podman 与匹配安装前缀的环境中的验证为准，
> 见 [docs/FIDELITY.md](../../docs/FIDELITY.md) 的 IGRP 验证状态。

## 拓扑与有类分类

IGRP 是有类协议：同一条路由在不同接口发出时归 interior / system /
exterior 哪一段，取决于它与发出接口主网络的关系。拓扑专门让三类
可区分（exterior 只用于被标记为默认网络的路由，本实验不产生）：

```text
        stub0 172.16.0.1/16              stub0 192.168.1.1/24
        stub1 10.1.0.1/24                stub1 10.2.0.1/24
   ┌──────────────┐  10.99.0.0/24  ┌──────────────┐
   │ igrp-lab-r1  ├────────────────┤ igrp-lab-r2  │
   │ eth0 .1      │  IGRP 广播     │ eth0 .2      │
   └──────────────┘                └──────────────┘
   AS 100（两端相同）                AS 100
```

| 路由 | 分类 | 线上 3 字节 | 对端期望学到 |
| --- | --- | --- | --- |
| r1 的 `10.1.0.0/24`（stub1） | interior：与 eth0 同属主网络 `10.0.0.0/8` 的子网 | 后 3 字节 `1.0.0`，首字节由源地址补 | `10.1.0.0/24`（按接收接口掩码装表） |
| r2 的 `10.2.0.0/24`（stub1） | interior | 后 3 字节 `2.0.0` | `10.2.0.0/24` |
| r1 的 `172.16.0.0/16`（stub0） | system：独立 B 类主网络 | 前 3 字节 `172.16.0`，尾补零 | `172.16.0.0/16` |
| r2 的 `192.168.1.0/24`（stub0） | system：独立 C 类主网络 | 前 3 字节 `192.168.1`，尾补零 | `192.168.1.0/24` |

配置上 `igrp network 10.0.0.0` 同时启用 eth0 与 stub1（同属 `10/8`），
再各加一条 system 主网络启用 stub0。两端 `local-as` 必须相同——
IGRP 的 AS 是进程域编号，这与 EGP 两端 AS 不同恰好相反。

## 前置条件

| 依赖 | 说明 |
| --- | --- |
| `podman` | rootful；容器需要 `NET_ADMIN`、`NET_RAW`、`SYS_ADMIN`（理由同 [lab/README.md](../README.md)） |
| 安装前缀 | 含 `sbin/{igrpd,zebra}`、`bin/vtysh`、`lib/libfrr.so*`，且来自同一次构建；用 `LAB_PREFIX` 指向它 |
| 实验镜像 | 由本目录 `Containerfile` 从公开基础镜像构建（见下） |
| `python3` | 宿主机上跑 `test_lab.py`（仅用标准库） |

## 快速开始

```sh
cd lab/igrp
export LAB_PREFIX=/path/to/matching/install   # 含 igrpd 的同树前缀
./lab.sh build            # 构建镜像 localhost/historic-routing-lab:igrp
./lab.sh up               # 预检 + 起容器 + 起 daemon（等到邻居出现）
./lab.sh status           # 邻居 / IGRP 路由 / RIB / 内核路由
./lab.sh vty 1            # 进 r1 的 vtysh（exit 退出）
./lab.sh test             # 10 项集成测试 + 收尾校验
./lab.sh down             # 只删本实验的容器与网络（幂等）
```

`cp lab.env.example lab.env` 可以只写要改的项（先加载 example 的默认值，
再用 `lab.env` 覆盖）。`lab.env` 不要提交个人路径或凭据。

实验 timers 为 `2 6 7 14`（update / invalid / holddown / flush，秒），
是协议默认 `90 270 280 630` 的约 1/45 缩放，加快邻居发现与撤路验证。

## 参数（lab.env）

| 键 | 默认 | 说明 |
| --- | --- | --- |
| `LAB_IMAGE` | `localhost/historic-routing-lab:igrp` | 实验镜像名 |
| `LAB_BASE_IMAGE` | `quay.io/centos/centos:stream10` | 公开基础镜像 |
| `LAB_PREFIX` | `/opt/historic-routing/igrp-dev`（占位） | 安装前缀（宿主路径），运行前必须覆盖 |
| `LAB_MOUNT` | `/build/prefix` | 容器内挂载点（固定约定） |
| `LAB_NET` / `LAB_SUBNET` | `igrp-lab-net` / `10.99.0.0/24` | 实验网络（与 EGP 的 `198.18.123.0/24` 不撞） |
| `LAB_NAME_PREFIX` | `igrp-lab-r` | 容器名前缀（实际为 `igrp-lab-r1`/`r2`） |
| `LAB_IP1` / `LAB_IP2` | `10.99.0.1` / `.2` | 两台路由器在互联段的地址 |
| `LAB_AS` | `100` | IGRP AS，两端必须相同 |
| `LAB_TIMERS` | `2 6 7 14` | update/invalid/holddown/flush 秒（实验值） |
| `LAB_MAJOR_NET` | `10.0.0.0` | 互联段与 interior stub 的共同主网络 |
| `LAB_SYS_NET1` / `LAB_SYS_HOST1` | `172.16.0.0` / `172.16.0.1/16` | r1 的 system 主网络与 stub0 地址 |
| `LAB_SYS_NET2` / `LAB_SYS_HOST2` | `192.168.1.0` / `192.168.1.1/24` | r2 同上 |
| `LAB_INT_HOST1` / `LAB_INT_NET1` | `10.1.0.1/24` / `10.1.0.0/24` | r1 的 interior stub 地址与期望前缀 |
| `LAB_INT_HOST2` / `LAB_INT_NET2` | `10.2.0.1/24` / `10.2.0.0/24` | r2 同上 |
| `LAB_RUNDIR` | `/var/tmp/igrp-lab` | 宿主侧日志目录（`logs/test-*.log`） |

## 容器内固定路径（契约，不要随意改）

| 路径 | 用途 |
| --- | --- |
| `/build/prefix` | 宿主安装前缀的只读挂载点；`LD_LIBRARY_PATH` 指向它的 `lib` |
| `/build/prefix/var`、`/build/prefix/run` | 只读前缀上的 **tmpfs**，给 zebra 存状态与 pid/socket 用 |
| `/tmp/igrp/*.conf`、`/tmp/igrp/*.log` | 生成的配置与日志（含 `<daemon>.start.log`） |
| `/tmp/run` | vty socket（`zebra.vty`/`igrpd.vty`）、`zserv.api`、pid 文件 |

容器参数（`--cap-add`、`--init`、只读挂载、tmpfs）的理由与 EGP 实验
相同，见 [lab/README.md](../README.md)「为什么需要这些容器参数」；
差别只是 raw socket 的协议号从 8 换成 9，探针也按 9 验证。

## 安全边界

- 只操作名字精确匹配的资源：容器 `${LAB_NAME_PREFIX}1/2`、网络 `$LAB_NET`；
  `lab.sh` 对名字与全部参数做了白名单校验，删错名字会直接报错退出。
- `up` 前检查同名容器/网络是否已存在，存在就停下并提示 `down`，
  不会覆盖别人的资源；`down` 幂等，资源不存在时逐个跳过。
- 前置探针在一次性容器里验证：`libfrr` 确实解析到挂载前缀、
  `NET_ADMIN` 与 `NET_RAW`（协议号 9）可用。
- 不写宿主机 `/etc`、`/var`、`/run`；实验只存在于容器 netns 内。
  与 EGP 实验共用同一安装前缀时，`down` 只 `rmdir` 空的 `var/`、`run/`
  挂载点，对方仍在运行则目录非空、不会被误删。

## 集成测试（`./lab.sh test`）

| # | 检查 | 判定依据（真实执行，不靠日志字符串） |
| --- | --- | --- |
| 01 | 两个 igrpd 进程正常启动 | 容器内 `ps` 里存在**非僵尸**的 `igrpd` 与 `zebra` |
| 02 | 双方发现邻居（同 AS） | `show ip igrp neighbors` 文本/detail/JSON 均含对端地址 |
| 03 | 双向学习 system 路由 | `show ip route json` 里 `172.16.0.0/16`、`192.168.1.0/24` 为 `protocol=igrp` |
| 04 | 双向学习 interior 路由 | 同上，`10.1.0.0/24`、`10.2.0.0/24` 按 /24 装表（不是 /8） |
| 05 | 类型 J、管理距离 141 | JSON `distance=141`；文本 `J>* <prefix> [141/x]`；`show ip route igrp` 命中 |
| 06 | 内核路由存在 | `ip -j route` 里 4 条路由 `gateway=对端 protocol=zebra` |
| 07 | system Stub 间 ping 双向 | 绑定 stub 源地址 `ping -I`，0% 丢包 |
| 08 | interior Stub 间 ping 双向 | 同上 |
| 09 | `show ip igrp routes` | 文本与 JSON 均含对端 system/interior 网络 |
| 10 | 撤 network 后消失并恢复 | `no igrp network 172.16.0.0` 后对端 RIB/内核消失（毒性通告或老化），重加后恢复 |

第 11 项是**收尾校验**：确认实验已恢复到"双方邻居齐备、双向路由齐备"，
失败也算整体失败。测试在 `finally` 里恢复被撤掉的 network。
