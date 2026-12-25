/*
 * What the driver's files ask of a Linux kernel around them, as far as the files built so far
 * ask it: locks, sleeping and waking, work queues, timers, memory, memory the radio reads and
 * writes, socket buffers, firmware files. The headers that declare all this are FreeBSD's
 * LinuxKPI; FreeBSD's own implementations stand on FreeBSD's kernel and are not used. These
 * stand on the few calls of lx_os.h, which the XNU side gives (drivers/wifi/hakios.lx.c), and are
 * written for a driver that runs on threads only: nothing here is called from an interrupt.
 *
 * Everything that sleeps does so with lx_os_sleep() under the one lock of lx_os.h, and wakes
 * every little while to look again, so that a wake-up that came between a look and the sleep
 * costs milliseconds and nothing else.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callout.h>
#include <sys/kdb.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/pcpu.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/pmap.h>

#include <linux/bottom_half.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/dmi.h>
#include <linux/firmware.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/rhashtable.h>
#include <linux/sched.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <lx_os.h>
#include "lx.h"

#define SLICE_NS	(5 * 1000000ull)	/* how long a sleep lasts before it looks again */

/* ---- saying things ------------------------------------------------------------------------- */

int
printf(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lx_os_print(line);
	return (0);
}

/* A line that is said whatever the kernel does with the others (lx_os_tell()): outcomes, and what has gone wrong. */
void
lx_tell(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lx_os_tell(line);
}

/* A function of a part of the driver that is not built yet (out/stubs.s): its name, a few times; the answer is 0. */
long
lx_stub(const char *name)
{
	static struct {
		const char *name;
		unsigned calls;
	} seen[128];

	for (unsigned i = 0; i < nitems(seen); i++) {
		if (seen[i].name == NULL) {
			seen[i].name = name;
		}
		if (seen[i].name == name) {
			if (seen[i].calls++ < 3) {
				printf("lx: %s() is not there yet: answers 0%s\n", name, seen[i].calls == 3 ? " (said for the last time)" : "");
				lx_mark(name);
			}
			break;
		}
	}
	return (0);
}

/*
 * A point the driver's start has reached. With the kernel's option wifi_lx_step=MS it is also
 * waited at, so that whoever follows the log from outside has the line before what comes next:
 * for finding where a run ends that ends without a word.
 */
void
lx_mark(const char *what)
{
	static unsigned wait = ~0u;

	if (wait == ~0u) {
		wait = lx_os_option("wifi_lx_step");
	}
	if (wait != 0) {
		printf("lx: reached: %s\n", what);
		lx_pause_ms(wait);
	}
}

void
linux_dump_stack(void)
{
}

int linuxkpi_warn_dump_stack;

/* ---- threads, and the time ------------------------------------------------------------------- */

/*
 * FreeBSD's code finds "the current thread" and LinuxKPI's hangs its "current task" on it. A
 * thread of the kernel's gets one of these the first time it is seen here, and keeps it.
 */
static struct lx_thread {
	void *volatile self;			/* lx_os_thread_self() of the thread that has it; NULL: free */
	struct thread td;
	struct task_struct task;
	const void *waiting_on;			/* linux_wait_event_common(): what for, and ... */
	unsigned long long deadline;		/* ... until when (0: for good) */
} lx_threads[24];

static struct lx_thread *
lx_thread(void)
{
	void *self = lx_os_thread_self();

	for (unsigned i = 0; i < nitems(lx_threads); i++) {
		if (lx_threads[i].self == self) {
			return (&lx_threads[i]);
		}
	}
	for (unsigned i = 0; i < nitems(lx_threads); i++) {
		if (lx_threads[i].self == NULL && __sync_bool_compare_and_swap(&lx_threads[i].self, NULL, self)) {
			lx_threads[i].td.td_tid = 100 + i;
			return (&lx_threads[i]);
		}
	}
	lx_os_panic("lx: more threads in the Wi-Fi driver than it has room for");
}

struct thread *
lx_curthread(void)
{
	return (&lx_thread()->td);
}

struct pcpu *
lx_pcpu(void)
{
	static struct pcpu one;			/* (who runs where is nobody's business here) */

	return (&one);
}

static int
alloc_current(struct thread *td, int flags)
{
	struct lx_thread *t = __containerof(td, struct lx_thread, td);

	t->task.task_thread = td;
	t->task.pid = td->td_tid;
	t->task.comm = "wifi";
	atomic_set(&t->task.usage, 1);
	atomic_set(&t->task.state, TASK_RUNNING);
	td->td_lkpi_task = &t->task;
	return (0);
}

int (*lkpi_alloc_current)(struct thread *, int) = alloc_current;

/* What FreeBSD's and LinuxKPI's inline code looks at, and finds at rest. */
u_char kdb_active;
bool scheduler_stopped;
_Bool lse_supported;				/* (atomics the plain way) */
uintptr_t *__start_set_pcpu, *__stop_set_pcpu;	/* (the bounds of a section of per-processor data: there is none) */
volatile int lx_stopping;
volatile int lx_in_remove;

void
local_bh_disable(void)
{
}

void
local_bh_enable(void)
{
}

/*
 * RCU, as far as the driver needs it: readers say when they begin and end to look at something
 * shared, and whoever is about to free such a thing waits until nobody is looking any more
 * (which is more than Linux asks: it waits only for those who were looking already).
 */
static volatile int rcu_readers;

void
linux_rcu_read_lock(unsigned type)
{
	__sync_fetch_and_add(&rcu_readers, 1);
}

void
linux_rcu_read_unlock(unsigned type)
{
	__sync_fetch_and_sub(&rcu_readers, 1);
}

void
linux_synchronize_rcu(unsigned type)
{
	for (unsigned ms = 0; rcu_readers != 0 && ms < 1000; ms++) {
		lx_pause_ms(1);
	}
}

/* A thousand ticks a second, counted by a thread that also runs the timers that have come due. */
int hz = 1000;
unsigned long jiffies;
uint64_t lkpi_msec2hz_rem = 1, lkpi_msec2hz_div = 1, lkpi_msec2hz_max = 0x7fffffff;

static unsigned long long
ticks_to_ns(unsigned long ticks)
{
	return ((unsigned long long)ticks * 1000000ull);
}

static struct timer_list *armed[16];
static struct {
	struct delayed_work *work;		/* to be queued on ... */
	struct workqueue_struct *queue;		/* ... when the ticks have reached ... */
	unsigned long when;
} later[16];
static bool ticker_paused, ticker_busy;

void
lx_ticker_set_paused(int paused)
{
	lx_os_lock();
	ticker_paused = (paused != 0);
	if (ticker_paused) {
		bzero(armed, sizeof(armed));
		bzero(later, sizeof(later));
		while (ticker_busy) {
			lx_os_sleep((const void *)&ticker_busy, SLICE_NS);
		}
	}
	lx_os_unlock();
}

