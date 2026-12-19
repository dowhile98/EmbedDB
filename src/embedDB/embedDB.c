/******************************************************************************/
/**
 * @file        embedDB.c
 * @author      EmbedDB Team (See Authors.md)
 * @brief       Source code for EmbedDB.
 * @copyright   Copyright 2024
 *              EmbedDB Team
 * @par Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions are met:
 *
 * @par 1.Redistributions of source code must retain the above copyright notice,
 *  this list of conditions and the following disclaimer.
 *
 * @par 2.Redistributions in binary form must reproduce the above copyright notice,
 *  this list of conditions and the following disclaimer in the documentation
 *  and/or other materials provided with the distribution.
 *
 * @par 3.Neither the name of the copyright holder nor the names of its contributors
 *  may be used to endorse or promote products derived from this software without
 *  specific prior written permission.
 *
 * @par THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 *  AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 *  ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 *  LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 *  CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 *  SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 *  INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 *  CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 *  ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 *  POSSIBILITY OF SUCH DAMAGE.
 */
/******************************************************************************/

#include "embedDB.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef EMBEDDB_NO_STDIO
#include <stdio.h>
#endif
#ifndef EMBEDDB_NO_STDLIB_MALLOC
#include <stdlib.h>
#endif
#include <string.h>

#ifndef EMBEDDB_DISABLE_ACTIVE_RULES
#include "query-interface/activeRules.h"
#endif

#if defined(ARDUINO)
#include "serial_c_iface.h"
#endif

/* Helper Functions */
static void *embeddb_alloc(const embedDBAllocator *alloc, size_t size) {
    if (alloc != NULL && alloc->allocate != NULL) {
        return alloc->allocate(alloc->ctx, size);
    }
#ifndef EMBEDDB_NO_STDLIB_MALLOC
    return malloc(size);
#else
    (void)size;
    return NULL;
#endif
}

static void embeddb_free(const embedDBAllocator *alloc, void *ptr) {
    if (ptr == NULL) {
        return;
    }
    if (alloc != NULL && alloc->deallocate != NULL) {
        alloc->deallocate(alloc->ctx, ptr);
        return;
    }
#ifndef EMBEDDB_NO_STDLIB_MALLOC
    free(ptr);
#endif
}

static void embeddb_cleanup_spline(embedDBState *state) {
    if (state != NULL && state->spl != NULL) {
        splineClose(state->spl);
        embeddb_free(state->allocator, state->spl);
        state->spl = NULL;
    }
}

static int8_t embeddb_lock_acquire(const embedDBState *state) {
    if (state != NULL && state->lockInterface != NULL && state->lockInterface->lock != NULL) {
        if (state->lockInterface->lock(state->lockInterface->ctx) != 0) {
            return EMBEDDB_ERR_BUSY;
        }
    }
    return EMBEDDB_OK;
}

static void embeddb_lock_release(const embedDBState *state) {
    if (state != NULL && state->lockInterface != NULL && state->lockInterface->unlock != NULL) {
        state->lockInterface->unlock(state->lockInterface->ctx);
    }
}

void embedDBStateInitDefaults(embedDBState *state) {
    if (state != NULL) {
        memset(state, 0, sizeof(*state));
    }
}

int8_t embedDBSetLock(embedDBState *state, const embedDBLockInterface *lock) {
    if (state == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (lock != NULL && (lock->lock == NULL || lock->unlock == NULL)) {
        return EMBEDDB_ERR_INVALID_ARG;
    }
    state->lockInterface = lock;
    return EMBEDDB_OK;
}

int8_t embedDBGetIteratorError(const embedDBIterator *it) {
    if (it == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    return it->lastError;
}

static bool page_in_phys_range(id_t cachedPhys, id_t startPhys, id_t count, id_t totalPages) {
    if (cachedPhys == EMBEDDB_INVALID_PAGE_ID || totalPages == 0 || count == 0) {
        return false;
    }
    if (count >= totalPages) {
        return true;
    }
    id_t rel = (cachedPhys >= startPhys) ? (cachedPhys - startPhys) : (totalPages - startPhys + cachedPhys);
    return rel < count;
}

static void invalidate_data_cache_range(embedDBState *state, id_t startPhys, id_t count) {
    if (page_in_phys_range(state->bufferedPageId, startPhys % state->numDataPages, count, state->numDataPages)) {
        state->bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
    }
}

static void invalidate_index_cache_range(embedDBState *state, id_t startPhys, id_t count) {
    if (state->numIndexPages > 0 &&
        page_in_phys_range(state->bufferedIndexPageId, startPhys % state->numIndexPages, count, state->numIndexPages)) {
        state->bufferedIndexPageId = EMBEDDB_INVALID_PAGE_ID;
    }
}

static void invalidate_var_cache_range(embedDBState *state, id_t startPhys, id_t count) {
    if (state->numVarPages > 0 &&
        page_in_phys_range(state->bufferedVarPage, startPhys % state->numVarPages, count, state->numVarPages)) {
        state->bufferedVarPage = EMBEDDB_INVALID_PAGE_ID;
    }
}

static uint32_t embeddb_crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    static const uint32_t tbl[16] = {
        0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU,
        0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
        0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU,
        0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU};
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        crc = (crc >> 4) ^ tbl[crc & 0x0FU];
        crc = (crc >> 4) ^ tbl[crc & 0x0FU];
    }
    return crc;
}

static uint32_t embeddb_compute_page_crc32(const void *pageBuf, uint16_t pageSize) {
    const uint8_t *p = (const uint8_t *)pageBuf;
    uint32_t crc = 0xFFFFFFFFU;
    crc = embeddb_crc32_update(crc, p, EMBEDDB_CRC_OFFSET);
    if (pageSize > (EMBEDDB_CRC_OFFSET + EMBEDDB_CRC_SIZE)) {
        crc = embeddb_crc32_update(crc, p + EMBEDDB_CRC_OFFSET + EMBEDDB_CRC_SIZE,
                                   (size_t)pageSize - (EMBEDDB_CRC_OFFSET + EMBEDDB_CRC_SIZE));
    }
    return ~crc;
}

static uint64_t embeddb_count_block_records(embedDBState *state, id_t startPhys) {
    if (!state->hasPartialFlushes) {
        return (uint64_t)state->eraseSizeInPages * (uint64_t)state->maxRecordsPerPage;
    }
    uint64_t sum = 0;
    void *readBuf = (int8_t *)state->buffer + (size_t)state->pageSize * EMBEDDB_DATA_READ_BUFFER;
    for (count_t i = 0; i < state->eraseSizeInPages; i++) {
        id_t phys = (startPhys + i) % state->numDataPages;
        if (readPage(state, phys) == 0) {
            sum += EMBEDDB_GET_COUNT(readBuf);
        }
    }
    return sum;
}

int8_t embedDBInitData(embedDBState *state);
int8_t embedDBInitDataFromFile(embedDBState *state);
int8_t embedDBInitDataFromFileWithRecordLevelConsistency(embedDBState *state);
int8_t embedDBInitIndex(embedDBState *state);
int8_t embedDBInitIndexFromFile(embedDBState *state);
int8_t embedDBInitVarData(embedDBState *state);
int8_t embedDBInitVarDataFromFile(embedDBState *state);
int8_t shiftRecordLevelConsistencyBlocks(embedDBState *state);
void embedDBInitSplineFromFile(embedDBState *state);
int32_t getMaxError(embedDBState *state, void *buffer);
void updateMaximumError(embedDBState *state, void *buffer);
int8_t embedDBSetupVarDataStream(embedDBState *state, void *key, embedDBVarDataStream **varData, id_t recordNumber);
uint32_t cleanSpline(embedDBState *state, uint32_t minPageNumber);
void readToWriteBuf(embedDBState *state);
void readToWriteBufVar(embedDBState *state);
static id_t find_first_disk_page_ge(embedDBState *state, const void *minKey);

void printBitmap(char *bm) {
#ifndef EMBEDDB_NO_STDIO
    for (int8_t i = 0; i <= 7; i++) {
        printf(" " BYTE_TO_BINARY_PATTERN "", BYTE_TO_BINARY(*(bm + i)));
    }
    printf("\n");
#else
    (void)bm;
#endif
}

/**
 * @brief	Determine if two bitmaps have any overlapping bits
 * @return	1 if there is any overlap, else 0
 */
int8_t bitmapOverlap(const uint8_t *bm1, const uint8_t *bm2, uint16_t size) {
    for (uint16_t i = 0; i < size; i++)
        if ((bm1[i] & bm2[i]) >= 1)
            return 1;

    return 0;
}

void initBufferPage(embedDBState *state, int pageNum) {
    /* Initialize page with fast memset */
    void *buf = (char *)state->buffer + (size_t)pageNum * (size_t)state->pageSize;
    memset(buf, 0, state->pageSize);

    if (pageNum != EMBEDDB_VAR_WRITE_BUFFER(state->parameters) &&
        EMBEDDB_USING_MAX_MIN(state->parameters)) {
        /* Initialize header min key and min data fields */
        memset(EMBEDDB_GET_MIN_KEY(buf, state), 1, state->keySize);
        memset(EMBEDDB_GET_MIN_DATA(buf, state), 1, state->dataSize);
    }
}

/**
 * @brief   Return the smallest key in the node
 * @param   state   embedDB algorithm state structure
 * @param   buffer  In memory page buffer with node data
 */
void *embedDBGetMinKey(embedDBState *state, void *buffer) {
    return (void *)((int8_t *)buffer + state->headerSize);
}

/**
 * @brief   Return the largest key in the node
 * @param   state   embedDB algorithm state structure
 * @param   buffer  In memory page buffer with node data
 */
void *embedDBGetMaxKey(embedDBState *state, void *buffer) {
    int16_t count = EMBEDDB_GET_COUNT(buffer);
    return (void *)((int8_t *)buffer + state->headerSize + (count - 1) * state->recordSize);
}

/**
 * @brief   Initialize embedDB structure.
 * @param   state           embedDB algorithm state structure
 * @param   indexMaxError   max error of indexing structure (spline)
 * @return  Return 0 if success. Non-zero value if error.
 */
