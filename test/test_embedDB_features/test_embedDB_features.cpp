/******************************************************************************/
/**
 * @file        test_embedDB_features.cpp
 * @brief       TDD tests for EmbedDB Block 2 (P1) core capabilities:
 *              E-07 (Reverse iterator: embedDBInitReverseIterator / embedDBPrev),
 *              E-08 (Native key-based retention pruning: embedDBPruneBeforeKey),
 *              E-09 (Lifecycle & metadata: Reset, GetRecordCount, GetKeyRange,
 *                    GetLastKey, GetStats, splineReset),
 *              E-10 (Per-page CRC-32 integrity: EMBEDDB_USE_CRC + torn-write recovery).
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

/* ===== In-Memory Storage with Byte-Level Corruption Injection ===== */

typedef struct {
    uint8_t *storage;
    uint32_t maxPages;
    uint32_t pageSize;
    uint32_t writtenPagesHighWater;
    uint32_t readCount;
    uint32_t writeCount;
    uint32_t eraseCount;
    bool isOpen;
} MemStore;

static int8_t store_open(void *file, uint8_t mode) {
    MemStore *s = (MemStore *)file;
    if (s == NULL) {
        return 0;
    }
    if (mode == EMBEDDB_FILE_MODE_W_PLUS_B) {
        memset(s->storage, 0xFF, (size_t)s->maxPages * s->pageSize);
        s->writtenPagesHighWater = 0;
    }
    s->isOpen = true;
    return 1;
}

static int8_t store_close(void *file) {
    MemStore *s = (MemStore *)file;
    if (s == NULL) {
        return 0;
    }
    s->isOpen = false;
    return 1;
}

static int8_t store_read(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    MemStore *s = (MemStore *)file;
    if (s == NULL || !s->isOpen || pageNum >= s->maxPages || pageSize != s->pageSize) {
        return 0;
    }
    if (pageNum >= s->writtenPagesHighWater) {
        return 0; /* Simulate EOF past written file extent */
    }
    s->readCount++;
    memcpy(buffer, s->storage + (size_t)pageNum * pageSize, pageSize);
    return 1;
}

static int8_t store_write(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    MemStore *s = (MemStore *)file;
    if (s == NULL || !s->isOpen || pageNum >= s->maxPages || pageSize != s->pageSize) {
        return 0;
    }
    s->writeCount++;
    memcpy(s->storage + (size_t)pageNum * pageSize, buffer, pageSize);
    if (pageNum + 1U > s->writtenPagesHighWater) {
        s->writtenPagesHighWater = pageNum + 1U;
    }
    return 1;
}

static int8_t store_erase(id_t startPage, id_t endPage, uint32_t pageSize, void *file) {
    MemStore *s = (MemStore *)file;
    if (s == NULL || !s->isOpen || endPage > s->maxPages || startPage > endPage || pageSize != s->pageSize) {
        return 0;
    }
    s->eraseCount++;
    memset(s->storage + (size_t)startPage * pageSize, 0xFF, (size_t)(endPage - startPage) * pageSize);
    if (endPage > s->writtenPagesHighWater) {
        s->writtenPagesHighWater = endPage;
    }
    return 1;
}

static int8_t store_flush(void *file) {
    MemStore *s = (MemStore *)file;
    return (s != NULL && s->isOpen) ? 1 : 0;
}

static embedDBFileInterface makeStoreIface(void) {
    embedDBFileInterface iface;
    memset(&iface, 0, sizeof(iface));
    iface.open = store_open;
    iface.close = store_close;
    iface.read = store_read;
    iface.write = store_write;
    iface.erase = store_erase;
    iface.flush = store_flush;
    return iface;
}

static void memStoreInit(MemStore *s, uint32_t maxPages, uint32_t pageSize) {
    memset(s, 0, sizeof(*s));
    s->maxPages = maxPages;
    s->pageSize = pageSize;
    s->storage = (uint8_t *)malloc((size_t)maxPages * pageSize);
    TEST_ASSERT_NOT_NULL(s->storage);
    memset(s->storage, 0xFF, (size_t)maxPages * pageSize);
}

