/******************************************************************************/
/**
 * @file        test_embedDB_hardening.cpp
 * @brief       TDD regression tests for EmbedDB Block 1 (P0) hardening fixes:
 *              E-01 (uint16_t record/header sizes & init validation),
 *              E-02 (atomic state on I/O errors),
 *              E-03 (readPage cache invalidation on write/erase/wrap-around),
 *              E-04 (64-bit spline arithmetic, iterative search, div-by-zero),
 *              E-05 (binarySearch underflow, >127 recs/page, signed keys, getMaxError),
 *              E-06 (O(log N) RLC recovery & count_t numRecords).
 */
/******************************************************************************/

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef DIST
#include "embedDB.h"
#else
#include "embedDB/embedDB.h"
#endif
#include "unity.h"

/* ===== Deterministic In-Memory Fault-Injecting Storage Interface ===== */

typedef struct {
    uint8_t *storage;
    uint32_t maxPages;
    uint32_t pageSize;
    uint32_t readCount;
    uint32_t writeCount;
    uint32_t eraseCount;
    int32_t failWriteOnCall; /* 1-based call index to fail, 0 = never */
    int32_t failEraseOnCall; /* 1-based call index to fail, 0 = never */
    bool isOpen;
} MemFileCtx;

static int8_t mem_open(void *file, uint8_t mode) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    if (ctx == NULL) {
        return 0;
    }
    if (mode == EMBEDDB_FILE_MODE_W_PLUS_B) {
        memset(ctx->storage, 0xFF, (size_t)ctx->maxPages * ctx->pageSize);
    }
    ctx->isOpen = true;
    return 1;
}

static int8_t mem_close(void *file) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    if (ctx == NULL) {
        return 0;
    }
    ctx->isOpen = false;
    return 1;
}

static int8_t mem_read(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    if (ctx == NULL || !ctx->isOpen || pageNum >= ctx->maxPages || pageSize != ctx->pageSize) {
        return 0;
    }
    ctx->readCount++;
    memcpy(buffer, ctx->storage + (size_t)pageNum * pageSize, pageSize);
    return 1;
}

static int8_t mem_write(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    if (ctx == NULL || !ctx->isOpen || pageNum >= ctx->maxPages || pageSize != ctx->pageSize) {
        return 0;
    }
    ctx->writeCount++;
    if (ctx->failWriteOnCall > 0 && (int32_t)ctx->writeCount == ctx->failWriteOnCall) {
        return 0;
    }
    memcpy(ctx->storage + (size_t)pageNum * pageSize, buffer, pageSize);
    return 1;
}

static int8_t mem_erase(id_t startPage, id_t endPage, uint32_t pageSize, void *file) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    if (ctx == NULL || !ctx->isOpen || endPage > ctx->maxPages || startPage > endPage || pageSize != ctx->pageSize) {
        return 0;
    }
    ctx->eraseCount++;
    if (ctx->failEraseOnCall > 0 && (int32_t)ctx->eraseCount == ctx->failEraseOnCall) {
        return 0;
    }
    memset(ctx->storage + (size_t)startPage * pageSize, 0xFF, (size_t)(endPage - startPage) * pageSize);
    return 1;
}

static int8_t mem_flush(void *file) {
    MemFileCtx *ctx = (MemFileCtx *)file;
    return (ctx != NULL && ctx->isOpen) ? 1 : 0;
}

static embedDBFileInterface makeMemFileInterface(void) {
    embedDBFileInterface iface;
    memset(&iface, 0, sizeof(iface));
    iface.open = mem_open;
    iface.close = mem_close;
    iface.read = mem_read;
    iface.write = mem_write;
    iface.erase = mem_erase;
    iface.flush = mem_flush;
    return iface;
}

static void memFileInit(MemFileCtx *ctx, uint32_t maxPages, uint32_t pageSize) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->maxPages = maxPages;
    ctx->pageSize = pageSize;
    ctx->storage = (uint8_t *)malloc((size_t)maxPages * pageSize);
    TEST_ASSERT_NOT_NULL(ctx->storage);
    memset(ctx->storage, 0xFF, (size_t)maxPages * pageSize);
}

