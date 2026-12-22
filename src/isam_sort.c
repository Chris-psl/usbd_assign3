#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "isam_internal.h"

#if ISAM_BUFFERS_FOR_SORTING < 3
#error "ISAM_BUFFERS_FOR_SORTING must be at least 3"
#endif

typedef struct {
    BF_Block *block;
    char *data;
    int curBlock, endBlock, entryIdx, entryCount;
    bool pinned;
} MergeInput;

typedef struct {
    int fd, nextBlock, count, written;
    BF_Block *block;
    char *data;
    bool pinned;
} BlockWriter;

static ISAM_ErrorCode fail(const char *msg) {
    isam_set_error(ISAM_ERROR, msg);
    return ISAM_ERROR;
}

static int read_entry_count(const char *data) {
    ISAM_BlockHeader hdr;
    memcpy(&hdr, data, sizeof(hdr));
    return hdr.entryCount;
}

/* Primary compare on key; tie-break on data blockId for deterministic grouping */
static int compare_entries(const char *a, const char *b, const ISAM_Info *info) {
    int cmp = isam_compare_keys(a, b, info->keyType, info->attrLen);
    if (cmp != 0) return cmp;
    int bid_a = isam_read_block_id(a, info->attrLen);
    int bid_b = isam_read_block_id(b, info->attrLen);
    return (bid_a > bid_b) - (bid_a < bid_b);
}

static void swap_entries(char *a, char *b, int entrySize) {
    unsigned char tmp[ISAM_MAX_ATTR_LEN + sizeof(int)];
    memcpy(tmp, a, (size_t)entrySize);
    memcpy(a, b, (size_t)entrySize);
    memcpy(b, tmp, (size_t)entrySize);
}

static BF_ErrorCode get_or_alloc_block(int fd, int blockNum, BF_Block *block) {
    int count = 0;
    BF_ErrorCode code = BF_GetBlockCounter(fd, &count);
    if (code != BF_OK) return code;
    if (blockNum < count)  return BF_GetBlock(fd, blockNum, block);
    if (blockNum == count) return BF_AllocateBlock(fd, block);
    return BF_INVALID_BLOCK_NUMBER_ERROR;
}

static bool writer_flush(BlockWriter *w) {
    if (!w->pinned) return true;
    ISAM_BlockHeader hdr = { .entryCount = w->count };
    memcpy(w->data, &hdr, sizeof(hdr));
    BF_Block_SetDirty(w->block);
    bool ok = (BF_UnpinBlock(w->block) == BF_OK);
    w->pinned = false;
    w->data = NULL;
    w->count = 0;
    if (ok) {
        w->nextBlock++;
        w->written++;
    }
    return ok;
}

static bool writer_append(BlockWriter *w, const ISAM_Info *info, const void *entry) {
    if (!w->pinned) {
        if (get_or_alloc_block(w->fd, w->nextBlock, w->block) != BF_OK) return false;
        w->pinned = true;
        w->data = BF_Block_GetData(w->block);
        memset(w->data, 0, BF_BLOCK_SIZE);
        w->count = 0;
    }
    memcpy(isam_entry_ptr(w->data, w->count++, info->entrySize), entry, (size_t)info->entrySize);
    return (w->count == info->maxEntriesPerBlock) ? writer_flush(w) : true;
}

static bool writer_close(BlockWriter *w, bool flush) {
    bool ok = true;
    if (w->pinned) {
        if (flush && w->count > 0) ok = writer_flush(w);
        else { BF_UnpinBlock(w->block); w->pinned = false; }
    }
    if (w->block != NULL) BF_Block_Destroy(&w->block);
    return ok;
}

/* Maps virtual index [0 .. total-1] to its byte pointer across pinned blocks */
static char *virtual_ptr(char *const *data, const int *prefix, int nBlk, int esz, int idx) {
    int lo = 0, hi = nBlk - 1;
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        if (prefix[mid] <= idx) lo = mid;
        else hi = mid - 1;
    }
    return isam_entry_ptr(data[lo], idx - prefix[lo], esz);
}

static void heap_sift_down(char *const *data, const int *prefix, int nBlk,
                           const ISAM_Info *info, int root, int count) {
    int esz = info->entrySize;
    for (int child; (child = 2 * root + 1) < count; ) {
        char *rootPtr = virtual_ptr(data, prefix, nBlk, esz, root);
        char *bestPtr = rootPtr;
        int best = root;
        char *leftPtr = virtual_ptr(data, prefix, nBlk, esz, child);
        if (compare_entries(bestPtr, leftPtr, info) < 0) { best = child; bestPtr = leftPtr; }
        if (child + 1 < count) {
            char *rightPtr = virtual_ptr(data, prefix, nBlk, esz, child + 1);
            if (compare_entries(bestPtr, rightPtr, info) < 0) { best = child + 1; bestPtr = rightPtr; }
        }
        if (best == root) return;
        swap_entries(rootPtr, bestPtr, esz);
        root = best;
    }
}

