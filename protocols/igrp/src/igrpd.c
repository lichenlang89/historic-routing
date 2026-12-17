// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Experimental IGRP daemon (Hedrick, "An Introduction to IGRP", 1991).
 * 有类距离向量：IP 协议 9 广播更新，interior/system/exterior 三段，
 * 复合度量 K1..K5，split horizon 毒性逆转，triggered update，
 * invalid/holddown/flush 老化，跨主网络自动汇总。zebra 拥有 RIB 与
 * 内核路由，本 daemon 只经 ZAPI 下发最优候选（variance=1）。
 * 显示码用 J：Cisco 原生 IGRP 的 I 已被 FRR 的 IS-IS 占用。
 */
#include "igrp_packet.h"
#include "igrp_rate.h"
#include "igrp_route.h"
#include "lib/command.h"
#include "lib/frrevent.h"
#include "lib/if.h"
#include "lib/json.h"
#include "lib/libfrr.h"
#include "lib/log.h"
#include "lib/network.h"
#include "lib/privs.h"
#include "lib/sigevent.h"
#include "lib/version.h"
#include "lib/vrf.h"
#include "lib/zclient.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zebra.h>

#define MAX_IFACES 64
#define MAX_IF_ADDRS 8
#define MAX_NETWORKS 64
#define MAX_IF_CFGS 64
#define MAX_NEIGHBORS 64
#define MAX_DESTS 1024
#define MAX_PATHS 8
#define IGRP_DEFAULT_BANDWIDTH_KBPS 100000U
#define IGRP_DEFAULT_DELAY 10U
#define IGRP_DEFAULT_MTU 1500U
#define IGRP_DISTANCE 141

struct if_addr {
	struct in_addr addr;
	uint8_t prefixlen;
	int family;
};
struct igrp_iface {
	bool used, enabled;
	char name[64];
	uint32_t ifindex;
	uint64_t flags;
	struct if_addr addrs[MAX_IF_ADDRS];
	size_t addr_count;
	struct in_addr primary;
	uint8_t primary_prefixlen;
	int fd;
	struct event *read_event, *trigger_event;
	time_t next_update;
	/* 限速桶按接口计：接收处理 / request 应答 / triggered 发送。 */
	struct igrp_token_bucket rx_bucket, request_bucket, trigger_bucket;
	struct igrp_token_bucket log_bucket;
	unsigned send_fail_suppressed;
	uint32_t updates_tx, updates_rx, requests_tx, requests_rx, dropped;
};
struct if_cfg {
	bool used, bw_set, delay_set;
	char name[64];
	uint32_t bandwidth_kbps, delay;
};
struct neighbor {
	bool used;
	struct in_addr addr;
	uint32_t ifindex;
	char ifname[64];
	uint16_t as;
	uint8_t edition;
	time_t last_seen;
	uint32_t updates_rx;
};
/* 一条学到的路径；delay/bandwidth 等是线上原始向量，度量计算时再叠加
 * 接收接口参数，这样改接口参数/权重只需重算，不必等邻居重发。 */
struct path {
	bool used;
	struct in_addr nexthop;
	uint32_t ifindex;
	uint8_t cls;
	uint32_t delay, bandwidth;
	uint16_t mtu;
	uint8_t reliability, load, hopcount;
	time_t last_refresh;
};
struct dest {
	bool used, unreachable, installed;
	struct in_addr net;
	uint8_t prefixlen;
	time_t last_update, holddown_until;
	uint32_t holddown_metric;
	struct in_addr holddown_source;
	uint32_t holddown_ifindex;
	struct path paths[MAX_PATHS];
	/* 不可达期间毒性通告用的最后向量。 */
	struct path last_path;
	bool has_last_path;
	/* 已下发 zebra 的快照，用于精确撤销。 */
	struct in_addr inst_nexthop;
	uint32_t inst_ifindex, inst_metric;
};
struct conn_snap {
	struct in_addr net;
	uint8_t prefixlen;
};

static struct igrp_iface ifaces[MAX_IFACES];
static struct if_cfg if_cfgs[MAX_IF_CFGS];
static struct neighbor neighbors[MAX_NEIGHBORS];
static struct dest dests[MAX_DESTS];
static struct in_addr networks[MAX_NETWORKS];
static size_t network_count;
static uint16_t local_as;
static unsigned timer_update = IGRP_DEFAULT_UPDATE;
static unsigned timer_invalid = IGRP_DEFAULT_INVALID;
static unsigned timer_holddown = IGRP_DEFAULT_HOLDDOWN;
static unsigned timer_flush = IGRP_DEFAULT_FLUSH;
static struct igrp_weights weights = {1, 0, 1, 0, 0};
static uint8_t edition;
static struct event_loop *master;
static struct event *ticker;
static struct zclient *zc;
static bool shutting_down;
static zebra_capabilities_t caps[] = {ZCAP_NET_RAW};
static struct zebra_privs_t privileges = {
#if defined(FRR_USER) && defined(FRR_GROUP)
    .user = FRR_USER,
    .group = FRR_GROUP,
#endif
#ifdef VTY_GROUP
    .vty_group = VTY_GROUP,
#endif
    .caps_p = caps,
    .cap_num_p = array_size(caps),
};

static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}
static uint32_t prefix_mask(uint8_t prefixlen)
{
	return prefixlen ? 0xFFFFFFFFU << (32 - prefixlen) : 0;
}
static struct in_addr subnet_of(struct in_addr addr, uint8_t prefixlen)
{
	struct in_addr net;

	net.s_addr = htonl(ntohl(addr.s_addr) & prefix_mask(prefixlen));
	return net;
}
static bool addr_in_subnet(struct in_addr addr, struct in_addr base,
                           uint8_t prefixlen)
{
	uint32_t mask = prefix_mask(prefixlen);

	return (ntohl(addr.s_addr) & mask) == (ntohl(base.s_addr) & mask);
}
static struct igrp_iface *iface_by_index(uint32_t ifindex)
{
	size_t i;

	if (!ifindex)
		return NULL;
	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used && ifaces[i].ifindex == ifindex)
			return &ifaces[i];
	return NULL;
}
static struct igrp_iface *iface_by_name(const char *name)
{
	size_t i;

	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used && !strcmp(ifaces[i].name, name))
			return &ifaces[i];
	return NULL;
}
static const char *iface_name(uint32_t ifindex, char *buf, size_t len)
{
	struct igrp_iface *iface = iface_by_index(ifindex);

	if (iface)
		return iface->name;
	snprintf(buf, len, "if%u", ifindex);
	return buf;
}
/* 接口度量参数：配置覆盖优先，缺省 100Mbps / delay 10（100us）。 */
static void iface_params(const struct igrp_iface *iface, uint32_t *bw_kbps,
                         uint32_t *delay)
{
	size_t i;

	*bw_kbps = IGRP_DEFAULT_BANDWIDTH_KBPS;
	*delay = IGRP_DEFAULT_DELAY;
	if (!iface)
		return;
	for (i = 0; i < MAX_IF_CFGS; i++) {
		if (!if_cfgs[i].used || strcmp(if_cfgs[i].name, iface->name))
			continue;
		if (if_cfgs[i].bw_set)
			*bw_kbps = if_cfgs[i].bandwidth_kbps;
		if (if_cfgs[i].delay_set)
			*delay = if_cfgs[i].delay;
		return;
	}
}
static bool is_local_addr(struct in_addr addr)
{
	size_t i, j;

	for (i = 0; i < MAX_IFACES; i++) {
		if (!ifaces[i].used)
			continue;
		for (j = 0; j < ifaces[i].addr_count; j++)
			if (ifaces[i].addrs[j].addr.s_addr == addr.s_addr)
				return true;
	}
	return false;
}
/* 直连目的地集合：已启用接口上的全部 IPv4 地址所在子网。 */
static size_t connected_snapshot(struct conn_snap *snap, size_t cap)
{
	size_t i, j, count = 0;

	for (i = 0; i < MAX_IFACES; i++) {
		if (!ifaces[i].used || !ifaces[i].enabled)
			continue;
		for (j = 0; j < ifaces[i].addr_count; j++) {
			struct in_addr net = subnet_of(
			    ifaces[i].addrs[j].addr,
			    ifaces[i].addrs[j].prefixlen);
			size_t k;

			for (k = 0; k < count; k++)
				if (snap[k].net.s_addr == net.s_addr &&
				    snap[k].prefixlen ==
				        ifaces[i].addrs[j].prefixlen)
					break;
			if (k < count || count == cap)
				continue;
			snap[count].net = net;
			snap[count].prefixlen = ifaces[i].addrs[j].prefixlen;
			count++;
		}
	}
	return count;
}
static bool is_connected_dest(struct in_addr net, uint8_t prefixlen)
{
	static struct conn_snap snap[MAX_IFACES * MAX_IF_ADDRS];
	size_t count = connected_snapshot(snap, array_size(snap));
	size_t i;

	for (i = 0; i < count; i++)
		if (snap[i].net.s_addr == net.s_addr &&
		    snap[i].prefixlen == prefixlen)
			return true;
	return false;
}

/* ---- 目的地与候选路径 ---- */

struct vector {
	uint32_t delay, bandwidth, metric;
	uint16_t mtu;
	uint8_t reliability, load, hopcount;
};
/* Hedrick Fig.8：接收时叠加接口参数（delay 相加、带宽取瓶颈即编码值
 * 取大、reliability 取小、load 取大、MTU 取小）。 */
