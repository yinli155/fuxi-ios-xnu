/*
 * Override FreeBSD LinuxKPI tracepoint.h for ath12k-build so trace_ath12k_wmi_diag()
 * calls into lx12_glue.c instead of compiling to a silent inline stub.
 */
#ifndef _LINUXKPI_LINUX_TRACEPOINT_H
#define _LINUXKPI_LINUX_TRACEPOINT_H

#define TP_PROTO(...)			__VA_ARGS__
#define TP_ARGS(...)
#define TP_STRUCT__entry(...)
#define TP_fast_assign(...)
#define TP_printk(...)

#define TRACE_EVENT(_name, _proto, _args, _struct, _assign, _printk)	\
	void trace_ ## _name(_proto);

#define DECLARE_EVENT_CLASS(...)
#define DEFINE_EVENT(_x, _name, _proto, _args)				\
	static inline void trace_ ## _name(_proto) {}

#endif /* _LINUXKPI_LINUX_TRACEPOINT_H */
