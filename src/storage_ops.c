#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "io_counter.h"
#include "hp_file.h"
#include "isam.h"
#include "catalog.h"
#include "query_ops.h"
#include "storage_ops.h"

#if DBSH_SORT_BUFFERS < 3
#error "DBSH_SORT_BUFFERS must be at least 3"
#endif

/* ============================================================================
 * External Multi-Way Merge Sort for Generic Heap Files (<= DBSH_SORT_BUFFERS)
 * ============================================================================ */

typedef struct {
    BF_Block *block;
    char *data;
    int curOff;    /* logical data block index [0 .. totalDataBlocks - 1] */
    int endOff;
    int recIdx;
    int recCount;
    bool pinned;
} HeapMergeInput;

typedef struct {
    int fd;
    int nextBlock;
    int count;
    int maxRecs;
    int recSize;
    BF_Block *block;
    char *data;
    bool pinned;
} HeapBlockWriter;

static int heap_block_rec_count(int blkOff, int totalDataBlocks,
                                int maxRecs, int lastBlockRecs) {
    if (blkOff < 0 || blkOff >= totalDataBlocks) return 0;
    return (blkOff == totalDataBlocks - 1) ? lastBlockRecs : maxRecs;
}

static char *heap_rec_ptr(char *blockData, int slot, int recSize) {
    return blockData + (size_t)slot * (size_t)recSize;
}

static int compare_heap_records(const char *a, const char *b, const AttrCatEntry *keyAttr) {
    return rec_compare_values(a + keyAttr->offset, b + keyAttr->offset,
                              keyAttr->attrType, keyAttr->attrLen);
}

static void swap_heap_records(char *a, char *b, int recSize) {
    unsigned char tmp[DBSH_MAX_REC_SIZE];
    memcpy(tmp, a, (size_t)recSize);
    memcpy(a, b, (size_t)recSize);
    memcpy(b, tmp, (size_t)recSize);
}

static BF_ErrorCode get_or_alloc_block(int fd, int blockNum, BF_Block *block) {
    int count = 0;
    BF_ErrorCode code = BF_GetBlockCounter(fd, &count);
    if (code != BF_OK) return code;
    if (blockNum < count)  return BF_GetBlock(fd, blockNum, block);
    if (blockNum == count) return BF_AllocateBlock(fd, block);
    return BF_INVALID_BLOCK_NUMBER_ERROR;
}

static bool hwriter_flush(HeapBlockWriter *w) {
    if (!w->pinned) return true;
    BF_Block_SetDirty(w->block);
    bool ok = (BF_UnpinBlock(w->block) == BF_OK);
    w->pinned = false;
    w->data = NULL;
    w->count = 0;
    if (ok) w->nextBlock++;
    return ok;
}

static bool hwriter_append(HeapBlockWriter *w, const void *rec) {
    if (!w->pinned) {
        if (get_or_alloc_block(w->fd, w->nextBlock, w->block) != BF_OK) return false;
        w->pinned = true;
        w->data = BF_Block_GetData(w->block);
        memset(w->data, 0, BF_BLOCK_SIZE);
        w->count = 0;
    }
    memcpy(heap_rec_ptr(w->data, w->count++, w->recSize), rec, (size_t)w->recSize);
    return (w->count == w->maxRecs) ? hwriter_flush(w) : true;
}

static bool hwriter_close(HeapBlockWriter *w, bool flush) {
    bool ok = true;
    if (w->pinned) {
        if (flush && w->count > 0) ok = hwriter_flush(w);
        else {
            BF_UnpinBlock(w->block);
            w->pinned = false;
        }
    }
    if (w->block != NULL) BF_Block_Destroy(&w->block);
    return ok;
}

static char *heap_virtual_ptr(char *const *data, const int *prefix,
                              int nBlk, int recSize, int idx) {
    int lo = 0, hi = nBlk - 1;
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        if (prefix[mid] <= idx) lo = mid;
        else hi = mid - 1;
    }
    return heap_rec_ptr(data[lo], idx - prefix[lo], recSize);
}

static void heap_sift_down(char *const *data, const int *prefix, int nBlk,
                           int recSize, const AttrCatEntry *keyAttr,
                           int root, int count) {
    for (int child; (child = 2 * root + 1) < count; ) {
        char *rootPtr = heap_virtual_ptr(data, prefix, nBlk, recSize, root);
        char *bestPtr = rootPtr;
        int best = root;

        char *leftPtr = heap_virtual_ptr(data, prefix, nBlk, recSize, child);
        if (compare_heap_records(bestPtr, leftPtr, keyAttr) < 0) {
            best = child;
            bestPtr = leftPtr;
        }
        if (child + 1 < count) {
            char *rightPtr = heap_virtual_ptr(data, prefix, nBlk, recSize, child + 1);
            if (compare_heap_records(bestPtr, rightPtr, keyAttr) < 0) {
                best = child + 1;
                bestPtr = rightPtr;
            }
        }
        if (best == root) return;
        swap_heap_records(rootPtr, bestPtr, recSize);
        root = best;
    }
}