static void
ticker(void *argument)
{
	unsigned long long began = lx_os_nanoseconds();

	for (;;) {
		struct timer_list *due = NULL;
		struct delayed_work *work = NULL;
		struct workqueue_struct *queue = NULL;

		lx_os_lock();
		lx_os_sleep(&jiffies, 2 * 1000000ull);
		jiffies = (unsigned long)((lx_os_nanoseconds() - began) / 1000000ull);
		if (!ticker_paused) {
			for (unsigned i = 0; i < nitems(armed) && due == NULL; i++) {
				if (armed[i] != NULL && (long)(jiffies - armed[i]->expires) >= 0) {
					due = armed[i];
					armed[i] = NULL;
				}
			}
			for (unsigned i = 0; i < nitems(later) && work == NULL; i++) {
				if (later[i].work != NULL && (long)(jiffies - later[i].when) >= 0) {
					work = later[i].work;
					queue = later[i].queue;
					later[i].work = NULL;
				}
			}
			if (due != NULL || work != NULL) {
				ticker_busy = true;
			}
		}
		lx_os_unlock();
		/* (a timer that a part of the driver not built yet would have given its function has none) */
		if (due != NULL && due->function_415 != NULL) {
			due->function_415(due);
		}
		if (work != NULL) {
			linux_queue_work_on(0, queue, &work->work);
		}
		if (due != NULL || work != NULL) {
			lx_os_lock();
			ticker_busy = false;
			lx_os_wakeup((const void *)&ticker_busy);
			lx_os_unlock();
		}
	}
}

/* Work that is to be queued when some time has passed: the thread above does that. */
void
linux_init_delayed_work(struct delayed_work *dwork, work_func_t function)
{
	bzero(dwork, sizeof(*dwork));
	INIT_WORK(&dwork->work, function);
}

bool
linux_queue_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *dwork, unsigned long delay)
{
	int slot = -1;

	if (delay == 0) {
		return (linux_queue_work_on(cpu, wq, &dwork->work));
	}
	lx_os_lock();
	for (unsigned i = 0; i < nitems(later); i++) {
		if (later[i].work == dwork) {
			lx_os_unlock();
			return (false);			/* (it waits already) */
		}
		if (later[i].work == NULL && slot < 0) {
			slot = (int)i;
		}
	}
	if (slot >= 0) {
		later[slot].work = dwork;
		later[slot].queue = wq;
		later[slot].when = jiffies + delay;
	}
	lx_os_unlock();
	if (slot < 0) {
		printf("lx: no room for more work that waits for its time: one piece will not be done\n");
	}
	return (slot >= 0);
}

/* Not to be queued any more, if it waits for its time; true if it did. */
bool
linux_cancel_delayed_work(struct delayed_work *dwork)
{
	bool waited = false;

	lx_os_lock();
	for (unsigned i = 0; i < nitems(later); i++) {
		if (later[i].work == dwork) {
			later[i].work = NULL;
			waited = true;
		}
	}
	lx_os_unlock();
	return (waited);
}

/* (A timer's function that is running on the ticker's thread at this moment is not waited for.) */
int
timer_delete_sync(struct timer_list *timer)
{
	int was = 0;

	lx_os_lock();
	for (unsigned i = 0; i < nitems(armed); i++) {
		if (armed[i] == timer) {
			armed[i] = NULL;
			was = 1;
		}
	}
	lx_os_unlock();
	return (was);
}

void
lx_pause_ms(unsigned ms)
{
	static char nothing;			/* (an address nobody wakes) */

	lx_os_lock();
	lx_os_sleep(&nothing, ms * 1000000ull);
	lx_os_unlock();
}

void
callout_init(struct callout *c, int mpsafe)
{
	bzero(c, sizeof(*c));
}

int
mod_timer(struct timer_list *timer, unsigned long expires)
{
	int was = 0, slot = -1;

	lx_os_lock();
	for (unsigned i = 0; i < nitems(armed); i++) {
		if (armed[i] == timer) {
			was = 1;
			slot = (int)i;
		} else if (armed[i] == NULL && slot < 0) {
			slot = (int)i;
		}
	}
	timer->expires = expires;
	if (slot >= 0) {
		armed[slot] = timer;
	}
	lx_os_unlock();
	if (slot < 0) {
		printf("lx: no room for another timer: one will not fire\n");
	}
	return (was);
}

/* ---- locks ------------------------------------------------------------------------------------ */

/*
 * LinuxKPI makes a Linux mutex of FreeBSD's "sx" and a spinlock of FreeBSD's "mtx". Both are a
 * word here that holds who has the lock; whoever finds it taken sleeps until it is given back.
 * (A spinlock that sleeps is no harm where nothing runs in an interrupt.)
 */
static void
word_lock(volatile uintptr_t *word)
{
	uintptr_t self = (uintptr_t)lx_os_thread_self();

	lx_os_lock();
	while (*word != 0) {
		if (*word == self) {
			lx_os_unlock();
			lx_os_panic("lx: a lock taken twice by the thread that has it");
		}
		lx_os_sleep(word, SLICE_NS);
	}
	*word = self;
	lx_os_unlock();
}

static void
word_unlock(volatile uintptr_t *word)
{
	lx_os_lock();
	*word = 0;
	lx_os_wakeup(word);
	lx_os_unlock();
}

void
sx_init_flags(struct sx *sx, const char *description, int opts)
{
	bzero(sx, sizeof(*sx));
	sx->lock_object.lo_name = description;
}

int
_sx_xlock(struct sx *sx, int opts, const char *file, int line)
{
	word_lock(&sx->sx_lock);
	return (0);
}

void
_sx_xunlock(struct sx *sx, const char *file, int line)
{
	word_unlock(&sx->sx_lock);
}

void
_mtx_init(volatile uintptr_t *c, const char *name, const char *type, int opts)
{
	*c = 0;
}

void
__mtx_lock_flags(volatile uintptr_t *c, int opts, const char *file, int line)
{
	word_lock(c);
}

void
__mtx_unlock_flags(volatile uintptr_t *c, int opts, const char *file, int line)
{
	word_unlock(c);
}

/* ---- waiting for something ---------------------------------------------------------------------- */

void
linux_complete_common(struct completion *c, int all)
{
	lx_os_lock();
	if (all) {
		c->done = UINT_MAX;
	} else if (c->done != UINT_MAX) {
		c->done++;
	}
	lx_os_wakeup(c);
	lx_os_unlock();
}

int
linux_completion_done(struct completion *c)
{
	return (c->done != 0);
}

/* What is left of the time when the completion comes (at least 1), or 0 if it does not. */
unsigned long
linux_wait_for_timeout_common(struct completion *c, unsigned long timeout, int flags)
{
	unsigned long long deadline = lx_os_nanoseconds() + ticks_to_ns(timeout), now;
	unsigned long left = 0;

	lx_os_lock();
	for (;;) {
		if (lx_abort_wait()) {
			break;
		}
		now = lx_os_nanoseconds();
		if (c->done != 0) {
			if (c->done != UINT_MAX) {
				c->done--;
			}
			left = now < deadline ? (unsigned long)((deadline - now) / 1000000ull) : 0;
			left = left == 0 ? 1 : left;
			break;
		}
		if (now >= deadline) {
			break;
		}
		lx_os_sleep(c, deadline - now < SLICE_NS ? deadline - now : SLICE_NS);
	}
	lx_os_unlock();
	return (left);
}

