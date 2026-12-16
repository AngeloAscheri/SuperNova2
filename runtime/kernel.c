// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "hle/game.h"
#include "kernel.h"
#ifdef _WIN32
#include "platform/windows_threads.h"
#endif

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static __thread KThread *t_cur;

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    pthread_mutex_unlock(&g_klock);
    return h;
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) { pthread_cond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("LARECOMP_TICK_SCALE") ? atof(getenv("LARECOMP_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static pthread_cond_t g_nothread_cond = PTHREAD_COND_INITIALIZER;
// Time this thread spent blocked in the kernel (waits, sleeps): idle, not work (the log's [perf] lines).
__thread uint64_t g_blocked_ns;

static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    pthread_cond_t *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    uint64_t t0 = plat_now_ns();
    bool r = true;
    if (timeout_ns < 0) pthread_cond_wait(cv, &g_klock);
    else r = pthread_cond_timedwait(cv, &g_klock, ts) == 0;
    g_blocked_ns += plat_now_ns() - t0;
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
static Region regions[1024];
static int nregions;
static uint64_t heap_size;
static uint64_t tls_next = TLS_BASE;
// The main.npdm's system resource size (META +0x14): kernel memory of the process's own for its page tables. Not
// zero turns on the SDK's virtual address memory (nn::os VammManager: address regions in the alias region, their
// pages mapped as used with MapPhysicalMemory). Set by runtime/main.c.
uint64_t g_system_resource_size;

// Physical memory mapped into the alias region (MapPhysicalMemory / UnmapPhysicalMemory: the SDK's virtual address
// memory), page by page as Horizon does it: a page mapped already keeps its contents, one mapped anew reads zero, and
// pages are mapped or unmapped in any runs (the SDK frees parts of what it mapped in one go). A bit per 4 KB page.
// Unmapped pages stay committed on the host, zeroed when mapped again: the footprint is the most the game had mapped
// at once (phys_peak). QueryMemory reports mapped runs as Normal memory, the rest as free.
#define PHYS_PAGES (ALIAS_SIZE >> 12)
static uint64_t *phys_bits;              // PHYS_PAGES bits (g_klock)
static uint64_t phys_pages, phys_peak;   // mapped now / at most
static uint64_t phys_top;                // the end of the highest page ever mapped (a heap offset: kernel_heap_size)
static bool phys_page(uint64_t i) { return phys_bits && (phys_bits[i >> 6] >> (i & 63)) & 1; }

static uint32_t phys_map(uint64_t addr, uint64_t size, bool map) {
    static int logn = -1;  // LARECOMP_LOG_PHYS=<n>: the first n calls logged
    if (logn < 0) logn = getenv("LARECOMP_LOG_PHYS") ? atoi(getenv("LARECOMP_LOG_PHYS")) : 0;
    if (logn > 0 && logn--) LOG("[kernel] %sMapPhysicalMemory %llx+%llx\n", map ? "" : "Un", (unsigned long long)addr,
                                (unsigned long long)size);
    if ((addr | size) & 0xFFF || !size || addr < ALIAS_BASE || addr - ALIAS_BASE + size > ALIAS_SIZE) {
        LOG("[kernel] %sMapPhysicalMemory %llx+%llx outside the alias region\n", map ? "" : "Un", (unsigned long long)addr,
            (unsigned long long)size);
        return 0xDC01;  // (invalid memory range)
    }
    pthread_mutex_lock(&g_klock);
    if (!phys_bits) phys_bits = calloc(PHYS_PAGES / 64, 8);
    uint64_t first = (addr - ALIAS_BASE) >> 12, n = size >> 12, changed = 0;
    for (uint64_t i = first; i < first + n;) {  // (runs of pages to change, each done at once)
        uint64_t j = i;
        while (j < first + n && phys_page(j) != map) j++;
        if (j > i) {  // [i, j): already as wanted
            i = j;
            continue;
        }
        while (j < first + n && phys_page(j) == !map) phys_bits[j >> 6] ^= 1ull << (j & 63), j++;
        if (map) {
            void *p = (void *)(uintptr_t)(ALIAS_BASE + (i << 12));
            plat_commit((uint64_t)(uintptr_t)p, (j - i) << 12);
            memset(p, 0, (j - i) << 12);
            uint64_t top = ALIAS_BASE + (j << 12) - HEAP_BASE;
            if (top > phys_top) phys_top = top;
        }
        changed += j - i;
        i = j;
    }
    phys_pages = map ? phys_pages + changed : phys_pages - changed;
    if (phys_pages > phys_peak) {
        phys_peak = phys_pages;
        static uint64_t said;  // (the log: each 256 MB more at most)
        if (phys_peak >= said + (256ull << 20 >> 12)) {
            said = phys_peak;
            LOG("[kernel] physical memory mapped: %llu MB (alias region up to +%llu MB)\n",
                (unsigned long long)(phys_peak >> 8), (unsigned long long)((phys_top - (ALIAS_BASE - HEAP_BASE)) >> 20));
        }
    }
    pthread_mutex_unlock(&g_klock);
    return 0;
}

// The mapped / unmapped run of the alias region holding addr, as far as [lo, hi)
static void phys_run(uint64_t addr, uint64_t lo, uint64_t hi, uint64_t *start, uint64_t *end, bool *mapped) {
    uint64_t p = (addr - ALIAS_BASE) >> 12, a = (lo - ALIAS_BASE) >> 12, b = (hi - ALIAS_BASE) >> 12, s = p, e = p + 1;
    bool m = phys_page(p);
    while (s > a && phys_page(s - 1) == m) s--;
    while (e < b && phys_page(e) == m) e++;
    *start = ALIAS_BASE + (s << 12), *end = ALIAS_BASE + (e << 12), *mapped = m;
}

// (crash reports) -1: addr isn't in the alias region; else whether physical memory is mapped at it
int kernel_phys_state(uint64_t addr) {
    if (addr < ALIAS_BASE || addr - ALIAS_BASE >= ALIAS_SIZE) return -1;
    return phys_page((addr - ALIAS_BASE) >> 12);
}

// Bytes from HEAP_BASE in use: SetHeapSize's heap, or up to the highest physical memory mapped above it
uint64_t kernel_heap_size(void) { return phys_top > heap_size ? phys_top : heap_size; }
// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    return n;
}

static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    if (nregions == 1024) FATAL("too many regions\n");
    plat_commit(addr, size);  // back it before the OS writes there (Windows: file reads into the heap)
    int i = nregions++;
    while (i > 0 && regions[i - 1].addr > addr) { regions[i] = regions[i - 1]; i--; }
    regions[i] = (Region){addr, size, type, perm};
}

static void region_remove(uint64_t addr) {
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
            nregions--;
            return;
        }
    }
}

