#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "io_counter.h"
#include "hp_file.h"
#include "catalog.h"

static bool cat_initialized = false;
static char cat_db_dir[DBSH_MAX_PATH] = DBSH_DATA_DIR;
static int  cat_rel_fd  = -1;
static int  cat_attr_fd = -1;
static int  cat_idx_fd  = -1;

static bool cat_is_system_table(const char *relName) {
    if (relName == NULL) return false;
    return strcmp(relName, CAT_REL_NAME) == 0 ||
           strcmp(relName, CAT_ATTR_NAME) == 0 ||
           strcmp(relName, CAT_IDX_NAME) == 0;
}

/* Counts non-tombstone records (byte 0 != '\0') and data blocks (total - 1) */
static bool cat_count_file_stats(int fd, int recSize, int *outRecs, int *outDataBlocks) {
    int numBlocks = 0;
    if (BF_GetBlockCounter(fd, &numBlocks) != BF_OK) {
        return false;
    }
    int activeRecs = 0;
    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(fd, b, blockBuf, &count) != HP_OK) {
            return false;
        }
        for (int s = 0; s < count; s++) {
            const char *entry = blockBuf + (size_t)s * (size_t)recSize;
            if (entry[0] != '\0') {
                activeRecs++;
            }
        }
    }
    *outRecs = activeRecs;
    *outDataBlocks = (numBlocks > 1) ? (numBlocks - 1) : 0;
    return true;
}

/* Reuses a tombstone slot if available; otherwise appends via HP_InsertEntry */
static CAT_ErrorCode cat_insert_record(int fd, int recSize, const void *record) {
    int numBlocks = 0;
    if (BF_GetBlockCounter(fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            const char *entry = blockBuf + (size_t)s * (size_t)recSize;
            if (entry[0] == '\0') {
                return (HP_UpdateEntry(fd, b, s, record) == HP_OK) ? CAT_OK : CAT_ERROR;
            }
        }
    }

    return (HP_InsertEntry(fd, record) == HP_OK) ? CAT_OK : CAT_ERROR;
}

static CAT_ErrorCode cat_find_rel(const char *relName, RelCatEntry *outRel,
                                  int *outBlock, int *outSlot) {
    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_rel_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_rel_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            RelCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(RelCatEntry), sizeof(RelCatEntry));
            if (entry.relName[0] != '\0' && strcmp(entry.relName, relName) == 0) {
                if (outRel != NULL) *outRel = entry;
                if (outBlock != NULL) *outBlock = b;
                if (outSlot != NULL) *outSlot = s;
                return CAT_OK;
            }
        }
    }
    return CAT_NOTFOUND;
}

static CAT_ErrorCode cat_find_attr(const char *relName, const char *attrName,
                                   AttrCatEntry *outAttr, int *outBlock, int *outSlot) {
    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_attr_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_attr_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            AttrCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(AttrCatEntry), sizeof(AttrCatEntry));
            if (entry.relName[0] != '\0' &&
                strcmp(entry.relName, relName) == 0 &&
                strcmp(entry.attrName, attrName) == 0) {
                if (outAttr != NULL) *outAttr = entry;
                if (outBlock != NULL) *outBlock = b;
                if (outSlot != NULL) *outSlot = s;
                return CAT_OK;
            }
        }
    }
    return CAT_NOTFOUND;
}

static CAT_ErrorCode cat_find_idx(const char *relName, const char *attrName,
                                  IdxCatEntry *outIdx, int *outBlock, int *outSlot) {
    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_idx_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_idx_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            IdxCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(IdxCatEntry), sizeof(IdxCatEntry));
            if (entry.indexFileName[0] != '\0' &&
                strcmp(entry.relName, relName) == 0 &&
                strcmp(entry.attrName, attrName) == 0) {
                if (outIdx != NULL) *outIdx = entry;
                if (outBlock != NULL) *outBlock = b;
                if (outSlot != NULL) *outSlot = s;
                return CAT_OK;
            }
        }
    }
    return CAT_NOTFOUND;
}