/* Iterative Heapsort directly over pinned BF_Blocks */
static void sort_pinned_blocks_inplace(BF_Block **blocks, int nBlk, const ISAM_Info *info) {
    char *data[ISAM_BUFFERS_FOR_SORTING];
    int prefix[ISAM_BUFFERS_FOR_SORTING + 1];
    prefix[0] = 0;
    for (int i = 0; i < nBlk; i++) {
        data[i] = BF_Block_GetData(blocks[i]);
        prefix[i + 1] = prefix[i] + read_entry_count(data[i]);
    }
    int total = prefix[nBlk];
    if (total <= 1) return;

    for (int start = (total - 2) / 2; start >= 0; start--) {
        heap_sift_down(data, prefix, nBlk, info, start, total);
    }
    for (int end = total - 1; end > 0; end--) {
        swap_entries(virtual_ptr(data, prefix, nBlk, info->entrySize, 0),
                     virtual_ptr(data, prefix, nBlk, info->entrySize, end),
                     info->entrySize);
        heap_sift_down(data, prefix, nBlk, info, 0, end);
    }
}

/* Pass 0: Sort chunks of up to ISAM_BUFFERS_FOR_SORTING blocks in place */
static ISAM_ErrorCode sort_initial_runs_inplace(ISAM_OpenFile *file) {
    const ISAM_Info *info = file->info;
    int total = info->level1BlockCount, base = info->level1StartBlock;
    int B = ISAM_BUFFERS_FOR_SORTING;

    for (int off = 0; off < total; off += B) {
        int chunk = (total - off > B) ? B : (total - off);
        BF_Block *blocks[ISAM_BUFFERS_FOR_SORTING] = {0};
        int pinned = 0;
        ISAM_ErrorCode rc = ISAM_OK;

        for (int i = 0; i < chunk; i++) {
            BF_Block_Init(&blocks[i]);
            if (BF_GetBlock(file->fileDesc, base + off + i, blocks[i]) != BF_OK) {
                BF_Block_Destroy(&blocks[i]);
                rc = fail("BF_GetBlock failed during Pass 0");
                break;
            }
            pinned++;
        }
        if (rc == ISAM_OK) sort_pinned_blocks_inplace(blocks, chunk, info);

        for (int i = 0; i < pinned; i++) {
            if (rc == ISAM_OK) BF_Block_SetDirty(blocks[i]);
            if (BF_UnpinBlock(blocks[i]) != BF_OK && rc == ISAM_OK) {
                rc = fail("BF_UnpinBlock failed during Pass 0");
            }
            BF_Block_Destroy(&blocks[i]);
        }
        if (rc != ISAM_OK) return rc;
    }
    return ISAM_OK;
}

static ISAM_ErrorCode load_next_run_block(int inFd, MergeInput *st) {
    while (st->curBlock < st->endBlock) {
        if (BF_GetBlock(inFd, st->curBlock, st->block) != BF_OK) {
            return fail("BF_GetBlock failed during merge");
        }
        st->pinned = true;
        st->data = BF_Block_GetData(st->block);
        st->entryCount = read_entry_count(st->data);
        st->entryIdx = 0;
        if (st->entryCount > 0) return ISAM_OK;

        st->pinned = false;
        st->data = NULL;
        if (BF_UnpinBlock(st->block) != BF_OK) {
            return fail("BF_UnpinBlock failed on empty block");
        }
        st->curBlock++;
    }
    return ISAM_OK;
}