static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = 0;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            memcpy((void *)out, info, 0x28);
            return;
        }
        if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            break;
        }
        prev_end = r->addr + r->size;
    }
    if (!info[1]) info[0] = prev_end, info[1] = (1ull << 39) - prev_end;
    // (a gap between the regions: the alias region's physical memory splits it into mapped and free runs)
    uint64_t lo = info[0] > ALIAS_BASE ? info[0] : ALIAS_BASE, hi = info[0] + info[1] < ALIAS_BASE + ALIAS_SIZE ?
                  info[0] + info[1] : ALIAS_BASE + ALIAS_SIZE;
    if (addr >= lo && addr < hi) {
        uint64_t s, e;
        bool mapped;
        pthread_mutex_lock(&g_klock);
        phys_run(addr, lo, hi, &s, &e, &mapped);
        pthread_mutex_unlock(&g_klock);
        if (mapped) info[0] = s, info[1] = e - s, info[2] = 5, info[3] = 3;  // (Normal, read / write)
        else if (s > lo || e < hi) {  // (free: as far as the next mapped run or the gap's end)
            if (s == lo) s = info[0];
            if (e == hi) e = info[0] + info[1];
            info[0] = s, info[1] = e - s;
        }
    }
    memcpy((void *)out, info, 0x28);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

static KThread *g_threads;  // every thread of this boot (g_klock)