static CAT_ErrorCode cat_sync_self_stats(void) {
    const char *names[3] = { CAT_REL_NAME, CAT_ATTR_NAME, CAT_IDX_NAME };
    int fds[3]           = { cat_rel_fd,   cat_attr_fd,   cat_idx_fd };
    int recSizes[3]      = { (int)sizeof(RelCatEntry), (int)sizeof(AttrCatEntry), (int)sizeof(IdxCatEntry) };

    for (int i = 0; i < 3; i++) {
        int recs = 0, blks = 0;
        if (!cat_count_file_stats(fds[i], recSizes[i], &recs, &blks)) {
            return CAT_ERROR;
        }
        RelCatEntry rel;
        int blk = 0, slot = 0;
        if (cat_find_rel(names[i], &rel, &blk, &slot) == CAT_OK) {
            rel.recordCount = recs;
            rel.blockCount = blks;
            if (HP_UpdateEntry(cat_rel_fd, blk, slot, &rel) != HP_OK) {
                return CAT_ERROR;
            }
        }
    }
    return CAT_OK;
}

static AttrCatEntry make_sys_attr(const char *relName, const char *attrName,
                                  AttrType type, int len, int offset, int pos) {
    AttrCatEntry a;
    memset(&a, 0, sizeof(a));
    snprintf(a.relName, sizeof(a.relName), "%s", relName);
    snprintf(a.attrName, sizeof(a.attrName), "%s", attrName);
    a.attrType = type;
    a.attrLen = len;
    a.offset = offset;
    a.attrPos = pos;
    a.HasISAM = 0;
    return a;
}