/*
 * wait_event...() is a loop in LinuxKPI's header: look at the condition, call this, look again.
 * It gives the whole time allowed each time round, so when the first round began is kept here.
 */
void
linux_prepare_to_wait(wait_queue_head_t *wqh, wait_queue_t *wq, int state)
{
}

void
linux_finish_wait(wait_queue_head_t *wqh, wait_queue_t *wq)
{
	lx_thread()->waiting_on = NULL;
}

int
linux_wait_event_common(wait_queue_head_t *wqh, wait_queue_t *wq, long timeout, unsigned int state, spinlock_t *lock)
{
	struct lx_thread *t = lx_thread();
	unsigned long long now = lx_os_nanoseconds(), slice = SLICE_NS;

	if (t->waiting_on != wqh) {
		t->waiting_on = wqh;
		t->deadline = timeout == MAX_SCHEDULE_TIMEOUT ? 0 : now + ticks_to_ns((unsigned long)timeout);
	}
	if (t->deadline != 0) {
		if (now >= t->deadline || lx_abort_wait()) {
			return (-EWOULDBLOCK);
		}
		slice = t->deadline - now < slice ? t->deadline - now : slice;
	} else if (lx_abort_wait()) {
		return (-EWOULDBLOCK);
	}
	if (lock != NULL) {
		spin_unlock_irq(lock);
	}
	lx_os_lock();
	lx_os_sleep(wqh, slice);
	lx_os_unlock();
	if (lock != NULL) {
		spin_lock_irq(lock);
	}
	return (0);
}

void
linux_wake_up(wait_queue_head_t *wqh, unsigned int state, int nr, bool locked)
{
	lx_os_lock();
	lx_os_wakeup(wqh);
	lx_os_unlock();
}

int
autoremove_wake_function(wait_queue_t *wq, unsigned int state, int flags, void *key)
{
	return (1);
}

/* ---- work queues ------------------------------------------------------------------------------ */

/*
 * A queue is a thread and a list of the work waiting for it: work runs one piece at a time in
 * the order it was queued, which is what an "ordered" queue promises and more than the other
 * kinds do. A piece of work that is queued while it waits is not queued twice; one that is
 * queued while it runs runs again.
 */
enum { WORK_IDLE = 0, WORK_QUEUED = 2 };

struct lx_workqueue {
	struct workqueue_struct shown;		/* what LinuxKPI's headers know of a queue (nothing of it is used) */
	struct work_struct *waiting[256];
	unsigned first, count;
	struct work_struct *running;
	void *thread;
	char name[24];
};

static void
worker(void *argument)
{
	struct lx_workqueue *queue = argument;
	struct work_struct *work;

	queue->thread = lx_os_thread_self();
	for (;;) {
		lx_os_lock();
		queue->running = NULL;
		lx_os_wakeup(&queue->running);
		while (queue->count == 0) {
			lx_os_sleep(queue, SLICE_NS);
		}
		work = queue->waiting[queue->first];
		queue->first = (queue->first + 1) % nitems(queue->waiting);
		queue->count--;
		queue->running = work;
		atomic_set(&work->state, WORK_IDLE);
		lx_os_unlock();
		work->func(work);
	}
}

struct workqueue_struct *
linux_create_workqueue_common(const char *name, int cpus)
{
	struct lx_workqueue *queue = lx_os_alloc(sizeof(*queue));

	if (queue == NULL) {
		return (NULL);
	}
	strlcpy(queue->name, name, sizeof(queue->name));
	if (lx_os_thread(queue->name, worker, queue) != 0) {
		lx_os_free(queue, sizeof(*queue));
		return (NULL);
	}
	return (&queue->shown);
}

void
linux_destroy_workqueue(struct workqueue_struct *wq)
{
	/* (its thread stays, asleep: queues are made once here and never given up while the kernel runs) */
}

bool
linux_queue_work_on(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
	struct lx_workqueue *queue = __containerof(wq, struct lx_workqueue, shown);
	bool queued = false;

	lx_os_lock();
	if (atomic_read(&work->state) == WORK_IDLE && queue->count < nitems(queue->waiting)) {
		atomic_set(&work->state, WORK_QUEUED);
		work->work_queue = wq;
		queue->waiting[(queue->first + queue->count++) % nitems(queue->waiting)] = work;
		lx_os_wakeup(queue);
		queued = true;
	}
	lx_os_unlock();
	return (queued);
}

/* Not to run any more if it waits; and if it runs, until it has ended (unless it is the caller that runs it). */
bool
linux_cancel_work_sync(struct work_struct *work)
{
	struct lx_workqueue *queue;
	bool waited = false;

	if (work->work_queue == NULL) {
		return (false);
	}
	queue = __containerof(work->work_queue, struct lx_workqueue, shown);
	lx_os_lock();
	for (unsigned i = 0; i < queue->count; i++) {
		unsigned at = (queue->first + i) % nitems(queue->waiting);

		if (queue->waiting[at] == work) {
			for (; i + 1 < queue->count; i++) {
				queue->waiting[(queue->first + i) % nitems(queue->waiting)] =
				    queue->waiting[(queue->first + i + 1) % nitems(queue->waiting)];
			}
			queue->count--;
			atomic_set(&work->state, WORK_IDLE);
			waited = true;
			break;
		}
	}
	while (queue->running == work && queue->thread != lx_os_thread_self()) {
		lx_os_sleep(&queue->running, SLICE_NS);
		waited = true;
	}
	lx_os_unlock();
	return (waited);
}

bool
linux_cancel_delayed_work_sync(struct delayed_work *dwork)
{
	bool waited = linux_cancel_delayed_work(dwork);

	return (linux_cancel_work_sync(&dwork->work) || waited);
}

void
linux_work_fn(void *context, int pending)
{
	/* (the function FreeBSD's task queues would call; LinuxKPI's headers want its address) */
}

/* ---- memory ------------------------------------------------------------------------------------- */

/* kmalloc(): the size goes in front, because kfree() is not told it. */
static volatile long allocations, allocated;	/* pieces out now, and their bytes: for lx_memory_say() */

#ifdef LX12_BUILD
static void *pool_kmalloc_slot(size_t size);
static bool pool_kfree_slot(const void *memory);
#endif

static void *
lkpi_kmalloc_host(size_t size)
{
	size_t *block = lx_os_alloc(size + 16);

	if (block == NULL) {
		return (NULL);
	}
	block[0] = size + 16;
	__sync_fetch_and_add(&allocations, 1);
	__sync_fetch_and_add(&allocated, (long)(size + 16));
	return (block + 2);
}

void *
lkpi_kmalloc(size_t size, gfp_t flags)
{
#ifdef LX12_BUILD
	void *slot_mem = pool_kmalloc_slot(size);

	if (slot_mem != NULL) {
		return (slot_mem);
	}
#endif
	return (lkpi_kmalloc_host(size));
}

void
lkpi_kfree(const void *memory)
{
	size_t *block = (size_t *)(uintptr_t)memory - 2;

	if (memory != NULL) {
#ifdef LX12_BUILD
		if (pool_kfree_slot(memory)) {
			return;
		}
#endif
		__sync_fetch_and_sub(&allocations, 1);
		__sync_fetch_and_sub(&allocated, (long)block[0]);
		lx_os_free(block, block[0]);
	}
}