static void memStoreFree(MemStore *s) {
    free(s->storage);
    s->storage = NULL;
}

/* Simple static bump allocator to verify zero-realloc on embedDBReset */
typedef struct {
    uint8_t pool[4096];
    size_t used;
    uint32_t allocCalls;
    uint32_t freeCalls;
} BumpAlloc;

static void *bump_alloc(void *ctx, size_t size) {
    BumpAlloc *a = (BumpAlloc *)ctx;
    size_t aligned = (size + 7U) & ~7U;
    if (a->used + aligned > sizeof(a->pool)) {
        return NULL;
    }
    void *ptr = &a->pool[a->used];
    a->used += aligned;
    a->allocCalls++;
    return ptr;
}

static void bump_free(void *ctx, void *ptr) {
    BumpAlloc *a = (BumpAlloc *)ctx;
    (void)ptr;
    a->freeCalls++;
}

static BumpAlloc s_defaultBump;
static embedDBAllocator s_defaultAlloc = {bump_alloc, bump_free, &s_defaultBump};

static void initSimpleState(embedDBState *state, MemStore *store, embedDBFileInterface *iface,
                            void *buf, uint32_t bufBytes, uint32_t numPages, uint16_t pageSize,
                            uint16_t dataSize, int16_t params, const embedDBAllocator *alloc) {
    memset(state, 0, sizeof(*state));
    if (alloc == NULL) {
        memset(&s_defaultBump, 0, sizeof(s_defaultBump));
        alloc = &s_defaultAlloc;
    }
    state->dataFile = store;
    state->fileInterface = iface;
    state->numDataPages = numPages;
    state->eraseSizeInPages = 4;
    state->pageSize = pageSize;
    state->bufferSizeInBlocks = 2;
    state->bufferSizeInBytes = bufBytes;
    state->buffer = buf;
    state->numSplinePoints = 16;
    state->keySize = 4;
    state->dataSize = dataSize;
    state->parameters = params;
    state->compareKey = embedDBCompareUInt32;
    state->allocator = alloc;
}

void setUp(void) {}
void tearDown(void) {}

/* ===== E-09: Metadata, Stats, KeyRange, LastKey, Reset ===== */

void test_e09_metadata_counts_range_stats_and_reset_no_realloc(void) {
    MemStore store;
    memStoreInit(&store, 32, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    BumpAlloc bump;
    memset(&bump, 0, sizeof(bump));
    embedDBAllocator alloc = {bump_alloc, bump_free, &bump};

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 32, 512, 120, EMBEDDB_RESET_DATA, &alloc);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    uint32_t allocsAfterInit = bump.allocCalls;

    /* Initially empty */
    TEST_ASSERT_EQUAL_UINT64(0, embedDBGetRecordCount(&state));
    uint32_t minK = 0, maxK = 0, lastK = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_NOT_FOUND, embedDBGetLastKey(&state, &lastK));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_NOT_FOUND, embedDBGetKeyRange(&state, &minK, &maxK));

    /* Insert 10 records (2 full pages of 4 + 2 in write buffer) */
    uint8_t payload[120];
    for (uint32_t k = 100; k < 110; k++) {
        memset(payload, (int)k, sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }

    TEST_ASSERT_EQUAL_UINT64(10, embedDBGetRecordCount(&state));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetLastKey(&state, &lastK));
    TEST_ASSERT_EQUAL_UINT32(109, lastK);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetKeyRange(&state, &minK, &maxK));
    TEST_ASSERT_EQUAL_UINT32(100, minK);
    TEST_ASSERT_EQUAL_UINT32(109, maxK);

    embedDBStats stats;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetStats(&state, &stats));
    TEST_ASSERT_EQUAL_UINT64(10, stats.totalRecords);
    TEST_ASSERT_EQUAL_UINT32(2, stats.numDataPagesUsed);
    TEST_ASSERT_EQUAL_UINT32(32, stats.numDataPagesTotal);
    TEST_ASSERT_EQUAL_UINT32(2, stats.numWrites);

    /* Reset in-place: ZERO additional allocations or frees! */
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBReset(&state));
    TEST_ASSERT_EQUAL_UINT32(allocsAfterInit, bump.allocCalls);
    TEST_ASSERT_EQUAL_UINT32(0, bump.freeCalls);
    TEST_ASSERT_EQUAL_UINT64(0, embedDBGetRecordCount(&state));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_NOT_FOUND, embedDBGetLastKey(&state, &lastK));

    /* Can insert lower keys fresh after reset */
    uint32_t k1 = 1;
    memset(payload, 0x5A, sizeof(payload));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k1, payload));
    TEST_ASSERT_EQUAL_UINT64(1, embedDBGetRecordCount(&state));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetKeyRange(&state, &minK, &maxK));
    TEST_ASSERT_EQUAL_UINT32(1, minK);
    TEST_ASSERT_EQUAL_UINT32(1, maxK);

    embedDBClose(&state);
    memStoreFree(&store);
}