static struct vector path_vector(const struct path *p)
{
	struct vector v;
	uint32_t bw_kbps, delay, enc;
	struct igrp_iface *iface = iface_by_index(p->ifindex);

	iface_params(iface, &bw_kbps, &delay);
	enc = igrp_bandwidth_encode(bw_kbps);
	v.delay = p->delay + delay;
	if (v.delay >= IGRP_DELAY_UNREACHABLE)
		v.delay = IGRP_DELAY_UNREACHABLE;
	v.bandwidth = p->bandwidth > enc ? p->bandwidth : enc;
	v.mtu = p->mtu < IGRP_DEFAULT_MTU ? p->mtu : IGRP_DEFAULT_MTU;
	v.reliability = p->reliability;
	v.load = p->load > 1 ? p->load : 1;
	v.hopcount = p->hopcount;
	v.metric = igrp_composite_metric(weights, v.delay, v.bandwidth,
	                                 v.reliability, v.load);
	return v;
}
static bool path_usable(const struct path *p, time_t t, struct vector *v)
{
	if (!p->used || igrp_path_expired(p->last_refresh, t, timer_invalid))
		return false;
	*v = path_vector(p);
	return v->metric != IGRP_METRIC_INFINITY;
}
static struct path *best_path(struct dest *d, time_t t, struct vector *best_v)
{
	struct path *best = NULL;
	size_t i;

	for (i = 0; i < MAX_PATHS; i++) {
		struct vector v;
		struct igrp_candidate cand, cur;

		if (!path_usable(&d->paths[i], t, &v))
			continue;
		if (!best) {
			best = &d->paths[i];
			*best_v = v;
			continue;
		}
		cand = (struct igrp_candidate){.metric = v.metric,
		                               .hopcount = v.hopcount,
		                               .nexthop = d->paths[i].nexthop,
		                               .ifindex = d->paths[i].ifindex};
		cur = (struct igrp_candidate){.metric = best_v->metric,
		                              .hopcount = best_v->hopcount,
		                              .nexthop = best->nexthop,
		                              .ifindex = best->ifindex};
		if (igrp_candidate_compare(&cand, &cur) < 0) {
			best = &d->paths[i];
			*best_v = v;
		}
	}
	return best;
}
static void route_send(struct in_addr net, uint8_t prefixlen,
                       struct in_addr nexthop, uint32_t ifindex,
                       uint32_t metric, bool add)
{
	struct zapi_route api = {0};

	api.vrf_id = VRF_DEFAULT;
	api.type = ZEBRA_ROUTE_IGRP;
	api.safi = SAFI_UNICAST;
	api.prefix.family = AF_INET;
	api.prefix.prefixlen = prefixlen;
	api.prefix.u.prefix4 = net;
	SET_FLAG(api.message, ZAPI_MESSAGE_NEXTHOP);
	SET_FLAG(api.message, ZAPI_MESSAGE_DISTANCE);
	SET_FLAG(api.message, ZAPI_MESSAGE_METRIC);
	api.distance = IGRP_DISTANCE;
	api.metric = metric > IGRP_METRIC_MAX ? IGRP_METRIC_MAX : metric;
	api.nexthop_num = 1;
	api.nexthops[0].type = NEXTHOP_TYPE_IPV4_IFINDEX;
	api.nexthops[0].vrf_id = VRF_DEFAULT;
	api.nexthops[0].ifindex = ifindex;
	api.nexthops[0].gate.ipv4 = nexthop;
	zclient_route_send(add ? ZEBRA_ROUTE_ADD : ZEBRA_ROUTE_DELETE, zc,
	                   &api);
}
/* 重算最优并与已下发快照对账：换下一跳先删旧再装新，避免 zebra 把
 * 同类型两条下一跳并成多路径。 */
static void recompute_dest(struct dest *d, time_t t)
{
	struct vector v;
	struct path *best = d->unreachable ? NULL : best_path(d, t, &v);

	/* 与直连子网完全重合的目的地不装 IGRP 路由，直连优先。 */
	if (best && is_connected_dest(d->net, d->prefixlen))
		best = NULL;
	if (!best) {
		if (d->installed) {
			route_send(d->net, d->prefixlen, d->inst_nexthop,
			           d->inst_ifindex, d->inst_metric, false);
			d->installed = false;
		}
		return;
	}
	if (d->installed &&
	    (d->inst_nexthop.s_addr != best->nexthop.s_addr ||
	     d->inst_ifindex != best->ifindex)) {
		route_send(d->net, d->prefixlen, d->inst_nexthop,
		           d->inst_ifindex, d->inst_metric, false);
		d->installed = false;
	}
	if (!d->installed || d->inst_metric != v.metric)
		route_send(d->net, d->prefixlen, best->nexthop,
		           best->ifindex, v.metric, true);
	d->installed = true;
	d->inst_nexthop = best->nexthop;
	d->inst_ifindex = best->ifindex;
	d->inst_metric = v.metric;
}
static void recompute_all(time_t t)
{
	size_t i;

	for (i = 0; i < MAX_DESTS; i++)
		if (dests[i].used)
			recompute_dest(&dests[i], t);
}
static struct dest *find_dest(struct in_addr net, uint8_t prefixlen)
{
	size_t i;

	for (i = 0; i < MAX_DESTS; i++)
		if (dests[i].used && dests[i].net.s_addr == net.s_addr &&
		    dests[i].prefixlen == prefixlen)
			return &dests[i];
	return NULL;
}
static struct dest *alloc_dest(struct in_addr net, uint8_t prefixlen)
{
	size_t i;

	for (i = 0; i < MAX_DESTS; i++) {
		if (dests[i].used)
			continue;
		memset(&dests[i], 0, sizeof(dests[i]));
		dests[i].used = true;
		dests[i].net = net;
		dests[i].prefixlen = prefixlen;
		return &dests[i];
	}
	return NULL;
}
static size_t path_count(const struct dest *d)
{
	size_t i, count = 0;

	for (i = 0; i < MAX_PATHS; i++)
		if (d->paths[i].used)
			count++;
	return count;
}
/*
 * 删除一条路径；若这是最后一条可用路径，目的地进 holddown 并保留
 * 最后向量用于毒性通告。返回是否有状态变化。
 */
static bool remove_path(struct dest *d, struct in_addr nexthop,
                        uint32_t ifindex, time_t t)
{
	struct vector v;
	struct path *best = best_path(d, t, &v);
	uint32_t old_metric = best ? v.metric : IGRP_METRIC_MAX;
	size_t i;
	bool removed = false;

	for (i = 0; i < MAX_PATHS; i++) {
		if (!d->paths[i].used ||
		    d->paths[i].nexthop.s_addr != nexthop.s_addr ||
		    d->paths[i].ifindex != ifindex)
			continue;
		d->last_path = d->paths[i];
		d->has_last_path = true;
		d->paths[i].used = false;
		removed = true;
	}
	if (!removed)
		return false;
	if (!path_count(d) && !d->unreachable) {
		d->unreachable = true;
		d->holddown_until = t + (time_t)timer_holddown;
		d->holddown_metric = old_metric;
		d->holddown_source = nexthop;
		d->holddown_ifindex = ifindex;
		d->last_update = t;
	}
	recompute_dest(d, t);
	return true;
}
static void clear_dests(void)
{
	size_t i;

	for (i = 0; i < MAX_DESTS; i++) {
		if (dests[i].used && dests[i].installed)
			route_send(dests[i].net, dests[i].prefixlen,
			           dests[i].inst_nexthop,
			           dests[i].inst_ifindex,
			           dests[i].inst_metric, false);
	}
	memset(dests, 0, sizeof(dests));
}

/* ---- 通告构建与发送 ---- */

struct adv_entry {
	struct in_addr net;
	uint8_t cls;
	bool poison;
	struct vector v;
	uint8_t hopcount;
};
static int adv_compare(const void *a, const void *b)
{
	const struct adv_entry *ea = a, *eb = b;
	uint32_t na, nb;

	if (ea->cls != eb->cls)
		return ea->cls < eb->cls ? -1 : 1;
	na = ntohl(ea->net.s_addr);
	nb = ntohl(eb->net.s_addr);
	return na < nb ? -1 : na > nb ? 1
	                              : 0;
}
/*
 * 把一个组件（直连/学到/不可达目的地）按出口接口分类后并入通告表：
 * 同主网络的子网走 interior，跨主网络汇总为有类主网络走 system
 * （exterior 目的地保持 exterior）。同汇总地址多个组件时，有效通告
 * 优先于毒性通告，其次度量小者胜。
 */
