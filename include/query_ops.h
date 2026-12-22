#ifndef QUERY_OPS_H
#define QUERY_OPS_H

#include <stdbool.h>
#include "catalog.h"

/* --- Record & Schema Helpers (χρησιμοποιούνται και από storage_ops.c) --- */
void rec_build_default_schema(const char *relName,
                              AttrCatEntry *outAttrs,
                              int *outAttrCount,
                              int *outRecordSize);

bool rec_compute_layout(const char *relName,
                        AttrCatEntry *attrs,
                        int attrCount,
                        int *outRecordSize);

bool rec_parse_line(const char *line,
                    const AttrCatEntry *attrs,
                    int attrCount,
                    void *outRecord);

bool rec_parse_value(const char *valStr,
                     AttrType type,
                     int attrLen,
                     void *outBuf);

int  rec_compare_values(const void *a, const void *b, AttrType type, int attrLen);

bool rec_eval_predicate(const void *record,
                        const AttrCatEntry *attr,
                        DBSH_Op op,
                        const void *valueBuf);

void rec_print_header(const AttrCatEntry *attrs, int attrCount);
void rec_print_tuple(const void *record, const AttrCatEntry *attrs, int attrCount);
const char *rec_type_to_str(AttrType type);

/* --- Ενιαίο Output Sink (stdout ή INTO outTable) --- */
typedef struct {
    bool         toTable;
    char         outTableName[DBSH_MAX_NAME];
    AttrCatEntry attrs[DBSH_MAX_ATTRS];
    int          attrCount;
    int          recordSize;
    int          heapFd;
    int          recordCount;
    bool         headerPrinted;
} ResultWriter;

bool rw_init(ResultWriter *rw,
             const char *outTableName, /* NULL => stdout */
             const AttrCatEntry *attrs,
             int attrCount);
bool rw_emit(ResultWriter *rw, const void *record);
bool rw_finish(ResultWriter *rw, int isOrdered, const char *orderedAttr);
void rw_abort(ResultWriter *rw);

/* --- Εντολές Διαχείρισης, Επιθεώρησης & Σχεσιακοί Τελεστές --- */
bool op_load(const char *tableName,
             const char *inputFile,
             const AttrCatEntry *customAttrs,
             int customAttrCount);

bool op_droptable(const char *tableName);
bool op_showdir(void);
bool op_showtables(void);
bool op_tshow(const char *tableName);
bool op_ishow(const char *tableName); /* NULL => όλα τα ευρετήρια */

bool op_select(const char *tableName,
               const char *attrName,
               DBSH_Op op,
               const char *valueStr,
               const char *outTable);

bool op_project(const char *tableName,
                const char projAttrs[][DBSH_MAX_NAME],
                int projCount,
                const char *outTable);

bool op_join(const char *table1, const char *attr1,
             const char *table2, const char *attr2,
             const char *outTable);

#endif /* QUERY_OPS_H */