/* ===== E-07: Reverse Iterator (DESC) ===== */

void test_e07_reverse_iterator_full_range_and_unflushed_buffer(void) {
    MemStore store;
    memStoreInit(&store, 32, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 32, 512, 120, EMBEDDB_RESET_DATA, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Insert 18 records: 4 full pages on disk (0..15) + 2 in write buffer (16..17) */
    uint8_t payload[120];
    for (uint32_t i = 0; i < 18; i++) {
        uint32_t k = 1000U + i * 10U;
        memset(payload, (int)(i + 1), sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }

    /* Full reverse scan (unbounded) */
    embedDBIterator it;
    memset(&it, 0, sizeof(it));
    embedDBInitReverseIterator(&state, &it);

    uint32_t k = 0;
    uint8_t out[120];
    uint32_t count = 0;
    while (embedDBPrev(&state, &it, &k, out) == 1) {
        uint32_t expectedIdx = 17U - count;
        TEST_ASSERT_EQUAL_UINT32(1000U + expectedIdx * 10U, k);
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(expectedIdx + 1U), out[0]);
        count++;
    }
    embedDBCloseIterator(&it);
    TEST_ASSERT_EQUAL_UINT32(18, count);

    /* Bounded reverse scan: [1035, 1145] -> keys 1140, 1130, ..., 1040 (11 records) */
    uint32_t minK = 1035U;
    uint32_t maxK = 1145U;
    memset(&it, 0, sizeof(it));
    it.minKey = &minK;
    it.maxKey = &maxK;
    embedDBInitReverseIterator(&state, &it);

    count = 0;
    while (embedDBPrev(&state, &it, &k, out) == 1) {
        uint32_t expectedKey = 1140U - count * 10U;
        TEST_ASSERT_EQUAL_UINT32(expectedKey, k);
        count++;
    }
    embedDBCloseIterator(&it);
    TEST_ASSERT_EQUAL_UINT32(11, count);

    /* Reverse scan on range outside DB (all below min) -> 0 records */
    uint32_t lowMax = 500U;
    memset(&it, 0, sizeof(it));
    it.maxKey = &lowMax;
    embedDBInitReverseIterator(&state, &it);
    TEST_ASSERT_EQUAL_INT8(0, embedDBPrev(&state, &it, &k, out));
    embedDBCloseIterator(&it);

    embedDBClose(&state);
    memStoreFree(&store);
}

void test_e07_reverse_iterator_after_wrap_around_and_single_record(void) {
    MemStore store;
    memStoreInit(&store, 8, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 8, 512, 120, EMBEDDB_RESET_DATA, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    /* Single record in write buffer only */
    uint32_t k0 = 42U;
    uint8_t payload[120];
    memset(payload, 0x77, sizeof(payload));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k0, payload));

    embedDBIterator it;
    memset(&it, 0, sizeof(it));
    embedDBInitReverseIterator(&state, &it);
    uint32_t k = 0;
    uint8_t out[120];
    TEST_ASSERT_EQUAL_INT8(1, embedDBPrev(&state, &it, &k, out));
    TEST_ASSERT_EQUAL_UINT32(42U, k);
    TEST_ASSERT_EQUAL_INT8(0, embedDBPrev(&state, &it, &k, out));
    embedDBCloseIterator(&it);

    /* Wrap around 8 pages (4 recs/page = 32 recs capacity); insert 45 more recs (keys 43..87) */
    for (uint32_t key = 43U; key <= 87U; key++) {
        memset(payload, (int)(key & 0xFFU), sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &key, payload));
    }

    uint32_t minRange = 0, maxRange = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetKeyRange(&state, &minRange, &maxRange));
    TEST_ASSERT_EQUAL_UINT32(87U, maxRange);

    memset(&it, 0, sizeof(it));
    embedDBInitReverseIterator(&state, &it);
    uint32_t prevKey = UINT32_MAX;
    uint32_t seen = 0;
    while (embedDBPrev(&state, &it, &k, out) == 1) {
        TEST_ASSERT_TRUE(k < prevKey);
        prevKey = k;
        seen++;
    }
    embedDBCloseIterator(&it);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)embedDBGetRecordCount(&state), seen);
    TEST_ASSERT_EQUAL_UINT32(minRange, prevKey);

    embedDBClose(&state);
    memStoreFree(&store);
}

