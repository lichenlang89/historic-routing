// SPDX-License-Identifier: GPL-2.0-or-later
#include "igrp_packet.h"
#include "igrp_rate.h"
#include "igrp_route.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int tests;
#define CHECK(x)           \
	do {               \
		tests++;   \
		assert(x); \
	} while (0)

static struct in_addr addr(const char *s)
{
	struct in_addr a;

	assert(inet_pton(AF_INET, s, &a) == 1);
	return a;
}
static void seal(uint8_t *b, size_t len)
{
	uint16_t c;

	b[10] = b[11] = 0;
	c = igrp_checksum(b, len);
	b[10] = (uint8_t)(c >> 8);
	b[11] = (uint8_t)c;
}

/*
 * 独立金样本：手工按 Hedrick 格式拼的 update，校验和 0xe6f4 也是手工
 * 算的，不经编码器。源地址 10.99.0.2，AS 100，edition 7，三段各一条：
 * interior 10.1.0.0（线上只带后 3 字节 01 00 00）、system 172.16.0.0、
 * exterior 198.51.100.0（前 3 字节）。
 */
static const uint8_t golden[] = {
    0x11,
    7,
    0,
    100,
    0,
    1,
    0,
    1,
    0,
    1,
    0xe6,
    0xf4,
    /* interior 10.1.0.0 delay=10 bw=100 mtu=1500 rel=255 load=1 hop=0 */
    1,
    0,
    0,
    0,
    0,
    10,
    0,
    0,
    100,
    0x05,
    0xdc,
    255,
    1,
    0,
    /* system 172.16.0.0 delay=2000 bw=6476 mtu=1500 rel=255 load=1 hop=1 */
    172,
    16,
    0,
    0,
    0x07,
    0xd0,
    0,
    0x19,
    0x4c,
    0x05,
    0xdc,
    255,
    1,
    1,
    /* exterior 198.51.100.0 delay=5000 bw=1000 mtu=576 rel=200 load=128 hop=3 */
    198,
    51,
    100,
    0,
    0x13,
    0x88,
    0,
    0x03,
    0xe8,
    0x02,
    0x40,
    200,
    128,
    3,
};

static void test_golden(void)
{
	struct igrp_message m;
	uint8_t b[IGRP_MAX_PKT + 1];
	int len;

	CHECK(igrp_decode(golden, sizeof(golden), addr("10.99.0.2"), &m) == 0);
	CHECK(m.opcode == IGRP_OPCODE_UPDATE && m.edition == 7 && m.as == 100);
	CHECK(m.count == 3);
	CHECK(m.entries[0].cls == IGRP_INTERIOR);
	CHECK(m.entries[0].net.s_addr == addr("10.1.0.0").s_addr);
	CHECK(m.entries[0].delay == 10 && m.entries[0].bandwidth == 100);
	CHECK(m.entries[0].mtu == 1500 && m.entries[0].reliability == 255);
	CHECK(m.entries[0].load == 1 && m.entries[0].hopcount == 0);
	CHECK(m.entries[1].cls == IGRP_SYSTEM);
	CHECK(m.entries[1].net.s_addr == addr("172.16.0.0").s_addr);
	CHECK(m.entries[1].delay == 2000 && m.entries[1].bandwidth == 6476);
	CHECK(m.entries[1].hopcount == 1);
	CHECK(m.entries[2].cls == IGRP_EXTERIOR);
	CHECK(m.entries[2].net.s_addr == addr("198.51.100.0").s_addr);
	CHECK(m.entries[2].delay == 5000 && m.entries[2].bandwidth == 1000);
	CHECK(m.entries[2].mtu == 576 && m.entries[2].reliability == 200);
	CHECK(m.entries[2].load == 128 && m.entries[2].hopcount == 3);
	CHECK(!igrp_entry_unreachable(&m.entries[0]));

	/* 编码与金样本逐字节比对；非对齐缓冲同样可解。 */
	len = igrp_encode(b + 1, IGRP_MAX_PKT, &m);
	CHECK(len == (int)sizeof(golden) && !memcmp(b + 1, golden, len));
	CHECK(igrp_decode(b + 1, len, addr("10.99.0.2"), &m) == 0);

	/* interior 首字节确实来自源地址：换源地址就换网络。 */
	CHECK(igrp_decode(golden, sizeof(golden), addr("11.0.0.2"), &m) == 0);
	CHECK(m.entries[0].net.s_addr == addr("11.1.0.0").s_addr);
	/* 源地址不是合法有类地址时，含 interior 的包整包拒绝。 */
	CHECK(igrp_decode(golden, sizeof(golden), addr("127.0.0.2"), &m) < 0);
	CHECK(igrp_decode(golden, sizeof(golden), addr("224.0.0.2"), &m) < 0);
}

