/******************************************************************************/
/**
 * @file        spline.c
 * @author      EmbedDB Team (See Authors.md)
 * @brief       Implementation of spline.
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

#include "spline.h"

#include <inttypes.h>
#ifndef EMBEDDB_NO_STDIO
#include <stdio.h>
#endif
#include <stdlib.h>
#include <string.h>

#if defined(ARDUINO)
#include "serial_c_iface.h"
#endif

static void *spline_alloc(const embedDBAllocator *alloc, size_t size) {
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

static void spline_free(const embedDBAllocator *alloc, void *ptr) {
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

int8_t splineInitWithAllocator(spline *spl, id_t size, size_t maxError, uint8_t keySize, const embedDBAllocator *allocator) {
    if (spl == NULL || size == 0U || keySize == 0U) {
        return -1;
    }
    uint8_t pointSize = (uint8_t)(sizeof(uint32_t) + keySize);
    memset(spl, 0, sizeof(*spl));
    spl->eraseSize = 1;
    spl->size = size;
    spl->maxError = maxError;
    spl->keySize = keySize;
    spl->allocator = allocator;

    spl->points = spline_alloc(allocator, (size_t)pointSize * size);
    spl->lastKey = spline_alloc(allocator, keySize);
    spl->lower = spline_alloc(allocator, pointSize);
    spl->upper = spline_alloc(allocator, pointSize);
    spl->firstSplinePoint = spline_alloc(allocator, pointSize);

    if (spl->points == NULL || spl->lastKey == NULL || spl->lower == NULL ||
        spl->upper == NULL || spl->firstSplinePoint == NULL) {
        splineClose(spl);
        return -1;
    }
    return 0;
}

/**
 * @brief    Initialize a spline structure with given maximum size and error.
 * @param    spl        Spline structure
 * @param    size       Maximum size of spline
 * @param    maxError   Maximum error allowed in spline
 * @param    keySize    Size of key in bytes
 */
void splineInit(spline *spl, id_t size, size_t maxError, uint8_t keySize) {
    (void)splineInitWithAllocator(spl, size, maxError, keySize, NULL);
}

/**
 * @brief    Exact 64x64 -> 128-bit unsigned multiplication (portable ISO C11).
 */
static inline void spline_mul_u64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo) {
    uint64_t a_lo = (uint32_t)a;
    uint64_t a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b;
    uint64_t b_hi = b >> 32;

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;

    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    *lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    *hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}

/**
 * @brief    Overflow-free signed cross-product comparison of (y1 * x2) vs (y2 * x1).
 * @return   1 if y1*x2 > y2*x1, -1 if y1*x2 < y2*x1, 0 if equal.
 */
static inline int8_t spline_compare_cross(uint64_t x1, int64_t y1, uint64_t x2, int64_t y2) {
    int neg1 = (y1 < 0 && x2 > 0);
    int neg2 = (y2 < 0 && x1 > 0);
    if (neg1 != neg2) {
        return neg1 ? -1 : 1;
    }

    uint64_t abs_y1 = (y1 < 0) ? ((uint64_t)(-(y1 + 1)) + 1ULL) : (uint64_t)y1;
    uint64_t abs_y2 = (y2 < 0) ? ((uint64_t)(-(y2 + 1)) + 1ULL) : (uint64_t)y2;

    uint64_t hi1 = 0, lo1 = 0, hi2 = 0, lo2 = 0;
    spline_mul_u64(abs_y1, x2, &hi1, &lo1);
    spline_mul_u64(abs_y2, x1, &hi2, &lo2);

    int cmp = 0;
    if (hi1 != hi2) {
        cmp = (hi1 > hi2) ? 1 : -1;
    } else if (lo1 != lo2) {
        cmp = (lo1 > lo2) ? 1 : -1;
    }
    return neg1 ? (int8_t)(-cmp) : (int8_t)cmp;
}

/**
 * @brief    Check if first line is to the left (counter-clockwise) of the second.
 */
static inline int8_t splineIsLeft(uint64_t x1, int64_t y1, uint64_t x2, int64_t y2) {
    return (spline_compare_cross(x1, y1, x2, y2) > 0) ? 1 : 0;
}

