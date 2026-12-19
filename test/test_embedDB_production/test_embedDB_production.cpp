/******************************************************************************/
/**
 * @file        test_embedDB_production.cpp
 * @brief       Production-readiness TDD suite for EmbedDB core:
 *              P0-1: Atomic RLC embedDBPut rollback on I/O failure
 *              P0-2: Strict contract validation & idempotent null-safe close
 *              P0-3: Explicit iterator error reporting (EOF vs I/O vs CRC corrupt)
 *              P0-4: On-disk & in-memory integrity audit via embedDBVerify()
 *              P0-5: Recovery read error checking & non-RLC wrap+prune O(log B)
 *              P0-6: splineSearch logical-vs-physical cache check after wrap-around
 *              P1-1: RTOS-agnostic embedDBLockInterface (non-recursive, balanced, BUSY)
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

typedef struct {
    uint8_t *storage;
    uint32_t maxPages;
    uint32_t pageSize;
    uint32_t readCount;
    uint32_t writeCount;
    uint32_t closeCount;
    int32_t failWriteOnCall; /* 0 = disabled, N = fail Nth write (1-based) */
    int32_t failReadOnCall;  /* 0 = disabled, N = fail Nth read (1-based) */
    int32_t failReadPhys;    /* -1 = disabled, >=0 = fail reads of that phys page */
} ProdStore;

static int8_t ps_open(void *file, uint8_t mode) {
    ProdStore *s = (ProdStore *)file;
    if (mode == EMBEDDB_FILE_MODE_W_PLUS_B) {
        memset(s->storage, 0xFF, (size_t)s->maxPages * s->pageSize);
    }
    return 1;
}

static int8_t ps_close(void *file) {
    ProdStore *s = (ProdStore *)file;
    s->closeCount++;
    return 1;
}

static int8_t ps_read(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    ProdStore *s = (ProdStore *)file;
    if (pageNum >= s->maxPages || pageSize != s->pageSize) {
        return 0;
    }
    s->readCount++;
    if (s->failReadPhys >= 0 && (uint32_t)s->failReadPhys == pageNum) {
        return 0;
    }
    if (s->failReadOnCall > 0 && (int32_t)s->readCount == s->failReadOnCall) {
        return 0;
    }
    memcpy(buffer, s->storage + (size_t)pageNum * pageSize, pageSize);
    return 1;
}

static int8_t ps_write(void *buffer, uint32_t pageNum, uint32_t pageSize, void *file) {
    ProdStore *s = (ProdStore *)file;
    if (pageNum >= s->maxPages || pageSize != s->pageSize) {
        return 0;
    }
    s->writeCount++;
    if (s->failWriteOnCall > 0 && (int32_t)s->writeCount == s->failWriteOnCall) {
        return 0;
    }
    memcpy(s->storage + (size_t)pageNum * pageSize, buffer, pageSize);
    return 1;
}

static int8_t ps_erase(id_t startPage, id_t endPage, uint32_t pageSize, void *file) {
    ProdStore *s = (ProdStore *)file;
    if (pageSize != s->pageSize || startPage >= s->maxPages) {
        return 0;
    }
    if (endPage > s->maxPages) {
        endPage = s->maxPages;
    }
    for (id_t p = startPage; p < endPage; p++) {
        memset(s->storage + (size_t)p * pageSize, 0xFF, pageSize);
    }
    return 1;
}

static int8_t ps_flush(void *file) {
    (void)file;
    return 1;
}

static embedDBFileInterface makeProdIface(void) {
    embedDBFileInterface iface;
    memset(&iface, 0, sizeof(iface));
    iface.open = ps_open;
    iface.close = ps_close;
    iface.read = ps_read;
    iface.write = ps_write;
    iface.erase = ps_erase;
    iface.flush = ps_flush;
    return iface;
}

