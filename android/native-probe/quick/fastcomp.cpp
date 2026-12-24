#include "direct-shm.h"
#include <QtCore/qcoreapplication.h>
#include <QtCore/qcoreevent.h>
#include <QtCore/qobject.h>
#include <QtCore/qthread.h>
#include <QtGui/qimage.h>
#include <QtGui/qopenglcontext.h>
#include <QtQuick/qsgtexture.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <ucontext.h>
#include <unistd.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <vector>

struct wl_resource;
struct wl_client;
struct wl_shm_buffer;

struct WlList {
    WlList *prev = nullptr;
    WlList *next = nullptr;
};

struct WlListener {
    WlList link;
    void (*notify)(WlListener *listener, void *data) = nullptr;
};

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_BLUE
#define GL_BLUE 0x1905
#endif
#ifndef GL_TEXTURE_SWIZZLE_R
#define GL_TEXTURE_SWIZZLE_R 0x8E42
#endif
#ifndef GL_TEXTURE_SWIZZLE_B
#define GL_TEXTURE_SWIZZLE_B 0x8E44
#endif
#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#endif
#ifndef GL_MAP_INVALIDATE_BUFFER_BIT
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#endif
#ifndef GL_MAP_UNSYNCHRONIZED_BIT
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#endif

namespace {

// Lock-free atomic work-stealing memcpy pool (256 KB stripes) so big cores never wait on
// slow Cortex-A510 efficiency cores on asymmetric big.LITTLE SoCs (e.g. Snapdragon 8 Gen 2).
struct ParallelPboCopy {
    static constexpr int kWorkers = 3;
    static constexpr size_t kStripe = 256u * 1024u;
    static constexpr int kRowStripe = 64;
    pthread_t threads[kWorkers]{};
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t go = PTHREAD_COND_INITIALIZER;
    pthread_cond_t done = PTHREAD_COND_INITIALIZER;
    int startedCount = 0;
    bool initialized = false, stop = false;
    unsigned int generation = 0;
    int remaining = 0;
    unsigned char *dst = nullptr;
    const unsigned char *src = nullptr;
    size_t totalLen = 0;
    bool stridedMode = false;
    size_t dstPitch = 0;
    size_t srcPitch = 0;
    size_t rowBytes = 0;
    int totalRows = 0;
    std::atomic<size_t> cursor{0};

    void runWork(unsigned char *d, const unsigned char *s, size_t total,
                 bool strided, size_t dp, size_t sp, size_t rb, int rows) {
        if (!strided) {
            for (;;) {
                const size_t begin = cursor.fetch_add(kStripe, std::memory_order_relaxed);
                if (begin >= total) break;
                const size_t len = (total - begin < kStripe) ? (total - begin) : kStripe;
                std::memcpy(d + begin, s + begin, len);
            }
        } else {
            for (;;) {
                const int begin = int(cursor.fetch_add(size_t(kRowStripe), std::memory_order_relaxed));
                if (begin >= rows) break;
                const int end = (rows - begin < kRowStripe) ? rows : (begin + kRowStripe);
                for (int y = begin; y < end; ++y) {
                    std::memcpy(d + size_t(y) * dp, s + size_t(y) * sp, rb);
                }
            }
        }
    }

    static void *worker(void *arg) {
        auto *self = static_cast<ParallelPboCopy *>(arg);
        unsigned int seen = 0;
        pthread_mutex_lock(&self->mu);
        while (!self->stop) {
            while (self->generation == seen && !self->stop) pthread_cond_wait(&self->go, &self->mu);
            if (self->stop) break;
            seen = self->generation;
            unsigned char *d = self->dst;
            const unsigned char *s = self->src;
            const size_t total = self->totalLen;
            const bool strided = self->stridedMode;
            const size_t dp = self->dstPitch;
            const size_t sp = self->srcPitch;
            const size_t rb = self->rowBytes;
            const int rows = self->totalRows;
            pthread_mutex_unlock(&self->mu);
            self->runWork(d, s, total, strided, dp, sp, rb, rows);
            pthread_mutex_lock(&self->mu);
            if (--self->remaining == 0) pthread_cond_signal(&self->done);
        }
        pthread_mutex_unlock(&self->mu);
        return nullptr;
    }

    void ensureStarted() {
        if (initialized) return;
        initialized = true;
        for (int i = 0; i < kWorkers; ++i) {
            if (pthread_create(&threads[i], nullptr, worker, this) == 0)
                ++startedCount;
            else
                break;
        }
    }

    void copy(void *d_void, const void *s_void, size_t n) {
        auto *d = static_cast<unsigned char *>(d_void);
        const auto *s = static_cast<const unsigned char *>(s_void);
        if (n < (1u << 20)) {
            std::memcpy(d, s, n);
            return;
        }
        ensureStarted();
        if (startedCount == 0) {
            std::memcpy(d, s, n);
            return;
        }
        pthread_mutex_lock(&mu);
        dst = d;
        src = s;
        totalLen = n;
        stridedMode = false;
        cursor.store(0, std::memory_order_relaxed);
        remaining = startedCount;
        ++generation;
        pthread_cond_broadcast(&go);
        pthread_mutex_unlock(&mu);
        runWork(d, s, n, false, 0, 0, 0, 0);
        pthread_mutex_lock(&mu);
        while (remaining > 0) pthread_cond_wait(&done, &mu);
        pthread_mutex_unlock(&mu);
    }

    void copyRows(void *d_void, size_t dp, const void *s_void, size_t sp, size_t rb, int rows) {
        auto *d = static_cast<unsigned char *>(d_void);
        const auto *s = static_cast<const unsigned char *>(s_void);
        if (rows <= 0 || rb == 0) return;
        if (dp == rb && sp == rb) {
            copy(d, s, size_t(rows) * rb);
            return;
        }
        if (dp == sp && dp >= rb) {
            // Matching padded stride (e.g. 1088px AHB == 1088px Vulkan linear pitch): copy contiguously.
            const size_t span = size_t(rows - 1) * dp + rb;
            copy(d, s, span);
            return;
        }
        if (size_t(rows) * rb < (1u << 20)) {
            for (int y = 0; y < rows; ++y) std::memcpy(d + size_t(y) * dp, s + size_t(y) * sp, rb);
            return;
        }
        ensureStarted();
        if (startedCount == 0) {
            for (int y = 0; y < rows; ++y) std::memcpy(d + size_t(y) * dp, s + size_t(y) * sp, rb);
            return;
        }
        pthread_mutex_lock(&mu);
        dst = d;
        src = s;
        stridedMode = true;
        dstPitch = dp;
        srcPitch = sp;
        rowBytes = rb;
        totalRows = rows;
        cursor.store(0, std::memory_order_relaxed);
        remaining = startedCount;
        ++generation;
        pthread_cond_broadcast(&go);
        pthread_mutex_unlock(&mu);
        runWork(d, s, 0, true, dp, sp, rb, rows);
        pthread_mutex_lock(&mu);
        while (remaining > 0) pthread_cond_wait(&done, &mu);
        pthread_mutex_unlock(&mu);
    }
};

struct ShmReleaseEntry {
    const void *data = nullptr;
    wl_resource *res = nullptr;
    bool earlyReleased = false;
    bool pendingRelease = false;
    bool listenerAttached = false;
    WlListener destroyListener{};
};

struct ShmReleaseTracker {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    ShmReleaseEntry entries[32];
    int nextSlot = 0;

    static void unlinkListenerLocked(ShmReleaseEntry &e) {
        if (!e.listenerAttached) return;
        if (e.destroyListener.link.prev) e.destroyListener.link.prev->next = e.destroyListener.link.next;
        if (e.destroyListener.link.next) e.destroyListener.link.next->prev = e.destroyListener.link.prev;
        e.destroyListener.link.prev = nullptr;
        e.destroyListener.link.next = nullptr;
        e.listenerAttached = false;
    }

    static void clearEntryLocked(ShmReleaseEntry &e) {
        unlinkListenerLocked(e);
        e.data = nullptr;
        e.res = nullptr;
        e.earlyReleased = false;
        e.pendingRelease = false;
    }

    static void onResourceDestroyed(WlListener *listener, void * /*data*/);

    static void attachListenerLocked(ShmReleaseEntry &e, wl_resource *res) {
        static void (*add_destroy)(wl_resource *, WlListener *) = nullptr;
        if (!add_destroy) {
            add_destroy = reinterpret_cast<void (*)(wl_resource *, WlListener *)>(
                dlsym(RTLD_NEXT, "wl_resource_add_destroy_listener"));
        }
        if (add_destroy && res) {
            e.destroyListener.link.prev = nullptr;
            e.destroyListener.link.next = nullptr;
            e.destroyListener.notify = &ShmReleaseTracker::onResourceDestroyed;
            add_destroy(res, &e.destroyListener);
            e.listenerAttached = true;
        }
    }

