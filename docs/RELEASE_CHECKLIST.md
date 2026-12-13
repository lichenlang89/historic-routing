# v0.1.0 发布前验收清单

状态（历史记录）：S6 当时**准备完成，未发布**，不做 tag、不推送、不创建 GitHub Release。
后续实际发布的是 v0.1.1（2026-10-25，仓库唯一的版本 tag；v0.1.0 从未打 tag）。
下文第 1–7 节保留 S6 历史含义；当前门禁状态见文末「后续安装包门禁」更新段与
「下一版发布检查清单」。

## 1. 代码与许可

| 项 | 要求 | 状态 |
| --- | --- | --- |
| `LICENSE` | GPL-2.0 全文（与 FRR 一致） | ✅ 18431 字节，GPL-2.0 |
| 源码 SPDX | `.sh/.py/.c/.h` 均有 `SPDX-License-Identifier: GPL-2.0-or-later` | ✅ 全部具备 |
| 补丁文件 | `patches/frr/000*.patch`（5 个）无 SPDX | ⚠️ 不适用：diff 格式，被修改的 FRR 文件自带 SPDX 与版权头，补丁不改许可 |
| automake 片段 | `protocols/egp/build/egpd.subdir.am` 无 SPDX | ⚠️ 有意保留：为维持"逐字节迁移"证明不变更该文件；许可随仓库 LICENSE |
| 来源声明 | README 说明非 FRR 官方、源码来自 `lichenlang89/frr` fork 的 tag `egp-verified-20261024` | ✅ `README.md`「许可」段 |
| 第三方代码 | 仓库内无第三方二进制/大文件 | ✅ 40 个受版本控制文件，最大 20 KB |

## 2. 敏感信息

| 项 | 要求 | 状态 |
| --- | --- | --- |
| 密码/令牌/私钥 | 无 | ✅ `verify.sh` A5 扫描通过；人工复查无 `ghp_`/`AKIA`/私钥块/`sshpass` |
| 个人路径 | 无 `<用户主页>/...`、无 `/home/<name>` | ✅ 已把 S0 记录中的个人路径改为 `<原始 EGP 工作树>`、`<仓库外备份目录>` |
| 内网 IP | 文档中不出现实验机内网地址 | ✅ 已改为"实验机（RHEL 10.1 …）"；实验网段 `198.18.123.0/24` 是文档化参数，保留 |
| 私有镜像 | 不依赖任何私有仓库镜像 | ✅ 只有 `quay.io/centos/centos:stream10`（公开）与本地构建的 `localhost/historic-routing-lab:egp` |
| SSH 配置 | 仓库内无 ssh config/known_hosts/密钥 | ✅ |
| 日志 | 证据日志只含容器内实验数据 | ✅ `protocols/egp/evidence/lab-test-*.log` |

## 3. 构建与测试（必须来自真实执行）

| 项 | 要求 | 状态 |
| --- | --- | --- |
| 干净目录构建 | 新目录 + 新构建根，从源码构建成功 | ✅ `docs/HISTORY.md` S6 记录 |
| 统一验证 | `scripts/verify.sh --all` 无 FAIL | ✅ 见 S6 执行记录（含 KNOWN-FAIL 的逐条证据） |
| EGP 单元测试 | `egpd/test_packet` 通过 | ✅ B5/B6 |
| 集成测试 | 容器内 13/13 | ✅ C3 |
| 完整 `make check` | 原样保留 rc，逐条证据归档 | ✅ `docs/known-failures.md` |
| 清理 | 实验资源全部清理，无残留 | ✅ C5/C6 |
| 指纹 | `fingerprint.txt` 与 `docs/build-fingerprint-20261024.txt` | ✅ |

## 4. 文档

| 文档 | 要求 | 状态 |
| --- | --- | --- |
| `README.md` | 定位、状态、用法、验证边界（已复现 vs 未验证） | ✅ |
| `docs/FIDELITY.md` | RFC 904 已支持 / 简化 / 未实现 + 验证状态 | ✅ |
| `docs/ARCHITECTURE.md` | 三层结构 + 验证层 + 硬约束 | ✅ |
| `docs/ADD_A_PROTOCOL.md` | 加协议流程 + 最小验收清单 | ✅ |
| `docs/LAB_SAFETY.md` | 八项安全审查 + 最小能力集 + 残余风险 | ✅ |
| `docs/HISTORY.md` | S0–S6 执行记录（含失败与修复） | ✅ |
| `docs/known-failures.md` | 自动生成，逐条失败证据 | ✅ |
| `docs/RELEASE_NOTES_v0.1.0.md` | 版本说明草稿 | ✅ 草稿 |
| `CHANGELOG.md` | Keep a Changelog 格式 | ✅ |

## 5. 发布动作（**本轮不执行**）

按顺序，每步失败即停止：

```sh
# 1) 最终确认
git status                      # 必须干净
./scripts/verify.sh --all --build-root /root/hr-build    # 必须无 FAIL

# 2) 打 tag（annotated，指向发布提交）
git tag -a v0.1.0 -m "historic-routing v0.1.0 — Experimental EGP (RFC 904)"
git show --stat v0.1.0

# 3) 推送（需要维护者明确授权）
git push origin main
git push origin v0.1.0

# 4) GitHub Release
#    - 标题：historic-routing v0.1.0 — Experimental EGP (RFC 904)
#    - 正文：docs/RELEASE_NOTES_v0.1.0.md
#    - 附件：构建根 fingerprint.txt、docs/known-failures.md、实验日志
#    - 勾选 pre-release（0.x 实验版本）
```

