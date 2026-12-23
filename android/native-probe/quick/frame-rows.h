#pragma once
#include <algorithm>
#include <atomic>
#include <cstring>
#include <pthread.h>

// Both slots remain complete images. The old slot differs from the last publication only
// in the previous dirty span, even if we replace a pending frame before publishing it.
struct FrameRows {
    int top = 0, bottom = 0;

    // Lock-free atomic work-stealing 4-thread pool (256 KB stripes) so big cores never wait
    // on slow Cortex-A510 efficiency cores on asymmetric big.LITTLE SoCs (Snapdragon 8 Gen 2).
    struct ParallelCopy {
        static constexpr int kWorkers = 3;
        static constexpr size_t kStripe = 256u * 1024u;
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
        std::atomic<size_t> cursor{0};

        void runStripes(unsigned char *d, const unsigned char *s, size_t total) {
            for (;;) {
                const size_t begin = cursor.fetch_add(kStripe, std::memory_order_relaxed);
                if (begin >= total) break;
                const size_t len = (total - begin < kStripe) ? (total - begin) : kStripe;
                std::memcpy(d + begin, s + begin, len);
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
                pthread_mutex_unlock(&self->mu);
                self->runStripes(d, s, total);
                pthread_mutex_lock(&self->mu);
                if (--self->remaining == 0) pthread_cond_signal(&self->done);
            }
            pthread_mutex_unlock(&self->mu);
            return nullptr;
        }

        void copy(unsigned char *d, const unsigned char *s, size_t n) {
            if (n < (1u << 20)) {
                std::memcpy(d, s, n);
                return;
            }
            if (!initialized) {
                initialized = true;
                for (int i = 0; i < kWorkers; ++i) {
                    if (pthread_create(&threads[i], nullptr, worker, this) == 0)
                        ++startedCount;
                    else
                        break;
                }
            }
            if (startedCount == 0) {
                std::memcpy(d, s, n);
                return;
            }
            pthread_mutex_lock(&mu);
            dst = d;
            src = s;
            totalLen = n;
            cursor.store(0, std::memory_order_relaxed);
            remaining = startedCount;
            ++generation;
            pthread_cond_broadcast(&go);
            pthread_mutex_unlock(&mu);
            runStripes(d, s, n);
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
              int stride, int pitch, int height, bool sameFormat) {
        int first = 0, end = height;
        if (sameFormat) {
            auto equal = [&](int y) { return std::memcmp(published + y * stride, src + y * pitch, stride) == 0; };
            while (first < end && equal(first)) ++first;
            if (first == end) return false;
            while (end > first + 1 && equal(end - 1)) --end;
        }
        const int beginCopy = std::min(first, top);
        const int endCopy = std::max(end, height - bottom);
        if (pitch == stride) {
            copier.copy(dest + size_t(beginCopy) * stride, src + size_t(beginCopy) * stride,
                        size_t(endCopy - beginCopy) * stride);
        } else {
            for (int y = beginCopy; y < endCopy; ++y)
                std::memcpy(dest + size_t(y) * stride, src + size_t(y) * pitch, stride);
        }
        top = first;
        bottom = height - end;
        return true;
    }

    // Slot and format occupy bits 0..2. Each unchanged edge fits in 13 bits (height <= 8192).
    int message(int slot, int format) const {
        return slot | (format << 1) | (top << 3) | (bottom << 16);
    }
};
