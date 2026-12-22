#ifndef IO_COUNTER_H
#define IO_COUNTER_H

#include "bf.h"

void IO_ResetCounter(void);
long IO_GetCounter(void);

BF_ErrorCode io_BF_GetBlock(const int file_desc, const int block_num, BF_Block *block);
BF_ErrorCode io_BF_AllocateBlock(const int file_desc, BF_Block *block);

#ifndef IO_COUNTER_IMPL
#define BF_GetBlock(fd, block_num, block) io_BF_GetBlock((fd), (block_num), (block))
#define BF_AllocateBlock(fd, block)       io_BF_AllocateBlock((fd), (block))
#endif

#endif /* IO_COUNTER_H */