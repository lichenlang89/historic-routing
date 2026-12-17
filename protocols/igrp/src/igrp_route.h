/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef IGRP_ROUTE_H
#define IGRP_ROUTE_H
#include "igrp_packet.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/*
 * IGRP 路由纯逻辑：复合度量、候选选优、老化/holddown 判定、毒性逆转。
 * daemon 与单元测试共用，不依赖 libfrr。时间均为单调时钟整秒。
 */

/* Hedrick 默认定时器（秒）：update/invalid/holddown/flush。 */
#define IGRP_DEFAULT_UPDATE 90
#define IGRP_DEFAULT_INVALID 270
#define IGRP_DEFAULT_HOLDDOWN 280
#define IGRP_DEFAULT_FLUSH 630

/* 复合度量是 24 位量；内部用 32 位全 1 表示不可达，与有限值封顶分开。 */
#define IGRP_METRIC_MAX 0x00FFFFFFU
#define IGRP_METRIC_INFINITY 0xFFFFFFFFU

struct igrp_weights {
	uint8_t k1, k2, k3, k4, k5;
};
static inline struct igrp_weights igrp_weights_default(void)
{
	struct igrp_weights w = {1, 0, 1, 0, 0};

	return w;
}

/*
 * 带宽编码：线上值 = 10^7 / kbps（Hedrick 的例子：以太网 10Mbps -> 1000，
 * T1 1544kbps -> 6476，64kbps -> 156250）。kbps 为 0 返回 0（非法）；
 * 超过 10Gbps 时编码值向下取整为 0，钳到 1 以保持非零可编码。
 */
static inline uint32_t igrp_bandwidth_encode(uint32_t kbps)
{
	uint32_t v;

	if (!kbps)
		return 0;
	v = 10000000U / kbps;
	if (!v)
		v = 1;
	if (v > 0xFFFFFFU)
		v = 0xFFFFFFU;
	return v;
}
static inline uint32_t igrp_bandwidth_kbps(uint32_t encoded)
{
	return encoded ? 10000000U / encoded : 0;
}

/*
 * 复合度量（Hedrick / Cisco 公式）：
 *   [K1*BW + K2*BW/(256-load) + K3*delay] * [K5/(reliability+K4)]
 * BW 是带宽编码值（10^7/最小 kbps），delay 是 10us 单位总和。
 * K5=0 时不乘可靠性项；默认 K1=K3=1、其余 0，度量退化为 BW+delay。
 * delay 为不可达标记或 bandwidth 为零时返回 IGRP_METRIC_INFINITY，
 * 与 K 值无关。64 位中间量防溢出，有限结果封顶 IGRP_METRIC_MAX。
 */
static inline uint32_t igrp_composite_metric(struct igrp_weights w,
                                             uint32_t delay,
                                             uint32_t bandwidth,
                                             uint8_t reliability, uint8_t load)
{
	uint64_t metric;

	if (delay == IGRP_DELAY_UNREACHABLE || !bandwidth)
		return IGRP_METRIC_INFINITY;
	metric = (uint64_t)w.k1 * bandwidth +
	         (uint64_t)w.k2 * bandwidth / (256U - load) +
	         (uint64_t)w.k3 * delay;
	if (w.k5) {
		uint32_t denom = (uint32_t)reliability + w.k4;

		if (!denom)
			return IGRP_METRIC_INFINITY;
		metric = metric * w.k5 / denom;
	}
	if (metric > IGRP_METRIC_MAX)
		metric = IGRP_METRIC_MAX;
	return (uint32_t)metric;
}

/* 选优用的候选视图；nexthop/ifindex 同时是确定性 tiebreak 的依据。 */
struct igrp_candidate {
	uint32_t metric;
	uint8_t hopcount;
	struct in_addr nexthop;
	uint32_t ifindex;
};
/*
 * 候选比较：度量小者胜，其次跳数小者，再按下一跳地址、接口号。
 * 返回负数表示 a 更优。variance=1，只装最优候选（Hedrick 8.2 后固定）。
 */
static inline int igrp_candidate_compare(const struct igrp_candidate *a,
                                         const struct igrp_candidate *b)
{
	uint32_t na, nb;

	if (a->metric != b->metric)
		return a->metric < b->metric ? -1 : 1;
	if (a->hopcount != b->hopcount)
		return a->hopcount < b->hopcount ? -1 : 1;
	na = ntohl(a->nexthop.s_addr);
	nb = ntohl(b->nexthop.s_addr);
	if (na != nb)
		return na < nb ? -1 : 1;
	if (a->ifindex != b->ifindex)
		return a->ifindex < b->ifindex ? -1 : 1;
	return 0;
}

/*
 * 老化判定。invalid：某条路径多久没被刷新就失效；
 * flush：目的地多久没收到任何信息就连 holddown 记录一起删除。
 * 边界取 >=，即恰好到期时失效。last 为 0 表示从未刷新，按已到期处理
 * （调用方用单调时钟，正常刷新时间不会是 0）。
 */
static inline bool igrp_path_expired(time_t last_refresh, time_t now,
                                     unsigned invalid)
{
	return !last_refresh || now - last_refresh >= (time_t)invalid;
}
enum igrp_dest_state {
	IGRP_DEST_ACTIVE,   /* 有可用路径，或 holddown 已过期可接受新路径 */
	IGRP_DEST_HOLDDOWN, /* 不可达且在 holddown 期内 */
	IGRP_DEST_FLUSH,    /* 不可达且超过 flush，应删除记录 */
};
static inline enum igrp_dest_state
igrp_dest_state(bool unreachable, time_t last_update, time_t holddown_until,
                time_t now, unsigned flush)
{
	if (!unreachable)
		return IGRP_DEST_ACTIVE;
	if (!last_update || now - last_update >= (time_t)flush)
		return IGRP_DEST_FLUSH;
	if (holddown_until > now)
		return IGRP_DEST_HOLDDOWN;
	return IGRP_DEST_ACTIVE;
}
/*
 * holddown 期间是否接受一条新信息。Hedrick 原规则是期内一律不接受
 * 新路径；这里按本项目规格简化：拒绝更差度量的新信息，同邻居刷新
 * （原路径恢复）与不差于旧最优度量的信息可以接受并结束 holddown。
 */
static inline bool igrp_holddown_accept(time_t holddown_until, time_t now,
                                        bool same_neighbor, uint32_t new_metric,
                                        uint32_t old_best_metric)
{
	if (holddown_until <= now)
		return true;
	if (same_neighbor)
		return true;
	return new_metric <= old_best_metric;
}

/*
 * split horizon 毒性逆转：学自某接口的路由向该接口通告时置不可达，
 * 而不是简单省略。直连路由不在此列——它本就要向直连网段通告，
 * 由调用方以 learned=false 区分。
 */
static inline bool igrp_poison_reverse(bool learned, uint32_t route_ifindex,
                                       uint32_t out_ifindex)
{
	return learned && route_ifindex && route_ifindex == out_ifindex;
}
#endif
