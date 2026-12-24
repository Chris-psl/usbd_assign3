#include <string.h>

#include "block_records.h"

int blockSetRecord(BF_Block *block, int slot, Record record) {
  if (slot < 0 || slot >= RECORDS_PER_BLOCK)
    return -1;

  char *data = BF_Block_GetData(block);

  /* Αντιγραφή της εγγραφής στη θέση slot του block */
  memcpy(data + slot * sizeof(Record), &record, sizeof(Record));

  /* Τα περιεχόμενα του block άλλαξαν, οπότε πρέπει κάποια στιγμή να γραφτούν
     στον δίσκο */
  BF_Block_SetDirty(block);
  return 0;
}

int blockGetRecord(BF_Block *block, int slot, Record *record) {
  if (slot < 0 || slot >= RECORDS_PER_BLOCK)
    return -1;

  char *data = BF_Block_GetData(block);

  /* Αντιγραφή της εγγραφής από τη θέση slot του block */
  memcpy(record, data + slot * sizeof(Record), sizeof(Record));
  return 0;
}

int blockSetRawRecord(BF_Block *block, int slot, const void *record, int recordSize) {
  if (block == NULL || record == NULL || recordSize <= 0 || recordSize > BF_BLOCK_SIZE)
    return -1;
  if (slot < 0 || slot >= BF_BLOCK_SIZE / recordSize)
    return -1;

  char *data = BF_Block_GetData(block);
  if (data == NULL)
    return -1;

  memcpy(data + (size_t)slot * (size_t)recordSize, record, (size_t)recordSize);
  BF_Block_SetDirty(block);
  return 0;
}

int blockGetRawRecord(BF_Block *block, int slot, void *record, int recordSize) {
  if (block == NULL || record == NULL || recordSize <= 0 || recordSize > BF_BLOCK_SIZE)
    return -1;
  if (slot < 0 || slot >= BF_BLOCK_SIZE / recordSize)
    return -1;

  char *data = BF_Block_GetData(block);
  if (data == NULL)
    return -1;

  memcpy(record, data + (size_t)slot * (size_t)recordSize, (size_t)recordSize);
  return 0;
}
