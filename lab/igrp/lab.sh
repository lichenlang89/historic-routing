#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# IGRP 双路由器实验（Podman）。两台隔离容器，各自跑 zebra + igrpd，
# 在互联段 10.99.0.0/24（A 类主网络 10.0.0.0/8 的子网）上以广播方式
# 交换 IGRP（IP 协议号 9）。拓扑与 interior/system 分类预期见
# lab.env.example 头部注释。
#
# 依赖：podman；含 igrpd 的安装前缀（zebra/igrpd/vtysh/libfrr 同一次
#      构建）；由同目录 Containerfile 构建的镜像。
#
# 只操作本实验创建的资源（容器 ${LAB_NAME_PREFIX}1/2、网络 $LAB_NET），
# 名字与网段都与 lab/egp 独立，不触碰宿主机其它容器、网络或系统 FRR。
set -Eeuo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 参数：先取 lab.env.example 的默认值，再用 lab.env 覆盖（lab.env 可以只写要改的项）
ENV_DEFAULTS="$HERE/lab.env.example"
[ -f "$ENV_DEFAULTS" ] || { echo "缺少 $ENV_DEFAULTS" >&2; exit 1; }
# shellcheck disable=SC1090
. "$ENV_DEFAULTS"
if [ -f "$HERE/lab.env" ]; then
	ENV_FILE="$HERE/lab.env"
	# shellcheck disable=SC1090
	. "$ENV_FILE"
else
	ENV_FILE="$ENV_DEFAULTS"
fi

R1="${LAB_NAME_PREFIX}1"
R2="${LAB_NAME_PREFIX}2"
LOG_DIR="$LAB_RUNDIR/logs"

log()  { printf '[%s] %-5s %s\n' "$(date -u +%H:%M:%SZ)" lab "$*"; }
die()  { printf '[%s] %-5s FAIL %s\n' "$(date -u +%H:%M:%SZ)" lab "$*" >&2; exit 1; }

usage() {
	cat <<EOF
用法: $0 <命令>

  build            用 lab/igrp/${LAB_CONTAINERFILE} 构建实验镜像 $LAB_IMAGE
  up               预检 + 创建网络/容器 + 启动 zebra/igrpd（等待邻居出现）
  status           显示两个路由器的 igrpd 邻居/路由、zebra 的 IGRP 路由、内核路由
  vty N            进入路由器 N（1|2）的 vtysh
  exec N -- CMD..  在路由器 N 的容器里执行命令
  test             跑集成测试（test_lab.py）
  down             删除本实验的容器与网络（只删本实验的；幂等）
  env              打印当前生效的参数（不含任何凭据）

参数文件: $ENV_FILE
EOF
}

# ---------- 安全：只允许操作本实验的资源 ----------
ipv4_ok() {
	[ "$(printf '%s' "$1" | grep -cE '^([0-9]{1,3}\.){3}[0-9]{1,3}$')" = 1 ] || return 1
	local o
	for o in $(printf '%s' "$1" | tr '.' ' '); do
		[ "$((10#$o))" -le 255 ] || return 1
	done
	return 0
}

cidr_ok() {
	[[ "$1" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}/[0-9]{1,2}$ ]] || return 1
	ipv4_ok "${1%/*}" || return 1
	[ "${1##*/}" -le 32 ] || return 1
	return 0
}

