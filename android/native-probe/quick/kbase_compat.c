// Mali kbase userspace compatibility shim for PanVK on MediaTek / Valhall v10 (e.g., Dimensity 8100 / Mali-G610).
// Loaded via LD_PRELOAD only when SFOS_GPU_DRIVER=panvk (zero impact on Adreno/Turnip or software mode):
//   1. Calls KBASE_IOCTL_MEM_EXEC_INIT (nr=38) before KBASE_IOCTL_MEM_JIT_INIT (nr=14) so 5.10 kbase
//      reserves the executable VA zone instead of returning EPERM and downgrading shader BOs to SAME_VA cookies.
//   2. Retries 24-byte KBASE_IOCTL_CS_TILER_HEAP_INIT (nr=48, kbase 1.13+) with the 16-byte layout on ENOTTY
//      (MT6895 reports CSF 1.18 but only implements the 16-byte tiler heap ioctl; first 16B input & 16B output match).
//   3. Reads hardware scoreboard_slot_count from CS_GET_GLB_IFACE (nr=51); on Valhall v10 GPUs with 8 scoreboards
//      (G610/G710), clamps 16-bit 0xffff wait_mask in CSF ring WAIT/FLUSH_CACHE2 instructions to 0x00ff BEFORE
//      pan_kmod_kbase_csf_submit publishes r->input[0] = r->insert (at c->lock unlock, strictly prior to CS_INSERT
//      update and CS_QUEUE_KICK), eliminating CS_INSTR_INVALID (0x49) faults with zero race window.
//      Uses each queue's mapped input page (CS_INSERT) to scan only newly emitted instructions up to
//      CS_OP_ERROR_BARRIER (~16-40 qwords instead of 64 KiB uncached DRAM).
//      No-op on GPUs with 16 scoreboards (G720/G925/G1-Ultra).

#undef _FORTIFY_SOURCE
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

typedef int (*ioctl_fn_t)(int, unsigned long, ...);
typedef int (*close_fn_t)(int);
typedef void *(*mmap_fn_t)(void *, size_t, int, int, int, off_t);
typedef void *(*mmap64_fn_t)(void *, size_t, int, int, int, int64_t);
typedef int (*mutex_init_fn_t)(pthread_mutex_t *, const pthread_mutexattr_t *);
typedef int (*mutex_destroy_fn_t)(pthread_mutex_t *);
typedef int (*mutex_unlock_fn_t)(pthread_mutex_t *);

#define KBASE_IOCTL_TYPE            0x80u
#define KBASE_NR_MEM_JIT_INIT       14u
#define KBASE_NR_CS_QUEUE_REGISTER  36u
#define KBASE_NR_CS_QUEUE_KICK      37u
#define KBASE_NR_MEM_EXEC_INIT      38u
#define KBASE_NR_CS_QUEUE_BIND      39u
#define KBASE_NR_CS_QUEUE_TERMINATE 41u
#define KBASE_NR_CS_TILER_HEAP_INIT 48u
#define KBASE_NR_CS_GET_GLB_IFACE   51u

#define KBASE_EXEC_ZONE_PAGES       (1ULL << 20)

#define CS_OP_WAIT                  0x03u
#define CS_OP_FLUSH_CACHE2          0x24u
#define CS_OP_ERROR_BARRIER         0x2fu

#define MAX_RINGS                   64
#define MAX_CSF_LOCKS               16
#define MAX_EXEC_FDS                32

struct RingEntry {
    uint64_t va;
    uint32_t size;
    uint64_t bind_handle;
    volatile const uint64_t *input_page; // Page 1 of 3-page CS_QUEUE_BIND mmap (CS_INSERT)
};

struct ExecFdEntry {
    int fd;
    int done;
};

static volatile int g_spin = 0;
static struct RingEntry g_rings[MAX_RINGS];
static int g_ring_count = 0;
static struct ExecFdEntry g_exec_fds[MAX_EXEC_FDS];
static pthread_mutex_t *g_csf_locks[MAX_CSF_LOCKS];
static pthread_mutex_t *g_csf_lock0 = NULL;
static volatile int g_csf_lock_count = 0;
static volatile uint32_t g_sb_mask = 0xffffu;
static _Thread_local int g_expect_csf_lock = 0;