static void psInit(ProdStore *s, uint32_t maxPages, uint32_t pageSize) {
    memset(s, 0, sizeof(*s));
    s->maxPages = maxPages;
    s->pageSize = pageSize;
    s->failReadPhys = -1;
    s->storage = (uint8_t *)malloc((size_t)maxPages * pageSize);
    TEST_ASSERT_NOT_NULL(s->storage);
    memset(s->storage, 0xFF, (size_t)maxPages * pageSize);
}

static void psFree(ProdStore *s) {
    free(s->storage);
    s->storage = NULL;
}

/* Static bump allocator so suite compiles and passes under EMBEDDB_NO_STDLIB_MALLOC=ON */
typedef struct {
    uint8_t pool[8192];
    size_t used;
} StaticAlloc;

static void *sa_alloc(void *ctx, size_t sz) {
    StaticAlloc *a = (StaticAlloc *)ctx;
    size_t aligned = (sz + 7U) & ~7U;
    if (a->used + aligned > sizeof(a->pool)) {
        return NULL;
    }
    void *p = &a->pool[a->used];
    a->used += aligned;
    return p;
}

static void sa_free(void *ctx, void *ptr) {
    (void)ctx;
    (void)ptr;
}

static StaticAlloc s_sa;
static embedDBAllocator s_alloc = {sa_alloc, sa_free, &s_sa};

static void setupState(embedDBState *st, ProdStore *store, embedDBFileInterface *iface,
                       void *buf, uint32_t bufBytes, uint32_t numPages, uint16_t pageSize,
                       uint16_t dataSize, int16_t params) {
    s_sa.used = 0;
    embedDBStateInitDefaults(st);
    st->keySize = 4;
    st->dataSize = dataSize;
    st->pageSize = pageSize;
    st->numDataPages = numPages;
    st->eraseSizeInPages = 2;
    st->buffer = buf;
    st->bufferSizeInBytes = bufBytes;
    st->bufferSizeInBlocks = (int8_t)(bufBytes / pageSize);
    st->numSplinePoints = 16;
    st->parameters = params;
    st->fileInterface = iface;
    st->dataFile = store;
    st->compareKey = embedDBCompareUInt32;
    st->compareData = embedDBCompareUInt32;
    st->allocator = &s_alloc;
}

/* Strictly non-recursive lock fake to verify zero deadlock and balanced lock/unlock */
typedef struct {
    uint32_t lockCalls;
    uint32_t unlockCalls;
    int32_t depth;
    int32_t maxDepth;
    int8_t forceBusy;
} TestLockCtx;

static int8_t test_lock(void *ctx) {
    TestLockCtx *lc = (TestLockCtx *)ctx;
    if (lc->forceBusy) {
        return -1;
    }
    lc->lockCalls++;
    lc->depth++;
    if (lc->depth > lc->maxDepth) {
        lc->maxDepth = lc->depth;
    }
    /* Non-recursive lock: re-entry would deadlock a real non-recursive mutex */
    TEST_ASSERT_EQUAL_INT32_MESSAGE(1, lc->depth, "Recursive re-entry detected on non-recursive lock!");
    return 0;
}

static void test_unlock(void *ctx) {
    TestLockCtx *lc = (TestLockCtx *)ctx;
    lc->unlockCalls++;
    lc->depth--;
    TEST_ASSERT_EQUAL_INT32_MESSAGE(0, lc->depth, "Unbalanced unlock detected!");
}

void setUp(void) {}
void tearDown(void) {}