/* Iterative heapsort directly over pinned BF_Blocks */
static void sort_pinned_heap_blocks(BF_Block **blocks, const int *counts, int nBlk,
                                    int recSize, const AttrCatEntry *keyAttr) {
    char *data[DBSH_SORT_BUFFERS];
    int prefix[DBSH_SORT_BUFFERS + 1];
    prefix[0] = 0;
    for (int i = 0; i < nBlk; i++) {
        data[i] = BF_Block_GetData(blocks[i]);
        prefix[i + 1] = prefix[i] + counts[i];
    }
    int total = prefix[nBlk];
    if (total <= 1) return;

    for (int start = (total - 2) / 2; start >= 0; start--) {
        heap_sift_down(data, prefix, nBlk, recSize, keyAttr, start, total);
    }
    for (int end = total - 1; end > 0; end--) {
        swap_heap_records(heap_virtual_ptr(data, prefix, nBlk, recSize, 0),
                          heap_virtual_ptr(data, prefix, nBlk, recSize, end),
                          recSize);
        heap_sift_down(data, prefix, nBlk, recSize, keyAttr, 0, end);
    }
}

/* Pass 0 (in-place): sorts chunks of up to DBSH_SORT_BUFFERS blocks */
static bool pass0_sort_inplace(int fd, int totalDataBlocks, int maxRecs,
                               int lastBlockRecs, int recSize,
                               const AttrCatEntry *keyAttr) {
    int B = DBSH_SORT_BUFFERS;
    for (int off = 0; off < totalDataBlocks; off += B) {
        int chunk = (totalDataBlocks - off > B) ? B : (totalDataBlocks - off);
        BF_Block *blocks[DBSH_SORT_BUFFERS] = {0};
        int counts[DBSH_SORT_BUFFERS];
        int pinned = 0;
        bool ok = true;

        for (int i = 0; i < chunk; i++) {
            BF_Block_Init(&blocks[i]);
            if (BF_GetBlock(fd, 1 + off + i, blocks[i]) != BF_OK) {
                BF_Block_Destroy(&blocks[i]);
                ok = false;
                break;
            }
            counts[i] = heap_block_rec_count(off + i, totalDataBlocks, maxRecs, lastBlockRecs);
            pinned++;
        }
        if (ok) {
            sort_pinned_heap_blocks(blocks, counts, chunk, recSize, keyAttr);
        }
        for (int i = 0; i < pinned; i++) {
            if (ok) BF_Block_SetDirty(blocks[i]);
            if (BF_UnpinBlock(blocks[i]) != BF_OK) ok = false;
            BF_Block_Destroy(&blocks[i]);
        }
        if (!ok) return false;
    }
    return true;
}

/* Pass 0 (out-of-place): copies src -> dst and sorts each chunk using <= B pinned blocks */
static bool pass0_copy_and_sort(int srcFd, int dstFd, int totalDataBlocks,
                                int maxRecs, int lastBlockRecs, int recSize,
                                const AttrCatEntry *keyAttr) {
    int B = DBSH_SORT_BUFFERS;
    BF_Block *srcBlk = NULL;
    BF_Block_Init(&srcBlk);
    char tmpBlk[BF_BLOCK_SIZE];
    bool ok = true;

    for (int off = 0; off < totalDataBlocks && ok; off += B) {
        int chunk = (totalDataBlocks - off > B) ? B : (totalDataBlocks - off);
        BF_Block *dstBlks[DBSH_SORT_BUFFERS] = {0};
        int counts[DBSH_SORT_BUFFERS];
        int pinned = 0;

        for (int i = 0; i < chunk; i++) {
            /* Pin srcBlk (peak pinned = i + 1 <= B), copy to stack, unpin before alloc */
            if (BF_GetBlock(srcFd, 1 + off + i, srcBlk) != BF_OK) {
                ok = false;
                break;
            }
            memcpy(tmpBlk, BF_Block_GetData(srcBlk), BF_BLOCK_SIZE);
            if (BF_UnpinBlock(srcBlk) != BF_OK) {
                ok = false;
                break;
            }

            BF_Block_Init(&dstBlks[i]);
            if (BF_AllocateBlock(dstFd, dstBlks[i]) != BF_OK) {
                BF_Block_Destroy(&dstBlks[i]);
                ok = false;
                break;
            }
            memcpy(BF_Block_GetData(dstBlks[i]), tmpBlk, BF_BLOCK_SIZE);
            counts[i] = heap_block_rec_count(off + i, totalDataBlocks, maxRecs, lastBlockRecs);
            pinned++;
        }

        if (ok) {
            sort_pinned_heap_blocks(dstBlks, counts, chunk, recSize, keyAttr);
        }
        for (int i = 0; i < pinned; i++) {
            if (ok) BF_Block_SetDirty(dstBlks[i]);
            if (BF_UnpinBlock(dstBlks[i]) != BF_OK) ok = false;
            BF_Block_Destroy(&dstBlks[i]);
        }
    }

    BF_Block_Destroy(&srcBlk);
    return ok;
}

static bool load_next_heap_run_block(int inFd, int inBase, int totalDataBlocks,
                                     int maxRecs, int lastBlockRecs,
                                     HeapMergeInput *st) {
    while (st->curOff < st->endOff) {
        int cnt = heap_block_rec_count(st->curOff, totalDataBlocks, maxRecs, lastBlockRecs);
        if (cnt <= 0) {
            st->curOff++;
            continue;
        }
        if (BF_GetBlock(inFd, inBase + st->curOff, st->block) != BF_OK) {
            return false;
        }
        st->pinned = true;
        st->data = BF_Block_GetData(st->block);
        st->recCount = cnt;
        st->recIdx = 0;
        return true;
    }
    return true;
}