static void test_request(void)
{
	struct igrp_message m = {.opcode = IGRP_OPCODE_REQUEST, .as = 100};
	struct igrp_message d;
	uint8_t b[IGRP_MAX_PKT];
	int len = igrp_encode(b, sizeof(b), &m);

	CHECK(len == IGRP_HEADER_LEN);
	CHECK(b[0] == 0x12 && b[1] == 0 && b[2] == 0 && b[3] == 100);
	CHECK(igrp_decode(b, len, addr("10.99.0.2"), &d) == 0);
	CHECK(d.opcode == IGRP_OPCODE_REQUEST && d.as == 100 && !d.count);
	/* request 的 edition/计数非零、或带条目，都拒绝。 */
	b[1] = 1;
	seal(b, len);
	CHECK(igrp_decode(b, len, addr("10.99.0.2"), &d) < 0);
	m.edition = 1;
	CHECK(igrp_encode(b, sizeof(b), &m) < 0);
	m.edition = 0;
	m.count = 1;
	CHECK(igrp_encode(b, sizeof(b), &m) < 0);
}

static void test_malformed(void)
{
	struct igrp_message m;
	uint8_t b[IGRP_MAX_PKT + 64];
	size_t i;

	/* 截断与拖尾：长度必须与计数精确一致。 */
	for (i = 0; i < sizeof(golden); i++) {
		memcpy(b, golden, i);
		if (i >= IGRP_HEADER_LEN)
			seal(b, i);
		CHECK(igrp_decode(b, i, addr("10.99.0.2"), &m) < 0);
	}
	memcpy(b, golden, sizeof(golden));
	b[sizeof(golden)] = 0;
	seal(b, sizeof(golden) + 1);
	CHECK(igrp_decode(b, sizeof(golden) + 1, addr("10.99.0.2"), &m) < 0);

	/* checksum 损坏（不重封）。 */
	memcpy(b, golden, sizeof(golden));
	b[20] ^= 1;
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);

	/* 计数与长度不符。 */
	memcpy(b, golden, sizeof(golden));
	b[7] = 2; /* nsystem=2，但只有一个 system 条目的长度 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);

	/* version/opcode/AS 非法。 */
	memcpy(b, golden, sizeof(golden));
	b[0] = 0x21;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[0] = 0x13;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[2] = b[3] = 0;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);

	/* 重复网络：把 system 条目改成与 exterior 相同。 */
	memcpy(b, golden, sizeof(golden));
	memcpy(b + 12 + 14, b + 12 + 28, 3);
	b[7] = 0;
	b[9] = 2; /* 两条都算 exterior，网络重复 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);

	/* 字段范围：delay/bandwidth/mtu/reliability 为零、hopcount 超限。 */
	memcpy(b, golden, sizeof(golden));
	b[12 + 3] = b[12 + 4] = b[12 + 5] = 0; /* delay=0 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[12 + 6] = b[12 + 7] = b[12 + 8] = 0; /* bandwidth=0 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[12 + 9] = b[12 + 10] = 0; /* mtu=0 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[12 + 11] = 0; /* reliability=0 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[12 + 13] = IGRP_MAX_HOPS + 1;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	memcpy(b, golden, sizeof(golden));
	b[12 + 13] = IGRP_MAX_HOPS; /* 上限本身合法 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) == 0);

	/* 分类一致性：interior 不能是主网络本身。 */
	memcpy(b, golden, sizeof(golden));
	b[12] = b[13] = b[14] = 0; /* 10.0.0.0 */
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	/* system 必须是主网络：172.16.1.0 是子网，拒绝。 */
	memcpy(b, golden, sizeof(golden));
	b[12 + 14 + 2] = 1;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	/* exterior 不能是 D 类地址。 */
	memcpy(b, golden, sizeof(golden));
	b[12 + 28] = 224;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) < 0);
	/* delay 全 1 是合法的不可达毒性通告。 */
	memcpy(b, golden, sizeof(golden));
	b[12 + 3] = b[12 + 4] = b[12 + 5] = 0xFF;
	seal(b, sizeof(golden));
	CHECK(igrp_decode(b, sizeof(golden), addr("10.99.0.2"), &m) == 0);
	CHECK(igrp_entry_unreachable(&m.entries[0]));

	/* 条目数上限：104 合法，105 整包拒绝。 */
	{
		struct igrp_message big = {.opcode = IGRP_OPCODE_UPDATE,
		                           .as = 100};
		size_t n;

		for (n = 0; n < IGRP_MAX_ENTRIES; n++) {
			big.entries[n] = (struct igrp_entry){
			    .cls = IGRP_SYSTEM,
			    .delay = 10,
			    .bandwidth = 100,
			    .mtu = 1500,
			    .reliability = 255,
			    .load = 1,
			};
			big.entries[n].net.s_addr =
			    htonl(0xC0000200U + (uint32_t)(n << 8));
		}
		big.count = IGRP_MAX_ENTRIES;
		CHECK(igrp_encode(b, sizeof(b), &big) ==
		      IGRP_HEADER_LEN + IGRP_MAX_ENTRIES * IGRP_ENTRY_LEN);
		CHECK(igrp_decode(b, IGRP_HEADER_LEN + IGRP_MAX_ENTRIES * IGRP_ENTRY_LEN,
		                  addr("10.99.0.2"), &m) == 0);
		CHECK(m.count == IGRP_MAX_ENTRIES);
		big.count = IGRP_MAX_ENTRIES + 1;
		CHECK(igrp_encode(b, sizeof(b), &big) < 0);
		/* 线上计数 105、长度也凑齐，仍拒绝。 */
		memset(b, 0, sizeof(b));
		b[0] = 0x11;
		b[3] = 100;
		b[6] = 0;
		b[7] = IGRP_MAX_ENTRIES + 1;
		seal(b, IGRP_HEADER_LEN +
		            (IGRP_MAX_ENTRIES + 1) * IGRP_ENTRY_LEN);
		CHECK(igrp_decode(b,
		                  IGRP_HEADER_LEN +
		                      (IGRP_MAX_ENTRIES + 1) *
		                          IGRP_ENTRY_LEN,
		                  addr("10.99.0.2"), &m) < 0);
	}

	/* 编码侧同样严格：段序、分类、重复、容量、AS。 */
	CHECK(igrp_decode(golden, sizeof(golden), addr("10.99.0.2"), &m) == 0);
	{
		struct igrp_entry tmp = m.entries[0];

		m.entries[0] = m.entries[1];
		m.entries[1] = tmp; /* system 在 interior 之前 */
		CHECK(igrp_encode(b, sizeof(b), &m) < 0);
	}
	CHECK(igrp_decode(golden, sizeof(golden), addr("10.99.0.2"), &m) == 0);
	m.entries[1].net = addr("172.16.1.0");
	CHECK(igrp_encode(b, sizeof(b), &m) < 0);
	m.entries[1].net = addr("198.51.100.0"); /* 与 exterior 重复 */
	CHECK(igrp_encode(b, sizeof(b), &m) < 0);
	CHECK(igrp_decode(golden, sizeof(golden), addr("10.99.0.2"), &m) == 0);
	CHECK(igrp_encode(b, sizeof(golden) - 1, &m) < 0);
	m.as = 0;
	CHECK(igrp_encode(b, sizeof(b), &m) < 0);
}