static void adv_add(struct adv_entry *adv, size_t *count, size_t cap,
                    struct in_addr out_major, struct in_addr net,
                    uint8_t prefixlen, uint8_t cls_hint, bool poison,
                    const struct vector *v, uint8_t hopcount)
{
	struct in_addr adv_net, major = igrp_major_network(net);
	uint8_t cls;
	size_t i;

	if (!major.s_addr)
		return;
	if (prefixlen > igrp_classlen(net) * 8 &&
	    major.s_addr == out_major.s_addr) {
		adv_net = net;
		cls = IGRP_INTERIOR;
	} else {
		adv_net = major;
		cls = cls_hint == IGRP_EXTERIOR &&
		              prefixlen == igrp_classlen(net) * 8
		          ? IGRP_EXTERIOR
		          : IGRP_SYSTEM;
	}
	for (i = 0; i < *count; i++) {
		if (adv[i].net.s_addr != adv_net.s_addr)
			continue;
		if (adv[i].poison && !poison) {
			adv[i].cls = cls;
			adv[i].poison = false;
			adv[i].v = *v;
			adv[i].hopcount = hopcount;
		} else if (adv[i].poison == poison &&
		           v->metric < adv[i].v.metric) {
			adv[i].cls = cls;
			adv[i].v = *v;
			adv[i].hopcount = hopcount;
		}
		return;
	}
	if (*count == cap)
		return;
	adv[*count].net = adv_net;
	adv[*count].cls = cls;
	adv[*count].poison = poison;
	adv[*count].v = *v;
	adv[*count].hopcount = hopcount;
	(*count)++;
}
static bool send_packet(struct igrp_iface *iface, struct in_addr dst,
                        const uint8_t *payload, size_t len)
{
	uint8_t buf[20 + IGRP_MAX_PKT];
	struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr = dst};
	uint16_t csum;

	if (iface->fd < 0 || len > IGRP_MAX_PKT)
		return false;
	/* 手工 IP 头（IP_HDRINCL）：源地址必须是本接口主地址，
	 * interior 条目的首字节靠它补全；TTL=1 限于本链路。 */
	memset(buf, 0, 20);
	buf[0] = 0x45;
	buf[1] = 0xC0; /* IP precedence 6：网间控制 */
	buf[2] = (uint8_t)((20 + len) >> 8);
	buf[3] = (uint8_t)(20 + len);
	buf[8] = 1;
	buf[9] = IGRP_IP_PROTO;
	memcpy(buf + 12, &iface->primary, 4);
	memcpy(buf + 16, &dst, 4);
	csum = igrp_checksum(buf, 20);
	buf[10] = (uint8_t)(csum >> 8);
	buf[11] = (uint8_t)csum;
	memcpy(buf + 20, payload, len);
	if (sendto(iface->fd, buf, 20 + len, 0, (struct sockaddr *)&sin,
	           sizeof(sin)) != (ssize_t)(20 + len)) {
		if (igrp_token_bucket_allow(&iface->log_bucket, now(), 1,
		                            60)) {
			zlog_warn("IGRP send on %s: %s (%u suppressed)",
			          iface->name, safe_strerror(errno),
			          iface->send_fail_suppressed);
			iface->send_fail_suppressed = 0;
		} else {
			iface->send_fail_suppressed++;
		}
		return false;
	}
	return true;
}
/*
 * 向一个接口发 update：dst 为 NULL 时广播（毒性逆转针对学到路由的
 * 接口），否则单播应答 request（毒性逆转只针对请求者本人的路径，
 * 同接口其它邻居学到的路由照常通告，见 Hedrick Fig.7 step E）。
 */
static void send_update(struct igrp_iface *iface, const struct in_addr *dst)
{
	static struct adv_entry adv[MAX_DESTS + MAX_IFACES * MAX_IF_ADDRS];
	size_t count = 0, i, j, off;
	struct in_addr out_major, target;
	time_t t = now();

	if (!iface->enabled || iface->fd < 0 || !local_as)
		return;
	out_major = igrp_major_network(iface->primary);
	/* 直连组件：不毒性逆转，本就要向直连网段通告。 */
	for (i = 0; i < MAX_IFACES; i++) {
		uint32_t bw_kbps, delay;

		if (!ifaces[i].used || !ifaces[i].enabled)
			continue;
		iface_params(&ifaces[i], &bw_kbps, &delay);
		for (j = 0; j < ifaces[i].addr_count; j++) {
			struct vector v = {
			    .delay = delay,
			    .bandwidth = igrp_bandwidth_encode(bw_kbps),
			    .mtu = IGRP_DEFAULT_MTU,
			    .reliability = 255,
			    .load = 1,
			    .hopcount = 0,
			};

			v.metric = igrp_composite_metric(
			    weights, v.delay, v.bandwidth, v.reliability,
			    v.load);
			adv_add(adv, &count, array_size(adv), out_major,
			        subnet_of(ifaces[i].addrs[j].addr,
			                  ifaces[i].addrs[j].prefixlen),
			        ifaces[i].addrs[j].prefixlen, IGRP_SYSTEM,
			        false, &v, 0);
		}
	}
	/* 学到与不可达组件。 */
	for (i = 0; i < MAX_DESTS; i++) {
		struct dest *d = &dests[i];
		struct path *best_ok = NULL, *best_poison = NULL;
		struct vector ok_v = {0}, poison_v = {0};

		if (!d->used)
			continue;
		if (d->unreachable) {
			struct vector v;

			if (!d->has_last_path)
				continue;
			v = path_vector(&d->last_path);
			adv_add(adv, &count, array_size(adv), out_major,
			        d->net, d->prefixlen, d->last_path.cls, true,
			        &v,
			        d->last_path.hopcount < IGRP_MAX_HOPS
			            ? d->last_path.hopcount + 1
			            : IGRP_MAX_HOPS);
			continue;
		}
		for (j = 0; j < MAX_PATHS; j++) {
			struct path *p = &d->paths[j];
			struct vector v;
			bool poison;

			if (!path_usable(p, t, &v))
				continue;
			poison = dst ? p->ifindex == iface->ifindex &&
			                   p->nexthop.s_addr == dst->s_addr
			             : igrp_poison_reverse(true, p->ifindex,
			                                   iface->ifindex);
			if (poison) {
				if (!best_poison || v.metric < poison_v.metric) {
					best_poison = p;
					poison_v = v;
				}
			} else if (!best_ok || v.metric < ok_v.metric) {
				best_ok = p;
				ok_v = v;
			}
		}
		if (best_ok)
			adv_add(adv, &count, array_size(adv), out_major,
			        d->net, d->prefixlen, best_ok->cls, false,
			        &ok_v,
			        best_ok->hopcount < IGRP_MAX_HOPS
			            ? best_ok->hopcount + 1
			            : IGRP_MAX_HOPS);
		else if (best_poison)
			adv_add(adv, &count, array_size(adv), out_major,
			        d->net, d->prefixlen, best_poison->cls, true,
			        &poison_v,
			        best_poison->hopcount < IGRP_MAX_HOPS
			            ? best_poison->hopcount + 1
			            : IGRP_MAX_HOPS);
	}
	qsort(adv, count, sizeof(*adv), adv_compare);
	target.s_addr = dst ? dst->s_addr : htonl(0xFFFFFFFFU);
	/* 分片发送；无条目时也发一包空 update 表明邻居存活。 */
	off = 0;
	do {
		struct igrp_message msg = {.opcode = IGRP_OPCODE_UPDATE,
		                           .edition = edition,
		                           .as = local_as};
		uint8_t buf[IGRP_MAX_PKT];
		size_t chunk = count - off;
		int len;

		if (chunk > IGRP_MAX_ENTRIES)
			chunk = IGRP_MAX_ENTRIES;
		for (i = 0; i < chunk; i++) {
			struct adv_entry *e = &adv[off + i];

			msg.entries[i] = (struct igrp_entry){
			    .net = e->net,
			    .cls = e->cls,
			    .delay = e->poison ? IGRP_DELAY_UNREACHABLE
			                       : e->v.delay,
			    .bandwidth = e->v.bandwidth,
			    .mtu = e->v.mtu,
			    .reliability = e->v.reliability,
			    .load = e->v.load,
			    .hopcount = e->hopcount,
			};
		}
		msg.count = chunk;
		len = igrp_encode(buf, sizeof(buf), &msg);
		if (len <= 0) {
			zlog_warn("IGRP encode failed on %s", iface->name);
			return;
		}
		if (send_packet(iface, target, buf, len))
			iface->updates_tx++;
		off += chunk;
	} while (off < count);
}
static void send_request(struct igrp_iface *iface)
{
	struct igrp_message msg = {.opcode = IGRP_OPCODE_REQUEST,
	                           .as = local_as};
	uint8_t buf[IGRP_HEADER_LEN];
	struct in_addr dst;
	int len;

	if (!iface->enabled || iface->fd < 0 || !local_as)
		return;
	len = igrp_encode(buf, sizeof(buf), &msg);
	dst.s_addr = htonl(0xFFFFFFFFU);
	if (len > 0 && send_packet(iface, dst, buf, len))
		iface->requests_tx++;
}
static void trigger_cb(struct event *event)
{
	struct igrp_iface *iface = EVENT_ARG(event);

	iface->trigger_event = NULL;
	if (!iface->enabled || iface->fd < 0 || shutting_down)
		return;
	/* triggered 限速：桶空时延后重试，不丢变化。 */
	if (!igrp_token_bucket_allow(&iface->trigger_bucket, now(), 4, 1)) {
		event_add_timer_msec(master, trigger_cb, iface, 1000,
		                     &iface->trigger_event);
		return;
	}
	send_update(iface, NULL);
}
/* 变化后短延迟合并发送；edition 随每次变化递增（Hedrick：路由表
 * 变化时递增，接收方忽略，只作观测）。 */
static void schedule_triggered(void)
{
	size_t i;

	edition++;
	for (i = 0; i < MAX_IFACES; i++) {
		struct igrp_iface *iface = &ifaces[i];

		if (!iface->used || !iface->enabled || iface->fd < 0 ||
		    iface->trigger_event)
			continue;
		event_add_timer_msec(master, trigger_cb, iface, 200,
		                     &iface->trigger_event);
	}
}
static unsigned jittered_interval(unsigned interval)
{
	unsigned span = interval * 15 / 100;

	if (!span)
		return interval;
	return interval - span + (unsigned)rand() % (span + 1);
}

/* ---- 接收 ---- */

