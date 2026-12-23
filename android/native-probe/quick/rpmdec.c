/* Streaming gzip/zstd/xz decompressor for Sailfish RPM and repodata payloads, bounded to 4 GiB output. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const void *src;
    size_t size;
    size_t pos;
} ZSTD_inBuffer;

typedef struct {
    void *dst;
    size_t size;
    size_t pos;
} ZSTD_outBuffer;

extern void *ZSTD_createDStream(void);
extern size_t ZSTD_initDStream(void *zds);
extern size_t ZSTD_decompressStream(void *zds, ZSTD_outBuffer *output, ZSTD_inBuffer *input);
extern size_t ZSTD_freeDStream(void *zds);
extern unsigned ZSTD_isError(size_t code);

typedef struct {
    const uint8_t *next_in;
    size_t avail_in;
    uint64_t total_in;
    uint8_t *next_out;
    size_t avail_out;
    uint64_t total_out;
    const void *allocator;
    void *internal;
    void *reserved_ptr1, *reserved_ptr2, *reserved_ptr3, *reserved_ptr4;
    uint64_t seek_pos;
    uint64_t reserved_int2;
    size_t reserved_int3, reserved_int4;
    int reserved_enum1, reserved_enum2;
} lzma_stream;

extern int lzma_auto_decoder(lzma_stream *strm, uint64_t memlimit, uint32_t flags);
extern int lzma_code(lzma_stream *strm, int action);
extern void lzma_end(lzma_stream *strm);

extern void *gzdopen(int fd, const char *mode);
extern int gzread(void *file, void *buf, unsigned len);
extern int gzclose(void *file);

static const uint64_t MAX_OUTPUT = 4096ULL * 1024 * 1024;
enum { BUF_SIZE = 65536 };

static int write_all(const uint8_t *buf, size_t n, uint64_t *written) {
    if (*written + n > MAX_OUTPUT) {
        fprintf(stderr, "rpmdec: output exceeded %llu bytes\n", (unsigned long long)MAX_OUTPUT);
        return 0;
    }
    *written += n;
    return n == 0 || fwrite(buf, 1, n, stdout) == n;
}

static int run_gzip(void) {
    void *gz = gzdopen(STDIN_FILENO, "rb");
    if (!gz) return 11;
    uint8_t outbuf[BUF_SIZE];
    uint64_t written = 0;
    for (;;) {
        int n = gzread(gz, outbuf, sizeof(outbuf));
        if (n < 0) { gzclose(gz); return 12; }
        if (n == 0) break;
        if (!write_all(outbuf, (size_t)n, &written)) { gzclose(gz); return 13; }
    }
    return (gzclose(gz) == 0 && fflush(stdout) == 0) ? 0 : 14;
}

static int run_zstd(void) {
    void *ds = ZSTD_createDStream();
    if (!ds || ZSTD_isError(ZSTD_initDStream(ds))) {
        if (ds) ZSTD_freeDStream(ds);
        return 2;
    }
    uint8_t inbuf[BUF_SIZE], outbuf[BUF_SIZE];
    uint64_t written = 0;
    size_t last = 1;
    for (;;) {
        size_t n = fread(inbuf, 1, sizeof(inbuf), stdin);
        if (n == 0) {
            if (ferror(stdin)) { ZSTD_freeDStream(ds); return 3; }
            break;
        }
        ZSTD_inBuffer in = { inbuf, n, 0 };
        while (in.pos < in.size) {
            ZSTD_outBuffer out = { outbuf, sizeof(outbuf), 0 };
            last = ZSTD_decompressStream(ds, &out, &in);
            if (ZSTD_isError(last)) {
                fprintf(stderr, "rpmdec: zstd stream error code=%zu written=%llu\n", last, (unsigned long long)written);
                ZSTD_freeDStream(ds);
                return 4;
            }
            if (!write_all(outbuf, out.pos, &written)) {
                ZSTD_freeDStream(ds);
                return 4;
            }
        }
    }
    ZSTD_freeDStream(ds);
    return (last == 0 && fflush(stdout) == 0) ? 0 : 5;
}

static int run_xz(void) {
    lzma_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (lzma_auto_decoder(&strm, 256ULL * 1024 * 1024, 0x08 /* LZMA_CONCATENATED */) != 0) return 6;
    uint8_t inbuf[BUF_SIZE], outbuf[BUF_SIZE];
    uint64_t written = 0;
    int action = 0; /* LZMA_RUN */
    for (;;) {
        if (strm.avail_in == 0 && action == 0) {
            size_t n = fread(inbuf, 1, sizeof(inbuf), stdin);
            if (ferror(stdin)) { lzma_end(&strm); return 7; }
            strm.next_in = inbuf;
            strm.avail_in = n;
            if (n == 0) action = 3; /* LZMA_FINISH */
        }
        strm.next_out = outbuf;
        strm.avail_out = sizeof(outbuf);
        int ret = lzma_code(&strm, action);
        size_t produced = sizeof(outbuf) - strm.avail_out;
        if (!write_all(outbuf, produced, &written)) { lzma_end(&strm); return 8; }
        if (ret == 1 /* LZMA_STREAM_END */) {
            lzma_end(&strm);
            return fflush(stdout) == 0 ? 0 : 9;
        }
        if (ret != 0 /* LZMA_OK */) { lzma_end(&strm); return 10; }
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4) return 1;
    if (argc >= 3) {
        int fd = open(argv[2], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "rpmdec: cannot open %s\n", argv[2]);
            return 15;
        }
        if (argc == 4) {
            unsigned long long off = strtoull(argv[3], NULL, 10);
            if (lseek(fd, (off_t)off, SEEK_SET) < 0) {
                fprintf(stderr, "rpmdec: seek failed %llu\n", off);
                close(fd);
                return 16;
            }
        }
        if (dup2(fd, STDIN_FILENO) < 0) { close(fd); return 17; }
        if (fd != STDIN_FILENO) close(fd);
    }
    if (strcmp(argv[1], "gzip") == 0) return run_gzip();
    if (strcmp(argv[1], "zstd") == 0) return run_zstd();
    if (strcmp(argv[1], "xz") == 0 || strcmp(argv[1], "lzma") == 0) return run_xz();
    return 1;
}
