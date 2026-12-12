// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 Moto. All rights reserved.
 */

#include "locking_main.h"

int register_rwsem_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_rwsem_lifecycle_kick(moto_mutex_kick, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_rwsem_lifecycle(moto_rwsem_lifecycle, NULL);
	if (ret) {
		unregister_trace_android_vh_rwsem_lifecycle_kick(moto_mutex_kick, NULL);
		tracepoint_synchronize_unregister();
	}
	return ret;
}

void unregister_rwsem_vendor_hooks(void)
{
	moto_rwsem_close_sync();
	unregister_trace_android_vh_rwsem_lifecycle(moto_rwsem_lifecycle, NULL);
	unregister_trace_android_vh_rwsem_lifecycle_kick(moto_mutex_kick, NULL);
	tracepoint_synchronize_unregister();
	rcu_barrier();
}
