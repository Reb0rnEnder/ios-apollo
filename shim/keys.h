#pragma once

#define KEY_POWER	1
#define KEY_UP		2
#define KEY_DOWN	4

/* 1 when the arbiter and the power key's PMIC block answer. */
int keys_init(void);
/* KEY_* bits of the keys held now. */
int keys_read(void);