static void neighbor_seen(struct igrp_iface *iface, struct in_addr src,
                          const struct igrp_message *msg, time_t t)
{
	struct neighbor *free_slot = NULL;
	size_t i;

	for (i = 0; i < MAX_NEIGHBORS; i++) {
		if (!neighbors[i].used) {
			if (!free_slot)
				free_slot = &neighbors[i];
			continue;
		}
		if (neighbors[i].addr.s_addr == src.s_addr &&
		    neighbors[i].ifindex == iface->ifindex) {
			neighbors[i].as = msg->as;
			neighbors[i].edition = msg->edition;
			neighbors[i].last_seen = t;
			neighbors[i].updates_rx++;
			return;
		}
	}
	if (!free_slot)
		return;
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->used = true;
	free_slot->addr = src;
	free_slot->ifindex = iface->ifindex;
	snprintf(free_slot->ifname, sizeof(free_slot->ifname), "%s",
	         iface->name);
	free_slot->as = msg->as;
	free_slot->edition = msg->edition;
	free_slot->last_seen = t;
	free_slot->updates_rx = 1;
}
/* 处理一个条目，返回通告相关状态是否变化。畸形包已在解码层整包
 * 拒绝；这里的跳过都是语义层（掩码不符、直连重合、holddown 等）。 */
static bool process_entry(struct igrp_iface *iface, struct in_addr src,
                          const struct igrp_entry *e, time_t t)
{
	uint8_t prefixlen;
	struct dest *d;
	uint32_t bw_kbps, delay;
	bool withdrawal;
	size_t i;

	if (e->cls == IGRP_INTERIOR) {
		/* 子网掩码不在线上，按接收接口同主网络地址的掩码装表。 */
		prefixlen = 0;
		for (i = 0; i < iface->addr_count; i++) {
			if (igrp_major_network(iface->addrs[i].addr).s_addr ==
			    igrp_major_network(e->net).s_addr) {
				prefixlen = iface->addrs[i].prefixlen;
				break;
			}
		}
		if (!prefixlen || prefixlen <= igrp_classlen(e->net) * 8)
			return false;
		if (subnet_of(e->net, prefixlen).s_addr != e->net.s_addr)
			return false;
	} else {
		prefixlen = (uint8_t)(igrp_classlen(e->net) * 8);
	}
	if (is_connected_dest(e->net, prefixlen))
		return false;
	iface_params(iface, &bw_kbps, &delay);
	withdrawal = igrp_entry_unreachable(e) ||
	             e->hopcount >= IGRP_MAX_HOPS ||
	             e->delay + delay >= IGRP_DELAY_UNREACHABLE;
	if (withdrawal) {
		/* 只认自己学到的路径的撤销；陌生毒性通告不制造 holddown，
		 * 否则任何人都能把任意目的地打进 holddown。 */
		d = find_dest(e->net, prefixlen);
		return d && remove_path(d, src, iface->ifindex, t);
	}
	d = find_dest(e->net, prefixlen);
	if (!d)
		d = alloc_dest(e->net, prefixlen);
	if (!d)
		return false;
	if (d->unreachable) {
		struct path probe = {.used = true,
		                     .nexthop = src,
		                     .ifindex = iface->ifindex,
		                     .cls = e->cls,
		                     .delay = e->delay,
		                     .bandwidth = e->bandwidth,
		                     .mtu = e->mtu,
		                     .reliability = e->reliability,
		                     .load = e->load,
		                     .hopcount = e->hopcount};
		struct vector v = path_vector(&probe);
		bool same = src.s_addr == d->holddown_source.s_addr &&
		            iface->ifindex == d->holddown_ifindex;

		if (!igrp_holddown_accept(d->holddown_until, t, same,
		                          v.metric, d->holddown_metric))
			return false;
		d->unreachable = false;
		d->holddown_until = 0;
	}
	for (i = 0; i < MAX_PATHS; i++) {
		struct path *p = &d->paths[i];
		bool changed;

		if (!p->used || p->nexthop.s_addr != src.s_addr ||
		    p->ifindex != iface->ifindex)
			continue;
		changed = p->cls != e->cls || p->delay != e->delay ||
		          p->bandwidth != e->bandwidth || p->mtu != e->mtu ||
		          p->reliability != e->reliability ||
		          p->load != e->load || p->hopcount != e->hopcount;
		p->cls = e->cls;
		p->delay = e->delay;
		p->bandwidth = e->bandwidth;
		p->mtu = e->mtu;
		p->reliability = e->reliability;
		p->load = e->load;
		p->hopcount = e->hopcount;
		p->last_refresh = t;
		d->last_update = t;
		recompute_dest(d, t);
		return changed;
	}
	{
		struct path *slot = NULL, *worst = NULL;
		struct vector worst_v = {0};
		struct path probe = {.used = true,
		                     .nexthop = src,
		                     .ifindex = iface->ifindex,
		                     .cls = e->cls,
		                     .delay = e->delay,
		                     .bandwidth = e->bandwidth,
		                     .mtu = e->mtu,
		                     .reliability = e->reliability,
		                     .load = e->load,
		                     .hopcount = e->hopcount,
		                     .last_refresh = t};
		struct vector v = path_vector(&probe);

		for (i = 0; i < MAX_PATHS; i++) {
			struct vector pv;

			if (!d->paths[i].used) {
				slot = &d->paths[i];
				break;
			}
			pv = path_vector(&d->paths[i]);
			if (!worst || pv.metric > worst_v.metric) {
				worst = &d->paths[i];
				worst_v = pv;
			}
		}
		if (!slot && worst && v.metric < worst_v.metric)
			slot = worst;
		if (!slot)
			return false;
		*slot = probe;
		d->last_update = t;
		recompute_dest(d, t);
		return true;
	}
}
static void receive(struct event *event)
{
	struct igrp_iface *iface = EVENT_ARG(event);
	uint8_t buf[2048];
	struct sockaddr_in src;
	socklen_t slen = sizeof(src);
	struct igrp_message msg;
	ssize_t len;
	size_t ihl, totlen, i;
	struct in_addr dst;
	bool dst_ok = false, src_ok = false;
	time_t t = now();

	event_add_read(master, receive, iface, iface->fd,
	               &iface->read_event);
	len = recvfrom(iface->fd, buf, sizeof(buf), 0,
	               (struct sockaddr *)&src, &slen);
	if (len < 20 || (buf[0] >> 4) != 4 || buf[9] != IGRP_IP_PROTO)
		return;
	ihl = (buf[0] & 15) * 4;
	totlen = ((size_t)buf[2] << 8) | buf[3];
	if (ihl < 20 || totlen < ihl || totlen > (size_t)len)
		return;
	memcpy(&dst, buf + 16, 4);
	if (dst.s_addr == htonl(0xFFFFFFFFU) || is_local_addr(dst))
		dst_ok = true;
	for (i = 0; i < iface->addr_count && !dst_ok; i++) {
		uint32_t mask = prefix_mask(iface->addrs[i].prefixlen);
		uint32_t bcast = (ntohl(iface->addrs[i].addr.s_addr) & mask) |
		                 ~mask;

		if (ntohl(dst.s_addr) == bcast)
			dst_ok = true;
	}
	if (!dst_ok || is_local_addr(src.sin_addr) ||
	    src.sin_addr.s_addr == htonl(0xFFFFFFFFU) ||
	    !igrp_classlen(src.sin_addr))
		return;
	/* 源地址必须在接收接口子网内，且不是子网地址/广播地址。 */
	for (i = 0; i < iface->addr_count; i++) {
		uint8_t plen = iface->addrs[i].prefixlen;
		uint32_t host;

		if (!addr_in_subnet(src.sin_addr, iface->addrs[i].addr, plen))
			continue;
		host = ntohl(src.sin_addr.s_addr) & ~prefix_mask(plen);
		if (plen <= 30 && (!host || host == ~prefix_mask(plen)))
			continue;
		src_ok = true;
		break;
	}
	if (!src_ok)
		return;
	if (!igrp_token_bucket_allow(&iface->rx_bucket, t, 32, 1)) {
		iface->dropped++;
		return;
	}
	if (igrp_decode(buf + ihl, totlen - ihl, src.sin_addr, &msg)) {
		iface->dropped++;
		return;
	}
	if (!local_as || msg.as != local_as)
		return;
	if (msg.opcode == IGRP_OPCODE_REQUEST) {
		iface->requests_rx++;
		if (igrp_token_bucket_allow(&iface->request_bucket, t, 8, 2))
			send_update(iface, &src.sin_addr);
		else
			iface->dropped++;
		return;
	}
	iface->updates_rx++;
	neighbor_seen(iface, src.sin_addr, &msg, t);
	{
		bool changed = false;

		for (i = 0; i < msg.count; i++)
			changed |= process_entry(iface, src.sin_addr,
			                         &msg.entries[i], t);
		if (changed)
			schedule_triggered();
	}
}

/* ---- 老化与周期更新 ---- */

static bool open_iface_socket(struct igrp_iface *iface);

