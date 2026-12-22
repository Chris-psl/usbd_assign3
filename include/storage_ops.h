#ifndef STORAGE_OPS_H
#define STORAGE_OPS_H

#include <stdbool.h>
#include "catalog.h"

bool op_createindex(const char *tableName, const char *attrName);

bool op_dropindex(const char *tableName, const char *attrName);

/* outTable == NULL => in-place ταξινόμηση & rebuild/drop υπαρχόντων .isam */
bool op_order(const char *tableName, const char *attrName, const char *outTable);

/* Bonus +10%: aggAttr == NULL και func == AGG_COUNT => COUNT(*) */
bool op_groupby(const char *groupAttr,
                const char *tableName,
                DBSH_AggFunc func,
                const char *aggAttr,
                const char *outTable);

#endif /* STORAGE_OPS_H */
