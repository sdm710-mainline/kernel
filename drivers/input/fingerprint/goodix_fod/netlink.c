// SPDX-License-Identifier: GPL-2.0-only
/*
 * netlink interface
 *
 * Copyright (c) 2017 Goodix
 * Copyright (C) 2020 XiaoMi, Inc.
 */
#define pr_fmt(fmt)		KBUILD_MODNAME ": " fmt

#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <net/net_namespace.h>
#include <net/netlink.h>
#include <net/sock.h>

#include "gf_spi.h"

/* Payload size of the event messages, as the HAL expects it */
#define MAX_MSGSIZE 32

static struct sock *nl_sk;
/* Port ID of the HAL socket, 0 until the HAL registers it */
static u32 nl_portid;

void gf_netlink_send(u8 event)
{
	u32 portid = READ_ONCE(nl_portid);
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	int ret;

	if (!nl_sk || !portid)
		return;

	skb = nlmsg_new(MAX_MSGSIZE, GFP_KERNEL);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	memset(nlmsg_data(nlh), 0, MAX_MSGSIZE);
	*(u8 *)nlmsg_data(nlh) = event;

	ret = netlink_unicast(nl_sk, skb, portid, MSG_DONTWAIT);
	if (ret < 0)
		pr_err("failed to send event %u: %d\n", event, ret);
}

static void gf_netlink_rcv(struct sk_buff *skb)
{
	/*
	 * The HAL sends a message to tell where the events go: to the port
	 * ID it puts in the message header.
	 */
	if (skb->len < NLMSG_HDRLEN)
		return;

	WRITE_ONCE(nl_portid, nlmsg_hdr(skb)->nlmsg_pid);
}

int gf_netlink_init(void)
{
	struct netlink_kernel_cfg netlink_cfg = {
		.input = gf_netlink_rcv,
	};

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST, &netlink_cfg);
	if (!nl_sk) {
		pr_err("failed to create the netlink socket\n");
		return -ENOMEM;
	}

	return 0;
}

void gf_netlink_exit(void)
{
	netlink_kernel_release(nl_sk);
	nl_sk = NULL;
}