static void memFileFree(MemFileCtx *ctx) {
    free(ctx->storage);
    ctx->storage = NULL;
}

typedef struct {
    uint8_t pool[4096];
    size_t used;
} HardeningBump;

static HardeningBump s_hBump;

static void *h_alloc(void *ctx, size_t size) {
    HardeningBump *a = (HardeningBump *)ctx;
    size_t aligned = (size + 7U) & ~7U;
    if (a->used + aligned > sizeof(a->pool)) {
        return NULL;
    }
    void *ptr = &a->pool[a->used];
    a->used += aligned;
    return ptr;
}

static void h_free(void *ctx, void *ptr) {
    (void)ctx;
    (void)ptr;
}

static embedDBAllocator s_hAlloc = {h_alloc, h_free, &s_hBump};

static const embedDBAllocator *resetTestAlloc(void) {
    memset(&s_hBump, 0, sizeof(s_hBump));
    return &s_hAlloc;
}

void setUp(void) {}
void tearDown(void) {}

/* ===== E-01: Large records (>127 B) and strict embedDBInit validation ===== */

void test_e01_large_records_over_127_bytes_put_get_and_recover(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 16, 512);
    embedDBFileInterface iface = makeMemFileInterface();

    uint8_t buf[2 * 512];
    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 16;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.bufferSizeInBytes = sizeof(buf);
    state.buffer = buf;
    state.numSplinePoints = 8;
    state.keySize = 8;
    state.dataSize = 152; /* recordSize = 160 > 127 (would overflow int8_t!) */
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt64;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    TEST_ASSERT_EQUAL_UINT16(160, state.recordSize);
    TEST_ASSERT_EQUAL_UINT16(3, state.maxRecordsPerPage); /* (512 - 6) / 160 = 3 */

    uint8_t payload[152];
    for (uint64_t i = 0; i < 20; i++) {
        uint64_t key = 1700000000ULL * 65536ULL + i;
        memset(payload, (int)(i + 1), sizeof(payload));
        payload[0] = (uint8_t)(i & 0xFFU);
        payload[151] = (uint8_t)((i ^ 0xA5U) & 0xFFU);
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &key, payload));
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));
    embedDBClose(&state);

    /* Reopen and recover */
    embedDBState state2;
    memset(&state2, 0, sizeof(state2));
    state2.dataFile = &fileCtx;
    state2.fileInterface = &iface;
    state2.numDataPages = 16;
    state2.eraseSizeInPages = 4;
    state2.pageSize = 512;
    state2.bufferSizeInBlocks = 2;
    state2.bufferSizeInBytes = sizeof(buf);
    state2.buffer = buf;
    state2.numSplinePoints = 8;
    state2.keySize = 8;
    state2.dataSize = 152;
    state2.parameters = 0;
    state2.compareKey = embedDBCompareUInt64;
    state2.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state2, 1));
    uint8_t out[152];
    for (uint64_t i = 0; i < 20; i++) {
        uint64_t key = 1700000000ULL * 65536ULL + i;
        memset(out, 0, sizeof(out));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &key, out));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(i & 0xFFU), out[0]);
        TEST_ASSERT_EQUAL_UINT8((uint8_t)((i ^ 0xA5U) & 0xFFU), out[151]);
    }
    embedDBClose(&state2);
    memFileFree(&fileCtx);
}

void test_e01_init_rejects_invalid_sizes(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 16, 512);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 512];

    /* Record larger than page payload (pageSize - headerSize) */
    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 16;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 8;
    state.keySize = 8;
    state.dataSize = 505; /* 8 + 505 + 6 > 512 => maxRecordsPerPage == 0 */
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt64;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Zero keySize */
    state.keySize = 0;
    state.dataSize = 16;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&state, 1));

    /* NULL compareKey */
    state.keySize = 4;
    state.compareKey = NULL;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Zero eraseSizeInPages */
    state.compareKey = embedDBCompareUInt32;
    state.eraseSizeInPages = 0;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&state, 1));

    memFileFree(&fileCtx);
}