static bool merge_heap_run_group(int inFd, int inBase, int totalDataBlocks,
                                 int maxRecs, int lastBlockRecs, int recSize,
                                 const AttrCatEntry *keyAttr,
                                 int firstRun, int groupRuns, int runSize,
                                 int outFd, int *outNextBlock) {
    HeapMergeInput inputs[DBSH_SORT_BUFFERS - 1];
    HeapBlockWriter out = {
        .fd = outFd,
        .nextBlock = *outNextBlock,
        .count = 0,
        .maxRecs = maxRecs,
        .recSize = recSize,
        .block = NULL,
        .data = NULL,
        .pinned = false
    };
    bool ok = true;

    memset(inputs, 0, sizeof(inputs));
    BF_Block_Init(&out.block);

    for (int i = 0; i < groupRuns; i++) {
        BF_Block_Init(&inputs[i].block);
        long long startOff = (long long)(firstRun + i) * runSize;
        long long endOff = startOff + runSize;
        if (endOff > totalDataBlocks) endOff = totalDataBlocks;
        inputs[i].curOff = (int)startOff;
        inputs[i].endOff = (int)endOff;
        if (!load_next_heap_run_block(inFd, inBase, totalDataBlocks,
                                      maxRecs, lastBlockRecs, &inputs[i])) {
            ok = false;
            goto cleanup;
        }
    }

    for (;;) {
        int minIdx = -1;
        const char *minPtr = NULL;
        for (int i = 0; i < groupRuns; i++) {
            if (!inputs[i].pinned) continue;
            const char *cand = heap_rec_ptr(inputs[i].data, inputs[i].recIdx, recSize);
            if (minIdx == -1 || compare_heap_records(cand, minPtr, keyAttr) < 0) {
                minIdx = i;
                minPtr = cand;
            }
        }
        if (minIdx == -1) break;

        if (!hwriter_append(&out, minPtr)) {
            ok = false;
            goto cleanup;
        }

        if (++inputs[minIdx].recIdx >= inputs[minIdx].recCount) {
            inputs[minIdx].pinned = false;
            inputs[minIdx].data = NULL;
            if (BF_UnpinBlock(inputs[minIdx].block) != BF_OK) {
                ok = false;
                goto cleanup;
            }
            inputs[minIdx].curOff++;
            if (!load_next_heap_run_block(inFd, inBase, totalDataBlocks,
                                          maxRecs, lastBlockRecs, &inputs[minIdx])) {
                ok = false;
                goto cleanup;
            }
        }
    }

cleanup:
    if (!hwriter_close(&out, ok)) ok = false;
    for (int i = 0; i < groupRuns; i++) {
        if (inputs[i].pinned) BF_UnpinBlock(inputs[i].block);
        if (inputs[i].block != NULL) BF_Block_Destroy(&inputs[i].block);
    }
    *outNextBlock = out.nextBlock;
    return ok;
}

static bool copy_raw_blocks(int srcFd, int srcBase, int dstFd, int dstBase, int count) {
    BF_Block *src = NULL, *dst = NULL;
    BF_Block_Init(&src);
    BF_Block_Init(&dst);
    bool ok = true;

    for (int i = 0; i < count; i++) {
        if (BF_GetBlock(srcFd, srcBase + i, src) != BF_OK) {
            ok = false;
            break;
        }
        if (BF_GetBlock(dstFd, dstBase + i, dst) != BF_OK) {
            BF_UnpinBlock(src);
            ok = false;
            break;
        }
        memcpy(BF_Block_GetData(dst), BF_Block_GetData(src), BF_BLOCK_SIZE);
        BF_Block_SetDirty(dst);
        BF_ErrorCode c1 = BF_UnpinBlock(dst);
        BF_ErrorCode c2 = BF_UnpinBlock(src);
        if (c1 != BF_OK || c2 != BF_OK) {
            ok = false;
            break;
        }
    }

    BF_Block_Destroy(&dst);
    BF_Block_Destroy(&src);
    return ok;
}

static bool open_sort_temp_file(const char *path, int *fd) {
    remove(path);
    if (BF_CreateFile(path) != BF_OK) return false;
    if (BF_OpenFile(path, fd) != BF_OK) {
        remove(path);
        return false;
    }
    return true;
}

/*
 * External multi-pass merge sort for heap files.
 * - If dstFilePath == NULL: sorts srcFilePath in-place.
 * - If dstFilePath != NULL: creates new sorted heap file at dstFilePath
 *   without modifying srcFilePath.
 */
