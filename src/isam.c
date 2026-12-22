#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "isam_internal.h"

ISAM_OpenFile isam_open_files[BF_MAX_OPEN_FILES];
ISAM_ErrorCode isam_last_error = ISAM_OK;
static const char *isam_last_error_detail = NULL;

static const char *isam_error_to_string(ISAM_ErrorCode code) {
    switch (code) {
        case ISAM_OK:    return "Success";
        case ISAM_ERROR: return "ISAM error";
        case ISAM_EOVAL: return "End of matching values";
        case ISAM_EOF:   return "End of index file";
        default:         return "Unknown error";
    }
}

void isam_set_error(ISAM_ErrorCode code, const char *detail) {
    isam_last_error = code;
    isam_last_error_detail = detail;
}

bool isam_release_scan_block(ISAM_OpenFile *file) {
    bool ok = true;
    if (file == NULL || file->scanBlock == NULL) {
        return true;
    }
    if (file->scanBlockId >= 0) {
        if (BF_UnpinBlock(file->scanBlock) != BF_OK) {
            ok = false;
        }
        file->scanBlockId = -1;
    }
    BF_Block_Destroy(&file->scanBlock);
    file->scanBlock = NULL;
    return ok;
}

ISAM_OpenFile *isam_get_open_file(int indexFileDesc) {
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (isam_open_files[i].inUse && isam_open_files[i].fileDesc == indexFileDesc) {
            return &isam_open_files[i];
        }
    }
    return NULL;
}

int isam_compare_keys(const void *a, const void *b, ISAM_KeyType type, int attrLen) {
    if (type == ISAM_KEY_INT) {
        int ka, kb;
        memcpy(&ka, a, sizeof(int));
        memcpy(&kb, b, sizeof(int));
        return (ka > kb) - (ka < kb);
    }
    if (type == ISAM_KEY_FLOAT) {
        float fa, fb;
        memcpy(&fa, a, sizeof(float));
        memcpy(&fb, b, sizeof(float));
        return (fa > fb) - (fa < fb);
    }
    return strncmp((const char *)a, (const char *)b, (size_t)attrLen);
}

static void isam_normalize_key(unsigned char *dst, const void *src, ISAM_KeyType type, int attrLen) {
    memset(dst, 0, (size_t)attrLen);
    if (type == ISAM_KEY_INT) {
        memcpy(dst, src, sizeof(int));
    } else if (type == ISAM_KEY_FLOAT) {
        memcpy(dst, src, sizeof(float));
    } else {
        size_t len = strnlen((const char *)src, (size_t)attrLen);
        memcpy(dst, src, len);
    }
}

/* 2-level binary search on the level-2 directory to locate the first candidate level-1 block */
static int isam_find_start_block_sorted(ISAM_OpenFile *file, const void *normValue, int operation) {
    ISAM_Info *info = file->info;
    int firstL1 = info->level1StartBlock;
    int lastL1 = info->level1StartBlock + info->level1BlockCount - 1;

    if (operation == LESS_THAN || info->level2BlockCount <= 0 || info->level2StartBlock <= 0) {
        return firstL1;
    }

    int candidateL1 = firstL1;
    int lo = 0;
    int hi = info->level2BlockCount - 1;

    BF_Block *dirBlk = NULL;
    BF_Block_Init(&dirBlk);

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int dirBlkId = info->level2StartBlock + mid;
        if (BF_GetBlock(file->fileDesc, dirBlkId, dirBlk) != BF_OK) {
            candidateL1 = firstL1;
            break;
        }

        char *data = BF_Block_GetData(dirBlk);
        ISAM_BlockHeader *hdr = (ISAM_BlockHeader *)data;
        int entryCount = hdr->entryCount;
        bool advance = false;

        if (entryCount > 0) {
            char *ent0 = isam_entry_ptr(data, 0, info->entrySize);
            int cmp0 = isam_compare_keys(ent0, normValue, info->keyType, info->attrLen);
            if (operation == EQUAL) {
                advance = (cmp0 < 0);
            }
            else {
                advance = (cmp0 <= 0);
            }
            if (advance) {
                int slo = 0;
                int shi = entryCount - 1;
                while (slo <= shi) {
                    int smid = slo + (shi - slo) / 2;
                    char *ent = isam_entry_ptr(data, smid, info->entrySize);
                    int scmp = isam_compare_keys(ent, normValue, info->keyType, info->attrLen);
                    bool sAdvance;
                    if (operation == EQUAL) {
                        sAdvance = (scmp < 0);
                    }
                    else {
                        sAdvance = (scmp <= 0);
                    }
                    if (sAdvance) {
                        int l1Id = isam_read_block_id(ent, info->attrLen);
                        if (l1Id >= firstL1 && l1Id <= lastL1) {
                            candidateL1 = l1Id;
                        }
                        slo = smid + 1;
                    } else {
                        shi = smid - 1;
                    }
                }
            }
        }

        BF_UnpinBlock(dirBlk);
        if (advance) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }

    BF_Block_Destroy(&dirBlk);
    return candidateL1;
}