/* ===== E-02: Atomic state preservation when write/erase I/O fails ===== */

void test_e02_put_io_failure_preserves_state_and_allows_retry(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 16, 512);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 512];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 16;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 8;
    state.keySize = 4;
    state.dataSize = 120; /* recordSize = 124, maxRecordsPerPage = 4 */
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt32;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    TEST_ASSERT_EQUAL_UINT16(4, state.maxRecordsPerPage);

    uint8_t data[120];
    /* Fill page 0 in RAM (4 records) */
    for (uint32_t k = 1; k <= 4; k++) {
        memset(data, (int)k, sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, data));
    }
    TEST_ASSERT_EQUAL_UINT32(0, state.nextDataPageId);

    /* Inject write failure on the very first page write (when 5th record triggers flush) */
    fileCtx.failWriteOnCall = 1;
    uint32_t k5 = 5;
    memset(data, 5, sizeof(data));
    int8_t res = embedDBPut(&state, &k5, data);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, res);

    /* State MUST NOT have advanced nextDataPageId or lost the 4 buffered records! */
    TEST_ASSERT_EQUAL_UINT32(0, state.nextDataPageId);
    TEST_ASSERT_EQUAL_UINT32(16, state.numAvailDataPages);
    TEST_ASSERT_EQUAL_UINT16(4, EMBEDDB_GET_COUNT(state.buffer));

    /* Clear fault and retry inserting record 5 */
    fileCtx.failWriteOnCall = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k5, data));
    TEST_ASSERT_EQUAL_UINT32(1, state.nextDataPageId);

    /* All 5 records must be retrievable */
    uint8_t out[120];
    for (uint32_t k = 1; k <= 5; k++) {
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k, out));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)k, out[0]);
    }

    embedDBClose(&state);
    memFileFree(&fileCtx);
}

/* ===== E-03: readPage cache invalidation after wrap-around overwrite ===== */

void test_e03_read_cache_invalidated_on_physical_page_overwrite(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 8, 512);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 512];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 8;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 8;
    state.keySize = 4;
    state.dataSize = 120; /* 4 recs/page */
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt32;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    uint8_t data[120];
    uint8_t out[120];

    /* Write 8 full pages (keys 1..32 -> logical pages 0..7, physical pages 0..7) */
    for (uint32_t k = 1; k <= 32; k++) {
        memset(data, (int)k, sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, data));
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));
    TEST_ASSERT_EQUAL_UINT32(8, state.nextDataPageId);

    /* Insert keys 33..36 into write buffer (not flushed yet) */
    for (uint32_t k = 33; k <= 36; k++) {
        memset(data, (int)(k + 100), sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, data));
    }

    /* Read key 1 right before flush so physical page 0 is CACHED (bufferedPageId == 0) */
    uint32_t k1 = 1;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k1, out));
    TEST_ASSERT_EQUAL_UINT8(1, out[0]);
    TEST_ASSERT_EQUAL_UINT32(0, state.bufferedPageId);

    /* Flush wraps around and OVERWRITES physical page 0! */
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));
    TEST_ASSERT_EQUAL_UINT32(9, state.nextDataPageId);

    /* Direct readPage(0) and embedDBGet(33) MUST NOT return stale cached page 0! */
    uint32_t k33 = 33;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k33, out));
    TEST_ASSERT_EQUAL_UINT8(133, out[0]);

    /* And key 1 was overwritten -> MUST NOT be found */
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state, &k1, out));

    embedDBClose(&state);
    memFileFree(&fileCtx);
}

/* ===== E-04: Spline 64-bit large timestamp keys without signed/unsigned overflow ===== */