    // Must be called on the Wayland/GUI thread.
    void track(wl_resource *res, const void *data) {
        if (!res || !data) return;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res) {
                e.data = data;
                e.earlyReleased = false;
                e.pendingRelease = false;
                pthread_mutex_unlock(&mu);
                return;
            }
            if (e.data == data) {
                clearEntryLocked(e);
                e.res = res;
                e.data = data;
                attachListenerLocked(e, res);
                pthread_mutex_unlock(&mu);
                return;
            }
        }
        auto &slot = entries[nextSlot];
        clearEntryLocked(slot);
        slot.res = res;
        slot.data = data;
        attachListenerLocked(slot, res);
        nextSlot = (nextSlot + 1) & 31;
        pthread_mutex_unlock(&mu);
    }

    // Must be called on the Wayland/GUI thread.
    void untrack(wl_resource *res) {
        if (!res) return;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res) clearEntryLocked(e);
        }
        pthread_mutex_unlock(&mu);
    }

    // Must be called on the Wayland/GUI thread.
    bool consumeEarlyRelease(wl_resource *res) {
        if (!res) return false;
        bool wasEarly = false;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res) {
                wasEarly = e.earlyReleased;
                clearEntryLocked(e);
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return wasEarly;
    }

    wl_resource *takeForEarlyRelease(const void *data) {
        if (!data) return nullptr;
        wl_resource *res = nullptr;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.data == data && e.res && !e.earlyReleased) {
                e.earlyReleased = true;
                e.pendingRelease = false;
                res = e.res;
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return res;
    }

    bool markPendingEarlyRelease(const void *data) {
        if (!data) return false;
        bool marked = false;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.data == data && e.res && !e.earlyReleased && !e.pendingRelease) {
                e.pendingRelease = true;
                marked = true;
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return marked;
    }

    // Must be called on the Wayland/GUI thread.
    int drainPendingReleases(wl_resource **out, int maxOut) {
        int count = 0;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.pendingRelease && !e.earlyReleased && e.res && count < maxOut) {
                e.pendingRelease = false;
                e.earlyReleased = true;
                out[count++] = e.res;
            }
        }
        pthread_mutex_unlock(&mu);
        return count;
    }
};

ShmReleaseTracker &shmTracker() {
    static ShmReleaseTracker t;
    return t;
}

void ShmReleaseTracker::onResourceDestroyed(WlListener *listener, void *) {
    auto &t = shmTracker();
    pthread_mutex_lock(&t.mu);
    for (auto &e : t.entries) {
        if (&e.destroyListener == listener) {
            clearEntryLocked(e);
            break;
        }
    }
    pthread_mutex_unlock(&t.mu);
}

ParallelPboCopy &pboCopier() {
    static ParallelPboCopy c;
    return c;
}

// Fullscreen app Direct Scanout shared state: bypasses Lipstick's Turnip GPU upload + draw +
// vkCmdCopyImageToBuffer readback when a single fullscreen app is unobstructed, letting Android's
// native Adreno GLES3 composite (cached static ApplicationBackground + app wl_shm + FPS overlay).
struct DirectScanout {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    bool triedInit = false;
    unsigned char *base = nullptr;
    size_t mapLen = 0;
    size_t frameBytes = 0;
    int screenW = 0;
    int screenH = 0;
    DirectHeader *hdr = nullptr;
    unsigned char *atlasBuf = nullptr;

    // Zero-copy Android AHardwareBuffer direct scanout slots (bypass Java ByteBuffer.put + glTexSubImage2D).
    int ahbFds[3] = {-1, -1, -1};
    unsigned char *ahbPtr[3] = {nullptr, nullptr, nullptr};
    size_t ahbStrideBytes = 0;
    size_t ahbSlotBytes = 0;
    bool ahbActive = false;

    // Dedicated binary AF_UNIX SOCK_DGRAM wakeup socket (bypasses stderr log pipe).
    int wakeFd = -1;
    struct sockaddr_un wakeAddr{};
    socklen_t wakeAddrLen = 0;

    // Dirty-row tracking across the 3-slot direct ring (cached CPU shadow avoids reading uncached DMA-BUF).
    std::vector<unsigned char> directShadow;
    bool shadowValid = false;
    int fullStreak = 0;
    int slotDirtyTop[3] = {0, 0, 0};
    int slotDirtyEnd[3] = {0, 0, 0};

    std::atomic<bool> eligible{false};
    std::atomic<bool> bgCaptured{false};
    std::atomic<uint64_t> curBgKey{0};
    std::atomic<bool> hasAppFrame{false};
    std::atomic<int> lastWrittenSlot{-1};
    std::atomic<bool> needsSyncFromDirect{false};
    std::atomic<bool> needsSyncOverlayFromDirect{false};
    std::atomic<bool> twoLayerMode{false};
    std::atomic<const void *> botSurface{nullptr};
    std::atomic<const void *> topSurface{nullptr};
    std::atomic<bool> loggedSkip{false};
    void *wlDisplay = nullptr;
    void *wlSurface = nullptr;