static void test_classful(void)
{
	CHECK(igrp_classlen(addr("10.1.2.3")) == 1);
	CHECK(igrp_classlen(addr("172.16.1.1")) == 2);
	CHECK(igrp_classlen(addr("192.168.1.1")) == 3);
	CHECK(igrp_classlen(addr("127.0.0.1")) == 0);
	CHECK(igrp_classlen(addr("0.0.0.0")) == 0);
	CHECK(igrp_classlen(addr("224.0.0.1")) == 0);
	CHECK(igrp_major_network(addr("10.1.2.3")).s_addr ==
	      addr("10.0.0.0").s_addr);
	CHECK(igrp_major_network(addr("172.16.1.1")).s_addr ==
	      addr("172.16.0.0").s_addr);
	CHECK(igrp_major_network(addr("192.168.1.1")).s_addr ==
	      addr("192.168.1.0").s_addr);
	CHECK(igrp_major_network(addr("127.0.0.1")).s_addr == 0);
	CHECK(igrp_is_major_network(addr("10.0.0.0")));
	CHECK(!igrp_is_major_network(addr("10.1.0.0")));
	CHECK(igrp_is_major_network(addr("172.16.0.0")));
	CHECK(!igrp_is_major_network(addr("172.16.1.0")));
	CHECK(igrp_is_major_network(addr("192.168.1.0")));
}

