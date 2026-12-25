/* Diagnostic only: sample this SpringBoard process' own main thread from ctor
 * through handover of the foreground boot logo. No explicit thread suspension.
 * Raw samples are collected before symbolization to avoid dyld-lock sampling bias. */
#ifndef AZ_BOOT_PROFILE_H
#define AZ_BOOT_PROFILE_H
#include <mach/vm_map.h>
#include <mach-o/loader.h>
#define AZ_BOOT_MAX 96
#define AZ_BOOT_DEPTH 32
#define AZ_BOOT_RAW_N 192  /* live main-thread stack: private memory, never serialized */
#define AZ_BOOT_SITE_N 28
#define AZ_BOOT_HANDOVER_US 4000000ULL
struct az_boot_text { uintptr_t lo, hi, base; const char *name; };
static struct az_boot_text az_boot_texts[4096];
static unsigned az_boot_texts_n;
static void az_boot_index_text(void) {
    unsigned count = _dyld_image_count();
    for (unsigned i=0; i<count && az_boot_texts_n<4096; i++) {
        const struct mach_header_64 *h=(const void *)_dyld_get_image_header(i);
        if (!h || h->magic!=MH_MAGIC_64 || h->sizeofcmds>4194304) continue;
        intptr_t slide_i=_dyld_get_image_vmaddr_slide(i);
        const char *name=_dyld_get_image_name(i);
        const uint8_t *p=(const uint8_t *)(h+1), *end=p+h->sizeofcmds;
        for(unsigned j=0; j<h->ncmds && (size_t)(end-p)>=sizeof(struct load_command); j++) {
            const struct load_command *lc=(const void *)p;
            if(lc->cmdsize<sizeof(*lc) || lc->cmdsize>(size_t)(end-p)) break;
            if(lc->cmd==LC_SEGMENT_64 && lc->cmdsize>=sizeof(struct segment_command_64)) {
                const struct segment_command_64 *seg=(const void *)p;
                if(seg->nsects<=(lc->cmdsize-sizeof(*seg))/sizeof(struct section_64)){
                    const struct section_64 *sec=(const void *)(seg+1);
                    for(unsigned k=0;k<seg->nsects;k++) {
                        if(strncmp(sec[k].sectname,"__text",16) || strncmp(sec[k].segname,"__TEXT",16) || !name || !sec[k].size || az_boot_texts_n>=4096) continue;
                        uintptr_t lo=sec[k].addr+slide_i;
                        const char *n=strrchr(name,'/');
                        az_boot_texts[az_boot_texts_n++]=(struct az_boot_text){lo,lo+sec[k].size,(uintptr_t)h,n?n+1:name};
                    }
                }
            }
            p+=lc->cmdsize;
        }
    }
}
static const struct az_boot_text *az_boot_code(uintptr_t a) {
    for(unsigned i=0;i<az_boot_texts_n;i++)
        if(az_boot_texts[i].lo<=a && a<=az_boot_texts[i].hi-4) return &az_boot_texts[i];
    return NULL;
}
/* Only for slow, stable samples; no writes, suspensions, message hooks or
 * logging of stack data. A validated call site is a candidate, not a frame. */