/**
 * @brief    Check if first line is to the right (clockwise) of the second.
 */
static inline int8_t splineIsRight(uint64_t x1, int64_t y1, uint64_t x2, int64_t y2) {
    return (spline_compare_cross(x1, y1, x2, y2) < 0) ? 1 : 0;
}

/**
 * @brief   Adds point to spline structure
 * @param   spl     Spline structure
 * @param   key     Data key to be added (must be incrementing)
 * @param   page    Page number for spline point to add
 */
void splineAdd(spline *spl, void *key, uint32_t page) {
    spl->numAddCalls++;
    /* Check if no spline points are currently empty */
    if (spl->numAddCalls == 1) {
        /* Add first point in data set to spline. */
        void *firstPoint = splinePointLocation(spl, 0);
        memcpy(firstPoint, key, spl->keySize);
        memcpy(((int8_t *)firstPoint + spl->keySize), &page, sizeof(uint32_t));
        /* Log first point for wrap around purposes */
        memcpy(spl->firstSplinePoint, key, spl->keySize);
        memcpy(((int8_t *)spl->firstSplinePoint + spl->keySize), &page, sizeof(uint32_t));
        spl->count++;
        memcpy(spl->lastKey, key, spl->keySize);
        return;
    }

    /* Check if there is only one spline point (need to initialize upper and lower limits using 2nd point) */
    if (spl->numAddCalls == 2) {
        /* Initialize upper and lower limits using second (unique) data point */
        memcpy(spl->lower, key, spl->keySize);
        uint32_t lowerPage = page < spl->maxError ? 0 : page - spl->maxError;
        memcpy(((int8_t *)spl->lower + spl->keySize), &lowerPage, sizeof(uint32_t));
        memcpy(spl->upper, key, spl->keySize);
        uint32_t upperPage = page + spl->maxError;
        memcpy(((int8_t *)spl->upper + spl->keySize), &upperPage, sizeof(uint32_t));
        memcpy(spl->lastKey, key, spl->keySize);
        spl->lastLoc = page;
    }

    /* Skip duplicates */
    uint64_t keyVal = 0, lastKeyVal = 0;
    memcpy(&keyVal, key, spl->keySize);
    memcpy(&lastKeyVal, spl->lastKey, spl->keySize);

    if (keyVal <= lastKeyVal && spl->numAddCalls != 2)
        return;

    /* Last point added to spline, check if previous point is temporary - overwrite previous point if temporary */
    if (spl->tempLastPoint != 0) {
        spl->count--;
    }

    uint32_t lastPage = 0;
    uint64_t lastPointKey = 0, upperKey = 0, lowerKey = 0;
    void *lastPointLocation = splinePointLocation(spl, spl->count - 1);
    memcpy(&lastPointKey, lastPointLocation, spl->keySize);
    memcpy(&upperKey, spl->upper, spl->keySize);
    memcpy(&lowerKey, spl->lower, spl->keySize);
    memcpy(&lastPage, (int8_t *)lastPointLocation + spl->keySize, sizeof(uint32_t));

    uint64_t xdiff = 0, upperXDiff = 0, lowerXDiff = 0;
    uint32_t upperPageVal = 0, lowerPageVal = 0;
    memcpy(&upperPageVal, (int8_t *)spl->upper + spl->keySize, sizeof(uint32_t));
    memcpy(&lowerPageVal, (int8_t *)spl->lower + spl->keySize, sizeof(uint32_t));

    xdiff = keyVal - lastPointKey;
    int64_t ydiff = (int64_t)page - (int64_t)lastPage;
    upperXDiff = upperKey - lastPointKey;
    int64_t upperYDiff = (int64_t)upperPageVal - (int64_t)lastPage;
    lowerXDiff = lowerKey - lastPointKey;
    int64_t lowerYDiff = (int64_t)lowerPageVal - (int64_t)lastPage;

    if (spl->count >= spl->size) {
        (void)splineErase(spl, spl->eraseSize);
    }

    /* Check if next point still in error corridor */
    if (splineIsLeft(xdiff, ydiff, upperXDiff, upperYDiff) == 1 ||
        splineIsRight(xdiff, ydiff, lowerXDiff, lowerYDiff) == 1) {
        /* Point is not in error corridor. Add previous point to spline. */
        void *nextSplinePoint = splinePointLocation(spl, spl->count);
        memcpy(nextSplinePoint, spl->lastKey, spl->keySize);
        memcpy((int8_t *)nextSplinePoint + spl->keySize, &spl->lastLoc, sizeof(uint32_t));
        spl->count++;
        spl->tempLastPoint = 0;

        /* Update upper and lower limits. */
        memcpy(spl->lower, key, spl->keySize);
        uint32_t lowerPage = page < spl->maxError ? 0 : page - spl->maxError;
        memcpy((int8_t *)spl->lower + spl->keySize, &lowerPage, sizeof(uint32_t));
        memcpy(spl->upper, key, spl->keySize);
        uint32_t upperPage = page + spl->maxError;
        memcpy((int8_t *)spl->upper + spl->keySize, &upperPage, sizeof(uint32_t));

        /* If we add a point, we might need to erase again */
        if (spl->count >= spl->size) {
            (void)splineErase(spl, spl->eraseSize);
        }

    } else {
        /* Check if must update upper or lower limits */
        uint32_t candUpperPage = page + spl->maxError;
        uint32_t candLowerPage = page < spl->maxError ? 0 : page - spl->maxError;
        int64_t candUpperYDiff = (int64_t)candUpperPage - (int64_t)lastPage;
        int64_t candLowerYDiff = (int64_t)candLowerPage - (int64_t)lastPage;

        /* Upper limit */
        if (splineIsLeft(upperXDiff, upperYDiff, xdiff, candUpperYDiff) == 1) {
            memcpy(spl->upper, key, spl->keySize);
            memcpy((int8_t *)spl->upper + spl->keySize, &candUpperPage, sizeof(uint32_t));
        }

        /* Lower limit */
        if (splineIsRight(lowerXDiff, lowerYDiff, xdiff, candLowerYDiff) == 1) {
            memcpy(spl->lower, key, spl->keySize);
            memcpy((int8_t *)spl->lower + spl->keySize, &candLowerPage, sizeof(uint32_t));
        }
    }

    spl->lastLoc = page;

    /* Add last key on spline if not already there. */
    /* This will get overwritten the next time a new spline point is added */
    memcpy(spl->lastKey, key, spl->keySize);
    void *tempSplinePoint = splinePointLocation(spl, spl->count);
    memcpy(tempSplinePoint, spl->lastKey, spl->keySize);
    memcpy((int8_t *)tempSplinePoint + spl->keySize, &spl->lastLoc, sizeof(uint32_t));
    spl->count++;

    spl->tempLastPoint = 1;
}