## 6. 发布后

- 把 `CHANGELOG.md` 的 `[0.1.0] — 待发布` 改成实际发布日期。
- 在 `docs/HISTORY.md` 追加"发布记录"（tag、提交、验证轮次）。
- 保留本轮验证日志（`<build-root>/logs/`），不要覆盖。

## 7. 已知问题（发布说明里必须出现）

1. 完整 `make check` 14 项失败（逐条证据为 isisd/pimd 缺可执行文件；**未做对照构建**）。
2. S6 历史范围为 RHEL 10.1 x86_64 + podman 5.6；新增安装包/服务/SELinux 的实际范围见下方“后续安装包门禁”，不能从历史证据推断新版 x86 已验收。
3. 实验容器需要 `SYS_ADMIN`（zebra 编译期能力集决定）。
4. 已有 runtime + egp 开发安装包；尚未正式发布，仍保持实验性/预发布定位。

## 后续安装包门禁（2026-10-31 更新）

上文 S6/S8 的状态是历史记录。本轮已完成 RHEL 10.2/aarch64、Debian 13.7/arm64
容器的实际安装 unit reload、成对升级/回退和路由恢复；RHEL Enforcing 下的手动 frr_t
配置也已实测，见[直接证据](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/evidence/package-service-20261031/README.md)。
（2026-10-31 当时状态）仍不发布正式版：需要 SELinux 策略的安装/升级/卸载集成
及目标平台覆盖；x86_64/amd64 本轮由维护者暂缓，Debian 完整宿主内核未测。
历史实现互通、长期丢包/乱序、多邻居压力按独立后续任务推进，Issue #14 保持开放。
上述门禁的后续进展见下方更新段。


## SELinux 包管理集成候选（2026-10-31）

可选 targeted profile 已有 noarch RPM，实现模块/定向标签/vendor drop-in 的安装、
升级/回退与卸载；两台 ARM 主机完成真实包矩阵，RHEL Enforcing 下两个 daemon 为 frr_t。
共享运行目录改由 Zebra 独有，RPM/DEB 的 egpd stop/start 不再丢失活跃 ZAPI socket。
具体产物、首次失败和直接证据见[本轮记录](https://github.com/lichenlang89/historic-routing/blob/50c81b1b7600e88a070ce86456325940fdbf5930/docs/evidence/selinux-package-20261031/README.md)。

这覆盖了本轮选定平台的手动 profile 包管理集成门禁；仍为开发候选，待 PR 审查。
没有声称 x86/完整 Debian 宿主或全部 SELinux 发行版已验收，历史互通/长期压力按 #16
后续推进，#14 保持开放，不自动发布正式版。

## 门禁更新（2026-11，PR #23 / #24 合入后）

- **x86_64/amd64 与完整 Debian 宿主**：已复验。候选源码 `50c81b1` 在
  RHEL 10.1 x86_64 与 Debian 13.7 amd64 独立 KVM（Debian 内核、systemd 为
  PID 1）完成实装、reload、升级/回退/卸载、配置保留与路由恢复；证据见
  [x86 安装包实机验收](evidence/package-x86-20261111/README.md)。
  边界：RHEL 依赖来自 CentOS Stream 10 + EPEL 源，非 RHEL 订阅源；
  升级/回退为同一源码的两个开发包修订。
- **SELinux profile**：可选子包的安装/重装/卸载、策略缺失阻断与 Enforcing 下
  `frr_t` 运行已在 x86_64 复验（证据同上）。
- **历史互通与压力**：GateD 3.6 双向互通、固定种子丢包/延迟/乱序、1→16 邻居
  扩容验收已完成，索引见 [VALIDATION.md](VALIDATION.md)。边界：多邻居对端为
  原始报文 peer；陈旧 Update 只验证接收窗口关闭后的拒收。
- 仍保持实验性/预发布定位；下一版发布前按下方清单执行。

## 下一版发布检查清单

- [ ] 确定版本号并同步各处硬编码（打包脚本、spec、CI 与文档中的版本字符串），
      CHANGELOG 的 Unreleased 段落定版为该版本与日期。
- [ ] 跨发布版本升级复验：用上一发布版（v0.1.1）包与新版候选包在
      RHEL x86_64、Debian amd64 做升级、回退、卸载与配置保留验证
      （此前只验过同源码双修订）。
- [ ] 最终候选包在目标平台实装：记录候选源码与 FRR 基线提交、包版本与
      SHA-256，正常 dnf/apt 依赖解析安装，验证默认不自动启动、显式起停、
      unit reload 与双向路由恢复；SELinux profile 在 Enforcing 下复验 `frr_t`。
- [ ] 发行说明：写明相对上一版的功能/修复、验证范围与边界（软件源、
      未验证平台）、已知问题；与 README 的发布版/main 区分同步更新。
- [ ] 统一验证 `./scripts/verify.sh --all` 无 FAIL（KNOWN-FAIL 逐条核对），
      EGP 快速测试与 lab 回归通过；证据归档并更新 VALIDATION.md 索引。
- [ ] 打 annotated tag、推送、创建 GitHub Release（pre-release），附件含
      包校验和与发行说明；发布后把本清单的完成状态与 tag/提交记录回填。