void *
_ioremap_attr(vm_paddr_t physical, unsigned long size, int attributes)
{
	return (lx_os_map_registers(physical, size));
}

void
iounmap(void *address)
{
}

/*
 * Memory the radio itself reads and writes: its rings, and the buffers it fills. The radio
 * reaches memory through the SoC's SMMU, which lets it see what it has been shown and nothing
 * else; so all such memory comes out of one piece, taken once, which the kernel's side shows
 * the radio and says the radio's address of (lx_os_radio_memory()). That piece is not behind
 * the processor's cache: there is nothing to do between our writing and the radio's reading,
 * or the other way round. The first part of it is handed out for good, a stretch at a time
 * (rings); the rest is slots of one size, taken and given back (buffers).
 */
#ifdef LX12_BUILD
#define POOL_SIZE	(144u << 20)
#define POOL_RINGS	(64u << 20)
#else
#define POOL_SIZE	(44u << 20)
#define POOL_RINGS	(12u << 20)		/* (the data path's rings and link descriptors come to about 6 MB) */
#endif
#define POOL_SLOT	4096u
#define POOL_SLOTS	((POOL_SIZE - POOL_RINGS) / POOL_SLOT)

#ifdef LX12_BUILD
#define POOL_BLOCKS_MAX	4096u
struct lx_dma_block {
	uint32_t off;
	uint32_t size;
	bool used;
};
#endif

static struct {
	uint8_t *memory;
	unsigned long long address;		/* the radio's, of the first byte */
	uint32_t rings_used;
#ifdef LX12_BUILD
	struct lx_dma_block blocks[POOL_BLOCKS_MAX];
	uint32_t block_count;
#endif
	uint32_t free_slots[POOL_SLOTS], free_count;
} pool;

int
lx_pool_init(void)
{
	if (pool.memory != NULL) {
		return (0);
	}
	pool.memory = lx_os_radio_memory(POOL_SIZE, &pool.address);
	if (pool.memory == NULL) {
		return (ENOMEM);
	}
#ifdef LX12_BUILD
	pool.blocks[0].off = 0;
	pool.blocks[0].size = POOL_RINGS;
	pool.blocks[0].used = false;
	pool.block_count = 1;
#endif
	for (uint32_t i = 0; i < POOL_SLOTS; i++) {
		pool.free_slots[i] = POOL_SLOTS - 1 - i;
	}
	pool.free_count = POOL_SLOTS;
	printf("lx: %u MB for the radio to read and write; it knows them from %#llx on\n", POOL_SIZE >> 20, pool.address);
	return (0);
}

int
lx_pool_reset(void)
{
	unsigned long long new_addr = 0;

	if (pool.memory == NULL) {
		return (lx_pool_init());
	}
	if (lx_os_radio_memory(POOL_SIZE, &new_addr) == NULL) {
		return (ENOMEM);
	}
	lx_os_lock();
	pool.address = new_addr;
	pool.rings_used = 0;
#ifdef LX12_BUILD
	memset(pool.blocks, 0, sizeof(pool.blocks));
	pool.blocks[0].off = 0;
	pool.blocks[0].size = POOL_RINGS;
	pool.blocks[0].used = false;
	pool.block_count = 1;
#endif
	for (uint32_t i = 0; i < POOL_SLOTS; i++) {
		pool.free_slots[i] = POOL_SLOTS - 1 - i;
	}
	pool.free_count = POOL_SLOTS;
	lx_os_unlock();
	printf("lx: pool reset for retry; radio knows %u MB from %#llx on\n", POOL_SIZE >> 20, pool.address);
	return (0);
}

static bool
in_pool(const void *memory, size_t size)
{
	return ((const uint8_t *)memory >= pool.memory && (const uint8_t *)memory + size <= pool.memory + POOL_SIZE);
}

void *
linux_dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flag)
{
#ifdef LX12_BUILD
	uint32_t req = (uint32_t)roundup2(size, 64);
	uint32_t align = 64u;
	uint32_t found = UINT32_MAX, best_start = 0, best_pad = 0;

	if (req == 0)
		req = 64u;
	if (req >= (1u << 20)) {
		req = (uint32_t)roundup2(req, 4096u);
		align = (2u << 20);
	} else if (req >= 0x10000u) {
		req = (uint32_t)roundup2(req, 4096u);
		align = 0x10000u;
	} else if (req >= 4096u) {
		req = (uint32_t)roundup2(req, 4096u);
		align = 4096u;
	}
	lx_os_lock();
	if (pool.memory == NULL) {
		lx_os_unlock();
		return (NULL);
	}
	for (uint32_t i = 0; i < pool.block_count; i++) {
		struct lx_dma_block *b = &pool.blocks[i];
		uint64_t bus;
		uint32_t pad, need_extra;
		if (b->used)
			continue;
		bus = pool.address + b->off;
		pad = (uint32_t)(((bus + align - 1ull) & ~((uint64_t)align - 1ull)) - bus);
		if (b->size < pad + req)
			continue;
		need_extra = (pad != 0 ? 1u : 0u) + (b->size > pad + req ? 1u : 0u);
		if (pool.block_count + need_extra > POOL_BLOCKS_MAX)
			continue;
		found = i;
		best_start = b->off + pad;
		best_pad = pad;
		break;
	}
	if (found == UINT32_MAX) {
		lx_os_unlock();
		printf("lx: no room for %u bytes of coherent DMA (align=%u used=%u)\n", req, align, pool.rings_used);
		return (NULL);
	}
	{
		struct lx_dma_block orig = pool.blocks[found];
		uint32_t extra = (best_pad != 0 ? 1u : 0u) + (orig.size > best_pad + req ? 1u : 0u);
		uint32_t at = found;
		if (extra > 0) {
			memmove(&pool.blocks[found + 1 + extra], &pool.blocks[found + 1],
			    (pool.block_count - found - 1) * sizeof(struct lx_dma_block));
			pool.block_count += extra;
		}
		if (best_pad != 0) {
			pool.blocks[at++] = (struct lx_dma_block){ orig.off, best_pad, false };
		}
		pool.blocks[at] = (struct lx_dma_block){ best_start, req, true };
		if (orig.size > best_pad + req) {
			pool.blocks[at + 1] = (struct lx_dma_block){ best_start + req, orig.size - best_pad - req, false };
		}
		pool.rings_used += req;
	}
	lx_os_unlock();
	bzero(pool.memory + best_start, req);
	*dma_handle = pool.address + best_start;
	if (req >= 0x10000u) {
		printf("lx: dma_alloc req=%zu (->%u) align=%#x -> iova=%#llx used=%u\n",
		    size, req, align, (unsigned long long)*dma_handle, pool.rings_used);
	}
	return (pool.memory + best_start);
#else
	uint32_t at;

	size = roundup2(size, 64);
	lx_os_lock();
	at = pool.rings_used;
	if (pool.memory == NULL || at + size > POOL_RINGS) {
		lx_os_unlock();
		printf("lx: no room for %zu more bytes of rings\n", size);
		return (NULL);
	}
	pool.rings_used += size;
	lx_os_unlock();
	bzero(pool.memory + at, size);
	*dma_handle = pool.address + at;
	return (pool.memory + at);
#endif
}