/**
 * @brief   Removes points from the spline
 * @param   spl         The spline structure to search
 * @param   numPoints   The number of points to remove from the spline
 * @return  Returns zero if successful and one if not
 */
int splineErase(spline *spl, uint32_t numPoints) {
    /* If the user tries to delete more points than they allocated or deleting would only leave one spline point */
    if (numPoints > spl->count || spl->count - numPoints == 1)
        return 1;
    if (numPoints == 0)
        return 0;

    spl->count -= numPoints;
    spl->pointsStartIndex = (spl->pointsStartIndex + numPoints) % spl->size;
    if (spl->count == 0)
        spl->numAddCalls = 0;
    return 0;
}

/**
 * @brief	Builds a spline structure given a sorted data set. GreedySplineCorridor
 * implementation from "Smooth interpolating histograms with error guarantees"
 * (BNCOD'08) by T. Neumann and S. Michel.
 * @param	spl			Spline structure
 * @param	data		Array of sorted data
 * @param	size		Number of values in array
 * @param	maxError	Maximum error for each spline
 */
void splineBuild(spline *spl, void **data, id_t size, size_t maxError) {
    spl->maxError = maxError;

    for (id_t i = 0; i < size; i++) {
        void *key;
        memcpy(&key, data + i, sizeof(void *));
        splineAdd(spl, key, i);
    }
}

/**
 * @brief    Print a spline structure.
 * @param    spl     Spline structure
 */
