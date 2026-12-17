// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef IGRP_PACKET_H
#define IGRP_PACKET_H
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

/*
 * IGRP 线上格式（Hedrick, "An Introduction to IGRP", 1991；与 Wireshark
 * packet-igrp.c 交叉核对）：IP 协议号 9，12 字节头 + 若干 14 字节向量。
 *
 * 头：version(4bit)=1 | opcode(4bit)，edition(8bit)，AS(16bit)，
 * ninterior/nsystem/nexterior(各 16bit)，checksum(16bit，ones-complement，
 * 覆盖整个 IGRP 报文，不含 IP 头与伪头)。
 * opcode 1=update，2=request；request 只有头，其余字段为零。
 *
 * 向量：network(3B) delay(3B，10us 单位) bandwidth(3B，编码值
 * 10^7/kbps) mtu(2B) reliability(1B，/255) load(1B，/255) hopcount(1B)。
 * interior 条目的 network 是地址的后 3 字节，首字节取自源地址；
 * system/exterior 条目是前 3 字节，末字节恒为零（有类主网络）。
 * delay=0xFFFFFF 表示不可达（毒性通告）。
 */
#define IGRP_IP_PROTO 9
#define IGRP_VERSION 1
#define IGRP_OPCODE_UPDATE 1
#define IGRP_OPCODE_REQUEST 2
#define IGRP_HEADER_LEN 12
#define IGRP_ENTRY_LEN 14
#define IGRP_MAX_PKT 1500
/* Hedrick：一条更新连同 IP 头装进 1500 字节数据报，最多 104 个条目。 */
#define IGRP_MAX_ENTRIES 104
#define IGRP_DELAY_UNREACHABLE 0xFFFFFFU
/* IGRP 默认最大跳数（metric maximum-hops 默认 100，上限 255）。 */
#define IGRP_MAX_HOPS 100

enum igrp_class {
	IGRP_INTERIOR = 0,
	IGRP_SYSTEM = 1,
	IGRP_EXTERIOR = 2,
};

struct igrp_entry {
	/* 解码后补全的完整网络地址；interior 的首字节来自源地址。 */
	struct in_addr net;
	uint8_t cls;        /* enum igrp_class */
	uint32_t delay;     /* 10us 单位；IGRP_DELAY_UNREACHABLE 为不可达 */
	uint32_t bandwidth; /* 编码值 10^7/kbps，非零 */
	uint16_t mtu;
	uint8_t reliability; /* 1..255，255 为 100% */
	uint8_t load;        /* 0..255，255 为满载 */
	uint8_t hopcount;    /* 0..IGRP_MAX_HOPS */
};

struct igrp_message {
	uint8_t opcode;
	uint8_t edition;
	uint16_t as;
	size_t count;
	/* 条目按 interior、system、exterior 分段排列（线上顺序）。 */
	struct igrp_entry entries[IGRP_MAX_ENTRIES];
};

/* 有类网络的网络部分字节数：A=1、B=2、C=3；非法地址（0/127/组播等）为 0。 */
int igrp_classlen(struct in_addr addr);
/* 有类主网络地址；非法地址返回 0.0.0.0。 */
struct in_addr igrp_major_network(struct in_addr addr);
/* addr 是否恰为有类主网络地址（主机位全零）。 */
int igrp_is_major_network(struct in_addr addr);
uint16_t igrp_checksum(const uint8_t *buf, size_t len);
int igrp_entry_unreachable(const struct igrp_entry *entry);

/*
 * 严格解码：长度与计数必须精确一致，校验 version/opcode/AS/checksum 与
 * 每个字段的范围，重复网络整包拒绝。src 用于补 interior 条目的首字节；
 * 含 interior 条目而 src 不是合法有类地址时拒绝。成功返回 0，畸形返回 -1
 * 且不保证 msg 内容（调用方不得部分采用）。
 */
int igrp_decode(const uint8_t *buf, size_t len, struct in_addr src,
                struct igrp_message *msg);
/*
 * 编码：条目须已按 interior/system/exterior 分段排列，且 net 与 cls 一致
 * 可编码（interior 不是主网络本身，system/exterior 必须是主网络）。
 * interior 条目的首字节在线上被省略，调用方须保证发送源地址首字节与之
 * 相同。成功返回报文长度，非法返回 -1。
 */
int igrp_encode(uint8_t *buf, size_t cap, const struct igrp_message *msg);
#endif
