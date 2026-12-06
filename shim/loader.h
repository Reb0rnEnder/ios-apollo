#pragma once
#include <stdint.h>

/* Boot the xnu payload ABL loaded as the ramdisk; returns why not. */
const char *loader_boot(uintptr_t dtb);
/* Boot the xnu payload at [start, end); returns why not. */
const char *loader_boot_at(uintptr_t start, uintptr_t end);
int loader_is_payload(uintptr_t at);
uint64_t loader_payload_size(uintptr_t at);