int8_t embedDBInit(embedDBState *state, size_t indexMaxError) {
    if (state == NULL || state->buffer == NULL || state->fileInterface == NULL || state->pageSize == 0 ||
        state->compareKey == NULL) {
        return EMBEDDB_ERR_ERROR;
    }

    if (state->fileInterface->open == NULL || state->fileInterface->read == NULL ||
        state->fileInterface->write == NULL || state->fileInterface->erase == NULL) {
        return EMBEDDB_ERR_ERROR;
    }

    if (EMBEDDB_USING_MAX_MIN(state->parameters) && state->compareData == NULL) {
        return EMBEDDB_ERR_ERROR;
    }

    if (EMBEDDB_USING_BMAP(state->parameters) &&
        (state->updateBitmap == NULL || state->buildBitmapFromRange == NULL)) {
        return EMBEDDB_ERR_ERROR;
    }

    /* Always reset lock/open flags unconditionally so unzeroed legacy malloc() states remain safe */
    state->lockInterface = NULL;
    state->isOpen = 0;

    if (state->bufferSizeInBytes != 0U) {
        uint32_t requiredPages = 2U;
        if (EMBEDDB_USING_INDEX(state->parameters)) {
            requiredPages += 2U;
        }
        if (EMBEDDB_USING_VDATA(state->parameters)) {
            requiredPages += 2U;
        }
        if (state->bufferSizeInBytes < requiredPages * (uint32_t)state->pageSize) {
#ifdef PRINT_ERRORS
            printf("ERROR: Pre-allocated page buffer is smaller than required pages.\n");
#endif
            return EMBEDDB_ERR_ERROR;
        }
    }

    if (state->keySize == 0 || state->keySize > 8) {
#ifdef PRINT_ERRORS
        printf("ERROR: Key size must be between 1 and 8 bytes.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }

    if (state->eraseSizeInPages == 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: eraseSizeInPages must be greater than 0.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }

    /* check the number of allocated pages is a multiple of the erase size */
    if (state->numDataPages % state->eraseSizeInPages != 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: The number of allocated data pages must be divisible by the erase size in pages.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }

    if (state->numDataPages < (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters) ? 4U : 2U) * state->eraseSizeInPages) {
#ifdef PRINT_ERRORS
        printf("ERROR: The minimum number of data pages is twice the eraseSizeInPages or 4 times the eraseSizeInPages if using record-level consistency.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }

    uint32_t computedRecordSize = (uint32_t)state->keySize + (uint32_t)state->dataSize;
    if (EMBEDDB_USING_VDATA(state->parameters)) {
        if (state->numVarPages % state->eraseSizeInPages != 0) {
#ifdef PRINT_ERRORS
            printf("ERROR: The number of allocated variable data pages must be divisible by the erase size in pages.\n");
#endif
            return EMBEDDB_ERR_ERROR;
        }
        computedRecordSize += 4U;
    }
    if (computedRecordSize == 0U || computedRecordSize > UINT16_MAX) {
        return EMBEDDB_ERR_ERROR;
    }
    state->recordSize = (uint16_t)computedRecordSize;

    state->indexMaxError = (int32_t)indexMaxError;

    /* Calculate block header size: 6 + optional CRC (4) + optional bitmap + optional min/max */
    uint32_t computedHeaderSize = 6U + (EMBEDDB_USING_CRC(state->parameters) ? EMBEDDB_CRC_SIZE : 0U);
    if (EMBEDDB_USING_INDEX(state->parameters)) {
        if (state->numIndexPages % state->eraseSizeInPages != 0) {
#ifdef PRINT_ERRORS
            printf("ERROR: The number of allocated index pages must be divisible by the erase size in pages.\n");
#endif
            return EMBEDDB_ERR_ERROR;
        }
        if (state->bitmapSize == 0 || state->pageSize <= EMBEDDB_IDX_HEADER_SIZE ||
            ((uint32_t)(state->pageSize - EMBEDDB_IDX_HEADER_SIZE) / state->bitmapSize) == 0U) {
            return EMBEDDB_ERR_ERROR;
        }
        computedHeaderSize += state->bitmapSize;
    }

    if (EMBEDDB_USING_MAX_MIN(state->parameters)) {
        computedHeaderSize += (uint32_t)state->keySize * 2U + (uint32_t)state->dataSize * 2U;
    }

    if (computedHeaderSize >= state->pageSize || computedHeaderSize > UINT16_MAX) {
#ifdef PRINT_ERRORS
        printf("ERROR: Page header size exceeds pageSize.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }
    state->headerSize = (uint16_t)computedHeaderSize;

    /* Flags to show that these values have not been initialized with actual data yet */
    state->bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
    state->bufferedIndexPageId = EMBEDDB_INVALID_PAGE_ID;
    state->bufferedVarPage = EMBEDDB_INVALID_PAGE_ID;

    /* Calculate number of records per page */
    state->maxRecordsPerPage = (count_t)((state->pageSize - state->headerSize) / state->recordSize);
    if (state->maxRecordsPerPage == 0U) {
#ifdef PRINT_ERRORS
        printf("ERROR: Record does not fit in page payload.\n");
#endif
        return EMBEDDB_ERR_ERROR;
    }

    /* Initialize max error to maximum records per page */
    state->maxError = state->maxRecordsPerPage;

    /* Initialize runtime metadata fields before data recovery */
    state->totalRecords = 0;
    memset(state->lastKey, 0, sizeof(state->lastKey));
    state->hasLastKey = 0;
    state->hasPartialFlushes = 0;

    /* Allocate first page of buffer as output page */
    initBufferPage(state, 0);

    if (state->numDataPages < (EMBEDDB_USING_INDEX(state->parameters) * 2 + 2) * state->eraseSizeInPages) {
#ifdef PRINT_ERRORS
        printf("ERROR: Number of pages allocated must be at least twice erase block size for embedDB and four times when using indexing. Memory pages: %" PRIu32 "\n", state->numDataPages);
#endif
        return -1;
    }

    /* Initialize the spline structure if being used */
    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        if (state->numSplinePoints < 4) {
#ifdef PRINT_ERRORS
            printf("ERROR: Unable to setup spline with less than 4 points.");
#endif
            return -1;
        }
        state->spl = (spline *)embeddb_alloc(state->allocator, sizeof(spline));
        if (state->spl == NULL ||
            splineInitWithAllocator(state->spl, state->numSplinePoints, indexMaxError, state->keySize, state->allocator) != 0) {
            embeddb_cleanup_spline(state);
            return -1;
        }
    }

    /* Allocate file for data*/
    int8_t dataInitResult = embedDBInitData(state);
    if (dataInitResult != 0) {
        embeddb_cleanup_spline(state);
        return dataInitResult;
    }

    /* Allocate file and buffer for index */
    int8_t indexInitResult = 0;
    if (EMBEDDB_USING_INDEX(state->parameters)) {
        if (state->bufferSizeInBlocks < 4) {
#ifdef PRINT_ERRORS
            printf("ERROR: embedDB using index requires at least 4 page buffers.\n");
#endif
            embeddb_cleanup_spline(state);
            return -1;
        } else {
            indexInitResult = embedDBInitIndex(state);
        }
    } else {
        state->indexFile = NULL;
        state->numIndexPages = 0;
    }

    if (indexInitResult != 0) {
        embeddb_cleanup_spline(state);
        return indexInitResult;
    }

    /* Allocate file and buffer for variable data */
    int8_t varDataInitResult = 0;
    if (EMBEDDB_USING_VDATA(state->parameters)) {
        if (state->bufferSizeInBlocks < 4 + (EMBEDDB_USING_INDEX(state->parameters) ? 2 : 0)) {
#ifdef PRINT_ERRORS
            printf("ERROR: embedDB using variable records requires at least 4 page buffers if there is no index and 6 if there is.\n");
#endif
            embeddb_cleanup_spline(state);
            return -1;
        } else {
            varDataInitResult = embedDBInitVarData(state);
        }
        if (varDataInitResult != 0) {
            embeddb_cleanup_spline(state);
        } else {
            state->isOpen = 1;
        }
        return varDataInitResult;
    } else {
        state->varFile = NULL;
        state->numVarPages = 0;
    }

    embedDBResetStats(state);
    state->isOpen = 1;
    return 0;
}

int8_t embedDBInitData(embedDBState *state) {
    state->nextDataPageId = 0;
    state->nextDataPageId = 0;
    state->numAvailDataPages = state->numDataPages;
    state->minDataPageId = 0;

    if (state->dataFile == NULL) {
#ifdef PRINT_ERRORS
        printf("ERROR: No data file provided!\n");
#endif
        return -1;
    }

    if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) {
        state->numAvailDataPages -= (state->eraseSizeInPages * 2);
        state->nextRLCPhysicalPageLocation = state->eraseSizeInPages;
        state->rlcPhysicalStartingPage = state->eraseSizeInPages;
    }

    /* Setup data file. */
    int8_t openStatus = 0;
    if (!EMBEDDB_RESETING_DATA(state->parameters)) {
        openStatus = state->fileInterface->open(state->dataFile, EMBEDDB_FILE_MODE_R_PLUS_B);
        if (openStatus) {
            if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) {
                return embedDBInitDataFromFileWithRecordLevelConsistency(state);
            } else {
                return embedDBInitDataFromFile(state);
            }
        }
    } else {
        openStatus = state->fileInterface->open(state->dataFile, EMBEDDB_FILE_MODE_W_PLUS_B);
    }

    if (!openStatus) {
#ifdef PRINT_ERRORS
        printf("Error: Can't open data file!\n");
#endif
        return -1;
    }

    return 0;
}

int8_t embedDBInitDataFromFile(embedDBState *state) {
    id_t logicalPageId = 0;
    id_t maxLogicalPageId = 0;
    id_t physicalPageId = 0;
    uint32_t count = 0;
    count_t blockSize = state->eraseSizeInPages;
    bool validData = false;
    bool hasData = false;
    void *buffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;

    /* Scan block boundaries until finding the first valid data block (supports erased/pruned leading blocks) */
    count_t numRecords = 0;
    int8_t readRes = readPage(state, physicalPageId);
    while (readRes != -1 && physicalPageId < state->numDataPages) {
        if (readRes == 0) {
            memcpy(&logicalPageId, buffer, sizeof(id_t));
            validData = (logicalPageId % state->numDataPages == count);
            numRecords = EMBEDDB_GET_COUNT(buffer);
            if (validData && numRecords > 0 && numRecords <= state->maxRecordsPerPage) {
                hasData = true;
                maxLogicalPageId = logicalPageId;
                updateMaximumError(state, buffer);
                break;
            }
        }
        physicalPageId += blockSize;
        count += blockSize;
        if (physicalPageId >= state->numDataPages) {
            break;
        }
        readRes = readPage(state, physicalPageId);
    }

    /* if we have no valid data, we just have an empty file and can start from scratch */
    if (!hasData)
        return 0;

    /* Binary search over [firstValidPhys + 1, numDataPages - 1] for the highest contiguous logicalPageId */
    id_t firstValidPhys = physicalPageId;
    id_t firstLogical = maxLogicalPageId;
    id_t maxPhysicalPageId = firstValidPhys;
    if (firstValidPhys + 1 < state->numDataPages) {
        id_t lo = firstValidPhys + 1;
        id_t hi = state->numDataPages - 1;
        while (lo <= hi) {
            id_t mid = lo + (hi - lo) / 2;
            if (readPage(state, mid) == 0) {
                memcpy(&logicalPageId, buffer, sizeof(id_t));
                numRecords = EMBEDDB_GET_COUNT(buffer);
                id_t expectedLogical = firstLogical + (mid - firstValidPhys);
                if (logicalPageId == expectedLogical &&
                    logicalPageId % state->numDataPages == mid &&
                    numRecords > 0 && numRecords <= state->maxRecordsPerPage) {
                    maxPhysicalPageId = mid;
                    maxLogicalPageId = logicalPageId;
                    updateMaximumError(state, buffer);
                    lo = mid + 1;
                    continue;
                }
            }
            if (mid == 0) {
                break;
            }
            hi = mid - 1;
        }
    }

    physicalPageId = maxPhysicalPageId + 1;
    count = physicalPageId;
    int8_t afterMaxRes = (physicalPageId < state->numDataPages) ? readPage(state, physicalPageId) : -1;

    /*
     * Now find the physical page with the smallest key that is still valid.
     * Default when not wrapped is firstValidPhys (0 normally, >0 if leading blocks were pruned).
     */
    id_t physicalPageIDOfSmallestData = firstValidPhys;

    /* check if wrapped data exists past the current block boundary (O(log B) scan past pruned blocks) */
    if (afterMaxRes != -1 && firstLogical >= state->numDataPages && count < state->numDataPages) {
        id_t pagesToBlockBoundary = blockSize - (count % blockSize);
        id_t startPhys = (physicalPageId + pagesToBlockBoundary) % state->numDataPages;
        id_t candBlocks = ((firstValidPhys + state->numDataPages - startPhys) % state->numDataPages) / blockSize;
        if (candBlocks > 0) {
            id_t lo = 0;
            id_t hi = candBlocks - 1;
            while (lo <= hi) {
                id_t mid = lo + (hi - lo) / 2;
                id_t candPhys = (startPhys + mid * blockSize) % state->numDataPages;
                int8_t candRes = readPage(state, candPhys);
                if (candRes == 0) {
                    memcpy(&logicalPageId, buffer, sizeof(id_t));
                    numRecords = EMBEDDB_GET_COUNT(buffer);
                    validData = (logicalPageId % state->numDataPages == candPhys) &&
                                (numRecords > 0 && numRecords <= state->maxRecordsPerPage) &&
                                (logicalPageId < firstLogical);
                    if (validData) {
                        physicalPageIDOfSmallestData = candPhys;
                        if (mid == 0) {
                            break;
                        }
                        hi = mid - 1;
                        continue;
                    }
                }
                lo = mid + 1;
            }
        }
    }

    state->nextDataPageId = maxLogicalPageId + 1;
    if (readPage(state, physicalPageIDOfSmallestData) != 0) {
        return EMBEDDB_ERR_IO;
    }
    memcpy(&(state->minDataPageId), buffer, sizeof(id_t));
    state->numAvailDataPages = state->numDataPages + state->minDataPageId - maxLogicalPageId - 1;

    /* Put largest key back into the buffer and populate cached metadata */
    if (readPage(state, (state->nextDataPageId - 1) % state->numDataPages) == 0) {
        count_t lastCount = EMBEDDB_GET_COUNT(buffer);
        if (lastCount > 0) {
            memcpy(state->lastKey, embedDBGetMaxKey(state, buffer), state->keySize);
            state->hasLastKey = 1;
        }
        if (lastCount < state->maxRecordsPerPage) {
            state->hasPartialFlushes = 1;
        }
        id_t diskPages = state->nextDataPageId - state->minDataPageId;
        state->totalRecords = (diskPages > 0)
                                  ? ((uint64_t)(diskPages - 1U) * (uint64_t)state->maxRecordsPerPage + (uint64_t)lastCount)
                                  : 0ULL;
    }

    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        embedDBInitSplineFromFile(state);
    }

    return 0;
}

int8_t embedDBInitDataFromFileWithRecordLevelConsistency(embedDBState *state) {
    id_t logicalPageId = 0;
    id_t maxLogicalPageId = 0;
    id_t physicalPageId = 0;
    uint32_t count = 0;
    count_t blockSize = state->eraseSizeInPages;
    bool validData = false;
    bool hasPermanentData = false;
    void *buffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;

    /* Scan block boundaries until finding the first valid permanent data block */
    count_t numRecords = 0;
    int8_t readRes = readPage(state, physicalPageId);
    while (readRes != -1 && physicalPageId < state->numDataPages) {
        if (readRes == 0) {
            memcpy(&logicalPageId, buffer, sizeof(id_t));
            validData = (logicalPageId % state->numDataPages == count);
            numRecords = EMBEDDB_GET_COUNT(buffer);
            if (validData && numRecords > 0 && numRecords <= state->maxRecordsPerPage) {
                hasPermanentData = true;
                maxLogicalPageId = logicalPageId;
                updateMaximumError(state, buffer);
                break;
            }
        }
        physicalPageId += blockSize;
        count += blockSize;
        if (physicalPageId >= state->numDataPages) {
            break;
        }
        readRes = readPage(state, physicalPageId);
    }

    id_t firstValidPhys = physicalPageId;
    id_t firstLogical = 0;
    if (hasPermanentData) {
        /* O(log N) binary search over [firstValidPhys + 1, numDataPages - 1] for highest contiguous logicalPageId */
        firstLogical = maxLogicalPageId;
        id_t maxPhysicalPageId = firstValidPhys;
        if (firstValidPhys + 1 < state->numDataPages) {
            id_t lo = firstValidPhys + 1;
            id_t hi = state->numDataPages - 1;
            while (lo <= hi) {
                id_t mid = lo + (hi - lo) / 2;
                if (readPage(state, mid) == 0) {
                    memcpy(&logicalPageId, buffer, sizeof(id_t));
                    numRecords = EMBEDDB_GET_COUNT(buffer);
                    id_t expectedLogical = firstLogical + (mid - firstValidPhys);
                    if (logicalPageId == expectedLogical &&
                        logicalPageId % state->numDataPages == mid &&
                        numRecords > 0 && numRecords <= state->maxRecordsPerPage) {
                        maxPhysicalPageId = mid;
                        maxLogicalPageId = logicalPageId;
                        updateMaximumError(state, buffer);
                        lo = mid + 1;
                        continue;
                    }
                }
                if (mid == 0) {
                    break;
                }
                hi = mid - 1;
            }
        }
        physicalPageId = maxPhysicalPageId + 1;
        count = physicalPageId;
    } else {
        /* Case where there are no permanent pages written, but we may still have record-level consistency records in block 1 */
        firstValidPhys = 0;
        count = 0;
        physicalPageId = 0;
    }

    /* find where the next block boundary is */
    id_t pagesToBlockBoundary = blockSize - (count % blockSize);
    /* if we are on a block-boundary, we erase the next block in case the erase failed and then skip to the start of the next block */
    if (pagesToBlockBoundary == blockSize) {
        id_t eraseStart = count % state->numDataPages;
        int8_t eraseSuccess = state->fileInterface->erase(eraseStart, eraseStart + blockSize, state->pageSize, state->dataFile);
        if (!eraseSuccess) {
#ifdef PRINT_ERRORS
            printf("Error: Unable to erase data page during recovery!\n");
#endif
            return -1;
        }
        invalidate_data_cache_range(state, eraseStart, blockSize);
    }

    /* go to the next block boundary */
    physicalPageId = (physicalPageId + pagesToBlockBoundary) % state->numDataPages;
    state->rlcPhysicalStartingPage = physicalPageId;
    state->nextRLCPhysicalPageLocation = physicalPageId;

    /* record-level consistency recovery algorithm (skips CRC-corrupted torn-write pages cleanly) */
    uint32_t numPagesRead = 0;
    uint32_t numPagesToRead = blockSize * 2;
    uint32_t rlcMaxLogicalPageNumber = UINT32_MAX;
    uint32_t rlcMaxRecordCount = UINT32_MAX;
    uint32_t rlcMaxPage = UINT32_MAX;
    while (numPagesRead < numPagesToRead) {
        int8_t rlcReadRes = readPage(state, physicalPageId);
        if (rlcReadRes == -1) {
            break;
        }
        if (rlcReadRes == 0) {
            memcpy(&logicalPageId, buffer, sizeof(id_t));
            if (logicalPageId == maxLogicalPageId + 1 || (logicalPageId == 0 && !hasPermanentData)) {
                uint32_t rlcNumRecords = EMBEDDB_GET_COUNT(buffer);
                if (rlcNumRecords > 0 && rlcNumRecords <= state->maxRecordsPerPage &&
                    (rlcMaxRecordCount == UINT32_MAX || rlcNumRecords > rlcMaxRecordCount)) {
                    rlcMaxRecordCount = rlcNumRecords;
                    rlcMaxLogicalPageNumber = logicalPageId;
                    rlcMaxPage = numPagesRead;
                }
            }
        }
        physicalPageId = (physicalPageId + 1) % state->numDataPages;
        numPagesRead++;
    }

    /* need to find large record-level consistency page to place back into the buffer and erase either one or both RLC blocks */
    uint32_t eraseStartingPage = 0;
    uint32_t eraseEndingPage = 0;
    uint32_t numBlocksToErase = 0;
    if (rlcMaxLogicalPageNumber == UINT32_MAX) {
        eraseStartingPage = state->rlcPhysicalStartingPage % state->numDataPages;
        numBlocksToErase = 2;
    } else {
        state->nextRLCPhysicalPageLocation = (state->rlcPhysicalStartingPage + rlcMaxPage + 1) % state->numDataPages;
        /* need to read the max page into read buffer again so we can copy into the write buffer */
        int8_t readSuccess = readPage(state, (state->rlcPhysicalStartingPage + rlcMaxPage) % state->numDataPages);
        if (readSuccess != 0) {
#ifdef PRINT_ERRORS
            printf("Error: Can't read page in data file that was previously read!\n");
#endif
            return -1;
        }
        memcpy(state->buffer, buffer, state->pageSize);
        eraseStartingPage = (state->rlcPhysicalStartingPage + (rlcMaxPage < blockSize ? blockSize : 0)) % state->numDataPages;
        numBlocksToErase = 1;
    }

    for (uint32_t j = 0; j < numBlocksToErase; j++) {
        eraseEndingPage = eraseStartingPage + blockSize;
        int8_t eraseSuccess = state->fileInterface->erase(eraseStartingPage, eraseEndingPage, state->pageSize, state->dataFile);
        if (!eraseSuccess) {
#ifdef PRINT_ERRORS
            printf("Error: Unable to erase pages in data file!\n");
#endif
            return -1;
        }
        invalidate_data_cache_range(state, eraseStartingPage, blockSize);
        eraseStartingPage = eraseEndingPage % state->numDataPages;
    }

    /* if we don't have any permanent data, update metadata from write buffer if RLC recovered records */
    if (!hasPermanentData) {
        count_t wbCount = EMBEDDB_GET_COUNT(state->buffer);
        if (wbCount > 0) {
            memcpy(state->lastKey, embedDBGetMaxKey(state, state->buffer), state->keySize);
            state->hasLastKey = 1;
            state->totalRecords = wbCount;
        }
        return 0;
    }

    /* Now check if we have wrapped after the record level consistency (O(log B) scan past pruned blocks). */
    id_t physicalPageIDOfSmallestData = firstValidPhys;

    if (firstLogical >= state->numDataPages) {
        id_t startPhys = (state->rlcPhysicalStartingPage + 2 * blockSize) % state->numDataPages;
        id_t candBlocks = ((firstValidPhys + state->numDataPages - startPhys) % state->numDataPages) / blockSize;
        if (candBlocks > 0) {
            id_t lo = 0;
            id_t hi = candBlocks - 1;
            while (lo <= hi) {
                id_t mid = lo + (hi - lo) / 2;
                id_t candPhys = (startPhys + mid * blockSize) % state->numDataPages;
                int8_t readSuccess = readPage(state, candPhys);
                if (readSuccess == 0) {
                    memcpy(&logicalPageId, buffer, sizeof(id_t));
                    numRecords = EMBEDDB_GET_COUNT(buffer);
                    validData = (logicalPageId % state->numDataPages == candPhys) &&
                                (numRecords > 0 && numRecords <= state->maxRecordsPerPage) &&
                                (logicalPageId < firstLogical);
                    if (validData) {
                        physicalPageIDOfSmallestData = candPhys;
                        if (mid == 0) {
                            break;
                        }
                        hi = mid - 1;
                        continue;
                    }
                }
                lo = mid + 1;
            }
        }
    }

    state->nextDataPageId = maxLogicalPageId + 1;
    if (readPage(state, physicalPageIDOfSmallestData) != 0) {
        return EMBEDDB_ERR_IO;
    }
    memcpy(&(state->minDataPageId), buffer, sizeof(id_t));
    state->numAvailDataPages = state->numDataPages + state->minDataPageId - maxLogicalPageId - 1 - (2 * blockSize);

    /* Put largest key back into the buffer and populate cached metadata */
    count_t lastDiskCount = 0;
    if (readPage(state, (state->nextDataPageId - 1) % state->numDataPages) == 0) {
        lastDiskCount = EMBEDDB_GET_COUNT(buffer);
        if (lastDiskCount > 0) {
            memcpy(state->lastKey, embedDBGetMaxKey(state, buffer), state->keySize);
            state->hasLastKey = 1;
        }
        if (lastDiskCount < state->maxRecordsPerPage) {
            state->hasPartialFlushes = 1;
        }
    }
    count_t wbCount = EMBEDDB_GET_COUNT(state->buffer);
    if (wbCount > 0) {
        memcpy(state->lastKey, embedDBGetMaxKey(state, state->buffer), state->keySize);
        state->hasLastKey = 1;
    }
    id_t diskPages = state->nextDataPageId - state->minDataPageId;
    state->totalRecords = ((diskPages > 0)
                               ? ((uint64_t)(diskPages - 1U) * (uint64_t)state->maxRecordsPerPage + (uint64_t)lastDiskCount)
                               : 0ULL) +
                          (uint64_t)wbCount;

    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        embedDBInitSplineFromFile(state);
    }

    return 0;
}

void embedDBInitSplineFromFile(embedDBState *state) {
    void *buffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;
    id_t numberOfPagesToRead = state->nextDataPageId - state->minDataPageId;
    if (numberOfPagesToRead == 0) {
        return;
    }

    /* Sample at most numSplinePoints equidistant pages for O(1)-bounded startup */
    id_t step = 1;
    if (state->numSplinePoints > 1 && numberOfPagesToRead > state->numSplinePoints) {
        step = (numberOfPagesToRead - 1) / (state->numSplinePoints - 1);
        if (step == 0) {
            step = 1;
        }
    }

    id_t lastAddedPage = UINT32_MAX;
    for (id_t offset = 0; offset < numberOfPagesToRead; offset += step) {
        id_t pageNum = state->minDataPageId + offset;
        if (readPage(state, pageNum % state->numDataPages) == 0) {
            if (EMBEDDB_GET_COUNT(buffer) < state->maxRecordsPerPage) {
                state->hasPartialFlushes = 1;
            }
            splineAdd(state->spl, embedDBGetMinKey(state, buffer), pageNum);
            lastAddedPage = pageNum;
        }
    }

    id_t lastPage = state->nextDataPageId - 1;
    if (lastAddedPage != lastPage && readPage(state, lastPage % state->numDataPages) == 0) {
        splineAdd(state->spl, embedDBGetMinKey(state, buffer), lastPage);
    }
}

int8_t embedDBInitIndex(embedDBState *state) {
    /* Setup index file. */

    /* 4 for id, 2 for count, 2 unused, 4 for minKey (pageId), 4 for maxKey (pageId) */
    state->maxIdxRecordsPerPage = (state->pageSize - 16) / state->bitmapSize;

    /* Allocate third page of buffer as index output page */
    initBufferPage(state, EMBEDDB_INDEX_WRITE_BUFFER);

    /* Add page id to minimum value spot in page */
    void *buf = (int8_t *)state->buffer + state->pageSize * (EMBEDDB_INDEX_WRITE_BUFFER);
    id_t *ptr = ((id_t *)((int8_t *)buf + 8));
    *ptr = state->nextDataPageId;

    state->nextIdxPageId = 0;
    state->numAvailIndexPages = state->numIndexPages;
    state->minIndexPageId = 0;

    if (state->numIndexPages < state->eraseSizeInPages * 2) {
#ifdef PRINT_ERRORS
        printf("ERROR: Minimum index space is two erase blocks\n");
#endif
        return -1;
    }

    if (state->numIndexPages % state->eraseSizeInPages != 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: Ensure index space is a multiple of erase block size\n");
#endif
        return -1;
    }

    if (state->indexFile == NULL) {
#ifdef PRINT_ERRORS
        printf("ERROR: No index file provided!\n");
#endif
        return -1;
    }

    if (!EMBEDDB_RESETING_DATA(state->parameters)) {
        int8_t openStatus = state->fileInterface->open(state->indexFile, EMBEDDB_FILE_MODE_R_PLUS_B);
        if (openStatus) {
            return embedDBInitIndexFromFile(state);
        }
    }

    int8_t openStatus = state->fileInterface->open(state->indexFile, EMBEDDB_FILE_MODE_W_PLUS_B);
    if (!openStatus) {
#ifdef PRINT_ERRORS
        printf("Error: Can't open index file!\n");
#endif
        return -1;
    }

    return 0;
}

int8_t embedDBInitIndexFromFile(embedDBState *state) {
    id_t logicalIndexPageId = 0;
    id_t maxLogicalIndexPageId = 0;
    id_t physicalIndexPageId = 0;

    /* This will become zero if there is no more to read */
    int8_t moreToRead = !(readIndexPage(state, physicalIndexPageId));

    bool haveWrappedInMemory = false;
    id_t count = 0;
    void *buffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_INDEX_READ_BUFFER;

    while (moreToRead && count < state->numIndexPages) {
        memcpy(&logicalIndexPageId, buffer, sizeof(id_t));
        if (count == 0 || logicalIndexPageId == maxLogicalIndexPageId + 1) {
            maxLogicalIndexPageId = logicalIndexPageId;
            physicalIndexPageId++;
            moreToRead = !(readIndexPage(state, physicalIndexPageId));
            count++;
        } else {
            haveWrappedInMemory = logicalIndexPageId == maxLogicalIndexPageId - state->numIndexPages + 1;
            break;
        }
    }

    if (count == 0)
        return 0;

    state->nextIdxPageId = maxLogicalIndexPageId + 1;
    id_t physicalPageIDOfSmallestData = 0;
    if (haveWrappedInMemory) {
        physicalPageIDOfSmallestData = logicalIndexPageId % state->numIndexPages;
    }
    readIndexPage(state, physicalPageIDOfSmallestData);
    memcpy(&(state->minIndexPageId), buffer, sizeof(id_t));
    state->numAvailIndexPages = state->numIndexPages + state->minIndexPageId - maxLogicalIndexPageId - 1;

    return 0;
}

int8_t embedDBInitVarData(embedDBState *state) {
    // Initialize variable data output buffer
    initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));

    state->variableDataHeaderSize = state->keySize + sizeof(id_t);
    state->currentVarLoc = state->variableDataHeaderSize;
    state->minVarRecordId = UINT64_MAX;
    state->numAvailVarPages = state->numVarPages;
    state->nextVarPageId = 0;

    if (!EMBEDDB_RESETING_DATA(state->parameters) && (state->nextDataPageId > 0 || EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters))) {
        int8_t openResult = state->fileInterface->open(state->varFile, EMBEDDB_FILE_MODE_R_PLUS_B);
        if (openResult) {
            return embedDBInitVarDataFromFile(state);
        }
    }

    int8_t openResult = state->fileInterface->open(state->varFile, EMBEDDB_FILE_MODE_W_PLUS_B);
    if (!openResult) {
#ifdef PRINT_ERRORS
        printf("Error: Can't open variable data file!\n");
#endif
        return -1;
    }

    return 0;
}

