/*
 * AdrenoZero-Metal 队列执行器、Ticket 与同步原语头文件 (az_queue_exec.h)
 * 100% 洁净室 MIT 纯 C 实现。
 */
#ifndef AZ_QUEUE_EXEC_H
#define AZ_QUEUE_EXEC_H

#include "az_pm4_hooks.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct az_pending_signal {
	az_event_t *event;
	uint64_t    value;
} az_pending_signal_t;

#define AZ_MAX_SIGNALS_PER_CB 16u

struct az_fence {
	_Atomic uint32_t ref_count;
	az_dev_t *       dev;
	pthread_mutex_t  lock;
	uint32_t         gpu_fence;
};

typedef struct az_event_waiter {
	uint64_t                target_value;
	az_event_notify_fn      cb;
	void *                  ctx;
	struct az_event_waiter *next;
} az_event_waiter_t;

struct az_event {
	_Atomic uint32_t   ref_count;
	az_dev_t *         dev;
	bool               is_shared;
	pthread_mutex_t    lock;
	pthread_cond_t     cond;
	uint64_t           signaled_value;
	az_event_waiter_t *waiters;
};

struct az_cmd_ticket {
	_Atomic uint32_t      ref_count;
	pthread_mutex_t       lock;
	pthread_cond_t        cond;
	az_cb_status_t        status;
	bool                  sched_notified;
	bool                  comp_notified;
	int32_t               error_code;
	char                  error_msg[192];
	double                gpu_start_s;
	double                gpu_end_s;
	double                t_submit_s;   /* r476 延迟统计：az_queue_submit 时刻 */
	double                t_flush_s;    /* r476 延迟统计：PM4 录制并入核完成时刻 */
	uint32_t              tail_fence;
	bool                  screen_present;
	uint64_t              submit_seq;
	az_queue_t *          queue;
	_Atomic bool          urgent_wait;

	az_cb_submit_info_t   info;
	az_pending_signal_t   signals[AZ_MAX_SIGNALS_PER_CB];
	uint32_t              signal_count;
	struct az_cmd_ticket *next;
};

struct az_queue {
	_Atomic uint32_t  ref_count;
	az_dev_t *        dev;
	az_tex_t *        screen_sys_scratch;
	az_buf_t *        screen_vsc_buffer;
	az_buf_t *        screen_vsc_work;
	az_buf_t *        app_vsc_work;
	uint32_t          screen_vsc_eligible, screen_vsc_cookie, screen_vsc_draws;
	uint32_t          screen_vsc_regular;
	uint32_t          screen_vsc_phase_slot;
	az_screen_sample_t screen_vsc_phase_draws;
	uint64_t          screen_vsc_record_us;
	uint32_t          max_cmd_buffers;
	uint32_t          fg_prio;
	uint32_t          bg_prio;

	pthread_mutex_t   lock;
	pthread_cond_t    submit_cond;
	pthread_cond_t    comp_cond;
	pthread_cond_t    urgent_cond;
	az_cmd_ticket_t * submit_head;
	az_cmd_ticket_t * submit_tail;
	az_cmd_ticket_t * comp_head;
	az_cmd_ticket_t * comp_tail;
	bool              submit_in_flight;
	bool              shutting_down;
	pthread_t         submit_thread;
	pthread_t         comp_thread;
};

#ifdef __cplusplus
}
#endif

#endif /* AZ_QUEUE_EXEC_H */