    void initAhbAndWakeLocked(int w, int h) {
        if (const char *wakePath = std::getenv("SFOS_DIRECT_WAKE"); wakePath && *wakePath) {
            const size_t len = std::strlen(wakePath);
            if (len > 0 && len < sizeof(wakeAddr.sun_path)) {
                int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
                if (fd >= 0) {
                    std::memset(&wakeAddr, 0, sizeof(wakeAddr));
                    wakeAddr.sun_family = AF_UNIX;
                    std::memcpy(wakeAddr.sun_path, wakePath, len + 1);
                    wakeAddrLen = socklen_t(sizeof(wakeAddr.sun_family) + len + 1);
                    wakeFd = fd;
                }
            }
        }
        const char *ahbPath = std::getenv("SFOS_AHB_SOCKET");
        if (!ahbPath || !*ahbPath) return;
        const size_t len = std::strlen(ahbPath);
        if (len == 0 || len >= sizeof(sockaddr_un::sun_path)) return;
        int sfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sfd < 0) return;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, ahbPath, len + 1);
        if (::connect(sfd, reinterpret_cast<struct sockaddr *>(&addr),
                      socklen_t(sizeof(addr.sun_family) + len + 1)) != 0) {
            ::close(sfd);
            return;
        }
        AhbWireInfo info{};
        struct iovec iov{ &info, sizeof(info) };
        alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * SFOS_AHB_TOTAL_SLOTS)]{};
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        ssize_t n;
        do { n = ::recvmsg(sfd, &msg, MSG_CMSG_CLOEXEC); } while (n < 0 && errno == EINTR);
        ::close(sfd);
        if (n != ssize_t(sizeof(info)) || info.magic != SFOS_AHB_MAGIC
                || int(info.width) != w || int(info.height) != h
                || (info.flags & 1u) == 0 || int(info.directStridePx) < w) {
            return;
        }
        int recFds[SFOS_AHB_TOTAL_SLOTS];
        for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) recFds[i] = -1;
        int gotFds = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                const size_t dataBytes = cm->cmsg_len - CMSG_LEN(0);
                const int cnt = int(dataBytes / sizeof(int));
                for (int i = 0; i < cnt && gotFds < SFOS_AHB_TOTAL_SLOTS; ++i) {
                    std::memcpy(&recFds[gotFds++], CMSG_DATA(cm) + size_t(i) * sizeof(int), sizeof(int));
                }
            }
        }
        // Close desktop slots [3..4] (used by quick); keep direct slots [0..2].
        for (int i = SFOS_AHB_DIRECT_SLOTS; i < gotFds; ++i) {
            if (recFds[i] >= 0) ::close(recFds[i]);
        }
        if (gotFds < SFOS_AHB_DIRECT_SLOTS) {
            for (int i = 0; i < gotFds; ++i) if (recFds[i] >= 0) ::close(recFds[i]);
            return;
        }
        const size_t strideBytes = size_t(info.directStridePx) * 4u;
        const size_t slotBytes = size_t(info.directBytes);
        if (slotBytes < strideBytes * size_t(h)) {
            for (int i = 0; i < SFOS_AHB_DIRECT_SLOTS; ++i) ::close(recFds[i]);
            return;
        }
        bool ok = true;
        for (int i = 0; i < SFOS_AHB_DIRECT_SLOTS; ++i) {
            void *p = ::mmap(nullptr, slotBytes, PROT_READ | PROT_WRITE, MAP_SHARED, recFds[i], 0);
            if (p == MAP_FAILED) { ok = false; break; }
            ahbFds[i] = recFds[i];
            ahbPtr[i] = static_cast<unsigned char *>(p);
        }
        if (!ok) {
            for (int i = 0; i < SFOS_AHB_DIRECT_SLOTS; ++i) {
                if (ahbPtr[i]) { ::munmap(ahbPtr[i], slotBytes); ahbPtr[i] = nullptr; }
                if (ahbFds[i] >= 0) { ::close(ahbFds[i]); ahbFds[i] = -1; }
                else if (recFds[i] >= 0) ::close(recFds[i]);
            }
            return;
        }
        ahbStrideBytes = strideBytes;
        ahbSlotBytes = slotBytes;
        ahbActive = true;
        hdr->appAhbMode.store(1, std::memory_order_release);
        fprintf(stderr, "SFOS_DIRECT_AHB=ready stride=%u bytes=%zu wake=%d\n",
                info.directStridePx, slotBytes, wakeFd >= 0 ? 1 : 0);
    }

    void notifyReady() const {
        if (wakeFd >= 0) {
            const unsigned char b = 1;
            if (::sendto(wakeFd, &b, 1, MSG_DONTWAIT,
                         reinterpret_cast<const struct sockaddr *>(&wakeAddr), wakeAddrLen) == 1) {
                return;
            }
        }
        ssize_t r = ::write(STDERR_FILENO, "SFOS_DIRECT_READY\n", 18);
        (void)r;
    }

    bool ensureMapped(int w, int h) {
        if (base) return w == screenW && h == screenH;
        pthread_mutex_lock(&mu);
        if (base) {
            const bool ok = (w == screenW && h == screenH);
            pthread_mutex_unlock(&mu);
            return ok;
        }
        if (triedInit || w <= 0 || h <= 0) {
            pthread_mutex_unlock(&mu);
            return false;
        }
        triedInit = true;
        const char *path = std::getenv("SFOS_DIRECT_SHM");
        if (!path || !*path) {
            pthread_mutex_unlock(&mu);
            return false;
        }
        const size_t expected = directTotalBytes(w, h);
        const int fd = ::open(path, O_RDWR);
        if (fd < 0) {
            pthread_mutex_unlock(&mu);
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || size_t(st.st_size) < expected) {
            ::close(fd);
            pthread_mutex_unlock(&mu);
            return false;
        }
        void *p = ::mmap(nullptr, expected, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        ::unlink(path);
        if (p == MAP_FAILED) {
            pthread_mutex_unlock(&mu);
            return false;
        }
        base = static_cast<unsigned char *>(p);
        mapLen = expected;
        screenW = w;
        screenH = h;
        frameBytes = size_t(w) * size_t(h) * 4u;
        hdr = reinterpret_cast<DirectHeader *>(base + frameBytes * 4u);
        atlasBuf = base + frameBytes * 4u + kDirectHeaderSize;
        hdr->width.store(uint32_t(w), std::memory_order_relaxed);
        hdr->height.store(uint32_t(h), std::memory_order_relaxed);
        hdr->active.store(0, std::memory_order_release);
        hdr->appAhbMode.store(0, std::memory_order_release);
        hdr->dirtyTop.store(0, std::memory_order_relaxed);
        hdr->dirtyBottom.store(0, std::memory_order_relaxed);
        hdr->layerOrder.store(0, std::memory_order_relaxed);
        hdr->bgDirtyTop.store(0, std::memory_order_relaxed);
        hdr->bgDirtyBottom.store(0, std::memory_order_relaxed);
        for (int i = 0; i < 3; ++i) { slotDirtyTop[i] = 0; slotDirtyEnd[i] = h; }
        initAhbAndWakeLocked(w, h);
        fprintf(stderr, "SFOS_DIRECT_SHM=ready %dx%d bytes=%zu ahb=%d\n", w, h, expected, int(ahbActive));
        pthread_mutex_unlock(&mu);
        return true;
    }

    unsigned char *appSlotPtr(int slot) const {
        return ahbActive ? ahbPtr[slot] : (base + size_t(slot) * frameBytes);
    }

    size_t appSlotStride() const {
        return ahbActive ? ahbStrideBytes : (size_t(screenW) * 4u);
    }

    unsigned char *bgSlotPtr() const {
        return base + 3u * frameBytes;
    }

    void resetDirtyAll() {
        shadowValid = false;
        fullStreak = 0;
        for (int i = 0; i < 3; ++i) { slotDirtyTop[i] = 0; slotDirtyEnd[i] = screenH; }
    }

    // Writes changed rows into slot (with DMA_BUF_IOCTL_SYNC when AHB-backed).
    // Returns false if the new frame is pixel-identical to the already displayed frame.
    bool writeAppFrame(int slot, const unsigned char *src, int w, int h, size_t srcPitch, int &outSkipTop, int &outSkipBottom) {
        const size_t rowBytes = size_t(w) * 4u;
        if (srcPitch < rowBytes) srcPitch = rowBytes;
        if (directShadow.size() != frameBytes) {
            directShadow.assign(frameBytes, 0);
            resetDirtyAll();
        }
        int first = 0, end = h;
        const bool bypassShadow = fullStreak >= 2 && (fullStreak % 240) != 0;
        if (!bypassShadow && shadowValid) {
            const unsigned char *sh = directShadow.data();
            // Coarse 8-row stride scan cuts unchanged-region memory bandwidth by ~85% on 1080p/1440p frames.
            while (first + 8 <= end && std::memcmp(sh + size_t(first) * rowBytes, src + size_t(first) * srcPitch, rowBytes) == 0)
                first += 8;
            if (first > 0) {
                int back = first > 7 ? (first - 7) : 0;
                while (back < first && std::memcmp(sh + size_t(back) * rowBytes, src + size_t(back) * srcPitch, rowBytes) == 0)
                    ++back;
                first = back;
            }
            while (first < end && std::memcmp(sh + size_t(first) * rowBytes, src + size_t(first) * srcPitch, rowBytes) == 0)
                ++first;
            if (first == end) {
                fullStreak = 0;
                return false;
            }
            while (end - 8 > first && std::memcmp(sh + size_t(end - 1) * rowBytes, src + size_t(end - 1) * srcPitch, rowBytes) == 0)
                end -= 8;
            {
                int fwd = end + 7 < h ? (end + 7) : h;
                while (fwd > end && std::memcmp(sh + size_t(fwd - 1) * rowBytes, src + size_t(fwd - 1) * srcPitch, rowBytes) == 0)
                    --fwd;
                end = fwd;
            }
            while (end > first + 1 && std::memcmp(sh + size_t(end - 1) * rowBytes, src + size_t(end - 1) * srcPitch, rowBytes) == 0)
                --end;
        }
        for (int k = 0; k < 3; ++k) {
            if (first < slotDirtyTop[k]) slotDirtyTop[k] = first;
            if (end > slotDirtyEnd[k]) slotDirtyEnd[k] = end;
        }
        const int copyFirst = (slotDirtyTop[slot] < slotDirtyEnd[slot]) ? slotDirtyTop[slot] : first;
        const int copyEnd = (slotDirtyTop[slot] < slotDirtyEnd[slot]) ? slotDirtyEnd[slot] : end;
        const int copyRows = copyEnd - copyFirst;
        const size_t dstStride = appSlotStride();
        unsigned char *dst = appSlotPtr(slot);

        if (ahbActive && ahbFds[slot] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_START | SFOS_DMA_BUF_SYNC_WRITE };
            ::ioctl(ahbFds[slot], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        pboCopier().copyRows(dst + size_t(copyFirst) * dstStride, dstStride,
                             src + size_t(copyFirst) * srcPitch, srcPitch,
                             rowBytes, copyRows);
        if (ahbActive && ahbFds[slot] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_END | SFOS_DMA_BUF_SYNC_WRITE };
            ::ioctl(ahbFds[slot], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        slotDirtyTop[slot] = h;
        slotDirtyEnd[slot] = 0;

        const int changedRows = end - first;
        if (changedRows >= h / 3) {
            ++fullStreak;
            if (fullStreak >= 2 && (fullStreak % 240) != 0) {
                shadowValid = false;
                for (int k = 0; k < 3; ++k) {
                    if (k != slot) { slotDirtyTop[k] = 0; slotDirtyEnd[k] = h; }
                }
            } else {
                pboCopier().copyRows(directShadow.data() + size_t(first) * rowBytes, rowBytes,
                                     src + size_t(first) * srcPitch, srcPitch,
                                     rowBytes, changedRows);
                shadowValid = true;
            }
        } else {
            fullStreak = 0;
            pboCopier().copyRows(directShadow.data() + size_t(first) * rowBytes, rowBytes,
                                 src + size_t(first) * srcPitch, srcPitch,
                                 rowBytes, changedRows);
            shadowValid = true;
        }
        outSkipTop = first;
        outSkipBottom = h - end;
        return true;
    }

    // Writes changed rows of the 2-layer top overlay (e.g. Sailfish Browser chrome toolbar) into
    // CPU-cached bgSlotPtr() and records dirty row bounds so QuickSurface uploads only ~150 rows via PBO.
    // Returns false when the overlay frame is pixel-identical to what is already in bgSlotPtr().
    bool writeOverlayFrame(const unsigned char *src, int w, int h, size_t srcPitch, bool forceFull) {
        if (!base || !hdr || !src || w != screenW || h != screenH) return false;
        const size_t rowBytes = size_t(w) * 4u;
        if (srcPitch < rowBytes) srcPitch = rowBytes;
        unsigned char *dst = bgSlotPtr();
        int first = 0, end = h;
        if (!forceFull && bgCaptured.load(std::memory_order_acquire)) {
            while (first + 8 <= end && std::memcmp(dst + size_t(first) * rowBytes, src + size_t(first) * srcPitch, rowBytes) == 0)
                first += 8;
            if (first > 0) {
                int back = first > 7 ? (first - 7) : 0;
                while (back < first && std::memcmp(dst + size_t(back) * rowBytes, src + size_t(back) * srcPitch, rowBytes) == 0)
                    ++back;
                first = back;
            }
            while (first < end && std::memcmp(dst + size_t(first) * rowBytes, src + size_t(first) * srcPitch, rowBytes) == 0)
                ++first;
            if (first == end) return false;
            while (end - 8 > first && std::memcmp(dst + size_t(end - 1) * rowBytes, src + size_t(end - 1) * srcPitch, rowBytes) == 0)
                end -= 8;
            {
                int fwd = end + 7 < h ? (end + 7) : h;
                while (fwd > end && std::memcmp(dst + size_t(fwd - 1) * rowBytes, src + size_t(fwd - 1) * srcPitch, rowBytes) == 0)
                    --fwd;
                end = fwd;
            }
            while (end > first + 1 && std::memcmp(dst + size_t(end - 1) * rowBytes, src + size_t(end - 1) * srcPitch, rowBytes) == 0)
                --end;
        }
        const int rows = end - first;
        pboCopier().copyRows(dst + size_t(first) * rowBytes, rowBytes,
                             src + size_t(first) * srcPitch, srcPitch, rowBytes, rows);
        hdr->bgDirtyTop.store(uint32_t(first), std::memory_order_relaxed);
        hdr->bgDirtyBottom.store(uint32_t(h - end), std::memory_order_relaxed);
        hdr->bgSeq.fetch_add(1, std::memory_order_release);
        bgCaptured.store(true, std::memory_order_release);
        return true;
    }

    const unsigned char *readCompactSlot(int slot) {
        if (shadowValid && directShadow.size() == frameBytes) return directShadow.data();
        if (!ahbActive) return base + size_t(slot) * frameBytes;
        if (directShadow.size() != frameBytes) directShadow.assign(frameBytes, 0);
        if (ahbFds[slot] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_START | SFOS_DMA_BUF_SYNC_READ };
            ::ioctl(ahbFds[slot], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        const size_t compactStride = size_t(screenW) * 4u;
        pboCopier().copyRows(directShadow.data(), compactStride,
                             ahbPtr[slot], ahbStrideBytes,
                             compactStride, screenH);
        if (ahbFds[slot] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_END | SFOS_DMA_BUF_SYNC_READ };
            ::ioctl(ahbFds[slot], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        shadowValid = true;
        return directShadow.data();
    }
};

DirectScanout &direct() {
    static DirectScanout d;
    return d;
}

static thread_local int g_skipFrame = 0;
static thread_local int g_pendingPublishSlot = -1;
static thread_local bool g_pendingFpsOnly = false;
static thread_local const void *g_curWaylandSurface = nullptr;

static void (*real_wl_resource_post_event_ptr)() = nullptr;

static void init_real_post_event() {
    if (!real_wl_resource_post_event_ptr) {
        real_wl_resource_post_event_ptr = reinterpret_cast<void (*)()>(dlsym(RTLD_NEXT, "wl_resource_post_event"));
    }
}

static void sendReleaseOnWaylandThread(wl_resource *res) {
    if (!res) return;
    static void (*real_post_array)(wl_resource *, uint32_t, void *) = nullptr;
    static wl_client *(*real_get_client)(wl_resource *) = nullptr;
    static void (*real_client_flush)(wl_client *) = nullptr;
    if (!real_post_array)
        real_post_array = reinterpret_cast<void (*)(wl_resource *, uint32_t, void *)>(
            dlsym(RTLD_NEXT, "wl_resource_post_event_array"));
    if (!real_get_client)
        real_get_client = reinterpret_cast<wl_client *(*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_resource_get_client"));
    if (!real_client_flush)
        real_client_flush = reinterpret_cast<void (*)(wl_client *)>(dlsym(RTLD_NEXT, "wl_client_flush"));
    if (real_post_array) {
        real_post_array(res, 0, nullptr);
        if (real_get_client && real_client_flush) {
            if (wl_client *cl = real_get_client(res)) real_client_flush(cl);
        }
    }
}

class EarlyReleaseDispatcher final : public QObject {
public:
    bool event(QEvent *ev) override {
        if (ev->type() == QEvent::User) {
            wl_resource *batch[32];
            const int n = shmTracker().drainPendingReleases(batch, 32);
            for (int i = 0; i < n; ++i) sendReleaseOnWaylandThread(batch[i]);
            return true;
        }
        return QObject::event(ev);
    }
};

static EarlyReleaseDispatcher *earlyDispatcher = nullptr;

static void ensureEarlyDispatcherOnGuiThread() {
    if (earlyDispatcher) return;
    if (auto *app = QCoreApplication::instance()) {
        if (QThread::currentThread() == app->thread()) {
            earlyDispatcher = new EarlyReleaseDispatcher();
            earlyDispatcher->setParent(app);
        }
    }
}

void releaseShmBufferEarly(const void *data) {
    auto *app = QCoreApplication::instance();
    if (!app || QThread::currentThread() == app->thread()) {
        wl_resource *res = shmTracker().takeForEarlyRelease(data);
        if (res) sendReleaseOnWaylandThread(res);
        return;
    }
    if (earlyDispatcher && shmTracker().markPendingEarlyRelease(data)) {
        QCoreApplication::postEvent(earlyDispatcher, new QEvent(QEvent::User), Qt::HighEventPriority);
    }
}

struct TexSlot {
    GLuint tex = 0;
    int w = 0;
    int h = 0;
    bool inUse = false;
    bool dirtyFull = true;
    int fullStreak = 0;
    const void *ownerSurface = nullptr;
    std::vector<unsigned char> shadow;
};

struct PoolState {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    QOpenGLContext *ctx = nullptr;
    bool checked = false;
    bool bgraOk = false;
    bool es3SwizzleOk = false;
    bool pboOk = false;
    void *(*mapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
    GLboolean (*unmapBuffer)(GLenum) = nullptr;
    void (*texStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
    static constexpr int kPoolSlots = 16;
    static constexpr int kMaxShadowSlots = 4;
    GLuint pbos[4] = {0, 0, 0, 0};
    int pboIdx = 0;
    size_t pboCap = 0;
    TexSlot entries[kPoolSlots];
    int activeCount = 0;
    int shadowCount = 0;

    void initForCurrentContext() {
        auto *cur = QOpenGLContext::currentContext();
        if (checked && cur == ctx) return;
        ctx = cur;
        checked = true;
        bgraOk = false;
        es3SwizzleOk = false;
        pboOk = false;
        pbos[0] = pbos[1] = pbos[2] = pbos[3] = 0;
        pboCap = 0;
        for (auto &s : entries) { s.tex = 0; s.w = s.h = 0; s.inUse = false; s.dirtyFull = true; s.fullStreak = 0; s.ownerSurface = nullptr; s.shadow.clear(); }
        shadowCount = 0;
        const char *exts = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        if (exts && std::strstr(exts, "GL_EXT_texture_format_BGRA8888")) bgraOk = true;
        mapBufferRange = reinterpret_cast<void *(*)(GLenum, GLintptr, GLsizeiptr, GLbitfield)>(
            eglGetProcAddress("glMapBufferRange"));
        unmapBuffer = reinterpret_cast<GLboolean (*)(GLenum)>(
            eglGetProcAddress("glUnmapBuffer"));
        texStorage2D = reinterpret_cast<void (*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei)>(
            eglGetProcAddress("glTexStorage2D"));
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (ver && std::strstr(ver, "OpenGL ES 3.")) {
            es3SwizzleOk = true;
            if (mapBufferRange && unmapBuffer) {
                glGenBuffers(4, pbos);
                if (pbos[0] && pbos[1] && pbos[2] && pbos[3]) pboOk = true;
            }
        }
        fprintf(stderr, "SFOS_FASTTEX bgra=%d swiz=%d pbo=%d ring=4 ver=%s\n", int(bgraOk), int(es3SwizzleOk), int(pboOk), ver ? ver : "?");
    }

    TexSlot *acquire(int w, int h, const void *surf = nullptr) {
        pthread_mutex_lock(&mu);
        TexSlot *freeExact = nullptr;
        TexSlot *freeSame = nullptr;
        TexSlot *freeOther = nullptr;
        for (auto &s : entries) {
            if (s.inUse) continue;
            if (s.tex && s.w == w && s.h == h) {
                if (surf && s.ownerSurface == surf) { freeExact = &s; break; }
                if (!freeSame) freeSame = &s;
            } else if (!freeOther) {
                freeOther = &s;
            }
        }
        TexSlot *s = freeExact ? freeExact : (freeSame ? freeSame : freeOther);
        if (!s) {
            pthread_mutex_unlock(&mu);
            return nullptr;
        }
        const bool sameOwner = (surf != nullptr && s->ownerSurface == surf && s->w == w && s->h == h);
        s->inUse = true;
        s->ownerSurface = surf;
        if (!sameOwner) {
            s->dirtyFull = true;
            s->fullStreak = 0;
        }
        ++activeCount;
        pthread_mutex_unlock(&mu);
        if (s->tex && (s->w != w || s->h != h)) {
            glDeleteTextures(1, &s->tex);
            s->tex = 0;
            if (!s->shadow.empty()) {
                s->shadow.clear();
                s->shadow.shrink_to_fit();
                if (shadowCount > 0) --shadowCount;
            }
        }
        if (!s->tex) {
            glGenTextures(1, &s->tex);
            glBindTexture(GL_TEXTURE_2D, s->tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (es3SwizzleOk) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
                if (texStorage2D)
                    texStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
                else
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, w, h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
            }
            s->w = w;
            s->h = h;
            s->dirtyFull = true;
            if (shadowCount < kMaxShadowSlots) {
                s->shadow.assign(size_t(w) * size_t(h) * 4, 0);
                ++shadowCount;
            }
        }
        return s;
    }

    void release(TexSlot *s) {
        if (!s) return;
        pthread_mutex_lock(&mu);
        s->inUse = false;
        if (activeCount > 0) --activeCount;
        pthread_mutex_unlock(&mu);
    }

    // Copy the latest cached shadow pixels for a fullscreen QWaylandSurface (if still fresh)
    // so 2-layer Direct Scanout engages on Frame 0 without an FBO grabToImage round-trip.
    bool copySurfaceShadow(const void *surf, int w, int h, std::vector<unsigned char> &out) {
        if (!surf || w <= 0 || h <= 0) return false;
        const size_t expected = size_t(w) * size_t(h) * 4u;
        pthread_mutex_lock(&mu);
        for (const auto &s : entries) {
            if (s.ownerSurface == surf && s.w == w && s.h == h && !s.dirtyFull && s.shadow.size() == expected) {
                out = s.shadow;
                pthread_mutex_unlock(&mu);
                return true;
            }
        }
        pthread_mutex_unlock(&mu);
        return false;
    }

    void uploadBuffer(TexSlot *slot, const unsigned char *src, int w, int h, size_t srcPitch, int first, int rows) {
        const size_t rowBytes = size_t(w) * 4u;
        if (srcPitch < rowBytes) srcPitch = rowBytes;
        const size_t bytes = size_t(rows) * rowBytes;
        const GLenum uploadFmt = es3SwizzleOk ? GL_RGBA : GL_BGRA_EXT;
        bool uploadedViaPbo = false;
        if (pboOk) {
            const size_t fullBytes = rowBytes * size_t(h);
            if (pboCap < fullBytes) {
                for (int b = 0; b < 4; ++b) {
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos[b]);
                    glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(fullBytes), nullptr, GL_STREAM_DRAW);
                    if (void *initMap = mapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, GLsizeiptr(fullBytes),
                                                       GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)) {
                        std::memset(initMap, 0, fullBytes);
                        unmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                    }
                }
                pboCap = fullBytes;
            }
            const GLuint pbo = pbos[pboIdx];
            pboIdx = (pboIdx + 1) & 3;
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
            void *mapped = mapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, GLsizeiptr(bytes),
                                          GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
            if (mapped) {
                pboCopier().copyRows(mapped, rowBytes, src + size_t(first) * srcPitch, srcPitch, rowBytes, rows);
                unmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, w, rows, uploadFmt, GL_UNSIGNED_BYTE, nullptr);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                uploadedViaPbo = true;
            } else {
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            }
        }
        if (!uploadedViaPbo) {
            if (srcPitch == rowBytes) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, w, rows, uploadFmt, GL_UNSIGNED_BYTE,
                                src + size_t(first) * srcPitch);
            } else {
                std::vector<unsigned char> packed(bytes);
                pboCopier().copyRows(packed.data(), rowBytes, src + size_t(first) * srcPitch, srcPitch, rowBytes, rows);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, w, rows, uploadFmt, GL_UNSIGNED_BYTE, packed.data());
            }
        }
        (void)slot;
    }
};

