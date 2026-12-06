#pragma once
#include <stdint.h>

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
/* Overwrite an existing 4- or 8-byte /chosen property in place. 1 = done. */
int fdt_chosen_set_u64(uintptr_t fdt, const char *prop, uint64_t v);
/* 1 when the /chosen property's bytes contain needle (e.g. bootargs). */
int fdt_chosen_contains(uintptr_t fdt, const char *prop, const char *needle);
/* totalsize from the header, 0 if not an FDT. */
uint32_t fdt_size(uintptr_t fdt);
