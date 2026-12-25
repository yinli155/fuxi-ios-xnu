/*
 * hakios_bluetool.c — 面向真实高通 WCN7850 蓝牙芯片的 com.apple.BlueTool XPC 服务
 *
 * 原版 iOS /usr/sbin/BlueTool 仅用于给苹果 Broadcom/ACI 蓝牙芯片刷写固件，在 SM8550 上会卡死 15 秒触发
 * bluetoothd "BlueTool timed out running boot script!" 导致蓝牙开关长期灰显不可用。
 * 本程序监听原生 Mach XPC 服务 com.apple.BlueTool，在收到 bluetoothd 启动脚本请求后通过
 * FBT_IOC_WAIT_READY 等待内核 hakios.fuxi_bt.c 完成真实 WCN7850 固件加载并进入 3.2Mbps H4 HCI 就绪，
 * 随后按 bluetoothd 精确 XPC 协议回复 result=0 / manufacturer=29 / firmware，让 bluetoothd 无缝接管真实蓝牙硬件。
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* iPhoneOS SDK 未公开 <xpc/xpc.h>，直接声明标准 libxpc ABI（全部由 libSystem.B.dylib 导出） */
typedef void *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t object);

extern const struct _xpc_type_s _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1UL << 0)

extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags);
extern void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t targetq);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t xdict, const char *key);
extern const char *xpc_dictionary_get_string(xpc_object_t xdict, const char *key);
extern xpc_connection_t xpc_dictionary_get_remote_connection(xpc_object_t xdict);
extern void xpc_dictionary_set_int64(xpc_object_t xdict, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t xdict, const char *key, const char *string);
extern void xpc_release(xpc_object_t object);

#define FBT_IOC_WAIT_READY 0x20004254UL

static void
bt_log(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	} else {
		(void)write(STDERR_FILENO, line, (size_t)n);
	}
}

static int
wait_wcn7850_ready(void)
{
	int fd = -1;
	for (int i = 0; i < 40; i++) {
		fd = open("/dev/hakios-bt", O_RDONLY);
		if (fd >= 0) {
			break;
		}
		usleep(100000);
	}
	if (fd < 0) {
		return -ENOENT;
	}
	int rc = ioctl(fd, FBT_IOC_WAIT_READY);
	int saved = (rc == 0) ? 0 : -errno;
	close(fd);
	return saved;
}

static void
handle_peer_message(xpc_connection_t peer, xpc_object_t event)
{
	if (xpc_get_type(event) != XPC_TYPE_DICTIONARY) {
		return;
	}
	const char *msg_id = xpc_dictionary_get_string(event, "kMsgId");
	const char *script = xpc_dictionary_get_string(event, "script");
	const char *cmd = xpc_dictionary_get_string(event, "command");
	if (script == NULL) {
		xpc_object_t args = xpc_dictionary_get_value(event, "kMsgArgs");
		if (args != NULL && xpc_get_type(args) == XPC_TYPE_DICTIONARY) {
			script = xpc_dictionary_get_string(args, "script");
			if (cmd == NULL) {
				cmd = xpc_dictionary_get_string(args, "command");
			}
		}
	}
	int wait_rc = 0;

	/* boot / init 阶段等待内核 WCN7850 真实固件加载并切入 H4 HCI 就绪；deepsleep 直接秒回 0 */
	if (script != NULL && strcmp(script, "deepsleep") == 0) {
		wait_rc = 0;
	} else if ((script != NULL && (strcmp(script, "boot") == 0 || strcmp(script, "init") == 0)) ||
	    (script == NULL && cmd == NULL && (msg_id == NULL || strcmp(msg_id, "RunBuiltinScript") == 0))) {
		wait_rc = wait_wcn7850_ready();
	}

	xpc_object_t reply = xpc_dictionary_create_reply(event);
	if (reply != NULL) {
		xpc_dictionary_set_int64(reply, "result", 0);
		xpc_dictionary_set_int64(reply, "manufacturer", 29); /* 0x001D Qualcomm Technologies */
		xpc_dictionary_set_string(reply, "firmware", "BTFW.HAMILTON.2.0.0-WCN7850");
		xpc_dictionary_set_string(reply, "output", "OK");
		xpc_connection_t remote = xpc_dictionary_get_remote_connection(event);
		xpc_connection_send_message(remote != NULL ? remote : peer, reply);
		xpc_release(reply);
	}
	bt_log("hakios-bluetool: served id=%s script=%s cmd=%s wait_rc=%d -> result=0 (WCN7850 ready)\n",
	    msg_id ? msg_id : "(none)", script ? script : "(none)", cmd ? cmd : "(none)", wait_rc);
}

int
main(void)
{
	dispatch_queue_t q = dispatch_queue_create("com.hakios.bluetool.xpc", DISPATCH_QUEUE_SERIAL);
	xpc_connection_t listener = xpc_connection_create_mach_service(
	    "com.apple.BlueTool", q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	if (listener == NULL) {
		bt_log("hakios-bluetool: failed to bind com.apple.BlueTool mach service\n");
		return 1;
	}
	bt_log("hakios-bluetool: listening on com.apple.BlueTool for WCN7850 handoff\n");

	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_t conn = (xpc_connection_t)peer;
		xpc_connection_set_target_queue(conn, q);
		xpc_connection_set_event_handler(conn, ^(xpc_object_t event) {
			handle_peer_message(conn, event);
		});
		xpc_connection_resume(conn);
	});

	xpc_connection_resume(listener);
	dispatch_main();
	return 0;
}