void splinePrint(spline *spl) {
#ifndef EMBEDDB_NO_STDIO
    if (spl == NULL) {
        printf("No spline to print.\n");
        return;
    }
    printf("Spline max error (%" PRIu32 "):\n", spl->maxError);
    printf("Spline points (%zu):\n", spl->count);
    uint64_t keyVal = 0;
    uint32_t page = 0;
    for (id_t i = 0; i < spl->count; i++) {
        void *point = splinePointLocation(spl, i);
        memcpy(&keyVal, point, spl->keySize);
        memcpy(&page, (int8_t *)point + spl->keySize, sizeof(uint32_t));
        printf("[%" PRIu32 "]: (%" PRIu64 ", %" PRIu32 ")\n", i, keyVal, page);
    }
    printf("\n");
#else
    (void)spl;
#endif
}

/**
 * @brief    Return spline structure size in bytes.
 * @param    spl     Spline structure
 * @return   size of the spline in bytes
 */
uint32_t splineSize(spline *spl) {
    return sizeof(spline) + (spl->size * (spl->keySize + sizeof(uint32_t)));
}

/**
 * @brief	Performs an iterative binary search on the spline points for a key (O(1) stack).
 */
size_t pointsBinarySearch(spline *spl, int low, int high, void *key, int8_t compareKey(void *, void *)) {
    while (high >= low) {
        int32_t mid = low + (high - low) / 2;

        /* If mid is zero, low = 0 and high <= 1 => upper bound of segment 0 is index 1. */
        if (mid == 0) {
            return 1;
        }

        void *midSplinePoint = splinePointLocation(spl, (size_t)mid);
        void *midSplineMinusOnePoint = splinePointLocation(spl, (size_t)(mid - 1));

        int8_t cmpMid = compareKey(midSplinePoint, key);
        if (cmpMid >= 0 && compareKey(midSplineMinusOnePoint, key) <= 0) {
            return (size_t)mid;
        }

        if (cmpMid > 0) {
            high = mid - 1;
        } else {
            low = mid + 1;
        }
    }

    int32_t mid = low + (high - low) / 2;
    if (mid >= high) {
        return (high < 1) ? 1U : (size_t)high;
    }
    return (low < 1) ? 1U : (size_t)low;
}

/**
 * @brief	Estimate the page number of a given key
 * @param	spl			The spline structure to search
 * @param	key			The key to search for
 * @param	compareKey	Function to compare keys
 * @param	loc			A return value for the best estimate of which page the key is on
 * @param	low			A return value for the smallest page that it could be on
 * @param	high		A return value for the largest page it could be on
 */
