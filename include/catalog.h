#ifndef CATALOG_H
#define CATALOG_H

#include "bf.h"

#define DBSH_SORT_BUFFERS 50
#define DBSH_DATA_DIR     "data"

#define DBSH_MAX_NAME     20
#define DBSH_MAX_PATH     256
#define DBSH_MAX_ATTRS    32
#define DBSH_MAX_TABLES   64
#define DBSH_MAX_INDEXES  128
#define DBSH_MAX_LINE     1024
#define DBSH_MAX_VAL_LEN  128
#define DBSH_MAX_REC_SIZE BF_BLOCK_SIZE

#define CAT_REL_FILE      "relations.tabl"
#define CAT_ATTR_FILE     "rel-attribs.tabl"
#define CAT_IDX_FILE      "indx.tabl"

#define CAT_REL_NAME      "relations"
#define CAT_ATTR_NAME     "rel-attribs"
#define CAT_IDX_NAME      "indx"

typedef enum { TYPE_INT = 0, TYPE_CHAR = 1, TYPE_FLOAT = 2 } AttrType;

typedef enum {
    OP_EQ  = 1, /* =  (compatible with ISAM EQUAL) */
    OP_LT  = 2, /* <  (compatible with ISAM LESS_THAN) */
    OP_GT  = 3, /* >  (compatible with ISAM GREATER_THAN) */
    OP_NEQ = 4, /* != */
    OP_LE  = 5, /* <= */
    OP_GE  = 6  /* >= */
} DBSH_Op;

typedef enum {
    AGG_COUNT = 0,
    AGG_SUM   = 1,
    AGG_MIN   = 2,
    AGG_MAX   = 3,
    AGG_AVG   = 4
} DBSH_AggFunc;

typedef enum { CAT_OK, CAT_ERROR, CAT_NOTFOUND, CAT_EXISTS } CAT_ErrorCode;

typedef struct {
    char relName[20];      /* Όνομα πίνακα (μοναδικό) */
    char fileName[20];     /* Όνομα αρχείου δεδομένων στον δίσκο */
    int recordSize;        /* Συνολικό μέγεθος εγγραφής σε bytes */
    int attrCount;         /* Πλήθος domains (στηλών) */
    int recordCount;       /* Τρέχον πλήθος εγγραφών */
    int blockCount;        /* Πλήθος μπλοκ δεδομένων */
    int isOrdered;         /* 0: αταξινόμητος, 1: ταξινομημένος */
    char orderedAttr[20];  /* Όνομα domain ταξινόμησης (αν isOrdered == 1) */
    int indexCount;        /* Πλήθος ενεργών ευρετηρίων ISAM στον πίνακα */
} RelCatEntry;

typedef struct {
    char relName[20];      /* Πίνακας στον οποίο ανήκει το domain */
    char attrName[20];     /* Όνομα domain */
    AttrType attrType;     /* Τύπος δεδομένων (INT ή CHAR ή FLOAT) */
    int attrLen;           /* Μέγεθος σε bytes (4 για INT/FLOAT, N για CHAR(N)) */
    int offset;            /* Μετατόπιση (σε bytes) από την αρχή της εγγραφής */
    int attrPos;           /* Θέση στήλης στον πίνακα (0, 1, 2, ...) */
    int HasISAM;           /* 0: χωρίς ευρετήριο, 1: υπάρχει ISAM index */
} AttrCatEntry;

typedef struct {
    char indexFileName[20]; /* π.χ. "customers-id.isam" */
    char relName[20];       /* Πίνακας στον οποίο αναφέρεται */
    char attrName[20];      /* Domain δεικτοδότησης */
    AttrType attrType;      /* Τύπος κλειδιού */
    int attrLen;            /* Μήκος κλειδιού σε bytes */
    int isSorted;           /* 1: ταξινομημένο 2-επιπέδων ISAM */
    int blockCount;         /* Πλήθος μπλοκ του αρχείου .isam */
} IdxCatEntry;

/* --- Required Catalog API --- */
CAT_ErrorCode CAT_Init(const char *dbDir);
CAT_ErrorCode CAT_Close(void);

CAT_ErrorCode CAT_RegisterTable(const RelCatEntry *relName,
                                const AttrCatEntry *attrs,
                                int attrCount);

CAT_ErrorCode CAT_DropTable(const char *relName);

CAT_ErrorCode CAT_GetTableInfo(const char *relName, RelCatEntry *outRel);

CAT_ErrorCode CAT_GetTableSchema(const char *relName,
                                 AttrCatEntry *outAttrs,
                                 int *outCount);

CAT_ErrorCode CAT_GetAttrInfo(const char *relName,
                              const char *attrName,
                              AttrCatEntry *outAttr);

CAT_ErrorCode CAT_UpdateTableStats(const char *relName,
                                   int recordCount,
                                   int blockCount,
                                   int isOrdered,
                                   const char *orderedAttr);

CAT_ErrorCode CAT_RegisterIndex(const IdxCatEntry *idx);
CAT_ErrorCode CAT_DropIndex(const char *relName, const char *attrName);

CAT_ErrorCode CAT_GetIndexInfo(const char *relName,
                               const char *attrName,
                               IdxCatEntry *outIdx);

/* Helpers for inspection and path resolution  */
const char   *CAT_GetDbDir(void);
void          CAT_BuildPath(char *outPath, int maxLen, const char *fileName);
void          CAT_BuildIndexPath(char *outPath, int maxLen,
                                 const char *relName, const char *attrName);
int           CAT_GetOpenCatalogBlockCount(const char *fileName);
CAT_ErrorCode CAT_GetAllTables(RelCatEntry *outRels, int maxOut, int *outCount);
CAT_ErrorCode CAT_GetIndexes(const char *relName,
                             IdxCatEntry *outIdxs,
                             int maxOut,
                             int *outCount);

#endif /* CATALOG_H */
