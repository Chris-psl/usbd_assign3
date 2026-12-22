#ifndef ISAM_H
#define ISAM_H

#ifndef ISAM_BUFFERS_FOR_SORTING
#define ISAM_BUFFERS_FOR_SORTING 50
#endif

#define EQUAL        1
#define LESS_THAN    2
#define GREATER_THAN 3

typedef enum ISAM_ErrorCode {
    ISAM_OK,
    ISAM_ERROR,
    ISAM_EOVAL,
    ISAM_EOF
} ISAM_ErrorCode;

ISAM_ErrorCode ISAM_CreateIndex(
    const char *fileName,
    const char *attrName,
    AttrType attrType,
    const int attrLen
);

ISAM_ErrorCode ISAM_DestroyIndex(
    const char *IndexFileName
);

ISAM_ErrorCode ISAM_OpenIndexFile(
    const char *IndexFileName,
    int *IndexFileDesc
);

ISAM_ErrorCode ISAM_CloseIndexFile(
    int IndexFileDesc
);

ISAM_ErrorCode ISAM_InsertEntry(
    int IndexFileDesc,
    void *entryValue,
    void *entryBlockID
);

ISAM_ErrorCode ISAM_SortAscending(
    int IndexFileDesc
);

ISAM_ErrorCode ISAM_GetNextEntry(
    int IndexFileDesc,
    void *value,
    int operation,
    int *retBlockID
);

void ISAM_PrintError(
    char *ErrorString
);

void ISAM_Close(void);

#endif /* ISAM_H */