void splineFind(spline *spl, void *key, int8_t compareKey(void *, void *), id_t *loc, id_t *low, id_t *high) {
    if (spl == NULL || key == NULL || compareKey == NULL || loc == NULL || low == NULL || high == NULL || spl->count == 0) {
        if (loc != NULL) {
            *loc = 0;
        }
        if (low != NULL) {
            *low = 0;
        }
        if (high != NULL) {
            *high = 0;
        }
        return;
    }

    size_t pointIdx;
    uint64_t keyVal = 0;
    void *smallestSplinePoint = splinePointLocation(spl, 0);
    void *largestSplinePoint = splinePointLocation(spl, spl->count - 1);
    memcpy(&keyVal, key, spl->keySize);

    if (compareKey(key, smallestSplinePoint) < 0 || spl->count <= 1) {
        // Key is smaller than any we have on record
        uint32_t lowEstimate = 0, highEstimate = 0, locEstimate = 0;
        memcpy(&lowEstimate, (int8_t *)spl->firstSplinePoint + spl->keySize, sizeof(uint32_t));
        memcpy(&highEstimate, (int8_t *)smallestSplinePoint + spl->keySize, sizeof(uint32_t));
        locEstimate = lowEstimate + (highEstimate - lowEstimate) / 2U;

        memcpy(loc, &locEstimate, sizeof(uint32_t));
        memcpy(low, &lowEstimate, sizeof(uint32_t));
        memcpy(high, &highEstimate, sizeof(uint32_t));
        return;
    } else if (compareKey(key, largestSplinePoint) > 0) {
        memcpy(loc, (int8_t *)largestSplinePoint + spl->keySize, sizeof(uint32_t));
        memcpy(low, (int8_t *)largestSplinePoint + spl->keySize, sizeof(uint32_t));
        memcpy(high, (int8_t *)largestSplinePoint + spl->keySize, sizeof(uint32_t));
        return;
    } else {
        // Perform an iterative binary search to find the spline point above the key we're looking for
        pointIdx = pointsBinarySearch(spl, 0, (int)(spl->count - 1), key, compareKey);
    }

    // Interpolate between two spline points
    void *downKey = splinePointLocation(spl, pointIdx - 1);
    uint32_t downPage = 0;
    memcpy(&downPage, (int8_t *)downKey + spl->keySize, sizeof(uint32_t));
    void *upKey = splinePointLocation(spl, pointIdx);
    uint32_t upPage = 0;
    memcpy(&upPage, (int8_t *)upKey + spl->keySize, sizeof(uint32_t));
    uint64_t downKeyVal = 0, upKeyVal = 0;
    memcpy(&downKeyVal, downKey, spl->keySize);
    memcpy(&upKeyVal, upKey, spl->keySize);

    // Estimate location as page number (exact integer math when overflow-free, guarded against div-by-zero)
    id_t locationEstimate = downPage;
    if (upKeyVal > downKeyVal && keyVal >= downKeyVal && upPage > downPage) {
        uint64_t dx = keyVal - downKeyVal;
        uint64_t span = upKeyVal - downKeyVal;
        uint64_t dy = (uint64_t)(upPage - downPage);
        uint64_t offset = 0;
        if (dx <= UINT64_MAX / dy) {
            offset = (dx * dy) / span;
        } else {
            double est = ((double)dx * (double)dy) / (double)span;
            if (est < 0.0) {
                est = 0.0;
            } else if (est > (double)dy) {
                est = (double)dy;
            }
            offset = (uint64_t)est;
        }
        if (offset > dy) {
            offset = dy;
        }
        locationEstimate = downPage + (id_t)offset;
    }
    memcpy(loc, &locationEstimate, sizeof(id_t));

    // Set error bounds based on maxError from spline construction
    id_t lowEstimate = (spl->maxError > locationEstimate) ? 0 : locationEstimate - spl->maxError;
    memcpy(low, &lowEstimate, sizeof(id_t));
    void *lastSplinePoint = splinePointLocation(spl, spl->count - 1);
    uint32_t lastSplinePointPage = 0;
    memcpy(&lastSplinePointPage, (int8_t *)lastSplinePoint + spl->keySize, sizeof(uint32_t));
    id_t highEstimate = (locationEstimate + spl->maxError > lastSplinePointPage) ? lastSplinePointPage : locationEstimate + spl->maxError;
    memcpy(high, &highEstimate, sizeof(id_t));
}

/**
 * @brief    Free memory allocated for spline structure.
 * @param    spl        Spline structure
 */
void splineClose(spline *spl) {
    if (spl == NULL) {
        return;
    }
    spline_free(spl->allocator, spl->points);
    spline_free(spl->allocator, spl->lastKey);
    spline_free(spl->allocator, spl->lower);
    spline_free(spl->allocator, spl->upper);
    spline_free(spl->allocator, spl->firstSplinePoint);
    spl->points = NULL;
    spl->lastKey = NULL;
    spl->lower = NULL;
    spl->upper = NULL;
    spl->firstSplinePoint = NULL;
}

void splineReset(spline *spl) {
    if (spl == NULL) {
        return;
    }
    spl->count = 0;
    spl->pointsStartIndex = 0;
    spl->lastLoc = 0;
    spl->numAddCalls = 0;
    spl->tempLastPoint = 0;
}

/**
 * @brief   Returns a pointer to the location of the specified spline point in memory. Note that this method does not check if there is a point there, so it may be garbage data.
 * @param   spl         The spline structure that contains the points
 * @param   pointIndex  The index of the point to return a pointer to
 */
void *splinePointLocation(spline *spl, size_t pointIndex) {
    return (int8_t *)spl->points + (((pointIndex + spl->pointsStartIndex) % spl->size) * (spl->keySize + sizeof(uint32_t)));
}