static inline void spin_lock(void) {
    while (__atomic_test_and_set(&g_spin, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void spin_unlock(void) {
    __atomic_clear(&g_spin, __ATOMIC_RELEASE);
}

static ioctl_fn_t get_real_ioctl(void) {
    static ioctl_fn_t fn = NULL;
    if (!fn) fn = (ioctl_fn_t)dlsym(RTLD_NEXT, "ioctl");
    return fn;
}

static void record_exec_done(int fd, int done) {
    spin_lock();
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd == fd) {
            g_exec_fds[i].done = done;
            spin_unlock();
            return;
        }
    }
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd <= 0) {
            g_exec_fds[i].fd = fd;
            g_exec_fds[i].done = done;
            break;
        }
    }
    spin_unlock();
}

static int consume_exec_done(int fd) {
    int was_done = 0;
    spin_lock();
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd == fd) {
            was_done = g_exec_fds[i].done;
            g_exec_fds[i].done = 0;
            break;
        }
    }
    spin_unlock();
    return was_done;
}

static void register_csf_lock(pthread_mutex_t *mu) {
    if (!mu) return;
    spin_lock();
    for (int i = 0; i < g_csf_lock_count; ++i) {
        if (g_csf_locks[i] == mu) {
            spin_unlock();
            return;
        }
    }
    if (g_csf_lock_count < MAX_CSF_LOCKS) {
        __atomic_store_n(&g_csf_locks[g_csf_lock_count], mu, __ATOMIC_RELEASE);
        int next = g_csf_lock_count + 1;
        __atomic_store_n(&g_csf_lock_count, next, __ATOMIC_RELEASE);
        if (next == 1) __atomic_store_n(&g_csf_lock0, mu, __ATOMIC_RELEASE);
    }
    spin_unlock();
}

static void unregister_csf_lock(pthread_mutex_t *mu) {
    if (!mu || __atomic_load_n(&g_csf_lock_count, __ATOMIC_RELAXED) == 0) return;
    spin_lock();
    for (int i = 0; i < g_csf_lock_count; ++i) {
        if (g_csf_locks[i] == mu) {
            pthread_mutex_t *last = g_csf_locks[g_csf_lock_count - 1];
            __atomic_store_n(&g_csf_locks[i], last, __ATOMIC_RELEASE);
            int next = g_csf_lock_count - 1;
            __atomic_store_n(&g_csf_lock_count, next, __ATOMIC_RELEASE);
            __atomic_store_n(&g_csf_lock0, next > 0 ? g_csf_locks[0] : NULL, __ATOMIC_RELEASE);
            break;
        }
    }
    spin_unlock();
}

static inline int is_csf_lock(pthread_mutex_t *mu) {
    // Wait-free hot path: almost all processes have exactly 1 CSF mutex; avoid global spinlock contention
    // across every pthread_mutex_unlock() in Qt/ANGLE/PanVK on 8-core ARM64 SoCs.
    pthread_mutex_t *l0 = __atomic_load_n(&g_csf_lock0, __ATOMIC_RELAXED);
    if (__builtin_expect(mu == l0 && l0 != NULL, 0)) return 1;
    int n = __atomic_load_n(&g_csf_lock_count, __ATOMIC_ACQUIRE);
    if (__builtin_expect(n <= 1, 1)) return 0;
    for (int i = 1; i < n; ++i) {
        if (__builtin_expect(__atomic_load_n(&g_csf_locks[i], __ATOMIC_RELAXED) == mu, 0)) return 1;
    }
    return 0;
}

static void register_ring(uint64_t va, uint32_t size) {
    if (!va || !size) return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].va == va) {
            g_rings[i].size = size;
            g_rings[i].bind_handle = 0;
            g_rings[i].input_page = NULL;
            spin_unlock();
            return;
        }
    }
    if (g_ring_count < MAX_RINGS) {
        g_rings[g_ring_count].va = va;
        g_rings[g_ring_count].size = size;
        g_rings[g_ring_count].bind_handle = 0;
        g_rings[g_ring_count].input_page = NULL;
        g_ring_count++;
    }
    spin_unlock();
}

static void set_ring_bind_handle(uint64_t va, uint64_t handle) {
    if (!va || !handle) return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].va == va) {
            g_rings[i].bind_handle = handle;
            break;
        }
    }
    spin_unlock();
}