ISAM_ErrorCode ISAM_CreateIndex(const char *fileName, const char *attrName, AttrType attrType, const int attrLen) {
    if (fileName == NULL || fileName[0] == '\0' ||
        attrName == NULL || attrName[0] == '\0' ||
        attrLen <= 0 || attrLen > ISAM_MAX_ATTR_LEN) {
        isam_set_error(ISAM_ERROR, "Invalid arguments to ISAM_CreateIndex");
        return ISAM_ERROR;
    }

    if (strlen(attrName) >= sizeof(((ISAM_Info *)0)->attrName)) {
        isam_set_error(ISAM_ERROR, "Attribute name exceeds metadata field size");
        return ISAM_ERROR;
    }

    ISAM_KeyType keyType;
    if (attrType == TYPE_INT) {
        if (attrLen != (int)sizeof(int)) {
            isam_set_error(ISAM_ERROR, "Integer attribute must have attrLen == sizeof(int)");
            return ISAM_ERROR;
        }
        keyType = ISAM_KEY_INT;
    }
    else if (attrType == TYPE_FLOAT) {
        if (attrLen != (int)sizeof(float)) {
            isam_set_error(ISAM_ERROR, "Float attribute must have attrLen == sizeof(float)");
            return ISAM_ERROR;
        }
        keyType = ISAM_KEY_FLOAT;
    }
    else if (attrType == TYPE_CHAR) {
        keyType = ISAM_KEY_STRING;
    }
    else {
        isam_set_error(ISAM_ERROR, "Invalid attribute type in ISAM_CreateIndex");
        return ISAM_ERROR;
    }

    char indexFileName[ISAM_MAX_FILENAME];
    int written = snprintf(indexFileName, sizeof(indexFileName), "%s-%s.isam", fileName, attrName);
    if (written < 0 || written >= (int)sizeof(indexFileName)) {
        isam_set_error(ISAM_ERROR, "Index file name exceeds buffer length");
        return ISAM_ERROR;
    }

    if (BF_CreateFile(indexFileName) != BF_OK) {
        isam_set_error(ISAM_ERROR, "Index file already exists or cannot be created");
        return ISAM_ERROR;
    }

    int fd = -1;
    if (BF_OpenFile(indexFileName, &fd) != BF_OK) {
        remove(indexFileName);
        isam_set_error(ISAM_ERROR, "Failed to open newly created index file");
        return ISAM_ERROR;
    }

    BF_Block *metaBlock = NULL;
    BF_Block_Init(&metaBlock);
    if (BF_AllocateBlock(fd, metaBlock) != BF_OK) {
        BF_Block_Destroy(&metaBlock);
        BF_CloseFile(fd);
        remove(indexFileName);
        isam_set_error(ISAM_ERROR, "Failed to allocate metadata block");
        return ISAM_ERROR;
    }

    char *data = BF_Block_GetData(metaBlock);
    memset(data, 0, BF_BLOCK_SIZE);

    ISAM_Info *info = (ISAM_Info *)data;
    info->magic = ISAM_MAGIC;
    snprintf(info->attrName, sizeof(info->attrName), "%s", attrName);
    info->attrLen = attrLen;
    info->keyType = keyType;
    info->entrySize = attrLen + (int)sizeof(int);
    info->maxEntriesPerBlock = (BF_BLOCK_SIZE - (int)sizeof(ISAM_BlockHeader)) / info->entrySize;
    if (info->maxEntriesPerBlock <= 0) {
        BF_UnpinBlock(metaBlock);
        BF_Block_Destroy(&metaBlock);
        BF_CloseFile(fd);
        remove(indexFileName);
        isam_set_error(ISAM_ERROR, "Attribute size too large for a single block");
        return ISAM_ERROR;
    }

    info->totalEntries = 0;
    info->isSorted = 0;
    info->level1StartBlock = 1;
    info->level1BlockCount = 0;
    info->level2StartBlock = 0;
    info->level2BlockCount = 0;
    info->lastBlockId = 0;
    info->iter.active = false;

    BF_Block_SetDirty(metaBlock);
    if (BF_UnpinBlock(metaBlock) != BF_OK) {
        BF_Block_Destroy(&metaBlock);
        BF_CloseFile(fd);
        isam_set_error(ISAM_ERROR, "Failed to unpin metadata block");
        return ISAM_ERROR;
    }
    BF_Block_Destroy(&metaBlock);

    if (BF_CloseFile(fd) != BF_OK) {
        isam_set_error(ISAM_ERROR, "Failed to close created index file");
        return ISAM_ERROR;
    }

    return ISAM_OK;
}

