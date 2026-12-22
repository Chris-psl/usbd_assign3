#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bf.h"
#include "block_records.h"
#include "io_counter.h"
#include "hp_file.h"
#include "record.h"

/* Βοηθητικό macro: καλεί μια συνάρτηση του επιπέδου BF και, σε περίπτωση
   σφάλματος, εκτυπώνει την περιγραφή του και επιστρέφει HP_ERROR */
#define CALL_BF(call)         \
  {                           \
    BF_ErrorCode code = call; \
    if (code != BF_OK) {      \
      BF_PrintError(code);    \
      return HP_ERROR;        \
    }                         \
  }

/* Static table to keep track of pinned header blocks */
static BF_Block *header_blocks[BF_MAX_OPEN_FILES] = {NULL};

/* Helper function: returns a pointer to HP_info inside Block 0 for fileDesc */
static HP_info *get_hp_info(int fileDesc) {
  if (fileDesc < 0 || fileDesc >= BF_MAX_OPEN_FILES || header_blocks[fileDesc] == NULL) {
    return NULL;
  }
  return (HP_info *)BF_Block_GetData(header_blocks[fileDesc]);
}

/*
 * Creates a new heap file on disk and initializes its header block (Block 0)
 * with the file type, an empty-file state and a reset iterator.
 * Then marks the header block as dirty so changes are written to disk, unpins it 
 * and closes the file.
 * Returns HP_OK on success or HP_ERROR otherwise
 */
HP_ErrorCode HP_CreateFile(const char *fileName, int recordSize) {
  if (fileName == NULL || recordSize <= 0 || recordSize > BF_BLOCK_SIZE) {
    return HP_ERROR;
  }

  int fd;
  BF_Block *block = NULL;
  BF_ErrorCode code;

  CALL_BF(BF_CreateFile(fileName));
  CALL_BF(BF_OpenFile(fileName, &fd));

  BF_Block_Init(&block);
  code = BF_AllocateBlock(fd, block); 
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    BF_CloseFile(fd);
    return HP_ERROR;
  }

  HP_info *info = (HP_info *)BF_Block_GetData(block);
  if (info == NULL) {
    BF_UnpinBlock(block);
    BF_Block_Destroy(&block);
    BF_CloseFile(fd);
    return HP_ERROR;
  }

  memset(info, 0, sizeof(HP_info));
  strcpy(info->file_type, "HEAP_FILE");
  info->last_block_id = 0;               /* File has no data blocks yet */
  info->last_block_records = 0;          /* Records in the last block */
  info->record_size = recordSize;
  info->max_records_block = BF_BLOCK_SIZE / recordSize;
  info->iter_block_id = 0;
  info->iter_position = 0;
  info->iter_search_id = -1;

  BF_Block_SetDirty(block);

  code = BF_UnpinBlock(block);
  BF_Block_Destroy(&block);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_CloseFile(fd);
    return HP_ERROR;
  }

  CALL_BF(BF_CloseFile(fd));

  return HP_OK;
}

/*
 * Opens an existing heap file, keeps its header block pinned in memory, gets the metadata
 * and resets the iterator state.
 * On success, stores the file descriptor in *fileDesc and returns HP_OK.
 * If any verification fails, unpins the header block, closes the file and returns HP_ERROR.
 */
HP_ErrorCode HP_OpenFile(const char *fileName, int *fileDesc) {
  if (fileName == NULL || fileDesc == NULL) {
    return HP_ERROR;
  }

  BF_ErrorCode code;

  CALL_BF(BF_OpenFile(fileName, fileDesc));

  BF_Block_Init(&header_blocks[*fileDesc]);

  code = BF_GetBlock(*fileDesc, 0, header_blocks[*fileDesc]);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&header_blocks[*fileDesc]); 
    header_blocks[*fileDesc] = NULL;
    BF_CloseFile(*fileDesc);
    return HP_ERROR;
  }

  HP_info *info = get_hp_info(*fileDesc);
  if (info == NULL) {
    BF_UnpinBlock(header_blocks[*fileDesc]);
    BF_Block_Destroy(&header_blocks[*fileDesc]);
    header_blocks[*fileDesc] = NULL;
    BF_CloseFile(*fileDesc);
    return HP_ERROR;
  }

  if (strncmp(info->file_type, "HEAP_FILE", sizeof(info->file_type)) != 0) {
    BF_UnpinBlock(header_blocks[*fileDesc]);
    BF_Block_Destroy(&header_blocks[*fileDesc]);
    header_blocks[*fileDesc] = NULL;
    BF_CloseFile(*fileDesc);
    return HP_ERROR;
  }

  info->iter_block_id = 0;
  info->iter_position = 0;
  info->iter_search_id = -1;
  BF_Block_SetDirty(header_blocks[*fileDesc]);

  return HP_OK;
}