static CAT_ErrorCode cat_bootstrap(void) {
    RelCatEntry sysRels[3];
    memset(sysRels, 0, sizeof(sysRels));

    snprintf(sysRels[0].relName,  sizeof(sysRels[0].relName),  "%s", CAT_REL_NAME);
    snprintf(sysRels[0].fileName, sizeof(sysRels[0].fileName), "%s", CAT_REL_FILE);
    sysRels[0].recordSize = (int)sizeof(RelCatEntry);
    sysRels[0].attrCount  = 9;

    snprintf(sysRels[1].relName,  sizeof(sysRels[1].relName),  "%s", CAT_ATTR_NAME);
    snprintf(sysRels[1].fileName, sizeof(sysRels[1].fileName), "%s", CAT_ATTR_FILE);
    sysRels[1].recordSize = (int)sizeof(AttrCatEntry);
    sysRels[1].attrCount  = 7;

    snprintf(sysRels[2].relName,  sizeof(sysRels[2].relName),  "%s", CAT_IDX_NAME);
    snprintf(sysRels[2].fileName, sizeof(sysRels[2].fileName), "%s", CAT_IDX_FILE);
    sysRels[2].recordSize = (int)sizeof(IdxCatEntry);
    sysRels[2].attrCount  = 7;

    for (int i = 0; i < 3; i++) {
        if (HP_InsertEntry(cat_rel_fd, &sysRels[i]) != HP_OK) {
            return CAT_ERROR;
        }
    }

    AttrCatEntry sysAttrs[] = {
        /* relations.tabl (9 columns) */
        make_sys_attr(CAT_REL_NAME, "relName",     TYPE_CHAR, 20,          (int)offsetof(RelCatEntry, relName),     0),
        make_sys_attr(CAT_REL_NAME, "fileName",    TYPE_CHAR, 20,          (int)offsetof(RelCatEntry, fileName),    1),
        make_sys_attr(CAT_REL_NAME, "recordSize",  TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, recordSize),  2),
        make_sys_attr(CAT_REL_NAME, "attrCount",   TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, attrCount),   3),
        make_sys_attr(CAT_REL_NAME, "recordCount", TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, recordCount), 4),
        make_sys_attr(CAT_REL_NAME, "blockCount",  TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, blockCount),  5),
        make_sys_attr(CAT_REL_NAME, "isOrdered",   TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, isOrdered),   6),
        make_sys_attr(CAT_REL_NAME, "orderedAttr", TYPE_CHAR, 20,          (int)offsetof(RelCatEntry, orderedAttr), 7),
        make_sys_attr(CAT_REL_NAME, "indexCount",  TYPE_INT,  sizeof(int), (int)offsetof(RelCatEntry, indexCount),  8),

        /* rel-attribs.tabl (7 columns) */
        make_sys_attr(CAT_ATTR_NAME, "relName",  TYPE_CHAR, 20,          (int)offsetof(AttrCatEntry, relName),  0),
        make_sys_attr(CAT_ATTR_NAME, "attrName", TYPE_CHAR, 20,          (int)offsetof(AttrCatEntry, attrName), 1),
        make_sys_attr(CAT_ATTR_NAME, "attrType", TYPE_INT,  sizeof(int), (int)offsetof(AttrCatEntry, attrType), 2),
        make_sys_attr(CAT_ATTR_NAME, "attrLen",  TYPE_INT,  sizeof(int), (int)offsetof(AttrCatEntry, attrLen),  3),
        make_sys_attr(CAT_ATTR_NAME, "offset",   TYPE_INT,  sizeof(int), (int)offsetof(AttrCatEntry, offset),   4),
        make_sys_attr(CAT_ATTR_NAME, "attrPos",  TYPE_INT,  sizeof(int), (int)offsetof(AttrCatEntry, attrPos),  5),
        make_sys_attr(CAT_ATTR_NAME, "HasISAM",  TYPE_INT,  sizeof(int), (int)offsetof(AttrCatEntry, HasISAM),  6),

        /* indx.tabl (7 columns) */
        make_sys_attr(CAT_IDX_NAME, "indexFileName", TYPE_CHAR, 20,          (int)offsetof(IdxCatEntry, indexFileName), 0),
        make_sys_attr(CAT_IDX_NAME, "relName",       TYPE_CHAR, 20,          (int)offsetof(IdxCatEntry, relName),       1),
        make_sys_attr(CAT_IDX_NAME, "attrName",      TYPE_CHAR, 20,          (int)offsetof(IdxCatEntry, attrName),      2),
        make_sys_attr(CAT_IDX_NAME, "attrType",      TYPE_INT,  sizeof(int), (int)offsetof(IdxCatEntry, attrType),      3),
        make_sys_attr(CAT_IDX_NAME, "attrLen",       TYPE_INT,  sizeof(int), (int)offsetof(IdxCatEntry, attrLen),       4),
        make_sys_attr(CAT_IDX_NAME, "isSorted",      TYPE_INT,  sizeof(int), (int)offsetof(IdxCatEntry, isSorted),      5),
        make_sys_attr(CAT_IDX_NAME, "blockCount",    TYPE_INT,  sizeof(int), (int)offsetof(IdxCatEntry, blockCount),    6)
    };

    int totalAttrs = (int)(sizeof(sysAttrs) / sizeof(sysAttrs[0]));
    for (int i = 0; i < totalAttrs; i++) {
        if (HP_InsertEntry(cat_attr_fd, &sysAttrs[i]) != HP_OK) {
            return CAT_ERROR;
        }
    }

    return cat_sync_self_stats();
}