static void tick(struct event *event)
{
	time_t t = now();
	size_t i, j;
	bool changed = false;

	(void)event;
	for (i = 0; i < MAX_DESTS; i++) {
		struct dest *d = &dests[i];

		if (!d->used)
			continue;
		if (d->unreachable) {
			if (igrp_dest_state(true, d->last_update,
			                    d->holddown_until, t,
			                    timer_flush) == IGRP_DEST_FLUSH) {
				if (d->installed)
					route_send(d->net, d->prefixlen,
					           d->inst_nexthop,
					           d->inst_ifindex,
					           d->inst_metric, false);
				memset(d, 0, sizeof(*d));
			}
			continue;
		}
		for (j = 0; j < MAX_PATHS; j++) {
			struct path *p = &d->paths[j];

			if (p->used &&
			    igrp_path_expired(p->last_refresh, t,
			                      timer_invalid))
				changed |= remove_path(d, p->nexthop,
				                       p->ifindex, t);
		}
	}
	/* 邻居记录保留到 flush，之后若无路径引用则回收。 */
	for (i = 0; i < MAX_NEIGHBORS; i++) {
		bool referenced = false;

		if (!neighbors[i].used ||
		    t - neighbors[i].last_seen < (time_t)timer_flush)
			continue;
		for (j = 0; j < MAX_DESTS && !referenced; j++) {
			size_t k;

			if (!dests[j].used)
				continue;
			for (k = 0; k < MAX_PATHS; k++)
				if (dests[j].paths[k].used &&
				    dests[j].paths[k].nexthop.s_addr ==
				        neighbors[i].addr.s_addr &&
				    dests[j].paths[k].ifindex ==
				        neighbors[i].ifindex)
					referenced = true;
		}
		if (!referenced)
			neighbors[i].used = false;
	}
	for (i = 0; i < MAX_IFACES; i++) {
		struct igrp_iface *iface = &ifaces[i];

		if (!iface->used || !iface->enabled)
			continue;
		if (iface->fd < 0) {
			/* 启用时 socket 打开失败（如权限未就绪）则重试。 */
			if (open_iface_socket(iface)) {
				iface->next_update =
				    t + jittered_interval(timer_update);
				send_request(iface);
				schedule_triggered();
			}
			continue;
		}
		if (!iface->next_update)
			iface->next_update = t + jittered_interval(timer_update);
		if (t >= iface->next_update) {
			send_update(iface, NULL);
			iface->next_update = t + jittered_interval(timer_update);
		}
	}
	if (changed)
		schedule_triggered();
	event_add_timer(master, tick, NULL, 1, &ticker);
}

/* ---- 接口表与启用状态 ---- */

static bool iface_should_enable(struct igrp_iface *iface,
                                struct in_addr *primary,
                                uint8_t *primary_prefixlen)
{
	size_t i, j;

	if (!local_as)
		return false;
	for (i = 0; i < iface->addr_count; i++) {
		struct in_addr major =
		    igrp_major_network(iface->addrs[i].addr);

		if (!major.s_addr)
			continue;
		for (j = 0; j < network_count; j++) {
			if (networks[j].s_addr != major.s_addr)
				continue;
			*primary = iface->addrs[i].addr;
			*primary_prefixlen = iface->addrs[i].prefixlen;
			return true;
		}
	}
	return false;
}
static bool open_iface_socket(struct igrp_iface *iface)
{
	int fd = -1, one = 1;
	bool bound_device = false;

	frr_with_privs(&privileges)
	{
		fd = socket(AF_INET, SOCK_RAW, IGRP_IP_PROTO);
		if (fd >= 0) {
			setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one,
			           sizeof(one));
			setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one,
			           sizeof(one));
			/* 绑设备而不是绑单播地址：广播更新的目的地址
			 * 是 255.255.255.255，绑单播地址收不到。 */
#ifdef SO_BINDTODEVICE
			bound_device =
			    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
			               iface->name,
			               strlen(iface->name) + 1) == 0;
#endif
		}
	}
	if (fd < 0) {
		if (igrp_token_bucket_allow(&iface->log_bucket, now(), 1, 60))
			zlog_warn("IGRP raw socket on %s: %s", iface->name,
			          safe_strerror(errno));
		return false;
	}
	if (!bound_device)
		zlog_warn("IGRP SO_BINDTODEVICE %s failed, continuing unbound",
		          iface->name);
	if (set_nonblocking(fd) < 0) {
		zlog_warn("IGRP nonblocking %s: %s", iface->name,
		          safe_strerror(errno));
		close(fd);
		return false;
	}
	iface->fd = fd;
	event_add_read(master, receive, iface, fd, &iface->read_event);
	return true;
}
static void close_iface_socket(struct igrp_iface *iface)
{
	event_cancel(&iface->read_event);
	event_cancel(&iface->trigger_event);
	if (iface->fd >= 0)
		close(iface->fd);
	iface->fd = -1;
	iface->next_update = 0;
}
/* 接口停用：学自该接口的路径与邻居一并清除。 */
static void drop_iface_state(struct igrp_iface *iface, time_t t)
{
	size_t i, j;

	for (i = 0; i < MAX_DESTS; i++) {
		if (!dests[i].used)
			continue;
		for (j = 0; j < MAX_PATHS; j++)
			if (dests[i].paths[j].used &&
			    dests[i].paths[j].ifindex == iface->ifindex)
				remove_path(&dests[i],
				            dests[i].paths[j].nexthop,
				            iface->ifindex, t);
	}
	for (i = 0; i < MAX_NEIGHBORS; i++)
		if (neighbors[i].used &&
		    neighbors[i].ifindex == iface->ifindex)
			neighbors[i].used = false;
}
/*
 * 拓扑/配置变化后的统一对账：先由调用方拍直连快照并做变更，再调
 * 这里启停接口 socket、为消失的直连目的地制造毒性通告记录、为
 * 回来的直连目的地清掉不可达记录，最后重算并触发更新。
 */
static void topology_changed(const struct conn_snap *before,
                             size_t before_count)
{
	static struct conn_snap after[MAX_IFACES * MAX_IF_ADDRS];
	size_t after_count, i, j;
	time_t t = now();
	bool changed = false;

	for (i = 0; i < MAX_IFACES; i++) {
		struct igrp_iface *iface = &ifaces[i];
		struct in_addr primary = {0};
		uint8_t plen = 0;
		bool should;

		if (!iface->used)
			continue;
		should = iface_should_enable(iface, &primary, &plen);
		if (should && !iface->enabled) {
			iface->enabled = true;
			iface->primary = primary;
			iface->primary_prefixlen = plen;
			if (open_iface_socket(iface)) {
				iface->next_update =
				    t + jittered_interval(timer_update);
				send_request(iface);
			}
			changed = true;
		} else if (!should && iface->enabled) {
			iface->enabled = false;
			close_iface_socket(iface);
			drop_iface_state(iface, t);
			changed = true;
		} else if (should &&
		           (iface->primary.s_addr != primary.s_addr ||
		            iface->primary_prefixlen != plen)) {
			iface->primary = primary;
			iface->primary_prefixlen = plen;
			changed = true;
		}
	}
	after_count = connected_snapshot(after, array_size(after));
	for (i = 0; i < before_count; i++) {
		struct dest *d;

		for (j = 0; j < after_count; j++)
			if (after[j].net.s_addr == before[i].net.s_addr &&
			    after[j].prefixlen == before[i].prefixlen)
				break;
		if (j < after_count)
			continue;
		/* 直连目的地消失（撤 network/删地址/接口删除）：
		 * 留一条不可达记录毒性通告，而不是等对端 invalid。 */
		d = find_dest(before[i].net, before[i].prefixlen);
		if (d && path_count(d))
			continue;
		if (!d)
			d = alloc_dest(before[i].net, before[i].prefixlen);
		if (!d)
			continue;
		if (!d->unreachable) {
			d->unreachable = true;
			d->holddown_until = t + (time_t)timer_holddown;
			d->holddown_metric = IGRP_METRIC_MAX;
			d->holddown_source.s_addr = 0;
			d->holddown_ifindex = 0;
			d->last_update = t;
			if (!d->has_last_path) {
				d->last_path = (struct path){
				    .used = true,
				    .cls = IGRP_SYSTEM,
				    .delay = IGRP_DEFAULT_DELAY,
				    .bandwidth = igrp_bandwidth_encode(
				        IGRP_DEFAULT_BANDWIDTH_KBPS),
				    .mtu = IGRP_DEFAULT_MTU,
				    .reliability = 255,
				    .load = 1,
				    .hopcount = 0,
				};
				d->has_last_path = true;
			}
			changed = true;
		}
	}
	for (i = 0; i < after_count; i++) {
		struct dest *d = find_dest(after[i].net, after[i].prefixlen);

		if (d && d->unreachable && !path_count(d)) {
			memset(d, 0, sizeof(*d));
			changed = true;
		}
	}
	recompute_all(t);
	if (changed)
		schedule_triggered();
}
static struct igrp_iface *upsert_iface(const char *name, uint32_t ifindex)
{
	struct igrp_iface *iface = iface_by_index(ifindex);
	size_t i;

	if (!iface && name)
		iface = iface_by_name(name);
	if (iface) {
		if (name && name[0])
			snprintf(iface->name, sizeof(iface->name), "%s", name);
		if (ifindex)
			iface->ifindex = ifindex;
		return iface;
	}
	for (i = 0; i < MAX_IFACES; i++) {
		if (ifaces[i].used)
			continue;
		memset(&ifaces[i], 0, sizeof(ifaces[i]));
		ifaces[i].used = true;
		ifaces[i].fd = -1;
		ifaces[i].ifindex = ifindex;
		if (name)
			snprintf(ifaces[i].name, sizeof(ifaces[i].name),
			         "%s", name);
		return &ifaces[i];
	}
	return NULL;
}

/* ---- zebra 回调 ----
 * interface add/delete/up/down 回调签名与 egpd 的 address 回调同形
 * （ZAPI_CALLBACK_ARGS）；add 用 zebra_interface_add_read 维护
 * libfrr 接口表，delete/up/down 用 zebra_interface_state_read。
 * 无 zebra 时接口表为空，daemon 照常运行，只是没有接口启用。 */