void rt_crash_test(void);  // (dispatch.c)
static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
    crash_handler_install();
    rt_set_fpcr(0);
    rt_crash_test();
    if (!setjmp(t->unwind)) guest_call(&t->cpu, t->entry);
    pthread_mutex_lock(&g_klock);
    t->finished = true;
    kernel_signal(&t->obj);
    pthread_mutex_unlock(&g_klock);
    t_cur = NULL;
    return NULL;
}

// A thread's name as the game gave it (nn::os::ThreadType, at the thread's TLS + 0x1F8; its name's pointer at 0x1A0)
static bool in_guest(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI - 64; }
static const char *thread_name(const KThread *t) {
    uint64_t type = 0, name = 0;
    if (in_guest(t->tlr)) memcpy(&type, (const void *)(t->tlr + 0x1F8), 8);
    if (in_guest(type)) memcpy(&name, (const void *)(type + 0x1A0), 8);
    return in_guest(name) && *(const char *)name ? (const char *)name : "?";
}
static uint64_t thread_cpu_ns(const KThread *t) {
#ifdef _WIN32
    FILETIME a, b, k, u;
    if (!GetThreadTimes((HANDLE)t->host, &a, &b, &k, &u)) return 0;
    return (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100;
#elif defined(__linux__)
    clockid_t id;
    struct timespec ts;
    if (pthread_getcpuclockid(t->host, &id) || clock_gettime(id, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    (void)t;
    return 0;
#endif
}
void kernel_thread_loads(double secs, char *out, size_t n) {
    struct { const KThread *t; double load; } top[8];
    int k = 0;
    out[0] = 0;
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads; t; t = t->anext) {
        if (!t->started || t->finished) continue;
        uint64_t now = thread_cpu_ns(t);
        double load = secs > 0 && now > t->cpu_ns ? (double)(now - t->cpu_ns) / 1e7 / secs : 0;
        t->cpu_ns = now;
        if (load < 1) continue;
        int at = k < 8 ? k++ : 8;
        for (; at > 0 && top[at - 1].load < load; at--)
            if (at < 8) top[at] = top[at - 1];
        if (at < 8) top[at].t = t, top[at].load = load;
    }
    size_t o = 0;
    for (int i = 0; i < k && o < n; i++)
        o += (size_t)snprintf(out + o, n - o, "%s%.31s %.0f%%", i ? ", " : "", thread_name(top[i].t), top[i].load);
    pthread_mutex_unlock(&g_klock);
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    pthread_cond_init(&t->cond, NULL);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->core = core < 0 ? 0 : core;
    t->id = next_thread_id++;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    t->tlr = tls_next;
    tls_next += 0x200;
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    pthread_mutex_lock(&g_klock);
    t->anext = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_klock);
    return t;
}

static void thread_start(KThread *t) {  // (256 MB of stack: guest recursion runs on the host stack)
#ifdef _WIN32
    t->started = true;
    t->host = guest_thread_create(thread_main, t, 256u << 20);
    if (!t->host) FATAL("thread %x: could not start a game thread (%lu)\n", t->handle, (unsigned long)GetLastError());
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256ull << 20);
    t->started = true;
    int e = pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (e) FATAL("thread %x: pthread_create failed (%d)\n", t->handle, e);
#endif
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3; t->cpu.x[4] = x4;
    thread_start(t);  // the host main thread goes on to run the window event loop
}

unsigned rt_thread_id(void) { return t_cur ? t_cur->handle : 0; }  // (sampleprof.c timeline_note)
Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
static void mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
}

KThread *g_waitlist;