int8_t embedDBInitVarDataFromFile(embedDBState *state) {
    id_t logicalVariablePageId = 0;
    id_t maxLogicalVariablePageId = 0;
    id_t physicalVariablePageId = 0;
    id_t count = 0;
    count_t blockSize = state->eraseSizeInPages;
    bool validData = false;
    bool hasData = false;
    void *buffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_READ_BUFFER(state->parameters);

    /* This will equal 0 if there are no pages to read */
    int8_t moreToRead = !(readVariablePage(state, physicalVariablePageId));

    /* this handles the case where the first page may have been erased, so has junk data and we actually need to start from the second page */
    uint32_t i = 0;
    while (moreToRead && i < 2) {
        memcpy(&logicalVariablePageId, buffer, sizeof(id_t));
        validData = logicalVariablePageId % state->numVarPages == count;
        if (validData) {
            uint64_t largestVarRecordId = 0;
            /* Fetch the largest key value for which we have data on this page */
            memcpy(&largestVarRecordId, (int8_t *)buffer + sizeof(id_t), state->keySize);
            /*
             * Since 0 is a valid first page and a valid record key, we may have a case where this data is valid.
             * So we go to the next page to check if it is valid as well.
             */
            if (logicalVariablePageId != 0 || largestVarRecordId != 0) {
                i = 2;
                hasData = true;
                maxLogicalVariablePageId = logicalVariablePageId;
            }
            physicalVariablePageId++;
            count++;
        } else {
            id_t pagesToBlockBoundary = blockSize - (count % blockSize);
            physicalVariablePageId += pagesToBlockBoundary;
            count += pagesToBlockBoundary;
            i++;
        }
        moreToRead = !(readVariablePage(state, physicalVariablePageId));
    }

    /* if we have no valid data, we just have an empty file can can start from the scratch */
    if (!hasData)
        return 0;

    while (moreToRead && count < state->numVarPages) {
        memcpy(&logicalVariablePageId, buffer, sizeof(id_t));
        validData = logicalVariablePageId % state->numVarPages == count;
        if (validData && logicalVariablePageId == maxLogicalVariablePageId + 1) {
            maxLogicalVariablePageId = logicalVariablePageId;
            physicalVariablePageId++;
            moreToRead = !(readVariablePage(state, physicalVariablePageId));
            count++;
        } else {
            break;
        }
    }

    /*
     * Now we need to find where the page with the smallest key that is still valid.
     * The default case is we have not wrapped and the page number for the physical page with the smallest key is 0.
     */
    id_t physicalPageIDOfSmallestData = 0;

    /* check if data exists at this location */
    if (moreToRead && count < state->numVarPages) {
        /* find where the next block boundary is */
        id_t pagesToBlockBoundary = blockSize - (count % blockSize);

        /* go to the next block boundary */
        physicalVariablePageId = (physicalVariablePageId + pagesToBlockBoundary) % state->numVarPages;
        moreToRead = !(readVariablePage(state, physicalVariablePageId));

        /* there should have been more to read because the file should not be empty at this point if it was not empty at the previous block */
        if (!moreToRead) {
            return -1;
        }

        /* check if data is valid or if it is junk */
        memcpy(&logicalVariablePageId, buffer, sizeof(id_t));
        validData = logicalVariablePageId % state->numVarPages == physicalVariablePageId;

        /* this means we have wrapped and our start is actually here */
        if (validData) {
            physicalPageIDOfSmallestData = physicalVariablePageId;
        }
    }

    state->nextVarPageId = maxLogicalVariablePageId + 1;
    id_t minVarPageId = 0;
    int8_t readResult = readVariablePage(state, physicalPageIDOfSmallestData);
    if (readResult != 0) {
#ifdef PRINT_ERRORS
        printf("Error reading variable page with smallest data. \n");
#endif
        return -1;
    }

    memcpy(&minVarPageId, buffer, sizeof(id_t));

    /* If the smallest varPageId is 0, nothing was ever overwritten, so we have all the data */
    if (minVarPageId == 0) {
        void *dataBuffer;
        /* Using record level consistency where nothing was written to permanent storage yet but  */
        if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters) && state->nextDataPageId == 0) {
            /* check the buffer for records  */
            dataBuffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_WRITE_BUFFER;
        } else {
            /* read page with smallest data we still have */
            dataBuffer = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;
            readResult = readPage(state, state->minDataPageId % state->numDataPages);
            if (readResult != 0) {
#ifdef PRINT_ERRORS
                printf("Error reading page in data file when recovering variable data. \n");
#endif
                return -1;
            }
        }

        /* Get smallest key from page and put it into the minVarRecordId */
        uint64_t minKey = 0;
        memcpy(&minKey, embedDBGetMinKey(state, dataBuffer), state->keySize);
        state->minVarRecordId = minKey;
    } else {
        /* We lose some records, but know for sure we have all records larger than this*/
        memcpy(&(state->minVarRecordId), (int8_t *)buffer + sizeof(id_t), state->keySize);
        state->minVarRecordId++;
    }

    state->numAvailVarPages = state->numVarPages + minVarPageId - maxLogicalVariablePageId - 1;
    state->currentVarLoc = state->nextVarPageId % state->numVarPages * state->pageSize + state->variableDataHeaderSize;

    return 0;
}

/**
 * @brief   Prints the initialization stats of the given embedDB state
 * @param   state   embedDB state structure
 */
void embedDBPrintInit(embedDBState *state) {
#ifndef EMBEDDB_NO_STDIO
    printf("EmbedDB State Initialization Stats:\n");
    printf("Buffer size: %d  Page size: %u\n", (int)state->bufferSizeInBlocks, (unsigned)state->pageSize);
    printf("Key size: %u Data size: %u %sRecord size: %u\n", (unsigned)state->keySize, (unsigned)state->dataSize,
           EMBEDDB_USING_VDATA(state->parameters) ? "Variable data pointer size: 4 " : "", (unsigned)state->recordSize);
    printf("Use index: %d  Max/min: %d Sum: %d Bmap: %d CRC: %d\n",
           EMBEDDB_USING_INDEX(state->parameters), EMBEDDB_USING_MAX_MIN(state->parameters),
           EMBEDDB_USING_SUM(state->parameters), EMBEDDB_USING_BMAP(state->parameters),
           EMBEDDB_USING_CRC(state->parameters));
    printf("Header size: %u  Records per page: %u\n", (unsigned)state->headerSize, (unsigned)state->maxRecordsPerPage);
#else
    (void)state;
#endif
}

/**
 * @brief	Given a state, uses the first and last keys to estimate a slope of keys
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Pointer to in-memory buffer holding node
 * @return	Returns slope estimate float
 */
float embedDBCalculateSlope(embedDBState *state, void *buffer) {
    // simplistic slope calculation where the first two entries are used, should be improved

    uint32_t slopeX1, slopeX2;
    slopeX1 = 0;
    slopeX2 = EMBEDDB_GET_COUNT(buffer) - 1;
    if (EMBEDDB_GET_COUNT(buffer) == 0) slopeX2 = 0;
    if (state->keySize <= 4) {
        uint32_t slopeY1 = 0, slopeY2 = 0;

        // check if both points are the same
        if (slopeX1 == slopeX2) {
            return 1;
        }

        // convert to keys
        memcpy(&slopeY1, ((int8_t *)buffer + state->headerSize + state->recordSize * slopeX1), state->keySize);
        memcpy(&slopeY2, ((int8_t *)buffer + state->headerSize + state->recordSize * slopeX2), state->keySize);

        // return slope of keys
        return (float)(slopeY2 - slopeY1) / (float)(slopeX2 - slopeX1);
    } else {
        uint64_t slopeY1 = 0, slopeY2 = 0;

        // check if both points are the same
        if (slopeX1 == slopeX2) {
            return 1;
        }

        // convert to keys
        memcpy(&slopeY1, ((int8_t *)buffer + state->headerSize + state->recordSize * slopeX1), state->keySize);
        memcpy(&slopeY2, ((int8_t *)buffer + state->headerSize + state->recordSize * slopeX2), state->keySize);

        // return slope of keys
        return (float)(slopeY2 - slopeY1) / (float)(slopeX2 - slopeX1);
    }
}

/**
 * @brief	Returns the maximum error for current page.
 * @param	state	embedDB algorithm state structure
 * @return	Returns max error integer.
 */
int32_t getMaxError(embedDBState *state, void *buffer) {
    count_t recCount = EMBEDDB_GET_COUNT(buffer);
    if (recCount <= 1U) {
        return 0;
    }

    float slope = embedDBCalculateSlope(state, buffer);
    if (slope <= 0.0f) {
        return state->maxRecordsPerPage;
    }

    int32_t maxError = 0;
    if (state->keySize <= 4) {
        uint32_t minKey = 0, currentKey = 0;
        memcpy(&minKey, embedDBGetMinKey(state, buffer), state->keySize);

        for (count_t i = 0; i < recCount; i++) {
            memcpy(&currentKey, ((int8_t *)buffer + state->headerSize + (size_t)state->recordSize * i), state->keySize);
            currentKey = currentKey - minKey;
            float est = (float)currentKey / slope;
            int32_t currentError = (est >= (float)i) ? (int32_t)(est - (float)i) : (int32_t)((float)i - est);
            if (currentError > maxError) {
                maxError = currentError;
            }
        }
    } else {
        uint64_t currentKey = 0, minKey = 0;
        memcpy(&minKey, embedDBGetMinKey(state, buffer), state->keySize);

        for (count_t i = 0; i < recCount; i++) {
            memcpy(&currentKey, ((int8_t *)buffer + state->headerSize + (size_t)state->recordSize * i), state->keySize);
            currentKey = currentKey - minKey;
            float est = (float)currentKey / slope;
            int32_t currentError = (est >= (float)i) ? (int32_t)(est - (float)i) : (int32_t)((float)i - est);
            if (currentError > maxError) {
                maxError = currentError;
            }
        }
    }

    if (maxError > (int32_t)state->maxRecordsPerPage) {
        return (int32_t)state->maxRecordsPerPage;
    }
    return maxError;
}

/**
 * @brief	Adds an entry for the current page into the search structure
 * @param	state	embedDB algorithm state structure
 */
void indexPage(embedDBState *state, uint32_t pageNumber) {
    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        splineAdd(state->spl, embedDBGetMinKey(state, state->buffer), pageNumber);
    }
}

/**
 * @brief   Rebuilds write-buffer header (count, min/max, bitmap) after a failed RLC write.
 *          Uses zero extra stack/heap regardless of headerSize or dataSize.
 */
static void embeddb_rollback_write_buffer(embedDBState *state, count_t prevCount) {
    if (prevCount == 0U) {
        initBufferPage(state, EMBEDDB_DATA_WRITE_BUFFER);
        return;
    }
    int8_t *buf = (int8_t *)state->buffer;
    *((count_t *)(buf + EMBEDDB_COUNT_OFFSET)) = prevCount;

    if (EMBEDDB_USING_MAX_MIN(state->parameters)) {
        void *firstKey = buf + state->headerSize;
        void *lastKey = buf + state->headerSize + (size_t)(prevCount - 1U) * state->recordSize;
        memcpy(EMBEDDB_GET_MIN_KEY(buf, state), firstKey, state->keySize);
        memcpy(EMBEDDB_GET_MAX_KEY(buf, state), lastKey, state->keySize);

        void *firstData = (int8_t *)firstKey + state->keySize;
        void *minDataPtr = EMBEDDB_GET_MIN_DATA(buf, state);
        void *maxDataPtr = EMBEDDB_GET_MAX_DATA(buf, state);
        memcpy(minDataPtr, firstData, state->dataSize);
        memcpy(maxDataPtr, firstData, state->dataSize);
        for (count_t i = 1U; i < prevCount; i++) {
            void *d = buf + state->headerSize + (size_t)i * state->recordSize + state->keySize;
            if (state->compareData(d, minDataPtr) < 0) {
                memcpy(minDataPtr, d, state->dataSize);
            }
            if (state->compareData(d, maxDataPtr) > 0) {
                memcpy(maxDataPtr, d, state->dataSize);
            }
        }
    }

    if (EMBEDDB_USING_BMAP(state->parameters)) {
        char *bm = (char *)EMBEDDB_GET_BITMAP_STATE(buf, state);
        memset(bm, 0, state->bitmapSize);
        for (count_t i = 0U; i < prevCount; i++) {
            void *d = buf + state->headerSize + (size_t)i * state->recordSize + state->keySize;
            state->updateBitmap(d, bm);
        }
    }
}

/**
 * @brief	Puts a given key, data pair into structure (caller holds lock if enabled).
 */
static int8_t embeddb_put_unlocked(embedDBState *state, void *key, void *data) {
    if (state == NULL || key == NULL || data == NULL) {
        return EMBEDDB_ERR_NULL;
    }

    /* O(1) monotonic order check using RAM-cached lastKey (eliminates redundant disk read on count == 0) */
    count_t count = EMBEDDB_GET_COUNT(state->buffer);
    if (state->hasLastKey != 0U) {
        if (state->compareKey(key, state->lastKey) != 1) {
#ifdef PRINT_ERRORS
            printf("Keys must be strictly ascending order. Insert Failed.\n");
#endif
            return EMBEDDB_ERR_ORDER;
        }
    } else if (state->nextDataPageId > state->minDataPageId || count > 0) {
        void *previousKey = NULL;
        if (count == 0) {
            if (readPage(state, (state->nextDataPageId - 1) % state->numDataPages) != 0) {
                return EMBEDDB_ERR_IO;
            }
            void *prevBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;
            count_t prevCount = EMBEDDB_GET_COUNT(prevBuf);
            if (prevCount > 0) {
                previousKey = (int8_t *)prevBuf + (size_t)state->recordSize * (prevCount - 1U) + state->headerSize;
            }
        } else {
            previousKey = (int8_t *)state->buffer + (size_t)state->recordSize * (count - 1U) + state->headerSize;
        }
        if (previousKey != NULL && state->compareKey(key, previousKey) != 1) {
#ifdef PRINT_ERRORS
            printf("Keys must be strictly ascending order. Insert Failed.\n");
#endif
            return EMBEDDB_ERR_ORDER;
        }
    }

    /* Write current page if full */
    bool wrotePage = false;
    if (count >= state->maxRecordsPerPage) {
        // As the first buffer is the data write buffer, no manipulation is required
        id_t pageNum = writePage(state, state->buffer);
        if (pageNum == EMBEDDB_INVALID_PAGE_ID) {
            return EMBEDDB_ERR_IO;
        }

        indexPage(state, pageNum);

        /* Save record in index file */
        if (state->indexFile != NULL) {
            void *buf = (int8_t *)state->buffer + state->pageSize * (EMBEDDB_INDEX_WRITE_BUFFER);
            count_t idxcount = EMBEDDB_GET_COUNT(buf);
            if (idxcount >= state->maxIdxRecordsPerPage) {
                /* Save index page */
                if (writeIndexPage(state, buf) == EMBEDDB_INVALID_PAGE_ID) {
                    return EMBEDDB_ERR_IO;
                }

                idxcount = 0;
                initBufferPage(state, EMBEDDB_INDEX_WRITE_BUFFER);

                /* Add page id to minimum value spot in page */
                id_t *ptr = (id_t *)((int8_t *)buf + 8);
                *ptr = pageNum;
            }

            EMBEDDB_INC_COUNT(buf);

            /* Copy record onto index page */
            void *bm = EMBEDDB_GET_BITMAP_STATE(state->buffer, state);
            memcpy((void *)((int8_t *)buf + EMBEDDB_IDX_HEADER_SIZE + (size_t)state->bitmapSize * idxcount), bm, state->bitmapSize);
        }

        updateMaximumError(state, state->buffer);

        count = 0;
        initBufferPage(state, 0);
        wrotePage = true;
    }

    /* Shift RLC blocks BEFORE mutating the new write buffer so I/O error leaves buffer untouched */
    if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters) &&
        wrotePage && state->nextDataPageId % state->eraseSizeInPages == 0) {
        if (shiftRecordLevelConsistencyBlocks(state) != 0) {
            return EMBEDDB_ERR_IO;
        }
    }

    count_t prevCount = count;

    /* Copy record onto page */
    memcpy((int8_t *)state->buffer + (state->recordSize * count) + state->headerSize, key, state->keySize);
    memcpy((int8_t *)state->buffer + (state->recordSize * count) + state->headerSize + state->keySize, data, state->dataSize);

    /* Copy variable data offset if using variable data*/
    if (EMBEDDB_USING_VDATA(state->parameters)) {
        uint32_t dataLocation;
        if (state->recordHasVarData) {
            dataLocation = state->currentVarLoc % (state->numVarPages * state->pageSize);
        } else {
            dataLocation = EMBEDDB_NO_VAR_DATA;
        }
        memcpy((int8_t *)state->buffer + (state->recordSize * count) + state->headerSize + state->keySize + state->dataSize, &dataLocation, sizeof(uint32_t));
    }

    /* Update count */
    EMBEDDB_INC_COUNT(state->buffer);

    if (EMBEDDB_USING_MAX_MIN(state->parameters)) {
        /* Update MIN/MAX */
        void *ptr;
        if (count != 0) {
            /* Since keys are inserted in ascending order, every insert will
             * update max. Min will never change after first record. */
            ptr = EMBEDDB_GET_MAX_KEY(state->buffer, state);
            memcpy(ptr, key, state->keySize);

            ptr = EMBEDDB_GET_MIN_DATA(state->buffer, state);
            if (state->compareData(data, ptr) < 0)
                memcpy(ptr, data, state->dataSize);
            ptr = EMBEDDB_GET_MAX_DATA(state->buffer, state);
            if (state->compareData(data, ptr) > 0)
                memcpy(ptr, data, state->dataSize);
        } else {
            /* First record inserted */
            ptr = EMBEDDB_GET_MIN_KEY(state->buffer, state);
            memcpy(ptr, key, state->keySize);
            ptr = EMBEDDB_GET_MAX_KEY(state->buffer, state);
            memcpy(ptr, key, state->keySize);

            ptr = EMBEDDB_GET_MIN_DATA(state->buffer, state);
            memcpy(ptr, data, state->dataSize);
            ptr = EMBEDDB_GET_MAX_DATA(state->buffer, state);
            memcpy(ptr, data, state->dataSize);
        }
    }

    if (EMBEDDB_USING_BMAP(state->parameters)) {
        /* Update bitmap */
        char *bm = (char *)EMBEDDB_GET_BITMAP_STATE(state->buffer, state);
        state->updateBitmap(data, bm);
    }

    /* If using record level consistency, immediately write the updated page to storage */
    if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) {
        int8_t tmpRes = writeTemporaryPage(state, state->buffer);
        if (tmpRes != 0) {
            embeddb_rollback_write_buffer(state, prevCount);
            return tmpRes;
        }
        memcpy(state->lastKey, key, state->keySize);
        state->hasLastKey = 1;
        state->totalRecords++;
        return 0;
    }

    memcpy(state->lastKey, key, state->keySize);
    state->hasLastKey = 1;
    state->totalRecords++;

    if (state->onInsert != NULL) {
        state->onInsert(state, key, data);
    }
#ifndef EMBEDDB_DISABLE_ACTIVE_RULES
    else if (state->rules != NULL && state->rules[0] != NULL) {
        executeRules(state, key, data);
    }
#endif

    return 0;
}