/* Merges K <= (B - 1) consecutive runs from inFd into outFd (<= B pinned blocks) */
static ISAM_ErrorCode merge_run_group(const ISAM_Info *info, int inFd, int inBase,
                                      int totalBlocks, int firstRun, int groupRuns,
                                      int runSize, int outFd, int *outNextBlock) {
    MergeInput inputs[ISAM_BUFFERS_FOR_SORTING - 1];
    BlockWriter out = { .fd = outFd, .nextBlock = *outNextBlock };
    ISAM_ErrorCode status = ISAM_OK;

    memset(inputs, 0, sizeof(inputs));
    BF_Block_Init(&out.block);

    for (int i = 0; i < groupRuns; i++) {
        BF_Block_Init(&inputs[i].block);
        long long startOff = (long long)(firstRun + i) * runSize;
        long long endOff = startOff + runSize;
        if (endOff > totalBlocks) endOff = totalBlocks;
        inputs[i].curBlock = inBase + (int)startOff;
        inputs[i].endBlock = inBase + (int)endOff;
        if (load_next_run_block(inFd, &inputs[i]) != ISAM_OK) {
            status = ISAM_ERROR;
            goto cleanup;
        }
    }

    for (;;) {
        int minIdx = -1;
        const char *minPtr = NULL;
        for (int i = 0; i < groupRuns; i++) {
            if (!inputs[i].pinned) continue;
            const char *cand = isam_entry_ptr(inputs[i].data, inputs[i].entryIdx, info->entrySize);
            if (minIdx == -1 || compare_entries(cand, minPtr, info) < 0) {
                minIdx = i;
                minPtr = cand;
            }
        }
        if (minIdx == -1) break;

        if (!writer_append(&out, info, minPtr)) {
            status = fail("Failed writing merge output block");
            goto cleanup;
        }
        if (++inputs[minIdx].entryIdx >= inputs[minIdx].entryCount) {
            inputs[minIdx].pinned = false;
            inputs[minIdx].data = NULL;
            if (BF_UnpinBlock(inputs[minIdx].block) != BF_OK) {
                status = fail("BF_UnpinBlock failed on merge input");
                goto cleanup;
            }
            inputs[minIdx].curBlock++;
            if (load_next_run_block(inFd, &inputs[minIdx]) != ISAM_OK) {
                status = ISAM_ERROR;
                goto cleanup;
            }
        }
    }

cleanup:
    if (!writer_close(&out, status == ISAM_OK) && status == ISAM_OK) {
        status = fail("BF_UnpinBlock failed on final merge output");
    }
    for (int i = 0; i < groupRuns; i++) {
        if (inputs[i].pinned) BF_UnpinBlock(inputs[i].block);
        if (inputs[i].block != NULL) BF_Block_Destroy(&inputs[i].block);
    }
    *outNextBlock = out.nextBlock;
    return status;
}

static ISAM_ErrorCode copy_blocks(int srcFd, int srcBase, int dstFd, int dstBase, int count) {
    BF_Block *src = NULL, *dst = NULL;
    BF_Block_Init(&src);
    BF_Block_Init(&dst);
    ISAM_ErrorCode status = ISAM_OK;

    for (int i = 0; i < count; i++) {
        if (BF_GetBlock(srcFd, srcBase + i, src) != BF_OK) {
            status = fail("BF_GetBlock failed during copy-back");
            break;
        }
        if (BF_GetBlock(dstFd, dstBase + i, dst) != BF_OK) {
            BF_UnpinBlock(src);
            status = fail("BF_GetBlock failed on index during copy-back");
            break;
        }
        memcpy(BF_Block_GetData(dst), BF_Block_GetData(src), BF_BLOCK_SIZE);
        BF_Block_SetDirty(dst);
        BF_ErrorCode c1 = BF_UnpinBlock(dst);
        BF_ErrorCode c2 = BF_UnpinBlock(src);
        if (c1 != BF_OK || c2 != BF_OK) {
            status = fail("BF_UnpinBlock failed during copy-back");
            break;
        }
    }
    BF_Block_Destroy(&dst);
    BF_Block_Destroy(&src);
    return status;
}

/* Builds 2nd-level sparse directory right after sorted level-1 blocks */
static ISAM_ErrorCode build_level2_directory(ISAM_OpenFile *file) {
    ISAM_Info *info = file->info;
    int l2Start = 0;
    if (BF_GetBlockCounter(file->fileDesc, &l2Start) != BF_OK) {
        return fail("BF_GetBlockCounter failed before building level 2");
    }

    BF_Block *l1Blk = NULL;
    BF_Block_Init(&l1Blk);
    BlockWriter l2 = { .fd = file->fileDesc, .nextBlock = l2Start };
    BF_Block_Init(&l2.block);
    ISAM_ErrorCode status = ISAM_OK;

    for (int i = 0; i < info->level1BlockCount; i++) {
        int l1Id = info->level1StartBlock + i;
        if (BF_GetBlock(file->fileDesc, l1Id, l1Blk) != BF_OK) {
            status = fail("BF_GetBlock failed reading level 1");
            break;
        }
        char *l1Data = BF_Block_GetData(l1Blk);
        if (read_entry_count(l1Data) > 0) {
            char entry[ISAM_MAX_ATTR_LEN + sizeof(int)];
            isam_write_entry(entry, isam_entry_ptr(l1Data, 0, info->entrySize), info->attrLen, l1Id);
            if (!writer_append(&l2, info, entry)) {
                BF_UnpinBlock(l1Blk);
                status = fail("Failed writing level 2 block");
                break;
            }
        }
        if (BF_UnpinBlock(l1Blk) != BF_OK) {
            status = fail("BF_UnpinBlock failed on level 1");
            break;
        }
    }

    if (!writer_close(&l2, status == ISAM_OK) && status == ISAM_OK) {
        status = fail("BF_UnpinBlock failed on final level 2 block");
    }
    BF_Block_Destroy(&l1Blk);
    if (status != ISAM_OK) return status;

    info->level2StartBlock = (l2.written > 0) ? l2Start : 0;
    info->level2BlockCount = l2.written;
    info->lastBlockId = (l2.written > 0)
        ? (l2Start + l2.written - 1)
        : (info->level1StartBlock + info->level1BlockCount - 1);
    info->isSorted = 1;
    memset(&info->iter, 0, sizeof(info->iter));
    BF_Block_SetDirty(file->metaBlock);
    return ISAM_OK;
}

