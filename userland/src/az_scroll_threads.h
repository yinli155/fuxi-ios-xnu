/* Per-thread CPU accounting at gesture boundaries. The XNU 8796
 * proc_threadinfo ABI returns nanoseconds. A stable thread ID survives
 * changes to a worker's name. No polling while the gesture is running. */
#ifndef AZ_SCROLL_THREADS_H
#define AZ_SCROLL_THREADS_H

enum { AZ_THREAD_LIMIT = 256, AZ_THREAD_TOP = 6 };
struct az_xnu_thread_info {
    uint64_t user_ns, system_ns;
    int32_t scheduling[8];
    char name[64];
};
_Static_assert(sizeof(struct az_xnu_thread_info) == 112, "proc_threadinfo size");
struct az_thread_row { uint64_t id, user, system; char name[33]; };
struct az_thread_sample {
    uint64_t lo, hi;
    unsigned listed, read;
    bool complete;
    struct az_thread_row rows[AZ_THREAD_LIMIT];
};

static void az_read_threads(int pid, struct az_thread_sample *s)
{
    typedef int (*pidinfo_fn)(int, int, uint64_t, void *, int);
    static pidinfo_fn info;
    static bool tried;
    enum { list_thread_ids = 28, info_by_thread_id = 15 };
    uint64_t ids[AZ_THREAD_LIMIT + 1];
    s->lo = now_us();
    if (!tried) {
        tried = true;
        void *lib = dlopen("/usr/lib/libproc.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (lib) info = (pidinfo_fn)dlsym(lib, "proc_pidinfo");
    }
    int bytes = pid > 0 && info ? info(pid, list_thread_ids, 0, ids, sizeof(ids)) : 0;
    if (bytes > 0 && (size_t)bytes <= sizeof(ids) && bytes % sizeof(ids[0]) == 0) {
        s->listed = (unsigned)bytes / sizeof(ids[0]);
        for (unsigned i = 0; i < s->listed && i < AZ_THREAD_LIMIT; ++i) {
            if (now_us() - s->lo >= 50000u) break;
            struct az_xnu_thread_info t = {0};
            if (!ids[i] || info(pid, info_by_thread_id, ids[i], &t, sizeof(t)) != (int)sizeof(t)) continue;
            struct az_thread_row *r = &s->rows[s->read++];
            r->id = ids[i]; r->user = t.user_ns; r->system = t.system_ns;
            for (size_t k = 0; k + 1 < sizeof(r->name) && t.name[k]; ++k) {
                unsigned char c = (unsigned char)t.name[k];
                bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
                r->name[k] = safe ? (char)c : '_';
            }
        }
        s->complete = s->read == s->listed;
    }
    s->hi = now_us();
}

static void az_report_threads(const char *scene, const char *role, int pid,
                              const struct az_thread_sample *pre, const struct az_thread_sample *post)
{
    struct az_thread_row top[AZ_THREAD_TOP] = {0};
    unsigned matched = 0;
    uint64_t total = 0;
    for (unsigned i = 0; i < post->read; ++i) {
        struct az_thread_row v = post->rows[i];
        for (unsigned j = 0; j < pre->read; ++j) {
            const struct az_thread_row *a = &pre->rows[j];
            if (v.id != a->id) continue;
            if (v.user < a->user || v.system < a->system) break;
            ++matched;
            v.user -= a->user;
            v.system -= a->system;
            total += v.user + v.system;
            for (unsigned k = 0; k < AZ_THREAD_TOP; ++k) {
                if (v.user + v.system <= top[k].user + top[k].system) continue;
                struct az_thread_row tmp = top[k]; top[k] = v; v = tmp;
            }
            break;
        }
    }
    printf("az-drag-threads: scene=%s role=%s pid=%d before=%llu,%llu,%u,%u,%d after=%llu,%llu,%u,%u,%d matched=%u cpu_ns=%llu\n",
           scene,role,pid,pre->lo,pre->hi,pre->listed,pre->read,pre->complete,
           post->lo,post->hi,post->listed,post->read,post->complete,matched,total);
    for (unsigned i = 0; i < AZ_THREAD_TOP && top[i].id; ++i) {
        printf("az-drag-thread: scene=%s role=%s rank=%u id=%llu user_ns=%llu system_ns=%llu name=%s\n",
               scene,role,i+1,top[i].id,top[i].user,top[i].system,top[i].name[0] ? top[i].name : "unnamed");
    }
}
#endif