static void az_boot_call_sites(unsigned i,const uintptr_t *words,unsigned n, unsigned fp_words) {
    unsigned sites=0;
    for(unsigned k=0;k<n && sites<AZ_BOOT_SITE_N;k++) {
        uintptr_t a=words[k]&0x0000ffffffffffffULL;
        if(a<4 || a%4) continue;
        const struct az_boot_text *text=az_boot_code(a-4);
        if(!text) continue;
        uint32_t insn=0;vm_size_t got=0;
        if(vm_read_overwrite(mach_task_self(),(vm_address_t)(a-4),4,(vm_address_t)(uintptr_t)&insn,&got)!=KERN_SUCCESS || got!=4) continue;
        if((insn&0xfc000000u)!=0x94000000u && (insn&0xfffffc1fu)!=0xd63f0000u) continue;
        say("az-call: i=%u k=%u fpw=%u site=%.60s+%lx op=%08x\n",i,k,fp_words,text->name,(unsigned long)(a-text->base),insn);
        ++sites;
    }
}
struct az_boot_sample {
    uint64_t us, cpu;
    uintptr_t pcs[AZ_BOOT_DEPTH];
    unsigned n;
    int run, kr;
    uintptr_t raw[AZ_BOOT_RAW_N];
    unsigned rn, fp_words;
};
static struct az_boot_sample az_boot_rows[AZ_BOOT_MAX];
static mach_timebase_info_data_t az_boot_clock;
static uint64_t az_boot_start, az_boot_main;
static uintptr_t az_boot_lo, az_boot_hi;
static int az_boot_on;
static uint64_t az_boot_us(void) {
    uint64_t t = mach_absolute_time();
    return (t / az_boot_clock.denom * az_boot_clock.numer +
            t % az_boot_clock.denom * az_boot_clock.numer / az_boot_clock.denom) / 1000;
}
/* backboardd prints wall time, while the samples use Mach time. Capture both
 * on this boot, including the uncertainty of each wall-clock read. */
struct az_boot_anchor { uint64_t lo, wall, hi; };
static struct az_boot_anchor az_boot_anchor_now(void) {
    struct az_boot_anchor a;
    a.lo = az_boot_us();
    a.wall = clock_gettime_nsec_np(CLOCK_REALTIME) / 1000;
    a.hi = az_boot_us();
    return a;
}
static void az_boot_print_anchor(const char *name, struct az_boot_anchor a) {
    say("az-handover-clock: point=%s lo=%llu wall=%llu hi=%llu\n", name, a.lo, a.wall, a.hi);
}

/* Only the main thread writes these rows. Keep the gaps on either side of
 * CA's before-wait observer distinct; work done during a nested run loop is
 * attributed to that loop's own activities. No logging in a run-loop callback. */