void test_e04_spline_64bit_large_keys_no_overflow(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 64, 512);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 512];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 64;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 16;
    state.keySize = 8;
    state.dataSize = 8;
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt64;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 2));

    /* Composite 64-bit keys: (epoch_s << 16) | seq, with non-uniform time jumps */
    uint64_t baseEpoch = 1765000000ULL;
    uint64_t keys[600];
    for (uint32_t i = 0; i < 600; i++) {
        uint64_t step = (i < 200) ? 1ULL : ((i < 400) ? 300ULL : 10ULL);
        baseEpoch += step;
        keys[i] = (baseEpoch << 16) | (i & 0xFFFFU);
        uint64_t val = i * 7ULL + 13ULL;
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &keys[i], &val));
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));

    for (uint32_t i = 0; i < 600; i++) {
        uint64_t out = 0;
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &keys[i], &out));
        TEST_ASSERT_EQUAL_UINT64(i * 7ULL + 13ULL, out);
    }

    /* Direct spline test with huge 64-bit deltas (> 2^46) and negative lowerYDiff */
    spline spl;
    TEST_ASSERT_EQUAL_INT8(0, splineInitWithAllocator(&spl, 16, 4, 8, &s_hAlloc));
    for (uint32_t p = 0; p < 50; p++) {
        /* Huge 64-bit linear sequence: slope must stay compressed to 2 points without overflow! */
        uint64_t k = (1ULL << 54) + (uint64_t)p * (1ULL << 46);
        splineAdd(&spl, &k, p);
    }
    TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)spl.count);

    uint64_t probe = (1ULL << 54) + 25ULL * (1ULL << 46);
    id_t loc = 0, low = 0, high = 0;
    splineFind(&spl, &probe, embedDBCompareUInt64, &loc, &low, &high);
    TEST_ASSERT_UINT32_WITHIN(4, 25, loc);
    splineClose(&spl);

    embedDBClose(&state);
    memFileFree(&fileCtx);
}

/* ===== E-05: binarySearch underflow at page 0, >127 recs/page, signed int32 keys ===== */

void test_e05_binary_search_page0_underflow_and_signed_keys(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 16, 512);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 512];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 16;
    state.eraseSizeInPages = 4;
    state.pageSize = 512;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 0;
    state.keySize = 4;
    state.dataSize = 4;
    state.parameters = EMBEDDB_RESET_DATA | EMBEDDB_USE_BINARY_SEARCH;
    state.compareKey = embedDBCompareInt32;

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Insert negative-to-positive signed int32 keys across 3 pages + buffer */
    for (int32_t k = -100; k < 120; k++) {
        int32_t v = k * 3;
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, &v));
    }

    /* Query key smaller than page 0 minimum (must NOT underflow uint32_t last = pageId - 1!) */
    int32_t missingLow = -500;
    int32_t out = 0;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state, &missingLow, &out));

    /* Query key larger than buffer maximum */
    int32_t missingHigh = 999;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state, &missingHigh, &out));

    /* Query negative keys on disk and positive keys in write buffer */
    for (int32_t k = -100; k < 120; k++) {
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k, &out));
        TEST_ASSERT_EQUAL_INT32(k * 3, out);
    }

    embedDBClose(&state);
    memFileFree(&fileCtx);
}

void test_e05_more_than_127_records_per_page_in_write_buffer(void) {
    MemFileCtx fileCtx;
    memFileInit(&fileCtx, 16, 2048);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 2048];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = 16;
    state.eraseSizeInPages = 4;
    state.pageSize = 2048;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 8;
    state.keySize = 4;
    state.dataSize = 2; /* recordSize = 6 => (2048 - 6)/6 = 340 records/page (> 255!) */
    state.parameters = EMBEDDB_RESET_DATA;
    state.compareKey = embedDBCompareUInt32;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    TEST_ASSERT_EQUAL_UINT16(340, state.maxRecordsPerPage);

    /* Put 270 records (index 255 collides with (int8_t)-1 == NO_RECORD_FOUND if truncated!) */
    for (uint32_t k = 1; k <= 270; k++) {
        uint16_t v = (uint16_t)(k + 1000);
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, &v));
    }

    for (uint32_t k = 1; k <= 270; k++) {
        uint16_t out = 0;
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k, &out));
        TEST_ASSERT_EQUAL_UINT16((uint16_t)(k + 1000), out);
    }

    embedDBClose(&state);
    memFileFree(&fileCtx);
}