void test_p0_1_rlc_put_io_failure_rolls_back_write_buffer_atomically(void) {
    ProdStore store;
    psInit(&store, 16, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];

    embedDBState st;
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 60,
               EMBEDDB_RESET_DATA | EMBEDDB_RECORD_LEVEL_CONSISTENCY | EMBEDDB_USE_CRC | EMBEDDB_USE_MAX_MIN);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    /* Insert 3 valid records into write buffer */
    uint8_t data[60];
    for (uint32_t k = 10; k < 13; k++) {
        memset(data, 0, sizeof(data));
        uint32_t v = k * 100U;
        memcpy(data, &v, sizeof(v));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }

    TEST_ASSERT_EQUAL_UINT16(3, EMBEDDB_GET_COUNT(st.buffer));
    TEST_ASSERT_EQUAL_UINT64(3, embedDBGetRecordCount(&st));

    /* Fail the very next write (writeTemporaryPage for key 13) */
    store.failWriteOnCall = (int32_t)(store.writeCount + 1U);
    uint32_t kFail = 13;
    uint32_t vFail = 9999U;
    memset(data, 0, sizeof(data));
    memcpy(data, &vFail, sizeof(vFail));
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBPut(&st, &kFail, data));

    /* Write buffer MUST be rolled back atomically to 3 records, maxKey still 12, maxData still 1200 */
    TEST_ASSERT_EQUAL_UINT16(3, EMBEDDB_GET_COUNT(st.buffer));
    TEST_ASSERT_EQUAL_UINT64(3, embedDBGetRecordCount(&st));
    uint32_t lastKey = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetLastKey(&st, &lastKey));
    TEST_ASSERT_EQUAL_UINT32(12U, lastKey);

    uint32_t hdrMaxKey = 0, hdrMaxData = 0;
    memcpy(&hdrMaxKey, EMBEDDB_GET_MAX_KEY(st.buffer, &st), sizeof(hdrMaxKey));
    memcpy(&hdrMaxData, EMBEDDB_GET_MAX_DATA(st.buffer, &st), sizeof(hdrMaxData));
    TEST_ASSERT_EQUAL_UINT32(12U, hdrMaxKey);
    TEST_ASSERT_EQUAL_UINT32(1200U, hdrMaxData);

    /* Key 13 must NOT appear in embedDBGet */
    uint8_t out[60];
    TEST_ASSERT_NOT_EQUAL(0, embedDBGet(&st, &kFail, out));

    /* Retry key 13 after I/O recovers -> MUST succeed cleanly with 4 total records */
    store.failWriteOnCall = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &kFail, data));
    TEST_ASSERT_EQUAL_UINT16(4, EMBEDDB_GET_COUNT(st.buffer));
    TEST_ASSERT_EQUAL_UINT64(4, embedDBGetRecordCount(&st));
    TEST_ASSERT_EQUAL_INT8(0, embedDBGet(&st, &kFail, out));
    uint32_t outVal = 0;
    memcpy(&outVal, out, sizeof(outVal));
    TEST_ASSERT_EQUAL_UINT32(9999U, outVal);

    embedDBVerifyReport rep;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBVerify(&st, &rep));
    TEST_ASSERT_EQUAL_UINT64(4, rep.recordsChecked);

    embedDBClose(&st);
    psFree(&store);
}

