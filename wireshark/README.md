# Wireshark 协议解析器

这里保存与守护进程一起维护的 Wireshark Lua 插件。目前提供两个：

| 解析器 | 协议 | IPv4 协议号 | 过滤名 | 规格 |
| --- | --- | --- | --- | --- |
| `egp_dissector.lua` | EGP v2 | **8** | `egp_custom` | [RFC 904](https://www.rfc-editor.org/rfc/rfc904.html) |
| `igrp_dissector.lua` | IGRP | **9** | `igrp_custom` | Hedrick *An Introduction to IGRP*（无 RFC） |

未来的 GGP、HELLO 解析器也放在本目录，目前尚未实现。两个解析器互不依赖，
可以只装需要的那个，也可以同时装。

## 安装

支持目标为启用 Lua 的 Wireshark / TShark **4.0 或更新版本**。
本地已验证 Windows 4.6.9；Linux 的实际版本和测试结果见 CI。

1. 在 Wireshark 的“帮助 → 关于 Wireshark → 文件夹”中找到 **Personal Lua Plugins**。
   也可以运行 `tshark -G folders` 查看；不要误用带版本号的二进制插件目录。
   Windows 默认位置为 `%APPDATA%\Wireshark\plugins`。
2. 将 `egp_dissector.lua` 和/或 `igrp_dissector.lua` 复制到该目录，然后重启 Wireshark。
3. 打开实验抓包，用 `egp_custom` / `igrp_custom` 过滤。协议列表分别显示为 EGP / IGRP。

只需复制 Lua 文件，Python 测试脚本不需要安装。更新时替换原文件；
不要同时安装多个副本，或把已安装的副本再用 `-X lua_script:...` 加载一次。
插件路径和加载规则见 [Wireshark Lua 手册](https://www.wireshark.org/docs/wsdg_html_chunked/wsluarm.html)。

## EGP 字段与边界

| 过滤字段 | 含义 |
| --- | --- |
| `egp_custom.status` | 原始状态字节，保留数值过滤兼容性 |
| `egp_custom.mode` / `egp_custom.cause` | Acquisition 的能力 / 原因，按 Code 区分 |
| `egp_custom.state` | Hello、I-H-U、Poll、Update、Error 的可达状态 |
| `egp_custom.unsolicited` | Update / Error 的最高状态位 |
| `egp_custom.distance` / `egp_custom.network` | 按网关和距离分组的 classful 网络；255 显示为不可达 |
| `egp_custom.bad_header` | Error 引用的原始报文前 12 字节 |
| `egp_custom.checksum_valid` | 对完整捕获的 EGP 载荷校验；捕获被 snaplen 截断时不产生此字段 |
| `egp_custom.warning` | 截断、未知版本等解析提示 |

解析器处理边界检查并提供 Expert Info；它用于观察报文字段，不执行邻居状态机，
也不替代守护进程的接收合法性检查。保留未知值和尾随字节以便排错。

## IGRP 字段与边界

12 字节头（version/opcode 各 4 位、edition、AS、三类路由计数、校验和）
后跟 14 字节向量，按 interior / system / exterior 三段排列。

| 过滤字段 | 含义 |
| --- | --- |
| `igrp_custom.version` / `igrp_custom.opcode` | 版本（应为 1）；opcode 1=Update、2=Request |
| `igrp_custom.edition` / `igrp_custom.asn` | edition 序号 / AS（进程域）编号 |
| `igrp_custom.ninterior` / `nsystem` / `nexterior` | 三段向量计数（完整字段名为 `igrp_custom.nsystem` 等） |
| `igrp_custom.route_type` | 每条向量的分类：`interior` / `system` / `exterior`（生成字段） |
| `igrp_custom.network` | 线上 3 字节网络号；树中附带重构后的地址 |
| `igrp_custom.network_address` | 重构地址（生成字段）：interior 用源 IP 首字节补前、system/exterior 尾补零 |
| `igrp_custom.delay` / `igrp_custom.delay_us` | 延迟原始值（10µs 单位）/ 换算微秒；`0xFFFFFF` 为不可达，此时无 `delay_us` |
| `igrp_custom.unreachable` | delay 是否为 `0xFFFFFF`（毒性通告） |
| `igrp_custom.bandwidth` / `igrp_custom.bandwidth_kbps` | 带宽原始值（缩放倒数 `10^7/kbps`）/ 换算 kbps；原始值为 0 时不换算并给出提示 |
| `igrp_custom.mtu` / `reliability` / `load` / `hop_count` | MTU；reliability/load 为 255 制（树中附百分比）；跳数（完整字段名带 `igrp_custom.` 前缀） |
| `igrp_custom.checksum_valid` | 对完整捕获的 IGRP 载荷校验；捕获被 snaplen 截断时不产生此字段 |
| `igrp_custom.warning` | 截断、未知版本/opcode 等解析提示 |

与 EGP 解析器一样，它只观察报文字段，不执行邻居/路由状态机，
也不替代守护进程的接收合法性检查；未知值和尾随字节保留以便排错。

## 离线回归

要求 Python 3.9+ 和启用 Lua 的 TShark，不需要抓包权限或网络接口：

```sh
python3 wireshark/test_dissector.py --tshark tshark
```

Windows 可以使用 `python wireshark/test_dissector.py --tshark "C:\Program Files\Wireshark\tshark.exe"`，
并按实际安装位置调整路径。脚本同时加载两个解析器，生成临时报文，检查真实的 TShark 字段输出及 Lua 错误。
EGP 覆盖五种 Acquisition Code、可达性、Poll、内外部网关、A/B/C 类网络、距离分组、
Error 引用、坏校验和、抓包截断及逐字节截断 Update；IGRP 覆盖
interior/system/exterior 三段分类与地址重构（interior 首字节取自源 IP）、
Request 空头、毒性向量（delay `0xFFFFFF`）、带宽 kbps 换算与零带宽、
坏校验和、抓包截断、截断头/向量、尾随字节、未知 opcode 与不支持的版本。
可用 `--dissector` / `--igrp-dissector` 分别指定两个 Lua 文件的路径。
测试子进程通过临时 `WIRESHARK_CONFIG_DIR` / `WIRESHARK_PLUGIN_DIR` 隔离已安装插件，
不会改写用户配置或使用个人抓包。

## 分发

`scripts/release-source.sh` 使用 `git archive HEAD`，因此未来源码压缩包会包含本目录。
也可以从准备发布的提交生成独立插件 ZIP，与同一提交的 RPM/DEB 并列上传：

```sh
git archive --format=zip --prefix=historic-routing-wireshark/ \
  --output=historic-routing-wireshark.zip HEAD wireshark LICENSE
sha256sum historic-routing-wireshark.zip
```

请在发布记录中保存实际提交和 SHA256；不要把工作目录中未提交的插件混入发布。
现有 v0.1.0 / v0.1.1 发布附件保持原样。

本目录遵循仓库的 GPL-2.0-or-later 许可。