/* ===== E-08: Native Retention Pruning (embedDBPruneBeforeKey) + Recovery ===== */

void test_e08_prune_before_key_frees_blocks_and_recovers(void) {
    MemStore store;
    memStoreInit(&store, 32, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 32, 512, 120, EMBEDDB_RESET_DATA, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));

    /* 4 recs/page, eraseSize=4 => 16 recs/block. Insert 80 records = 5 full blocks (pages 0..19) */
    uint8_t payload[120];
    for (uint32_t k = 1; k <= 80; k++) {
        memset(payload, (int)k, sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));
    TEST_ASSERT_EQUAL_UINT32(0, state.minDataPageId);
    TEST_ASSERT_EQUAL_UINT32(20, state.nextDataPageId);
    TEST_ASSERT_EQUAL_UINT32(12, state.numAvailDataPages);
    TEST_ASSERT_EQUAL_UINT64(80, embedDBGetRecordCount(&state));

    /* Prune everything before key 50 -> blocks 0 (1..16), 1 (17..32), 2 (33..48) are all < 50!
     * Block 3 (49..64) has maxKey 64 >= 50 so it is kept. Expected: 12 pages pruned! */
    uint32_t cutoff = 50U;
    uint32_t prunedPages = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPruneBeforeKey(&state, &cutoff, &prunedPages));
    TEST_ASSERT_EQUAL_UINT32(12, prunedPages);
    TEST_ASSERT_EQUAL_UINT32(12, state.minDataPageId);
    TEST_ASSERT_EQUAL_UINT32(24, state.numAvailDataPages);
    TEST_ASSERT_EQUAL_UINT64(32, embedDBGetRecordCount(&state));

    /* Key 48 must be gone; key 49 and 80 must still be found */
    uint8_t out[120];
    uint32_t k48 = 48, k49 = 49, k80 = 80;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state, &k48, out));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k49, out));
    TEST_ASSERT_EQUAL_UINT8(49, out[0]);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k80, out));
    TEST_ASSERT_EQUAL_UINT8(80, out[0]);

    embedDBClose(&state);

    /* Reopen from disk AFTER pruning 3 leading blocks -> recovery MUST find pages 12..19! */
    embedDBState state2;
    initSimpleState(&state2, &store, &iface, buf, sizeof(buf), 32, 512, 120, 0, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state2, 1));
    TEST_ASSERT_EQUAL_UINT32(12, state2.minDataPageId);
    TEST_ASSERT_EQUAL_UINT32(20, state2.nextDataPageId);
    TEST_ASSERT_EQUAL_UINT32(24, state2.numAvailDataPages);
    TEST_ASSERT_EQUAL_UINT64(32, embedDBGetRecordCount(&state2));

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &k49, out));
    TEST_ASSERT_EQUAL_UINT8(49, out[0]);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &k80, out));
    TEST_ASSERT_EQUAL_UINT8(80, out[0]);

    embedDBClose(&state2);
    memStoreFree(&store);
}