PoolState &pool() {
    static PoolState p;
    return p;
}

class FastWaylandTexture final : public QSGTexture {
    QImage pending;
    QSize sz;
    bool alpha;
    bool bypassed = false;
    bool isOverlaySlot = false;
    const void *ownerSurface = nullptr;
    TexSlot *slot = nullptr;

public:
    FastWaylandTexture(const QImage &img, bool hasAlpha, bool overlay = false, const void *surf = nullptr)
        : pending(img), sz(img.size()), alpha(hasAlpha), isOverlaySlot(overlay), ownerSurface(surf) {}

    FastWaylandTexture(const QSize &size, bool hasAlpha, bool isBypassed, bool overlay = false, const void *surf = nullptr)
        : sz(size), alpha(hasAlpha), bypassed(isBypassed), isOverlaySlot(overlay), ownerSurface(surf) {}

    ~FastWaylandTexture() override {
        if (slot) pool().release(slot);
    }

    int textureId() const override { return slot ? int(slot->tex) : 0; }
    QSize textureSize() const override { return sz; }
    bool hasAlphaChannel() const override { return alpha; }
    bool hasMipmaps() const override { return false; }

    bool uploadNow() {
        if (pending.isNull()) return slot != nullptr;
        auto &p = pool();
        p.initForCurrentContext();
        if (!slot) {
            slot = p.acquire(sz.width(), sz.height(), ownerSurface);
            if (!slot) {
                pending = QImage();
                return false;
            }
        }
        GLint prevTex = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glBindTexture(GL_TEXTURE_2D, slot->tex);

        auto &d = direct();
        const int w = sz.width();
        const int h = sz.height();
        const size_t rowBytes = size_t(w) * 4u;
        const size_t srcPitch = size_t(pending.bytesPerLine());

        // Seed direct slots on the setup frame so Direct Scanout can engage immediately on the next commit.
        if (d.base && d.eligible.load(std::memory_order_acquire)
                && w == d.screenW && h == d.screenH) {
            if (isOverlaySlot && d.twoLayerMode.load(std::memory_order_acquire)) {
                d.writeOverlayFrame(pending.constBits(), w, h, srcPitch, !d.bgCaptured.load(std::memory_order_acquire));
            } else if (!isOverlaySlot && !d.hasAppFrame.load(std::memory_order_relaxed)) {
                int st = 0, sb = 0;
                d.resetDirtyAll();
                d.writeAppFrame(0, pending.constBits(), w, h, srcPitch, st, sb);
                d.lastWrittenSlot.store(0, std::memory_order_release);
                d.hasAppFrame.store(true, std::memory_order_release);
            }
        }

        const unsigned char *src = pending.constBits();
        int first = 0, end = h;
        const bool keepShadowFresh = (w == d.screenW && h == d.screenH && p.activeCount >= 2);
        const bool bypassShadow = !keepShadowFresh && slot->fullStreak >= 2 && (slot->fullStreak % 240) != 0;
        if (!bypassShadow && !slot->dirtyFull && slot->shadow.size() == rowBytes * size_t(h)) {
            unsigned char *sh = slot->shadow.data();
            while (first < end && std::memcmp(sh + size_t(first) * rowBytes, src + size_t(first) * srcPitch, rowBytes) == 0)
                ++first;
            if (first < end) {
                while (end > first + 1 && std::memcmp(sh + size_t(end - 1) * rowBytes, src + size_t(end - 1) * srcPitch, rowBytes) == 0)
                    --end;
            }
        }
        if (first < end) {
            const int rows = end - first;
            if (rows >= (h * 3) / 4) {
                ++slot->fullStreak;
                if (!keepShadowFresh && slot->fullStreak >= 2 && (slot->fullStreak % 240) != 0) {
                    slot->dirtyFull = true;
                } else {
                    if (slot->shadow.size() == rowBytes * size_t(h))
                        pboCopier().copyRows(slot->shadow.data() + size_t(first) * rowBytes, rowBytes,
                                             src + size_t(first) * srcPitch, srcPitch, rowBytes, rows);
                    slot->dirtyFull = false;
                }
            } else {
                slot->fullStreak = 0;
                if (slot->shadow.size() == rowBytes * size_t(h))
                    pboCopier().copyRows(slot->shadow.data() + size_t(first) * rowBytes, rowBytes,
                                         src + size_t(first) * srcPitch, srcPitch, rowBytes, rows);
                slot->dirtyFull = false;
            }
            p.uploadBuffer(slot, src, w, h, srcPitch, first, rows);
        } else {
            slot->fullStreak = 0;
        }
        if (d.base && w == d.screenW && h == d.screenH) {
            if (isOverlaySlot) d.needsSyncOverlayFromDirect.store(false, std::memory_order_release);
            else d.needsSyncFromDirect.store(false, std::memory_order_release);
        }
        releaseShmBufferEarly(src);
        pending = QImage();
        glBindTexture(GL_TEXTURE_2D, GLuint(prevTex));
        return true;
    }