ISAM_ErrorCode ISAM_DestroyIndex(const char *IndexFileName) {
    if (IndexFileName == NULL || IndexFileName[0] == '\0') {
        isam_set_error(ISAM_ERROR, "Invalid index file name");
        return ISAM_ERROR;
    }

    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (isam_open_files[i].inUse &&
            strcmp(isam_open_files[i].fileName, IndexFileName) == 0) {
            isam_set_error(ISAM_ERROR, "Cannot destroy an active open index file");
            return ISAM_ERROR;
        }
    }

    if (remove(IndexFileName) != 0) {
        isam_set_error(ISAM_ERROR, "Failed to delete index file");
        return ISAM_ERROR;
    }

    return ISAM_OK;
}

ISAM_ErrorCode ISAM_OpenIndexFile(const char *IndexFileName, int *IndexFileDesc) {
    if (IndexFileName == NULL || IndexFileName[0] == '\0' || IndexFileDesc == NULL) {
        isam_set_error(ISAM_ERROR, "Invalid arguments to ISAM_OpenIndexFile");
        return ISAM_ERROR;
    }

    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (isam_open_files[i].inUse &&
            strcmp(isam_open_files[i].fileName, IndexFileName) == 0) {
            isam_set_error(ISAM_ERROR, "Index file is already open");
            return ISAM_ERROR;
        }
    }

    int slot = -1;
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (!isam_open_files[i].inUse) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        isam_set_error(ISAM_ERROR, "Maximum open index files limit reached");
        return ISAM_ERROR;
    }

    int fd = -1;
    if (BF_OpenFile(IndexFileName, &fd) != BF_OK) {
        isam_set_error(ISAM_ERROR, "Failed to open index file");
        return ISAM_ERROR;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(fd, &numBlocks) != BF_OK || numBlocks < 1) {
        BF_CloseFile(fd);
        isam_set_error(ISAM_ERROR, "Index file is empty or invalid");
        return ISAM_ERROR;
    }

    BF_Block *metaBlock = NULL;
    BF_Block_Init(&metaBlock);
    if (BF_GetBlock(fd, 0, metaBlock) != BF_OK) {
        BF_Block_Destroy(&metaBlock);
        BF_CloseFile(fd);
        isam_set_error(ISAM_ERROR, "Failed to read metadata block");
        return ISAM_ERROR;
    }

    ISAM_Info *info = (ISAM_Info *)BF_Block_GetData(metaBlock);
    if (info->magic != ISAM_MAGIC ||
        (info->keyType != ISAM_KEY_INT && info->keyType != ISAM_KEY_STRING && info->keyType != ISAM_KEY_FLOAT) ||
        info->attrLen <= 0 || info->attrLen > ISAM_MAX_ATTR_LEN ||
        info->maxEntriesPerBlock <= 0 ||
        info->level1StartBlock + info->level1BlockCount > numBlocks) {
        BF_UnpinBlock(metaBlock);
        BF_Block_Destroy(&metaBlock);
        BF_CloseFile(fd);
        isam_set_error(ISAM_ERROR, "File is not a valid ISAM index");
        return ISAM_ERROR;
    }

    info->iter.active = false;
    BF_Block_SetDirty(metaBlock);

    memset(&isam_open_files[slot], 0, sizeof(ISAM_OpenFile));
    isam_open_files[slot].inUse = true;
    isam_open_files[slot].fileDesc = fd;
    snprintf(isam_open_files[slot].fileName, sizeof(isam_open_files[slot].fileName), "%s", IndexFileName);
    isam_open_files[slot].metaBlock = metaBlock;
    isam_open_files[slot].info = info;
    isam_open_files[slot].scanBlock = NULL;
    isam_open_files[slot].scanBlockId = -1;

    *IndexFileDesc = fd;
    return ISAM_OK;
}

