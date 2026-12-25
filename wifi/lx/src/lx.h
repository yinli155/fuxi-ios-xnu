/* What the files of wifi/lx/src know of one another. */
#ifndef _LX_H_
#define _LX_H_

int	lx_base_init(void);		/* lx_base.c: the thread that counts the ticks and runs the timers */
int	lx_pool_init(void);		/* lx_base.c: the memory the radio reads and writes; 0, or an errno */
int	lx_pool_reset(void);		/* lx_base.c: reset pool & re-map SMMU after PCIe cold reset */
long	lx_stub(const char *name);	/* lx_base.c: what a function that is not there yet does */
void	lx_tell(const char *format, ...) __printflike(1, 2);	/* lx_base.c: a line that is always said (printf: may be kept back) */
void	lx_memory_say(void);		/* lx_base.c: what the layer holds of memory */
void	lx_pause_ms(unsigned ms);	/* lx_base.c: sleep */
void	lx_mark(const char *what);	/* lx_base.c: a point reached, said and waited at if the kernel was asked to */
int	lx_station_scan(void);		/* lx_80211.c: an interface in station mode, a scan, what was heard; 0, or an errno */
int	lx_station_join(void);		/* lx_80211.c: join the network the kernel was given; 0 when frames can pass */
void	lx_station_say(void);		/* lx_80211.c: what has passed since */
void	lx_station_leave(void);		/* lx_80211.c: leave it, and the interface down */
int	lx_station_send(const unsigned char *frame, unsigned long length);	/* lx_80211.c: an Ethernet frame for the network */
int	lx_station_offer(void);	/* lx_80211.c: the station given to the kernel to ask (sys/hakios.sta.h); 0, or an errno */
void	lx_station_withdraw(void);	/* lx_80211.c: ... and taken back */
#ifdef LX12_BUILD
bool	lx_station_ready(void);		/* lx_80211.c: true once ieee80211_register_hw() has succeeded */
bool	lx_mhi_crashed(void);		/* lx_mhi.c: true if MHI_CB_SYS_ERROR / MHI_EE_RDDM observed */
void	lx_mhi_clear_crash(void);	/* lx_mhi.c: clear crash flag before a fresh start */
void	lx_pool_dump_crash(void);	/* lx_base.c: forensic scan of coherent DMA pool after FW crash */
void	lx_diag_dump_last(void);	/* lx12_glue.c: dump latest circular wmi_diag entries on crash */
#endif
extern volatile int lx_stopping;	/* set during shutdown so sleeping waits exit promptly */
extern volatile int lx_in_remove;	/* set during pdrv->remove() so MHI/WMI teardown completes */
void	lx_ticker_set_paused(int paused);
void	lx_napi_quiesce(int pause);

static inline int
lx_abort_wait(void)
{
	return (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&lx_in_remove, __ATOMIC_ACQUIRE) == 0);
}

#endif