static void attach_ring_io(uint64_t handle, void *io_base) {
    if (!handle || !io_base || io_base == MAP_FAILED) return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].bind_handle == handle) {
            g_rings[i].input_page = (volatile const uint64_t *)((const uint8_t *)io_base + 4096);
            g_rings[i].bind_handle = 0;
            break;
        }
    }
    spin_unlock();
}

static void unregister_ring(uint64_t va) {
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].va == va) {
            g_rings[i] = g_rings[--g_ring_count];
            break;
        }
    }
    spin_unlock();
}

static void patch_ring_incremental(const struct RingEntry *re, uint32_t valid_mask) {
    if (!re->va || re->size < 8 || valid_mask >= 0xffffu) return;
    const uint64_t clear_bits = ((uint64_t)(~valid_mask & 0xffffu)) << 16;
    // CSF ring buffers are mapped BASE_MEM_UNCACHED_GPU (non-cacheable); ARM64 LL/SC or CAS
    // atomics raise SIGBUS on non-cacheable memory, so use plain 64-bit aligned loads/stores.
    volatile uint64_t *ins = (volatile uint64_t *)(uintptr_t)re->va;
    const size_t n = re->size / 8u;
    const size_t mask = n - 1u;
    const int pow2 = (n & mask) == 0;
    int patched = 0;

    if (re->input_page) {
        // Scan forward from CS_INSERT (previous submission's end) until CS_OP_ERROR_BARRIER
        // (immediately after FLUSH_CACHE2 + WAIT epilogue) or a zeroed 32-byte gap.
        const uint64_t cur_insert = re->input_page[0];
        const size_t start = (size_t)((cur_insert / 8u) % n);
        const size_t limit = n < 2048u ? n : 2048u;
        int zeros = 0;
        for (size_t k = 0; k < limit; ++k) {
            const size_t idx = pow2 ? ((start + k) & mask) : ((start + k) % n);
            const uint64_t w = ins[idx];
            if (w == 0) {
                if (++zeros >= 4) break;
                continue;
            }
            zeros = 0;
            const unsigned op = (unsigned)(w >> 56);
            if ((op == CS_OP_WAIT || op == CS_OP_FLUSH_CACHE2) && (w & clear_bits)) {
                ins[idx] = w & ~clear_bits;
                patched = 1;
            } else if (op == CS_OP_ERROR_BARRIER) {
                // Epilogue FLUSH_CACHE2 + WAIT always precede ERROR_BARRIER.
                break;
            }
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            const uint64_t w = ins[i];
            const unsigned op = (unsigned)(w >> 56);
            if ((op == CS_OP_WAIT || op == CS_OP_FLUSH_CACHE2) && (w & clear_bits)) {
                ins[i] = w & ~clear_bits;
                patched = 1;
            }
        }
    }
    if (patched) __sync_synchronize();
}

static void patch_all_rings(uint32_t valid_mask) {
    if (valid_mask >= 0xffffu) return;
    struct RingEntry snap[MAX_RINGS];
    int n = 0;
    spin_lock();
    n = g_ring_count;
    for (int i = 0; i < n; ++i) snap[i] = g_rings[i];
    spin_unlock();
    for (int i = 0; i < n; ++i) {
        patch_ring_incremental(&snap[i], valid_mask);
    }
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    static mmap_fn_t real_mmap = NULL;
    if (!real_mmap) real_mmap = (mmap_fn_t)dlsym(RTLD_NEXT, "mmap");
    void *p = real_mmap ? real_mmap(addr, len, prot, flags, fd, off) : MAP_FAILED;
    if (p != MAP_FAILED && len == 3u * 4096u && off > 0 && __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED) < 0xffffu) {
        attach_ring_io((uint64_t)off, p);
    }
    return p;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    static mmap64_fn_t real_mmap64 = NULL;
    if (!real_mmap64) real_mmap64 = (mmap64_fn_t)dlsym(RTLD_NEXT, "mmap64");
    void *p = real_mmap64 ? real_mmap64(addr, len, prot, flags, fd, off) : MAP_FAILED;
    if (p != MAP_FAILED && len == 3u * 4096u && off > 0 && __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED) < 0xffffu) {
        attach_ring_io((uint64_t)off, p);
    }
    return p;
}