static ISAM_ErrorCode open_temp_file(const char *path, int *fd) {
    remove(path);
    if (BF_CreateFile(path) != BF_OK) return fail("Failed to create temporary sort file");
    if (BF_OpenFile(path, fd) != BF_OK) {
        remove(path);
        return fail("Failed to open temporary sort file");
    }
    return ISAM_OK;
}

/* External multi-pass (B - 1)-way merge sort + 2nd-level directory build */
ISAM_ErrorCode ISAM_SortAscending(int IndexFileDesc) {
    ISAM_OpenFile *file = isam_get_open_file(IndexFileDesc);
    if (file == NULL) return fail("Invalid index file descriptor");

    ISAM_Info *info = file->info;
    if (info->isSorted) return ISAM_OK;
    if (info->entrySize > (int)(ISAM_MAX_ATTR_LEN + sizeof(int))) {
        return fail("Entry size exceeds internal swap buffer");
    }

    /* Ensure no scan block remains pinned before sorting within B buffers */
    isam_release_scan_block(file);

    if (info->level1BlockCount == 0 || info->totalEntries == 0) {
        info->level2StartBlock = 0;
        info->level2BlockCount = 0;
        info->isSorted = 1;
        memset(&info->iter, 0, sizeof(info->iter));
        BF_Block_SetDirty(file->metaBlock);
        return ISAM_OK;
    }

    if (sort_initial_runs_inplace(file) != ISAM_OK) return ISAM_ERROR;

    int totalBlocks = info->level1BlockCount;
    int B = ISAM_BUFFERS_FOR_SORTING, mergeWays = B - 1, runSize = B;
    int runCount = (int)(((long long)totalBlocks + runSize - 1) / runSize);

    int tempFd[2] = { -1, -1 };
    char tempPath[2][96] = { {0}, {0} };
    int curInFd = file->fileDesc, curInBase = info->level1StartBlock;
    ISAM_ErrorCode status = ISAM_OK;

    while (runCount > 1) {
        int curOutFd, curOutBase;
        if (runCount <= mergeWays && curInFd != file->fileDesc) {
            curOutFd = file->fileDesc;
            curOutBase = info->level1StartBlock;
        } else {
            int slot = (tempFd[0] >= 0 && curInFd == tempFd[0]) ? 1 : 0;
            if (tempFd[slot] < 0) {
                snprintf(tempPath[slot], sizeof(tempPath[slot]),
                         ".isam_sort_%ld_%d_%d.tmp", (long)getpid(), IndexFileDesc, slot);
                if (open_temp_file(tempPath[slot], &tempFd[slot]) != ISAM_OK) {
                    status = ISAM_ERROR;
                    break;
                }
            }
            curOutFd = tempFd[slot];
            curOutBase = 0;
        }

        int outNext = curOutBase;
        for (int first = 0; first < runCount; first += mergeWays) {
            int group = (runCount - first > mergeWays) ? mergeWays : (runCount - first);
            if (merge_run_group(info, curInFd, curInBase, totalBlocks,
                                first, group, runSize, curOutFd, &outNext) != ISAM_OK) {
                status = ISAM_ERROR;
                break;
            }
        }
        if (status != ISAM_OK) break;

        curInFd = curOutFd;
        curInBase = curOutBase;
        long long nextRun = (long long)runSize * mergeWays;
        runSize = (nextRun >= totalBlocks) ? totalBlocks : (int)nextRun;
        runCount = (int)(((long long)totalBlocks + runSize - 1) / runSize);
    }

    if (status == ISAM_OK && curInFd != file->fileDesc) {
        status = copy_blocks(curInFd, curInBase, file->fileDesc,
                             info->level1StartBlock, totalBlocks);
    }
    for (int i = 0; i < 2; i++) {
        if (tempFd[i] >= 0) BF_CloseFile(tempFd[i]);
        if (tempPath[i][0] != '\0') remove(tempPath[i]);
    }
    return (status == ISAM_OK) ? build_level2_directory(file) : ISAM_ERROR;
}