#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""historic-routing / IGRP 双路由器实验的集成测试（10 项 + 收尾校验）。

设计原则（与 lab/egp/test_lab.py 相同）：
  * 每一项都真实执行命令并断言解析后的状态，不依赖"日志里出现 PASS"；
  * 失败保留现场（打印异常与栈），整体退出码非 0；
  * 破坏性操作（撤 network）在 finally 里恢复实验；
  * 参数全部来自环境变量（由 lab.sh 从 lab.env 注入），脚本内无个人路径。

拓扑与有类分类预期见 lab.env.example 头部：互联段 10.99.0.0/24 与
interior stub 10.1.0.0/24、10.2.0.0/24 同属 A 类主网络 10.0.0.0/8，
interior 路由线上只带后 3 字节、接收端按接收接口掩码 /24 装表；
system stub 172.16.0.0/16 与 192.168.1.0/24 是独立有类主网络。

RIB 一律用 `show ip route json` 解析（protocol=="igrp"、distance==141），
文本里再确认显示码 'J'（'I' 已被 IS-IS 占用；Cisco 原生 IGRP 用 'I'）。
`show ip route igrp` 走 proto_redistnum 名字解析，作为独立的第二证据。

由 lab.sh test 调用；也可手动：
  LAB_R1=igrp-lab-r1 LAB_R2=igrp-lab-r2 ... python3 test_lab.py