/* ===== E-10: Per-Page CRC-32 Integrity (EMBEDDB_USE_CRC) ===== */

void test_e10_crc32_detects_bitflip_and_recovers_rlc_torn_write(void) {
    MemStore store;
    memStoreInit(&store, 32, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 32, 512, 120,
                    EMBEDDB_RESET_DATA | EMBEDDB_RECORD_LEVEL_CONSISTENCY | EMBEDDB_USE_CRC, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    /* Header = 6 + 4 (CRC) = 10; recordSize = 124; (512 - 10)/124 = 4 */
    TEST_ASSERT_EQUAL_UINT16(10, state.headerSize);
    TEST_ASSERT_EQUAL_UINT16(4, state.maxRecordsPerPage);

    /* Insert 4 full records (page 0 committed) + 2 RLC records */
    uint8_t payload[120];
    for (uint32_t k = 1; k <= 6; k++) {
        memset(payload, (int)(k + 10), sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }
    uint32_t lastRlcPhys = (state.nextRLCPhysicalPageLocation + state.numDataPages - 1U) % state.numDataPages;
    embedDBClose(&state);

    /* Simulate torn write / bit-flip on the latest RLC temp page (which holds records 5 & 6) */
    store.storage[(size_t)lastRlcPhys * 512U + 200U] ^= 0xFFU;

    /* Reopen with RLC + CRC -> must skip corrupted latest RLC page and recover prior intact RLC page (record 5)! */
    embedDBState state2;
    initSimpleState(&state2, &store, &iface, buf, sizeof(buf), 32, 512, 120,
                    EMBEDDB_RECORD_LEVEL_CONSISTENCY | EMBEDDB_USE_CRC, NULL);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state2, 1));
    TEST_ASSERT_EQUAL_UINT32(1, state2.nextDataPageId);
    TEST_ASSERT_EQUAL_UINT16(1, EMBEDDB_GET_COUNT(state2.buffer)); /* Only record 5 recovered! */

    uint8_t out[120];
    uint32_t k1 = 1, k5 = 5, k6 = 6;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &k1, out));
    TEST_ASSERT_EQUAL_UINT8(11, out[0]);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state2, &k5, out));
    TEST_ASSERT_EQUAL_UINT8(15, out[0]);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state2, &k6, out));

    /* Now flip a bit in committed disk page 0 -> readPage MUST return EMBEDDB_ERR_CORRUPT! */
    state2.bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
    store.storage[0U * 512U + 50U] ^= 0x01U;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_CORRUPT, readPage(&state2, 0));
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBGet(&state2, &k1, out));

    embedDBClose(&state2);
    memStoreFree(&store);
}

/* ===== E-11 & E-15 & E-13: Zero-read Put, Monotonic Key Helper, Large Data No-Overflow ===== */

void test_e11_put_across_pages_performs_zero_disk_reads(void) {
    MemStore store;
    memStoreInit(&store, 32, 512);
    embedDBFileInterface iface = makeStoreIface();
    uint8_t buf[2 * 512];

    BumpAlloc bump;
    memset(&bump, 0, sizeof(bump));
    embedDBAllocator alloc = {bump_alloc, bump_free, &bump};

    embedDBState state;
    initSimpleState(&state, &store, &iface, buf, sizeof(buf), 32, 512, 120, EMBEDDB_RESET_DATA, &alloc);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    store.readCount = 0;

    uint8_t payload[120];
    memset(payload, 0x33, sizeof(payload));
    /* Insert 40 records = 10 full pages -> previously triggered 9 disk reads for previousKey! */
    for (uint32_t k = 1; k <= 40; k++) {
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }
    TEST_ASSERT_EQUAL_UINT32(0, store.readCount);

    /* Out-of-order key still rejected with 0 disk reads */
    uint32_t dupK = 40;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_ORDER, embedDBPut(&state, &dupK, payload));
    TEST_ASSERT_EQUAL_UINT32(0, store.readCount);

    embedDBClose(&state);
    memStoreFree(&store);
}