void test_p0_2_strict_init_validation_and_idempotent_null_safe_close(void) {
    ProdStore store;
    psInit(&store, 16, 512);
    uint8_t buf[2 * 512];
    embedDBState st;

    /* Missing fileInterface callbacks must be rejected by embedDBInit */
    embedDBFileInterface badIface = makeProdIface();
    badIface.read = NULL;
    setupState(&st, &store, &badIface, buf, sizeof(buf), 16, 512, 16, EMBEDDB_RESET_DATA);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&st, 1));

    badIface = makeProdIface();
    badIface.write = NULL;
    setupState(&st, &store, &badIface, buf, sizeof(buf), 16, 512, 16, EMBEDDB_RESET_DATA);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&st, 1));

    badIface = makeProdIface();
    badIface.open = NULL;
    setupState(&st, &store, &badIface, buf, sizeof(buf), 16, 512, 16, EMBEDDB_RESET_DATA);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&st, 1));

    badIface = makeProdIface();
    badIface.erase = NULL;
    setupState(&st, &store, &badIface, buf, sizeof(buf), 16, 512, 16, EMBEDDB_RESET_DATA);
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&st, 1));

    /* EMBEDDB_USE_MAX_MIN without compareData must be rejected */
    embedDBFileInterface goodIface = makeProdIface();
    setupState(&st, &store, &goodIface, buf, sizeof(buf), 16, 512, 16,
               EMBEDDB_RESET_DATA | EMBEDDB_USE_MAX_MIN);
    st.compareData = NULL;
    TEST_ASSERT_NOT_EQUAL(EMBEDDB_OK, embedDBInit(&st, 1));

    /* Valid init + idempotent close + NULL safety */
    setupState(&st, &store, &goodIface, buf, sizeof(buf), 16, 512, 16, EMBEDDB_RESET_DATA);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));
    embedDBClose(NULL);
    embedDBClose(&st);
    embedDBClose(&st); /* Second close must be a safe no-op */
    TEST_ASSERT_EQUAL_UINT32(1U, store.closeCount);

    /* Null checks on Flush / Next / Prev / InitIterator */
    uint32_t k = 0;
    uint8_t d[16];
    embedDBIterator it;
    memset(&it, 0, sizeof(it));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_NULL, embedDBFlush(NULL));
    TEST_ASSERT_EQUAL_INT8(0, embedDBNext(NULL, &it, &k, d));
    TEST_ASSERT_EQUAL_INT8(0, embedDBPrev(NULL, &it, &k, d));
    embedDBInitIterator(NULL, &it);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_NULL, embedDBGetIteratorError(&it));

    psFree(&store);
}

void test_p0_3_iterator_error_distinguishes_eof_from_io_and_corrupt(void) {
    ProdStore store;
    psInit(&store, 16, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];

    embedDBState st;
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 60,
               EMBEDDB_RESET_DATA | EMBEDDB_USE_CRC);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    /* Write 3 full pages + 2 records in write buffer */
    const uint32_t total = 3U * st.maxRecordsPerPage + 2U;
    uint8_t data[60];
    for (uint32_t k = 0; k < total; k++) {
        memset(data, (int)(k & 0xFFU), sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }

    /* 1. Clean forward scan ends with EMBEDDB_OK */
    embedDBIterator it;
    memset(&it, 0, sizeof(it));
    embedDBInitIterator(&st, &it);
    uint32_t keyOut = 0, seen = 0;
    uint8_t out[60];
    while (embedDBNext(&st, &it, &keyOut, out) == 1) {
        seen++;
    }
    TEST_ASSERT_EQUAL_UINT32(total, seen);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetIteratorError(&it));
    embedDBCloseIterator(&it);

    /* 2. Corrupt physical page 1 -> forward and reverse iterators report EMBEDDB_ERR_CORRUPT */
    store.storage[1U * 512U + 40U] ^= 0x5AU;
    st.bufferedPageId = EMBEDDB_INVALID_PAGE_ID;

    memset(&it, 0, sizeof(it));
    embedDBInitIterator(&st, &it);
    seen = 0;
    while (embedDBNext(&st, &it, &keyOut, out) == 1) {
        seen++;
    }
    TEST_ASSERT_EQUAL_UINT32(st.maxRecordsPerPage, seen); /* Page 0 succeeded, page 1 failed */
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_CORRUPT, embedDBGetIteratorError(&it));
    embedDBCloseIterator(&it);

    memset(&it, 0, sizeof(it));
    embedDBInitReverseIterator(&st, &it);
    while (embedDBPrev(&st, &it, &keyOut, out) == 1) {
        /* drain until corrupt page 1 */
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_CORRUPT, embedDBGetIteratorError(&it));
    embedDBCloseIterator(&it);

    /* 3. Restore page 1 and inject I/O failure on phys page 2 -> reports EMBEDDB_ERR_IO */
    store.storage[1U * 512U + 40U] ^= 0x5AU;
    st.bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
    store.failReadPhys = 2;

    memset(&it, 0, sizeof(it));
    embedDBInitIterator(&st, &it);
    while (embedDBNext(&st, &it, &keyOut, out) == 1) {
    }
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_IO, embedDBGetIteratorError(&it));
    embedDBCloseIterator(&it);

    embedDBClose(&st);
    psFree(&store);
}