CAT_ErrorCode CAT_Init(const char *dbDir) {
    if (cat_initialized) {
        return CAT_OK;
    }

    const char *dir = (dbDir != NULL && dbDir[0] != '\0') ? dbDir : DBSH_DATA_DIR;
    int written = snprintf(cat_db_dir, sizeof(cat_db_dir), "%s", dir);
    if (written < 0 || written >= (int)sizeof(cat_db_dir)) {
        return CAT_ERROR;
    }
    size_t len = strlen(cat_db_dir);
    while (len > 1 && cat_db_dir[len - 1] == '/') {
        cat_db_dir[--len] = '\0';
    }

    if (mkdir(cat_db_dir, 0755) != 0 && errno != EEXIST) {
        return CAT_ERROR;
    }

    char relPath[DBSH_MAX_PATH];
    char attrPath[DBSH_MAX_PATH];
    char idxPath[DBSH_MAX_PATH];
    CAT_BuildPath(relPath,  sizeof(relPath),  CAT_REL_FILE);
    CAT_BuildPath(attrPath, sizeof(attrPath), CAT_ATTR_FILE);
    CAT_BuildPath(idxPath,  sizeof(idxPath),  CAT_IDX_FILE);

    bool relExists  = (access(relPath,  F_OK) == 0);
    bool attrExists = (access(attrPath, F_OK) == 0);
    bool idxExists  = (access(idxPath,  F_OK) == 0);

    bool needBootstrap = false;
    if (!relExists && !attrExists && !idxExists) {
        if (HP_CreateFile(relPath,  (int)sizeof(RelCatEntry))  != HP_OK ||
            HP_CreateFile(attrPath, (int)sizeof(AttrCatEntry)) != HP_OK ||
            HP_CreateFile(idxPath,  (int)sizeof(IdxCatEntry))  != HP_OK) {
            remove(relPath);
            remove(attrPath);
            remove(idxPath);
            return CAT_ERROR;
        }
        needBootstrap = true;
    } else if (!(relExists && attrExists && idxExists)) {
        return CAT_ERROR;
    }

    if (HP_OpenFile(relPath,  &cat_rel_fd)  != HP_OK ||
        HP_OpenFile(attrPath, &cat_attr_fd) != HP_OK ||
        HP_OpenFile(idxPath,  &cat_idx_fd)  != HP_OK) {
        CAT_Close();
        return CAT_ERROR;
    }

    cat_initialized = true;

    if (needBootstrap) {
        if (cat_bootstrap() != CAT_OK) {
            CAT_Close();
            return CAT_ERROR;
        }
    }

    return CAT_OK;
}

CAT_ErrorCode CAT_Close(void) {
    CAT_ErrorCode rc = CAT_OK;

    if (cat_idx_fd >= 0) {
        if (HP_CloseFile(cat_idx_fd) != HP_OK) rc = CAT_ERROR;
        cat_idx_fd = -1;
    }
    if (cat_attr_fd >= 0) {
        if (HP_CloseFile(cat_attr_fd) != HP_OK) rc = CAT_ERROR;
        cat_attr_fd = -1;
    }
    if (cat_rel_fd >= 0) {
        if (HP_CloseFile(cat_rel_fd) != HP_OK) rc = CAT_ERROR;
        cat_rel_fd = -1;
    }

    cat_initialized = false;
    return rc;
}