struct az_boot_gap {
    uint64_t start, end, cpu;
    const char *from, *to;
};
static struct az_boot_gap az_boot_gaps[64];
static unsigned az_boot_gap_count;
static uint64_t az_boot_prev_us, az_boot_prev_cpu, az_boot_gap_deadline;
static const char *az_boot_prev_activity;
static void az_boot_activity(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *context) {
    (void)observer;
    uint64_t now = az_boot_us();
    if (now > az_boot_gap_deadline) return;
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    const char *name = "sources";
    if (activity == kCFRunLoopAfterWaiting) name = "wake";
    else if (activity == kCFRunLoopBeforeWaiting) name = context ? "postcommit" : "precommit";
    else if (activity == kCFRunLoopEntry) name = "entry";
    else if (activity == kCFRunLoopExit) name = "exit";
    if (now >= az_boot_prev_us + 20000 && az_boot_gap_count < 64) {
        az_boot_gaps[az_boot_gap_count++] = (struct az_boot_gap){
            az_boot_prev_us, now, cpu - az_boot_prev_cpu, az_boot_prev_activity, name};
    }
    az_boot_prev_us = now;
    az_boot_prev_cpu = cpu;
    az_boot_prev_activity = name;
}
static void az_boot_observe_handover(struct az_boot_anchor first) {
    CFRunLoopRef loop = CFRunLoopGetMain();
    CFRunLoopObserverContext after_context = {0, (void *)1, NULL, NULL, NULL};
    CFOptionFlags activities = kCFRunLoopAfterWaiting | kCFRunLoopBeforeWaiting |
        kCFRunLoopBeforeSources | kCFRunLoopEntry | kCFRunLoopExit;
    CFRunLoopObserverRef before = CFRunLoopObserverCreate(NULL, activities, true,
        1999999, az_boot_activity, NULL);
    CFRunLoopObserverRef after = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
        2000001, az_boot_activity, &after_context);
    az_boot_prev_us = first.hi;
    az_boot_prev_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    az_boot_prev_activity = "first_mainq";
    az_boot_gap_deadline = first.hi + AZ_BOOT_HANDOVER_US;
    if (before) CFRunLoopAddObserver(loop, before, kCFRunLoopCommonModes);
    if (after) CFRunLoopAddObserver(loop, after, kCFRunLoopCommonModes);
    unsigned observers = (unsigned)(before != NULL) + (unsigned)(after != NULL);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        struct az_boot_anchor last = az_boot_anchor_now();
        if (before) { CFRunLoopObserverInvalidate(before); CFRelease(before); }
        if (after) { CFRunLoopObserverInvalidate(after); CFRelease(after); }
        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
            az_boot_print_anchor("first_mainq", first);
            az_boot_print_anchor("after", last);
            say("az-handover: observers=%u gaps=%u end=%llu last_event=%llu\n",
                observers, az_boot_gap_count, az_boot_gap_deadline, az_boot_prev_us);
            for (unsigned i=0; i<az_boot_gap_count; ++i) {
                struct az_boot_gap *g = &az_boot_gaps[i];
                say("az-handover-gap: from=%s to=%s start=%llu end=%llu cpu=%llu\n",
                    g->from,g->to,g->start,g->end,g->cpu);
            }
        });
    });
}
static void az_boot_mark(const char *name) {
    if (az_boot_on) say("az-boot: phase=%s us=%llu\n", name, az_boot_us());
}
static void az_boot_take(thread_t th, struct az_boot_sample *r, bool handover) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t len = THREAD_BASIC_INFO_COUNT;
    arm_thread_state64_t regs;
    r->us = az_boot_us();
    if (thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&info, &len) == KERN_SUCCESS) {
        r->run = info.run_state;
        r->cpu = ((uint64_t)info.user_time.seconds + info.system_time.seconds) * 1000000 +
                 info.user_time.microseconds + info.system_time.microseconds;
    }
    len = ARM_THREAD_STATE64_COUNT;
    r->kr = thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&regs, &len);
    if (r->kr != KERN_SUCCESS) return;
    uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(regs);
    uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(regs);
    uintptr_t lr = (uintptr_t)arm_thread_state64_get_lr(regs);
    uintptr_t sp = (uintptr_t)arm_thread_state64_get_sp(regs);
    r->fp_words = (sp<=fp && fp<=az_boot_hi) ? (unsigned)((fp-sp)/sizeof(uintptr_t)) : ~0u;
    if(!handover && r->run==TH_STATE_WAITING && sp>=az_boot_lo && sp<az_boot_hi && !(sp&15)) {
        vm_size_t bytes=az_boot_hi-sp, got=0;
        if(bytes>sizeof(r->raw)) bytes=sizeof(r->raw);
        if(vm_read_overwrite(mach_task_self(),(vm_address_t)sp,bytes,(vm_address_t)(uintptr_t)r->raw,&got)==KERN_SUCCESS)
            r->rn=(unsigned)(got/sizeof(uintptr_t));
    }
    if (pc) r->pcs[r->n++] = pc;
    if (lr && pc != lr) r->pcs[r->n++] = lr;
    /* libdispatch allocates a page-sized reply buffer on this chain. On 16 KiB
     * pages, the caller's frame can sit well beyond the old fixed 8 KiB snapshot.
     * Read only saved FP/LR pairs, inside this thread's stack, in ascending order. */
    if (fp < sp) return;
    unsigned depth = handover ? 16 : AZ_BOOT_DEPTH;
    for (unsigned pairs = 0; pairs < depth && r->n < depth; ++pairs) {
        if (fp < az_boot_lo || fp > az_boot_hi - 16 || (fp & 15)) break;
        uintptr_t pair[2];
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(pair),
                (vm_address_t)(uintptr_t)pair, &got) != KERN_SUCCESS || got != sizeof(pair)) break;
        if (!pair[1]) break;
        if (!r->n || r->pcs[r->n - 1] != pair[1]) r->pcs[r->n++] = pair[1];
        if (pair[0] <= fp) break;
        fp = pair[0];
    }
}
static void *az_boot_collect(void *arg) {
    thread_t th = (thread_t)(uintptr_t)arg;
    unsigned n = 0;
    unsigned post = 0;
    uint64_t max_post_cost = 0;
    for (; n < AZ_BOOT_MAX; ++n) {
        uint64_t main = __atomic_load_n(&az_boot_main, __ATOMIC_ACQUIRE);
        uint64_t now = az_boot_us();
        if (now - az_boot_start >= 48000000 || (main && now >= main + AZ_BOOT_HANDOVER_US)) break;
        az_boot_take(th, &az_boot_rows[n], main != 0);
        if (main) {
            uint64_t cost = az_boot_us() - now;
            if (cost > max_post_cost) max_post_cost = cost;
            ++post;
        }
        usleep(main ? 125000 : 500000);
    }
    mach_port_deallocate(mach_task_self(), th);
    usleep(1500000);
    say("az-handover: post_samples=%u max_capture_wall_us=%llu\n", post, max_post_cost);
    say("az-boot: samples=%u begin=%llu mainq=%llu pre_us=500000 post_us=125000 walk=fp-pairs\n", n, az_boot_start,
        __atomic_load_n(&az_boot_main, __ATOMIC_ACQUIRE));
    az_boot_index_text();
    for(unsigned i=1;i<n;i++) {
        struct az_boot_sample *r=&az_boot_rows[i];
        if(r->n<=8 && r->rn && r->cpu==az_boot_rows[i-1].cpu && (i==1 || i%4==0 || r->cpu!=az_boot_rows[i-2].cpu))
            az_boot_call_sites(i,r->raw,r->rn,r->fp_words);
        memset(r->raw,0,sizeof(r->raw));
    }
    for (unsigned i = 0; i < n; ++i) {
        const struct az_boot_sample *r = &az_boot_rows[i];
        /* Bounded records, not one truncated line; all time stamps are monotonic. */
        for (unsigned j = 0; j < r->n || !j; ) {
            char line[1090]; size_t at = 0;
            unsigned first = j;
            while (j < r->n && j - first < 8 && at + 116 < sizeof(line)) {
                /* arm64e signed return addresses; only symbolise low user VA on this image. */
                uintptr_t a = r->pcs[j++] & 0x0000ffffffffffffULL;
                Dl_info sym = {0}; int w;
                if (dladdr((void *)a, &sym) && sym.dli_fbase && sym.dli_fname) {
                    const char *f = strrchr(sym.dli_fname, '/');
                    w = snprintf(line + at, sizeof(line)-at, " %.35s+%lx:%.54s",
                         f ? f+1 : sym.dli_fname, (unsigned long)(a-(uintptr_t)sym.dli_fbase),
                         sym.dli_sname && a-(uintptr_t)sym.dli_saddr < 0x4000 ? sym.dli_sname : "?");
                } else w = snprintf(line + at, sizeof(line)-at, " @%lx",(unsigned long)a);
                if (w < 0 || (size_t)w >= sizeof(line)-at) break;
                at += (size_t)w;
            }
            line[at] = 0;
            say("az-boot: i=%u us=%llu cpu=%llu run=%d kr=%d n=%u from=%u%s\n",
                i,r->us,r->cpu,r->run,r->kr,r->n,first,line);
            if (!r->n) break;
        }
    }
    return NULL;
}
static void az_boot_arm(void) {
    if (access("/redwood/etc/az_boot_profile",F_OK) || !pthread_main_np() ||
        mach_timebase_info(&az_boot_clock) != KERN_SUCCESS || !az_boot_clock.denom) return;
    pthread_t self = pthread_self(), worker;
    az_boot_hi = (uintptr_t)pthread_get_stackaddr_np(self);
    size_t len = pthread_get_stacksize_np(self);
    if (len < 16 || az_boot_hi < len) return;
    az_boot_lo = az_boot_hi - len;
    az_boot_start = az_boot_us();
    az_boot_on = 1;
    az_boot_mark("ctor_begin");
    thread_t th = mach_thread_self();
    if (pthread_create(&worker,NULL,az_boot_collect,(void *)(uintptr_t)th)) {
        mach_port_deallocate(mach_task_self(),th);
        az_boot_mark("worker_failed");
    } else pthread_detach(worker);
    dispatch_async(dispatch_get_main_queue(), ^{
        struct az_boot_anchor first = az_boot_anchor_now();
        __atomic_store_n(&az_boot_main,first.hi,__ATOMIC_RELEASE);
        az_boot_mark("first_mainq");
        az_boot_observe_handover(first);
    });
}
#endif
