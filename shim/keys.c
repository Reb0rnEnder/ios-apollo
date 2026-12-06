/*
 * The three hardware keys, polled from the PMICs through the SPMI arbiter's
 * observer channel (MMU off: plain Device accesses). Same method and
 * addresses as xnu's sweet_keys.c (0060/0084), which apollo boot 4 proved:
 * power = PM8150 PON (PPID 0x008) RT status bit 0, volume-down = bit 1,
 * volume-up = PM8150 GPIO6 (PPID 0x0c5) RT status bit 0, low while pressed.
 * Read only: the one MMIO write per read is the EXT_READL command itself.
 */
#include <stdint.h>
#include "keys.h"

#define ARB_CORE	0x0c440000UL
#define ARB_OBS		0x0e600000UL
#define ARB_CNFG	0x0c40a000UL
#define PON_PPID	0x008u
#define PON_RT		0x0810u
#define VOLUP_PPID	0x0c5u
#define VOLUP_RT	0xc510u
#define NO_APID		0xffffu

static uint16_t pon_apid = NO_APID, volup_apid = NO_APID;

static inline uint32_t rd(uintptr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

/* Arbiter v5 can map a PPID more than once: prefer the apps-owned entry. */
static uint16_t find_apid(uint16_t ppid, uint32_t count)
{
	uint16_t found = NO_APID;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t map = rd(ARB_CORE + 0x900 + 4 * i);
		if (!map || ((map >> 8) & 0xfff) != ppid)
			continue;
		if (found == NO_APID || (rd(ARB_CNFG + 0x700 + 4 * i) & 7) == 0)
			found = (uint16_t)i;
	}
	return found;
}

static int spmi_read(uint16_t apid, uint16_t addr, uint8_t *out)
{
	if (apid == NO_APID)
		return 0;
	uintptr_t ch = ARB_OBS + 0x80UL * apid;
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)ch = (1u << 27) | ((uint32_t)(addr & 0xff) << 4);	/* EXT_READL, 1 byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (int i = 0; i < 100000; i++) {
		uint32_t st = rd(ch + 0x08);
		if (st & 1) {
			if (st & 0x0e)
				return 0;
			*out = (uint8_t)rd(ch + 0x18);
			return 1;
		}
	}
	return 0;
}

int keys_init(void)
{
	uint32_t ver = rd(ARB_CORE), count = rd(ARB_CORE + 4) & 0x7ff;
	if (ver < 0x50000000u || ver >= 0x70000000u || !count || count > 512)
		return 0;
	pon_apid = find_apid(PON_PPID, count);
	volup_apid = find_apid(VOLUP_PPID, count);
	uint8_t v;
	return spmi_read(pon_apid, PON_RT, &v);
}

int keys_read(void)
{
	uint8_t pon = 0, gpio = 1;
	int keys = 0;
	if (spmi_read(pon_apid, PON_RT, &pon)) {
		if (pon & 1)
			keys |= KEY_POWER;
		if (pon & 2)
			keys |= KEY_DOWN;
	}
	if (spmi_read(volup_apid, VOLUP_RT, &gpio) && !(gpio & 1))
		keys |= KEY_UP;
	return keys;
}