CAT_ErrorCode CAT_RegisterTable(const RelCatEntry *relName,
                                const AttrCatEntry *attrs,
                                int attrCount) {
    if (!cat_initialized || relName == NULL || attrs == NULL ||
        attrCount <= 0 || attrCount > DBSH_MAX_ATTRS ||
        relName->relName[0] == '\0') {
        return CAT_ERROR;
    }

    CAT_ErrorCode existsRc = cat_find_rel(relName->relName, NULL, NULL, NULL);
    if (existsRc == CAT_OK) {
        return CAT_EXISTS;
    }
    if (existsRc != CAT_NOTFOUND) {
        return CAT_ERROR;
    }

    AttrCatEntry preparedAttrs[DBSH_MAX_ATTRS];
    int offset = 0;

    for (int i = 0; i < attrCount; i++) {
        if (attrs[i].attrName[0] == '\0') {
            return CAT_ERROR;
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(attrs[j].attrName, attrs[i].attrName) == 0) {
                return CAT_ERROR;
            }
        }

        int len = attrs[i].attrLen;
        if (attrs[i].attrType == TYPE_INT) {
            if (len != (int)sizeof(int)) return CAT_ERROR;
        } else if (attrs[i].attrType == TYPE_FLOAT) {
            if (len != (int)sizeof(float)) return CAT_ERROR;
        } else if (attrs[i].attrType == TYPE_CHAR) {
            if (len <= 0 || len > DBSH_MAX_REC_SIZE) return CAT_ERROR;
        } else {
            return CAT_ERROR;
        }

        if (offset + len > DBSH_MAX_REC_SIZE) {
            return CAT_ERROR;
        }

        memset(&preparedAttrs[i], 0, sizeof(AttrCatEntry));
        snprintf(preparedAttrs[i].relName,  sizeof(preparedAttrs[i].relName),  "%s", relName->relName);
        snprintf(preparedAttrs[i].attrName, sizeof(preparedAttrs[i].attrName), "%s", attrs[i].attrName);
        preparedAttrs[i].attrType = attrs[i].attrType;
        preparedAttrs[i].attrLen  = len;
        preparedAttrs[i].offset   = offset;
        preparedAttrs[i].attrPos  = i;
        preparedAttrs[i].HasISAM  = attrs[i].HasISAM ? 1 : 0;
        offset += len;
    }

    if (offset <= 0 || offset > DBSH_MAX_REC_SIZE) {
        return CAT_ERROR;
    }

    RelCatEntry relCopy;
    memset(&relCopy, 0, sizeof(relCopy));
    snprintf(relCopy.relName, sizeof(relCopy.relName), "%s", relName->relName);
    if (relName->fileName[0] != '\0') {
        snprintf(relCopy.fileName, sizeof(relCopy.fileName), "%s", relName->fileName);
    } else {
        snprintf(relCopy.fileName, sizeof(relCopy.fileName), "%s", relName->relName);
    }
    relCopy.recordSize  = offset;
    relCopy.attrCount   = attrCount;
    relCopy.recordCount = (relName->recordCount >= 0) ? relName->recordCount : 0;
    relCopy.blockCount  = (relName->blockCount >= 0) ? relName->blockCount : 0;
    relCopy.isOrdered   = relName->isOrdered ? 1 : 0;
    if (relCopy.isOrdered && relName->orderedAttr[0] != '\0') {
        snprintf(relCopy.orderedAttr, sizeof(relCopy.orderedAttr), "%s", relName->orderedAttr);
    }
    relCopy.indexCount  = (relName->indexCount >= 0) ? relName->indexCount : 0;

    if (cat_insert_record(cat_rel_fd, (int)sizeof(RelCatEntry), &relCopy) != CAT_OK) {
        return CAT_ERROR;
    }

    for (int i = 0; i < attrCount; i++) {
        if (cat_insert_record(cat_attr_fd, (int)sizeof(AttrCatEntry), &preparedAttrs[i]) != CAT_OK) {
            return CAT_ERROR;
        }
    }

    return cat_sync_self_stats();
}

CAT_ErrorCode CAT_DropTable(const char *relName) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0') {
        return CAT_ERROR;
    }
    if (cat_is_system_table(relName)) {
        return CAT_ERROR;
    }

    int relBlk = 0, relSlot = 0;
    CAT_ErrorCode rc = cat_find_rel(relName, NULL, &relBlk, &relSlot);
    if (rc != CAT_OK) {
        return rc;
    }

    RelCatEntry emptyRel;
    memset(&emptyRel, 0, sizeof(emptyRel));
    if (HP_UpdateEntry(cat_rel_fd, relBlk, relSlot, &emptyRel) != HP_OK) {
        return CAT_ERROR;
    }

    /* Tombstone all attributes of relName */
    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_attr_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }
    char blockBuf[BF_BLOCK_SIZE];
    AttrCatEntry emptyAttr;
    memset(&emptyAttr, 0, sizeof(emptyAttr));

    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_attr_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            AttrCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(AttrCatEntry), sizeof(AttrCatEntry));
            if (entry.relName[0] != '\0' && strcmp(entry.relName, relName) == 0) {
                if (HP_UpdateEntry(cat_attr_fd, b, s, &emptyAttr) != HP_OK) {
                    return CAT_ERROR;
                }
            }
        }
    }

    /* Tombstone all indexes of relName */
    if (BF_GetBlockCounter(cat_idx_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }
    IdxCatEntry emptyIdx;
    memset(&emptyIdx, 0, sizeof(emptyIdx));

    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_idx_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            IdxCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(IdxCatEntry), sizeof(IdxCatEntry));
            if (entry.indexFileName[0] != '\0' && strcmp(entry.relName, relName) == 0) {
                if (HP_UpdateEntry(cat_idx_fd, b, s, &emptyIdx) != HP_OK) {
                    return CAT_ERROR;
                }
            }
        }
    }

    return cat_sync_self_stats();
}