int pthread_mutex_init(pthread_mutex_t *mu, const pthread_mutexattr_t *attr) {
    static mutex_init_fn_t real_init = NULL;
    if (!real_init) real_init = (mutex_init_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_init");
    int r = real_init ? real_init(mu, attr) : ENOSYS;
    if (r == 0 && __builtin_expect(g_expect_csf_lock != 0, 0)) {
        g_expect_csf_lock = 0;
        register_csf_lock(mu);
    }
    return r;
}

int pthread_mutex_destroy(pthread_mutex_t *mu) {
    static mutex_destroy_fn_t real_destroy = NULL;
    if (!real_destroy) real_destroy = (mutex_destroy_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_destroy");
    if (__builtin_expect(g_csf_lock_count != 0, 0)) {
        unregister_csf_lock(mu);
    }
    return real_destroy ? real_destroy(mu) : ENOSYS;
}

// Lock-free work-stealing 6-thread parallel memcpy for large (>= 1 MiB) WSI readback buffers.
// On non-IO-coherent Mali Valhall GPUs (e.g. Dimensity 8100 / Mali-G610), Mesa MESA_VK_WSI_DEBUG=sw,linear
// reads 10.4 MB/frame from uncached GPU staging memory; single-core MT_NORMAL_NC read bandwidth is
// ~1.5 GB/s (~6.8 ms/frame), while 6 threads with 64 KiB work-stealing stripes reach ~4.2+ GB/s (~2.4 ms/frame).
#define KB_COPY_WORKERS 5
#define KB_COPY_STRIPE  (64u * 1024u)

typedef void *(*kb_memcpy_fn_t)(void *, const void *, size_t);
static kb_memcpy_fn_t g_real_memcpy = NULL;
static mutex_unlock_fn_t g_real_mutex_unlock = NULL;

struct KbParCopy {
    pthread_t threads[KB_COPY_WORKERS];
    pthread_mutex_t call_mu;
    pthread_mutex_t mu;
    pthread_cond_t go;
    pthread_cond_t done;
    pid_t pid;
    int started;
    int initialized;
    unsigned int gen;
    int remaining;
    unsigned char *dst;
    const unsigned char *src;
    size_t total;
    size_t cursor;
};

static struct KbParCopy g_kb_copy = {
    .call_mu = PTHREAD_MUTEX_INITIALIZER,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .go = PTHREAD_COND_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
};

static _Thread_local int g_in_kb_copy = 0;
static _Thread_local int g_in_resolve = 0;

static void *kb_memcpy_fallback(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void kb_copy_run(unsigned char *d, const unsigned char *s, size_t total) {
    kb_memcpy_fn_t fn = g_real_memcpy;
    for (;;) {
        size_t begin = __atomic_fetch_add(&g_kb_copy.cursor, KB_COPY_STRIPE, __ATOMIC_RELAXED);
        if (begin >= total) break;
        size_t len = (total - begin < KB_COPY_STRIPE) ? (total - begin) : KB_COPY_STRIPE;
        fn(d + begin, s + begin, len);
    }
}

static void *kb_copy_worker(void *arg) {
    (void)arg;
    unsigned int seen = 0;
    pthread_mutex_lock(&g_kb_copy.mu);
    for (;;) {
        while (g_kb_copy.gen == seen) pthread_cond_wait(&g_kb_copy.go, &g_kb_copy.mu);
        seen = g_kb_copy.gen;
        unsigned char *d = g_kb_copy.dst;
        const unsigned char *s = g_kb_copy.src;
        size_t total = g_kb_copy.total;
        g_real_mutex_unlock(&g_kb_copy.mu);
        kb_copy_run(d, s, total);
        pthread_mutex_lock(&g_kb_copy.mu);
        if (--g_kb_copy.remaining == 0) pthread_cond_signal(&g_kb_copy.done);
    }
    return NULL;
}

static void kb_copy_ensure_started(void) {
    pid_t cur = getpid();
    if (__builtin_expect(g_kb_copy.initialized && g_kb_copy.pid == cur, 1)) return;
    pthread_mutex_lock(&g_kb_copy.mu);
    if (!g_kb_copy.initialized || g_kb_copy.pid != cur) {
        g_kb_copy.pid = cur;
        g_kb_copy.started = 0;
        g_kb_copy.gen = 0;
        g_kb_copy.remaining = 0;
        pthread_attr_t attr;
        int has_attr = (pthread_attr_init(&attr) == 0);
        if (has_attr) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        for (int i = 0; i < KB_COPY_WORKERS; ++i) {
            if (pthread_create(&g_kb_copy.threads[i], has_attr ? &attr : NULL, kb_copy_worker, NULL) == 0)
                g_kb_copy.started++;
            else
                break;
        }
        if (has_attr) pthread_attr_destroy(&attr);
        g_kb_copy.initialized = 1;
    }
    g_real_mutex_unlock(&g_kb_copy.mu);
}

void *memcpy(void *dst, const void *src, size_t n) {
    if (__builtin_expect(!g_real_memcpy, 0)) {
        if (g_in_resolve) return kb_memcpy_fallback(dst, src, n);
        g_in_resolve = 1;
        g_real_memcpy = (kb_memcpy_fn_t)dlsym(RTLD_NEXT, "memcpy");
        g_real_mutex_unlock = (mutex_unlock_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_unlock");
        g_in_resolve = 0;
        if (!g_real_memcpy) return kb_memcpy_fallback(dst, src, n);
    }
    if (__builtin_expect(n >= (1u << 20) && !g_in_kb_copy && g_real_mutex_unlock != NULL, 0)) {
        unsigned char *d = (unsigned char *)dst;
        const unsigned char *s = (const unsigned char *)src;
        if (d + n <= s || s + n <= d) {
            g_in_kb_copy = 1;
            if (pthread_mutex_trylock(&g_kb_copy.call_mu) == 0) {
                kb_copy_ensure_started();
                if (g_kb_copy.started > 0) {
                    pthread_mutex_lock(&g_kb_copy.mu);
                    g_kb_copy.dst = d;
                    g_kb_copy.src = s;
                    g_kb_copy.total = n;
                    __atomic_store_n(&g_kb_copy.cursor, 0, __ATOMIC_RELAXED);
                    g_kb_copy.remaining = g_kb_copy.started;
                    g_kb_copy.gen++;
                    pthread_cond_broadcast(&g_kb_copy.go);
                    g_real_mutex_unlock(&g_kb_copy.mu);
                    kb_copy_run(d, s, n);
                    pthread_mutex_lock(&g_kb_copy.mu);
                    while (g_kb_copy.remaining > 0) pthread_cond_wait(&g_kb_copy.done, &g_kb_copy.mu);
                    g_real_mutex_unlock(&g_kb_copy.mu);
                } else {
                    g_real_memcpy(dst, src, n);
                }
                g_real_mutex_unlock(&g_kb_copy.call_mu);
            } else {
                g_real_memcpy(dst, src, n);
            }
            g_in_kb_copy = 0;
            return dst;
        }
    }
    return g_real_memcpy(dst, src, n);
}

int pthread_mutex_unlock(pthread_mutex_t *mu) {
    static mutex_unlock_fn_t real_unlock = NULL;
    if (!real_unlock) real_unlock = (mutex_unlock_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_unlock");
    uint32_t sb_mask = __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED);
    if (__builtin_expect(sb_mask < 0xffffu && is_csf_lock(mu), 0)) {
        // Strictly after kbase_csf_emit() wrote 0xffff and strictly before r->input[0] = r->insert.
        patch_all_rings(sb_mask);
    }
    return real_unlock ? real_unlock(mu) : ENOSYS;
}

int close(int fd) {
    static close_fn_t real_close = NULL;
    if (!real_close) real_close = (close_fn_t)dlsym(RTLD_NEXT, "close");
    if (fd >= 0) {
        spin_lock();
        for (int i = 0; i < MAX_EXEC_FDS; ++i) {
            if (g_exec_fds[i].fd == fd) {
                g_exec_fds[i].fd = 0;
                g_exec_fds[i].done = 0;
            }
        }
        spin_unlock();
    }
    return real_close ? real_close(fd) : -1;
}

int ioctl(int fd, unsigned long req, ...) {
    ioctl_fn_t real_ioctl = get_real_ioctl();
    if (!real_ioctl) {
        errno = ENOSYS;
        return -1;
    }

    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    const unsigned type = (unsigned)((req >> 8) & 0xffu);
    if (type != KBASE_IOCTL_TYPE) {
        return real_ioctl(fd, req, arg);
    }

    const unsigned nr = (unsigned)(req & 0xffu);
    const unsigned sz = (unsigned)((req >> 16) & 0x3fffu);

    // 1. Reserve EXEC VA zone before JIT init (required on MTK 5.10 kbase).
    if (nr == KBASE_NR_MEM_JIT_INIT && arg) {
        uint64_t exec_pages = KBASE_EXEC_ZONE_PAGES;
        unsigned long exec_req = _IOW(KBASE_IOCTL_TYPE, KBASE_NR_MEM_EXEC_INIT, uint64_t);
        if (real_ioctl(fd, exec_req, &exec_pages) == 0) {
            record_exec_done(fd, 1);
        }
        return real_ioctl(fd, req, arg);
    }
    if (nr == KBASE_NR_MEM_EXEC_INIT && consume_exec_done(fd)) {
        return 0;
    }

    // 3a. Track CSF queue ring buffers and their CS_QUEUE_BIND mmap handles.
    if (nr == KBASE_NR_CS_QUEUE_REGISTER && arg && sz >= 12) {
        uint64_t va = 0;
        uint32_t bsz = 0;
        memcpy(&va, arg, sizeof(va));
        memcpy(&bsz, (const char *)arg + 8, sizeof(bsz));
        int r = real_ioctl(fd, req, arg);
        if (r == 0) register_ring(va, bsz);
        return r;
    }
    if (nr == KBASE_NR_CS_QUEUE_BIND && arg && sz >= 8) {
        uint64_t va = 0;
        memcpy(&va, arg, sizeof(va));
        int r = real_ioctl(fd, req, arg);
        if (r == 0) {
            uint64_t mmap_handle = 0;
            memcpy(&mmap_handle, arg, sizeof(mmap_handle));
            set_ring_bind_handle(va, mmap_handle);
        }
        return r;
    }
    if (nr == KBASE_NR_CS_QUEUE_TERMINATE && arg && sz >= 8) {
        uint64_t va = 0;
        memcpy(&va, arg, sizeof(va));
        unregister_ring(va);
        return real_ioctl(fd, req, arg);
    }
    if (nr == KBASE_NR_CS_QUEUE_KICK && arg && sz >= 8) {
        // When c->lock is tracked, pthread_mutex_unlock already patched the newly emitted packet
        // strictly before CS_INSERT advanced. Skip re-scanning uncached ring DRAM on every kick.
        if (__builtin_expect(__atomic_load_n(&g_csf_lock_count, __ATOMIC_RELAXED) == 0, 0)) {
            uint32_t sb_mask = __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED);
            if (sb_mask < 0xffffu) patch_all_rings(sb_mask);
        }
        return real_ioctl(fd, req, arg);
    }

    // 3b. Read hardware scoreboard_slot_count from CS_GET_GLB_IFACE and capture c->lock.
    if (nr == KBASE_NR_CS_GET_GLB_IFACE && arg && sz >= 24) {
        uint32_t max_streams = 0;
        uint64_t streams_ptr = 0;
        memcpy(&max_streams, (const char *)arg + 4, sizeof(max_streams));
        memcpy(&streams_ptr, (const char *)arg + 16, sizeof(streams_ptr));
        int r = real_ioctl(fd, req, arg);
        if (r == 0 && max_streams > 0 && streams_ptr != 0) {
            uint32_t total_streams = 0;
            memcpy(&total_streams, (const char *)arg + 16, sizeof(total_streams));
            if (total_streams > 0) {
                uint32_t cs_features = 0;
                memcpy(&cs_features, (const void *)(uintptr_t)streams_ptr, sizeof(cs_features));
                uint32_t sb_slots = (cs_features >> 8) & 0xffu;
                if (sb_slots > 0 && sb_slots < 16) {
                    __atomic_store_n(&g_sb_mask, (1u << sb_slots) - 1u, __ATOMIC_RELEASE);
                    g_expect_csf_lock = 1;
                }
            }
        }
        return r;
    }

    int r = real_ioctl(fd, req, arg);
    // 2. Fallback 24-byte CS_TILER_HEAP_INIT_1_13 -> 16-byte CS_TILER_HEAP_INIT on ENOTTY.
    if (r < 0 && errno == ENOTTY && nr == KBASE_NR_CS_TILER_HEAP_INIT && sz == 24) {
        unsigned long req16 = (req & ~(0x3fffUL << 16)) | (16UL << 16);
        return real_ioctl(fd, req16, arg);
    }
    return r;
}
