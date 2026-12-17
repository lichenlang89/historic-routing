/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef IGRP_RATE_H
#define IGRP_RATE_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/*
 * IGRP 无认证，广播更新谁都能发。令牌桶只限制我们愿意做多少工作、
 * 回多少流量，永远不放宽接受条件：接收处理、request 应答与
 * triggered update 各用一个桶，按接口计。独立实现，不引用其它协议。
 *
 * 桶语义：小突发免费，之后每 refill 秒补一个令牌，空闲时间不囤积
 * 超过桶容量。时间是单调时钟整秒，与 daemon 其余定时一致。
 */
struct igrp_token_bucket {
	time_t last;
	unsigned tokens;
	bool started;
};
static inline bool igrp_token_bucket_allow(struct igrp_token_bucket *b,
                                           time_t t, unsigned capacity,
                                           unsigned refill)
{
	if (!b->started) {
		b->started = true;
		b->last = t;
		b->tokens = capacity;
	} else if (refill && t > b->last) {
		unsigned add = (unsigned)(t - b->last) / refill;

		if (add) {
			b->tokens += add;
			if (b->tokens >= capacity) {
				/* 不囤积超过一满桶的空闲时间。 */
				b->tokens = capacity;
				b->last = t;
			} else {
				b->last += (time_t)add * refill;
			}
		}
	}
	if (!b->tokens)
		return false;
	b->tokens--;
	return true;
}
#endif
