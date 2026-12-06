#pragma once

#define KEY_POWER	1
#define KEY_UP		2
#define KEY_DOWN	4

/* 1 when the arbiter and the power key's PMIC block answer. */
int keys_init(void);
/* KEY_* bits of the keys held now. */
int keys_read(void);
#include <stdint.h>
/* One PMIC register by PPID (SID << 8 | peripheral): 1 = done. Valid after keys_init(). */
int pmic_read(uint16_t ppid, uint8_t reg, uint8_t *out);
/* Only to a peripheral the apps EE owns; 1 = written. */
int pmic_write(uint16_t ppid, uint8_t reg, uint8_t v);