CAT_ErrorCode CAT_GetTableInfo(const char *relName, RelCatEntry *outRel) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' || outRel == NULL) {
        return CAT_ERROR;
    }
    return cat_find_rel(relName, outRel, NULL, NULL);
}

CAT_ErrorCode CAT_GetTableSchema(const char *relName,
                                 AttrCatEntry *outAttrs,
                                 int *outCount) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' ||
        outAttrs == NULL || outCount == NULL) {
        return CAT_ERROR;
    }

    RelCatEntry rel;
    CAT_ErrorCode rc = cat_find_rel(relName, &rel, NULL, NULL);
    if (rc != CAT_OK) {
        *outCount = 0;
        return rc;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_attr_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    int found = 0;
    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_attr_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count; s++) {
            AttrCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(AttrCatEntry), sizeof(AttrCatEntry));
            if (entry.relName[0] != '\0' && strcmp(entry.relName, relName) == 0) {
                if (found < DBSH_MAX_ATTRS) {
                    outAttrs[found++] = entry;
                }
            }
        }
    }

    /* Sort by attrPos ascending (insertion sort) */
    for (int i = 1; i < found; i++) {
        AttrCatEntry key = outAttrs[i];
        int j = i - 1;
        while (j >= 0 && outAttrs[j].attrPos > key.attrPos) {
            outAttrs[j + 1] = outAttrs[j];
            j--;
        }
        outAttrs[j + 1] = key;
    }

    *outCount = found;
    return CAT_OK;
}

CAT_ErrorCode CAT_GetAttrInfo(const char *relName,
                              const char *attrName,
                              AttrCatEntry *outAttr) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' ||
        attrName == NULL || attrName[0] == '\0' || outAttr == NULL) {
        return CAT_ERROR;
    }
    return cat_find_attr(relName, attrName, outAttr, NULL, NULL);
}

CAT_ErrorCode CAT_UpdateTableStats(const char *relName,
                                   int recordCount,
                                   int blockCount,
                                   int isOrdered,
                                   const char *orderedAttr) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' ||
        recordCount < 0 || blockCount < 0) {
        return CAT_ERROR;
    }

    RelCatEntry rel;
    int blk = 0, slot = 0;
    CAT_ErrorCode rc = cat_find_rel(relName, &rel, &blk, &slot);
    if (rc != CAT_OK) {
        return rc;
    }

    rel.recordCount = recordCount;
    rel.blockCount  = blockCount;
    rel.isOrdered   = isOrdered ? 1 : 0;
    memset(rel.orderedAttr, 0, sizeof(rel.orderedAttr));
    if (rel.isOrdered && orderedAttr != NULL && orderedAttr[0] != '\0') {
        snprintf(rel.orderedAttr, sizeof(rel.orderedAttr), "%s", orderedAttr);
    }

    return (HP_UpdateEntry(cat_rel_fd, blk, slot, &rel) == HP_OK) ? CAT_OK : CAT_ERROR;
}