int8_t embedDBPut(embedDBState *state, void *key, void *data) {
    if (state == NULL || key == NULL || data == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_put_unlocked(state, key, data);
    embeddb_lock_release(state);
    return res;
}

int8_t shiftRecordLevelConsistencyBlocks(embedDBState *state) {
    /* erase the record-level consistency blocks */

    /* TODO: Likely an optimisation here where we don't always need to erase the second block, but that will make this algorithm more complicated and the savings could be minimal */
    uint32_t numRecordLevelConsistencyPages = state->eraseSizeInPages * 2;
    uint32_t eraseStartingPage = state->rlcPhysicalStartingPage;
    uint32_t eraseEndingPage = 0;

    /* if we have wrapped, we need to erase an additional block as the block we are shifting into is not empty */
    bool haveWrapped = (state->minDataPageId % state->numDataPages) == ((state->rlcPhysicalStartingPage + numRecordLevelConsistencyPages) % state->numDataPages);
    uint64_t wrappedErasedRecs = 0;
    if (haveWrapped) {
        id_t wrappedPhys = state->minDataPageId % state->numDataPages;
        wrappedErasedRecs = embeddb_count_block_records(state, wrappedPhys);
    }
    uint32_t numBlocksToErase = haveWrapped ? 2 : 3;

    /* Erase pages to make space for new data */
    for (size_t i = 0; i < numBlocksToErase; i++) {
        eraseEndingPage = eraseStartingPage + state->eraseSizeInPages;
        int8_t eraseSuccess = state->fileInterface->erase(eraseStartingPage, eraseEndingPage, state->pageSize, state->dataFile);
        if (!eraseSuccess) {
#ifdef PRINT_ERRORS
            printf("Error: Unable to erase pages in data file when shifting record level consistency blocks!\n");
#endif
            return -1;
        }
        invalidate_data_cache_range(state, eraseStartingPage, state->eraseSizeInPages);
        eraseStartingPage = eraseEndingPage % state->numDataPages;
    }

    /* shift min data page if needed */
    if (haveWrapped) {
        /* Flag the pages as usable to EmbedDB */
        state->numAvailDataPages += state->eraseSizeInPages;
        state->minDataPageId += state->eraseSizeInPages;
        state->totalRecords = (state->totalRecords > wrappedErasedRecs) ? (state->totalRecords - wrappedErasedRecs) : 0ULL;

        /* remove any spline points related to these pages */
        if (!EMBEDDB_DISABLED_SPLINE_CLEAN(state->parameters) && state->spl != NULL) {
            cleanSpline(state, state->minDataPageId);
        }
    }

    /* shift record-level consistency blocks */
    state->rlcPhysicalStartingPage = (state->rlcPhysicalStartingPage + state->eraseSizeInPages) % state->numDataPages;
    state->nextRLCPhysicalPageLocation = state->rlcPhysicalStartingPage;

    return 0;
}

void updateMaximumError(embedDBState *state, void *buffer) {
    // Calculate error within the page
    int32_t maxError = getMaxError(state, buffer);
    if (state->maxError < maxError) {
        state->maxError = maxError;
    }
}

/**
 * @brief	Puts the given key, data, and variable length data into the structure.
 * @param	state			embedDB algorithm state structure
 * @param	key				Key for record
 * @param	data			Data for record
 * @param	variableData	Variable length data for record
 * @param	length			Length of the variable length data in bytes
 * @return	Return 0 if success. Non-zero value if error.
 */
int8_t embedDBPutVar(embedDBState *state, void *key, void *data, void *variableData, uint32_t length) {
    if (state == NULL || key == NULL || data == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (!EMBEDDB_USING_VDATA(state->parameters)) {
#ifdef PRINT_ERRORS
        printf("Error: Can't insert variable data because it is not enabled\n");
#endif
        return -1;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }

    // Insert their data

    /*
     * Check that there is enough space remaining in this page to start the insert of the variable
     * data here and if the data page will be written in embedDBGet
     */
    void *buf = (int8_t *)state->buffer + state->pageSize * (EMBEDDB_VAR_WRITE_BUFFER(state->parameters));
    if (state->currentVarLoc % state->pageSize > (uint32_t)(state->pageSize - 4U) ||
        (!(EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) && EMBEDDB_GET_COUNT(state->buffer) >= state->maxRecordsPerPage)) {
        if (writeVariablePage(state, buf) == EMBEDDB_INVALID_PAGE_ID) {
            embeddb_lock_release(state);
            return EMBEDDB_ERR_IO;
        }
        initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));
        // Move data writing location to the beginning of the next page, leaving the room for the header
        state->currentVarLoc += state->pageSize - state->currentVarLoc % state->pageSize + state->variableDataHeaderSize;
    }

    if (variableData == NULL) {
        // Var data enabled, but not provided
        state->recordHasVarData = 0;
        int8_t rNull = embeddb_put_unlocked(state, key, data);
        embeddb_lock_release(state);
        return rNull;
    }

    // Perform the regular insert
    state->recordHasVarData = 1;
    int8_t r;
    if ((r = embeddb_put_unlocked(state, key, data)) != 0) {
        embeddb_lock_release(state);
        return r;
    }

    if (state->minVarRecordId == UINT64_MAX) {
        memcpy(&state->minVarRecordId, key, state->keySize);
    }

    // Update the header to include the maximum key value stored on this page
    memcpy((int8_t *)buf + sizeof(id_t), key, state->keySize);

    // Write the length of the data item into the buffer
    memcpy((uint8_t *)buf + state->currentVarLoc % state->pageSize, &length, sizeof(uint32_t));
    state->currentVarLoc += 4;

    // Check if we need to write after doing that
    if (state->currentVarLoc % state->pageSize == 0) {
        if (writeVariablePage(state, buf) == EMBEDDB_INVALID_PAGE_ID) {
            embeddb_lock_release(state);
            return EMBEDDB_ERR_IO;
        }
        initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));

        // Update the header to include the maximum key value stored on this page
        memcpy((int8_t *)buf + sizeof(id_t), key, state->keySize);
        state->currentVarLoc += state->variableDataHeaderSize;
    }

    int amtWritten = 0;
    while (length > 0) {
        // Copy data into the buffer. Write the min of the space left in this page and the remaining length of the data
        uint16_t amtToWrite = EMBEDDB_MIN(state->pageSize - state->currentVarLoc % state->pageSize, length);
        memcpy((uint8_t *)buf + (state->currentVarLoc % state->pageSize), (uint8_t *)variableData + amtWritten, amtToWrite);
        length -= amtToWrite;
        amtWritten += amtToWrite;
        state->currentVarLoc += amtToWrite;

        // If we need to write the buffer to file
        if (state->currentVarLoc % state->pageSize == 0) {
            if (writeVariablePage(state, buf) == EMBEDDB_INVALID_PAGE_ID) {
                embeddb_lock_release(state);
                return EMBEDDB_ERR_IO;
            }
            initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));

            // Update the header to include the maximum key value stored on this page and account for page number
            memcpy((int8_t *)buf + sizeof(id_t), key, state->keySize);
            state->currentVarLoc += state->variableDataHeaderSize;
        }
    }

    if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) {
        embedDBFlushVar(state);
    }

    embeddb_lock_release(state);
    return 0;
}

/**
 * @brief	Given a key, estimates the location of the key within the node.
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Pointer to in-memory buffer holding node
 * @param	key		Key for record
 */
int16_t embedDBEstimateKeyLocation(embedDBState *state, void *buffer, void *key) {
    float slope = embedDBCalculateSlope(state, buffer);
    if (slope <= 0.0f) {
        return 0;
    }

    uint64_t minKey = 0, thisKey = 0;
    memcpy(&minKey, embedDBGetMinKey(state, buffer), state->keySize);
    memcpy(&thisKey, key, state->keySize);
    if (thisKey < minKey) {
        return 0;
    }

    float est = (float)(thisKey - minKey) / slope;
    if (est > (float)INT16_MAX) {
        return INT16_MAX;
    }
    return (int16_t)est;
}

/**
 * @brief	Given a key, searches the node for the key. If interior node, returns child record number containing next page id to follow. If leaf node, returns if of first record with that key or (<= key). Returns -1 if key is not found.
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Pointer to in-memory buffer holding node
 * @param	key		Key for record
 * @param	range	1 if range query so return pointer to first record <= key, 0 if exact query so much return first exact match record
 */
id_t embedDBSearchNode(embedDBState *state, void *buffer, void *key, int8_t range) {
    int32_t count = (int32_t)EMBEDDB_GET_COUNT(buffer);
    if (count <= 0) {
        return EMBEDDB_INVALID_PAGE_ID;
    }

    int32_t first = 0;
    int32_t last = count - 1;
    int32_t middle = first + (last - first) / 2;

    while (first <= last) {
        void *mkey = (int8_t *)buffer + state->headerSize + ((size_t)state->recordSize * (size_t)middle);
        int8_t compare = state->compareKey(mkey, key);
        if (compare < 0) {
            first = middle + 1;
        } else if (compare == 0) {
            return (id_t)middle;
        } else {
            last = middle - 1;
        }
        middle = first + (last - first) / 2;
    }
    if (range) {
        return (id_t)middle;
    }
    return EMBEDDB_INVALID_PAGE_ID;
}

/**
 * @brief	Linear search function to be used with an approximate range of pages.
 * 			If the desired key is found, the page containing that record is loaded
 * 			into the passed buffer pointer.
 * @param	state		embedDB algorithm state structure
 * @param 	numReads	Tracks total number of reads for statistics
 * @param	buf			buffer to store page with desired record
 * @param	key			Key for the record to search for
 * @param	pageId		Page id to start search from
 * @param 	low			Lower bound for the page the record could be found on
 * @param 	high		Uper bound for the page the record could be found on
 * @return	Return 0 if success. Non-zero value if error.
 */
int8_t linearSearch(embedDBState *state, void *buf, void *key, int32_t pageId, int32_t low, int32_t high) {
    int32_t physPageId;
    while (1) {
        if (pageId < 0 || pageId > high || pageId < low || low > high ||
            (id_t)pageId < state->minDataPageId || (id_t)pageId >= state->nextDataPageId) {
            return -1;
        }

        /* Move logical page number to physical page id based on location of first data page */
        physPageId = (int32_t)((id_t)pageId % state->numDataPages);

        /* Read page into buffer. If 0 not returned, there was an error */
        if (readPage(state, (id_t)physPageId) != 0) {
            return -1;
        }

        if (state->compareKey(key, embedDBGetMinKey(state, buf)) < 0) { /* Key is less than smallest record in block. */
            high = --pageId;
        } else if (state->compareKey(key, embedDBGetMaxKey(state, buf)) > 0) { /* Key is larger than largest record in block. */
            low = ++pageId;
        } else {
            /* Found correct block */
            return 0;
        }
    }
}

int8_t binarySearch(embedDBState *state, void *buffer, void *key) {
    if (state->nextDataPageId <= state->minDataPageId) {
        return -1;
    }

    uint32_t first = state->minDataPageId;
    uint32_t last = state->nextDataPageId - 1U;
    while (first <= last) {
        uint32_t pageId = first + (last - first) / 2U;

        /* Read page into buffer */
        if (readPage(state, pageId % state->numDataPages) != 0) {
            return -1;
        }

        if (state->compareKey(key, embedDBGetMinKey(state, buffer)) < 0) {
            /* Key is less than smallest record in block. */
            if (pageId == first) {
                return -1;
            }
            last = pageId - 1U;
        } else if (state->compareKey(key, embedDBGetMaxKey(state, buffer)) > 0) {
            /* Key is larger than largest record in block. */
            if (pageId == last) {
                return -1;
            }
            first = pageId + 1U;
        } else {
            /* Found correct block */
            return 0;
        }
    }
    return -1;
}

int8_t splineSearch(embedDBState *state, void *buffer, void *key) {
    /* Spline search */
    uint32_t location, lowbound, highbound;
    splineFind(state->spl, key, state->compareKey, &location, &lowbound, &highbound);

    /* If the spline thinks the data is on a page smaller than the smallest data page we have, we know we don't have the data */
    if (highbound < state->minDataPageId) {
        return -1;
    }

    /* if the spline returns a lowbound lower than than the smallest page we have, we can move the lowbound and location up */
    if (lowbound < state->minDataPageId) {
        lowbound = state->minDataPageId;
        location = (lowbound + highbound) / 2;
    }

    /* Check if the currently cached read-buffer page already covers key (compare logical IDs, guard count > 0) */
    bool cacheHit = false;
    if (state->bufferedPageId != EMBEDDB_INVALID_PAGE_ID && EMBEDDB_GET_COUNT(buffer) > 0U) {
        id_t bufLogical = 0;
        memcpy(&bufLogical, buffer, sizeof(id_t));
        if (bufLogical >= lowbound && bufLogical <= highbound &&
            bufLogical >= state->minDataPageId && bufLogical < state->nextDataPageId &&
            state->compareKey(embedDBGetMinKey(state, buffer), key) <= 0 &&
            state->compareKey(embedDBGetMaxKey(state, buffer), key) >= 0) {
            cacheHit = true;
            state->bufferHits++;
        }
    }
    if (!cacheHit) {
        if (linearSearch(state, buffer, key, location, lowbound, highbound) == -1) {
            return -1;
        }
    }
    return 0;
}

/**
 * @brief	Given a key, searches for data associated with
 *          that key in embedDB buffer using embedDBSearchNode.
 *          Note: Space for data must be already allocated.
 * @param	state	embedDB algorithm state structure
 * @param   buffer  pointer to embedDB buffer
 * @param	key		Key for record
 * @param	data	Pre-allocated memory to copy data for record
 * @return	Return non-negative integer representing offset if success. Non-zero value if error.
 */
static int32_t searchBuffer(embedDBState *state, void *buffer, void *key, void *data) {
    // return -1 if there is nothing in the buffer
    if (EMBEDDB_GET_COUNT(buffer) == 0) {
        return NO_RECORD_FOUND;
    }
    // find index of record inside of the write buffer
    id_t nextId = embedDBSearchNode(state, buffer, key, 0);
    if (nextId != EMBEDDB_INVALID_PAGE_ID) {
        // Key found
        memcpy(data, (void *)((int8_t *)buffer + state->headerSize + (size_t)state->recordSize * nextId + state->keySize), state->dataSize);
        return (int32_t)nextId;
    }
    // Key not found
    return NO_RECORD_FOUND;
}

/**
 * @brief	Given a key, returns data associated with key.
 * 			Note: Space for data must be already allocated.
 * 			Data is copied from database into data buffer.
 * @param	state	embedDB algorithm state structure
 * @param	key		Key for record
 * @param	data	Pre-allocated memory to copy data for record
 * @return	Return 0 if success. Non-zero value if error.
 */
static int8_t embeddb_get_unlocked(embedDBState *state, void *key, void *data) {
    if (state == NULL || key == NULL || data == NULL) {
        return EMBEDDB_ERR_NULL;
    }

    void *outputBuffer = state->buffer;
    if (state->nextDataPageId <= state->minDataPageId) {
        int32_t success = searchBuffer(state, outputBuffer, key, data);
        if (success != NO_RECORD_FOUND) {
            return 0;
        }
        return -1;
    }

    void *buf = (int8_t *)state->buffer + state->pageSize;

    // if write buffer is not empty
    if ((EMBEDDB_GET_COUNT(outputBuffer) != 0)) {
        // return -1 if key > buffer's max
        if (state->compareKey(key, embedDBGetMaxKey(state, outputBuffer)) > 0) {
            return -1;
        }

        // if key >= buffer's min, check buffer
        if (state->compareKey(key, embedDBGetMinKey(state, outputBuffer)) >= 0) {
            return (searchBuffer(state, outputBuffer, key, data) != NO_RECORD_FOUND) ? 0 : NO_RECORD_FOUND;
        }
    }

    int8_t searchResult = 0;
    if (EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        /* Regular binary search */
        searchResult = binarySearch(state, buf, key);
    } else {
        /* Spline search */
        searchResult = splineSearch(state, buf, key);
    }

    if (searchResult != 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: embedDBGet was unable to find page to search for record\n");
#endif
        return -1;
    }

    id_t nextId = embedDBSearchNode(state, buf, key, 0);

    if (nextId != EMBEDDB_INVALID_PAGE_ID) {
        /* Key found */
        memcpy(data, (void *)((int8_t *)buf + state->headerSize + (size_t)state->recordSize * nextId + state->keySize), state->dataSize);
        return 0;
    }
    // Key not found
    return -1;
}

int8_t embedDBGet(embedDBState *state, void *key, void *data) {
    if (state == NULL || key == NULL || data == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_get_unlocked(state, key, data);
    embeddb_lock_release(state);
    return res;
}

/**
 * @brief	Given a key, returns data associated with key.
 * 			Data is copied from database into data buffer.
 * @param	state	embedDB algorithm state structure
 * @param	key		Key for record
 * @param	data	Pre-allocated memory to copy data for record
 * @param	varData	Return variable for variable data as a embedDBVarDataStream (Unallocated). Returns NULL if no variable data. **Be sure to free the stream after you are done with it**
 * @return	Return 0 if success. Non-zero value if error.
 * 			-1 : Error reading file or failed memory allocation
 * 			1  : Variable data was deleted to make room for newer data
 */
int8_t embedDBGetVar(embedDBState *state, void *key, void *data, embedDBVarDataStream **varData) {
    if (!EMBEDDB_USING_VDATA(state->parameters)) {
#ifdef PRINT_ERRORS
        printf("ERROR: embedDBGetVar called when not using variable data\n");
#endif
        return 0;
    }
    void *outputBuffer = (int8_t *)state->buffer;

    // search output buffer for record, mem copy fixed record into data
    int32_t recordNum = searchBuffer(state, outputBuffer, key, data);

    // if there are records found in the output buffer
    if (recordNum != NO_RECORD_FOUND) {
        // flush variable record buffer to storage to read later on
        embedDBFlushVar(state);
        // copy contents of write buffer to read buffer for embedDBSetupVarDataStream()
        readToWriteBuf(state);
        // else if there are records in the file system, mem cpy fixed record into data
    } else if (embeddb_get_unlocked(state, key, data) == RECORD_FOUND) {
        // get pointer from the read buffer
        void *buf = (int8_t *)state->buffer + (state->pageSize * EMBEDDB_DATA_READ_BUFFER);
        // retrieve offset
        id_t foundId = embedDBSearchNode(state, buf, key, 0);
        if (foundId == EMBEDDB_INVALID_PAGE_ID) {
            return NO_RECORD_FOUND;
        }
        recordNum = (int32_t)foundId;
    } else {
        return NO_RECORD_FOUND;
    }

    int8_t setupResult = embedDBSetupVarDataStream(state, key, varData, (id_t)recordNum);

    switch (setupResult) {
        case 0:
            /* code */
            return 0;
        case 1:
            return 1;
        case 2:
        case 3:
            return -1;
    }

    return -1;
}

/**
 * @brief	Initialize iterator on embedDB structure.
 * @param	state	embedDB algorithm state structure
 * @param	it		embedDB iterator state structure
 */
void embedDBInitIterator(embedDBState *state, embedDBIterator *it) {
    if (it == NULL) {
        return;
    }
    it->queryBitmap = NULL;
    it->allocator = (state != NULL) ? state->allocator : NULL;
    it->nextDataPage = 0;
    it->nextDataRec = 0;
    it->lastError = EMBEDDB_OK;

    if (state == NULL || state->buffer == NULL) {
        it->lastError = EMBEDDB_ERR_NULL;
        return;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        it->lastError = EMBEDDB_ERR_BUSY;
        return;
    }

    /* Build query bitmap (if used) */
    if (EMBEDDB_USING_BMAP(state->parameters)) {
        /* Verify that bitmap index is useful (must have set either min or max data value) */
        if (it->minData != NULL || it->maxData != NULL) {
            it->queryBitmap = embeddb_alloc(state->allocator, (size_t)state->bitmapSize);
            if (it->queryBitmap != NULL) {
                memset(it->queryBitmap, 0, (size_t)state->bitmapSize);
                state->buildBitmapFromRange(it->minData, it->maxData, it->queryBitmap);
            }
        }
    }

#ifdef PRINT_ERRORS
    if (!EMBEDDB_USING_BMAP(state->parameters)) {
        printf("WARN: Iterator not using index. If this is not intended, ensure that the embedDBState is using a bitmap and was initialized with an index file\n");
    } else if (!EMBEDDB_USING_INDEX(state->parameters)) {
        printf("WARN: Iterator not using index to full extent. If this is not intended, ensure that the embedDBState was initialized with an index file\n");
    }
#endif

    /* Locate exact first page containing keys >= minKey via Spline + binary search O(log N) */
    if (it->minKey != NULL && state->nextDataPageId > state->minDataPageId) {
        id_t firstPage = find_first_disk_page_ge(state, it->minKey);
        it->nextDataPage = (firstPage != EMBEDDB_INVALID_PAGE_ID) ? firstPage : state->nextDataPageId;
    } else {
        it->nextDataPage = state->minDataPageId;
    }
    it->nextDataRec = 0;

    /* Intra-page binary search to position directly at first record >= minKey */
    if (it->minKey != NULL && it->nextDataPage <= state->nextDataPageId) {
        int8_t *buf = NULL;
        if (it->nextDataPage == state->nextDataPageId) {
            buf = (int8_t *)state->buffer + EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
        } else {
            int8_t rdRes = readPage(state, it->nextDataPage % state->numDataPages);
            if (rdRes == 0) {
                buf = (int8_t *)state->buffer + EMBEDDB_DATA_READ_BUFFER * state->pageSize;
            } else {
                it->lastError = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
            }
        }
        if (buf != NULL) {
            count_t recCount = EMBEDDB_GET_COUNT(buf);
            if (recCount > 0) {
                count_t lo = 0;
                count_t hi = recCount;
                while (lo < hi) {
                    count_t mid = lo + (hi - lo) / 2;
                    void *midKey = buf + state->headerSize + (size_t)mid * state->recordSize;
                    if (state->compareKey(midKey, it->minKey) < 0) {
                        lo = mid + 1;
                    } else {
                        hi = mid;
                    }
                }
                it->nextDataRec = lo;
            }
        }
    }
    embeddb_lock_release(state);
}

/**
 * @brief	Close iterator after use.
 * @param	it		embedDB iterator structure
 */
void embedDBCloseIterator(embedDBIterator *it) {
    if (it != NULL && it->queryBitmap != NULL) {
        embeddb_free(it->allocator, it->queryBitmap);
        it->queryBitmap = NULL;
    }
}

/**
 * @brief	Flushes output buffer.
 * @param	state	algorithm state structure
 * @returns 0 if successful and a non-zero value otherwise
 */
int8_t embedDBFlushVar(embedDBState *state) {
    /* Check if we actually have any variable data in the buffer */
    if (state->currentVarLoc % state->pageSize == state->variableDataHeaderSize) {
        return 0;
    }

    // only flush variable buffer
    id_t writeResult = writeVariablePage(state, (int8_t *)state->buffer + EMBEDDB_VAR_WRITE_BUFFER(state->parameters) * state->pageSize);
    if (writeResult == EMBEDDB_INVALID_PAGE_ID) {
#ifdef PRINT_ERRORS
        printf("Failed to write variable data page during embedDBFlushVar.");
#endif
        return -1;
    }

    if (state->fileInterface->flush != NULL && state->fileInterface->flush(state->varFile) != 1) {
#ifdef PRINT_ERRORS
        printf("Failed to flush variable data file during embedDBFlushVar.");
#endif
        return -1;
    }
    // init new buffer
    initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));
    // determine how many bytes are left
    int temp = state->pageSize - (state->currentVarLoc % state->pageSize);
    // create new offset
    state->currentVarLoc += temp + state->variableDataHeaderSize;
    return 0;
}