void
kmem_free(void *address, vm_size_t size)
{
#ifdef LX12_BUILD
	uint8_t *p = (uint8_t *)address;
	uint32_t off;
	if (p == NULL || pool.memory == NULL || p < pool.memory || p >= pool.memory + POOL_RINGS)
		return;
	off = (uint32_t)(p - pool.memory);
	lx_os_lock();
	for (uint32_t i = 0; i < pool.block_count; i++) {
		if (pool.blocks[i].off == off && pool.blocks[i].used) {
			pool.blocks[i].used = false;
			if (pool.rings_used >= pool.blocks[i].size)
				pool.rings_used -= pool.blocks[i].size;
			if (i + 1 < pool.block_count && !pool.blocks[i + 1].used) {
				pool.blocks[i].size += pool.blocks[i + 1].size;
				memmove(&pool.blocks[i + 1], &pool.blocks[i + 2],
				    (pool.block_count - i - 2) * sizeof(struct lx_dma_block));
				pool.block_count--;
			}
			if (i > 0 && !pool.blocks[i - 1].used) {
				pool.blocks[i - 1].size += pool.blocks[i].size;
				memmove(&pool.blocks[i], &pool.blocks[i + 1],
				    (pool.block_count - i - 1) * sizeof(struct lx_dma_block));
				pool.block_count--;
			}
			break;
		}
	}
	lx_os_unlock();
#else
	/* (dma_free_coherent() ends here: rings are not given back) */
#endif
}

#ifdef LX12_BUILD
/*
 * Allocate DMA-reachable kmalloc() buffers (>= 64 bytes) from POOL_SLOTS while
 * keeping a small reserve (512 slots) for sk_buff packet data, and fall back
 * to POOL_RINGS up to 64 KB if slots run low or size exceeds POOL_SLOT.
 */
static void *
pool_kmalloc_slot(size_t size)
{
	uint8_t *slot_mem = NULL;

	if (pool.memory == NULL || size < 64u) {
		return (NULL);
	}
	if (size <= POOL_SLOT) {
		lx_os_lock();
		if (pool.free_count > 512u) {
			uint32_t slot = pool.free_slots[--pool.free_count];
			slot_mem = pool.memory + POOL_RINGS + (size_t)slot * POOL_SLOT;
		}
		lx_os_unlock();
		if (slot_mem != NULL) {
			bzero(slot_mem, size);
			return (slot_mem);
		}
	}
	if (size <= 65536u) {
		dma_addr_t dummy_dma = 0;

		return (linux_dma_alloc_coherent(NULL, size, &dummy_dma, GFP_ATOMIC));
	}
	return (NULL);
}

static bool
pool_kfree_slot(const void *memory)
{
	const uint8_t *p = (const uint8_t *)memory;

	if (memory == NULL || pool.memory == NULL || !in_pool(memory, 1)) {
		return (false);
	}
	if (p < pool.memory + POOL_RINGS) {
		kmem_free((void *)(uintptr_t)memory, 0);
		return (true);
	}
	{
		size_t off = (size_t)(p - (pool.memory + POOL_RINGS));
		if ((off % POOL_SLOT) == 0) {
			uint32_t idx = (uint32_t)(off / POOL_SLOT);
			lx_os_lock();
			if (pool.free_count < POOL_SLOTS) {
				pool.free_slots[pool.free_count++] = idx;
			}
			lx_os_unlock();
			return (true);
		}
	}
	return (false);
}

static bool
lx_crash_ascii_match(const char *s, size_t len)
{
	static const char *const keys[] = {
		"Asserted", "PHY M3", "ERR_FATAL", "err_fatal", "cmnos_thread",
		"Assert", "ASSERT", "Fatal", "FATAL", "Panic", "PANIC",
		"Crash", "CRASH", "Fault", "FAULT", "Coredump", "COREDUMP",
		"Hang", "HANG", "XPA", "FEM", "timeout", "TIMEOUT",
		"WMI_START_SCAN", "wal_", "whal_", "halphy", "hal_phy"
	};

	if (len < 12)
		return (false);
	for (size_t i = 0; i + 1 < len; i++) {
		if (s[i] == '%' && (s[i + 1] == 'x' || s[i + 1] == 'd' ||
		    s[i + 1] == 's' || s[i + 1] == 'u' || s[i + 1] == 'p' ||
		    s[i + 1] == 'l' || s[i + 1] == '0'))
			return (false);
	}
	for (size_t k = 0; k < nitems(keys); k++) {
		size_t klen = strlen(keys[k]);
		if (len < klen)
			continue;
		for (size_t i = 0; i + klen <= len; i++) {
			if (memcmp(s + i, keys[k], klen) == 0)
				return (true);
		}
	}
	return (false);
}

void
lx_pool_dump_crash(void)
{
	struct {
		uint32_t off;
		uint32_t size;
	} blks[16];
	uint32_t nblks = 0;
	uint8_t *mem;
	unsigned long long addr;
	unsigned ptr_hits = 0, str_hits = 0;

	lx_os_lock();
	mem = pool.memory;
	addr = pool.address;
	if (mem != NULL) {
		for (uint32_t i = 0; i < pool.block_count && nblks < nitems(blks); i++) {
			if (pool.blocks[i].used && pool.blocks[i].size >= (1u << 20)) {
				blks[nblks].off = pool.blocks[i].off;
				blks[nblks].size = pool.blocks[i].size;
				nblks++;
			}
		}
	}
	lx_os_unlock();

	if (mem == NULL || nblks == 0) {
		lx_tell("lx: crash-pool empty\n");
		return;
	}

	lx_tell("lx: crash-pool scan blocks=%u base=%#llx\n", nblks, addr);
	for (uint32_t bi = 0; bi < nblks; bi++) {
		uint32_t off = blks[bi].off;
		uint32_t sz = blks[bi].size;
		const uint8_t *p = mem + off;
		unsigned long long iova = addr + off;

		lx_tell("lx: crash-blk[%u] iova=%#llx size=%u\n", bi, iova, sz);
		if (sz >= 0x1ec180u) {
			for (uint32_t ho = 0x1ec000u; ho < 0x1ec180u; ho += 16u) {
				const uint32_t *hw = (const uint32_t *)(p + ho);
				if ((hw[0] | hw[1] | hw[2] | hw[3]) != 0u) {
					lx_tell("lx: dram+1ec[%03x] %08x %08x %08x %08x\n",
					    ho - 0x1ec000u, hw[0], hw[1], hw[2], hw[3]);
				}
			}
		}

		for (uint32_t woff = 0; woff + 4u <= sz && ptr_hits < 8u; woff += 4u) {
			uint32_t w0 = *(const uint32_t *)(p + woff);
			uint32_t w1 = (woff + 8u <= sz) ? *(const uint32_t *)(p + woff + 4u) : 0u;
			bool match = (w0 == 0x014feeb3u);

			if (!match && w0 == 0x496u && w1 >= 0x01400000u && w1 <= 0x01c00000u)
				match = true;
			if (!match && w1 == 0x496u && w0 >= 0x01400000u && w0 <= 0x01c00000u)
				match = true;
			if (match) {
				uint32_t s0 = (woff >= 32u) ? (woff - 32u) : 0u;
				uint32_t e0 = min(sz & ~3u, woff + 64u);
				lx_tell("lx: crash-ptr#%u blk=%u+%#x iova=%#llx w0=%#x w1=%#x\n",
				    ++ptr_hits, bi, woff, iova + woff, w0, w1);
				for (uint32_t cur = s0; cur + 16u <= e0; cur += 16u) {
					const uint32_t *dw = (const uint32_t *)(p + cur);
					lx_tell("lx:   +%#x: %08x %08x %08x %08x\n",
					    cur, dw[0], dw[1], dw[2], dw[3]);
				}
			}
		}

		for (uint32_t pos = 0; pos < sz && str_hits < 48u; ) {
			if (p[pos] < 0x20u || p[pos] > 0x7eu) {
				pos++;
				continue;
			}
			uint32_t end = pos;
			while (end < sz && p[end] >= 0x20u && p[end] <= 0x7eu && end - pos < 160u)
				end++;
			size_t slen = end - pos;
			if (lx_crash_ascii_match((const char *)(p + pos), slen)) {
				char buf[129];
				size_t copy = slen < 128u ? slen : 128u;
				memcpy(buf, p + pos, copy);
				buf[copy] = '\0';
				lx_tell("lx: crash-str#%u %#llx+%#x: %s\n",
				    ++str_hits, iova, pos, buf);
			}
			pos = end + 1u;
		}
	}
	lx_tell("lx: crash-pool done ptr_hits=%u str_hits=%u\n", ptr_hits, str_hits);
}
#endif