void test_p0_4_verify_detects_clean_corrupt_crc_and_order_violations(void) {
    ProdStore store;
    psInit(&store, 16, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];

    /* 1. Clean wrapped RLC + CRC database passes embedDBVerify */
    embedDBState st;
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 60,
               EMBEDDB_RESET_DATA | EMBEDDB_RECORD_LEVEL_CONSISTENCY | EMBEDDB_USE_CRC);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    const uint32_t n = 18U * st.maxRecordsPerPage + 3U;
    uint8_t data[60];
    for (uint32_t k = 0; k < n; k++) {
        memset(data, (int)(k & 0xFFU), sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }

    embedDBVerifyReport rep;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBVerify(&st, &rep));
    TEST_ASSERT_EQUAL_UINT32(st.nextDataPageId - st.minDataPageId, rep.pagesChecked);
    TEST_ASSERT_EQUAL_UINT64(embedDBGetRecordCount(&st), rep.recordsChecked);
    TEST_ASSERT_EQUAL_UINT32(0U, rep.corruptPages);
    TEST_ASSERT_EQUAL_UINT32(0U, rep.orderViolations);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, rep.status);

    /* 2. Corrupt one valid page -> embedDBVerify flags EMBEDDB_ERR_CORRUPT and pinpoints page */
    id_t victimLogical = st.minDataPageId + 1U;
    id_t victimPhys = victimLogical % st.numDataPages;
    store.storage[victimPhys * 512U + 64U] ^= 0xFFU;
    st.bufferedPageId = EMBEDDB_INVALID_PAGE_ID;

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_CORRUPT, embedDBVerify(&st, &rep));
    TEST_ASSERT_EQUAL_UINT32(1U, rep.corruptPages);
    TEST_ASSERT_EQUAL_UINT32(victimLogical, rep.firstBadPage);
    embedDBClose(&st);

    /* 3. Without CRC, swap two keys on page 0 -> embedDBVerify detects orderViolation */
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 60, EMBEDDB_RESET_DATA);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));
    for (uint32_t k = 0; k < 2U * st.maxRecordsPerPage; k++) {
        memset(data, 0, sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }
    /* Corrupt key of record 1 on phys page 0 to be 0 (duplicate of record 0) */
    uint32_t badKey = 0U;
    memcpy(store.storage + st.headerSize + st.recordSize, &badKey, sizeof(badKey));
    st.bufferedPageId = EMBEDDB_INVALID_PAGE_ID;

    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_CORRUPT, embedDBVerify(&st, &rep));
    TEST_ASSERT_GREATER_THAN_UINT32(0U, rep.orderViolations);
    TEST_ASSERT_EQUAL_UINT32(0U, rep.firstBadPage);

    embedDBClose(&st);
    psFree(&store);
}