void test_e15_monotonic_key_helper_burst_and_clock_rollback(void) {
    uint64_t k1 = embedDBMakeMonotonicKey(1765000000ULL, 16, 0, false);
    TEST_ASSERT_EQUAL_UINT64(1765000000ULL << 16, k1);

    /* Same-second burst */
    uint64_t k2 = embedDBMakeMonotonicKey(1765000000ULL, 16, k1, true);
    TEST_ASSERT_EQUAL_UINT64(k1 + 1ULL, k2);
    uint64_t k3 = embedDBMakeMonotonicKey(1765000000ULL, 16, k2, true);
    TEST_ASSERT_EQUAL_UINT64(k2 + 1ULL, k3);

    /* Clock rollback (e.g. NTP adjusts clock backwards by 60 s) -> still strictly increasing! */
    uint64_t k4 = embedDBMakeMonotonicKey(1764999940ULL, 16, k3, true);
    TEST_ASSERT_EQUAL_UINT64(k3 + 1ULL, k4);

    /* Clock moves forward to next second -> jumps cleanly to new shifted timestamp */
    uint64_t k5 = embedDBMakeMonotonicKey(1765000001ULL, 16, k4, true);
    TEST_ASSERT_EQUAL_UINT64(1765000001ULL << 16, k5);
}

void test_e13_large_record_nearly_full_page_no_init_overflow(void) {
    MemStore store;
    memStoreInit(&store, 8, 512);
    embedDBFileInterface iface = makeStoreIface();

    /* Guard canary right after 2-page buffer to catch any OOB write in initBufferPage */
    uint8_t guardedBuf[2 * 512 + 32];
    memset(guardedBuf + 2 * 512, 0xAA, 32);

    BumpAlloc bump;
    memset(&bump, 0, sizeof(bump));
    embedDBAllocator alloc = {bump_alloc, bump_free, &bump};

    embedDBState state;
    initSimpleState(&state, &store, &iface, guardedBuf, 2 * 512, 8, 512, 498, EMBEDDB_RESET_DATA, &alloc);
    /* headerSize=6, recordSize=4+498=502 => 1 record/page */
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&state, 1));
    TEST_ASSERT_EQUAL_UINT16(1, state.maxRecordsPerPage);

    uint8_t payload[498];
    uint8_t out[498];
    for (uint32_t k = 1; k <= 5; k++) {
        memset(payload, (int)(k + 0x20), sizeof(payload));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&state, &k, payload));
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBFlush(&state));

    for (uint32_t k = 1; k <= 5; k++) {
        memset(out, 0, sizeof(out));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGet(&state, &k, out));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(k + 0x20), out[0]);
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(k + 0x20), out[497]);
    }

    /* Verify canary untouched */
    for (size_t i = 0; i < 32; i++) {
        TEST_ASSERT_EQUAL_UINT8(0xAA, guardedBuf[2 * 512 + i]);
    }

    embedDBClose(&state);
    memStoreFree(&store);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_e09_metadata_counts_range_stats_and_reset_no_realloc);
    RUN_TEST(test_e07_reverse_iterator_full_range_and_unflushed_buffer);
    RUN_TEST(test_e07_reverse_iterator_after_wrap_around_and_single_record);
    RUN_TEST(test_e08_prune_before_key_frees_blocks_and_recovers);
    RUN_TEST(test_e10_crc32_detects_bitflip_and_recovers_rlc_torn_write);
    RUN_TEST(test_e11_put_across_pages_performs_zero_disk_reads);
    RUN_TEST(test_e15_monotonic_key_helper_burst_and_clock_rollback);
    RUN_TEST(test_e13_large_record_nearly_full_page_no_init_overflow);
    return UNITY_END();
}