static void test_metric(void)
{
	struct igrp_weights w = igrp_weights_default();

	CHECK(w.k1 == 1 && w.k2 == 0 && w.k3 == 1 && w.k4 == 0 && w.k5 == 0);
	/* 带宽编码已知值（Hedrick 的例子）。 */
	CHECK(igrp_bandwidth_encode(10000) == 1000); /* 10Mbps 以太网 */
	CHECK(igrp_bandwidth_encode(1544) == 6476);  /* T1 */
	CHECK(igrp_bandwidth_encode(64) == 156250);
	CHECK(igrp_bandwidth_encode(100000) == 100);
	CHECK(igrp_bandwidth_encode(10000000) == 1);
	CHECK(igrp_bandwidth_encode(20000000) == 1); /* 超 10G 钳到 1 */
	CHECK(igrp_bandwidth_encode(0) == 0);
	CHECK(igrp_bandwidth_kbps(1000) == 10000);
	CHECK(igrp_bandwidth_kbps(6476) == 1544);
	CHECK(igrp_bandwidth_kbps(0) == 0);

	/* 默认权重：度量 = BW + delay。 */
	CHECK(igrp_composite_metric(w, 10, 100, 255, 1) == 110);
	CHECK(igrp_composite_metric(w, 2000, 6476, 255, 1) == 8476);
	/* K2 项：1000 + 1000/(256-156) + 100 = 1110。 */
	w = (struct igrp_weights){1, 1, 1, 0, 0};
	CHECK(igrp_composite_metric(w, 100, 1000, 255, 156) == 1110);
	/* K5 项：[2*1000 + 1000/100 + 3*100] * 10/(200+5) = 2310*10/205 = 112。 */
	w = (struct igrp_weights){2, 1, 3, 5, 10};
	CHECK(igrp_composite_metric(w, 100, 1000, 200, 156) == 112);
	/* K5 非零但 reliability+K4=0：不可达，不除零。 */
	w = (struct igrp_weights){1, 0, 1, 0, 1};
	CHECK(igrp_composite_metric(w, 100, 1000, 0, 1) ==
	      IGRP_METRIC_INFINITY);
	/* 不可达 delay 与零带宽与 K 值无关。 */
	w = (struct igrp_weights){1, 0, 0, 0, 0};
	CHECK(igrp_composite_metric(w, IGRP_DELAY_UNREACHABLE, 100, 255, 1) ==
	      IGRP_METRIC_INFINITY);
	CHECK(igrp_composite_metric(w, 10, 0, 255, 1) == IGRP_METRIC_INFINITY);
	/* 极端值不溢出，有限结果封顶 24 位。 */
	w = (struct igrp_weights){255, 255, 255, 0, 255};
	CHECK(igrp_composite_metric(w, 0xFFFFFE, 0xFFFFFF, 1, 255) ==
	      IGRP_METRIC_MAX);
}

static void test_candidate(void)
{
	struct igrp_candidate a = {.metric = 100,
	                           .hopcount = 2,
	                           .nexthop = addr("10.0.0.2"),
	                           .ifindex = 3};
	struct igrp_candidate b = a;

	CHECK(igrp_candidate_compare(&a, &b) == 0);
	b.metric = 101;
	CHECK(igrp_candidate_compare(&a, &b) < 0);
	CHECK(igrp_candidate_compare(&b, &a) > 0);
	b = a;
	b.hopcount = 3;
	CHECK(igrp_candidate_compare(&a, &b) < 0);
	b = a;
	b.nexthop = addr("10.0.0.3");
	CHECK(igrp_candidate_compare(&a, &b) < 0);
	b = a;
	b.ifindex = 4;
	CHECK(igrp_candidate_compare(&a, &b) < 0);
	/* 度量优先于一切 tiebreak。 */
	b = a;
	b.metric = 99;
	b.hopcount = 50;
	b.nexthop = addr("10.0.0.9");
	CHECK(igrp_candidate_compare(&b, &a) < 0);
}

