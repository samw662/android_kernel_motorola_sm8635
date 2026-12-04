/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM goodix_fod

#if !defined(_GOODIX_FOD_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _GOODIX_FOD_TRACE_H

#include <linux/tracepoint.h>

TRACE_EVENT(goodix_fod_control,
	TP_PROTO(const char *operation, bool done, int value, int result),
	TP_ARGS(operation, done, value, result),
	TP_STRUCT__entry(
		__string(operation, operation)
		__field(bool, done)
		__field(int, value)
		__field(int, result)
	),
	TP_fast_assign(
		__assign_str(operation, operation);
		__entry->done = done;
		__entry->value = value;
		__entry->result = result;
	),
	TP_printk("op=%s phase=%s value=%d ret=%d",
		  __get_str(operation), __entry->done ? "end" : "begin",
		  __entry->value, __entry->result)
);

TRACE_EVENT(goodix_fod_irq,
	TP_PROTO(int irq),
	TP_ARGS(irq),
	TP_STRUCT__entry(__field(int, irq)),
	TP_fast_assign(__entry->irq = irq;),
	TP_printk("irq=%d", __entry->irq)
);

TRACE_EVENT(goodix_fod_notify,
	TP_PROTO(u8 event, bool done, int result),
	TP_ARGS(event, done, result),
	TP_STRUCT__entry(
		__field(u8, event)
		__field(bool, done)
		__field(int, result)
	),
	TP_fast_assign(
		__entry->event = event;
		__entry->done = done;
		__entry->result = result;
	),
	TP_printk("event=%u phase=%s ret=%d", __entry->event,
		  __entry->done ? "end" : "begin", __entry->result)
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../drivers/input/misc/goodix_fod_mmi
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE gf_trace
#include <trace/define_trace.h>
