#define IO_COUNTER_IMPL
#include "io_counter.h"

static long io_counter = 0;

void IO_ResetCounter(void) {
    io_counter = 0;
}

long IO_GetCounter(void) {
    return io_counter;
}

BF_ErrorCode io_BF_GetBlock(const int file_desc, const int block_num, BF_Block *block) {
    BF_ErrorCode code = BF_GetBlock(file_desc, block_num, block);
    if (code == BF_OK) {
        io_counter++;
    }
    return code;
}

BF_ErrorCode io_BF_AllocateBlock(const int file_desc, BF_Block *block) {
    BF_ErrorCode code = BF_AllocateBlock(file_desc, block);
    if (code == BF_OK) {
        io_counter++;
    }
    return code;
}