abs_path_ok() {
	case "$1" in
		/) return 1 ;;
		/*) ;;
		*) return 1 ;;
	esac
	return 0
}

# 参数白名单校验：拒绝空值、非法字符、危险路径（每个命令入口都会调）
check_params() {
	[ -n "${LAB_IMAGE:-}" ] && [[ "$LAB_IMAGE" =~ ^[A-Za-z0-9._/:@-]+$ ]] \
		|| die "LAB_IMAGE 非法: '${LAB_IMAGE:-}'"
	[[ "${LAB_NAME_PREFIX:-}" =~ ^[a-z0-9][a-z0-9-]*$ ]] \
		|| die "LAB_NAME_PREFIX 只允许 [a-z0-9-] 且不能以 - 开头: '${LAB_NAME_PREFIX:-}'"
	[[ "${LAB_NET:-}" =~ ^[A-Za-z0-9][A-Za-z0-9_.-]*$ ]] \
		|| die "LAB_NET 非法（这会作为 podman 网络名）: '${LAB_NET:-}'"
	cidr_ok "${LAB_SUBNET:-}" || die "LAB_SUBNET 不是 CIDR: '${LAB_SUBNET:-}'"
	ipv4_ok "${LAB_IP1:-}" || die "LAB_IP1 不是合法 IPv4: '${LAB_IP1:-}'"
	ipv4_ok "${LAB_IP2:-}" || die "LAB_IP2 不是合法 IPv4: '${LAB_IP2:-}'"
	[ "$LAB_IP1" != "$LAB_IP2" ] || die "LAB_IP1 与 LAB_IP2 不能相同: $LAB_IP1"
	abs_path_ok "${LAB_PREFIX:-}" || die "LAB_PREFIX 必须是绝对路径且不是 /: '${LAB_PREFIX:-}'"
	abs_path_ok "${LAB_MOUNT:-}"  || die "LAB_MOUNT 必须是绝对路径且不是 /: '${LAB_MOUNT:-}'"
	abs_path_ok "${LAB_RUNDIR:-}" || die "LAB_RUNDIR 必须是绝对路径且不是 /: '${LAB_RUNDIR:-}'"
	ipv4_ok "${LAB_MAJOR_NET:-}" || die "LAB_MAJOR_NET 不是合法 IPv4: '${LAB_MAJOR_NET:-}'"
	ipv4_ok "${LAB_SYS_NET1:-}" || die "LAB_SYS_NET1 不是合法 IPv4: '${LAB_SYS_NET1:-}'"
	ipv4_ok "${LAB_SYS_NET2:-}" || die "LAB_SYS_NET2 不是合法 IPv4: '${LAB_SYS_NET2:-}'"
	local c
	for c in "${LAB_SYS_HOST1:-}" "${LAB_SYS_HOST2:-}" \
			"${LAB_INT_HOST1:-}" "${LAB_INT_HOST2:-}" \
			"${LAB_INT_NET1:-}" "${LAB_INT_NET2:-}"; do
		cidr_ok "$c" || die "stub 地址/前缀不是 CIDR: '$c'"
	done
	[[ "${LAB_AS:-}" =~ ^[0-9]+$ ]] && [ "$LAB_AS" -ge 1 ] && [ "$LAB_AS" -le 65535 ] \
		|| die "LAB_AS 必须是 1..65535: '${LAB_AS:-}'"
	[[ "${LAB_TIMERS:-}" =~ ^[0-9]+\ [0-9]+\ [0-9]+\ [0-9]+$ ]] \
		|| die "LAB_TIMERS 需形如 '2 6 7 14'（update invalid holddown flush）: '${LAB_TIMERS:-}'"
	return 0
}

assert_our_container() {
	case "$1" in
		"$R1"|"$R2") ;;
		*) die "拒绝操作非本实验容器: $1" ;;
	esac
}
assert_our_network() {
	[ "$1" = "$LAB_NET" ] || die "拒绝操作非本实验网络: $1"
}

# vty/exec 的 N 既接受 1|2，也接受完整容器名；其余一律拒绝。
router_name() {
	case "$1" in
		1) printf '%s' "$R1" ;;
		2) printf '%s' "$R2" ;;
		"$R1"|"$R2") printf '%s' "$1" ;;
		*) die "路由器编号只能是 1|2（或本实验容器名）: $1" ;;
	esac
}

# ---------- 预检 ----------
need_podman() {
	command -v podman >/dev/null 2>&1 || die "找不到 podman"
	podman info >/dev/null 2>&1 || die "podman 不可用（podman info 失败）"
}

check_prefix() {
	local f
	for f in sbin/igrpd sbin/zebra bin/vtysh; do
		[ -x "$LAB_PREFIX/$f" ] || die "缺少 $LAB_PREFIX/$f（先构建含 igrpd 的前缀，并设置 LAB_PREFIX）"
	done
	find "$LAB_PREFIX" -maxdepth 3 -name 'libfrr.so.0' -print -quit 2>/dev/null | grep -q . \
		|| die "缺少 $LAB_PREFIX 下的 libfrr.so.0"
	# zebra 启动时要 mkdir $(localstatedir)/lib/frr 与 $(runstatedir)/frr；
	# 前缀是只读挂载，所以这两个目录必须是"挂载点"：先在宿主侧建空目录，
	# 容器里再用 tmpfs 盖住（见 podman run 的 --tmpfs）。
	mkdir -p "$LAB_PREFIX/var" "$LAB_PREFIX/run"
	log "安装前缀: $LAB_PREFIX（igrpd/zebra/vtysh/libfrr 均存在，var/run 挂载点已就绪）"
}

check_image() {
	podman image exists "$LAB_IMAGE" || die "镜像 $LAB_IMAGE 不存在，先执行: $0 build"
	log "实验镜像: $LAB_IMAGE"
}

check_conflicts() {
	podman container exists "$R1" && die "容器 $R1 已存在；先执行 $0 down，或改 LAB_NAME_PREFIX"
	podman container exists "$R2" && die "容器 $R2 已存在；先执行 $0 down，或改 LAB_NAME_PREFIX"
	podman network exists "$LAB_NET" && die "网络 $LAB_NET 已存在；先执行 $0 down，或改 LAB_NET"
	log "资源名无冲突: $R1 / $R2 / $LAB_NET"
}

# 一次性探针：libfrr 必须来自挂载的前缀；容器必须具备 NET_ADMIN / NET_RAW
probe_container() {
	local out
	out="$(podman run --rm \
		--cap-add NET_ADMIN --cap-add NET_RAW \
		--security-opt label=disable \
		-v "$LAB_PREFIX:$LAB_MOUNT:ro" \
		"$LAB_IMAGE" sh -ec '
			# libfrr 必须解析到挂载前缀里的 lib（RUNPATH=$ORIGIN/../lib 时 ldd 会显示
			# /build/prefix/sbin/../lib，所以这里按"落在 /build/prefix 之下且文件名正确"判断）
			line=$(ldd /build/prefix/sbin/igrpd 2>/dev/null | grep libfrr.so.0)
			case "$line" in
				*"=> /build/prefix/"*) : ;;
				*) echo LIBFRR_NOT_FROM_PREFIX; exit 3 ;;
			esac
			ip link add hrtest0 type dummy 2>/dev/null || { echo NO_NET_ADMIN; exit 4; }
			ip link del hrtest0
			python3 -c "import socket; s=socket.socket(socket.AF_INET, socket.SOCK_RAW, 9); s.close()" 2>/dev/null \
				|| { echo NO_NET_RAW; exit 5; }
			echo PROBE_OK
		' 2>&1)" || die "预检探针失败: $out"
	case "$out" in
		*PROBE_OK*) log "探针通过: libfrr 来自挂载前缀；具备 NET_ADMIN + NET_RAW" ;;
		*) die "预检探针异常输出: $out" ;;
	esac
}

# ---------- 容器内动作 ----------
vty() {
	local n="$1"; shift
	podman exec "$n" /build/prefix/bin/vtysh --vty_socket /tmp/run "$@"
}

start_daemon() {
	local name="$1" d="$2"
	# 启动输出（含 privs/路径错误）留在容器内 /tmp/igrp/<daemon>.start.log
	podman exec "$name" sh -c "/build/prefix/sbin/$d -d -u root -g root \
		-f /tmp/igrp/$d.conf -i /tmp/run/$d.pid -z /tmp/run/zserv.api --vty_socket /tmp/run \
		>>/tmp/igrp/$d.start.log 2>&1" >/dev/null 2>&1 || true
}

setup_router() {
	local idx="$1" name="$2" sys_net="$3" sys_host="$4" int_host="$5"
	log "[$name] AS $LAB_AS 主网络 $LAB_MAJOR_NET（eth0+stub1=$int_host） system $sys_net（stub0=$sys_host）"
	podman exec "$name" sh -ec "
		mkdir -p /tmp/run /tmp/igrp
		ip link show stub0 >/dev/null 2>&1 || ip link add stub0 type dummy
		ip link set stub0 up
		ip addr replace $sys_host dev stub0
		ip link show stub1 >/dev/null 2>&1 || ip link add stub1 type dummy
		ip link set stub1 up
		ip addr replace $int_host dev stub1
		printf 'hostname igrp-r$idx\nlog file /tmp/igrp/zebra.log\n' > /tmp/igrp/zebra.conf
		printf 'hostname igrp-r$idx\nlog file /tmp/igrp/igrpd.log\nigrp local-as $LAB_AS\nigrp timers $LAB_TIMERS\nigrp metric weights 1 0 1 0 0\nigrp network $LAB_MAJOR_NET\nigrp network $sys_net\n' > /tmp/igrp/igrpd.conf
	" >/dev/null
	start_daemon "$name" zebra
	sleep 2
	start_daemon "$name" igrpd
}

# IGRP 没有显式邻居配置：邻居靠广播 update/request 发现。两端
# show ip igrp neighbors 里都出现对端互联地址即视为邻接成立。
neighbors_up() {
	vty "$R1" -d zebra -c 'show version' >/dev/null 2>&1 &&
	vty "$R2" -d zebra -c 'show version' >/dev/null 2>&1 &&
	vty "$R1" -d igrpd -c 'show ip igrp neighbors' 2>/dev/null | grep -q "$LAB_IP2" &&
	vty "$R2" -d igrpd -c 'show ip igrp neighbors' 2>/dev/null | grep -q "$LAB_IP1"
}

wait_neighbors() {
	local i
	for i in $(seq 1 60); do
		if neighbors_up; then
			log "两端均已发现 IGRP 邻居（约 ${i}s）"
			return 0
		fi
		sleep 1
	done
	return 1
}

# ---------- 命令 ----------
cmd_build() {
	need_podman
	[ -f "$HERE/$LAB_CONTAINERFILE" ] || die "找不到 $HERE/$LAB_CONTAINERFILE"
	log "构建镜像 $LAB_IMAGE（基础镜像 $LAB_BASE_IMAGE）"
	podman build --build-arg BASE_IMAGE="$LAB_BASE_IMAGE" \
		-t "$LAB_IMAGE" -f "$HERE/$LAB_CONTAINERFILE" "$HERE" || die "镜像构建失败"
	log "镜像构建完成: $LAB_IMAGE"
}

cmd_up() {
	need_podman
	check_image
	check_prefix
	check_conflicts
	probe_container

	# 从这里开始会创建资源：中途失败要提示怎么清理，避免留下半成品
	trap 'printf "[%s] lab   WARN  up 未完成；执行 %s down 清理已创建的网络/容器\n" "$(date -u +%H:%M:%SZ)" "$0" >&2' ERR

	mkdir -p "$LOG_DIR"
	log "创建实验网络 $LAB_NET（$LAB_SUBNET）"
	podman network create "$LAB_NET" --subnet "$LAB_SUBNET" >/dev/null

	local idx name ip
	for idx in 1 2; do
		name="${LAB_NAME_PREFIX}${idx}"
		if [ "$idx" = 1 ]; then ip="$LAB_IP1"; else ip="$LAB_IP2"; fi
		log "创建容器 $name（$ip）"
		# --init：容器 PID 1 用 podman 的 init 回收子进程，否则被杀掉的 daemon
		# 会以僵尸状态长期留在进程表，使"进程是否在运行"的判定失真。
		podman run -d --init --name "$name" \
			--network "$LAB_NET" --ip "$ip" \
			--cap-add NET_ADMIN --cap-add NET_RAW --cap-add SYS_ADMIN \
			--security-opt label=disable \
			-v "$LAB_PREFIX:$LAB_MOUNT:ro" \
			--tmpfs "$LAB_MOUNT/var:rw,mode=1777" \
			--tmpfs "$LAB_MOUNT/run:rw,mode=1777" \
			"$LAB_IMAGE" >/dev/null
	done

	setup_router 1 "$R1" "$LAB_SYS_NET1" "$LAB_SYS_HOST1" "$LAB_INT_HOST1"
	setup_router 2 "$R2" "$LAB_SYS_NET2" "$LAB_SYS_HOST2" "$LAB_INT_HOST2"

	if wait_neighbors; then
		trap - ERR
		log "实验就绪：$0 status / $0 test / $0 vty 1"
	else
		cmd_status || true
		for n in "$R1" "$R2"; do
			for d in zebra igrpd; do
				echo "--- $n /tmp/igrp/$d.start.log"
				podman exec "$n" sh -c "cat /tmp/igrp/$d.start.log 2>/dev/null | tail -10" || true
			done
		done
		die "60 秒内未就绪（邻居未出现或 zebra vty 不可用）"
	fi
}

cmd_status() {
	local n
	for n in "$R1" "$R2"; do
		echo "=============== $n"
		echo "--- 进程"
		podman exec "$n" sh -c 'ps -eo pid,comm | grep -E "zebra|igrpd" | grep -v grep' 2>/dev/null || echo "(无)"
		echo "--- igrpd 邻居"
		vty "$n" -d igrpd -c 'show ip igrp neighbors' 2>/dev/null || echo "(查询失败)"
		echo "--- igrpd 邻居详情"
		vty "$n" -d igrpd -c 'show ip igrp neighbors detail' 2>/dev/null || echo "(查询失败)"
		echo "--- igrpd 路由"
		vty "$n" -d igrpd -c 'show ip igrp routes' 2>/dev/null || echo "(查询失败)"
		echo "--- zebra 的 IGRP 路由（协议名选择器）"
		vty "$n" -d zebra -c 'show ip route igrp' 2>/dev/null || echo "(查询失败)"
		echo "--- zebra 的 IGRP 路由（文本视角，'J' 前缀即 IGRP）"
		vty "$n" -d zebra -c 'show ip route' 2>/dev/null | grep -E "^J" || echo "(无 IGRP 路由)"
		echo "--- 内核路由（stub / 互联段）"
		podman exec "$n" ip -4 route 2>/dev/null | grep -E "10\.|172\.16|192\.168" || echo "(无)"
	done
}

cmd_vty() {
	local n
	n="$(router_name "${1:?用法: $0 vty 1|2}")"
	assert_our_container "$n"
	exec podman exec -it "$n" /build/prefix/bin/vtysh --vty_socket /tmp/run
}

cmd_exec() {
	local n
	n="$(router_name "${1:?用法: $0 exec 1|2 -- CMD...}")"
	shift
	[ "${1:-}" = "--" ] && shift
	assert_our_container "$n"
	podman exec "$n" "$@"
}

cmd_test() {
	need_podman
	podman container exists "$R1" || die "实验未启动（$R1 不存在）；先执行 $0 up"
	podman container exists "$R2" || die "实验未启动（$R2 不存在）；先执行 $0 up"
	mkdir -p "$LOG_DIR"
	# 把参数显式导出给 test_lab.py（唯一来源仍是 lab.env / lab.env.example）
	export LAB_MOUNT LAB_PREFIX LAB_NAME_PREFIX LAB_R1="$R1" LAB_R2="$R2" \
		LAB_IP1 LAB_IP2 LAB_AS LAB_TIMERS LAB_MAJOR_NET \
		LAB_SYS_NET1 LAB_SYS_HOST1 LAB_SYS_NET2 LAB_SYS_HOST2 \
		LAB_INT_HOST1 LAB_INT_NET1 LAB_INT_HOST2 LAB_INT_NET2 \
		LAB_RUNDIR LAB_ENV_FILE="$ENV_FILE"
	python3 "$HERE/test_lab.py"
}

cmd_down() {
	need_podman
	local n
	for n in "$R1" "$R2"; do
		assert_our_container "$n"
		if podman container exists "$n"; then
			log "删除容器 $n"
			podman rm -f "$n" >/dev/null
		else
			log "容器 $n 不存在，跳过"
		fi
	done
	assert_our_network "$LAB_NET"
	if podman network exists "$LAB_NET"; then
		log "删除网络 $LAB_NET"
		podman network rm "$LAB_NET" >/dev/null
	else
		log "网络 $LAB_NET 不存在，跳过"
	fi
	# 实验会在安装前缀里建 var/ run/ 两个 tmpfs 挂载点；若它们是空的就收掉
	# （rmdir 只删空目录，非空自动跳过）。注意与 EGP 实验共用同一前缀时，
	# 对方仍在运行则目录非空、不会被误删。
	rmdir "$LAB_PREFIX/run" "$LAB_PREFIX/var" 2>/dev/null || true
	log "清理完成（本实验资源已全部移除）"
}

cmd_env() {
	echo "参数文件: $ENV_FILE"
	echo "LAB_IMAGE=$LAB_IMAGE  BASE=$LAB_BASE_IMAGE"
	echo "LAB_PREFIX=$LAB_PREFIX  LAB_MOUNT=$LAB_MOUNT"
	echo "LAB_NET=$LAB_NET  LAB_SUBNET=$LAB_SUBNET"
	echo "容器: $R1=$LAB_IP1  $R2=$LAB_IP2"
	echo "AS: $LAB_AS（两端相同）  timers=${LAB_TIMERS}（update invalid holddown flush）"
	echo "主网络: $LAB_MAJOR_NET  interior: $LAB_INT_HOST1 / $LAB_INT_HOST2"
	echo "system: $LAB_SYS_NET1($LAB_SYS_HOST1)  $LAB_SYS_NET2($LAB_SYS_HOST2)"
	echo "LAB_RUNDIR=$LAB_RUNDIR"
	# 软校验：env 只报告，不因为参数非法而拒绝打印（方便排查）
	if ( check_params ) >/dev/null 2>&1; then
		echo "参数校验: OK"
	else
		echo "参数校验: 有非法项（其它命令会拒绝执行）"
	fi
}

cmd="${1:-}"
[ $# -gt 0 ] && shift
case "$cmd" in
	build)  check_params; cmd_build ;;
	up)     check_params; cmd_up ;;
	status) check_params; cmd_status ;;
	vty)    check_params; cmd_vty "$@" ;;
	exec)   check_params; cmd_exec "$@" ;;
	test)   check_params; cmd_test ;;
	down)   check_params; cmd_down ;;
	env)    cmd_env ;;
	''|-h|--help|help) usage ;;
	*) usage; die "未知命令: $cmd" ;;
esac
