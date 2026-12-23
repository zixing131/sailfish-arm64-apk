#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

// Shared-memory layout between Lipstick (producer) and Android QuickSurface (hardware Adreno 2-layer composer).
// Layout in <work>/direct:
//   [0 .. frameBytes)                     : App slot 0 (BGRA premultiplied, top-down)
//   [frameBytes .. 2*frameBytes)          : App slot 1 (BGRA premultiplied, top-down)
//   [2*frameBytes .. 3*frameBytes)        : App slot 2 (BGRA premultiplied, top-down)
//   [3*frameBytes .. 4*frameBytes)        : Static Background (RGBA opaque, top-down)
//   [4*frameBytes .. 4*frameBytes + 4096) : DirectHeader (little-endian uint32 fields)
//   [4*frameBytes + 4096 .. +524288)      : FPS digit atlas (RGBA8888, up to 512 KB)
struct DirectHeader {
    std::atomic<uint32_t> active;      // offset 0:  0 = normal Lipstick frames[], 1 = direct 2-layer composite
    std::atomic<uint32_t> appSeq;      // offset 4:  incremented on each published direct app frame or FPS update
    std::atomic<uint32_t> appSlot;     // offset 8:  0, 1, or 2
    std::atomic<uint32_t> bgSeq;       // offset 12: incremented when static background is captured
    std::atomic<uint32_t> width;       // offset 16: framebuffer width
    std::atomic<uint32_t> height;      // offset 20: framebuffer height
    std::atomic<uint32_t> fpsMode;     // offset 24: 0=off, 1=simple, 2=detailed
    std::atomic<uint32_t> fpsValue;    // offset 28: 1..999
    std::atomic<uint32_t> fpsLastDtUs; // offset 32: last frame delta in us (0 = idle green)
    std::atomic<uint32_t> fpsCornerX;  // offset 36: top-right rounded-corner inset px
    std::atomic<uint32_t> fpsAtlasSeq; // offset 40: incremented when RGBA digit atlas updated
    std::atomic<uint32_t> fpsAtlasW;   // offset 44: digit atlas width (cellW * 10)
    std::atomic<uint32_t> fpsAtlasH;   // offset 48: digit atlas height (cellH)
    std::atomic<uint32_t> fpsCellW;    // offset 52: single digit cell width
    std::atomic<uint32_t> fpsHistPos;  // offset 56: ring index 0..119
    uint32_t fpsHistTenthsMs[120];     // offset 60..539: frame time history in 0.1 ms units
};

static constexpr size_t kDirectHeaderSize = 4096;
static constexpr size_t kDirectAtlasMaxBytes = 512u * 1024u;

inline size_t directTotalBytes(int w, int h) {
    return size_t(w) * size_t(h) * 4u * 4u + kDirectHeaderSize + kDirectAtlasMaxBytes;
}