static void waitlist_add(KThread *t) { t->wnext = g_waitlist; g_waitlist = t; }
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, or timeout. Caller holds g_klock.
// CancelSynchronization doesn't end these waits (mutex, condition variable, address arbiter), as on Horizon: its flag
// is for the thread's next WaitSynchronization only. Ending them used the flag up there:
// a thread another one cancels to wake it early could be woken late.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    waitlist_add(t);
    while (t->wait_kind != WAIT_NONE) {
        if (!kwait(timeout_ns, &ts)) {
            if (t->wait_kind == WAIT_NONE) break;  // (woken just as the time ran out: the waker's result stands)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    pthread_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        pthread_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    pthread_mutex_unlock(&g_klock);
    return r == R_CANCELED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    pthread_mutex_lock(&g_klock);
    mutex_release(addr);
    pthread_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    KThread *t = t_cur;
    // The key ("has waiters") is set before the mutex is released, as Horizon does: a guest thread takes a free
    // mutex in user mode (no kernel lock), and one that took it in between, changed the state and read the key
    // as 0 skipped its signal - this thread then slept forever (rare freezes at world transitions: the main
    // thread in CScopedSceneTransferLock, the graphics thread on a light event).
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    mutex_release(mutex);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    // Timed out: returns without the mutex, as Horizon does - the SDK takes it again itself (nn::os TimedWait calls
    // the critical section's Enter on 0xEA01, as libnx's condvarWaitTimeout locks it). Taking it here as well left
    // the thread holding it when Enter ran: Enter found its own handle in the lock word and ArbitrateLock waited on
    // itself forever.
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    pthread_mutex_lock(&g_klock);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        // Atomically, as Horizon: the game changes these words in user space (exclusive load / store, no kernel
        // lock), and a plain store of the value read before overwrote such a change - a lost signal.
        uint32_t v = (uint32_t)cur;
        while ((wait = (int32_t)v < value) &&
               !__atomic_compare_exchange_n(u32p(addr), &v, v - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { pthread_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { pthread_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { pthread_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {  // (the most urgent waiters first, as Horizon)
    int woken = 0;
    while (count <= 0 || woken < count) {
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        best->wait_kind = WAIT_NONE;
        best->wait_result = R_OK;
        wake(best);
        woken++;
    }
    return woken;
}

// The word at addr from `expected` to `desired` if it still holds `expected`, in one compare-and-swap: user space
// may change it any time. (A read, then a store of the new value, would lose such changes.)
static bool arbiter_update(uint64_t addr, int32_t expected, int32_t desired) {
    uint32_t e = (uint32_t)expected;
    return __atomic_compare_exchange_n(u32p(addr), &e, (uint32_t)desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (!arbiter_update(addr, value, value + 1)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (!arbiter_update(addr, value, nv)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else {
        r = R_INVALID_ENUM;
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization

static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    pthread_mutex_lock(&g_klock);
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("LARECOMP_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }  // (before the cancel: a poll leaves it for the next real wait)
        if (t->cancel) { t->cancel = false; r = R_CANCELED; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    svc_entry(c, imm, pc);
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("LARECOMP_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        if (((t_cur && t_cur->id == 80 && (imm == 0x18 || imm == 0x34)) || (dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            LOG("[slow] t%llu svc%02x %llums a=%llx,%llx,%llx,%llx h0=%x lr=%llx\n", (unsigned long long)(t_cur ? t_cur->id : 0), imm,
                (unsigned long long)(dt / 1000000), (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("LARECOMP_TRACE_SVC") != NULL;
    if (g_timeline) {
        static const char *const names[0x40] = {[0x0B] = "sleep", [0x18] = "wait for objects", [0x1A] = "lock", [0x1C] = "wait for a condition", [0x34] = "wait for an address"};
        uint64_t t0 = plat_now_ns(), what = imm == 0x1C || imm == 0x34 ? c->x[0] : imm == 0x0B ? c->x[0] : pc;
        svc_impl(c, imm, pc);
        if (imm == 0x0B) {  // (who sleeps: the guest's callers)
            uint64_t fp = c->x[29], lr[5] = {c->x[30]};
            for (int i = 1; i < 5 && in_guest(fp); i++) lr[i] = ((uint64_t *)fp)[1], fp = ((uint64_t *)fp)[0];
            LOG("[time] sleep from %llx %llx %llx %llx %llx\n", lr[0], lr[1], lr[2], lr[3], lr[4]);
        }
        if (plat_now_ns() - t0 > 300000) timeline_note(imm < 0x40 && names[imm] ? names[imm] : "svc", names[imm & 0x3F] ? what : imm, t0);
        return;
    }
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n", imm, in[0], in[1], in[2], in[3], c->x[0],
        c->x[1], c->x[2], pc);
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        if (size > HEAP_REGION_SIZE) { x[0] = R_OUT_OF_RESOURCE; break; }
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        memcpy((void *)x[1], (void *)x[0], x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("ExitProcess\n"); app_quit();
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d -> %x\n", x[1], x[3], (int)x[4], t->handle);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread
        const int64_t ns = (int64_t)x[0];
        if (ns <= 0) { sched_yield(); break; }
        const uint64_t t0 = plat_now_ns();
        plat_sleep_guest((uint64_t)ns);
        g_blocked_ns += plat_now_ns() - t0;
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) ((KThread *)o)->prio = (int)x[1];
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        KObject *o = handle_get((uint32_t)x[2]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->core : 0;
        x[2] = 0xF;
        break;
    }
    case 0x0F: x[0] = R_OK; break;  // SetThreadCoreMask
    case 0x10: x[0] = t_cur->core; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; pthread_mutex_unlock(&g_klock); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        LOG("[kernel] MapSharedMemory %llx+%llx\n", (unsigned long long)x[1], (unsigned long long)x[2]);
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        pthread_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        pthread_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: x[0] = ipc_handle_request(c, (uint32_t)x[0]); break;  // SendSyncRequest
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        if (x[2] == 4 && x[1] >= GUEST_LO && x[1] + 4 <= GUEST_HI) {  // (an abort's info: its Result)
            uint32_t r = *(const uint32_t *)(uintptr_t)x[1];
            fprintf(stderr, "[kernel] svcBreak info: result %#x (module %u, description %u)\n", r, r & 0x1FF, (r >> 9) & 0x1FFF);
        }
        {   // the guest's call chain through its frame records (x29: [fp] the caller's fp, [fp + 8] its return address)
            uint64_t fp = x[29];
            fprintf(stderr, "[kernel] guest stack: lr %llx", (unsigned long long)x[30]);
            for (int i = 0; i < 24 && fp >= GUEST_LO && fp + 16 <= GUEST_HI && !(fp & 7); i++) {
                uint64_t lr = ((const uint64_t *)(uintptr_t)fp)[1];
                fprintf(stderr, " %llx", (unsigned long long)lr);
                uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0];
                if (next <= fp) break;
                fp = next;
            }
            fprintf(stderr, "\n");
        }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: v = 0xF; break;
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_REGION_SIZE; break;
        case 6: case 21: v = 0xCD500000ull; break;  // application memory (3.2 GB, as on hardware)
        // (Eden's 6 / 8 GB Memory Layout tried 2026-11-29: the allocator then spreads the game's memory past 4 GB,
        // further than shaders can reach - their global memory is one storage buffer binding, at most 4 GB on
        // NVIDIA - and the characters' textures read as zero: black silhouettes. Needs 64-bit buffer addresses.)
        case 7: case 22:  // used: the heap and the modules (main's .bss is most of the console's memory: rt.h MAIN_BASE)
            v = heap_size;
            for (int i = 0; i < g_nmodules; i++) v += g_modules[i].size;
            break;
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: v = g_system_resource_size; break;  // (total; used: none - the host keeps no page tables there)
        case 17: v = 0; break;
        case 18: v = game_info()->title; break;  // program id
        case 20: v = 0; break;
        case 28: v = 0; break;  // extra alias region (firmware 18 on: SDK 18 asks at startup)
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        break;
    }
    case 0x2C: x[0] = phys_map(x[0], x[1], true); break;   // MapPhysicalMemory(addr, size)
    case 0x2D: x[0] = phys_map(x[0], x[1], false); break;  // UnmapPhysicalMemory(addr, size)
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("LARECOMP_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// (debug) LARECOMP_HANG_DUMP=<seconds>: every so often, each guest thread's wait state, registers and guest call
// stack (the frame pointer chain; the recompiled code keeps guest registers in memory, so they can be read from
// here) - where a boot that stops making progress is stuck
static bool guest_ptr_ok(uint64_t p) { return p >= GUEST_LO && p + 16 <= GUEST_HI && !(p & 7); }

static void dump_threads_(bool running_only) {
    static const char *const kinds[] = {"run", "mutex", "condvar", "arbiter"};
    // (a deadlock may hold the kernel lock: read the thread list without it after a few seconds of trying; a short
    // stall's report doesn't wait - the lock held may be the stall)
    bool locked = false;
    for (int i = 0; i < (running_only ? 1 : 300) && !(locked = pthread_mutex_trylock(&g_klock) == 0); i++)
        plat_sleep_until_ns(plat_now_ns() + 10000000);
    if (!locked) LOG("[hang] (kernel lock held: reading the threads without it)\n");
    LOG("[hang] ---- threads\n");
    int skipped[5] = {0};  // (running_only: the threads left out, by what they wait on; [4] a GPU sync)
    for (KThread *t = g_threads; t; t = t->anext) {
        if (running_only && (t->finished || !t->started)) continue;
        if (running_only && ((t->wait_kind & 3) || t->in_sync_wait)) {  // (a short stall: who is doing work)
            skipped[t->in_sync_wait ? 4 : t->wait_kind & 3]++;
            continue;
        }
        Cpu *c = &t->cpu;
        uint64_t off;
        const char *en = loader_symbol_at(t->entry, &off);
        LOG("[hang] thread %x prio %d entry %llx (%s) %s%s wait_addr %llx\n", t->handle, t->prio,
            (unsigned long long)t->entry, en ? en : "?", kinds[t->wait_kind & 3], t->in_sync_wait ? " +sync" : "",
            (unsigned long long)t->wait_addr);
        if (t->last_fn) {
            const char *fn = loader_symbol_at(t->last_fn, &off);
            uint64_t o2;
            const char *fl = loader_symbol_at(t->last_fn_lr, &o2);
            LOG("[hang]   last fn %llx %s+%llx (from %llx %s+%llx)\n", (unsigned long long)t->last_fn, fn ? fn : "?",
                (unsigned long long)off, (unsigned long long)t->last_fn_lr, fl ? fl : "?", (unsigned long long)o2);
        }
        const char *ln = loader_symbol_at(c->x[30], &off);
        LOG("[hang]   pc %llx lr %llx %s+%llx sp %llx x0 %llx x1 %llx x2 %llx\n", (unsigned long long)c->pc,
            (unsigned long long)c->x[30], ln ? ln : "?", (unsigned long long)off, (unsigned long long)c->sp,
            (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
        uint64_t fp = c->x[29];
        for (int i = 0; i < 24 && guest_ptr_ok(fp); i++) {
            uint64_t ra = *(uint64_t *)(uintptr_t)(fp + 8);
            const char *n = loader_symbol_at(ra, &off);
            LOG("[hang]     #%d %llx %s+%llx\n", i, (unsigned long long)ra, n ? n : "?", (unsigned long long)off);
            uint64_t next = *(uint64_t *)(uintptr_t)fp;
            if (next <= fp) break;
            fp = next;
        }
    }
    if (running_only)
        LOG("[hang]   (waiting: %d on a mutex, %d on a condvar, %d on an arbiter, %d on a GPU sync)\n", skipped[1],
            skipped[2], skipped[3], skipped[4]);
    if (locked) pthread_mutex_unlock(&g_klock);
}
static void dump_threads(void) { dump_threads_(false); }

// Short stalls (on by default; LARECOMP_SHORT_STALL_MS=<ms>, 0 = off; 300): a frame that takes that long - the
// game standing still - logs the guest threads that are running then (not waiting): what the game was doing. 16 times a session at most.
static void *short_stall_watch(void *arg) {
    uint64_t lim = (uint64_t)(*(double *)arg * 1e6);
    extern uint64_t renderer_present_count(void);
    extern _Atomic uint64_t g_audio_ticks;  // (runtime/services/audio.c: its renderer thread's frames)
    uint64_t last = renderer_present_count(), since = plat_now_ns(), audio0 = 0;
    bool dumped = false;
    int left = 16;
    while (left > 0) {
        plat_sleep_until_ns(plat_now_ns() + 25000000ull);
        uint64_t n = renderer_present_count(), now = plat_now_ns();
        if (n != last) {
            if (dumped)  // (5 ms frames: a sound that kept playing made about one per 5 ms)
                LOG("[stall] frame %llu came after %.0f ms; the sound made %llu frames meanwhile\n", (unsigned long long)n,
                    (now - since) / 1e6, (unsigned long long)(g_audio_ticks - audio0));
            last = n; since = now; dumped = false;
            audio0 = g_audio_ticks;
            continue;
        }
        if (!dumped && now - since > lim) {
            bool klock_free = pthread_mutex_trylock(&g_klock) == 0;
            if (klock_free) pthread_mutex_unlock(&g_klock);
            LOG("[stall] no frame for %.0f ms (frame %llu; kernel lock %s; sound frames since: %llu): the running "
                "guest threads\n", (now - since) / 1e6, (unsigned long long)last, klock_free ? "free" : "HELD",
                (unsigned long long)(g_audio_ticks - audio0));
            dump_threads_(true);
            dumped = true;
            left--;
        }
    }
    return NULL;
}

// Stall watch (on by default; LARECOMP_STALL_DUMP=<seconds>, 0 = off): when no frame has been presented for that
// long, the guest threads are dumped once (per stall) - an intermittent freeze in the menus and the intro left
// nothing in the log, and the periodic LARECOMP_HANG_DUMP (the kernel lock every few seconds) seems to hide it.
static void *stall_watch(void *arg) {
    double secs = *(double *)arg;
    extern uint64_t renderer_present_count(void);
    uint64_t last = renderer_present_count(), since = plat_now_ns();
    bool dumped = false;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + 1000000000ull);
        uint64_t n = renderer_present_count(), now = plat_now_ns();
        if (n != last) { last = n; since = now; dumped = false; continue; }
        if (!dumped && last > 0 && now - since > (uint64_t)(secs * 1e9)) {
            LOG("[hang] no frame presented for %.0f s (frame %llu): guest threads\n", secs, (unsigned long long)last);
            dump_threads();
            dumped = true;
        }
    }
    return NULL;
}

static void *hang_watch(void *arg) {
    double every = *(double *)arg;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + (uint64_t)(every * 1e9));
        dump_threads();
    }
    return NULL;
}

void kernel_init(void) {
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    // Host-owned guest addresses (the HLE stubs' fake addresses, the HLE heap) are in use as well: the SDK places
    // shared memory and other mappings at random free addresses it finds with QueryMemory. (Reported free, the HLE
    // heap took the HID shared memory over host allocations: the touch screen ring held garbage and the main thread
    // spun forever in GetTouchScreenStates - a rare freeze at the title screen.)
    region_add(HLE_BASE, HLE_SIZE, 0xC, 1);
    region_add(HLE_HEAP, HLE_HEAP_SIZE, 0xC, 3);
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
    static double hang_every;
    static bool hang_started;
    if (!hang_started && getenv("LARECOMP_HANG_DUMP") && (hang_every = atof(getenv("LARECOMP_HANG_DUMP"))) > 0) {
        pthread_t th;
        hang_started = !pthread_create(&th, NULL, hang_watch, &hang_every);
    }
    static double stall_secs = -1;
    if (stall_secs < 0) {
        const char *e = getenv("LARECOMP_STALL_DUMP");
        stall_secs = e ? atof(e) : 10;
        pthread_t th;
        if (stall_secs > 0) pthread_create(&th, NULL, stall_watch, &stall_secs);
        static double short_ms;
        e = getenv("LARECOMP_SHORT_STALL_MS");
        short_ms = e ? atof(e) : 300;
        if (short_ms > 0) pthread_create(&th, NULL, short_stall_watch, &short_ms);
    }
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    if (ENV("LARECOMP_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle w=%x r=%x from %s\n", *w, *r, s ? s : "?"); }
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
