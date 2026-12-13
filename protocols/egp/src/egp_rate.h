/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EGP_RATE_H
#define EGP_RATE_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* Rate limiting for unauthenticated EGP input (RFC 904 has no
 * authentication, so every command is only as trustworthy as its source
 * address). The gates below bound how much work and how much reply
 * traffic one neighbor can provoke; they never widen what is accepted.
 * State lives outside reset() in egpd.c so that re-acquisition cannot be
 * used to refill the buckets. */

/* Token bucket: a small burst is free, then one token per refill
 * interval. Times are whole seconds from a monotonic clock, matching
 * the rest of egpd. */
struct egp_token_bucket {
	time_t last;
	unsigned tokens;
	bool started;
};
static inline bool egp_token_bucket_allow(struct egp_token_bucket *b, time_t t,
                                          unsigned capacity, unsigned refill)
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
				/* Do not bank idle time beyond a full bucket. */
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

/* Poll gate (RFC 904 3.2 P2, 4.1.1, A.5 reason 4). P2 is the minimum
 * interval at which Poll commands are answered; a peer whose Poll
 * retransmission interval T2 is below it may have Polls discarded.
 * The negotiated poll interval in this implementation is the MAX of
 * both minima, so half of it is the sustained
 * acceptance rate, with a burst of four new sequence numbers for
 * restarts and clock jitter. A repeated Poll (same sequence number,
 * the RFC 904 4.4 retransmission flow) is always let through: the
 * Update window already caps its replies at two. A suppressed Poll is
 * dropped silently rather than answered with Error reason 4, because
 * an Error reply would itself be reflected traffic; RFC 904 4.1.1
 * explicitly permits discarding. The suppressed sequence number is
 * not recorded, so a later retry can still be accepted. */
struct egp_poll_gate {
	struct egp_token_bucket bucket;
	uint16_t last_seq;
	bool seen;
};
static inline bool egp_poll_gate_accept(struct egp_poll_gate *g, uint16_t seq, time_t t,
                                        unsigned poll)
{
	unsigned refill = poll / 2;
	if (g->seen && seq == g->last_seq)
		return true;
	if (!egp_token_bucket_allow(&g->bucket, t, 4, refill ? refill : 1))
		return false;
	g->seen = true;
	g->last_seq = seq;
	return true;
}

/* Request gate (RFC 904 A.5 reason 4: two or more Request commands
 * within some reasonably short interval). The first Request always
 * resets. Later Requests that would reset the adjacency draw from a
 * token bucket (burst of two, then one per P3), so a peer restart or
 * a lab re-negotiation is never delayed, but Request/Cease cycling
 * cannot flap state and routes faster than that. While an adjacency
 * is already acquired, a Request whose sequence number matches the
 * last accepted Request is a P3 retransmission: it only earns a
 * fresh Confirm and never resets, however long ago it was accepted.
 * A suppressed Request in Down/Up likewise only earns a Confirm,
 * without resetting state, routes or timers; in Idle/Acquisition it
 * is dropped and the peer's P3 retransmission retries. Confirmations
 * of our own Request are not gated. */
struct egp_request_gate {
	struct egp_token_bucket bucket;
	uint16_t last_seq;
	bool request_seen;
};
static inline bool egp_request_accept_reset(struct egp_request_gate *g, uint16_t seq,
                                            time_t t, bool already_acquired,
                                            unsigned min_interval)
{
	if (already_acquired && g->request_seen && seq == g->last_seq)
		return false;
	if (!g->request_seen)
		return true;
	return egp_token_bucket_allow(&g->bucket, t, 2, min_interval);
}
static inline void egp_request_record(struct egp_request_gate *g, uint16_t seq)
{
	g->request_seen = true;
	g->last_seq = seq;
}
#endif