static bool ext_sort_heap_file(const char *srcFilePath,
                               const char *dstFilePath,
                               int recordSize,
                               const AttrCatEntry *keyAttr,
                               int *outRecordCount,
                               int *outBlockCount) {
    int srcFd = -1;
    int dstFd = -1;
    int tempFd[2] = { -1, -1 };
    char tempPath[2][DBSH_MAX_PATH] = { {0}, {0} };
    bool inPlace = (dstFilePath == NULL);
    bool ok = false;

    if (BF_OpenFile(srcFilePath, &srcFd) != BF_OK) {
        fprintf(stderr, "Error: failed to open '%s' for sorting.\n", srcFilePath);
        return false;
    }

    /* Read HP_info from Block 0 and immediately unpin */
    BF_Block *hdrBlk = NULL;
    BF_Block_Init(&hdrBlk);
    if (BF_GetBlock(srcFd, 0, hdrBlk) != BF_OK) {
        BF_Block_Destroy(&hdrBlk);
        BF_CloseFile(srcFd);
        return false;
    }
    HP_info srcInfo;
    memcpy(&srcInfo, BF_Block_GetData(hdrBlk), sizeof(HP_info));
    BF_UnpinBlock(hdrBlk);
    BF_Block_Destroy(&hdrBlk);

    if (strncmp(srcInfo.file_type, "HEAP_FILE", sizeof(srcInfo.file_type)) != 0 ||
        srcInfo.record_size != recordSize || srcInfo.max_records_block <= 0) {
        BF_CloseFile(srcFd);
        return false;
    }

    int totalDataBlocks = srcInfo.last_block_id;
    int lastBlockRecs   = srcInfo.last_block_records;
    int maxRecs         = srcInfo.max_records_block;
    int totalRecords    = (totalDataBlocks > 0)
                              ? ((totalDataBlocks - 1) * maxRecs + lastBlockRecs)
                              : 0;

    if (!inPlace) {
        remove(dstFilePath);
        if (HP_CreateFile(dstFilePath, recordSize) != HP_OK) {
            BF_CloseFile(srcFd);
            return false;
        }
        if (BF_OpenFile(dstFilePath, &dstFd) != BF_OK) {
            remove(dstFilePath);
            BF_CloseFile(srcFd);
            return false;
        }
    }

    if (totalDataBlocks == 0 || totalRecords == 0) {
        if (outRecordCount != NULL) *outRecordCount = 0;
        if (outBlockCount != NULL)  *outBlockCount = 0;
        if (dstFd >= 0) BF_CloseFile(dstFd);
        BF_CloseFile(srcFd);
        return true;
    }

    int workFd = inPlace ? srcFd : dstFd;

    /* Pass 0 */
    if (inPlace) {
        if (!pass0_sort_inplace(workFd, totalDataBlocks, maxRecs, lastBlockRecs,
                                recordSize, keyAttr)) {
            goto cleanup;
        }
    } else {
        if (!pass0_copy_and_sort(srcFd, dstFd, totalDataBlocks, maxRecs, lastBlockRecs,
                                 recordSize, keyAttr)) {
            goto cleanup;
        }
        BF_CloseFile(srcFd);
        srcFd = -1;
    }

    /* Merge Passes */
    int B = DBSH_SORT_BUFFERS;
    int mergeWays = B - 1;
    int runSize = B;
    int runCount = (int)(((long long)totalDataBlocks + runSize - 1) / runSize);

    int curInFd = workFd;
    int curInBase = 1;

    while (runCount > 1) {
        int curOutFd, curOutBase;
        if (runCount <= mergeWays && curInFd != workFd) {
            curOutFd = workFd;
            curOutBase = 1;
        } else {
            int slot = (tempFd[0] >= 0 && curInFd == tempFd[0]) ? 1 : 0;
            if (tempFd[slot] < 0) {
                char tmpName[64];
                snprintf(tmpName, sizeof(tmpName), ".dbsh_sort_%ld_%d.tmp",
                         (long)getpid(), slot);
                CAT_BuildPath(tempPath[slot], sizeof(tempPath[slot]), tmpName);
                if (!open_sort_temp_file(tempPath[slot], &tempFd[slot])) {
                    goto cleanup;
                }
            }
            curOutFd = tempFd[slot];
            curOutBase = 0;
        }

        int outNext = curOutBase;
        for (int first = 0; first < runCount; first += mergeWays) {
            int group = (runCount - first > mergeWays) ? mergeWays : (runCount - first);
            if (!merge_heap_run_group(curInFd, curInBase, totalDataBlocks,
                                      maxRecs, lastBlockRecs, recordSize, keyAttr,
                                      first, group, runSize, curOutFd, &outNext)) {
                goto cleanup;
            }
        }

        curInFd = curOutFd;
        curInBase = curOutBase;
        long long nextRun = (long long)runSize * mergeWays;
        runSize = (nextRun >= totalDataBlocks) ? totalDataBlocks : (int)nextRun;
        runCount = (int)(((long long)totalDataBlocks + runSize - 1) / runSize);
    }

    if (curInFd != workFd) {
        if (!copy_raw_blocks(curInFd, curInBase, workFd, 1, totalDataBlocks)) {
            goto cleanup;
        }
    }

    /* Update Block 0 metadata on newly created destination heap file */
    if (!inPlace) {
        BF_Block *dstHdr = NULL;
        BF_Block_Init(&dstHdr);
        if (BF_GetBlock(dstFd, 0, dstHdr) != BF_OK) {
            BF_Block_Destroy(&dstHdr);
            goto cleanup;
        }
        HP_info *dstInfo = (HP_info *)BF_Block_GetData(dstHdr);
        dstInfo->last_block_id = totalDataBlocks;
        dstInfo->last_block_records = lastBlockRecs;
        BF_Block_SetDirty(dstHdr);
        BF_ErrorCode ucode = BF_UnpinBlock(dstHdr);
        BF_Block_Destroy(&dstHdr);
        if (ucode != BF_OK) {
            goto cleanup;
        }
    }

    if (outRecordCount != NULL) *outRecordCount = totalRecords;
    if (outBlockCount != NULL)  *outBlockCount = totalDataBlocks;
    ok = true;

cleanup:
    for (int i = 0; i < 2; i++) {
        if (tempFd[i] >= 0) BF_CloseFile(tempFd[i]);
        if (tempPath[i][0] != '\0') remove(tempPath[i]);
    }
    if (dstFd >= 0) BF_CloseFile(dstFd);
    if (srcFd >= 0) BF_CloseFile(srcFd);
    if (!ok && !inPlace) remove(dstFilePath);
    return ok;
}

