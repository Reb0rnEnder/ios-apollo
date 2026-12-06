/*
 * The three hardware keys, polled from the PMICs through the SPMI arbiter's
 * observer channel (MMU off: plain Device accesses). Same method and
 * addresses as xnu's sweet_keys.c (0060/0084), which apollo boot 4 proved:
 * power = PM8150 PON (PPID 0x008) RT status bit 0, volume-down = bit 1,
 * volume-up = PM8150 GPIO6 (PPID 0x0c5) RT status bit 0, low while pressed.
 * Reads go through the observer channel (the one MMIO write per read is the
 * EXT_READL command). pmic_write() is the only PMIC write: through the apps
 * EE's own channel, and only to a block the arbiter says EE 0 owns; the
 * menu uses it for the reboot reason (PON soft-reset spare register).
 */
#include <stdint.h>
#include "keys.h"

#define ARB_CORE	0x0c440000UL
#define ARB_OBS		0x0e600000UL
#define ARB_CNFG	0x0c40a000UL
#define ARB_CHNLS	0x0c600000UL	/* write channels, 0x10000 per APID (DT reg-names "chnls") */
#define PON_PPID	0x008u
#define PON_RT		0x0810u
#define VOLUP_PPID	0x0c5u
#define VOLUP_RT	0xc510u
#define NO_APID		0xffffu

static uint16_t pon_apid = NO_APID, volup_apid = NO_APID;
static uint32_t apid_count;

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
	apid_count = count;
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

int pmic_read(uint16_t ppid, uint8_t reg, uint8_t *out)
{
	if (!apid_count)
		return 0;
	return spmi_read(find_apid(ppid, apid_count), (uint16_t)((ppid & 0xff) << 8 | reg), out);
}

int pmic_write(uint16_t ppid, uint8_t reg, uint8_t v)
{
	if (!apid_count)
		return 0;
	uint16_t apid = find_apid(ppid, apid_count);
	if (apid == NO_APID || (rd(ARB_CNFG + 0x700 + 4 * apid) & 7) != 0)
		return 0;	/* not ours to write */
	uintptr_t ch = ARB_CHNLS + 0x10000UL * apid;
	*(volatile uint32_t *)(ch + 0x10) = v;		/* WDATA0 */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)ch = (0u << 27) | ((uint32_t)reg << 4);	/* EXT_WRITEL, 1 byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (int i = 0; i < 100000; i++) {
		uint32_t st = rd(ch + 0x08);
		if (st & 1)
			return !(st & 0x0e);
	}
	return 0;
}
