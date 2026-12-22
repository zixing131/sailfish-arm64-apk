#include "frame-rows.h"
#include <cassert>
#include <random>
#include <vector>

int main() {
    std::mt19937 random(25);
    constexpr int width = 61, height = 127;
    std::vector<unsigned char> slots[2], source, packed;
    for (auto &slot : slots) slot.resize(width * height * 4);
    int writing = 0, format = -1;
    FrameRows rows;
    for (int i = 0; i < 4000; ++i) {
        int next = format < 0 || i % 23 == 0 ? int(random() % 3) : format;
        int stride = width * (next == 2 ? 2 : 4), pitch = (stride + 3) & ~3;
        auto &last = slots[writing ^ 1];
        packed.assign(last.begin(), last.begin() + height * stride);
        for (unsigned n = random() % 5; n; --n) packed[random() % packed.size()] ^= 1;
        source.resize(height * pitch);
        int first = height, end = 0;
        for (int y = 0; y < height; ++y) {
            auto row = packed.data() + y * stride;
            std::memcpy(source.data() + y * pitch, row, stride);
            if (format != next || std::memcmp(row, last.data() + y * stride, stride)) {
                first = std::min(first, y);
                end = y + 1;
            }
        }
        bool changed = rows.copy(slots[writing].data(), last.data(), source.data(), stride, pitch, height, format == next);
        assert(changed == (end > 0));
        if (!changed) continue;
        assert(std::equal(packed.begin(), packed.end(), slots[writing].begin()));
        assert(rows.top == first && rows.bottom == height - end);
        assert(rows.message(writing, next) == (writing | next << 1 | first << 3 | (height - end) << 16));
        // Deliberately replace pending frames and sometimes revert to the last published contents.
        if (random() % 2) {
            writing ^= 1;
            format = next;
        }
    }
}