/**
 * @brief	Flushes output buffer.
 * @param	state	algorithm state structure
 * @returns 0 if successful and a non-zero value otherwise
 */
int8_t embedDBFlush(embedDBState *state) {
    if (state == NULL || state->buffer == NULL || state->fileInterface == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    // As the first buffer is the data write buffer, no address change is required
    int8_t *buffer = (int8_t *)state->buffer + EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
    count_t flushCount = EMBEDDB_GET_COUNT(buffer);
    if (flushCount < 1) {
        embeddb_lock_release(state);
        return 0;
    }

    id_t pageNum = writePage(state, buffer);
    if (pageNum == EMBEDDB_INVALID_PAGE_ID) {
#ifdef PRINT_ERRORS
        printf("Failed to write page during embedDBFlush.");
#endif
        embeddb_lock_release(state);
        return -1;
    }

    if (flushCount < state->maxRecordsPerPage) {
        state->hasPartialFlushes = 1;
    }

    if (state->fileInterface->flush != NULL && state->fileInterface->flush(state->dataFile) != 1) {
#ifdef PRINT_ERRORS
        printf("Failed to flush data file during embedDBFlush.");
#endif
        embeddb_lock_release(state);
        return -1;
    }

    indexPage(state, pageNum);

    if (EMBEDDB_USING_INDEX(state->parameters)) {
        void *buf = (int8_t *)state->buffer + state->pageSize * (EMBEDDB_INDEX_WRITE_BUFFER);
        count_t idxcount = EMBEDDB_GET_COUNT(buf);
        EMBEDDB_INC_COUNT(buf);

        /* Copy record onto index page */
        void *bm = EMBEDDB_GET_BITMAP_STATE(state->buffer, state);
        memcpy((void *)((int8_t *)buf + EMBEDDB_IDX_HEADER_SIZE + (size_t)state->bitmapSize * idxcount), bm, state->bitmapSize);

        id_t writeResult = writeIndexPage(state, buf);
        if (writeResult == EMBEDDB_INVALID_PAGE_ID) {
#ifdef PRINT_ERRORS
            printf("Failed to write index page during embedDBFlush.");
#endif
            embeddb_lock_release(state);
            return -1;
        }

        if (state->fileInterface->flush != NULL && state->fileInterface->flush(state->indexFile) != 1) {
#ifdef PRINT_ERRORS
            printf("Failed to flush index file during embedDBFlush.");
#endif
            embeddb_lock_release(state);
            return -1;
        }

        /* Reinitialize buffer */
        initBufferPage(state, EMBEDDB_INDEX_WRITE_BUFFER);
    }

    /* Reinitialize buffer */
    initBufferPage(state, EMBEDDB_DATA_WRITE_BUFFER);

    // Flush var data page
    if (EMBEDDB_USING_VDATA(state->parameters)) {
        int8_t varFlushResult = embedDBFlushVar(state);
        if (varFlushResult != 0) {
#ifdef PRINT_ERRORS
            printf("Failed to flush variable data page");
#endif
            embeddb_lock_release(state);
            return -1;
        }
    }
    embeddb_lock_release(state);
    return 0;
}

static int8_t embeddb_next_unlocked(embedDBState *state, embedDBIterator *it, void *key, void *data) {
    if (state == NULL || it == NULL || key == NULL || data == NULL || state->buffer == NULL) {
        if (it != NULL) {
            it->lastError = EMBEDDB_ERR_NULL;
        }
        return 0;
    }
    if (it->lastError != EMBEDDB_OK) {
        return 0;
    }

    int searchWriteBuf = 0;
    while (1) {
        if (it->nextDataPage > state->nextDataPageId) {
            return 0;
        }
        if (it->nextDataPage == state->nextDataPageId) {
            searchWriteBuf = 1;
        }

        // If we are just starting to read a new page and we have a query bitmap
        if (it->nextDataRec == 0 && it->queryBitmap != NULL) {
            // Find what index page determines if we should read the data page
            uint32_t indexPage = it->nextDataPage / state->maxIdxRecordsPerPage;
            uint16_t indexRec = it->nextDataPage % state->maxIdxRecordsPerPage;

            if (state->indexFile != NULL && indexPage >= state->minIndexPageId && indexPage < state->nextIdxPageId) {
                // If the index page that contains this data page exists, else we must read the data page regardless cause we don't have the index saved for it

                if (readIndexPage(state, indexPage % state->numIndexPages) != 0) {
#ifdef PRINT_ERRORS
                    printf("ERROR: Failed to read index page %" PRIu32 " (%" PRIu32 ")\n", indexPage, indexPage % state->numIndexPages);
#endif
                    it->lastError = EMBEDDB_ERR_IO;
                    return 0;
                }

                // Get bitmap for data page in question
                void *indexBM = (int8_t *)state->buffer + EMBEDDB_INDEX_READ_BUFFER * state->pageSize + EMBEDDB_IDX_HEADER_SIZE + indexRec * state->bitmapSize;

                // Determine if we should read the data page
                if (!bitmapOverlap(it->queryBitmap, indexBM, state->bitmapSize)) {
                    // Do not read this data page, try the next one
                    it->nextDataPage++;
                    continue;
                }
            }
        }

        if (searchWriteBuf == 0) {
            int8_t rdRes = readPage(state, it->nextDataPage % state->numDataPages);
            if (rdRes != 0) {
#ifdef PRINT_ERRORS
                printf("ERROR: Failed to read data page %" PRIu32 " (%" PRIu32 ")\n", it->nextDataPage, it->nextDataPage % state->numDataPages);
#endif
                it->lastError = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
                return 0;
            }
        }

        // Keep reading record until we find one that matches the query
        int8_t *buf = searchWriteBuf == 0 ? (int8_t *)state->buffer + EMBEDDB_DATA_READ_BUFFER * state->pageSize : (int8_t *)state->buffer + EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
        uint32_t pageRecordCount = EMBEDDB_GET_COUNT(buf);
        while (it->nextDataRec < pageRecordCount) {
            // Get record
            memcpy(key, buf + state->headerSize + it->nextDataRec * state->recordSize, state->keySize);
            memcpy(data, buf + state->headerSize + it->nextDataRec * state->recordSize + state->keySize, state->dataSize);
            it->nextDataRec++;

            // Check record
            if (it->minKey != NULL && state->compareKey(key, it->minKey) < 0)
                continue;
            if (it->maxKey != NULL && state->compareKey(key, it->maxKey) > 0)
                return 0;
            if (it->minData != NULL && state->compareData(data, it->minData) < 0)
                continue;
            if (it->maxData != NULL && state->compareData(data, it->maxData) > 0)
                continue;

            // If we make it here, the record matches the query
            return 1;
        }

        // Finished reading through whole data page and didn't find a match
        it->nextDataPage++;
        it->nextDataRec = 0;

        // Try next data page by looping back to top
    }
}

int8_t embedDBNext(embedDBState *state, embedDBIterator *it, void *key, void *data) {
    if (state == NULL || it == NULL || key == NULL || data == NULL) {
        if (it != NULL) {
            it->lastError = EMBEDDB_ERR_NULL;
        }
        return 0;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        it->lastError = EMBEDDB_ERR_BUSY;
        return 0;
    }
    int8_t res = embeddb_next_unlocked(state, it, key, data);
    embeddb_lock_release(state);
    return res;
}

/**
 * @brief	Return next key, data, variable data set for iterator
 * @param	state	embedDB algorithm state structure
 * @param	it		embedDB iterator state structure
 * @param	key		Return variable for key (Pre-allocated)
 * @param	data	Return variable for data (Pre-allocated)
 * @param	varData	Return variable for variable data as a embedDBVarDataStream (Unallocated). Returns NULL if no variable data. **Be sure to free the stream after you are done with it**
 * @return	1 if successful, 0 if no more records
 */
int8_t embedDBNextVar(embedDBState *state, embedDBIterator *it, void *key, void *data, embedDBVarDataStream **varData) {
    if (!EMBEDDB_USING_VDATA(state->parameters)) {
#ifdef PRINT_ERRORS
        printf("ERROR: embedDBNextVar called when not using variable data\n");
#endif
        return 0;
    }

    // ensure record exists
    int8_t r = embeddb_next_unlocked(state, it, key, data);
    if (!r) {
        return 0;
    }

    void *outputBuffer = (int8_t *)state->buffer;
    if (it->nextDataPage == 0 && (EMBEDDB_GET_COUNT(outputBuffer) > 0)) {
        readToWriteBuf(state);
        embedDBFlushVar(state);
    }

    // Get the vardata address from the record
    count_t recordNum = it->nextDataRec - 1;
    int8_t setupResult = embedDBSetupVarDataStream(state, key, varData, recordNum);
    switch (setupResult) {
        case 0:
        case 1:
            return 1;
        case 2:
        case 3:
            return 0;
    }

    return 0;
}

/**
 * @brief Setup varDataStream object to return the variable data for a record
 * @param	state	embedDB algorithm state structure
 * @param   key     Key for the record
 * @param   varData Return variable for variable data as a embedDBVarDataStream (Unallocated). Returns NULL if no variable data. **Be sure to free the stream after you are done with it**
 * @return  Returns 0 if successful or no variable data for the record, 1 if the records variable data was overwritten, 2 if the page failed to read, and 3 if the memory failed to allocate.
 */
int8_t embedDBSetupVarDataStream(embedDBState *state, void *key, embedDBVarDataStream **varData, id_t recordNumber) {
    void *dataBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;
    void *record = (int8_t *)dataBuf + state->headerSize + recordNumber * state->recordSize;

    uint32_t varDataAddr = 0;
    memcpy(&varDataAddr, (int8_t *)record + state->keySize + state->dataSize, sizeof(uint32_t));
    if (varDataAddr == EMBEDDB_NO_VAR_DATA) {
        *varData = NULL;
        return 0;
    }

    // Check if the variable data associated with this key has been overwritten due to file wrap around
    if (state->compareKey(key, &state->minVarRecordId) < 0) {
        *varData = NULL;
        return 1;
    }

    uint32_t pageNum = (varDataAddr / state->pageSize) % state->numVarPages;

    // Read in page
    if (readVariablePage(state, pageNum) != 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: embedDB failed to read variable page\n");
#endif
        return 2;
    }

    // Get length of variable data
    void *varBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_READ_BUFFER(state->parameters);
    uint32_t pageOffset = varDataAddr % state->pageSize;
    uint32_t dataLen = 0;
    memcpy(&dataLen, (int8_t *)varBuf + pageOffset, sizeof(uint32_t));

    // Move var data address to the beginning of the data, past the data length
    varDataAddr = (varDataAddr + sizeof(uint32_t)) % (state->numVarPages * state->pageSize);

    // If we end up on the page boundary, we need to move past the header
    if (varDataAddr % state->pageSize == 0) {
        varDataAddr += state->variableDataHeaderSize;
        varDataAddr %= (state->numVarPages * state->pageSize);
    }

    // Create varDataStream
    embedDBVarDataStream *varDataStream = (embedDBVarDataStream *)embeddb_alloc(state->allocator, sizeof(embedDBVarDataStream));
    if (varDataStream == NULL) {
#ifdef PRINT_ERRORS
        printf("ERROR: Failed to alloc memory for embedDBVarDataStream\n");
#endif
        return 3;
    }

    varDataStream->dataStart = varDataAddr;
    varDataStream->totalBytes = dataLen;
    varDataStream->bytesRead = 0;
    varDataStream->fileOffset = varDataAddr;

    *varData = varDataStream;
    return 0;
}

/**
 * @brief	Reads data from variable data stream into the given buffer.
 * @param	state	embedDB algorithm state structure
 * @param	stream	Variable data stream
 * @param	buffer	Buffer to read data into
 * @param	length	Number of bytes to read (Must be <= buffer size)
 * @return	Number of bytes read
 */
uint32_t embedDBVarDataStreamRead(embedDBState *state, embedDBVarDataStream *stream, void *buffer, uint32_t length) {
    if (buffer == NULL) {
#ifdef PRINT_ERRORS
        printf("ERROR: Cannot pass null buffer to embedDBVarDataStreamRead\n");
#endif
        return 0;
    }

    // Read in var page containing the data to read
    uint32_t pageNum = (stream->fileOffset / state->pageSize) % state->numVarPages;
    if (readVariablePage(state, pageNum) != 0) {
#ifdef PRINT_ERRORS
        printf("ERROR: Couldn't read variable data page %" PRIu32 "\n", pageNum);
#endif
        return 0;
    }

    // Keep reading in data until the buffer is full
    void *varDataBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_READ_BUFFER(state->parameters);
    uint32_t amtRead = 0;
    while (amtRead < length && stream->bytesRead < stream->totalBytes) {
        uint16_t pageOffset = (uint16_t)(stream->fileOffset % state->pageSize);
        uint32_t pageRem = (uint32_t)(state->pageSize - pageOffset);
        uint32_t amtToRead = EMBEDDB_MIN(stream->totalBytes - stream->bytesRead, EMBEDDB_MIN(pageRem, length - amtRead));
        memcpy((int8_t *)buffer + amtRead, (int8_t *)varDataBuf + pageOffset, amtToRead);
        amtRead += amtToRead;
        stream->bytesRead += amtToRead;
        stream->fileOffset += amtToRead;

        // If we need to keep reading, read the next page
        if (amtRead < length && stream->bytesRead < stream->totalBytes) {
            pageNum = (pageNum + 1) % state->numVarPages;
            if (readVariablePage(state, pageNum) != 0) {
#ifdef PRINT_ERRORS
                printf("ERROR: Couldn't read variable data page %" PRIu32 "\n", pageNum);
#endif
                return 0;
            }
            // Skip past the header
            stream->fileOffset += state->variableDataHeaderSize;
        }
    }

    return amtRead;
}

/**
 * @brief	Prints statistics.
 * @param	state	embedDB state structure
 */
void embedDBPrintStats(embedDBState *state) {
#ifndef EMBEDDB_NO_STDIO
    printf("Num reads: %" PRIu32 "\n", state->numReads);
    printf("Buffer hits: %" PRIu32 "\n", state->bufferHits);
    printf("Num writes: %" PRIu32 "\n", state->numWrites);
    printf("Num index reads: %" PRIu32 "\n", state->numIdxReads);
    printf("Num index writes: %" PRIu32 "\n", state->numIdxWrites);
    printf("Max Error: %" PRId32 "\n", state->maxError);

    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        splinePrint(state->spl);
    }
#else
    (void)state;
#endif
}

/**
 * @brief	Writes page in buffer to storage. Returns page number.
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Buffer for writing out page
 * @return	Return page number if success, -1 if error.
 */
id_t writePage(embedDBState *state, void *buffer) {
    if (state->dataFile == NULL) {
        return EMBEDDB_INVALID_PAGE_ID;
    }

    /* Candidate next page number; only committed after write succeeds. */
    id_t pageNum = state->nextDataPageId;
    id_t physicalPageNum = pageNum % state->numDataPages;

    /* Setup page number in header */
    memcpy(buffer, &(pageNum), sizeof(id_t));

    if (state->numAvailDataPages == 0) {
        uint64_t erasedRecs = embeddb_count_block_records(state, physicalPageNum);
        /* Erase pages to make space for new data */
        int8_t eraseResult = state->fileInterface->erase(physicalPageNum, physicalPageNum + state->eraseSizeInPages, state->pageSize, state->dataFile);
        if (eraseResult != 1) {
#ifdef PRINT_ERRORS
            printf("Failed to erase data page: %" PRIu32 " (%" PRIu32 ")\n", pageNum, physicalPageNum);
#endif
            return EMBEDDB_INVALID_PAGE_ID;
        }
        invalidate_data_cache_range(state, physicalPageNum, state->eraseSizeInPages);

        /* Flag the pages as usable to EmbedDB */
        state->numAvailDataPages += state->eraseSizeInPages;
        state->minDataPageId += state->eraseSizeInPages;
        state->totalRecords = (state->totalRecords > erasedRecs) ? (state->totalRecords - erasedRecs) : 0ULL;

        /* remove any spline points related to these pages */
        if (!EMBEDDB_DISABLED_SPLINE_CLEAN(state->parameters) && state->spl != NULL) {
            cleanSpline(state, state->minDataPageId);
        }
    }

    if (EMBEDDB_USING_CRC(state->parameters)) {
        uint32_t crc = embeddb_compute_page_crc32(buffer, state->pageSize);
        memcpy((int8_t *)buffer + EMBEDDB_CRC_OFFSET, &crc, sizeof(crc));
    }

    /* Write page to storage */
    int32_t val = state->fileInterface->write(buffer, physicalPageNum, state->pageSize, state->dataFile);
    if (val == 0) {
#ifdef PRINT_ERRORS
        printf("Failed to write data page: %" PRIu32 " (%" PRIu32 ")\n", pageNum, physicalPageNum);
#endif
        return EMBEDDB_INVALID_PAGE_ID;
    }

    invalidate_data_cache_range(state, physicalPageNum, 1U);
    state->nextDataPageId = pageNum + 1U;
    state->numAvailDataPages--;
    state->numWrites++;

    return pageNum;
}

int8_t writeTemporaryPage(embedDBState *state, void *buffer) {
    if (state->dataFile == NULL) {
#ifdef PRINT_ERRORS
        printf("The dataFile in embedDBState was null.");
#endif
        return -3;
    }

    /* Setup page number in header */
    memcpy(buffer, &(state->nextDataPageId), sizeof(id_t));

    /* Wrap if needed */
    state->nextRLCPhysicalPageLocation %= state->numDataPages;

    /* If the nextPhysicalPage wrapped, we need to add the numDataPages to it to properly compare the page numbers below */
    uint32_t nextPage = state->nextRLCPhysicalPageLocation + (state->nextRLCPhysicalPageLocation < state->rlcPhysicalStartingPage ? state->numDataPages : 0);

    /* if the nextRLC physical page number would be outside the block, we wrap to the start of our record-level consistency blocks */
    if (nextPage - state->rlcPhysicalStartingPage >= state->eraseSizeInPages * 2) {
        state->nextRLCPhysicalPageLocation = state->rlcPhysicalStartingPage;
    }

    /* If pageNum is second page in block, we erase the other record-level consistency block */
    if (state->nextRLCPhysicalPageLocation % state->eraseSizeInPages == 1) {
        uint32_t eraseStartingPage = state->rlcPhysicalStartingPage;
        count_t blockSize = state->eraseSizeInPages;
        if (state->nextRLCPhysicalPageLocation == eraseStartingPage + 1) {
            eraseStartingPage = (eraseStartingPage + blockSize) % state->numDataPages;
        }
        uint32_t eraseEndingPage = eraseStartingPage + blockSize;

        int8_t eraseSuccess = state->fileInterface->erase(eraseStartingPage, eraseEndingPage, state->pageSize, state->dataFile);
        if (!eraseSuccess) {
#ifdef PRINT_ERRORS
            printf("Failed to erase block starting at physical page %" PRIu32 " in the data file.", state->nextRLCPhysicalPageLocation);
#endif
            return -2;
        }
        invalidate_data_cache_range(state, eraseStartingPage, blockSize);
    }

    /* Write temporary page to storage */
    if (EMBEDDB_USING_CRC(state->parameters)) {
        uint32_t crc = embeddb_compute_page_crc32(buffer, state->pageSize);
        memcpy((int8_t *)buffer + EMBEDDB_CRC_OFFSET, &crc, sizeof(crc));
    }
    uint32_t targetPhys = state->nextRLCPhysicalPageLocation;
    int8_t writeSuccess = state->fileInterface->write(buffer, targetPhys, state->pageSize, state->dataFile);
    if (!writeSuccess) {
#ifdef PRINT_ERRORS
        printf("Failed to write temporary page for record-level-consistency: Logical Page Number %" PRIu32 " - Physical Page (%" PRIu32 ")\n", state->nextDataPageId, targetPhys);
#endif
        return -1;
    }
    invalidate_data_cache_range(state, targetPhys, 1U);
    state->nextRLCPhysicalPageLocation = targetPhys + 1U;

    return 0;
}

