#pragma once
#include <algorithm>
#include <atomic>
#include <cstring>
#include <pthread.h>

// Both slots remain complete images. The old slot differs from the last publication only
// in the previous dirty span, even if we replace a pending frame before publishing it.
struct FrameRows {
    int top = 0, bottom = 0;

    // Lock-free atomic work-stealing 4-thread pool (256 KB or 64-row stripes) so big cores never wait
    // on slow Cortex-A510 efficiency cores on asymmetric big.LITTLE SoCs (Snapdragon 8 Gen 2).
    struct ParallelCopy {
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
            auto *self = static_cast<ParallelCopy *>(arg);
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

        void copy(unsigned char *d, const unsigned char *s, size_t n) {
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

        void copyRows(unsigned char *d, size_t dp, const unsigned char *s, size_t sp, size_t rb, int rows) {
            if (rows <= 0 || rb == 0) return;
            if (dp == rb && sp == rb) {
                copy(d, s, size_t(rows) * rb);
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

        ~ParallelCopy() {
            if (startedCount == 0) return;
            pthread_mutex_lock(&mu);
            stop = true;
            pthread_cond_broadcast(&go);
            pthread_mutex_unlock(&mu);
            for (int i = 0; i < startedCount; ++i) pthread_join(threads[i], nullptr);
        }
    } copier;

    bool copy(unsigned char *dest, const unsigned char *published, const unsigned char *src,
              int stride, int pitch, int height, bool sameFormat, int destPitch = 0,
              unsigned char *shadowOut = nullptr) {
        if (destPitch <= 0) destPitch = stride;
        int first = 0, end = height;
        if (sameFormat && published) {
            auto equal = [&](int y) { return std::memcmp(published + size_t(y) * stride, src + size_t(y) * pitch, stride) == 0; };
            while (first < end && equal(first)) ++first;
            if (first == end) return false;
            while (end > first + 1 && equal(end - 1)) --end;
        }
        const int beginCopy = sameFormat ? std::min(first, top) : 0;
        const int endCopy = sameFormat ? std::max(end, height - bottom) : height;
        copier.copyRows(dest + size_t(beginCopy) * destPitch, size_t(destPitch),
                        src + size_t(beginCopy) * pitch, size_t(pitch),
                        size_t(stride), endCopy - beginCopy);
        if (shadowOut) {
            copier.copyRows(shadowOut + size_t(beginCopy) * stride, size_t(stride),
                            src + size_t(beginCopy) * pitch, size_t(pitch),
                            size_t(stride), endCopy - beginCopy);
        }
        top = first;
        bottom = height - end;
        return true;
    }

    // Slot and format occupy bits 0..2. Each unchanged edge fits in 13 bits (height <= 8192). Bit 29 = AHB zero-copy.
    int message(int slot, int format, bool isAhb = false) const {
        return slot | (format << 1) | (top << 3) | (bottom << 16) | (isAhb ? (1 << 29) : 0);
    }
};