    void bind() override {
        if (__builtin_expect(g_skipFrame != 0, 0)) {
            return;
        }
        auto &p = pool();
        p.initForCurrentContext();
        if (!slot) {
            slot = p.acquire(sz.width(), sz.height(), ownerSurface);
            if (!slot) return;
        }
        glBindTexture(GL_TEXTURE_2D, slot->tex);
        updateBindOptions();

        auto &d = direct();
        const int w = sz.width();
        const int h = sz.height();

        // If exiting Direct Scanout while the app did not submit a fresh frame, sync the latest
        // direct-scanout pixels back into Lipstick's texture so edge-swipes/overlays never flicker.
        if (pending.isNull() && d.base && w == d.screenW && h == d.screenH) {
            if (isOverlaySlot && (bypassed || d.needsSyncOverlayFromDirect.load(std::memory_order_acquire))) {
                p.uploadBuffer(slot, d.bgSlotPtr(), w, h, size_t(w) * 4u, 0, h);
                slot->dirtyFull = true;
                slot->fullStreak = 0;
                bypassed = false;
                d.needsSyncOverlayFromDirect.store(false, std::memory_order_release);
            } else if (!isOverlaySlot && (bypassed || d.needsSyncFromDirect.load(std::memory_order_acquire))) {
                const int lastSlot = d.lastWrittenSlot.load(std::memory_order_acquire);
                if (lastSlot >= 0 && lastSlot < 3) {
                    p.uploadBuffer(slot, d.readCompactSlot(lastSlot), w, h, size_t(w) * 4u, 0, h);
                    slot->dirtyFull = true;
                    slot->fullStreak = 0;
                    bypassed = false;
                    d.needsSyncFromDirect.store(false, std::memory_order_release);
                }
            }
        }

        if (!pending.isNull()) {
            uploadNow();
            glBindTexture(GL_TEXTURE_2D, slot->tex);
        }
    }
};