static int zebra_iface_add(ZAPI_CALLBACK_ARGS)
{
	struct interface *ifp = zebra_interface_add_read(zclient->ibuf,
	                                                 vrf_id);
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count;
	struct igrp_iface *iface;

	if (!ifp || vrf_id != VRF_DEFAULT)
		return 0;
	count = connected_snapshot(before, array_size(before));
	iface = upsert_iface(ifp->name, ifp->ifindex);
	if (iface)
		iface->flags = ifp->flags;
	topology_changed(before, count);
	return 0;
}
static int zebra_iface_delete(ZAPI_CALLBACK_ARGS)
{
	struct interface *ifp = zebra_interface_state_read(zclient->ibuf,
	                                                   vrf_id);
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count;
	struct igrp_iface *iface;

	if (!ifp || vrf_id != VRF_DEFAULT)
		return 0;
	count = connected_snapshot(before, array_size(before));
	iface = iface_by_index(ifp->ifindex);
	if (!iface)
		iface = iface_by_name(ifp->name);
	if (iface) {
		if (iface->enabled) {
			iface->enabled = false;
			close_iface_socket(iface);
			drop_iface_state(iface, now());
		}
		memset(iface, 0, sizeof(*iface));
		iface->fd = -1;
	}
	topology_changed(before, count);
	return 0;
}
static int zebra_iface_state(ZAPI_CALLBACK_ARGS)
{
	struct interface *ifp = zebra_interface_state_read(zclient->ibuf,
	                                                   vrf_id);
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count;
	struct igrp_iface *iface;

	if (!ifp || vrf_id != VRF_DEFAULT)
		return 0;
	count = connected_snapshot(before, array_size(before));
	iface = upsert_iface(ifp->name, ifp->ifindex);
	if (iface)
		iface->flags = ifp->flags;
	topology_changed(before, count);
	if (cmd == ZEBRA_INTERFACE_UP && iface && iface->enabled)
		send_request(iface);
	return 0;
}
static int zebra_iface_address(ZAPI_CALLBACK_ARGS)
{
	struct connected *c = zebra_interface_address_read(cmd,
	                                                   zclient->ibuf,
	                                                   vrf_id);
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count, i;
	struct igrp_iface *iface;
	struct in_addr addr;
	uint8_t prefixlen;
	int family;
	uint32_t ifindex;
	char name[64];

	if (!c)
		return 0;
	/* 先抄出需要的字段，delete 时 connected 归我们释放。 */
	ifindex = c->ifp ? c->ifp->ifindex : 0;
	snprintf(name, sizeof(name), "%s", c->ifp ? c->ifp->name : "");
	family = c->address ? c->address->family : AF_UNSPEC;
	addr = c->address && family == AF_INET ? c->address->u.prefix4
	                                       : (struct in_addr){0};
	prefixlen = c->address ? c->address->prefixlen : 0;
	if (cmd == ZEBRA_INTERFACE_ADDRESS_DELETE)
		connected_free(&c);
	if (vrf_id != VRF_DEFAULT || family != AF_INET ||
	    !addr.s_addr || prefixlen > 32)
		return 0;
	count = connected_snapshot(before, array_size(before));
	iface = upsert_iface(name, ifindex);
	if (!iface)
		return 0;
	if (cmd == ZEBRA_INTERFACE_ADDRESS_ADD) {
		for (i = 0; i < iface->addr_count; i++)
			if (iface->addrs[i].addr.s_addr == addr.s_addr)
				break;
		if (i == iface->addr_count &&
		    iface->addr_count < MAX_IF_ADDRS)
			iface->addr_count++;
		if (i < MAX_IF_ADDRS) {
			iface->addrs[i].addr = addr;
			iface->addrs[i].prefixlen = prefixlen;
		}
	} else {
		for (i = 0; i < iface->addr_count; i++) {
			if (iface->addrs[i].addr.s_addr != addr.s_addr)
				continue;
			memmove(&iface->addrs[i], &iface->addrs[i + 1],
			        (iface->addr_count - i - 1) *
			            sizeof(iface->addrs[0]));
			iface->addr_count--;
			break;
		}
	}
	topology_changed(before, count);
	return 0;
}
static zclient_handler *const zebra_handlers[] = {
    [ZEBRA_INTERFACE_ADD] = zebra_iface_add,
    [ZEBRA_INTERFACE_DELETE] = zebra_iface_delete,
    [ZEBRA_INTERFACE_UP] = zebra_iface_state,
    [ZEBRA_INTERFACE_DOWN] = zebra_iface_state,
    [ZEBRA_INTERFACE_ADDRESS_ADD] = zebra_iface_address,
    [ZEBRA_INTERFACE_ADDRESS_DELETE] = zebra_iface_address,
};
static void zebra_connected(struct zclient *client)
{
	size_t i;

	zclient_send_reg_requests(client, VRF_DEFAULT);
	/* 重连后把已下发路由重新报给 zebra。 */
	for (i = 0; i < MAX_DESTS; i++)
		if (dests[i].used && dests[i].installed)
			route_send(dests[i].net, dests[i].prefixlen,
			           dests[i].inst_nexthop,
			           dests[i].inst_ifindex,
			           dests[i].inst_metric, true);
}

/* ---- 配置 CLI（扁平 CONFIG_NODE，与 egpd 风格一致）---- */