/*
 * Closes the file in the BF layer by releasing its header block, 
 * so that all pending changes are written to the disk.
 * Returns HP_OK on success or HP_ERROR if the file is not open or any step fails.
 */
HP_ErrorCode HP_CloseFile(int fileDesc) {

  if (fileDesc < 0 || fileDesc >= BF_MAX_OPEN_FILES || header_blocks[fileDesc] == NULL)
    return HP_ERROR;

  HP_ErrorCode result = HP_OK;
  BF_ErrorCode code;

  /* Keep going even if unpinning fails, to avoid leaking memory or the file descriptor */
  code = BF_UnpinBlock(header_blocks[fileDesc]);
  if (code != BF_OK) {
    BF_PrintError(code);
    result = HP_ERROR;
  }

  BF_Block_Destroy(&header_blocks[fileDesc]);
  header_blocks[fileDesc] = NULL;

  code = BF_CloseFile(fileDesc);
  if (code != BF_OK) {
    BF_PrintError(code);
    result = HP_ERROR;
  }
  return result;
}

/*
 * Adds a record at the end of the heap file. Allocates a new block to store the record
 * if the file has no data blocks yet or the last block is full.
 * Otherwise stores it in the next free slot of the last block.
 * Updates the file metadata accordingly.
 * Returns HP_OK on success or HP_ERROR otherwise.
 */
