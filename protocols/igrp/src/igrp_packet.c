// SPDX-License-Identifier: GPL-2.0-or-later
/* IGRP 编解码（Hedrick 1991）。逐字节访问，非对齐数据报同样可用。 */
#include "igrp_packet.h"
#include <arpa/inet.h>
#include <string.h>

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}
static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}
static uint32_t get24(const uint8_t *p)
{
	return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}
static void put24(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 16);
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)v;
}
int igrp_classlen(struct in_addr addr)
{
	unsigned n = ntohl(addr.s_addr) >> 24;

	if (n == 0 || n == 127 || n >= 224)
		return 0;
	return n < 128 ? 1 : n < 192 ? 2
	                             : 3;
}
struct in_addr igrp_major_network(struct in_addr addr)
{
	struct in_addr net = {0};
	int n = igrp_classlen(addr);

	if (n)
		net.s_addr = htonl(ntohl(addr.s_addr) &
		                   (0xFFFFFFFFU << (32 - n * 8)));
	return net;
}
int igrp_is_major_network(struct in_addr addr)
{
	int n = igrp_classlen(addr);

	return n && !(ntohl(addr.s_addr) & (0xFFFFFFFFU >> (n * 8)));
}
uint16_t igrp_checksum(const uint8_t *buf, size_t len)
{
	uint32_t sum = 0;

	while (len > 1) {
		sum += get16(buf);
		buf += 2;
		len -= 2;
	}
	if (len)
		sum += (uint32_t)*buf << 8;
	while (sum >> 16)
		sum = (sum & 0xFFFFU) + (sum >> 16);
	return (uint16_t)~sum;
}
int igrp_entry_unreachable(const struct igrp_entry *entry)
{
	return entry->delay == IGRP_DELAY_UNREACHABLE;
}
/*
 * 单个条目的字段与分类一致性。解码与编码共用同一套规则，避免两边漂移；
 * 金样本测试用独立字节钉住线上格式，防止共用规则掩盖格式错误。
 */
static int entry_valid(const struct igrp_entry *e)
{
	struct in_addr major;

	if (e->cls > IGRP_EXTERIOR)
		return 0;
	if (!e->delay || e->delay > IGRP_DELAY_UNREACHABLE)
		return 0;
	if (!e->bandwidth || e->bandwidth > 0xFFFFFFU)
		return 0;
	if (!e->mtu || !e->reliability)
		return 0;
	if (e->hopcount > IGRP_MAX_HOPS)
		return 0;
	if (!igrp_classlen(e->net))
		return 0;
	if (e->cls == IGRP_INTERIOR) {
		/*
		 * interior 是主网络的子网：不能是主网络本身（那应走
		 * system 段），也不能是全 1 的子网广播形态。子网掩码
		 * 不在线上，由接收接口掩码决定，这里不猜主机位。
		 */
		major = igrp_major_network(e->net);
		if (e->net.s_addr == major.s_addr)
			return 0;
		if ((ntohl(e->net.s_addr) & 0xFFFFFFU) == 0xFFFFFFU)
			return 0;
		return 1;
	}
	/* system/exterior 无子网概念，必须是有类主网络。 */
	return igrp_is_major_network(e->net);
}
int igrp_decode(const uint8_t *buf, size_t len, struct in_addr src,
                struct igrp_message *msg)
{
	size_t counts[3], total, i, j;
	uint8_t cls = IGRP_INTERIOR;

