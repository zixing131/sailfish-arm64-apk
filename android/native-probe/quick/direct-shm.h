#pragma once
#ifdef __cplusplus
#include <atomic>
#include <cstddef>
#include <cstdint>
#else
#include <stddef.h>
#include <stdint.h>
#endif

// Wire header sent over <work>/ahb-display alongside 5 SCM_RIGHTS dma-buf fds:
//   fd[0..2] = Direct Scanout app slots 0..2 (R8G8B8A8_UNORM linear, stride = directStridePx * 4)
//   fd[3..4] = Desktop (Lipstick -> quick) slots 0..1 (R8G8B8A8_UNORM linear, stride = desktopStridePx * 4)
#define SFOS_AHB_MAGIC 0x53464148u
#define SFOS_AHB_DIRECT_SLOTS 3
#define SFOS_AHB_DESKTOP_SLOTS 2
#define SFOS_AHB_TOTAL_SLOTS 5

struct AhbWireInfo {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t directStridePx;
    uint32_t directBytes;
    uint32_t desktopStridePx;
    uint32_t desktopBytes;
    uint32_t flags; // bit 0: direct valid, bit 1: desktop valid
};

// Linux kernel UAPI DMA-BUF cache coherence ioctl (identical across Android 9-16 ARM64).
struct sfos_dma_buf_sync {
    uint64_t flags;
};
#define SFOS_DMA_BUF_SYNC_READ  (1ULL << 0)
#define SFOS_DMA_BUF_SYNC_WRITE (2ULL << 0)
#define SFOS_DMA_BUF_SYNC_START (0ULL << 2)
#define SFOS_DMA_BUF_SYNC_END   (1ULL << 2)
#define SFOS_DMA_BUF_IOCTL_SYNC 0x40086200UL

#ifdef __cplusplus
// Shared-memory layout between Lipstick (producer) and Android QuickSurface (hardware Adreno 2-layer composer).
// Layout in <work>/direct:
//   [0 .. frameBytes)                     : App slot 0 (BGRA premultiplied, top-down; fallback if no AHB)
//   [frameBytes .. 2*frameBytes)          : App slot 1
//   [2*frameBytes .. 3*frameBytes)        : App slot 2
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
    std::atomic<uint32_t> appAhbMode;  // offset 540: 0 = direct file slots, 1 = zero-copy AHardwareBuffer slots
    std::atomic<uint32_t> dirtyTop;    // offset 544: unchanged rows from top (for fallback PBO partial upload)
    std::atomic<uint32_t> dirtyBottom; // offset 548: unchanged rows from bottom (for fallback PBO partial upload)
    std::atomic<uint32_t> layerOrder;  // offset 552: 0 = bg(RGBA) under app(BGRA); 1 = app(BGRA opaque) under bg(BGRA overlay)
    std::atomic<uint32_t> bgDirtyTop;  // offset 556: unchanged rows from top of bg/overlay layer
    std::atomic<uint32_t> bgDirtyBottom; // offset 560: unchanged rows from bottom of bg/overlay layer
};

static constexpr size_t kDirectHeaderSize = 4096;
static constexpr size_t kDirectAtlasMaxBytes = 512u * 1024u;

inline size_t directTotalBytes(int w, int h) {
    return size_t(w) * size_t(h) * 4u * 4u + kDirectHeaderSize + kDirectAtlasMaxBytes;
}
#endif
