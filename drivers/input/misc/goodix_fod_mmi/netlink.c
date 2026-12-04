/*
 * netlink interface
 * Copyright (C) 2016 Goodix
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/timer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <net/sock.h>
#include <net/netlink.h>
#include "gf_spi.h"
#include "gf_trace.h"

#define NETLINK_TEST 25
#define MAX_MSGSIZE 32

static u32 portid;
static struct sock *nl_sk;

int sendnlmsg(char *msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	u32 listener = READ_ONCE(portid);
	int ret;

	if (!msg)
		return -EINVAL;

	trace_goodix_fod_notify(*msg, false, 0);
	if (!nl_sk || !listener) {
		ret = -ENODEV;
		goto out;
	}

	skb = alloc_skb(NLMSG_SPACE(MAX_MSGSIZE), GFP_ATOMIC);
	if (!skb) {
		ret = -ENOMEM;
		goto out;
	}

	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		ret = -EMSGSIZE;
		goto out;
	}

	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;

	memset(nlmsg_data(nlh), 0, MAX_MSGSIZE);
	*(char *)nlmsg_data(nlh) = *msg;
	pr_debug("send message: %d\n", *msg);

	ret = netlink_unicast(nl_sk, skb, listener, MSG_DONTWAIT);
	if (ret > 0)
		ret = 0;

out:
	trace_goodix_fod_notify(*msg, true, ret);
	return ret;
}

static void nl_data_ready(struct sk_buff *skb)
{
	if (nlmsg_ok(nlmsg_hdr(skb), skb->len))
		WRITE_ONCE(portid, NETLINK_CB(skb).portid);
}


int netlink_init(void)
{
	struct netlink_kernel_cfg netlink_cfg;

	memset(&netlink_cfg, 0, sizeof(struct netlink_kernel_cfg));

	netlink_cfg.groups = 0;
	netlink_cfg.flags = 0;
	netlink_cfg.input = nl_data_ready;
	netlink_cfg.cb_mutex = NULL;

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST,
			&netlink_cfg);

	if (!nl_sk) {
		pr_err("create netlink socket error\n");
		return -ENOMEM;
	}

	return 0;
}

void netlink_exit(void)
{
	if (nl_sk != NULL) {
		netlink_kernel_release(nl_sk);
		nl_sk = NULL;
	}

	pr_info("self module exited\n");
}