static void sfos_comp_crash_handler(int sig, siginfo_t *si, void *uctx) {
    auto *uc = static_cast<ucontext_t *>(uctx);
    const unsigned long pc = uc ? static_cast<unsigned long>(uc->uc_mcontext.pc) : 0;
    const unsigned long lr = uc ? static_cast<unsigned long>(uc->uc_mcontext.regs[30]) : 0;
    unsigned long fp = uc ? static_cast<unsigned long>(uc->uc_mcontext.regs[29]) : 0;
    const unsigned long addr = si ? reinterpret_cast<unsigned long>(si->si_addr) : 0;
    Dl_info ip{}, il{};
    dladdr(reinterpret_cast<void *>(pc), &ip);
    dladdr(reinterpret_cast<void *>(lr), &il);
    fprintf(stderr, "SFOS_COMP_CRASH sig=%d addr=0x%lx pc=0x%lx(%s+0x%lx %s) lr=0x%lx(%s+0x%lx %s)\n",
            sig, addr,
            pc, ip.dli_fname ? ip.dli_fname : "?", ip.dli_fbase ? (pc - reinterpret_cast<unsigned long>(ip.dli_fbase)) : 0UL, ip.dli_sname ? ip.dli_sname : "",
            lr, il.dli_fname ? il.dli_fname : "?", il.dli_fbase ? (lr - reinterpret_cast<unsigned long>(il.dli_fbase)) : 0UL, il.dli_sname ? il.dli_sname : "");
    for (int depth = 0; depth < 8 && fp && (fp & 7UL) == 0; ++depth) {
        auto *frame = reinterpret_cast<unsigned long *>(fp);
        const unsigned long next_fp = frame[0];
        const unsigned long ret_pc = frame[1];
        if (!ret_pc) break;
        Dl_info di{};
        dladdr(reinterpret_cast<void *>(ret_pc), &di);
        fprintf(stderr, "SFOS_COMP_BT#%d pc=0x%lx(%s+0x%lx %s)\n", depth, ret_pc,
                di.dli_fname ? di.dli_fname : "?", di.dli_fbase ? (ret_pc - reinterpret_cast<unsigned long>(di.dli_fbase)) : 0UL,
                di.dli_sname ? di.dli_sname : "");
        if (next_fp <= fp || next_fp - fp > (1UL << 20)) break;
        fp = next_fp;
    }
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

__attribute__((constructor))
static void sfos_comp_install_crash_handler() {
    struct sigaction sa{};
    sa.sa_sigaction = sfos_comp_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
}

} // namespace

extern "C" int sfos_check_post_event(wl_resource *res, uint32_t opcode, void **real_out) {
    init_real_post_event();
    *real_out = reinterpret_cast<void *>(real_wl_resource_post_event_ptr);
    if (opcode == 0 && shmTracker().consumeEarlyRelease(res)) return 1;
    return 0;
}