static void test_aging(void)
{
	/* invalid 边界：恰好到期即失效。 */
	CHECK(!igrp_path_expired(1000, 1000 + 269, 270));
	CHECK(igrp_path_expired(1000, 1000 + 270, 270));
	CHECK(igrp_path_expired(0, 1000, 270));

	/* 目的地状态：active / holddown / flush 与边界。 */
	CHECK(igrp_dest_state(false, 1000, 2000, 1500, 630) ==
	      IGRP_DEST_ACTIVE);
	CHECK(igrp_dest_state(true, 1000, 1280, 1279, 630) ==
	      IGRP_DEST_HOLDDOWN);
	/* holddown 过期但 flush 未到：可接受新路径，记录仍保留。 */
	CHECK(igrp_dest_state(true, 1000, 1280, 1280, 630) ==
	      IGRP_DEST_ACTIVE);
	CHECK(igrp_dest_state(true, 1000, 1280, 1629, 630) ==
	      IGRP_DEST_ACTIVE);
	CHECK(igrp_dest_state(true, 1000, 1280, 1630, 630) == IGRP_DEST_FLUSH);

	/* holddown 接受规则：更差拒绝，同邻居/不差于旧最优接受。 */
	CHECK(igrp_holddown_accept(1280, 1280, false, 9999, 100));
	CHECK(!igrp_holddown_accept(1280, 1200, false, 101, 100));
	CHECK(igrp_holddown_accept(1280, 1200, false, 100, 100));
	CHECK(igrp_holddown_accept(1280, 1200, false, 99, 100));
	CHECK(igrp_holddown_accept(1280, 1200, true, 9999, 100));

	/* 毒性逆转只针对学到的路由回原接口。 */
	CHECK(igrp_poison_reverse(true, 3, 3));
	CHECK(!igrp_poison_reverse(true, 3, 4));
	CHECK(!igrp_poison_reverse(false, 3, 3)); /* 直连不毒 */
	CHECK(!igrp_poison_reverse(true, 0, 3));
}

static void test_rate(void)
{
	struct igrp_token_bucket bucket = {0};
	int i;

	for (i = 0; i < 8; i++)
		CHECK(igrp_token_bucket_allow(&bucket, 100, 8, 1));
	CHECK(!igrp_token_bucket_allow(&bucket, 100, 8, 1));
	CHECK(igrp_token_bucket_allow(&bucket, 101, 8, 1));
	CHECK(!igrp_token_bucket_allow(&bucket, 101, 8, 1));
	/* 长空闲只补满一桶，不囤积。 */
	for (i = 0; i < 8; i++)
		CHECK(igrp_token_bucket_allow(&bucket, 10000, 8, 1));
	CHECK(!igrp_token_bucket_allow(&bucket, 10000, 8, 1));
	/* 时钟倒退不补令牌。 */
	CHECK(!igrp_token_bucket_allow(&bucket, 9999, 8, 1));
	/* refill 间隔：每 5 秒一个。 */
	bucket = (struct igrp_token_bucket){0};
	for (i = 0; i < 4; i++)
		CHECK(igrp_token_bucket_allow(&bucket, 0, 4, 5));
	CHECK(!igrp_token_bucket_allow(&bucket, 4, 4, 5));
	CHECK(igrp_token_bucket_allow(&bucket, 5, 4, 5));
	CHECK(!igrp_token_bucket_allow(&bucket, 9, 4, 5));
	CHECK(igrp_token_bucket_allow(&bucket, 10, 4, 5));
}

int main(void)
{
	struct igrp_message m;
	uint8_t b[IGRP_MAX_PKT];
	unsigned seed = 1;
	size_t i;

	test_golden();
	test_request();
	test_malformed();
	test_classful();
	test_metric();
	test_candidate();
	test_aging();
	test_rate();
	/* 确定性随机字节喂解码器（ASan/UBSan 下查越界），时封时不封。 */
	for (i = 0; i <= IGRP_MAX_PKT; i++) {
		size_t j;

		for (j = 0; j < i; j++) {
			seed = seed * 1103515245 + 12345;
			b[j] = (uint8_t)(seed >> 24);
		}
		if (i >= IGRP_HEADER_LEN && (i & 1)) {
			b[0] = 0x11;
			seal(b, i);
		}
		(void)igrp_decode(b, i, addr("10.99.0.2"), &m);
	}
	printf("IGRP codec: %d tests passed\n", tests);
	return 0;
}