/* ============================================================================
 * Public Storage Operations
 * ============================================================================ */

bool op_createindex(const char *tableName, const char *attrName) {
    if (tableName == NULL || attrName == NULL) {
        fprintf(stderr, "Error: invalid arguments to createindex.\n");
        return false;
    }

    RelCatEntry rel;
    if (CAT_GetTableInfo(tableName, &rel) != CAT_OK) {
        fprintf(stderr, "Error: table '%s' not found.\n", tableName);
        return false;
    }

    AttrCatEntry attr;
    if (CAT_GetAttrInfo(tableName, attrName, &attr) != CAT_OK) {
        fprintf(stderr, "Error: attribute '%s' not found in table '%s'.\n", attrName, tableName);
        return false;
    }

    IdxCatEntry existing;
    if (CAT_GetIndexInfo(tableName, attrName, &existing) == CAT_OK) {
        fprintf(stderr, "Error: index on '%s.%s' already exists.\n", tableName, attrName);
        return false;
    }

    char dataPath[DBSH_MAX_PATH];
    char indexPrefix[DBSH_MAX_PATH];
    char indexPath[DBSH_MAX_PATH];

    CAT_BuildPath(dataPath, sizeof(dataPath), rel.fileName);
    CAT_BuildPath(indexPrefix, sizeof(indexPrefix), rel.relName);
    CAT_BuildIndexPath(indexPath, sizeof(indexPath), rel.relName, attr.attrName);

    int heapFd = -1;
    int isamFd = -1;
    bool indexCreated = false;

    if (HP_OpenFile(dataPath, &heapFd) != HP_OK) {
        fprintf(stderr, "Error: failed to open data file '%s'.\n", dataPath);
        return false;
    }

    if (ISAM_CreateIndex(indexPrefix, attr.attrName, attr.attrType, attr.attrLen) != ISAM_OK) {
        ISAM_PrintError("ISAM_CreateIndex");
        HP_CloseFile(heapFd);
        return false;
    }
    indexCreated = true;

    if (ISAM_OpenIndexFile(indexPath, &isamFd) != ISAM_OK) {
        ISAM_PrintError("ISAM_OpenIndexFile");
        goto fail;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(heapFd, &numBlocks) != BF_OK) {
        fprintf(stderr, "Error: BF_GetBlockCounter failed on '%s'.\n", dataPath);
        goto fail;
    }

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int recCount = 0;
        if (HP_GetBlockRecords(heapFd, b, blockBuf, &recCount) != HP_OK) {
            fprintf(stderr, "Error: HP_GetBlockRecords failed at block %d.\n", b);
            goto fail;
        }
        for (int i = 0; i < recCount; i++) {
            char *recPtr = blockBuf + (size_t)i * (size_t)rel.recordSize;
            void *keyPtr = recPtr + attr.offset;
            int blockId = b;
            if (ISAM_InsertEntry(isamFd, keyPtr, &blockId) != ISAM_OK) {
                ISAM_PrintError("ISAM_InsertEntry");
                goto fail;
            }
        }
    }

    if (ISAM_SortAscending(isamFd) != ISAM_OK) {
        ISAM_PrintError("ISAM_SortAscending");
        goto fail;
    }

    int idxBlocks = 0;
    if (BF_GetBlockCounter(isamFd, &idxBlocks) != BF_OK) {
        fprintf(stderr, "Error: BF_GetBlockCounter failed on index '%s'.\n", indexPath);
        goto fail;
    }

    ISAM_CloseIndexFile(isamFd);
    isamFd = -1;
    HP_CloseFile(heapFd);
    heapFd = -1;

    IdxCatEntry idx;
    memset(&idx, 0, sizeof(idx));
    char fullIdxName[64];
    snprintf(fullIdxName, sizeof(fullIdxName), "%s-%s.isam", rel.relName, attr.attrName);
    snprintf(idx.indexFileName, sizeof(idx.indexFileName), "%.19s", fullIdxName);
    snprintf(idx.relName, sizeof(idx.relName), "%s", rel.relName);
    snprintf(idx.attrName, sizeof(idx.attrName), "%s", attr.attrName);
    idx.attrType = attr.attrType;
    idx.attrLen = attr.attrLen;
    idx.isSorted = 1;
    idx.blockCount = idxBlocks;

    if (CAT_RegisterIndex(&idx) != CAT_OK) {
        fprintf(stderr, "Error: failed to register index in catalog.\n");
        ISAM_DestroyIndex(indexPath);
        return false;
    }

    return true;

fail:
    if (isamFd >= 0) ISAM_CloseIndexFile(isamFd);
    if (heapFd >= 0) HP_CloseFile(heapFd);
    if (indexCreated) ISAM_DestroyIndex(indexPath);
    return false;
}

bool op_dropindex(const char *tableName, const char *attrName) {
    if (tableName == NULL || attrName == NULL) {
        fprintf(stderr, "Error: invalid arguments to dropindex.\n");
        return false;
    }

    IdxCatEntry idx;
    if (CAT_GetIndexInfo(tableName, attrName, &idx) != CAT_OK) {
        fprintf(stderr, "Error: index on '%s.%s' not found.\n", tableName, attrName);
        return false;
    }

    char indexPath[DBSH_MAX_PATH];
    CAT_BuildIndexPath(indexPath, sizeof(indexPath), idx.relName, idx.attrName);

    if (ISAM_DestroyIndex(indexPath) != ISAM_OK) {
        ISAM_PrintError("ISAM_DestroyIndex");
        return false;
    }

    if (CAT_DropIndex(tableName, attrName) != CAT_OK) {
        fprintf(stderr, "Error: failed to remove index '%s.%s' from catalog.\n", tableName, attrName);
        return false;
    }

    return true;
}

