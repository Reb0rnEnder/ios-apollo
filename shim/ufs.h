#pragma once
#include <stdint.h>

void test_ufs(void);
/* Take the host over from ABL (read only from then on). 0 = ready, else why not. */
const char *ufs_open(void);
/* GPT partition on LUN 0 by name: first block and size in 4 KiB blocks. 1 = found. */
int ufs_find(const char *name, uint32_t *first, uint32_t *nblocks);
/* Read count 4 KiB blocks from lba into buf (physical = virtual, MMU off). 1 = done. */
int ufs_read(uint32_t lba, uint32_t count, void *buf);