"""

import json
import os
import re
import subprocess
import sys
import time
import traceback


def e(k, d=""):
    return os.environ.get(k, d)


# ---------------- 参数（lab.sh 注入） ----------------
MOUNT = e("LAB_MOUNT", "/build/prefix")
R1 = e("LAB_R1", "igrp-lab-r1")
R2 = e("LAB_R2", "igrp-lab-r2")
IP1 = e("LAB_IP1", "10.99.0.1")
IP2 = e("LAB_IP2", "10.99.0.2")
AS = e("LAB_AS", "100")
SYS_NET1 = e("LAB_SYS_NET1", "172.16.0.0")
SYS_HOST1 = e("LAB_SYS_HOST1", "172.16.0.1/16")
SYS_NET2 = e("LAB_SYS_NET2", "192.168.1.0")
SYS_HOST2 = e("LAB_SYS_HOST2", "192.168.1.1/24")
INT_HOST1 = e("LAB_INT_HOST1", "10.1.0.1/24")
INT_NET1 = e("LAB_INT_NET1", "10.1.0.0/24")
INT_HOST2 = e("LAB_INT_HOST2", "10.2.0.1/24")
INT_NET2 = e("LAB_INT_NET2", "10.2.0.0/24")
RUNDIR = e("LAB_RUNDIR", "/var/tmp/igrp-lab")

# system 路由的有类前缀：B 类 /16、C 类 /24（由 stub 地址的有类掩码决定）
SYS_CIDR1 = SYS_NET1 + "/16"
SYS_CIDR2 = SYS_NET2 + "/24"
SYS_STUB1 = SYS_HOST1.split("/")[0]
SYS_STUB2 = SYS_HOST2.split("/")[0]
INT_STUB1 = INT_HOST1.split("/")[0]
INT_STUB2 = INT_HOST2.split("/")[0]

LOG_PATH = os.path.join(RUNDIR, "logs", "test-%s.log" % time.strftime("%Y%m%d-%H%M%S"))
OUT = []


def say(msg):
    print(msg, flush=True)
    OUT.append(msg)


# ---------------- 底层执行 ----------------
def sh(*cmd, check=True):
    p = subprocess.run(cmd, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError("命令失败: %s (rc=%d)\nstdout:\n%s\nstderr:\n%s" % (
            " ".join(cmd), p.returncode, p.stdout.strip(), p.stderr.strip()))
    return p.stdout


def rsh(n, *args, check=True):
    return sh("podman", "exec", n, *args, check=check)


def vty(n, daemon, *cmds):
    base = ["podman", "exec", n, MOUNT + "/bin/vtysh", "--vty_socket", "/tmp/run", "-d", daemon]
    for c in cmds:
        base += ["-c", c]
    return sh(*base)


def alive_pids(n, name):
    """容器内名为 name 的**非僵尸**进程 pid 列表（理由见 lab/egp 同名函数）。"""
    out = rsh(n, "sh", "-c",
              "ps -eo pid=,comm=,stat= | awk '$2==\"%s\" && $3 !~ /^Z/ {print $1}'" % name,
              check=False)
    return [x for x in out.split() if x.isdigit()]


def kernel_routes(n):
    raw = rsh(n, "ip", "-j", "-4", "route").strip()
    return json.loads(raw) if raw else []


def has_kernel(n, dst, gw=None, proto=None):
    for r in kernel_routes(n):
        if r.get("dst") != dst:
            continue
        if gw is not None and r.get("gateway") != gw:
            continue
        if proto is not None and r.get("protocol") != proto:
            continue
        return True
    return False


def zebra_rib(n):
    raw = vty(n, "zebra", "show ip route json").strip()
    return json.loads(raw) if raw else {}


def igrp_route(n, prefix):
    """某前缀下 protocol==igrp 的 RIB 条目；没有则 None。"""
    for entry in zebra_rib(n).get(prefix, []):
        if entry.get("protocol") == "igrp":
            return entry
    return None


def zebra_text(n):
    return vty(n, "zebra", "show ip route")


def neighbors(n):
    return vty(n, "igrpd", "show ip igrp neighbors")


def wait(label, pred, timeout=60, interval=1.0):
    start = time.monotonic()
    last = None
    while time.monotonic() - start < timeout:
        try:
            if pred():
                return time.monotonic() - start
        except Exception as exc:
            last = exc
        time.sleep(interval)
    raise AssertionError("%s: %.0fs 内未满足%s" % (
        label, timeout, ("（最后错误: %s）" % last) if last else ""))


def both_neighbors():
    return (IP2 in neighbors(R1)) and (IP1 in neighbors(R2))


def both_routes():
    return (has_kernel(R1, SYS_CIDR2, gw=IP2) and has_kernel(R2, SYS_CIDR1, gw=IP1)
            and has_kernel(R1, INT_NET2, gw=IP2) and has_kernel(R2, INT_NET1, gw=IP1))


def ping(node, src, dst):
    out = rsh(node, "ping", "-c", "3", "-W", "2", "-I", src, dst, check=False)
    if "0% packet loss" not in out:
        raise AssertionError("%s 上 ping -I %s %s 未全通：\n%s" % (node, src, dst, out))
    return "%s->%s 0%% loss" % (src, dst)


# ---------------- 结果收集 ----------------
RESULTS = []


def check(name):
    def deco(fn):
        def wrapper():
            t0 = time.monotonic()
            try:
                evidence = fn()
                RESULTS.append((name, True, evidence, time.monotonic() - t0))
                say("PASS  %-44s %s" % (name, evidence))
            except Exception as exc:
                detail = str(exc) if str(exc) else exc.__class__.__name__
                RESULTS.append((name, False, detail, time.monotonic() - t0))
                say("FAIL  %-44s %s" % (name, detail))
                say(traceback.format_exc().rstrip())
        return wrapper
    return deco


# ---------------- 10 项检查 ----------------
@check("01 两个 igrpd 进程正常启动")
def c01():
    ev = []
    for n in (R1, R2):
        ig = alive_pids(n, "igrpd")
        zb = alive_pids(n, "zebra")
        if not ig or not zb:
            raise AssertionError("%s 存活的 igrpd/zebra 缺失：igrpd=%r zebra=%r（全部进程：%s）"
                                 % (n, ig, zb, rsh(n, "ps", "-eo", "pid,comm,stat")))
        ev.append("%s: igrpd=%s zebra=%s" % (n, ig[0], zb[0]))
    return "; ".join(ev)


@check("02 双方发现 IGRP 邻居（同 AS）")
def c02():
    # IGRP 无显式邻居配置、无邻居状态机：收到对端广播 update/request
    # 且 AS 相同即出现在邻居表。文本与 JSON 两种输出都应含对端地址。
    for who, peer in ((R1, IP2), (R2, IP1)):
        table = neighbors(who)
        if peer not in table:
            raise AssertionError("%s 邻居表里没有 %s：\n%s" % (who, peer, table))
        raw = vty(who, "igrpd", "show ip igrp neighbors json")
        json.loads(raw)  # 必须是合法 JSON，具体字段形状不在此断言
        if peer not in raw:
            raise AssertionError("%s 邻居 JSON 里没有 %s：\n%s" % (who, peer, raw[:600]))
    detail = vty(R1, "igrpd", "show ip igrp neighbors detail")
    if IP2 not in detail:
        raise AssertionError("%s 邻居 detail 里没有 %s：\n%s" % (R1, IP2, detail))
    return "R1 见 %s、R2 见 %s（AS %s，文本/detail/JSON 一致）" % (IP2, IP1, AS)


@check("03 双向学习 system 路由（有类主网络）")
def c03():
    e1, e2 = igrp_route(R1, SYS_CIDR2), igrp_route(R2, SYS_CIDR1)
    if not e1:
        raise AssertionError("%s 的 RIB 里没有 protocol=igrp 的 %s；RIB=%s"
                             % (R1, SYS_CIDR2, json.dumps(zebra_rib(R1))[:600]))
    if not e2:
        raise AssertionError("%s 的 RIB 里没有 protocol=igrp 的 %s" % (R2, SYS_CIDR1))
    return "%s 学到 %s；%s 学到 %s（均为 system 段）" % (R1, SYS_CIDR2, R2, SYS_CIDR1)


@check("04 双向学习 interior 路由（同主网络子网）")
def c04():
    # interior 线上只带后 3 字节；期望按接收接口（eth0 /24）掩码装表，
    # 而不是把 10.2.0.0 装成 A 类 /8。
    e1, e2 = igrp_route(R1, INT_NET2), igrp_route(R2, INT_NET1)
    if not e1:
        raise AssertionError("%s 的 RIB 里没有 protocol=igrp 的 %s；RIB=%s"
                             % (R1, INT_NET2, json.dumps(zebra_rib(R1))[:600]))
    if not e2:
        raise AssertionError("%s 的 RIB 里没有 protocol=igrp 的 %s" % (R2, INT_NET1))
    return "%s 学到 %s；%s 学到 %s（均为 interior 段，/24 装表）" % (
        R1, INT_NET2, R2, INT_NET1)


@check("05 zebra 显示类型 J、管理距离 141")
def c05():
    for who, prefix in ((R1, SYS_CIDR2), (R2, SYS_CIDR1),
                        (R1, INT_NET2), (R2, INT_NET1)):
        entry = igrp_route(who, prefix)
        if not entry:
            raise AssertionError("%s RIB 里找不到 IGRP 条目 %s（见检查 03/04）" % (who, prefix))
        if entry.get("distance") != 141:
            raise AssertionError("%s %s 管理距离不是 141：%r"
                                 % (who, prefix, entry.get("distance")))
    pat = r"^J>\*\s+" + re.escape(SYS_CIDR2) + r"\s+\[(\d+)/(\d+)\]"
    m = re.search(pat, zebra_text(R1), re.M)
    if not m:
        raise AssertionError("文本输出里没有 'J>* %s [141/x]' 行" % SYS_CIDR2)
    # 协议名选择器走 proto_redistnum，和 JSON/文本不是同一条代码路径
    sel = []
    for who, want in ((R1, SYS_CIDR2), (R2, SYS_CIDR1)):
        out = vty(who, "zebra", "show ip route igrp")
        if "Unknown route type" in out:
            raise AssertionError("%s: show ip route igrp 报 Unknown route type：\n%s" % (who, out))
        if want not in out:
            raise AssertionError("%s: show ip route igrp 里没有 %s：\n%s" % (who, want, out))
        sel.append("%s:%s" % (who, want))
    return ("JSON protocol=igrp distance=141（4 条）；文本 R1: J>* %s [%s/%s]；"
            "show ip route igrp 命中 %s" % (SYS_CIDR2, m.group(1), m.group(2), " ".join(sel)))


@check("06 内核路由表存在学习到的路由")
def c06():
    for who, dst, gw in ((R1, SYS_CIDR2, IP2), (R2, SYS_CIDR1, IP1),
                         (R1, INT_NET2, IP2), (R2, INT_NET1, IP1)):
        if not has_kernel(who, dst, gw=gw, proto="zebra"):
            raise AssertionError("%s 内核表没有 %s via %s proto zebra：\n%s"
                                 % (who, dst, gw, rsh(who, "ip", "-4", "route")))
    return "system 与 interior 共 4 条路由均在内核（via 对端，proto zebra）"


@check("07 system Stub 之间 ping 双向")
def c07():
    a = ping(R1, SYS_STUB1, SYS_STUB2)
    b = ping(R2, SYS_STUB2, SYS_STUB1)
    return "%s ; %s" % (a, b)


@check("08 interior Stub 之间 ping 双向")
def c08():
    a = ping(R1, INT_STUB1, INT_STUB2)
    b = ping(R2, INT_STUB2, INT_STUB1)
    return "%s ; %s" % (a, b)


@check("09 show ip igrp routes 列出学到的路由")
def c09():
    for who, wants in ((R1, (SYS_CIDR2, INT_NET2)), (R2, (SYS_CIDR1, INT_NET1))):
        out = vty(who, "igrpd", "show ip igrp routes")
        for want in wants:
            # 前缀可能以有类网络号形式显示（如 172.16.0.0），故只断言网络号
            if want.split("/")[0] not in out:
                raise AssertionError("%s show ip igrp routes 里没有 %s：\n%s"
                                     % (who, want, out))
        raw = vty(who, "igrpd", "show ip igrp routes json")
        json.loads(raw)
        for want in wants:
            if want.split("/")[0] not in raw:
                raise AssertionError("%s show ip igrp routes json 里没有 %s：\n%s"
                                     % (who, want, raw[:600]))
    return "两端 routes 文本/JSON 均含对端 system 与 interior 网络"


@check("10 撤 network 后对端路由消失并恢复")
def c10():
    # 撤掉 r1 的 system 主网络：stub0 不再启用，r1 应以 delay=0xFFFFFF
    # 毒性通告（或停止通告后由 invalid/flush 老化）。实验 timers 为
    # update 2 / invalid 6 / holddown 7 / flush 14，故 60s 内无论走
    # 哪条路径，对端 RIB 与内核都应消失；随后重加 network 应恢复。
    vty(R1, "igrpd", "configure terminal", "no igrp network %s" % SYS_NET1)
    try:
        dt = wait("等待 %s 撤销 %s" % (R2, SYS_CIDR1),
                  lambda: (not has_kernel(R2, SYS_CIDR1))
                  and (igrp_route(R2, SYS_CIDR1) is None),
                  timeout=60)
    finally:
        vty(R1, "igrpd", "configure terminal", "igrp network %s" % SYS_NET1)
    dt2 = wait("等待 %s 恢复 %s" % (R2, SYS_CIDR1),
               lambda: has_kernel(R2, SYS_CIDR1, gw=IP1), timeout=60)
    return "撤 network 后 %.0fs 对端 RIB/内核消失；重加后 %.0fs 恢复" % (dt, dt2)


def final_restore():
    dt = wait("实验恢复", lambda: both_neighbors() and both_routes(), timeout=90)
    return "%.0fs 内双方邻居齐备、system/interior 双向路由齐备" % dt


# ---------------- 主流程 ----------------
def main():
    os.makedirs(os.path.dirname(LOG_PATH), exist_ok=True)
    say("IGRP 双路由器实验集成测试")
    say("  参数: R1=%s(%s)  R2=%s(%s)  AS=%s（两端相同）  前缀=%s"
        % (R1, IP1, R2, IP2, AS, MOUNT))
    say("  system: %s @ %s ; %s @ %s" % (SYS_CIDR1, SYS_HOST1, SYS_CIDR2, SYS_HOST2))
    say("  interior: %s @ %s ; %s @ %s" % (INT_NET1, INT_HOST1, INT_NET2, INT_HOST2))
    say("")

    for fn in (c01, c02, c03, c04, c05, c06, c07, c08, c09, c10):
        fn()

    try:
        ev = final_restore()
        RESULTS.append(("11 实验恢复（收尾校验）", True, ev, 0.0))
        say("PASS  %-44s %s" % ("11 实验恢复（收尾校验）", ev))
    except Exception as exc:
        RESULTS.append(("11 实验恢复（收尾校验）", False, str(exc), 0.0))
        say("FAIL  %-44s %s" % ("11 实验恢复（收尾校验）", exc))

    ok = sum(1 for r in RESULTS if r[1])
    bad = len(RESULTS) - ok
    say("")
    say("汇总: %d 通过 / %d 失败 / 共 %d 项" % (ok, bad, len(RESULTS)))
    for name, passed, detail, dur in RESULTS:
        say("  [%s] %-44s %5.1fs  %s" % ("PASS" if passed else "FAIL", name, dur, detail))

    with open(LOG_PATH, "w", encoding="utf-8") as f:
        f.write("\n".join(OUT) + "\n")
    print("\n日志: %s" % LOG_PATH, flush=True)
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
