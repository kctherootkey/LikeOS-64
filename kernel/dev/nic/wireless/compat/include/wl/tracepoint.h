/* LikeOS wireless compat layer -- trace points (tracepoint.h and the
 * trace event definition macros).  There is no tracing here: every
 * TRACE_EVENT / DEFINE_EVENT makes an empty trace_<name>() and a
 * trace_<name>_enabled() that is false, so the calls compile away.
 * Driver trace headers end with #include <wl/trace-define_trace.h>
 * (from <trace/define_trace.h>), which is empty.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_TRACEPOINT_H
#define WL_TRACEPOINT_H

#include <wl/compat.h>

#define PARAMS(args...) args
#define TP_PROTO(args...) args
#define TP_ARGS(args...) args
#define TP_CONDITION(args...) args
#define TP_STRUCT__entry(args...) args
#define TP_fast_assign(args...) args
#define TP_printk(fmt, args...) fmt
#define TRACE_DEFINE_ENUM(x)
#define TRACE_DEFINE_SIZEOF(x)
#define tracepoint_string(str) (str)
#define __WL_TRACE_STUB(name, proto)                                     \
	_Pragma("GCC diagnostic push")                                   \
	_Pragma("GCC diagnostic ignored \"-Wunused-parameter\"")         \
	static inline void trace_##name(proto)                           \
	{                                                                \
	}                                                                \
	static inline bool trace_##name##_enabled(void)                  \
	{                                                                \
		return 0;                                                \
	}                                                                \
	_Pragma("GCC diagnostic pop")
#undef TRACE_EVENT
#undef DECLARE_EVENT_CLASS
#undef DEFINE_EVENT
#undef DEFINE_EVENT_PRINT
#undef TRACE_EVENT_CONDITION
#undef DEFINE_EVENT_CONDITION
#undef DECLARE_TRACE
#define TRACE_EVENT(name, proto, args, tstruct, assign, print)           \
	__WL_TRACE_STUB(name, PARAMS(proto))
#define TRACE_EVENT_CONDITION(name, proto, args, cond, tstruct, assign, print) \
	__WL_TRACE_STUB(name, PARAMS(proto))
#define DECLARE_EVENT_CLASS(name, proto, args, tstruct, assign, print)
#define DEFINE_EVENT(template, name, proto, args)                        \
	__WL_TRACE_STUB(name, PARAMS(proto))
#define DEFINE_EVENT_PRINT(template, name, proto, args, print)           \
	__WL_TRACE_STUB(name, PARAMS(proto))
#define DEFINE_EVENT_CONDITION(template, name, proto, args, cond)        \
	__WL_TRACE_STUB(name, PARAMS(proto))
#define DECLARE_TRACE(name, proto, args) __WL_TRACE_STUB(name, PARAMS(proto))
#define __field(type, item)
#define __field_struct(type, item)
#define __array(type, item, len)
#define __dynamic_array(type, item, len)
#define __string(item, src)
#define __vstring(item, fmt, ap)
#define __get_str(field) ""
#define __get_dynamic_array(field) NULL
#define __get_dynamic_array_len(field) 0
#define __assign_str(dst, ...)
#define __print_hex(buf, len) ""
#define __print_flags(flag, delim, flag_array...) ""
#define __print_symbolic(value, symbol_array...) ""
#define trace_seq_printf(s, fmt, ...) ((void)(s))

#endif /* WL_TRACEPOINT_H */