CAT_ErrorCode CAT_RegisterIndex(const IdxCatEntry *idx) {
    if (!cat_initialized || idx == NULL ||
        idx->relName[0] == '\0' || idx->attrName[0] == '\0') {
        return CAT_ERROR;
    }

    RelCatEntry rel;
    int relBlk = 0, relSlot = 0;
    CAT_ErrorCode rc = cat_find_rel(idx->relName, &rel, &relBlk, &relSlot);
    if (rc != CAT_OK) {
        return rc;
    }

    AttrCatEntry attr;
    int attrBlk = 0, attrSlot = 0;
    rc = cat_find_attr(idx->relName, idx->attrName, &attr, &attrBlk, &attrSlot);
    if (rc != CAT_OK) {
        return rc;
    }

    CAT_ErrorCode idxRc = cat_find_idx(idx->relName, idx->attrName, NULL, NULL, NULL);
    if (idxRc == CAT_OK) {
        return CAT_EXISTS;
    }
    if (idxRc != CAT_NOTFOUND) {
        return CAT_ERROR;
    }

    IdxCatEntry idxCopy;
    memset(&idxCopy, 0, sizeof(idxCopy));
    if (idx->indexFileName[0] != '\0') {
        snprintf(idxCopy.indexFileName, sizeof(idxCopy.indexFileName), "%s", idx->indexFileName);
    } else {
        char fullName[64];
        snprintf(fullName, sizeof(fullName), "%s-%s.isam", idx->relName, idx->attrName);
        snprintf(idxCopy.indexFileName, sizeof(idxCopy.indexFileName), "%.19s", fullName);
    }
    snprintf(idxCopy.relName,  sizeof(idxCopy.relName),  "%s", idx->relName);
    snprintf(idxCopy.attrName, sizeof(idxCopy.attrName), "%s", idx->attrName);
    idxCopy.attrType   = attr.attrType;
    idxCopy.attrLen    = attr.attrLen;
    idxCopy.isSorted   = idx->isSorted ? 1 : 0;
    idxCopy.blockCount = (idx->blockCount >= 0) ? idx->blockCount : 0;

    if (cat_insert_record(cat_idx_fd, (int)sizeof(IdxCatEntry), &idxCopy) != CAT_OK) {
        return CAT_ERROR;
    }

    attr.HasISAM = 1;
    if (HP_UpdateEntry(cat_attr_fd, attrBlk, attrSlot, &attr) != HP_OK) {
        return CAT_ERROR;
    }

    rel.indexCount++;
    if (HP_UpdateEntry(cat_rel_fd, relBlk, relSlot, &rel) != HP_OK) {
        return CAT_ERROR;
    }

    return cat_sync_self_stats();
}

CAT_ErrorCode CAT_DropIndex(const char *relName, const char *attrName) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' ||
        attrName == NULL || attrName[0] == '\0') {
        return CAT_ERROR;
    }

    int idxBlk = 0, idxSlot = 0;
    CAT_ErrorCode rc = cat_find_idx(relName, attrName, NULL, &idxBlk, &idxSlot);
    if (rc != CAT_OK) {
        return rc;
    }

    IdxCatEntry emptyIdx;
    memset(&emptyIdx, 0, sizeof(emptyIdx));
    if (HP_UpdateEntry(cat_idx_fd, idxBlk, idxSlot, &emptyIdx) != HP_OK) {
        return CAT_ERROR;
    }

    AttrCatEntry attr;
    int attrBlk = 0, attrSlot = 0;
    if (cat_find_attr(relName, attrName, &attr, &attrBlk, &attrSlot) == CAT_OK) {
        attr.HasISAM = 0;
        if (HP_UpdateEntry(cat_attr_fd, attrBlk, attrSlot, &attr) != HP_OK) {
            return CAT_ERROR;
        }
    }

    RelCatEntry rel;
    int relBlk = 0, relSlot = 0;
    if (cat_find_rel(relName, &rel, &relBlk, &relSlot) == CAT_OK) {
        if (rel.indexCount > 0) rel.indexCount--;
        if (HP_UpdateEntry(cat_rel_fd, relBlk, relSlot, &rel) != HP_OK) {
            return CAT_ERROR;
        }
    }

    return cat_sync_self_stats();
}