extern "C" {

// --- Direct Scanout C ABI (invoked by libsfosdata.so and libangle-wayland.so inside Lipstick) ---

static const void *surfaceFromItem(const void *item) {
    if (!item) return nullptr;
    static void *(*real_surface)(const void *) = nullptr;
    if (!real_surface)
        real_surface = reinterpret_cast<void *(*)(const void *)>(dlsym(RTLD_DEFAULT, "_ZNK19QWaylandSurfaceView7surfaceEv"));
    if (!real_surface) return nullptr;
    // QWaylandSurfaceItem inherits QQuickItem (+0x0) and QWaylandSurfaceView (+0x20).
    return real_surface(static_cast<const char *>(item) + 0x20);
}

void sfos_direct_begin_frame_ex(int eligible, uint64_t bgKey, int w, int h, int fpsIdleUpdate,
                                int twoLayer, const void *botItem, const void *topItem) {
    auto &d = direct();
    if (!d.ensureMapped(w, h)) {
        g_skipFrame = 0;
        g_pendingPublishSlot = -1;
        g_pendingFpsOnly = false;
        return;
    }
    if (!eligible) {
        if (d.hdr->active.load(std::memory_order_relaxed) != 0) {
            d.hdr->active.store(0, std::memory_order_release);
        }
        d.eligible.store(false, std::memory_order_release);
        d.twoLayerMode.store(false, std::memory_order_release);
        d.botSurface.store(nullptr, std::memory_order_release);
        d.topSurface.store(nullptr, std::memory_order_release);
        d.loggedSkip.store(false, std::memory_order_relaxed);
        g_skipFrame = 0;
        g_pendingPublishSlot = -1;
        g_pendingFpsOnly = false;
        return;
    }
    const void *botSurf = surfaceFromItem(botItem);
    const void *topSurf = surfaceFromItem(topItem);
    const bool wantTwo = (twoLayer != 0 && botSurf != nullptr && topSurf != nullptr && botSurf != topSurf);
    const uint64_t prevKey = d.curBgKey.load(std::memory_order_relaxed);
    if (bgKey != prevKey || wantTwo != d.twoLayerMode.load(std::memory_order_relaxed)) {
        d.curBgKey.store(bgKey, std::memory_order_relaxed);
        d.bgCaptured.store(false, std::memory_order_release);
        d.hasAppFrame.store(false, std::memory_order_release);
        d.loggedSkip.store(false, std::memory_order_relaxed);
        d.resetDirtyAll();
        if (d.hdr->active.load(std::memory_order_relaxed) != 0) {
            d.hdr->active.store(0, std::memory_order_release);
        }
    }
    d.twoLayerMode.store(wantTwo, std::memory_order_release);
    d.botSurface.store(botSurf, std::memory_order_release);
    d.topSurface.store(topSurf, std::memory_order_release);
    d.hdr->layerOrder.store(wantTwo ? 1u : 0u, std::memory_order_release);
    d.eligible.store(true, std::memory_order_release);

    // Zero-grab instant seeding from PoolState's live per-surface wl_shm shadow cache so 2-layer
    // apps (Sailfish Browser) engage g_skipFrame=1 on Frame 0 with zero FBO grabToImage overhead.
    if (wantTwo) {
        if (!d.bgCaptured.load(std::memory_order_acquire)) {
            std::vector<unsigned char> snap;
            if (pool().copySurfaceShadow(topSurf, w, h, snap)) {
                d.writeOverlayFrame(snap.data(), w, h, size_t(w) * 4u, true);
            }
        }
        if (!d.hasAppFrame.load(std::memory_order_acquire)) {
            std::vector<unsigned char> snap;
            if (pool().copySurfaceShadow(botSurf, w, h, snap)) {
                int st = 0, sb = 0;
                d.resetDirtyAll();
                d.writeAppFrame(0, snap.data(), w, h, size_t(w) * 4u, st, sb);
                d.lastWrittenSlot.store(0, std::memory_order_release);
                d.hasAppFrame.store(true, std::memory_order_release);
            }
        }
    }

    if (d.bgCaptured.load(std::memory_order_acquire) && d.hasAppFrame.load(std::memory_order_acquire)) {
        g_skipFrame = 1;
        g_pendingPublishSlot = -1;
        g_pendingFpsOnly = (fpsIdleUpdate != 0);
        if (!d.loggedSkip.exchange(true, std::memory_order_relaxed)) {
            fprintf(stderr, "SFOS_DIRECT_SKIP=engaged mode=%s\n", wantTwo ? "2layer" : "1layer");
        }
    } else {
        g_skipFrame = 0;
        g_pendingPublishSlot = -1;
        g_pendingFpsOnly = false;
    }
}

int sfos_direct_is_bg_captured(uint64_t bgKey) {
    auto &d = direct();
    return (d.base && bgKey != 0 && bgKey == d.curBgKey.load(std::memory_order_acquire)
            && d.bgCaptured.load(std::memory_order_acquire)) ? 1 : 0;
}

void sfos_direct_begin_frame(int eligible, uint64_t bgKey, int w, int h, int fpsIdleUpdate) {
    sfos_direct_begin_frame_ex(eligible, bgKey, w, h, fpsIdleUpdate, 0, nullptr, nullptr);
}

void sfos_direct_force_disable(void) {
    auto &d = direct();
    d.eligible.store(false, std::memory_order_release);
    if (d.hdr && d.hdr->active.load(std::memory_order_relaxed) != 0) {
        d.hdr->active.store(0, std::memory_order_release);
    }
}

void sfos_direct_set_bg_rgba(uint64_t bgKey, const void *rgba, int w, int h) {
    auto &d = direct();
    if (!rgba || !d.ensureMapped(w, h)) return;
    if (bgKey == 0 || bgKey != d.curBgKey.load(std::memory_order_acquire)) return;
    pboCopier().copy(d.bgSlotPtr(), rgba, d.frameBytes);
    d.hdr->bgDirtyTop.store(0, std::memory_order_relaxed);
    d.hdr->bgDirtyBottom.store(0, std::memory_order_relaxed);
    d.hdr->bgSeq.fetch_add(1, std::memory_order_release);
    d.bgCaptured.store(true, std::memory_order_release);
}

void sfos_direct_set_bg_solid(uint64_t bgKey, uint32_t rgbaPixel, int w, int h) {
    auto &d = direct();
    if (!d.ensureMapped(w, h)) return;
    if (bgKey == 0 || bgKey != d.curBgKey.load(std::memory_order_acquire)) return;
    auto *dst = reinterpret_cast<uint32_t *>(d.bgSlotPtr());
    const size_t pixels = size_t(w) * size_t(h);
    for (size_t i = 0; i < pixels; ++i) dst[i] = rgbaPixel;
    d.hdr->bgDirtyTop.store(0, std::memory_order_relaxed);
    d.hdr->bgDirtyBottom.store(0, std::memory_order_relaxed);
    d.hdr->bgSeq.fetch_add(1, std::memory_order_release);
    d.bgCaptured.store(true, std::memory_order_release);
}

int sfos_direct_is_skipping_frame(void) {
    return g_skipFrame;
}

int sfos_direct_has_frame_work(void) {
    return (g_pendingPublishSlot >= 0 || g_pendingFpsOnly) ? 1 : 0;
}

void sfos_direct_set_fps_atlas(const void *rgba, int w, int h, int cellW, int cornerX, int screenW, int screenH) {
    auto &d = direct();
    if (!d.ensureMapped(screenW, screenH)) return;
    const size_t bytes = size_t(w) * size_t(h) * 4u;
    if (!rgba || w <= 0 || h <= 0 || cellW <= 0 || bytes > kDirectAtlasMaxBytes) return;
    std::memcpy(d.atlasBuf, rgba, bytes);
    d.hdr->fpsAtlasW.store(uint32_t(w), std::memory_order_relaxed);
    d.hdr->fpsAtlasH.store(uint32_t(h), std::memory_order_relaxed);
    d.hdr->fpsCellW.store(uint32_t(cellW), std::memory_order_relaxed);
    d.hdr->fpsCornerX.store(uint32_t(cornerX), std::memory_order_relaxed);
    d.hdr->fpsAtlasSeq.fetch_add(1, std::memory_order_release);
}

void sfos_direct_update_fps(int mode, int fpsValue, uint32_t lastDtUs, int histPos, const float *histMs, int histLen) {
    auto &d = direct();
    if (!d.hdr) return;
    d.hdr->fpsMode.store(uint32_t(mode), std::memory_order_relaxed);
    d.hdr->fpsValue.store(uint32_t(fpsValue), std::memory_order_relaxed);
    d.hdr->fpsLastDtUs.store(lastDtUs, std::memory_order_relaxed);
    d.hdr->fpsHistPos.store(uint32_t(histPos), std::memory_order_relaxed);
    if (mode == 2 && histMs && histLen > 0) {
        const int n = histLen < 120 ? histLen : 120;
        for (int i = 0; i < n; ++i) {
            float v = histMs[i] * 10.0f;
            if (v < 0.0f) v = 0.0f;
            if (v > 65535.0f) v = 65535.0f;
            d.hdr->fpsHistTenthsMs[i] = uint32_t(v + 0.5f);
        }
    }
}

void sfos_direct_set_wayland_surface(void *dpy, void *surf) {
    auto &d = direct();
    d.wlDisplay = dpy;
    d.wlSurface = surf;
}

int sfos_direct_consume_skip_swap(void) {
    if (!g_skipFrame) return 0;
    g_skipFrame = 0;
    auto &d = direct();
    const int slot = g_pendingPublishSlot;
    const bool fpsOnly = g_pendingFpsOnly;
    g_pendingPublishSlot = -1;
    g_pendingFpsOnly = false;
    // Commit any pending wl_surface.frame callback from QtWaylandClient without attaching a new buffer
    // so Lipstick's outer Wayland frame-sync never stalls when Turnip eglSwapBuffers is bypassed.
    if (d.wlSurface && d.wlDisplay) {
        static void (*marshal_array)(void *, uint32_t, void *) = nullptr;
        static int (*dpy_flush)(void *) = nullptr;
        if (!marshal_array) marshal_array = reinterpret_cast<void (*)(void *, uint32_t, void *)>(dlsym(RTLD_DEFAULT, "wl_proxy_marshal_array"));
        if (!dpy_flush) dpy_flush = reinterpret_cast<int (*)(void *)>(dlsym(RTLD_DEFAULT, "wl_display_flush"));
        if (marshal_array) marshal_array(d.wlSurface, 6 /* WL_SURFACE_COMMIT */, nullptr);
        if (dpy_flush) dpy_flush(d.wlDisplay);
    }
    if (!d.hdr) return 1;
    if (slot >= 0) {
        d.hdr->appSlot.store(uint32_t(slot), std::memory_order_relaxed);
        d.hdr->active.store(1, std::memory_order_relaxed);
        d.hdr->appSeq.fetch_add(1, std::memory_order_release);
        d.notifyReady();
    } else if (fpsOnly && d.hdr->active.load(std::memory_order_relaxed) == 1) {
        d.hdr->appSeq.fetch_add(1, std::memory_order_release);
        d.notifyReady();
    }
    return 1;
}

// --- GL / EGL hooks when Direct Scanout bypasses Lipstick's frame ---
// Interpose eglSwapBuffers here (in addition to angle-wayland.c) so Direct Scanout also
// consumes skipped frames and publishes SFOS_DIRECT_READY on software Mesa libEGL.so devices
// instead of leaving g_skipFrame=1 stuck and freezing apps after frame 1.

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    if (__builtin_expect(sfos_direct_consume_skip_swap() != 0, 0)) return EGL_TRUE;
    static EGLBoolean (*real_fn)(EGLDisplay, EGLSurface) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(dlsym(RTLD_NEXT, "eglSwapBuffers"));
    return real_fn ? real_fn(dpy, surf) : EGL_FALSE;
}

EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surf, const EGLint *rects, EGLint n_rects) {
    if (__builtin_expect(sfos_direct_consume_skip_swap() != 0, 0)) return EGL_TRUE;
    static EGLBoolean (*real_fn)(EGLDisplay, EGLSurface, const EGLint *, EGLint) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface, const EGLint *, EGLint)>(
            dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageKHR"));
    return real_fn ? real_fn(dpy, surf, rects, n_rects) : EGL_FALSE;
}