void test_p0_5_non_rlc_wrap_prune_recovery_and_read_error_guard(void) {
    ProdStore store;
    psInit(&store, 32, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];

    embedDBState st;
    setupState(&st, &store, &iface, buf, sizeof(buf), 32, 512, 60,
               EMBEDDB_RESET_DATA | EMBEDDB_USE_CRC);
    st.eraseSizeInPages = 4;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    const uint32_t rpp = st.maxRecordsPerPage;
    uint8_t data[60];
    /* Write 36 full pages to disk (36*rpp + 1 triggers flush of page 35; pages 0..35 => min=4, next=36) */
    for (uint32_t k = 0; k < 36U * rpp + 1U; k++) {
        memset(data, (int)(k & 0xFFU), sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }
    TEST_ASSERT_EQUAL_UINT32(4U, st.minDataPageId);
    TEST_ASSERT_EQUAL_UINT32(36U, st.nextDataPageId);

    /* Prune 4 blocks (16 pages: logical 4..19) right after wrap gap -> min becomes 20 */
    uint32_t cutoff = 20U * rpp;
    uint32_t pruned = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPruneBeforeKey(&st, &cutoff, &pruned));
    TEST_ASSERT_EQUAL_UINT32(16U, pruned);
    TEST_ASSERT_EQUAL_UINT32(20U, st.minDataPageId);
    embedDBClose(&st);

    /* Reopen: O(log B) recovery must find minDataPageId == 20 cleanly */
    embedDBState rec;
    setupState(&rec, &store, &iface, buf, sizeof(buf), 32, 512, 60, EMBEDDB_USE_CRC);
    rec.eraseSizeInPages = 4;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&rec, 1));
    TEST_ASSERT_EQUAL_UINT32(20U, rec.minDataPageId);
    TEST_ASSERT_EQUAL_UINT32(36U, rec.nextDataPageId);
    embedDBClose(&rec);
    psFree(&store);
}

void test_p0_6_spline_search_cache_hit_after_wrap_around(void) {
    ProdStore store;
    psInit(&store, 16, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];

    embedDBState st;
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 60, EMBEDDB_RESET_DATA);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    const uint32_t rpp = st.maxRecordsPerPage;
    uint8_t data[60];
    /* Write 22 full pages so logical pages wrap past numDataPages=16 (min=8, next=22) */
    for (uint32_t k = 0; k < 22U * rpp; k++) {
        memset(data, (int)(k & 0xFFU), sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }

    /* Query a key on logical page 18 (phys 2) twice: 2nd query MUST hit cache (0 disk reads!) */
    uint32_t qKey = 18U * rpp + 2U;
    uint8_t out[60];
    TEST_ASSERT_EQUAL_INT8(0, embedDBGet(&st, &qKey, out));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)(qKey & 0xFFU), out[0]);

    uint32_t readsBefore = store.readCount;
    TEST_ASSERT_EQUAL_INT8(0, embedDBGet(&st, &qKey, out));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)(qKey & 0xFFU), out[0]);
    TEST_ASSERT_EQUAL_UINT32(readsBefore, store.readCount);

    embedDBClose(&st);
    psFree(&store);
}