bool op_order(const char *tableName, const char *attrName, const char *outTable) {
    if (tableName == NULL || attrName == NULL) {
        fprintf(stderr, "Error: invalid arguments to order.\n");
        return false;
    }

    RelCatEntry rel;
    if (CAT_GetTableInfo(tableName, &rel) != CAT_OK) {
        fprintf(stderr, "Error: table '%s' not found.\n", tableName);
        return false;
    }

    AttrCatEntry keyAttr;
    if (CAT_GetAttrInfo(tableName, attrName, &keyAttr) != CAT_OK) {
        fprintf(stderr, "Error: attribute '%s' not found in table '%s'.\n", attrName, tableName);
        return false;
    }

    char srcPath[DBSH_MAX_PATH];
    CAT_BuildPath(srcPath, sizeof(srcPath), rel.fileName);

    if (outTable != NULL && outTable[0] != '\0') {
        /* Out-of-place: order <tableName> by <attrName> into <outTable> */
        if (strlen(outTable) >= DBSH_MAX_NAME) {
            fprintf(stderr, "Error: output table name '%s' is too long (max 19 chars).\n", outTable);
            return false;
        }
        RelCatEntry checkRel;
        if (CAT_GetTableInfo(outTable, &checkRel) == CAT_OK) {
            fprintf(stderr, "Error: output table '%s' already exists.\n", outTable);
            return false;
        }

        AttrCatEntry schema[DBSH_MAX_ATTRS];
        int attrCount = 0;
        if (CAT_GetTableSchema(tableName, schema, &attrCount) != CAT_OK) {
            fprintf(stderr, "Error: failed to read schema of '%s'.\n", tableName);
            return false;
        }

        char dstPath[DBSH_MAX_PATH];
        CAT_BuildPath(dstPath, sizeof(dstPath), outTable);

        int recCount = 0, blkCount = 0;
        if (!ext_sort_heap_file(srcPath, dstPath, rel.recordSize, &keyAttr,
                                &recCount, &blkCount)) {
            fprintf(stderr, "Error: external sort failed for '%s'.\n", tableName);
            return false;
        }

        RelCatEntry outRel;
        memset(&outRel, 0, sizeof(outRel));
        snprintf(outRel.relName,     sizeof(outRel.relName),     "%s", outTable);
        snprintf(outRel.fileName,    sizeof(outRel.fileName),    "%s", outTable);
        outRel.recordSize  = rel.recordSize;
        outRel.attrCount   = attrCount;
        outRel.recordCount = recCount;
        outRel.blockCount  = blkCount;
        outRel.isOrdered   = 1;
        snprintf(outRel.orderedAttr, sizeof(outRel.orderedAttr), "%s", attrName);
        outRel.indexCount  = 0;

        for (int i = 0; i < attrCount; i++) {
            snprintf(schema[i].relName, sizeof(schema[i].relName), "%s", outTable);
            schema[i].HasISAM = 0;
        }

        if (CAT_RegisterTable(&outRel, schema, attrCount) != CAT_OK) {
            fprintf(stderr, "Error: failed to register output table '%s'.\n", outTable);
            remove(dstPath);
            return false;
        }

        return true;
    }

    /* In-place: order <tableName> by <attrName> */
    if (strcmp(tableName, CAT_REL_NAME) == 0 ||
        strcmp(tableName, CAT_ATTR_NAME) == 0 ||
        strcmp(tableName, CAT_IDX_NAME) == 0) {
        fprintf(stderr, "Error: cannot sort catalog table '%s' in-place.\n", tableName);
        return false;
    }

    int recCount = 0, blkCount = 0;
    if (!ext_sort_heap_file(srcPath, NULL, rel.recordSize, &keyAttr,
                            &recCount, &blkCount)) {
        fprintf(stderr, "Error: in-place external sort failed for '%s'.\n", tableName);
        return false;
    }

    if (CAT_UpdateTableStats(tableName, recCount, blkCount, 1, attrName) != CAT_OK) {
        fprintf(stderr, "Error: failed to update catalog stats for '%s'.\n", tableName);
        return false;
    }

    /* Rebuild any existing ISAM indexes since record block IDs changed */
    IdxCatEntry idxs[DBSH_MAX_INDEXES];
    int idxCount = 0;
    if (CAT_GetIndexes(tableName, idxs, DBSH_MAX_INDEXES, &idxCount) != CAT_OK) {
        fprintf(stderr, "Error: failed to fetch indexes for '%s'.\n", tableName);
        return false;
    }

    for (int i = 0; i < idxCount; i++) {
        if (!op_dropindex(tableName, idxs[i].attrName) ||
            !op_createindex(tableName, idxs[i].attrName)) {
            fprintf(stderr, "Error: failed to rebuild index on '%s.%s'.\n",
                    tableName, idxs[i].attrName);
            return false;
        }
        printf("Rebuilt ISAM index on %s.%s after in-place order.\n",
               tableName, idxs[i].attrName);
    }

    return true;
}