DEFUN(igrp_local_as, igrp_local_as_cmd, "igrp local-as (1-65535)",
      "IGRP\nLocal autonomous system\nAS number\n")
{
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count, i;
	uint16_t as = (uint16_t)strtoul(argv[2]->arg, NULL, 10);

	if (local_as == as)
		return CMD_SUCCESS;
	count = connected_snapshot(before, array_size(before));
	local_as = as;
	/* 换 AS 即换路由域：旧学到路由与邻居全部作废，接口重新对账。 */
	clear_dests();
	memset(neighbors, 0, sizeof(neighbors));
	topology_changed(before, count);
	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used && ifaces[i].enabled)
			send_request(&ifaces[i]);
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_local_as, no_igrp_local_as_cmd,
      "no igrp local-as [(1-65535)]",
      NO_STR "IGRP\nReset local AS to zero (disable)\nOld AS number\n")
{
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count;

	if (!local_as)
		return CMD_SUCCESS;
	count = connected_snapshot(before, array_size(before));
	local_as = 0;
	clear_dests();
	memset(neighbors, 0, sizeof(neighbors));
	topology_changed(before, count);
	return CMD_SUCCESS;
}
DEFUN(igrp_timers, igrp_timers_cmd,
      "igrp timers (1-65535) (1-65535) (1-65535) (1-65535)",
      "IGRP\nTimers (seconds)\nUpdate interval\nInvalid time\n"
      "Holddown time\nFlush time\n")
{
	size_t i;

	timer_update = strtoul(argv[2]->arg, NULL, 10);
	timer_invalid = strtoul(argv[3]->arg, NULL, 10);
	timer_holddown = strtoul(argv[4]->arg, NULL, 10);
	timer_flush = strtoul(argv[5]->arg, NULL, 10);
	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used && ifaces[i].enabled &&
		    ifaces[i].next_update > now() + (time_t)timer_update)
			ifaces[i].next_update =
			    now() + jittered_interval(timer_update);
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_timers, no_igrp_timers_cmd,
      "no igrp timers [(1-65535) (1-65535) (1-65535) (1-65535)]",
      NO_STR "IGRP\nReset timers to 90/270/280/630\nOld update\n"
             "Old invalid\nOld holddown\nOld flush\n")
{
	timer_update = IGRP_DEFAULT_UPDATE;
	timer_invalid = IGRP_DEFAULT_INVALID;
	timer_holddown = IGRP_DEFAULT_HOLDDOWN;
	timer_flush = IGRP_DEFAULT_FLUSH;
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(igrp_weights, igrp_weights_cmd,
      "igrp metric weights (0-255) (0-255) (0-255) (0-255) (0-255)",
      "IGRP\nComposite metric\nWeights\nK1 (bandwidth)\nK2 (load)\n"
      "K3 (delay)\nK4 (reliability)\nK5 (reliability)\n")
{
	weights.k1 = (uint8_t)strtoul(argv[3]->arg, NULL, 10);
	weights.k2 = (uint8_t)strtoul(argv[4]->arg, NULL, 10);
	weights.k3 = (uint8_t)strtoul(argv[5]->arg, NULL, 10);
	weights.k4 = (uint8_t)strtoul(argv[6]->arg, NULL, 10);
	weights.k5 = (uint8_t)strtoul(argv[7]->arg, NULL, 10);
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_weights, no_igrp_weights_cmd,
      "no igrp metric weights [(0-255) (0-255) (0-255) (0-255) (0-255)]",
      NO_STR "IGRP\nComposite metric\nReset weights to 1 0 1 0 0\n"
             "Old K1\nOld K2\nOld K3\nOld K4\nOld K5\n")
{
	weights = igrp_weights_default();
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(igrp_network, igrp_network_cmd, "[no] igrp network A.B.C.D",
      NO_STR "IGRP\nEnable interfaces in classful major network\n"
             "Major network address (no host bits)\n")
{
	static struct conn_snap before[MAX_IFACES * MAX_IF_ADDRS];
	size_t count, i;
	bool no = !strcmp(argv[0]->text, "no");
	struct in_addr net;

	inet_pton(AF_INET, argv[argc - 1]->arg, &net);
	if (!igrp_is_major_network(net)) {
		vty_out(vty,
		        "IGRP network requires a classful major network address\n");
		return CMD_WARNING_CONFIG_FAILED;
	}
	for (i = 0; i < network_count; i++)
		if (networks[i].s_addr == net.s_addr)
			break;
	if (no == (i == network_count))
		return CMD_SUCCESS; /* 已是目标状态 */
	if (!no && network_count == MAX_NETWORKS)
		return CMD_WARNING_CONFIG_FAILED;
	count = connected_snapshot(before, array_size(before));
	if (no) {
		memmove(&networks[i], &networks[i + 1],
		        (network_count - i - 1) * sizeof(networks[0]));
		network_count--;
	} else {
		networks[network_count++] = net;
	}
	topology_changed(before, count);
	return CMD_SUCCESS;
}
static struct if_cfg *upsert_if_cfg(const char *name)
{
	size_t i;

	for (i = 0; i < MAX_IF_CFGS; i++)
		if (if_cfgs[i].used && !strcmp(if_cfgs[i].name, name))
			return &if_cfgs[i];
	for (i = 0; i < MAX_IF_CFGS; i++) {
		if (if_cfgs[i].used)
			continue;
		memset(&if_cfgs[i], 0, sizeof(if_cfgs[i]));
		if_cfgs[i].used = true;
		snprintf(if_cfgs[i].name, sizeof(if_cfgs[i].name), "%s",
		         name);
		return &if_cfgs[i];
	}
	return NULL;
}
DEFUN(igrp_interface, igrp_interface_cmd,
      "igrp interface WORD [bandwidth (1-10000000)] [delay (1-16777215)]",
      "IGRP\nInterface metric parameters\nInterface name\n"
      "Bandwidth\nBandwidth in kbps\nDelay\nDelay in 10us units\n")
{
	struct if_cfg *cfg;
	int idx = 0;

	if (strlen(argv[2]->arg) >= 64)
		return CMD_WARNING_CONFIG_FAILED;
	cfg = upsert_if_cfg(argv[2]->arg);
	if (!cfg)
		return CMD_WARNING_CONFIG_FAILED;
	if (argv_find(argv, argc, "bandwidth", &idx)) {
		cfg->bandwidth_kbps = strtoul(argv[idx + 1]->arg, NULL, 10);
		cfg->bw_set = true;
	}
	if (argv_find(argv, argc, "delay", &idx)) {
		cfg->delay = strtoul(argv[idx + 1]->arg, NULL, 10);
		cfg->delay_set = true;
	}
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_interface, no_igrp_interface_cmd, "no igrp interface WORD",
      NO_STR "IGRP\nReset interface metric parameters\nInterface name\n")
{
	size_t i;

	for (i = 0; i < MAX_IF_CFGS; i++)
		if (if_cfgs[i].used &&
		    !strcmp(if_cfgs[i].name, argv[3]->arg))
			if_cfgs[i].used = false;
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_interface_bw, no_igrp_interface_bw_cmd,
      "no igrp interface WORD bandwidth [(1-10000000)]",
      NO_STR "IGRP\nInterface metric parameters\nInterface name\n"
             "Reset bandwidth to default\nOld bandwidth in kbps\n")
{
	size_t i;

	for (i = 0; i < MAX_IF_CFGS; i++)
		if (if_cfgs[i].used &&
		    !strcmp(if_cfgs[i].name, argv[3]->arg))
			if_cfgs[i].bw_set = false;
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(no_igrp_interface_delay, no_igrp_interface_delay_cmd,
      "no igrp interface WORD delay [(1-16777215)]",
      NO_STR "IGRP\nInterface metric parameters\nInterface name\n"
             "Reset delay to default\nOld delay in 10us units\n")
{
	size_t i;

	for (i = 0; i < MAX_IF_CFGS; i++)
		if (if_cfgs[i].used &&
		    !strcmp(if_cfgs[i].name, argv[3]->arg))
			if_cfgs[i].delay_set = false;
	recompute_all(now());
	schedule_triggered();
	return CMD_SUCCESS;
}
DEFUN(clear_igrp_routes, clear_igrp_routes_cmd, "clear ip igrp routes",
      CLEAR_STR IP_STR "IGRP\nClear learned routes and relearn\n")
{
	size_t i;

	clear_dests();
	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used && ifaces[i].enabled)
			send_request(&ifaces[i]);
	schedule_triggered();
	return CMD_SUCCESS;
}

/* ---- show ---- */

static size_t neighbor_route_count(const struct neighbor *n)
{
	size_t i, j, count = 0;

	for (i = 0; i < MAX_DESTS; i++) {
		if (!dests[i].used)
			continue;
		for (j = 0; j < MAX_PATHS; j++)
			if (dests[i].paths[j].used &&
			    dests[i].paths[j].nexthop.s_addr ==
			        n->addr.s_addr &&
			    dests[i].paths[j].ifindex == n->ifindex)
				count++;
	}
	return count;
}
static void show_header(struct vty *vty)
{
	size_t i;

	vty_out(vty,
	        "IGRP local AS %u, zebra %s, timers update %u invalid %u "
	        "holddown %u flush %u\n",
	        local_as, zc->sock >= 0 ? "connected" : "disconnected",
	        timer_update, timer_invalid, timer_holddown, timer_flush);
	vty_out(vty, "Metric weights K1=%u K2=%u K3=%u K4=%u K5=%u\n",
	        weights.k1, weights.k2, weights.k3, weights.k4, weights.k5);
	for (i = 0; i < network_count; i++)
		vty_out(vty, "Network %pI4\n", &networks[i]);
	for (i = 0; i < MAX_IFACES; i++) {
		size_t j;

		if (!ifaces[i].used)
			continue;
		vty_out(vty, "Interface %s %s", ifaces[i].name,
		        ifaces[i].enabled ? "enabled" : "disabled");
		for (j = 0; j < ifaces[i].addr_count; j++)
			vty_out(vty, " %pI4/%u", &ifaces[i].addrs[j].addr,
			        ifaces[i].addrs[j].prefixlen);
		vty_out(vty, "\n");
	}
}
DEFUN(show_igrp_neighbors, show_igrp_neighbors_cmd,
      "show ip igrp neighbors [detail] [json]",
      SHOW_STR IP_STR "IGRP\nNeighbors\nPer-neighbor detail\n"
                      "JSON output\n")
{
	int idx = 0;
	bool detail = argv_find(argv, argc, "detail", &idx);
	bool as_json = argv_find(argv, argc, "json", &idx);
	time_t t = now();
	size_t i;

	if (as_json) {
		struct json_object *top = json_object_new_object();
		struct json_object *arr = json_object_new_array();
		char buf[INET_ADDRSTRLEN];

		json_object_int_add(top, "localAs", local_as);
		json_object_boolean_add(top, "zebraConnected",
		                        zc->sock >= 0);
		for (i = 0; i < MAX_NEIGHBORS; i++) {
			struct json_object *o;

			if (!neighbors[i].used)
				continue;
			o = json_object_new_object();
			json_object_string_add(
			    o, "address",
			    inet_ntop(AF_INET, &neighbors[i].addr, buf,
			              sizeof(buf)));
			json_object_string_add(o, "interface",
			                       neighbors[i].ifname);
			json_object_int_add(o, "as", neighbors[i].as);
			json_object_int_add(o, "edition",
			                    neighbors[i].edition);
			json_object_int_add(o, "age",
			                    (int)(t - neighbors[i].last_seen));
			json_object_int_add(o, "updatesReceived",
			                    neighbors[i].updates_rx);
			json_object_int_add(
			    o, "routeCount",
			    (int)neighbor_route_count(&neighbors[i]));
			json_object_array_add(arr, o);
		}
		json_object_object_add(top, "neighbors", arr);
		vty_json(vty, top);
		return CMD_SUCCESS;
	}
	show_header(vty);
	vty_out(vty,
	        "Neighbor         Interface  AS     Edition Age    Updates Routes\n");
	for (i = 0; i < MAX_NEIGHBORS; i++) {
		size_t j, k;

		if (!neighbors[i].used)
			continue;
		vty_out(vty, "%pI4 %s %u %u %llds %u %zu\n",
		        &neighbors[i].addr, neighbors[i].ifname,
		        neighbors[i].as, neighbors[i].edition,
		        (long long)(t - neighbors[i].last_seen),
		        neighbors[i].updates_rx,
		        neighbor_route_count(&neighbors[i]));
		if (!detail)
			continue;
		for (j = 0; j < MAX_DESTS; j++) {
			if (!dests[j].used)
				continue;
			for (k = 0; k < MAX_PATHS; k++) {
				struct path *p = &dests[j].paths[k];
				struct vector v;

				if (!p->used ||
				    p->nexthop.s_addr !=
				        neighbors[i].addr.s_addr ||
				    p->ifindex != neighbors[i].ifindex)
					continue;
				v = path_vector(p);
				vty_out(vty,
				        "  %pI4/%u metric %u delay %u "
				        "bandwidth %u hopcount %u\n",
				        &dests[j].net, dests[j].prefixlen,
				        v.metric, v.delay, v.bandwidth,
				        v.hopcount);
			}
		}
	}
	return CMD_SUCCESS;
}
DEFUN(show_igrp_routes, show_igrp_routes_cmd,
      "show ip igrp routes [json]",
      SHOW_STR IP_STR "IGRP\nLearned and connected routes\nJSON output\n")
{
	int idx = 0;
	bool as_json = argv_find(argv, argc, "json", &idx);
	time_t t = now();
	size_t i, j;
	struct json_object *top = NULL, *arr = NULL;
	char buf[INET_ADDRSTRLEN], pbuf[INET_ADDRSTRLEN + 5], ifbuf[80];

	if (as_json) {
		top = json_object_new_object();
		arr = json_object_new_array();
		json_object_int_add(top, "localAs", local_as);
	} else {
		show_header(vty);
		vty_out(vty,
		        "Prefix            Metric   NextHop         Interface Hop State\n");
	}
	/* 直连目的地。 */
	for (i = 0; i < MAX_IFACES; i++) {
		uint32_t bw_kbps, delay;

		if (!ifaces[i].used || !ifaces[i].enabled)
			continue;
		iface_params(&ifaces[i], &bw_kbps, &delay);
		for (j = 0; j < ifaces[i].addr_count; j++) {
			struct in_addr net = subnet_of(
			    ifaces[i].addrs[j].addr,
			    ifaces[i].addrs[j].prefixlen);
			uint8_t plen = ifaces[i].addrs[j].prefixlen;
			uint32_t metric = igrp_composite_metric(
			    weights, delay,
			    igrp_bandwidth_encode(bw_kbps), 255, 1);

			if (as_json) {
				struct json_object *o =
				    json_object_new_object();

				snprintf(pbuf, sizeof(pbuf), "%s/%u",
				         inet_ntop(AF_INET, &net, buf,
				                   sizeof(buf)),
				         plen);
				json_object_string_add(o, "prefix", pbuf);
				json_object_string_add(o, "type", "connected");
				json_object_int_add(o, "metric", metric);
				json_object_string_add(
				    o, "nexthop",
				    inet_ntop(AF_INET,
				              &ifaces[i].addrs[j].addr,
				              buf, sizeof(buf)));
				json_object_string_add(o, "interface",
				                       ifaces[i].name);
				json_object_int_add(o, "hopcount", 0);
				json_object_string_add(o, "state", "active");
				json_object_array_add(arr, o);
			} else {
				vty_out(vty,
				        "%pI4/%u %u %pI4 %s 0 connected\n",
				        &net, plen, metric,
				        &ifaces[i].addrs[j].addr,
				        ifaces[i].name);
			}
		}
	}
	/* 学到与不可达目的地。 */
	for (i = 0; i < MAX_DESTS; i++) {
		struct dest *d = &dests[i];
		struct vector v = {0};
		struct path *best;
		const char *state;

		if (!d->used)
			continue;
		best = d->unreachable ? NULL : best_path(d, t, &v);
		state = best ? "active"
		        : igrp_dest_state(d->unreachable, d->last_update,
		                          d->holddown_until, t,
		                          timer_flush) ==
		                IGRP_DEST_HOLDDOWN
		            ? "holddown"
		            : "unreachable";
		if (as_json) {
			struct json_object *o = json_object_new_object();

			snprintf(pbuf, sizeof(pbuf), "%s/%u",
			         inet_ntop(AF_INET, &d->net, buf,
			                   sizeof(buf)),
			         d->prefixlen);
			json_object_string_add(o, "prefix", pbuf);
			json_object_string_add(o, "type", "igrp");
			json_object_int_add(o, "metric",
			                    best ? (int)v.metric : -1);
			if (best) {
				json_object_string_add(
				    o, "nexthop",
				    inet_ntop(AF_INET, &best->nexthop, buf,
				              sizeof(buf)));
				json_object_string_add(
				    o, "interface",
				    iface_name(best->ifindex, ifbuf,
				               sizeof(ifbuf)));
				json_object_int_add(o, "hopcount",
				                    v.hopcount);
				json_object_int_add(o, "delay", (int)v.delay);
				json_object_int_add(o, "bandwidth",
				                    (int)v.bandwidth);
				json_object_int_add(o, "mtu", v.mtu);
				json_object_int_add(o, "reliability",
				                    v.reliability);
				json_object_int_add(o, "load", v.load);
			}
			json_object_string_add(o, "state", state);
			json_object_int_add(o, "age",
			                    (int)(t - d->last_update));
			json_object_array_add(arr, o);
		} else if (best) {
			vty_out(vty, "%pI4/%u %u %pI4 %s %u %s\n", &d->net,
			        d->prefixlen, v.metric, &best->nexthop,
			        iface_name(best->ifindex, ifbuf,
			                   sizeof(ifbuf)),
			        v.hopcount, state);
		} else {
			vty_out(vty, "%pI4/%u inaccessible - - - %s\n",
			        &d->net, d->prefixlen, state);
		}
	}
	if (as_json) {
		json_object_object_add(top, "routes", arr);
		vty_json(vty, top);
	}
	return CMD_SUCCESS;
}

/* ---- config_write / 生命周期 / main ---- */

static int config_write(struct vty *vty)
{
	size_t i;
	int wrote = 0;

	if (local_as) {
		vty_out(vty, "igrp local-as %u\n", local_as);
		wrote = 1;
	}
	if (timer_update != IGRP_DEFAULT_UPDATE ||
	    timer_invalid != IGRP_DEFAULT_INVALID ||
	    timer_holddown != IGRP_DEFAULT_HOLDDOWN ||
	    timer_flush != IGRP_DEFAULT_FLUSH) {
		vty_out(vty, "igrp timers %u %u %u %u\n", timer_update,
		        timer_invalid, timer_holddown, timer_flush);
		wrote = 1;
	}
	if (weights.k1 != 1 || weights.k2 != 0 || weights.k3 != 1 ||
	    weights.k4 != 0 || weights.k5 != 0) {
		vty_out(vty, "igrp metric weights %u %u %u %u %u\n",
		        weights.k1, weights.k2, weights.k3, weights.k4,
		        weights.k5);
		wrote = 1;
	}
	for (i = 0; i < network_count; i++) {
		vty_out(vty, "igrp network %pI4\n", &networks[i]);
		wrote = 1;
	}
	for (i = 0; i < MAX_IF_CFGS; i++) {
		if (!if_cfgs[i].used ||
		    (!if_cfgs[i].bw_set && !if_cfgs[i].delay_set))
			continue;
		vty_out(vty, "igrp interface %s", if_cfgs[i].name);
		if (if_cfgs[i].bw_set)
			vty_out(vty, " bandwidth %u",
			        if_cfgs[i].bandwidth_kbps);
		if (if_cfgs[i].delay_set)
			vty_out(vty, " delay %u", if_cfgs[i].delay);
		vty_out(vty, "\n");
		wrote = 1;
	}
	return wrote;
}
static struct cmd_node igrp_node = {.name = "igrp",
                                    .node = IGRP_NODE,
                                    .parent_node = CONFIG_NODE,
                                    .prompt = "",
                                    .config_write = config_write};
static FRR_NORETURN void finish(void)
{
	size_t i;

	for (i = 0; i < MAX_IFACES; i++)
		if (ifaces[i].used)
			close_iface_socket(&ifaces[i]);
	clear_dests();
	event_cancel(&ticker);
	zclient_stop(zc);
	zclient_free(zc);
	vrf_terminate();
	frr_fini();
	exit(0);
}
static void terminate(void)
{
	shutting_down = true;
	finish();
}
static void rotate(void)
{
	zlog_rotate();
}
static struct frr_signal_t signals[] = {
    {.signal = SIGINT, .handler = terminate},
    {.signal = SIGTERM, .handler = terminate},
    {.signal = SIGUSR1, .handler = rotate},
};
FRR_DAEMON_INFO(igrpd, IGRP, .vty_port = 0,
                .proghelp = "Experimental IGRP daemon",
                .signals = signals, .n_signals = array_size(signals),
                .privs = &privileges);
int main(int argc, char **argv)
{
	int opt;

	frr_preinit(&igrpd_di, argc, argv);
	while ((opt = frr_getopt(argc, argv, NULL)) != EOF)
		if (opt != 0)
			frr_help_exit(1);
	master = frr_init();
	srand((unsigned)(time(NULL) ^ getpid()));
	vrf_init(NULL, NULL, NULL, NULL);
	zc = zclient_new(master, &zclient_options_default, zebra_handlers,
	                 array_size(zebra_handlers));
	zclient_init(zc, ZEBRA_ROUTE_IGRP, 0, &privileges);
	zc->zebra_connected = zebra_connected;
	install_node(&igrp_node);
	install_element(CONFIG_NODE, &igrp_local_as_cmd);
	install_element(CONFIG_NODE, &no_igrp_local_as_cmd);
	install_element(CONFIG_NODE, &igrp_timers_cmd);
	install_element(CONFIG_NODE, &no_igrp_timers_cmd);
	install_element(CONFIG_NODE, &igrp_weights_cmd);
	install_element(CONFIG_NODE, &no_igrp_weights_cmd);
	install_element(CONFIG_NODE, &igrp_network_cmd);
	install_element(CONFIG_NODE, &igrp_interface_cmd);
	install_element(CONFIG_NODE, &no_igrp_interface_cmd);
	install_element(CONFIG_NODE, &no_igrp_interface_bw_cmd);
	install_element(CONFIG_NODE, &no_igrp_interface_delay_cmd);
	install_element(VIEW_NODE, &show_igrp_neighbors_cmd);
	install_element(VIEW_NODE, &show_igrp_routes_cmd);
	install_element(ENABLE_NODE, &clear_igrp_routes_cmd);
	event_add_timer(master, tick, NULL, 1, &ticker);
	frr_config_fork();
	frr_run(master);
	return 0;
}