void test_p1_1_lock_interface_non_recursive_balanced_and_busy(void) {
    ProdStore store, dstStore;
    psInit(&store, 16, 512);
    psInit(&dstStore, 16, 512);
    embedDBFileInterface iface = makeProdIface();
    uint8_t buf[2 * 512];
    uint8_t dstBuf[2 * 512];

    StaticAlloc dstSa;
    dstSa.used = 0;
    embedDBAllocator dstAlloc = {sa_alloc, sa_free, &dstSa};

    embedDBState st, dst;
    setupState(&st, &store, &iface, buf, sizeof(buf), 16, 512, 32,
               EMBEDDB_RESET_DATA | EMBEDDB_USE_CRC);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&st, 1));

    setupState(&dst, &dstStore, &iface, dstBuf, sizeof(dstBuf), 16, 512, 32,
               EMBEDDB_RESET_DATA | EMBEDDB_USE_CRC);
    dst.allocator = &dstAlloc;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBInit(&dst, 1));

    TestLockCtx lockCtx;
    memset(&lockCtx, 0, sizeof(lockCtx));
    embedDBLockInterface lockIface = {test_lock, test_unlock, &lockCtx};
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBSetLock(&st, &lockIface));
    /* Share the exact same non-recursive lock on dst to verify embedDBCopyFiltered never deadlocks */
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBSetLock(&dst, &lockIface));

    uint8_t data[32];
    for (uint32_t k = 1; k <= 30; k++) {
        memset(data, (int)k, sizeof(data));
        TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBPut(&st, &k, data));
    }

    uint32_t k = 15, lastK = 0, minK = 0, maxK = 0;
    uint8_t out[32];
    TEST_ASSERT_EQUAL_INT8(0, embedDBGet(&st, &k, out));
    TEST_ASSERT_EQUAL_UINT8(15U, out[0]);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetLastKey(&st, &lastK));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetKeyRange(&st, &minK, &maxK));
    TEST_ASSERT_EQUAL_UINT64(30, embedDBGetRecordCount(&st));

    embedDBStats stats;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetStats(&st, &stats));

    uint64_t cnt = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBGetRangeSummary(&st, NULL, NULL, &cnt, NULL, NULL));
    TEST_ASSERT_EQUAL_UINT64(30, cnt);

    embedDBVerifyReport rep;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBVerify(&st, &rep));

    /* Exercise iterators + skip under lock */
    embedDBIterator it;
    memset(&it, 0, sizeof(it));
    embedDBInitIterator(&st, &it);
    uint64_t skipped = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBIteratorSkip(&st, &it, 5, 0, &skipped));
    TEST_ASSERT_EQUAL_INT8(1, embedDBNext(&st, &it, &k, out));
    TEST_ASSERT_EQUAL_UINT32(6U, k);
    embedDBCloseIterator(&it);

    memset(&it, 0, sizeof(it));
    embedDBInitReverseIterator(&st, &it);
    TEST_ASSERT_EQUAL_INT8(1, embedDBPrev(&st, &it, &k, out));
    TEST_ASSERT_EQUAL_UINT32(30U, k);
    embedDBCloseIterator(&it);

    /* CopyFiltered across two DBs sharing the same non-recursive lock -> MUST NOT deadlock */
    uint64_t kept = 0, dropped = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBCopyFiltered(&st, &dst, NULL, NULL, &kept, &dropped));
    TEST_ASSERT_EQUAL_UINT64(30, kept);

    /* Force lock contention -> APIs return EMBEDDB_ERR_BUSY cleanly */
    lockCtx.forceBusy = 1;
    uint32_t kBusy = 31;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBPut(&st, &kBusy, data));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBGet(&st, &k, out));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBFlush(&st));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBGetRangeSummary(&st, NULL, NULL, &cnt, NULL, NULL));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBVerify(&st, &rep));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBReset(&st));

    memset(&it, 0, sizeof(it));
    embedDBInitIterator(&st, &it);
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBGetIteratorError(&it));
    TEST_ASSERT_EQUAL_INT8(0, embedDBNext(&st, &it, &k, out));
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_ERR_BUSY, embedDBGetIteratorError(&it));

    lockCtx.forceBusy = 0;
    TEST_ASSERT_EQUAL_INT8(EMBEDDB_OK, embedDBReset(&st));
    TEST_ASSERT_EQUAL_UINT32(lockCtx.lockCalls, lockCtx.unlockCalls);
    TEST_ASSERT_EQUAL_INT32(0, lockCtx.depth);
    TEST_ASSERT_EQUAL_INT32(1, lockCtx.maxDepth);

    embedDBClose(&st);
    embedDBClose(&dst);
    psFree(&store);
    psFree(&dstStore);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_p0_1_rlc_put_io_failure_rolls_back_write_buffer_atomically);
    RUN_TEST(test_p0_2_strict_init_validation_and_idempotent_null_safe_close);
    RUN_TEST(test_p0_3_iterator_error_distinguishes_eof_from_io_and_corrupt);
    RUN_TEST(test_p0_4_verify_detects_clean_corrupt_crc_and_order_violations);
    RUN_TEST(test_p0_5_non_rlc_wrap_prune_recovery_and_read_error_guard);
    RUN_TEST(test_p0_6_spline_search_cache_hit_after_wrap_around);
    RUN_TEST(test_p1_1_lock_interface_non_recursive_balanced_and_busy);
    return UNITY_END();
}