/**
 * @brief	Calculates the number of spline points not in use by embedDB and deletes them
 * @param	state	embedDB algorithm state structure
 * @param	key 	The minimum key embedDB still needs points for
 * @return	Returns the number of points deleted
 */
uint32_t cleanSpline(embedDBState *state, uint32_t minPageNumber) {
    uint32_t numPointsErased = 0;
    void *nextPoint;
    uint32_t currentPageNumber = 0;
    for (size_t i = 0; i < state->spl->count; i++) {
        nextPoint = splinePointLocation(state->spl, i + 1);
        memcpy(&currentPageNumber, (int8_t *)nextPoint + state->keySize, sizeof(uint32_t));
        if (currentPageNumber < minPageNumber) {
            numPointsErased++;
        } else {
            break;
        }
    }
    if (state->spl->count - numPointsErased < 2)
        numPointsErased -= 2 - (state->spl->count - numPointsErased);
    if (numPointsErased <= 0)
        return 0;
    splineErase(state->spl, numPointsErased);
    return numPointsErased;
}

/**
 * @brief	Writes index page in buffer to storage. Returns page number.
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Buffer to use for writing index page
 * @return	Return page number if success, -1 if error.
 */
id_t writeIndexPage(embedDBState *state, void *buffer) {
    if (state->indexFile == NULL) {
        return EMBEDDB_INVALID_PAGE_ID;
    }

    id_t pageNum = state->nextIdxPageId;
    id_t physicalPageNumber = pageNum % state->numIndexPages;

    /* Setup page number in header */
    memcpy(buffer, &(pageNum), sizeof(id_t));

    if (state->numAvailIndexPages == 0) {
        // Erase index pages to make room for new page
        int8_t eraseResult = state->fileInterface->erase(physicalPageNumber, physicalPageNumber + state->eraseSizeInPages, state->pageSize, state->indexFile);
        if (eraseResult != 1) {
#ifdef PRINT_ERRORS
            printf("Failed to erase index page: %" PRIu32 " (%" PRIu32 ")\n", pageNum, physicalPageNumber);
#endif
            return EMBEDDB_INVALID_PAGE_ID;
        }
        invalidate_index_cache_range(state, physicalPageNumber, state->eraseSizeInPages);
        state->numAvailIndexPages += state->eraseSizeInPages;
        state->minIndexPageId += state->eraseSizeInPages;
    }

    /* Write index page */
    int32_t val = state->fileInterface->write(buffer, physicalPageNumber, state->pageSize, state->indexFile);
    if (val == 0) {
#ifdef PRINT_ERRORS
        printf("Failed to write index page: %" PRIu32 " (%" PRIu32 ")\n", pageNum, physicalPageNumber);
#endif
        return EMBEDDB_INVALID_PAGE_ID;
    }

    invalidate_index_cache_range(state, physicalPageNumber, 1U);
    state->nextIdxPageId = pageNum + 1U;
    state->numAvailIndexPages--;
    state->numIdxWrites++;

    return pageNum;
}

/**
 * @brief	Writes variable data page in buffer to storage. Returns page number.
 * @param	state	embedDB algorithm state structure
 * @param	buffer	Buffer to use to write page to storage
 * @return	Return page number if success, -1 if error.
 */
id_t writeVariablePage(embedDBState *state, void *buffer) {
    if (state->varFile == NULL) {
        return EMBEDDB_INVALID_PAGE_ID;
    }

    // Make sure the address being written to wraps around
    id_t physicalPageId = state->nextVarPageId % state->numVarPages;

    // Erase data if needed
    if (state->numAvailVarPages == 0) {
        int8_t eraseResult = state->fileInterface->erase(physicalPageId, physicalPageId + state->eraseSizeInPages, state->pageSize, state->varFile);
        if (eraseResult != 1) {
#ifdef PRINT_ERRORS
            printf("Failed to erase variable page: %" PRIu32 " (%" PRIu32 ")\n", state->nextVarPageId, physicalPageId);
#endif
            return EMBEDDB_INVALID_PAGE_ID;
        }
        invalidate_var_cache_range(state, physicalPageId, state->eraseSizeInPages);
        state->numAvailVarPages += state->eraseSizeInPages;
        // Last page that is deleted
        id_t pageNum = (physicalPageId + state->eraseSizeInPages - 1) % state->numVarPages;

        // Read in that page so we can update which records we still have the data for
        if (readVariablePage(state, pageNum) != 0) {
            return EMBEDDB_INVALID_PAGE_ID;
        }
        void *buf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_READ_BUFFER(state->parameters) + sizeof(id_t);
        memcpy(&state->minVarRecordId, buf, state->keySize);
        state->minVarRecordId += 1;  // Add one because the result from the last line is a record that is erased
    }

    // Add logical page number to data page
    void *buf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_WRITE_BUFFER(state->parameters);
    memcpy(buf, &state->nextVarPageId, sizeof(id_t));

    // Write to file
    uint32_t val = state->fileInterface->write(buffer, physicalPageId, state->pageSize, state->varFile);
    if (val == 0) {
#ifdef PRINT_ERRORS
        printf("Failed to write vardata page: %" PRIu32 "\n", state->nextVarPageId);
#endif
        return EMBEDDB_INVALID_PAGE_ID;
    }

    invalidate_var_cache_range(state, physicalPageId, 1U);
    id_t writtenPageId = state->nextVarPageId;
    state->nextVarPageId++;
    state->numAvailVarPages--;
    state->numWrites++;

    return writtenPageId;
}

/**
 * @brief	Memcopies write buffer to the read buffer.
 * @param	state	embedDB algorithm state structure
 */
void readToWriteBuf(embedDBState *state) {
    // point to read buffer
    void *readBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_READ_BUFFER;
    // point to write buffer
    void *writeBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_DATA_WRITE_BUFFER;
    // copy write buffer to the read buffer.
    memcpy(readBuf, writeBuf, state->pageSize);
    state->bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
}

/**
 * @brief	Memcopies variable write buffer to the read buffer.
 * @param	state	embedDB algorithm state structure
 */
void readToWriteBufVar(embedDBState *state) {
    // point to read buffer
    void *readBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_READ_BUFFER(state->parameters);
    // point to write buffer
    void *writeBuf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_VAR_WRITE_BUFFER(state->parameters);
    // copy write buffer to the read buffer.
    memcpy(readBuf, writeBuf, state->pageSize);
    state->bufferedVarPage = EMBEDDB_INVALID_PAGE_ID;
}

/**
 * @brief	Reads given page from storage.
 * @param	state	embedDB algorithm state structure
 * @param	pageNum	Page number to read
 * @return	Return 0 if success, -1 if error.
 */
int8_t readPage(embedDBState *state, id_t pageNum) {
    /* Check if page is currently in buffer */
    if (pageNum == state->bufferedPageId) {
        state->bufferHits++;
        return 0;
    }

    void *buf = (int8_t *)state->buffer + state->pageSize;

    /* Page is not in buffer. Read from storage. */
    /* Read page into start of buffer 1 */
    if (0 == state->fileInterface->read(buf, pageNum, state->pageSize, state->dataFile)) {
        return -1;
    }

    state->numReads++;

    if (EMBEDDB_USING_CRC(state->parameters)) {
        uint32_t storedCrc = 0;
        memcpy(&storedCrc, (int8_t *)buf + EMBEDDB_CRC_OFFSET, sizeof(storedCrc));
        uint32_t calcCrc = embeddb_compute_page_crc32(buf, state->pageSize);
        if (storedCrc != calcCrc) {
            state->bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
            return EMBEDDB_ERR_CORRUPT;
        }
    }

    state->bufferedPageId = pageNum;
    return 0;
}

/**
 * @brief	Reads given index page from storage.
 * @param	state	embedDB algorithm state structure
 * @param	pageNum	Page number to read
 * @return	Return 0 if success, -1 if error.
 */
int8_t readIndexPage(embedDBState *state, id_t pageNum) {
    /* Check if page is currently in buffer */
    if (pageNum == state->bufferedIndexPageId) {
        state->bufferHits++;
        return 0;
    }

    void *buf = (int8_t *)state->buffer + state->pageSize * EMBEDDB_INDEX_READ_BUFFER;

    /* Page is not in buffer. Read from storage. */
    /* Read page into start of buffer */
    if (0 == state->fileInterface->read(buf, pageNum, state->pageSize, state->indexFile))
        return -1;

    state->numIdxReads++;
    state->bufferedIndexPageId = pageNum;
    return 0;
}

/**
 * @brief	Reads given variable data page from storage
 * @param 	state 	embedDB algorithm state structure
 * @param 	pageNum Page number to read
 * @return 	Return 0 if success, -1 if error
 */
int8_t readVariablePage(embedDBState *state, id_t pageNum) {
    // Check if page is currently in buffer
    if (pageNum == state->bufferedVarPage) {
        state->bufferHits++;
        return 0;
    }

    // Get buffer to read into
    void *buf = (int8_t *)state->buffer + EMBEDDB_VAR_READ_BUFFER(state->parameters) * state->pageSize;

    // Read in one page worth of data
    if (state->fileInterface->read(buf, pageNum, state->pageSize, state->varFile) == 0) {
        return -1;
    }

    // Track stats
    state->numReads++;
    state->bufferedVarPage = pageNum;
    return 0;
}

/**
 * @brief	Resets statistics.
 * @param	state	embedDB state structure
 */
void embedDBResetStats(embedDBState *state) {
    state->numReads = 0;
    state->numWrites = 0;
    state->bufferHits = 0;
    state->numIdxReads = 0;
    state->numIdxWrites = 0;
}

/**
 * @brief	Closes structure and frees any dynamic space.
 * @param	state	embedDB state structure
 */
void embedDBClose(embedDBState *state) {
    if (state == NULL) {
        return;
    }
    if (state->isOpen != 0U && state->fileInterface != NULL && state->fileInterface->close != NULL) {
        if (state->dataFile != NULL) {
            state->fileInterface->close(state->dataFile);
        }
        if (state->indexFile != NULL) {
            state->fileInterface->close(state->indexFile);
        }
        if (state->varFile != NULL) {
            state->fileInterface->close(state->varFile);
        }
    }
    state->isOpen = 0;
    if (!EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        embeddb_cleanup_spline(state);
    }
}

int8_t embedDBCompareUInt32(void *a, void *b) {
    uint32_t va;
    uint32_t vb;
    memcpy(&va, a, sizeof(va));
    memcpy(&vb, b, sizeof(vb));
    return (va < vb) ? -1 : (va > vb ? 1 : 0);
}

int8_t embedDBCompareUInt64(void *a, void *b) {
    uint64_t va;
    uint64_t vb;
    memcpy(&va, a, sizeof(va));
    memcpy(&vb, b, sizeof(vb));
    return (va < vb) ? -1 : (va > vb ? 1 : 0);
}

int8_t embedDBCompareInt32(void *a, void *b) {
    int32_t va;
    int32_t vb;
    memcpy(&va, a, sizeof(va));
    memcpy(&vb, b, sizeof(vb));
    return (va < vb) ? -1 : (va > vb ? 1 : 0);
}

/* ===== Block 2 Core Capabilities: Reverse Iterator, Pruning, Lifecycle & Metadata ===== */

static int32_t find_last_rec_le_in_page(embedDBState *state, const void *buf, void *maxKey) {
    count_t recCount = EMBEDDB_GET_COUNT(buf);
    if (recCount == 0U) {
        return -1;
    }
    int32_t lo = 0;
    int32_t hi = (int32_t)recCount - 1;
    int32_t ans = -1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        void *midKey = (int8_t *)buf + state->headerSize + (size_t)mid * (size_t)state->recordSize;
        if (state->compareKey(midKey, maxKey) <= 0) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

void embedDBInitReverseIterator(embedDBState *state, embedDBIterator *it) {
    if (it == NULL) {
        return;
    }
    it->queryBitmap = NULL;
    it->allocator = (state != NULL) ? state->allocator : NULL;
    it->reverseDone = 1;
    it->nextDataPage = 0;
    it->nextDataRec = 0;
    it->lastError = EMBEDDB_OK;

    if (state == NULL || state->buffer == NULL) {
        it->lastError = EMBEDDB_ERR_NULL;
        return;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        it->lastError = EMBEDDB_ERR_BUSY;
        return;
    }

    if (EMBEDDB_USING_BMAP(state->parameters)) {
        if (it->minData != NULL || it->maxData != NULL) {
            it->queryBitmap = embeddb_alloc(state->allocator, (size_t)state->bitmapSize);
            if (it->queryBitmap != NULL) {
                memset(it->queryBitmap, 0, (size_t)state->bitmapSize);
                state->buildBitmapFromRange(it->minData, it->maxData, it->queryBitmap);
            }
        }
    }

    void *writeBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
    void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
    bool hasDiskPages = (state->nextDataPageId > state->minDataPageId);

    if (!hasDiskPages && wbCount == 0U) {
        embeddb_lock_release(state);
        return;
    }

    if (it->maxKey == NULL) {
        if (wbCount > 0U) {
            it->nextDataPage = state->nextDataPageId;
            it->nextDataRec = (uint16_t)(wbCount - 1U);
            it->reverseDone = 0;
            embeddb_lock_release(state);
            return;
        }
        id_t lastPage = state->nextDataPageId - 1U;
        int8_t rdRes = readPage(state, lastPage % state->numDataPages);
        if (rdRes == 0) {
            count_t pc = EMBEDDB_GET_COUNT(readBuf);
            if (pc > 0U) {
                it->nextDataPage = lastPage;
                it->nextDataRec = (uint16_t)(pc - 1U);
                it->reverseDone = 0;
            }
        } else {
            it->lastError = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
        }
        embeddb_lock_release(state);
        return;
    }

    /* maxKey specified: check write buffer first */
    if (wbCount > 0U && state->compareKey(embedDBGetMinKey(state, writeBuf), it->maxKey) <= 0) {
        int32_t recIdx = find_last_rec_le_in_page(state, writeBuf, it->maxKey);
        if (recIdx >= 0) {
            it->nextDataPage = state->nextDataPageId;
            it->nextDataRec = (uint16_t)recIdx;
            it->reverseDone = 0;
            embeddb_lock_release(state);
            return;
        }
    }

    if (!hasDiskPages) {
        embeddb_lock_release(state);
        return;
    }

    /* Binary search disk pages [loPage, hiPage] for largest page with minKey <= maxKey */
    id_t loPage = state->minDataPageId;
    id_t hiPage = state->nextDataPageId - 1U;

    if (state->spl != NULL && state->spl->count != 0 && !EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        id_t loc = 0, low = 0, high = 0;
        splineFind(state->spl, it->maxKey, state->compareKey, &loc, &low, &high);
        id_t clampedHi = (high > hiPage) ? hiPage : high;
        if (clampedHi >= loPage && readPage(state, clampedHi % state->numDataPages) == 0) {
            if (state->compareKey(embedDBGetMaxKey(state, readBuf), it->maxKey) >= 0) {
                hiPage = clampedHi;
                if (low > loPage && low <= hiPage && readPage(state, low % state->numDataPages) == 0 &&
                    state->compareKey(embedDBGetMinKey(state, readBuf), it->maxKey) <= 0) {
                    loPage = low;
                }
            } else {
                loPage = clampedHi;
            }
        }
    }

    id_t bestPage = EMBEDDB_INVALID_PAGE_ID;
    while (loPage <= hiPage) {
        id_t mid = loPage + (hiPage - loPage) / 2U;
        if (readPage(state, mid % state->numDataPages) != 0) {
            if (mid == 0U) {
                break;
            }
            hiPage = mid - 1U;
            continue;
        }
        if (state->compareKey(embedDBGetMinKey(state, readBuf), it->maxKey) <= 0) {
            bestPage = mid;
            if (mid == hiPage) {
                break;
            }
            loPage = mid + 1U;
        } else {
            if (mid == loPage) {
                break;
            }
            hiPage = mid - 1U;
        }
    }

    if (bestPage == EMBEDDB_INVALID_PAGE_ID) {
        embeddb_lock_release(state);
        return;
    }
    int8_t rdRes = readPage(state, bestPage % state->numDataPages);
    if (rdRes != 0) {
        it->lastError = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
        embeddb_lock_release(state);
        return;
    }
    int32_t recIdx = find_last_rec_le_in_page(state, readBuf, it->maxKey);
    if (recIdx >= 0) {
        it->nextDataPage = bestPage;
        it->nextDataRec = (uint16_t)recIdx;
        it->reverseDone = 0;
    }
    embeddb_lock_release(state);
}

static int8_t embeddb_prev_unlocked(embedDBState *state, embedDBIterator *it, void *key, void *data) {
    if (state == NULL || it == NULL || key == NULL || data == NULL || state->buffer == NULL ||
        it->reverseDone != 0U || it->lastError != EMBEDDB_OK) {
        return 0;
    }

    while (1) {
        int searchWriteBuf = (it->nextDataPage == state->nextDataPageId) ? 1 : 0;

        if (searchWriteBuf == 0) {
            if (it->nextDataPage < state->minDataPageId || it->nextDataPage >= state->nextDataPageId) {
                it->reverseDone = 1;
                return 0;
            }

            /* Optional index bitmap skip when entering a disk page from its end */
            if (it->nextDataRec == UINT16_MAX && it->queryBitmap != NULL && state->indexFile != NULL) {
                uint32_t indexPage = it->nextDataPage / state->maxIdxRecordsPerPage;
                uint16_t indexRec = (uint16_t)(it->nextDataPage % state->maxIdxRecordsPerPage);
                if (indexPage >= state->minIndexPageId && indexPage < state->nextIdxPageId) {
                    if (readIndexPage(state, indexPage % state->numIndexPages) != 0) {
                        it->lastError = EMBEDDB_ERR_IO;
                        it->reverseDone = 1;
                        return 0;
                    }
                    const uint8_t *indexBM = (const uint8_t *)state->buffer +
                                             (size_t)EMBEDDB_INDEX_READ_BUFFER * state->pageSize +
                                             EMBEDDB_IDX_HEADER_SIZE + (size_t)indexRec * state->bitmapSize;
                    if (!bitmapOverlap((const uint8_t *)it->queryBitmap, indexBM, state->bitmapSize)) {
                        if (it->nextDataPage == 0U || it->nextDataPage <= state->minDataPageId) {
                            it->reverseDone = 1;
                            return 0;
                        }
                        it->nextDataPage--;
                        continue;
                    }
                }
            }

            int8_t rdRes = readPage(state, it->nextDataPage % state->numDataPages);
            if (rdRes != 0) {
                it->lastError = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
                it->reverseDone = 1;
                return 0;
            }
        }

        int8_t *buf = (searchWriteBuf == 0)
                          ? ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize)
                          : ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize);
        count_t pageRecordCount = EMBEDDB_GET_COUNT(buf);

        if (pageRecordCount == 0U) {
            if (it->nextDataPage == 0U || it->nextDataPage <= state->minDataPageId) {
                it->reverseDone = 1;
                return 0;
            }
            it->nextDataPage--;
            it->nextDataRec = UINT16_MAX;
            continue;
        }

        if (it->nextDataRec >= pageRecordCount) {
            it->nextDataRec = (uint16_t)(pageRecordCount - 1U);
        }

        while (1) {
            uint16_t idx = it->nextDataRec;
            memcpy(key, buf + state->headerSize + (size_t)idx * (size_t)state->recordSize, state->keySize);
            memcpy(data, buf + state->headerSize + (size_t)idx * (size_t)state->recordSize + state->keySize, state->dataSize);

            bool pageDone = false;
            bool noMorePages = false;
            if (idx > 0U) {
                it->nextDataRec = (uint16_t)(idx - 1U);
            } else {
                pageDone = true;
                if (it->nextDataPage == 0U || it->nextDataPage <= state->minDataPageId) {
                    noMorePages = true;
                } else {
                    it->nextDataPage--;
                    it->nextDataRec = UINT16_MAX;
                }
            }

            if (it->minKey != NULL && state->compareKey(key, it->minKey) < 0) {
                it->reverseDone = 1;
                return 0;
            }

            bool matched = true;
            if (it->maxKey != NULL && state->compareKey(key, it->maxKey) > 0) {
                matched = false;
            } else if (it->minData != NULL && state->compareData(data, it->minData) < 0) {
                matched = false;
            } else if (it->maxData != NULL && state->compareData(data, it->maxData) > 0) {
                matched = false;
            }

            if (matched) {
                if (noMorePages) {
                    it->reverseDone = 1;
                }
                return 1;
            }

            if (noMorePages) {
                it->reverseDone = 1;
                return 0;
            }
            if (pageDone) {
                break;
            }
        }
    }
}