/*
 * Linux's memory for a device that need not be coherent: the same piece. (The data path takes a
 * few kilobytes of it for every traffic class of a station it meets, and gives them back when
 * the station goes: here they stay taken, like the rings.)
 */
void *
dma_alloc_noncoherent(struct device *dev, size_t size, dma_addr_t *handle, enum dma_data_direction direction, gfp_t gfp)
{
	return (linux_dma_alloc_coherent(dev, size, handle, gfp));
}

void
dma_free_noncoherent(struct device *dev, size_t size, void *memory, dma_addr_t handle, enum dma_data_direction direction)
{
}

/*
 * FreeBSD's question for the physical address of memory, which LinuxKPI asks before it hands
 * memory to a device. Here the answer is the radio's address, for memory of the pool; no other
 * memory has one (0, which lkpi_dma_map_phys() below then refuses).
 */
vm_paddr_t
pmap_kextract(vm_offset_t va)
{
	return (in_pool((void *)va, 1) ? pool.address + ((uint8_t *)va - pool.memory) : 0);
}

/* A buffer handed to the radio: it must be the pool's. */
dma_addr_t
lkpi_dma_map_phys(struct device *dev, vm_paddr_t address, size_t length, enum dma_data_direction direction, unsigned long attributes)
{
	if (address < pool.address || address + length > pool.address + POOL_SIZE) {
		printf("lx: memory is given to the radio that it cannot reach (%zu bytes, pa=%#llx pool=%#llx free=%u rings=%u KB)\n",
		    length, (unsigned long long)address, (unsigned long long)pool.address,
		    pool.free_count, pool.rings_used >> 10);
		return (DMA_MAPPING_ERROR);
	}
#ifdef LX12_BUILD
	/*
	 * Disable WMI_PDEV_PARAM_IDLE_PS_CONFIG (44) IMPS lightsleep and keep WCN7850 in
	 * Single-MAC Mode (SMM, non-DBS) instead of dual-MAC DBS/SBS:
	 * - WCN7850 on SM8550 stalls inside _whal_pmm_wlan_pwr_seq_partial_wake when waking from IMPS.
	 * - DBS/SBS MAC1 stalls inside whal_power_enter_lightsleep polling DMAC_M1_R0_DMCMN_DMAC_IDLE
	 *   (stuck at 0x02850cd0) when dbsmgr switches back to SMM.
	 * - In WCN7850 linux-firmware amss.bin, 0x401e (WMI_PDEV_SET_HW_MODE_CMDID) is a reply-only stub,
	 *   while 0x401f (WMI_PDEV_SET_MAC_CONFIG_CMDID, same 28-byte size, TLV tag 0x204) updates
	 *   dbsmgr scan_config and fw_mode_config, and 0x3001 (WMI_START_SCAN_CMDID) checks
	 *   scan_ctrl_flags_ext[1:0] == 1 (WMI_SCAN_DBS_POLICY_FORCE_NONDBS) to force single-MAC scan.
	 */
	if (direction == DMA_TO_DEVICE && length == 28u) {
		uint8_t *pkt = pool.memory + (address - pool.address);
		uint32_t w[7];

		memcpy(w, pkt, sizeof(w));
		if (((w[0] >> 16) & 0xffffu) == 20u &&
		    (w[2] & 0x00ffffffu) == 0x4003u &&
		    w[3] == 0x0052000cu) {
			static uint32_t param_logs;
			if (param_logs++ < 32u)
				lx_tell("lx: WMI_PDEV_SET_PARAM pdev=%u id=%u val=%#x\n",
				    w[4], w[5], w[6]);
			if (w[5] == 44u && w[6] != 0u) {
				uint32_t zero = 0u;
				lx_tell("lx: WMI_PDEV_PARAM_IDLE_PS_CONFIG (44) pdev=%u disabled (%u -> 0)\n",
				    w[4], w[6]);
				memcpy(pkt + 24, &zero, sizeof(zero));
			}
		} else if (((w[0] >> 16) & 0xffffu) == 20u &&
		    (w[2] & 0x00ffffffu) == 0x401eu &&
		    w[3] == 0x0203000cu &&
		    w[4] == 0u &&
		    w[5] == 1u) {
			uint32_t cmd_id = (w[2] & 0xff000000u) | 0x401fu;
			uint32_t tlv_hdr = 0x0204000cu;
			uint32_t zero = 0u;
			lx_tell("lx: WMI_PDEV_SET_HW_MODE (0x401e) -> WMI_PDEV_SET_MAC_CONFIG (0x401f) pdev=%u scan_cfg=0 fw_mode_cfg=0\n",
			    w[4]);
			memcpy(pkt + 8, &cmd_id, sizeof(cmd_id));
			memcpy(pkt + 12, &tlv_hdr, sizeof(tlv_hdr));
			memcpy(pkt + 20, &zero, sizeof(zero));
			memcpy(pkt + 24, &zero, sizeof(zero));
		} else if (((w[0] >> 16) & 0xffffu) == 20u &&
		    (w[2] & 0x00ffffffu) == 0x3a002u &&
		    w[6] < 600000u) {
			uint32_t delay_ms = 600000u;
			lx_tell("lx: WMI_11D_SCAN_START (0x3a002) vdev=%u period=%u start_interval %u -> %u ms (deferred)\n",
			    w[4], w[5], w[6], delay_ms);
			memcpy(pkt + 24, &delay_ms, sizeof(delay_ms));
		}
	} else if (direction == DMA_TO_DEVICE && length >= 172u) {
		uint8_t *pkt = pool.memory + (address - pool.address);
		uint32_t w[4];

		memcpy(w, pkt, sizeof(w));
		uint32_t eid = w[0] & 0xffu;
		uint32_t plen = (w[0] >> 16) & 0xffffu;
		if (eid == 2u && plen >= 164u && plen + 8u <= length &&
		    (w[2] & 0x00ffffffu) == 0x3001u &&
		    (w[3] & 0xffffu) >= 0x9cu) {
			uint32_t flags = 0u, nchan = 0u, ext = 0u, new_ext;
			memcpy(&flags, pkt + 12 + 0x3c, sizeof(flags));
			memcpy(&nchan, pkt + 12 + 0x44, sizeof(nchan));
			memcpy(&ext, pkt + 12 + 0x8c, sizeof(ext));
			new_ext = (ext & ~0x3u) | 0x1u;
			memcpy(pkt + 12 + 0x8c, &new_ext, sizeof(new_ext));
			lx_tell("lx: WMI_START_SCAN (0x3001) len=%zu tlv=%#x nchan=%u flags=%#x ext=%#x -> %#x (FORCE_NONDBS)\n",
			    length, w[3], nchan, flags, ext, new_ext);
		}
	}
#endif
	return (address);
}