HP_ErrorCode HP_InsertEntry(int fileDesc, const void *record) {
  HP_info *info = get_hp_info(fileDesc);
  if (info == NULL || record == NULL) {
    return HP_ERROR;
  }

  BF_Block *block = NULL;
  BF_ErrorCode code;

  int new_block = (info->last_block_id == 0 || info->last_block_records == info->max_records_block);
  int slot = new_block ? 0 : info->last_block_records;

  BF_Block_Init(&block);

  if (new_block) {
    code = BF_AllocateBlock(fileDesc, block);
    if (code == BF_OK) {
      info->last_block_id++;
      info->last_block_records = 0;
      BF_Block_SetDirty(header_blocks[fileDesc]);
    }
  } else {
    code = BF_GetBlock(fileDesc, info->last_block_id, block);
  }
  
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  if (blockSetRawRecord(block, slot, record, info->record_size) != 0) { /* automatically does SetDirty */
    BF_UnpinBlock(block);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  info->last_block_records = slot + 1;
  BF_Block_SetDirty(header_blocks[fileDesc]);

  code = BF_UnpinBlock(block);
  BF_Block_Destroy(&block);
  if (code != BF_OK) {
    BF_PrintError(code);
    return HP_ERROR;
  }
  return HP_OK;
}

/*
 * Returns the number of valid records stored in block blockid,
 * or 0 if blockid is not a data block (including the header block, Block 0).
 */
 static int get_block_record_count(HP_info *info, int blockid) {
  if (blockid < 1 || blockid > info->last_block_id) {
    return 0;
  }
  if (blockid == info->last_block_id) {
    return info->last_block_records;
  }
  return info->max_records_block;
}

/*
 * Scans the whole file and prints every record whose field fieldName equals *value.
 * If value is NULL, all records are printed. 
 * For "id" and "postcode" value must point to an int, for the other fields to a string.
 * Returns HP_OK on success, HP_ERROR on invalid arguments or if any step fails.
 */
HP_ErrorCode HP_PrintAllEntries(int fileDesc, char *fieldName, void *value) {
  HP_info *info = get_hp_info(fileDesc);
  if (info == NULL) {
    return HP_ERROR;
  }

  if (value != NULL) {
    if (fieldName == NULL) {
      return HP_ERROR;
    }
    if (strcmp(fieldName, "id") != 0 &&
        strcmp(fieldName, "firstname") != 0 &&
        strcmp(fieldName, "lastname") != 0 &&
        strcmp(fieldName, "postcode") != 0 &&
        strcmp(fieldName, "city") != 0) {
      return HP_ERROR;
    }
  }

  if (info->last_block_id == 0) {
    return HP_OK;
  }

  BF_Block *block;
  BF_Block_Init(&block);
  Record rec;

  for (int b = 1; b <= info->last_block_id; b++) {
    BF_ErrorCode code = BF_GetBlock(fileDesc, b, block);
    if (code != BF_OK) {
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }

    int count = get_block_record_count(info, b);
    for (int s = 0; s < count; s++) {
      if (blockGetRecord(block, s, &rec) != 0) {
        BF_UnpinBlock(block);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }

      int match = 0;
      if (value == NULL) {
        match = 1;
      } else if (strcmp(fieldName, "id") == 0) {
        match = (rec.id == *(int *)value);
      } else if (strcmp(fieldName, "postcode") == 0) {
        match = (rec.postcode == *(int *)value);
      } else if (strcmp(fieldName, "firstname") == 0) {
        match = (strcmp(rec.firstname, (char *)value) == 0);
      } else if (strcmp(fieldName, "lastname") == 0) {
        match = (strcmp(rec.lastname, (char *)value) == 0);
      } else if (strcmp(fieldName, "city") == 0) {
        match = (strcmp(rec.city, (char *)value) == 0);
      }

      if (match) {
        printRecord(rec);
      }
    }

    code = BF_UnpinBlock(block);
    if (code != BF_OK) {
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }
  }

  BF_Block_Destroy(&block);
  return HP_OK;
}

/*
 * Reads the record at slot position of block blockid into *record.
 * Returns HP_OK on success, HP_ERROR if the arguments or the position are invalid
 * or if any step fails.
 */
HP_ErrorCode HP_GetEntry(int fileDesc, int blockid, int position, void *record) {
  HP_info *info = get_hp_info(fileDesc);
  if (info == NULL || record == NULL) {
    return HP_ERROR;
  }

  int count = get_block_record_count(info, blockid);
  if (count == 0 || position < 0 || position >= count) {
    return HP_ERROR;
  }

  BF_Block *block;
  BF_Block_Init(&block);

  BF_ErrorCode code = BF_GetBlock(fileDesc, blockid, block);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  if (blockGetRawRecord(block, position, record, info->record_size) != 0) {
    BF_UnpinBlock(block);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  code = BF_UnpinBlock(block);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  BF_Block_Destroy(&block);
  return HP_OK;
}

/*
 * Iterate over the records whose id equals *value. 
 * Each call stores the next matching record in *record and returns HP_OK. 
 * When there are no more matches, it returns HP_EOF and resets the iterator.
 * The iterator position is kept in the header block, so it persists between calls.
 * Changing the searched id restarts the scan from the beginning.
 * Returns HP_ERROR on invalid arguments or if any step fails.
 */
HP_ErrorCode HP_GetNextRecordWithID(int fileDesc, Record *record, void *value) {
  HP_info *info = get_hp_info(fileDesc);
  if (info == NULL || record == NULL || value == NULL) {
    return HP_ERROR;
  }

  if (info->last_block_id == 0) {
    info->iter_block_id = 0;
    info->iter_position = 0;
    BF_Block_SetDirty(header_blocks[fileDesc]);
    return HP_EOF;
  }

  int target_id = *(int *)value;

  if (info->iter_block_id < 1 || info->iter_search_id != target_id) {
    info->iter_block_id = 1;
    info->iter_position = 0;
    info->iter_search_id = target_id;
    BF_Block_SetDirty(header_blocks[fileDesc]);
  }

  BF_Block *block;
  BF_Block_Init(&block);
  Record rec;

  for (int b = info->iter_block_id; b <= info->last_block_id; b++) {
    BF_ErrorCode code = BF_GetBlock(fileDesc, b, block);
    if (code != BF_OK) {
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }

    int count = get_block_record_count(info, b);
    int start_slot = (b == info->iter_block_id) ? info->iter_position : 0;

    for (int s = start_slot; s < count; s++) {
      if (blockGetRecord(block, s, &rec) != 0) {
        BF_UnpinBlock(block);
        BF_Block_Destroy(&block);
        return HP_ERROR;
      }

      if (rec.id == target_id) {
        *record = rec;

        /* Point the iterator at the slot after the match for the next call */
        if (s + 1 < count) {
          info->iter_block_id = b;
          info->iter_position = s + 1;
        } else {
          info->iter_block_id = b + 1;
          info->iter_position = 0;
        }
        BF_Block_SetDirty(header_blocks[fileDesc]);

        code = BF_UnpinBlock(block);
        if (code != BF_OK) {
          BF_PrintError(code);
          BF_Block_Destroy(&block);
          return HP_ERROR;
        }
        BF_Block_Destroy(&block);
        return HP_OK;
      }
    }

    code = BF_UnpinBlock(block);
    if (code != BF_OK) {
      BF_PrintError(code);
      BF_Block_Destroy(&block);
      return HP_ERROR;
    }
  }

  BF_Block_Destroy(&block);

  /* Reset the iterator */
  info->iter_block_id = 0;
  info->iter_position = 0;
  BF_Block_SetDirty(header_blocks[fileDesc]);

  return HP_EOF;
}

/**
 * Returns the number of valid records in block blockid, or 0 if blockid is not a valid data block.
 */
HP_ErrorCode HP_GetBlockRecords(int fileDesc, int blockid, void *records, int *count) {
    HP_info *info = get_hp_info(fileDesc);
    if (info == NULL || records == NULL || count == NULL) {
        return HP_ERROR;
    }

    int rec_count = get_block_record_count(info, blockid);
    if (rec_count == 0) {
        *count = 0;
        return HP_ERROR;
    }

    BF_Block *block = NULL;
    BF_Block_Init(&block);

    BF_ErrorCode code = BF_GetBlock(fileDesc, blockid, block);
    if (code != BF_OK) {
        BF_PrintError(code);
        BF_Block_Destroy(&block);
        return HP_ERROR;
    }

    for (int s = 0; s < rec_count; s++) {
        if (blockGetRawRecord(block, s, (char *)records + s * info->record_size, info->record_size) != 0) {
            BF_UnpinBlock(block);
            BF_Block_Destroy(&block);
            return HP_ERROR;
        }
    }

    code = BF_UnpinBlock(block);
    BF_Block_Destroy(&block);
    if (code != BF_OK) {
        BF_PrintError(code);
        return HP_ERROR;
    }

    *count = rec_count;
    return HP_OK;
}

/*
 * Overwrites the record at slot position of block blockid with *record.
 * Returns HP_OK on success, HP_ERROR if the arguments or the position are invalid
 * or if any step fails.
 */
HP_ErrorCode HP_UpdateEntry(int fileDesc, int blockid, int position, const void *record) {
  HP_info *info = get_hp_info(fileDesc);
  if (info == NULL || record == NULL) {
    return HP_ERROR;
  }

  int count = get_block_record_count(info, blockid);
  if (count == 0 || position < 0 || position >= count) {
    return HP_ERROR;
  }

  BF_Block *block;
  BF_Block_Init(&block);

  BF_ErrorCode code = BF_GetBlock(fileDesc, blockid, block);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  if (blockSetRawRecord(block, position, record, info->record_size) != 0) {
    BF_UnpinBlock(block);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  code = BF_UnpinBlock(block);
  if (code != BF_OK) {
    BF_PrintError(code);
    BF_Block_Destroy(&block);
    return HP_ERROR;
  }

  BF_Block_Destroy(&block);
  return HP_OK;
}