static const char *agg_func_prefix(DBSH_AggFunc func) {
    switch (func) {
        case AGG_COUNT: return "count";
        case AGG_SUM:   return "sum";
        case AGG_MIN:   return "min";
        case AGG_MAX:   return "max";
        case AGG_AVG:   return "avg";
        default:        return "agg";
    }
}

static bool emit_group_result(ResultWriter *rw,
                              const AttrCatEntry *grpAttr,
                              const AttrCatEntry *resAttr,
                              DBSH_AggFunc func,
                              const unsigned char *curKey,
                              int grpCount,
                              long long intSum,
                              double fltSum,
                              const unsigned char *bestVal) {
    unsigned char outRec[DBSH_MAX_REC_SIZE];
    memset(outRec, 0, sizeof(outRec));

    memcpy(outRec + resAttr[-1].offset, curKey, (size_t)grpAttr->attrLen);

    unsigned char *dst = outRec + resAttr->offset;
    if (func == AGG_COUNT) {
        memcpy(dst, &grpCount, sizeof(int));
    } else if (func == AGG_AVG) {
        float avg = (grpCount > 0) ? (float)(fltSum / (double)grpCount) : 0.0f;
        memcpy(dst, &avg, sizeof(float));
    } else if (func == AGG_SUM) {
        if (resAttr->attrType == TYPE_INT) {
            int s = (int)intSum;
            memcpy(dst, &s, sizeof(int));
        } else {
            float s = (float)fltSum;
            memcpy(dst, &s, sizeof(float));
        }
    } else {
        /* AGG_MIN or AGG_MAX */
        memcpy(dst, bestVal, (size_t)resAttr->attrLen);
    }

    return rw_emit(rw, outRec);
}