void glClear(GLbitfield mask) {
    if (__builtin_expect(g_skipFrame != 0, 0)) return;
    static void (*real_fn)(GLbitfield) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<void (*)(GLbitfield)>(dlsym(RTLD_NEXT, "glClear"));
    if (real_fn) real_fn(mask);
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (__builtin_expect(g_skipFrame != 0, 0)) return;
    static void (*real_fn)(GLenum, GLint, GLsizei) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<void (*)(GLenum, GLint, GLsizei)>(dlsym(RTLD_NEXT, "glDrawArrays"));
    if (real_fn) real_fn(mode, first, count);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    if (__builtin_expect(g_skipFrame != 0, 0)) return;
    static void (*real_fn)(GLenum, GLsizei, GLenum, const void *) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<void (*)(GLenum, GLsizei, GLenum, const void *)>(dlsym(RTLD_NEXT, "glDrawElements"));
    if (real_fn) real_fn(mode, count, type, indices);
}

// --- Wayland wl_shm early release & ARGB format fix ---

wl_shm_buffer *wl_shm_buffer_get(wl_resource *resource) {
    static wl_shm_buffer *(*real_get)(wl_resource *) = nullptr;
    static void *(*real_data)(wl_shm_buffer *) = nullptr;
    if (!real_get) real_get = reinterpret_cast<wl_shm_buffer *(*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get"));
    if (!real_data) real_data = reinterpret_cast<void *(*)(wl_shm_buffer *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get_data"));
    wl_shm_buffer *shm = real_get ? real_get(resource) : nullptr;
    if (shm && real_data) {
        ensureEarlyDispatcherOnGuiThread();
        shmTracker().track(resource, real_data(shm));
    }
    return shm;
}

void wl_resource_destroy(wl_resource *resource) {
    static void (*real_destroy)(wl_resource *) = nullptr;
    if (!real_destroy) real_destroy = reinterpret_cast<void (*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_resource_destroy"));
    shmTracker().untrack(resource);
    if (real_destroy) real_destroy(resource);
}

// Tail-call trampoline preserving all AArch64 variadic registers/stack for wl_resource_post_event.
__attribute__((naked)) void wl_resource_post_event(wl_resource *, uint32_t, ...) {
    __asm__ volatile(
        "sub sp, sp, #96\n"
        "stp x0, x1, [sp, #0]\n"
        "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"
        "stp x6, x7, [sp, #48]\n"
        "stp x8, x30, [sp, #64]\n"
        "add x2, sp, #80\n"
        "bl sfos_check_post_event\n"
        "mov x17, x0\n"
        "ldr x16, [sp, #80]\n"
        "ldp x0, x1, [sp, #0]\n"
        "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n"
        "ldp x6, x7, [sp, #48]\n"
        "ldp x8, x30, [sp, #64]\n"
        "add sp, sp, #96\n"
        "cbnz x17, 1f\n"
        "cbz x16, 1f\n"
        "br x16\n"
        "1: ret\n"
    );
}

// Turnip's Wayland WSI tags ANGLE's alpha-bearing wl_shm buffers as XRGB8888 (1).
// Reporting ARGB8888 (0) in Lipstick enables Qt SceneGraph blending over ApplicationBackground.
uint32_t wl_shm_buffer_get_format(void *buffer) {
    static uint32_t (*real_fn)(void *) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<uint32_t (*)(void *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get_format"));
    uint32_t fmt = real_fn ? real_fn(buffer) : 0;
    return fmt == 1 ? 0 : fmt;
}

// Guard upstream Sailfish Lipstick bug: WindowPixmapItem::handleWindowSizeChanged() dereferences
// QPointer<LipstickCompositorWindow> m_item at offset +0x20/+0x28 without checking whether m_item
// became null when a multi-window client (e.g. main + cover + PiP) closes or exits mid-signal.
void _ZN16WindowPixmapItem23handleWindowSizeChangedEv(void *self) {
    if (!self) return;
    auto *base = static_cast<const char *>(self);
    const void *weakData = *reinterpret_cast<void *const *>(base + 0x20);
    if (!weakData) return;
    const int strongRef = *reinterpret_cast<const int *>(static_cast<const char *>(weakData) + 4);
    // QObject-backed QPointer initializes ExternalRefCountData::strongref to -1 (0 means destroyed).
    if (strongRef == 0) return;
    const void *item = *reinterpret_cast<void *const *>(base + 0x28);
    if (!item) return;
    static void *(*real_surface)(const void *) = nullptr;
    if (!real_surface)
        real_surface = reinterpret_cast<void *(*)(const void *)>(dlsym(RTLD_DEFAULT, "_ZNK19QWaylandSurfaceView7surfaceEv"));
    if (real_surface && !real_surface(static_cast<const char *>(item) + 0x20)) return;
    static void (*real_fn)(void *) = nullptr;
    if (!real_fn)
        real_fn = reinterpret_cast<void (*)(void *)>(dlsym(RTLD_NEXT, "_ZN16WindowPixmapItem23handleWindowSizeChangedEv"));
    if (real_fn) real_fn(self);
}

// Track the currently uploading QWaylandSurface on the render thread: libQt5Compositor calls
// QWaylandSurface::mainOutput() via PLT right before QQuickWindow::createTextureFromImage(), so
// 2-layer Direct Scanout routes bottom (WebView) and top (Chrome overlay) surfaces unambiguously.
void *_ZNK15QWaylandSurface10mainOutputEv(const void *self) {
    static void *(*real_fn)(const void *) = nullptr;
    if (!real_fn)
        real_fn = reinterpret_cast<void *(*)(const void *)>(dlsym(RTLD_NEXT, "_ZNK15QWaylandSurface10mainOutputEv"));
    g_curWaylandSurface = self;
    return real_fn ? real_fn(self) : nullptr;
}

// Fast-path Wayland wl_shm surface textures in Lipstick: either direct-scanout into shared ring
// (0.6 ms copy, 0 ms Turnip GPU) or pooled GL_RGBA8+swizzle PBO upload for normal compositing.
QSGTexture *_ZNK12QQuickWindow22createTextureFromImageERK6QImage(const void *self, const QImage &image) {
    static QSGTexture *(*real_fn)(const void *, const QImage &) = nullptr;
    if (!real_fn)
        real_fn = reinterpret_cast<QSGTexture *(*)(const void *, const QImage &)>(
            dlsym(RTLD_NEXT, "_ZNK12QQuickWindow22createTextureFromImageERK6QImage"));
    const void *curSurf = g_curWaylandSurface;
    g_curWaylandSurface = nullptr;
    const auto fmt = image.format();
    if (image.width() >= 500 && image.height() >= 500
            && image.bytesPerLine() >= image.width() * 4
            && (image.bytesPerLine() & 3) == 0
            && (fmt == QImage::Format_ARGB32_Premultiplied || fmt == QImage::Format_ARGB32 || fmt == QImage::Format_RGB32)) {
        auto &d = direct();
        const bool isTwo = d.twoLayerMode.load(std::memory_order_acquire);
        const bool isOverlay = isTwo && curSurf != nullptr
                && curSurf == d.topSurface.load(std::memory_order_acquire);
        if (__builtin_expect(g_skipFrame != 0, 0) && d.base
                && image.width() == d.screenW && image.height() == d.screenH) {
            if (isOverlay) {
                if (d.writeOverlayFrame(image.constBits(), d.screenW, d.screenH, size_t(image.bytesPerLine()), false)) {
                    d.needsSyncOverlayFromDirect.store(true, std::memory_order_release);
                    g_pendingFpsOnly = true;
                }
                releaseShmBufferEarly(image.constBits());
                return new FastWaylandTexture(image.size(), true, true, true, curSurf);
            }
            const int prev = d.lastWrittenSlot.load(std::memory_order_relaxed);
            const int nextSlot = (prev + 1) % 3;
            int st = 0, sb = 0;
            if (d.writeAppFrame(nextSlot, image.constBits(), d.screenW, d.screenH, size_t(image.bytesPerLine()), st, sb)) {
                d.hdr->dirtyTop.store(uint32_t(st), std::memory_order_relaxed);
                d.hdr->dirtyBottom.store(uint32_t(sb), std::memory_order_relaxed);
                d.lastWrittenSlot.store(nextSlot, std::memory_order_release);
                d.needsSyncFromDirect.store(true, std::memory_order_release);
                g_pendingPublishSlot = nextSlot;
            }
            releaseShmBufferEarly(image.constBits());
            return new FastWaylandTexture(image.size(), fmt != QImage::Format_RGB32, true, false, curSurf);
        }
        auto &p = pool();
        if (QOpenGLContext::currentContext()) {
            p.initForCurrentContext();
            if (p.es3SwizzleOk || p.bgraOk) {
                // Upload immediately while the Wayland/GUI thread is blocked in Qt's scenegraph sync barrier
                // so a crashing client cannot munmap its wl_shm_pool before bind() reads image.constBits().
                auto *tex = new FastWaylandTexture(image, fmt != QImage::Format_RGB32, isOverlay, curSurf);
                if (tex->uploadNow()) return tex;
                delete tex;
            }
        }
    }
    return real_fn(self, image);
}

} // extern "C"