ISAM_ErrorCode ISAM_CloseIndexFile(int IndexFileDesc) {
    ISAM_OpenFile *file = isam_get_open_file(IndexFileDesc);
    if (file == NULL) {
        isam_set_error(ISAM_ERROR, "Invalid index file descriptor");
        return ISAM_ERROR;
    }

    bool ok = isam_release_scan_block(file);
    if (file->metaBlock != NULL) {
        BF_Block_SetDirty(file->metaBlock);
        if (BF_UnpinBlock(file->metaBlock) != BF_OK) {
            ok = false;
        }
        BF_Block_Destroy(&file->metaBlock);
    }

    if (BF_CloseFile(file->fileDesc) != BF_OK) {
        ok = false;
    }

    memset(file, 0, sizeof(ISAM_OpenFile));

    if (!ok) {
        isam_set_error(ISAM_ERROR, "Failed to close index file cleanly");
        return ISAM_ERROR;
    }
    return ISAM_OK;
}

ISAM_ErrorCode ISAM_InsertEntry(int IndexFileDesc, void *entryValue, void *entryBlockID) {
    ISAM_OpenFile *file = isam_get_open_file(IndexFileDesc);
    if (file == NULL || file->info == NULL || entryValue == NULL || entryBlockID == NULL) {
        isam_set_error(ISAM_ERROR, "Invalid arguments to ISAM_InsertEntry");
        return ISAM_ERROR;
    }

    ISAM_Info *info = file->info;
    if (info->isSorted == 1) {
        isam_set_error(ISAM_ERROR, "Cannot insert into a sorted static ISAM index");
        return ISAM_ERROR;
    }

    isam_release_scan_block(file);

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);

    if (info->level1BlockCount == 0) {
        if (BF_AllocateBlock(file->fileDesc, blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            isam_set_error(ISAM_ERROR, "Failed to allocate first level-1 block");
            return ISAM_ERROR;
        }
        char *data = BF_Block_GetData(blk);
        memset(data, 0, BF_BLOCK_SIZE);
        ISAM_BlockHeader *hdr = (ISAM_BlockHeader *)data;
        hdr->entryCount = 0;

        info->level1StartBlock = 1;
        info->level1BlockCount = 1;
        info->lastBlockId = 1;
    } else {
        int lastL1Id = info->level1StartBlock + info->level1BlockCount - 1;
        if (BF_GetBlock(file->fileDesc, lastL1Id, blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            isam_set_error(ISAM_ERROR, "Failed to read last level-1 block");
            return ISAM_ERROR;
        }

        char *data = BF_Block_GetData(blk);
        ISAM_BlockHeader *hdr = (ISAM_BlockHeader *)data;
        if (hdr->entryCount >= info->maxEntriesPerBlock) {
            BF_UnpinBlock(blk);
            if (BF_AllocateBlock(file->fileDesc, blk) != BF_OK) {
                BF_Block_Destroy(&blk);
                isam_set_error(ISAM_ERROR, "Failed to allocate new level-1 block");
                return ISAM_ERROR;
            }
            data = BF_Block_GetData(blk);
            memset(data, 0, BF_BLOCK_SIZE);
            hdr = (ISAM_BlockHeader *)data;
            hdr->entryCount = 0;

            info->level1BlockCount++;
            info->lastBlockId++;
        }
    }

    char *data = BF_Block_GetData(blk);
    ISAM_BlockHeader *hdr = (ISAM_BlockHeader *)data;

    unsigned char keyBuf[ISAM_MAX_ATTR_LEN];
    isam_normalize_key(keyBuf, entryValue, info->keyType, info->attrLen);

    int blockIdVal = 0;
    memcpy(&blockIdVal, entryBlockID, sizeof(int));

    char *slotPtr = isam_entry_ptr(data, hdr->entryCount, info->entrySize);
    isam_write_entry(slotPtr, keyBuf, info->attrLen, blockIdVal);

    hdr->entryCount++;
    info->totalEntries++;
    info->iter.active = false;

    BF_Block_SetDirty(blk);
    BF_UnpinBlock(blk);
    BF_Block_Destroy(&blk);
    BF_Block_SetDirty(file->metaBlock);

    return ISAM_OK;
}

ISAM_ErrorCode ISAM_GetNextEntry(int IndexFileDesc, void *value, int operation, int *retBlockID) {
    ISAM_OpenFile *file = isam_get_open_file(IndexFileDesc);
    if (file == NULL || file->info == NULL || value == NULL || retBlockID == NULL) {
        isam_set_error(ISAM_ERROR, "Invalid arguments to ISAM_GetNextEntry");
        return ISAM_ERROR;
    }

    if (operation != EQUAL && operation != LESS_THAN && operation != GREATER_THAN) {
        isam_set_error(ISAM_ERROR, "Invalid comparison operation in ISAM_GetNextEntry");
        return ISAM_ERROR;
    }

    ISAM_Info *info = file->info;
    ISAM_Iterator *iter = &info->iter;

    unsigned char normValue[ISAM_MAX_ATTR_LEN];
    isam_normalize_key(normValue, value, info->keyType, info->attrLen);

    bool newScan = (!iter->active) ||
                   (iter->operation != operation) ||
                   (isam_compare_keys(iter->value, normValue, info->keyType, info->attrLen) != 0);

    if (newScan) {
        isam_release_scan_block(file);
        iter->active = true;
        iter->operation = operation;
        memcpy(iter->value, normValue, (size_t)info->attrLen);
        iter->currentEntryIdx = 0;

        if (info->totalEntries == 0 || info->level1BlockCount <= 0) {
            iter->active = false;
            isam_set_error(ISAM_EOVAL, NULL);
            return ISAM_EOVAL;
        }

        if (info->isSorted) {
            iter->currentBlockId = isam_find_start_block_sorted(file, normValue, operation);
        } else {
            iter->currentBlockId = info->level1StartBlock;
        }
    }

    int lastL1 = info->level1StartBlock + info->level1BlockCount - 1;
    if (iter->currentBlockId < info->level1StartBlock || iter->currentBlockId > lastL1) {
        isam_release_scan_block(file);
        iter->active = false;
        isam_set_error(ISAM_EOVAL, NULL);
        return ISAM_EOVAL;
    }

    for (int b = iter->currentBlockId; b <= lastL1; b++) {
        if (file->scanBlockId != b) {
            if (file->scanBlock == NULL) {
                BF_Block_Init(&file->scanBlock);
            } else if (file->scanBlockId >= 0) {
                if (BF_UnpinBlock(file->scanBlock) != BF_OK) {
                    file->scanBlockId = -1;
                    isam_release_scan_block(file);
                    isam_set_error(ISAM_ERROR, "Failed to unpin level-1 block during scan");
                    return ISAM_ERROR;
                }
                file->scanBlockId = -1;
            }
            if (BF_GetBlock(file->fileDesc, b, file->scanBlock) != BF_OK) {
                isam_release_scan_block(file);
                isam_set_error(ISAM_ERROR, "Failed to read level-1 block during scan");
                return ISAM_ERROR;
            }
            file->scanBlockId = b;
        }

        char *data = BF_Block_GetData(file->scanBlock);
        ISAM_BlockHeader *hdr = (ISAM_BlockHeader *)data;
        int entryCount = hdr->entryCount;
        
        int startSlot;

        if (b == iter->currentBlockId) {
            startSlot = iter->currentEntryIdx;
        }
        else {
            startSlot = 0;
        }

        for (int s = startSlot; s < entryCount; s++) {
            char *ent = isam_entry_ptr(data, s, info->entrySize);
            int dataBlockId = isam_read_block_id(ent, info->attrLen);
            int cmp = isam_compare_keys(ent, normValue, info->keyType, info->attrLen);

            if (info->isSorted &&
                ((operation == EQUAL && cmp > 0) || (operation == LESS_THAN && cmp >= 0))) {
                isam_release_scan_block(file);
                iter->active = false;
                isam_set_error(ISAM_EOVAL, NULL);
                return ISAM_EOVAL;
            }

            bool matched;

            if (operation == EQUAL) {
                matched = (cmp == 0);
            }
            else if (operation == LESS_THAN) {
                matched = (cmp < 0);
            }
            else {
                matched = (cmp > 0);
            }
            if (matched) {
                if (s + 1 < entryCount) {
                    iter->currentBlockId = b;
                    iter->currentEntryIdx = s + 1;
                } else {
                    iter->currentBlockId = b + 1;
                    iter->currentEntryIdx = 0;
                }
                *retBlockID = dataBlockId;
                return ISAM_OK;
            }
        }

        iter->currentEntryIdx = 0;
    }

    isam_release_scan_block(file);
    iter->active = false;
    isam_set_error(ISAM_EOVAL, NULL);
    return ISAM_EOVAL;
}

void ISAM_PrintError(char *ErrorString) {
    const char *base = isam_error_to_string(isam_last_error);
    if (ErrorString != NULL && ErrorString[0] != '\0') {
        fprintf(stderr, "%s: ", ErrorString);
    }
    if (isam_last_error_detail != NULL && isam_last_error_detail[0] != '\0') {
        fprintf(stderr, "%s (%s)\n", base, isam_last_error_detail);
    } else {
        fprintf(stderr, "%s\n", base);
    }
}

void ISAM_Close(void) {
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (isam_open_files[i].inUse) {
            ISAM_CloseIndexFile(isam_open_files[i].fileDesc);
        }
    }
    memset(isam_open_files, 0, sizeof(isam_open_files));
    isam_last_error = ISAM_OK;
    isam_last_error_detail = NULL;
}