CAT_ErrorCode CAT_GetIndexInfo(const char *relName,
                               const char *attrName,
                               IdxCatEntry *outIdx) {
    if (!cat_initialized || relName == NULL || relName[0] == '\0' ||
        attrName == NULL || attrName[0] == '\0' || outIdx == NULL) {
        return CAT_ERROR;
    }
    return cat_find_idx(relName, attrName, outIdx, NULL, NULL);
}

const char *CAT_GetDbDir(void) {
    return cat_db_dir;
}

void CAT_BuildPath(char *outPath, int maxLen, const char *fileName) {
    if (outPath == NULL || maxLen <= 0) return;
    if (fileName == NULL || fileName[0] == '\0') {
        outPath[0] = '\0';
        return;
    }
    snprintf(outPath, (size_t)maxLen, "%s/%s", cat_db_dir, fileName);
}

void CAT_BuildIndexPath(char *outPath, int maxLen,
                        const char *relName, const char *attrName) {
    if (outPath == NULL || maxLen <= 0) return;
    if (relName == NULL || attrName == NULL) {
        outPath[0] = '\0';
        return;
    }
    snprintf(outPath, (size_t)maxLen, "%s/%s-%s.isam", cat_db_dir, relName, attrName);
}

int CAT_GetOpenCatalogBlockCount(const char *fileName) {
    if (!cat_initialized || fileName == NULL) return -1;

    int fd = -1;
    if (strcmp(fileName, CAT_REL_FILE) == 0) {
        fd = cat_rel_fd;
    } else if (strcmp(fileName, CAT_ATTR_FILE) == 0) {
        fd = cat_attr_fd;
    } else if (strcmp(fileName, CAT_IDX_FILE) == 0) {
        fd = cat_idx_fd;
    } else {
        return -1;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(fd, &numBlocks) != BF_OK) {
        return -1;
    }
    return numBlocks;
}

CAT_ErrorCode CAT_GetAllTables(RelCatEntry *outRels, int maxOut, int *outCount) {
    if (!cat_initialized || outRels == NULL || maxOut <= 0 || outCount == NULL) {
        return CAT_ERROR;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_rel_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    int found = 0;
    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks && found < maxOut; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_rel_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count && found < maxOut; s++) {
            RelCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(RelCatEntry), sizeof(RelCatEntry));
            if (entry.relName[0] != '\0') {
                outRels[found++] = entry;
            }
        }
    }

    *outCount = found;
    return CAT_OK;
}

CAT_ErrorCode CAT_GetIndexes(const char *relName,
                             IdxCatEntry *outIdxs,
                             int maxOut,
                             int *outCount) {
    if (!cat_initialized || outIdxs == NULL || maxOut <= 0 || outCount == NULL) {
        return CAT_ERROR;
    }

    int numBlocks = 0;
    if (BF_GetBlockCounter(cat_idx_fd, &numBlocks) != BF_OK) {
        return CAT_ERROR;
    }

    int found = 0;
    char blockBuf[BF_BLOCK_SIZE];
    for (int b = 1; b < numBlocks && found < maxOut; b++) {
        int count = 0;
        if (HP_GetBlockRecords(cat_idx_fd, b, blockBuf, &count) != HP_OK) {
            return CAT_ERROR;
        }
        for (int s = 0; s < count && found < maxOut; s++) {
            IdxCatEntry entry;
            memcpy(&entry, blockBuf + (size_t)s * sizeof(IdxCatEntry), sizeof(IdxCatEntry));
            if (entry.indexFileName[0] != '\0' &&
                (relName == NULL || strcmp(entry.relName, relName) == 0)) {
                outIdxs[found++] = entry;
            }
        }
    }

    *outCount = found;
    return CAT_OK;
}