int8_t embedDBPrev(embedDBState *state, embedDBIterator *it, void *key, void *data) {
    if (state == NULL || it == NULL || key == NULL || data == NULL) {
        if (it != NULL) {
            it->lastError = EMBEDDB_ERR_NULL;
        }
        return 0;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        it->lastError = EMBEDDB_ERR_BUSY;
        return 0;
    }
    int8_t res = embeddb_prev_unlocked(state, it, key, data);
    embeddb_lock_release(state);
    return res;
}

static int8_t embeddb_reset_unlocked(embedDBState *state) {
    if (state->fileInterface->close != NULL) {
        (void)state->fileInterface->close(state->dataFile);
        if (state->indexFile != NULL) {
            (void)state->fileInterface->close(state->indexFile);
        }
        if (state->varFile != NULL) {
            (void)state->fileInterface->close(state->varFile);
        }
    }

    if (!state->fileInterface->open(state->dataFile, EMBEDDB_FILE_MODE_W_PLUS_B)) {
        state->isOpen = 0;
        return EMBEDDB_ERR_IO;
    }

    if (EMBEDDB_USING_INDEX(state->parameters) && state->indexFile != NULL) {
        if (!state->fileInterface->open(state->indexFile, EMBEDDB_FILE_MODE_W_PLUS_B)) {
            return EMBEDDB_ERR_IO;
        }
        initBufferPage(state, EMBEDDB_INDEX_WRITE_BUFFER);
        void *idxBuf = (int8_t *)state->buffer + (size_t)state->pageSize * EMBEDDB_INDEX_WRITE_BUFFER;
        id_t zero = 0;
        memcpy((int8_t *)idxBuf + 8, &zero, sizeof(id_t));
        state->nextIdxPageId = 0;
        state->minIndexPageId = 0;
        state->numAvailIndexPages = state->numIndexPages;
    }

    if (EMBEDDB_USING_VDATA(state->parameters) && state->varFile != NULL) {
        if (!state->fileInterface->open(state->varFile, EMBEDDB_FILE_MODE_W_PLUS_B)) {
            return EMBEDDB_ERR_IO;
        }
        initBufferPage(state, EMBEDDB_VAR_WRITE_BUFFER(state->parameters));
        state->currentVarLoc = state->variableDataHeaderSize;
        state->minVarRecordId = UINT64_MAX;
        state->numAvailVarPages = state->numVarPages;
        state->nextVarPageId = 0;
    }

    initBufferPage(state, EMBEDDB_DATA_WRITE_BUFFER);
    state->nextDataPageId = 0;
    state->minDataPageId = 0;
    state->numAvailDataPages = state->numDataPages;
    if (EMBEDDB_USING_RECORD_LEVEL_CONSISTENCY(state->parameters)) {
        state->numAvailDataPages -= (state->eraseSizeInPages * 2U);
        state->rlcPhysicalStartingPage = state->eraseSizeInPages;
        state->nextRLCPhysicalPageLocation = state->eraseSizeInPages;
    }

    state->bufferedPageId = EMBEDDB_INVALID_PAGE_ID;
    state->bufferedIndexPageId = EMBEDDB_INVALID_PAGE_ID;
    state->bufferedVarPage = EMBEDDB_INVALID_PAGE_ID;
    state->totalRecords = 0;
    memset(state->lastKey, 0, sizeof(state->lastKey));
    state->hasLastKey = 0;
    state->hasPartialFlushes = 0;
    state->isOpen = 1;
    state->maxError = (int32_t)state->maxRecordsPerPage;

    if (state->spl != NULL) {
        splineReset(state->spl);
    }
    embedDBResetStats(state);
    return EMBEDDB_OK;
}