/* ===== E-06: O(log N) RLC recovery & >127 records/page RLC recovery ===== */

void test_e06_rlc_recovery_is_logarithmic_and_handles_over_127_recs_per_page(void) {
    MemFileCtx fileCtx;
    const uint32_t numPages = 256;
    memFileInit(&fileCtx, numPages, 1024);
    embedDBFileInterface iface = makeMemFileInterface();
    uint8_t buf[2 * 1024];

    embedDBState state;
    memset(&state, 0, sizeof(state));
    state.dataFile = &fileCtx;
    state.fileInterface = &iface;
    state.numDataPages = numPages;
    state.eraseSizeInPages = 4;
    state.pageSize = 1024;
    state.bufferSizeInBlocks = 2;
    state.buffer = buf;
    state.numSplinePoints = 16;
    state.keySize = 4;
    state.dataSize = 2; /* 169 recs/page (> 127!) */
    state.parameters = EMBEDDB_RESET_DATA | EMBEDDB_RECORD_LEVEL_CONSISTENCY;
    state.compareKey = embedDBCompareUInt32;
    state.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Write 150 full pages + 50 records in RLC temporary page */
    const uint32_t totalRecs = 150U * state.maxRecordsPerPage + 50U;
    for (uint32_t k = 1; k <= totalRecs; k++) {
        uint16_t v = (uint16_t)(k & 0xFFFFU);
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, &v));
    }
    embedDBClose(&state);

    /* Reopen with RLC recovery and verify O(log N) reads (far fewer than 150!) */
    fileCtx.readCount = 0;
    embedDBState state2;
    memset(&state2, 0, sizeof(state2));
    state2.dataFile = &fileCtx;
    state2.fileInterface = &iface;
    state2.numDataPages = numPages;
    state2.eraseSizeInPages = 4;
    state2.pageSize = 1024;
    state2.bufferSizeInBlocks = 2;
    state2.buffer = buf;
    state2.numSplinePoints = 16;
    state2.keySize = 4;
    state2.dataSize = 2;
    state2.parameters = EMBEDDB_RECORD_LEVEL_CONSISTENCY;
    state2.compareKey = embedDBCompareUInt32;
    state2.allocator = resetTestAlloc();

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state2, 1));
    TEST_ASSERT_EQUAL_UINT32(150, state2.nextDataPageId);
    TEST_ASSERT_EQUAL_UINT32(0, state2.minDataPageId);
    TEST_ASSERT_EQUAL_UINT16(50, EMBEDDB_GET_COUNT(state2.buffer));
    /* Binary search (~9 reads) + RLC blocks (8 reads) + spline (<=17 reads) << 150! */
    TEST_ASSERT_LESS_THAN_UINT32(55, fileCtx.readCount);

    /* Verify first, middle, and last (RLC-recovered) records */
    uint32_t probeKeys[3] = {1, totalRecs / 2, totalRecs};
    for (int i = 0; i < 3; i++) {
        uint16_t out = 0;
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &probeKeys[i], &out));
        TEST_ASSERT_EQUAL_UINT16((uint16_t)(probeKeys[i] & 0xFFFFU), out);
    }

    embedDBClose(&state2);
    memFileFree(&fileCtx);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_e01_large_records_over_127_bytes_put_get_and_recover);
    RUN_TEST(test_e01_init_rejects_invalid_sizes);
    RUN_TEST(test_e02_put_io_failure_preserves_state_and_allows_retry);
    RUN_TEST(test_e03_read_cache_invalidated_on_physical_page_overwrite);
    RUN_TEST(test_e04_spline_64bit_large_keys_no_overflow);
    RUN_TEST(test_e05_binary_search_page0_underflow_and_signed_keys);
    RUN_TEST(test_e05_more_than_127_records_per_page_in_write_buffer);
    RUN_TEST(test_e06_rlc_recovery_is_logarithmic_and_handles_over_127_recs_per_page);
    return UNITY_END();
}