void
lkpi_dma_unmap(struct device *dev, dma_addr_t address, size_t length, enum dma_data_direction direction, unsigned long attributes)
{
	(void)dev;
	(void)address;
	(void)length;
	(void)direction;
	(void)attributes;
#ifdef LX12_BUILD
	if (direction == DMA_FROM_DEVICE && length >= 64u &&
	    address >= pool.address && address + 64u <= pool.address + POOL_SIZE) {
		const uint8_t *pkt = pool.memory + (address - pool.address);
		uint32_t w[10];

		memcpy(w, pkt, sizeof(w));
		uint32_t eid = w[0] & 0xffu;
		uint32_t plen = (w[0] >> 16) & 0xffffu;
		if ((eid == 1u || eid == 2u) && plen >= 12u && plen <= length - 8u) {
			uint32_t ev = w[2] & 0x00ffffffu;
			if (ev == 0x4010u || ev == 0x4011u || ev == 0x4012u || ev == 0x1d00au) {
				lx_tell("lx: wmi_rx ev=%#x ep=%u plen=%u w3..9=%#x,%#x,%#x,%#x,%#x,%#x,%#x\n",
				    ev, eid, plen, w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
			}
		}
	}
#endif
}

void
linuxkpi_dma_sync(struct device *dev, dma_addr_t address, size_t length, bus_dmasync_op_t op)
{
}

/* ---- socket buffers --------------------------------------------------------------------------- */

/* The buffer's description and what LinuxKPI keeps behind it come from kmalloc(); its data is a slot of the pool. */
struct sk_buff *
linuxkpi_dev_alloc_skb(size_t size, gfp_t gfp)
{
	size_t all = roundup2(sizeof(struct sk_buff), 64) + sizeof(struct skb_shared_info) + 64;
	struct sk_buff *skb;
	uint8_t *raw;
	uint32_t slot;

	if (size + NET_SKB_PAD > POOL_SLOT) {
		printf("lx: a buffer of %zu bytes is asked for; the slots are %u\n", size, POOL_SLOT);
		return (NULL);
	}
	raw = lkpi_kmalloc_host(all);
	if (raw == NULL) {
		return (NULL);
	}
	lx_os_lock();
	if (pool.free_count == 0) {
		static unsigned no_buf_logged;
		lx_os_unlock();
		lkpi_kfree(raw);
		if (no_buf_logged++ < 8u)
			lx_tell("lx: no buffer left (%u/%u slots used, %u KB rings)\n",
			    POOL_SLOTS, POOL_SLOTS, pool.rings_used >> 10);
		return (NULL);
	}
	slot = pool.free_slots[--pool.free_count];
	lx_os_unlock();
	skb = (struct sk_buff *)roundup2((uintptr_t)raw, 64);
	skb->m = raw;				/* (the field FreeBSD keeps for what is behind a buffer) */
	skb->prev = skb->next = skb;
	skb->shinfo = (struct skb_shared_info *)((uint8_t *)skb + roundup2(sizeof(struct sk_buff), 64));
	skb->truesize = size + NET_SKB_PAD;
	skb->head = skb->data = pool.memory + POOL_RINGS + (size_t)slot * POOL_SLOT;
	skb_reset_tail_pointer(skb);
	skb->end = skb->head + size + NET_SKB_PAD;
	skb_reserve(skb, NET_SKB_PAD);
	return (skb);
}

void
linuxkpi_kfree_skb(struct sk_buff *skb)
{
	if (skb == NULL) {
		return;
	}
	if (in_pool(skb->head, 1) && skb->head >= pool.memory + POOL_RINGS) {
		uint32_t idx = (uint32_t)((skb->head - (pool.memory + POOL_RINGS)) / POOL_SLOT);
		lx_os_lock();
		if (pool.free_count < POOL_SLOTS)
			pool.free_slots[pool.free_count++] = idx;
		else
			lx_tell("lx: free_slots overflow (%u)\n", pool.free_count);
		lx_os_unlock();
	}
	lkpi_kfree(skb->m);
}

/* ---- firmware files ---------------------------------------------------------------------------- */

int
linuxkpi_firmware_request_nowarn(const struct linuxkpi_firmware **out, const char *name, struct device *dev)
{
	struct linuxkpi_firmware *fw;
	const void *data = NULL;
	unsigned long size = 0;
	int error = lx_os_firmware(name, &data, &size);

	printf("lx: the driver asks for the file \"%s\": %s\n", name, error == 0 ? "there" : "not there");
	if (error != 0) {
		return (-ENOENT);
	}
	fw = lkpi_kmalloc(sizeof(*fw), GFP_KERNEL);
	if (fw == NULL) {
		return (-ENOMEM);
	}
	fw->size = size;
	fw->data = data;
	*out = fw;
	return (0);
}

#ifdef LX12_BUILD
int
linuxkpi_request_firmware(const struct linuxkpi_firmware **out, const char *name, struct device *dev)
{
	return (linuxkpi_firmware_request_nowarn(out, name, dev));
}
#endif

void
linuxkpi_release_firmware(const struct linuxkpi_firmware *fw)
{
	lkpi_kfree(fw);
}

/* ---- what the files built so far name and do not get to --------------------------------------------- */

/*
 * Numbered things (Linux's "idr": the driver numbers the frames it has handed to the firmware
 * and finds them again by number). Here a table that grows, hung where FreeBSD's keeps its tree.
 */
struct lx_ids {
	int size;
	void *things[];
};

void
idr_init(struct idr *idr)
{
	bzero(idr, sizeof(*idr));
}

void
idr_destroy(struct idr *idr)
{
	struct lx_ids *ids = (struct lx_ids *)idr->top;

	if (ids != NULL) {
		lx_os_free(ids, sizeof(*ids) + ids->size * sizeof(void *));
	}
	idr->top = NULL;
}

/* The lowest free number from `start` up to but not `end` (0 or less: no limit), or -ENOSPC. */
int
idr_alloc(struct idr *idr, void *thing, int start, int end, gfp_t gfp)
{
	struct lx_ids *ids, *more;
	int id, size;

	lx_os_lock();
	ids = (struct lx_ids *)idr->top;
	for (id = start < 0 ? 0 : start; ids != NULL && id < ids->size && ids->things[id] != NULL; id++) {
	}
	if (end > 0 && id >= end) {
		lx_os_unlock();
		return (-ENOSPC);
	}
	if (ids == NULL || id >= ids->size) {
		size = id + 64;
		lx_os_unlock();
		more = lx_os_alloc(sizeof(*more) + size * sizeof(void *));
		if (more == NULL) {
			return (-ENOMEM);
		}
		lx_os_lock();
		ids = (struct lx_ids *)idr->top;
		if (ids != NULL && ids->size >= size) {		/* (somebody else has made it grow meanwhile) */
			lx_os_unlock();
			lx_os_free(more, sizeof(*more) + size * sizeof(void *));
			return (idr_alloc(idr, thing, start, end, gfp));
		}
		more->size = size;
		if (ids != NULL) {
			memcpy(more->things, ids->things, ids->size * sizeof(void *));
		}
		idr->top = (struct idr_layer *)more;
		lx_os_unlock();
		if (ids != NULL) {
			lx_os_free(ids, sizeof(*ids) + ids->size * sizeof(void *));
		}
		return (idr_alloc(idr, thing, start, end, gfp));
	}
	ids->things[id] = thing;
	lx_os_unlock();
	return (id);
}

void *
idr_find(struct idr *idr, int id)
{
	struct lx_ids *ids;
	void *thing;

	lx_os_lock();
	ids = (struct lx_ids *)idr->top;
	thing = ids != NULL && id >= 0 && id < ids->size ? ids->things[id] : NULL;
	lx_os_unlock();
	return (thing);
}

void *
idr_remove(struct idr *idr, int id)
{
	struct lx_ids *ids;
	void *thing = NULL;

	lx_os_lock();
	ids = (struct lx_ids *)idr->top;
	if (ids != NULL && id >= 0 && id < ids->size) {
		thing = ids->things[id];
		ids->things[id] = NULL;
	}
	lx_os_unlock();
	return (thing);
}

int
idr_for_each(struct idr *idr, int (*function)(int id, void *p, void *data), void *data)
{
	int answer = 0;

	for (int id = 0; answer == 0; id++) {
		struct lx_ids *ids;
		void *thing;

		lx_os_lock();
		ids = (struct lx_ids *)idr->top;
		if (ids == NULL || id >= ids->size) {
			lx_os_unlock();
			break;
		}
		thing = ids->things[id];
		lx_os_unlock();
		if (thing != NULL) {
			answer = function(id, thing, data);
		}
	}
	return (answer);
}

/*
 * Things found by a key inside them (linux/rhashtable.h, ours). The chains are changed and walked
 * under the layer's lock; that a thing found stays there while it is used is the caller's
 * business, as it is under Linux.
 */
static struct rhash_head **
rht_chain(struct rhashtable *table, const void *key, unsigned length)
{
	uint32_t hash = 2166136261u;

	for (unsigned i = 0; i < length; i++) {
		hash = (hash ^ ((const uint8_t *)key)[i]) * 16777619u;
	}
	return (&table->chains[hash % nitems(table->chains)]);
}

int
rhashtable_init(struct rhashtable *table, const struct rhashtable_params *params)
{
	bzero(table, sizeof(*table));
	return (0);
}

void
rhashtable_destroy(struct rhashtable *table)
{
}

static void *
rht_find(struct rhashtable *table, const void *key, const struct rhashtable_params *params)
{
	for (struct rhash_head *head = *rht_chain(table, key, params->key_len); head != NULL; head = head->next) {
		uint8_t *thing = (uint8_t *)head - params->head_offset;

		if (memcmp(thing + params->key_offset, key, params->key_len) == 0) {
			return (thing);
		}
	}
	return (NULL);
}

void *
rhashtable_lookup_fast(struct rhashtable *table, const void *key, const struct rhashtable_params params)
{
	void *thing;

	lx_os_lock();
	thing = rht_find(table, key, &params);
	lx_os_unlock();
	return (thing);
}

void *
rhashtable_lookup_get_insert_fast(struct rhashtable *table, struct rhash_head *head, const struct rhashtable_params params)
{
	const uint8_t *key = (uint8_t *)head - params.head_offset + params.key_offset;
	struct rhash_head **chain;
	void *there;

	lx_os_lock();
	there = rht_find(table, key, &params);
	if (there == NULL) {
		chain = rht_chain(table, key, params.key_len);
		head->next = *chain;
		*chain = head;
	}
	lx_os_unlock();
	return (there);
}

int
rhashtable_remove_fast(struct rhashtable *table, struct rhash_head *head, const struct rhashtable_params params)
{
	const uint8_t *key = (uint8_t *)head - params.head_offset + params.key_offset;
	int error = -ENOENT;

	lx_os_lock();
	for (struct rhash_head **link = rht_chain(table, key, params.key_len); *link != NULL; link = &(*link)->next) {
		if (*link == head) {
			*link = head->next;
			error = 0;
			break;
		}
	}
	lx_os_unlock();
	return (error);
}

/* The numbered thing with the lowest number from *id on, and that number; or NULL. */
void *
idr_get_next(struct idr *idr, int *id)
{
	struct lx_ids *ids;
	void *thing = NULL;

	lx_os_lock();
	ids = (struct lx_ids *)idr->top;
	for (int i = *id < 0 ? 0 : *id; ids != NULL && i < ids->size; i++) {
		if (ids->things[i] != NULL) {
			thing = ids->things[i];
			*id = i;
			break;
		}
	}
	lx_os_unlock();
	return (thing);
}

void
explicit_bzero(void *memory, size_t size)
{
	bzero(memory, size);
}

/* FreeBSD's kernel log, which LinuxKPI's rate-limited messages go to. */
void
log(int level, const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lx_os_print(line);
}

void
arc4random_buf(void *buffer, size_t size)
{
	lx_os_random(buffer, size);
}

const struct dmi_system_id *
linux_dmi_first_match(const struct dmi_system_id *list)
{
	return (NULL);				/* (no table of the machine's maker here) */
}

/* What the layer holds of the kernel's memory right now: a number that keeps growing is a leak. */
void
lx_memory_say(void)
{
	lx_tell("lx: memory: %ld pieces of the kernel's out, %ld KB; of the radio's %u MB: %u KB of rings, %u of %u buffers out\n",
	    allocations, allocated >> 10, POOL_SIZE >> 20, pool.rings_used >> 10, POOL_SLOTS - pool.free_count, POOL_SLOTS);
}

int
lx_base_init(void)
{
	static bool begun;

	if (begun) {
		return (0);
	}
	begun = true;
	return (lx_os_thread("wifi-ticks", ticker, NULL));
}