bool op_groupby(const char *groupAttr,
                const char *tableName,
                DBSH_AggFunc func,
                const char *aggAttr,
                const char *outTable) {
    if (groupAttr == NULL || tableName == NULL) {
        fprintf(stderr, "Error: invalid arguments to groupby.\n");
        return false;
    }

    RelCatEntry rel;
    if (CAT_GetTableInfo(tableName, &rel) != CAT_OK) {
        fprintf(stderr, "Error: table '%s' not found.\n", tableName);
        return false;
    }

    AttrCatEntry grpAttr;
    if (CAT_GetAttrInfo(tableName, groupAttr, &grpAttr) != CAT_OK) {
        fprintf(stderr, "Error: group attribute '%s' not found in table '%s'.\n",
                groupAttr, tableName);
        return false;
    }

    AttrCatEntry aggInfo;
    memset(&aggInfo, 0, sizeof(aggInfo));
    bool isCountStar = (func == AGG_COUNT &&
                        (aggAttr == NULL || aggAttr[0] == '\0' || strcmp(aggAttr, "*") == 0));

    if (!isCountStar) {
        if (aggAttr == NULL || aggAttr[0] == '\0') {
            fprintf(stderr, "Error: aggregate attribute is required.\n");
            return false;
        }
        if (CAT_GetAttrInfo(tableName, aggAttr, &aggInfo) != CAT_OK) {
            fprintf(stderr, "Error: aggregate attribute '%s' not found in table '%s'.\n",
                    aggAttr, tableName);
            return false;
        }
        if ((func == AGG_SUM || func == AGG_AVG) &&
            aggInfo.attrType != TYPE_INT && aggInfo.attrType != TYPE_FLOAT) {
            fprintf(stderr, "Error: %s requires a numeric attribute (INT or FLOAT).\n",
                    agg_func_prefix(func));
            return false;
        }
    }

    if (outTable != NULL && outTable[0] != '\0') {
        if (strlen(outTable) >= DBSH_MAX_NAME) {
            fprintf(stderr, "Error: output table name '%s' is too long (max 19 chars).\n", outTable);
            return false;
        }
        RelCatEntry existing;
        if (CAT_GetTableInfo(outTable, &existing) == CAT_OK) {
            fprintf(stderr, "Error: output table '%s' already exists.\n", outTable);
            return false;
        }
    }

    /* Build 2-column output schema: <groupAttr>, <func>_<attr> */
    AttrCatEntry outAttrs[2];
    memset(outAttrs, 0, sizeof(outAttrs));

    snprintf(outAttrs[0].attrName, sizeof(outAttrs[0].attrName), "%s", grpAttr.attrName);
    outAttrs[0].attrType = grpAttr.attrType;
    outAttrs[0].attrLen  = grpAttr.attrLen;

    char aggColFull[64];
    const char *aggSuffix = isCountStar ? "*" : aggInfo.attrName;
    snprintf(aggColFull, sizeof(aggColFull), "%s_%s", agg_func_prefix(func), aggSuffix);
    snprintf(outAttrs[1].attrName, sizeof(outAttrs[1].attrName), "%.19s", aggColFull);

    if (func == AGG_COUNT) {
        outAttrs[1].attrType = TYPE_INT;
        outAttrs[1].attrLen  = (int)sizeof(int);
    } else if (func == AGG_AVG) {
        outAttrs[1].attrType = TYPE_FLOAT;
        outAttrs[1].attrLen  = (int)sizeof(float);
    } else {
        outAttrs[1].attrType = aggInfo.attrType;
        outAttrs[1].attrLen  = aggInfo.attrLen;
    }

    int outRecSize = 0;
    const char *targetName = (outTable != NULL && outTable[0] != '\0') ? outTable : "groupby_res";
    if (!rec_compute_layout(targetName, outAttrs, 2, &outRecSize)) {
        fprintf(stderr, "Error: output record layout exceeds block size.\n");
        return false;
    }

    /* Use existing ordering if available; otherwise externally sort into temp file */
    char dataPath[DBSH_MAX_PATH];
    char tempPath[DBSH_MAX_PATH] = {0};
    CAT_BuildPath(dataPath, sizeof(dataPath), rel.fileName);

    const char *scanPath = dataPath;
    bool usedTemp = false;

    if (!(rel.isOrdered == 1 && strcmp(rel.orderedAttr, groupAttr) == 0)) {
        char tmpName[64];
        snprintf(tmpName, sizeof(tmpName), ".dbsh_gb_%ld.tmp", (long)getpid());
        CAT_BuildPath(tempPath, sizeof(tempPath), tmpName);
        if (!ext_sort_heap_file(dataPath, tempPath, rel.recordSize, &grpAttr, NULL, NULL)) {
            fprintf(stderr, "Error: temporary external sort failed in groupby.\n");
            return false;
        }
        scanPath = tempPath;
        usedTemp = true;
    }

    int scanFd = -1;
    ResultWriter rw;
    bool rwReady = false;
    bool ok = false;

    if (!rw_init(&rw, (outTable != NULL && outTable[0] != '\0') ? outTable : NULL, outAttrs, 2)) {
        goto cleanup;
    }
    rwReady = true;

    if (HP_OpenFile(scanPath, &scanFd) != HP_OK) {
        fprintf(stderr, "Error: failed to open '%s' for groupby scan.\n", scanPath);
        goto cleanup;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(scanFd, &numBlocks) != BF_OK) {
        fprintf(stderr, "Error: BF_GetBlockCounter failed in groupby.\n");
        goto cleanup;
    }

    bool hasGroup = false;
    unsigned char curKey[DBSH_MAX_REC_SIZE];
    unsigned char bestVal[DBSH_MAX_REC_SIZE];
    int grpCount = 0;
    long long intSum = 0;
    double fltSum = 0.0;

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int recCount = 0;
        if (HP_GetBlockRecords(scanFd, b, blockBuf, &recCount) != HP_OK) {
            fprintf(stderr, "Error: HP_GetBlockRecords failed at block %d.\n", b);
            goto cleanup;
        }
        for (int i = 0; i < recCount; i++) {
            const char *recPtr = blockBuf + (size_t)i * (size_t)rel.recordSize;
            const void *keyPtr = recPtr + grpAttr.offset;
            const void *valPtr = isCountStar ? NULL : (recPtr + aggInfo.offset);

            if (hasGroup &&
                rec_compare_values(curKey, keyPtr, grpAttr.attrType, grpAttr.attrLen) != 0) {
                if (!emit_group_result(&rw, &grpAttr, &outAttrs[1], func,
                                       curKey, grpCount, intSum, fltSum, bestVal)) {
                    goto cleanup;
                }
                hasGroup = false;
            }

            if (!hasGroup) {
                memcpy(curKey, keyPtr, (size_t)grpAttr.attrLen);
                grpCount = 1;
                intSum = 0;
                fltSum = 0.0;

                if (!isCountStar) {
                    if (aggInfo.attrType == TYPE_INT) {
                        int v = 0;
                        memcpy(&v, valPtr, sizeof(int));
                        intSum = v;
                        fltSum = (double)v;
                    } else if (aggInfo.attrType == TYPE_FLOAT) {
                        float f = 0.0f;
                        memcpy(&f, valPtr, sizeof(float));
                        fltSum = (double)f;
                    }
                    if (func == AGG_MIN || func == AGG_MAX) {
                        memcpy(bestVal, valPtr, (size_t)aggInfo.attrLen);
                    }
                }
                hasGroup = true;
            } else {
                grpCount++;
                if (!isCountStar) {
                    if (aggInfo.attrType == TYPE_INT) {
                        int v = 0;
                        memcpy(&v, valPtr, sizeof(int));
                        intSum += v;
                        fltSum += (double)v;
                    } else if (aggInfo.attrType == TYPE_FLOAT) {
                        float f = 0.0f;
                        memcpy(&f, valPtr, sizeof(float));
                        fltSum += (double)f;
                    }
                    if (func == AGG_MIN) {
                        if (rec_compare_values(valPtr, bestVal, aggInfo.attrType, aggInfo.attrLen) < 0) {
                            memcpy(bestVal, valPtr, (size_t)aggInfo.attrLen);
                        }
                    } else if (func == AGG_MAX) {
                        if (rec_compare_values(valPtr, bestVal, aggInfo.attrType, aggInfo.attrLen) > 0) {
                            memcpy(bestVal, valPtr, (size_t)aggInfo.attrLen);
                        }
                    }
                }
            }
        }
    }

    if (hasGroup) {
        if (!emit_group_result(&rw, &grpAttr, &outAttrs[1], func,
                               curKey, grpCount, intSum, fltSum, bestVal)) {
            goto cleanup;
        }
    }

    HP_CloseFile(scanFd);
    scanFd = -1;

    if (!rw_finish(&rw, 1, grpAttr.attrName)) {
        rwReady = false;
        goto cleanup;
    }
    rwReady = false;
    ok = true;

cleanup:
    if (scanFd >= 0) HP_CloseFile(scanFd);
    if (rwReady) rw_abort(&rw);
    if (usedTemp && tempPath[0] != '\0') remove(tempPath);
    return ok;
}
