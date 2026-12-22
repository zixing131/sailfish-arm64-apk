#pragma once
#include <algorithm>
#include <cstring>

// Both slots remain complete images. The old slot differs from the last publication only
// in the previous dirty span, even if we replace a pending frame before publishing it.
struct FrameRows {
    int top = 0, bottom = 0;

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
            std::memcpy(dest + beginCopy * stride, src + beginCopy * stride, (endCopy - beginCopy) * stride);
        } else {
            for (int y = beginCopy; y < endCopy; ++y)
                std::memcpy(dest + y * stride, src + y * pitch, stride);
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