	if (!buf || !msg || len < IGRP_HEADER_LEN || len > IGRP_MAX_PKT)
		return -1;
	if ((buf[0] >> 4) != IGRP_VERSION)
		return -1;
	if (igrp_checksum(buf, len))
		return -1;
	memset(msg, 0, sizeof(*msg));
	msg->opcode = buf[0] & 0x0F;
	msg->edition = buf[1];
	msg->as = get16(buf + 2);
	counts[IGRP_INTERIOR] = get16(buf + 4);
	counts[IGRP_SYSTEM] = get16(buf + 6);
	counts[IGRP_EXTERIOR] = get16(buf + 8);
	if (!msg->as)
		return -1;
	if (msg->opcode == IGRP_OPCODE_REQUEST) {
		/* Hedrick：request 只有 version/opcode/AS，其余字段为零。 */
		if (len != IGRP_HEADER_LEN || msg->edition ||
		    counts[0] || counts[1] || counts[2])
			return -1;
		return 0;
	}
	if (msg->opcode != IGRP_OPCODE_UPDATE)
		return -1;
	total = counts[0] + counts[1] + counts[2];
	if (total > IGRP_MAX_ENTRIES)
		return -1;
	if (len != IGRP_HEADER_LEN + total * IGRP_ENTRY_LEN)
		return -1;
	if (counts[IGRP_INTERIOR] && !igrp_classlen(src))
		return -1;
	for (i = 0; i < total; i++) {
		const uint8_t *p = buf + IGRP_HEADER_LEN + i * IGRP_ENTRY_LEN;
		struct igrp_entry *e = &msg->entries[i];
		uint8_t net[4];

		if (i < counts[0])
			cls = IGRP_INTERIOR;
		else if (i < counts[0] + counts[1])
			cls = IGRP_SYSTEM;
		else
			cls = IGRP_EXTERIOR;
		if (cls == IGRP_INTERIOR) {
			net[0] = (uint8_t)(ntohl(src.s_addr) >> 24);
			memcpy(net + 1, p, 3);
		} else {
			memcpy(net, p, 3);
			net[3] = 0;
		}
		memcpy(&e->net, net, 4);
		e->cls = cls;
		e->delay = get24(p + 3);
		e->bandwidth = get24(p + 6);
		e->mtu = get16(p + 9);
		e->reliability = p[11];
		e->load = p[12];
		e->hopcount = p[13];
		if (!entry_valid(e))
			return -1;
		/* 同一网络在一段更新里出现两次是歧义的，整包拒绝。 */
		for (j = 0; j < i; j++)
			if (msg->entries[j].net.s_addr == e->net.s_addr)
				return -1;
	}
	msg->count = total;
	return 0;
}
int igrp_encode(uint8_t *buf, size_t cap, const struct igrp_message *msg)
{
	size_t counts[3] = {0, 0, 0};
	size_t len, i, j;
	uint8_t prev_cls = IGRP_INTERIOR;

	if (!buf || !msg || !msg->as)
		return -1;
	if (msg->opcode == IGRP_OPCODE_REQUEST) {
		if (msg->count || msg->edition)
			return -1;
	} else if (msg->opcode != IGRP_OPCODE_UPDATE) {
		return -1;
	}
	if (msg->count > IGRP_MAX_ENTRIES)
		return -1;
	len = IGRP_HEADER_LEN + msg->count * IGRP_ENTRY_LEN;
	if (cap < len)
		return -1;
	for (i = 0; i < msg->count; i++) {
		const struct igrp_entry *e = &msg->entries[i];

		if (!entry_valid(e))
			return -1;
		/* 线上靠计数分段，条目必须已按段排列。 */
		if (e->cls < prev_cls)
			return -1;
		prev_cls = e->cls;
		counts[e->cls]++;
		for (j = 0; j < i; j++)
			if (msg->entries[j].net.s_addr == e->net.s_addr)
				return -1;
	}
	memset(buf, 0, len);
	buf[0] = (uint8_t)((IGRP_VERSION << 4) | msg->opcode);
	buf[1] = msg->edition;
	put16(buf + 2, msg->as);
	put16(buf + 4, (uint16_t)counts[IGRP_INTERIOR]);
	put16(buf + 6, (uint16_t)counts[IGRP_SYSTEM]);
	put16(buf + 8, (uint16_t)counts[IGRP_EXTERIOR]);
	for (i = 0; i < msg->count; i++) {
		const struct igrp_entry *e = &msg->entries[i];
		uint8_t *p = buf + IGRP_HEADER_LEN + i * IGRP_ENTRY_LEN;
		uint8_t net[4];

		memcpy(net, &e->net, 4);
		/* interior 省首字节（后 3 字节），其余省末字节（前 3 字节）。 */
		memcpy(p, net + (e->cls == IGRP_INTERIOR ? 1 : 0), 3);
		put24(p + 3, e->delay);
		put24(p + 6, e->bandwidth);
		put16(p + 9, e->mtu);
		p[11] = e->reliability;
		p[12] = e->load;
		p[13] = e->hopcount;
	}
	put16(buf + 10, igrp_checksum(buf, len));
	return (int)len;
}
