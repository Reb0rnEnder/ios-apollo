#pragma once
#include <stdint.h>

/* 1 when a SWEETDB1 dual-boot container starts at `at` (tools/mkdualboot.py). */
int menu_is_container(uintptr_t at);
/* The boot menu; never returns. */
void menu_main(uintptr_t fdt, uintptr_t container);