int8_t embedDBReset(embedDBState *state) {
    if (state == NULL || state->fileInterface == NULL || state->buffer == NULL || state->dataFile == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_reset_unlocked(state);
    embeddb_lock_release(state);
    return res;
}

static int8_t embeddb_prune_unlocked(embedDBState *state, const void *cutoffKey, uint32_t *outPrunedPages) {
    void *readBuf = (int8_t *)state->buffer + (size_t)state->pageSize * EMBEDDB_DATA_READ_BUFFER;
    uint32_t prunedPages = 0;

    while ((state->nextDataPageId > state->minDataPageId) &&
           ((state->nextDataPageId - state->minDataPageId) >= state->eraseSizeInPages)) {
        id_t lastLogicalInBlock = state->minDataPageId + state->eraseSizeInPages - 1U;
        id_t lastPhysInBlock = lastLogicalInBlock % state->numDataPages;

        if (readPage(state, lastPhysInBlock) != 0) {
            return EMBEDDB_ERR_IO;
        }
        count_t lastCount = EMBEDDB_GET_COUNT(readBuf);
        if (lastCount == 0U) {
            break;
        }

        /* Because keys are strictly ascending, if the block's largest key < cutoffKey, the entire block is eligible */
        if (state->compareKey(embedDBGetMaxKey(state, readBuf), (void *)cutoffKey) >= 0) {
            break;
        }

        id_t physStart = state->minDataPageId % state->numDataPages;
        uint64_t blockRecs = embeddb_count_block_records(state, physStart);

        if (state->fileInterface->erase(physStart, physStart + state->eraseSizeInPages, state->pageSize, state->dataFile) != 1) {
            return EMBEDDB_ERR_IO;
        }
        invalidate_data_cache_range(state, physStart, state->eraseSizeInPages);

        state->minDataPageId += state->eraseSizeInPages;
        state->numAvailDataPages += state->eraseSizeInPages;
        state->totalRecords = (state->totalRecords > blockRecs) ? (state->totalRecords - blockRecs) : 0ULL;
        prunedPages += state->eraseSizeInPages;
    }

    if (prunedPages > 0U && !EMBEDDB_DISABLED_SPLINE_CLEAN(state->parameters) && state->spl != NULL) {
        cleanSpline(state, state->minDataPageId);
    }

    if (outPrunedPages != NULL) {
        *outPrunedPages = prunedPages;
    }
    return EMBEDDB_OK;
}

int8_t embedDBPruneBeforeKey(embedDBState *state, const void *cutoffKey, uint32_t *outPrunedPages) {
    if (outPrunedPages != NULL) {
        *outPrunedPages = 0;
    }
    if (state == NULL || cutoffKey == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (state->dataFile == NULL || state->fileInterface == NULL || state->eraseSizeInPages == 0U) {
        return EMBEDDB_ERR_INVALID_ARG;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_prune_unlocked(state, cutoffKey, outPrunedPages);
    embeddb_lock_release(state);
    return res;
}

uint64_t embedDBGetRecordCount(const embedDBState *state) {
    if (state == NULL) {
        return 0;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return 0;
    }
    uint64_t total = state->totalRecords;
    embeddb_lock_release(state);
    return total;
}

int8_t embedDBGetLastKey(const embedDBState *state, void *outKey) {
    if (state == NULL || outKey == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = EMBEDDB_ERR_NOT_FOUND;
    if (state->hasLastKey != 0U) {
        memcpy(outKey, state->lastKey, state->keySize);
        res = EMBEDDB_OK;
    }
    embeddb_lock_release(state);
    return res;
}

int8_t embedDBGetKeyRange(embedDBState *state, void *outMinKey, void *outMaxKey) {
    if (state == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    void *writeBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
    count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
    bool hasDiskPages = (state->nextDataPageId > state->minDataPageId);

    if ((!hasDiskPages && wbCount == 0U) || state->hasLastKey == 0U) {
        embeddb_lock_release(state);
        return EMBEDDB_ERR_NOT_FOUND;
    }

    if (outMinKey != NULL) {
        if (hasDiskPages) {
            if (readPage(state, state->minDataPageId % state->numDataPages) != 0) {
                embeddb_lock_release(state);
                return EMBEDDB_ERR_IO;
            }
            void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
            memcpy(outMinKey, embedDBGetMinKey(state, readBuf), state->keySize);
        } else {
            memcpy(outMinKey, embedDBGetMinKey(state, writeBuf), state->keySize);
        }
    }

    if (outMaxKey != NULL) {
        memcpy(outMaxKey, state->lastKey, state->keySize);
    }
    embeddb_lock_release(state);
    return EMBEDDB_OK;
}

int8_t embedDBGetStats(const embedDBState *state, embedDBStats *outStats) {
    if (state == NULL || outStats == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    outStats->numReads = state->numReads;
    outStats->bufferHits = state->bufferHits;
    outStats->numWrites = state->numWrites;
    outStats->numIdxReads = state->numIdxReads;
    outStats->numIdxWrites = state->numIdxWrites;
    outStats->numDataPagesUsed = (state->nextDataPageId >= state->minDataPageId)
                                     ? (state->nextDataPageId - state->minDataPageId)
                                     : 0U;
    outStats->numDataPagesTotal = state->numDataPages;
    outStats->totalRecords = state->totalRecords;
    outStats->maxError = state->maxError;
    embeddb_lock_release(state);
    return EMBEDDB_OK;
}

/* ===== Block 4 Surgical Capabilities: RangeSummary, IteratorSkip, CopyFiltered ===== */

static int32_t find_first_rec_ge_in_page(embedDBState *state, const void *buf, const void *minKey) {
    count_t recCount = EMBEDDB_GET_COUNT(buf);
    if (recCount == 0U) {
        return -1;
    }
    int32_t lo = 0;
    int32_t hi = (int32_t)recCount - 1;
    int32_t ans = -1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        void *midKey = (int8_t *)buf + state->headerSize + (size_t)mid * (size_t)state->recordSize;
        if (state->compareKey(midKey, (void *)minKey) >= 0) {
            ans = mid;
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }
    return ans;
}

static id_t find_first_disk_page_ge(embedDBState *state, const void *minKey) {
    if (state->nextDataPageId <= state->minDataPageId) {
        return EMBEDDB_INVALID_PAGE_ID;
    }
    void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    id_t loPage = state->minDataPageId;
    id_t hiPage = state->nextDataPageId - 1U;

    if (state->spl != NULL && state->spl->count != 0 && !EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        id_t loc = 0, low = 0, high = 0;
        splineFind(state->spl, (void *)minKey, state->compareKey, &loc, &low, &high);
        id_t clampedLo = (low < loPage) ? loPage : ((low > hiPage) ? hiPage : low);
        id_t clampedHi = (high < loPage) ? loPage : ((high > hiPage) ? hiPage : high);
        if (readPage(state, clampedLo % state->numDataPages) == 0 &&
            state->compareKey(embedDBGetMaxKey(state, readBuf), (void *)minKey) < 0) {
            loPage = (clampedLo < hiPage) ? (clampedLo + 1U) : hiPage;
        }
        if (clampedHi >= loPage && readPage(state, clampedHi % state->numDataPages) == 0 &&
            state->compareKey(embedDBGetMaxKey(state, readBuf), (void *)minKey) >= 0) {
            hiPage = clampedHi;
        }
    }

    id_t bestPage = EMBEDDB_INVALID_PAGE_ID;
    while (loPage <= hiPage) {
        id_t mid = loPage + (hiPage - loPage) / 2U;
        if (readPage(state, mid % state->numDataPages) != 0) {
            return EMBEDDB_INVALID_PAGE_ID;
        }
        if (state->compareKey(embedDBGetMaxKey(state, readBuf), (void *)minKey) >= 0) {
            bestPage = mid;
            if (mid == loPage) {
                break;
            }
            hiPage = mid - 1U;
        } else {
            if (mid == hiPage) {
                break;
            }
            loPage = mid + 1U;
        }
    }
    return bestPage;
}

static id_t find_last_disk_page_le(embedDBState *state, const void *maxKey) {
    if (state->nextDataPageId <= state->minDataPageId) {
        return EMBEDDB_INVALID_PAGE_ID;
    }
    void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    id_t loPage = state->minDataPageId;
    id_t hiPage = state->nextDataPageId - 1U;

    if (state->spl != NULL && state->spl->count != 0 && !EMBEDDB_USING_BINARY_SEARCH(state->parameters)) {
        id_t loc = 0, low = 0, high = 0;
        splineFind(state->spl, (void *)maxKey, state->compareKey, &loc, &low, &high);
        id_t clampedHi = (high > hiPage) ? hiPage : high;
        if (clampedHi >= loPage && readPage(state, clampedHi % state->numDataPages) == 0) {
            if (state->compareKey(embedDBGetMaxKey(state, readBuf), (void *)maxKey) >= 0) {
                hiPage = clampedHi;
                if (low > loPage && low <= hiPage && readPage(state, low % state->numDataPages) == 0 &&
                    state->compareKey(embedDBGetMinKey(state, readBuf), (void *)maxKey) <= 0) {
                    loPage = low;
                }
            } else {
                loPage = clampedHi;
            }
        }
    }

    id_t bestPage = EMBEDDB_INVALID_PAGE_ID;
    while (loPage <= hiPage) {
        id_t mid = loPage + (hiPage - loPage) / 2U;
        if (readPage(state, mid % state->numDataPages) != 0) {
            if (mid == 0U) {
                break;
            }
            hiPage = mid - 1U;
            continue;
        }
        if (state->compareKey(embedDBGetMinKey(state, readBuf), (void *)maxKey) <= 0) {
            bestPage = mid;
            if (mid == hiPage) {
                break;
            }
            loPage = mid + 1U;
        } else {
            if (mid == loPage) {
                break;
            }
            hiPage = mid - 1U;
        }
    }
    return bestPage;
}

static int8_t embeddb_get_range_summary_unlocked(embedDBState *state, const void *minKey, const void *maxKey,
                                                 uint64_t *outCount, void *outFirstKey, void *outLastKey) {
    if (minKey != NULL && maxKey != NULL && state->compareKey((void *)minKey, (void *)maxKey) > 0) {
        return EMBEDDB_OK;
    }

    void *writeBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
    void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
    bool hasDisk = (state->nextDataPageId > state->minDataPageId);

    if (!hasDisk && wbCount == 0U) {
        return EMBEDDB_OK;
    }

    /* 1. Locate start (startPage, startRec) */
    id_t startPage = EMBEDDB_INVALID_PAGE_ID;
    int32_t startRec = -1;
    count_t startPageCount = 0;
    uint8_t firstKeyTmp[8];
    memset(firstKeyTmp, 0, sizeof(firstKeyTmp));

    if (minKey == NULL) {
        if (hasDisk) {
            startPage = state->minDataPageId;
            if (readPage(state, startPage % state->numDataPages) != 0) {
                return EMBEDDB_ERR_IO;
            }
            startPageCount = EMBEDDB_GET_COUNT(readBuf);
            if (startPageCount == 0U) {
                return EMBEDDB_OK;
            }
            startRec = 0;
            memcpy(firstKeyTmp, (int8_t *)readBuf + state->headerSize, state->keySize);
        } else {
            startPage = state->nextDataPageId;
            startPageCount = wbCount;
            startRec = 0;
            memcpy(firstKeyTmp, (int8_t *)writeBuf + state->headerSize, state->keySize);
        }
    } else {
        id_t p = hasDisk ? find_first_disk_page_ge(state, minKey) : EMBEDDB_INVALID_PAGE_ID;
        if (p != EMBEDDB_INVALID_PAGE_ID) {
            if (readPage(state, p % state->numDataPages) != 0) {
                return EMBEDDB_ERR_IO;
            }
            startPageCount = EMBEDDB_GET_COUNT(readBuf);
            startRec = find_first_rec_ge_in_page(state, readBuf, minKey);
            if (startRec >= 0) {
                startPage = p;
                memcpy(firstKeyTmp, (int8_t *)readBuf + state->headerSize + (size_t)startRec * state->recordSize,
                       state->keySize);
            }
        }
        if (startPage == EMBEDDB_INVALID_PAGE_ID && wbCount > 0U) {
            startRec = find_first_rec_ge_in_page(state, writeBuf, minKey);
            if (startRec >= 0) {
                startPage = state->nextDataPageId;
                startPageCount = wbCount;
                memcpy(firstKeyTmp, (int8_t *)writeBuf + state->headerSize + (size_t)startRec * state->recordSize,
                       state->keySize);
            }
        }
    }

    if (startPage == EMBEDDB_INVALID_PAGE_ID || startRec < 0) {
        return EMBEDDB_OK;
    }

    /* 2. Locate end (endPage, endRec) */
    id_t endPage = EMBEDDB_INVALID_PAGE_ID;
    int32_t endRec = -1;
    uint8_t lastKeyTmp[8];
    memset(lastKeyTmp, 0, sizeof(lastKeyTmp));

    if (maxKey == NULL) {
        if (wbCount > 0U) {
            endPage = state->nextDataPageId;
            endRec = (int32_t)wbCount - 1;
            memcpy(lastKeyTmp, (int8_t *)writeBuf + state->headerSize + (size_t)endRec * state->recordSize,
                   state->keySize);
        } else {
            endPage = state->nextDataPageId - 1U;
            if (readPage(state, endPage % state->numDataPages) != 0) {
                return EMBEDDB_ERR_IO;
            }
            count_t endCount = EMBEDDB_GET_COUNT(readBuf);
            if (endCount == 0U) {
                return EMBEDDB_OK;
            }
            endRec = (int32_t)endCount - 1;
            memcpy(lastKeyTmp, (int8_t *)readBuf + state->headerSize + (size_t)endRec * state->recordSize,
                   state->keySize);
        }
    } else {
        if (wbCount > 0U && state->compareKey(embedDBGetMinKey(state, writeBuf), (void *)maxKey) <= 0) {
            endRec = find_last_rec_le_in_page(state, writeBuf, (void *)maxKey);
            if (endRec >= 0) {
                endPage = state->nextDataPageId;
                memcpy(lastKeyTmp, (int8_t *)writeBuf + state->headerSize + (size_t)endRec * state->recordSize,
                       state->keySize);
            }
        }
        if (endPage == EMBEDDB_INVALID_PAGE_ID && hasDisk) {
            id_t p = find_last_disk_page_le(state, maxKey);
            if (p != EMBEDDB_INVALID_PAGE_ID) {
                if (readPage(state, p % state->numDataPages) != 0) {
                    return EMBEDDB_ERR_IO;
                }
                endRec = find_last_rec_le_in_page(state, readBuf, (void *)maxKey);
                if (endRec >= 0) {
                    endPage = p;
                    memcpy(lastKeyTmp, (int8_t *)readBuf + state->headerSize + (size_t)endRec * state->recordSize,
                           state->keySize);
                }
            }
        }
    }

    if (endPage == EMBEDDB_INVALID_PAGE_ID || endRec < 0) {
        return EMBEDDB_OK;
    }

    if (startPage > endPage || (startPage == endPage && startRec > endRec)) {
        return EMBEDDB_OK;
    }

    /* 3. Compute exact count */
    uint64_t total = 0;
    if (startPage == endPage) {
        total = (uint64_t)(endRec - startRec + 1);
    } else {
        uint64_t startRem = (uint64_t)(startPageCount - (count_t)startRec);
        uint64_t endPart = (uint64_t)(endRec + 1);
        uint64_t midRecs = 0;
        uint64_t midPages = (uint64_t)(endPage - startPage - 1U);
        if (midPages > 0U) {
            if (!state->hasPartialFlushes) {
                midRecs = midPages * (uint64_t)state->maxRecordsPerPage;
            } else {
                for (id_t p = startPage + 1U; p < endPage; p++) {
                    if (readPage(state, p % state->numDataPages) != 0) {
                        return EMBEDDB_ERR_IO;
                    }
                    midRecs += EMBEDDB_GET_COUNT(readBuf);
                }
            }
        }
        total = startRem + midRecs + endPart;
    }

    if (outCount != NULL) {
        *outCount = total;
    }
    if (outFirstKey != NULL) {
        memcpy(outFirstKey, firstKeyTmp, state->keySize);
    }
    if (outLastKey != NULL) {
        memcpy(outLastKey, lastKeyTmp, state->keySize);
    }
    return EMBEDDB_OK;
}

int8_t embedDBGetRangeSummary(embedDBState *state, const void *minKey, const void *maxKey,
                              uint64_t *outCount, void *outFirstKey, void *outLastKey) {
    if (outCount != NULL) {
        *outCount = 0;
    }
    if (state == NULL || state->buffer == NULL || state->compareKey == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_get_range_summary_unlocked(state, minKey, maxKey, outCount, outFirstKey, outLastKey);
    embeddb_lock_release(state);
    return res;
}

static int8_t skip_with_data_filter(embedDBState *state, embedDBIterator *it, uint64_t skipCount,
                                    uint8_t isReverse, uint64_t *outSkipped) {
    uint64_t skipped = 0;
    while (skipped < skipCount) {
        if (isReverse != 0U) {
            if (it->reverseDone != 0U) {
                break;
            }
            int isWb = (it->nextDataPage == state->nextDataPageId) ? 1 : 0;
            if (isWb == 0) {
                if (it->nextDataPage < state->minDataPageId || it->nextDataPage >= state->nextDataPageId ||
                    readPage(state, it->nextDataPage % state->numDataPages) != 0) {
                    it->reverseDone = 1;
                    break;
                }
            }
            int8_t *buf = (isWb == 0)
                              ? ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize)
                              : ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize);
            count_t pageCount = EMBEDDB_GET_COUNT(buf);
            if (pageCount == 0U) {
                if (it->nextDataPage == 0U || it->nextDataPage <= state->minDataPageId) {
                    it->reverseDone = 1;
                    break;
                }
                it->nextDataPage--;
                it->nextDataRec = UINT16_MAX;
                continue;
            }
            if (it->nextDataRec >= pageCount) {
                it->nextDataRec = (uint16_t)(pageCount - 1U);
            }
            uint16_t idx = it->nextDataRec;
            void *keyPtr = buf + state->headerSize + (size_t)idx * state->recordSize;
            void *dataPtr = (int8_t *)keyPtr + state->keySize;

            if (it->minKey != NULL && state->compareKey(keyPtr, it->minKey) < 0) {
                it->reverseDone = 1;
                break;
            }
            bool matched = true;
            if (it->maxKey != NULL && state->compareKey(keyPtr, it->maxKey) > 0) {
                matched = false;
            } else if (it->minData != NULL && state->compareData(dataPtr, it->minData) < 0) {
                matched = false;
            } else if (it->maxData != NULL && state->compareData(dataPtr, it->maxData) > 0) {
                matched = false;
            }

            if (idx > 0U) {
                it->nextDataRec = (uint16_t)(idx - 1U);
            } else if (it->nextDataPage == 0U || it->nextDataPage <= state->minDataPageId) {
                it->reverseDone = 1;
            } else {
                it->nextDataPage--;
                it->nextDataRec = UINT16_MAX;
            }

            if (matched) {
                skipped++;
            }
        } else {
            if (it->nextDataPage > state->nextDataPageId) {
                break;
            }
            int isWb = (it->nextDataPage == state->nextDataPageId) ? 1 : 0;
            if (isWb == 0 && readPage(state, it->nextDataPage % state->numDataPages) != 0) {
                break;
            }
            int8_t *buf = (isWb == 0)
                              ? ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize)
                              : ((int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize);
            count_t pageCount = EMBEDDB_GET_COUNT(buf);
            if (it->nextDataRec >= pageCount) {
                it->nextDataPage++;
                it->nextDataRec = 0;
                continue;
            }
            uint16_t idx = it->nextDataRec++;
            void *keyPtr = buf + state->headerSize + (size_t)idx * state->recordSize;
            void *dataPtr = (int8_t *)keyPtr + state->keySize;

            if (it->maxKey != NULL && state->compareKey(keyPtr, it->maxKey) > 0) {
                it->nextDataPage = state->nextDataPageId + 1U;
                break;
            }
            bool matched = true;
            if (it->minKey != NULL && state->compareKey(keyPtr, it->minKey) < 0) {
                matched = false;
            } else if (it->minData != NULL && state->compareData(dataPtr, it->minData) < 0) {
                matched = false;
            } else if (it->maxData != NULL && state->compareData(dataPtr, it->maxData) > 0) {
                matched = false;
            }
            if (matched) {
                skipped++;
            }
        }
    }
    if (outSkipped != NULL) {
        *outSkipped = skipped;
    }
    return EMBEDDB_OK;
}

static int8_t embeddb_iterator_skip_unlocked(embedDBState *state, embedDBIterator *it, uint64_t skipCount,
                                             uint8_t isReverse, uint64_t *outSkipped) {
    if (skipCount == 0U) {
        return EMBEDDB_OK;
    }

    if (it->minData != NULL || it->maxData != NULL) {
        return skip_with_data_filter(state, it, skipCount, isReverse, outSkipped);
    }

    void *writeBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;
    void *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    uint64_t skipped = 0;

    if (isReverse == 0U) {
        /* Determine upper page bound once so interior pages can be jumped in O(1) */
        id_t maxValidPage = state->nextDataPageId;
        if (it->maxKey != NULL) {
            count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
            if (!(wbCount > 0U && state->compareKey(embedDBGetMinKey(state, writeBuf), it->maxKey) <= 0)) {
                id_t lastDisk = find_last_disk_page_le(state, it->maxKey);
                if (lastDisk == EMBEDDB_INVALID_PAGE_ID) {
                    it->nextDataPage = state->nextDataPageId + 1U;
                    return EMBEDDB_OK;
                }
                maxValidPage = lastDisk;
            }
        }

        /* Advance past any pages completely < minKey without counting them */
        if (it->minKey != NULL) {
            while (it->nextDataPage <= maxValidPage) {
                bool isWb = (it->nextDataPage == state->nextDataPageId);
                void *buf = isWb ? writeBuf : readBuf;
                if (!isWb && readPage(state, it->nextDataPage % state->numDataPages) != 0) {
                    it->nextDataPage = state->nextDataPageId + 1U;
                    return EMBEDDB_OK;
                }
                count_t pc = EMBEDDB_GET_COUNT(buf);
                if (pc == 0U || state->compareKey(embedDBGetMaxKey(state, buf), it->minKey) < 0) {
                    it->nextDataPage++;
                    it->nextDataRec = 0;
                    continue;
                }
                int32_t firstGe = find_first_rec_ge_in_page(state, buf, it->minKey);
                if (firstGe < 0) {
                    it->nextDataPage++;
                    it->nextDataRec = 0;
                    continue;
                }
                if ((uint16_t)firstGe > it->nextDataRec) {
                    it->nextDataRec = (uint16_t)firstGe;
                }
                break;
            }
        }

        while (skipped < skipCount && it->nextDataPage <= maxValidPage) {
            bool isWb = (it->nextDataPage == state->nextDataPageId);

            /* O(1) multi-page jump across full interior pages strictly before maxValidPage */
            if (!isWb && it->nextDataRec == 0U && !state->hasPartialFlushes && it->nextDataPage < maxValidPage) {
                id_t fullLimit = (maxValidPage < state->nextDataPageId) ? maxValidPage : (state->nextDataPageId - 1U);
                if (it->nextDataPage < fullLimit) {
                    uint64_t availPages = (uint64_t)(fullLimit - it->nextDataPage);
                    uint64_t wantPages = (skipCount - skipped) / (uint64_t)state->maxRecordsPerPage;
                    uint64_t jump = EMBEDDB_MIN(availPages, wantPages);
                    if (jump > 0U) {
                        it->nextDataPage += (id_t)jump;
                        skipped += jump * (uint64_t)state->maxRecordsPerPage;
                        continue;
                    }
                }
            }

            void *buf = isWb ? writeBuf : readBuf;
            if (!isWb && readPage(state, it->nextDataPage % state->numDataPages) != 0) {
                break;
            }
            count_t pc = EMBEDDB_GET_COUNT(buf);
            if (pc == 0U || it->nextDataRec >= pc) {
                it->nextDataPage++;
                it->nextDataRec = 0;
                continue;
            }

            int32_t lastValid = (int32_t)pc - 1;
            if (it->maxKey != NULL && it->nextDataPage == maxValidPage) {
                lastValid = find_last_rec_le_in_page(state, buf, it->maxKey);
                if (lastValid < (int32_t)it->nextDataRec) {
                    it->nextDataPage = state->nextDataPageId + 1U;
                    break;
                }
            }

            uint64_t avail = (uint64_t)(lastValid - (int32_t)it->nextDataRec + 1);
            if (skipped + avail <= skipCount) {
                skipped += avail;
                if (lastValid < (int32_t)pc - 1) {
                    it->nextDataPage = state->nextDataPageId + 1U;
                    break;
                }
                it->nextDataPage++;
                it->nextDataRec = 0;
            } else {
                uint64_t rem = skipCount - skipped;
                it->nextDataRec = (uint16_t)(it->nextDataRec + rem);
                skipped = skipCount;
                break;
            }
        }
    } else {
        if (it->reverseDone != 0U) {
            return EMBEDDB_OK;
        }

        /* Determine lower page bound once so interior pages can be jumped in O(1) */
        id_t minValidPage = state->minDataPageId;
        if (it->minKey != NULL) {
            id_t firstDisk = find_first_disk_page_ge(state, it->minKey);
            if (firstDisk != EMBEDDB_INVALID_PAGE_ID) {
                minValidPage = firstDisk;
            } else {
                count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
                if (wbCount > 0U && state->compareKey(embedDBGetMaxKey(state, writeBuf), it->minKey) >= 0) {
                    minValidPage = state->nextDataPageId;
                } else {
                    it->reverseDone = 1;
                    return EMBEDDB_OK;
                }
            }
        }

        while (skipped < skipCount && it->reverseDone == 0U) {
            bool isWb = (it->nextDataPage == state->nextDataPageId);
            if (!isWb && (it->nextDataPage < minValidPage || it->nextDataPage >= state->nextDataPageId)) {
                it->reverseDone = 1;
                break;
            }

            /* O(1) multi-page backward jump across full interior disk pages strictly above minValidPage */
            if (!isWb && it->nextDataRec == UINT16_MAX && !state->hasPartialFlushes &&
                it->nextDataPage > minValidPage && it->nextDataPage < state->nextDataPageId - 1U) {
                uint64_t availPages = (uint64_t)(it->nextDataPage - minValidPage);
                uint64_t wantPages = (skipCount - skipped) / (uint64_t)state->maxRecordsPerPage;
                uint64_t jump = EMBEDDB_MIN(availPages, wantPages);
                if (jump > 0U) {
                    it->nextDataPage -= (id_t)jump;
                    skipped += jump * (uint64_t)state->maxRecordsPerPage;
                    continue;
                }
            }

            void *buf = isWb ? writeBuf : readBuf;
            if (!isWb && readPage(state, it->nextDataPage % state->numDataPages) != 0) {
                it->reverseDone = 1;
                break;
            }
            count_t pc = EMBEDDB_GET_COUNT(buf);
            if (pc == 0U) {
                if (it->nextDataPage == 0U || it->nextDataPage <= minValidPage) {
                    it->reverseDone = 1;
                    break;
                }
                it->nextDataPage--;
                it->nextDataRec = UINT16_MAX;
                continue;
            }

            uint16_t curRec = (it->nextDataRec >= pc) ? (uint16_t)(pc - 1U) : it->nextDataRec;
            int32_t firstValid = 0;
            if (it->minKey != NULL && it->nextDataPage == minValidPage) {
                firstValid = find_first_rec_ge_in_page(state, buf, it->minKey);
                if (firstValid < 0 || firstValid > (int32_t)curRec) {
                    it->reverseDone = 1;
                    break;
                }
            }

            uint64_t avail = (uint64_t)((int32_t)curRec - firstValid + 1);
            if (skipped + avail <= skipCount) {
                skipped += avail;
                if (firstValid > 0 || it->nextDataPage == 0U || it->nextDataPage <= minValidPage) {
                    it->reverseDone = 1;
                    break;
                }
                it->nextDataPage--;
                it->nextDataRec = UINT16_MAX;
            } else {
                uint64_t rem = skipCount - skipped;
                it->nextDataRec = (uint16_t)(curRec - rem);
                skipped = skipCount;
                break;
            }
        }
    }

    if (outSkipped != NULL) {
        *outSkipped = skipped;
    }
    return EMBEDDB_OK;
}

int8_t embedDBIteratorSkip(embedDBState *state, embedDBIterator *it, uint64_t skipCount,
                           uint8_t isReverse, uint64_t *outSkipped) {
    if (outSkipped != NULL) {
        *outSkipped = 0;
    }
    if (state == NULL || it == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (skipCount == 0U) {
        return EMBEDDB_OK;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        it->lastError = EMBEDDB_ERR_BUSY;
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_iterator_skip_unlocked(state, it, skipCount, isReverse, outSkipped);
    embeddb_lock_release(state);
    return res;
}

int8_t embedDBCopyFiltered(embedDBState *src, embedDBState *dst, embedDBFilterFn predicate,
                           void *userCtx, uint64_t *outKept, uint64_t *outDropped) {
    if (outKept != NULL) {
        *outKept = 0;
    }
    if (outDropped != NULL) {
        *outDropped = 0;
    }
    if (src == NULL || dst == NULL || src->buffer == NULL || dst->buffer == NULL) {
        return EMBEDDB_ERR_NULL;
    }
    if (src == dst || src->keySize != dst->keySize || src->dataSize != dst->dataSize) {
        return EMBEDDB_ERR_INVALID_ARG;
    }

    if (embeddb_lock_acquire(src) != EMBEDDB_OK) {
        return EMBEDDB_ERR_BUSY;
    }

    /* Detect shared lock instance between src and dst to remain deadlock-free with non-recursive mutexes */
    bool sameLock = (src->lockInterface != NULL && dst->lockInterface != NULL &&
                     src->lockInterface->lock == dst->lockInterface->lock &&
                     src->lockInterface->ctx == dst->lockInterface->ctx);
    if (!sameLock && embeddb_lock_acquire(dst) != EMBEDDB_OK) {
        embeddb_lock_release(src);
        return EMBEDDB_ERR_BUSY;
    }

    int8_t res = EMBEDDB_OK;
    uint64_t kept = 0;
    uint64_t dropped = 0;
    int8_t *readBuf = (int8_t *)src->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * src->pageSize;
    int8_t *writeBuf = (int8_t *)src->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * src->pageSize;

    /* 1. Committed disk pages in ascending logical order */
    for (id_t p = src->minDataPageId; p < src->nextDataPageId; p++) {
        int8_t rdRes = readPage(src, p % src->numDataPages);
        if (rdRes != 0) {
            res = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
            goto done;
        }
        count_t pc = EMBEDDB_GET_COUNT(readBuf);
        for (count_t r = 0; r < pc; r++) {
            void *keyPtr = readBuf + src->headerSize + (size_t)r * src->recordSize;
            void *dataPtr = (int8_t *)keyPtr + src->keySize;
            if (predicate == NULL || predicate(keyPtr, dataPtr, userCtx) != 0) {
                int8_t putRes = embeddb_put_unlocked(dst, keyPtr, dataPtr);
                if (putRes != EMBEDDB_OK) {
                    res = putRes;
                    goto done;
                }
                kept++;
            } else {
                dropped++;
            }
        }
    }

    /* 2. Unflushed write buffer records */
    count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
    for (count_t r = 0; r < wbCount; r++) {
        void *keyPtr = writeBuf + src->headerSize + (size_t)r * src->recordSize;
        void *dataPtr = (int8_t *)keyPtr + src->keySize;
        if (predicate == NULL || predicate(keyPtr, dataPtr, userCtx) != 0) {
            int8_t putRes = embeddb_put_unlocked(dst, keyPtr, dataPtr);
            if (putRes != EMBEDDB_OK) {
                res = putRes;
                goto done;
            }
            kept++;
        } else {
            dropped++;
        }
    }

done:
    if (!sameLock) {
        embeddb_lock_release(dst);
    }
    embeddb_lock_release(src);
    if (res == EMBEDDB_OK) {
        if (outKept != NULL) {
            *outKept = kept;
        }
        if (outDropped != NULL) {
            *outDropped = dropped;
        }
    }
    return res;
}

static int8_t embeddb_verify_unlocked(embedDBState *state, embedDBVerifyReport *rep) {
    memset(rep, 0, sizeof(*rep));
    rep->firstBadPage = EMBEDDB_INVALID_PAGE_ID;
    rep->status = EMBEDDB_OK;

    int8_t *readBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_READ_BUFFER * state->pageSize;
    int8_t *writeBuf = (int8_t *)state->buffer + (size_t)EMBEDDB_DATA_WRITE_BUFFER * state->pageSize;

    uint8_t prevKey[8];
    memset(prevKey, 0, sizeof(prevKey));
    bool hasPrevKey = false;

    /* 1. Verify all committed data pages in [minDataPageId, nextDataPageId - 1] */
    for (id_t p = state->minDataPageId; p < state->nextDataPageId; p++) {
        rep->pagesChecked++;
        int8_t rdRes = readPage(state, p % state->numDataPages);
        if (rdRes != 0) {
            rep->corruptPages++;
            if (rep->firstBadPage == EMBEDDB_INVALID_PAGE_ID) {
                rep->firstBadPage = p;
            }
            rep->status = (rdRes == EMBEDDB_ERR_CORRUPT) ? EMBEDDB_ERR_CORRUPT : EMBEDDB_ERR_IO;
            hasPrevKey = false;
            continue;
        }

        id_t storedLogical = 0;
        memcpy(&storedLogical, readBuf, sizeof(id_t));
        count_t pc = EMBEDDB_GET_COUNT(readBuf);
        if (storedLogical != p || pc == 0U || pc > state->maxRecordsPerPage) {
            rep->corruptPages++;
            if (rep->firstBadPage == EMBEDDB_INVALID_PAGE_ID) {
                rep->firstBadPage = p;
            }
            rep->status = EMBEDDB_ERR_CORRUPT;
            hasPrevKey = false;
            continue;
        }

        for (count_t r = 0; r < pc; r++) {
            void *keyPtr = readBuf + state->headerSize + (size_t)r * state->recordSize;
            if (hasPrevKey && state->compareKey(keyPtr, prevKey) != 1) {
                rep->orderViolations++;
                if (rep->firstBadPage == EMBEDDB_INVALID_PAGE_ID) {
                    rep->firstBadPage = p;
                }
                if (rep->status == EMBEDDB_OK) {
                    rep->status = EMBEDDB_ERR_CORRUPT;
                }
            }
            memcpy(prevKey, keyPtr, state->keySize);
            hasPrevKey = true;
            rep->recordsChecked++;
        }
    }

    /* 2. Verify unflushed write buffer records */
    count_t wbCount = EMBEDDB_GET_COUNT(writeBuf);
    if (wbCount > state->maxRecordsPerPage) {
        rep->corruptPages++;
        if (rep->firstBadPage == EMBEDDB_INVALID_PAGE_ID) {
            rep->firstBadPage = state->nextDataPageId;
        }
        rep->status = EMBEDDB_ERR_CORRUPT;
        return rep->status;
    }

    for (count_t r = 0; r < wbCount; r++) {
        void *keyPtr = writeBuf + state->headerSize + (size_t)r * state->recordSize;
        if (hasPrevKey && state->compareKey(keyPtr, prevKey) != 1) {
            rep->orderViolations++;
            if (rep->firstBadPage == EMBEDDB_INVALID_PAGE_ID) {
                rep->firstBadPage = state->nextDataPageId;
            }
            if (rep->status == EMBEDDB_OK) {
                rep->status = EMBEDDB_ERR_CORRUPT;
            }
        }
        memcpy(prevKey, keyPtr, state->keySize);
        hasPrevKey = true;
        rep->recordsChecked++;
    }

    return rep->status;
}

int8_t embedDBVerify(embedDBState *state, embedDBVerifyReport *outReport) {
    embedDBVerifyReport localRep;
    embedDBVerifyReport *rep = (outReport != NULL) ? outReport : &localRep;
    memset(rep, 0, sizeof(*rep));
    rep->firstBadPage = EMBEDDB_INVALID_PAGE_ID;

    if (state == NULL || state->buffer == NULL || state->compareKey == NULL) {
        rep->status = EMBEDDB_ERR_NULL;
        return EMBEDDB_ERR_NULL;
    }
    if (embeddb_lock_acquire(state) != EMBEDDB_OK) {
        rep->status = EMBEDDB_ERR_BUSY;
        return EMBEDDB_ERR_BUSY;
    }
    int8_t res = embeddb_verify_unlocked(state, rep);
    embeddb_lock_release(state);
    return res;
}
