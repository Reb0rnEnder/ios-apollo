/*
 * Dual boot: a menu between Android and iOS, drawn on ABL's splash
 * framebuffer. Used when the boot image's ramdisk is a SWEETDB1 container
 * (tools/mkdualboot.py): the stock Android kernel and ramdisk, and
 * optionally an xnu payload. Without an embedded payload the iOS entry reads
 * one from a GPT partition (default "iosboot", written with
 * `fastboot flash iosboot payload.bin`).
 *
 * Android is started the way ABL starts it: the boot image carries the stock
 * header (cmdline, dtb), so the FDT ABL handed us already holds Android's
 * bootargs and the dtbo overlays; only linux,initrd-start/end are moved to
 * the Android ramdisk inside the container. The kernel goes where ABL puts
 * kernels (its 2 MiB base + text_offset), which is where this shim runs, so a
 * few instructions copied to spare memory do the final copy and jump.
 *
 * Keys: volume up/down move, power selects. Runs with the MMU off.
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "keys.h"
#include "loader.h"
#include "menu.h"
#include "ufs.h"

struct dualboot {
	char magic[8];			/* "SWEETDB1" */
	uint32_t version;		/* 1 */
	uint32_t default_entry;		/* 0 Android, 1 iOS */
	uint32_t timeout_s;		/* 0: wait for a key */
	uint32_t flags;
	uint64_t kernel_off, kernel_size;	/* Android Image (uncompressed arm64) */
	uint64_t ramdisk_off, ramdisk_size;	/* Android ramdisk */
	uint64_t xnu_off, xnu_size;		/* embedded SWEETXNU payload, size 0 if none */
	char ios_part[36];		/* partition with the payload when none is embedded */
};

/* Spare low memory (System RAM to Linux, not used by ABL's images or xnu's 4 GiB high bank). */
#define TRAMP_PA	0xc0000000UL	/* the copy-and-jump code */
#define FDT_SPARE_PA	0xc0200000UL	/* the FDT, if the kernel would land on it */
#define PAYLOAD_PA	0xc1000000UL	/* an xnu payload read from UFS */
#define PAYLOAD_MAX	0x20000000UL	/* 512 MiB, below the 0xea000000 pools */

#define PSCI_SYSTEM_OFF		0x84000008UL
#define PSCI_SYSTEM_RESET	0x84000009UL

enum { E_ANDROID, E_IOS, E_REBOOT, E_OFF, E_COUNT };

extern char _head[], chain_tramp[], chain_tramp_end[];
typedef void (*tramp_t)(uint64_t dst, uint64_t src, uint64_t len, uint64_t fdt);

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t));
	return t;
}

static uint64_t freq(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
}

static void sleep_ms(unsigned ms)
{
	uint64_t end = ticks() + freq() / 1000 * ms;
	while (ticks() < end)
		;
}

static void psci(uint64_t fn)
{
	register uint64_t x0 __asm__("x0") = fn;
	__asm__ volatile("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
			 "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
}

static int overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
	return a < b + blen && b < a + alen;
}

static void copy64(uint64_t dst, uint64_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static uint64_t rd64(uint64_t a)
{
	return *(volatile uint64_t *)a;
}

/* ---- Android ---- */

static const char *boot_android(uintptr_t fdt, uintptr_t db_pa)
{
	const struct dualboot *db = (const struct dualboot *)db_pa;
	uint64_t k = db_pa + db->kernel_off, ksize = db->kernel_size;
	uint64_t r = db_pa + db->ramdisk_off, rsize = db->ramdisk_size;

	if (!ksize || (k & 7) || *(volatile uint32_t *)(k + 0x38) != 0x644d5241)	/* "ARM\x64" */
		return "Android kernel: not an arm64 Image";
	uint64_t text_offset = rd64(k + 8), image_size = rd64(k + 16);
	if (!image_size)
		image_size = ksize;
	if (image_size < ksize)
		return "Android kernel: image_size too small";
	uint64_t dst = ((uintptr_t)_head & ~0x1fffffUL) + text_offset;
	uint64_t tramp_len = (uint64_t)(chain_tramp_end - chain_tramp);

	if (overlap(dst, image_size, k, ksize))
		return "Android kernel: its place overlaps the container";
	if (overlap(dst, image_size, r, rsize))
		return "Android ramdisk: inside the kernel's place";
	if (overlap(TRAMP_PA, 0x1000, dst, image_size) || overlap(TRAMP_PA, 0x1000, k, ksize))
		return "no room for the trampoline";

	uint32_t fsize = fdt_size(fdt);
	if (!fsize)
		return "no FDT from ABL";
	if (overlap(fdt, fsize, dst, image_size) || overlap(fdt, fsize, TRAMP_PA, 0x1000)) {
		if (fsize > 0x200000 || overlap(FDT_SPARE_PA, fsize, k, ksize) ||
		    overlap(FDT_SPARE_PA, fsize, r, rsize))
			return "FDT in the kernel's place and cannot move";
		copy64(FDT_SPARE_PA, fdt, fsize);
		fdt = FDT_SPARE_PA;
	}
	if (!fdt_chosen_set_u64(fdt, "linux,initrd-start", r) ||
	    !fdt_chosen_set_u64(fdt, "linux,initrd-end", r + rsize))
		return "FDT: no linux,initrd-start/end to update";

	con_clear(BLACK);
	/* The copy-and-jump code to spare memory, then off we go; this image is overwritten. */
	volatile uint32_t *td = (volatile uint32_t *)TRAMP_PA;
	for (uint64_t i = 0; i < tramp_len / 4; i++)
		td[i] = ((const uint32_t *)chain_tramp)[i];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((tramp_t)TRAMP_PA)(dst, k, (ksize + 7) & ~7UL, fdt);
	return "kernel returned";
}

/* ---- iOS ---- */

static const char *boot_ios(uintptr_t db_pa)
{
	const struct dualboot *db = (const struct dualboot *)db_pa;
	if (db->xnu_size) {
		uintptr_t p = db_pa + db->xnu_off;
		con_clear(BLACK);
		return loader_boot_at(p, p + db->xnu_size);
	}

	char part[37];
	for (int i = 0; i < 36; i++)
		part[i] = db->ios_part[i];
	part[36] = 0;
	if (!part[0])
		return "no iOS payload in this image";
	const char *why = ufs_open();
	if (why)
		return why;
	uint32_t first, nblocks;
	if (!ufs_find(part, &first, &nblocks))
		return "no iOS boot partition";
	if (!ufs_read(first, 1, (void *)PAYLOAD_PA))
		return "UFS read error";
	if (!loader_is_payload(PAYLOAD_PA))
		return "iOS boot partition: no payload (flash payload.bin)";
	uint64_t size = loader_payload_size(PAYLOAD_PA);
	if (!size || size > (uint64_t)nblocks * 4096 || size > PAYLOAD_MAX)
		return "iOS boot partition: bad payload header";
	uint32_t blocks = (uint32_t)((size + 4095) / 4096);
	if (blocks > 1 && !ufs_read(first + 1, blocks - 1, (void *)(PAYLOAD_PA + 4096)))
		return "UFS read error";
	con_clear(BLACK);
	return loader_boot_at(PAYLOAD_PA, PAYLOAD_PA + size);
}

/* ---- menu ---- */

#define ROW_TITLE	2
#define ROW_FIRST	6
#define ROW_STEP	2
#define ROW_HINT	(ROW_FIRST + ROW_STEP * E_COUNT + 2)
#define ROW_STATUS	(ROW_HINT + 3)

/* Characters, not pointers: the image has no relocation pass (shim/build.sh refuses ABS64). */
static const char names[E_COUNT][12] = { "Android", "iOS", "Reboot", "Power off" };

static const char *name(int entry)
{
	return names[entry];
}

static void draw_entries(int sel)
{
	for (int i = 0; i < E_COUNT; i++)
		con_bar(ROW_FIRST + ROW_STEP * i, 2, name(i), WHITE, i == sel ? SELECT : BLACK);
}

static void status(const char *s, uint32_t fg)
{
	con_bar(ROW_STATUS, 0, s, fg, BLACK);
}

static void countdown(int entry, unsigned s)
{
	char line[40];
	int n = 0;
	for (const char *p = name(entry); *p && n < 20; p++)
		line[n++] = *p;
	const char *in = " in ";
	while (*in)
		line[n++] = *in++;
	if (s >= 10)
		line[n++] = '0' + (s / 10) % 10;
	line[n++] = '0' + s % 10;
	line[n++] = ' ';
	line[n++] = 's';
	line[n] = 0;
	con_bar(ROW_HINT + 1, 0, line, GREY, BLACK);
}

static void draw_all(int sel, const char *why_keys)
{
	con_clear(BLACK);
	con_bar(ROW_TITLE, 0, "apollo dual boot", YELLOW, BLACK);
	draw_entries(sel);
	con_bar(ROW_HINT, 0, why_keys ? why_keys : "Vol +/-: move   Power: select", GREY, BLACK);
}

static const char *run(int entry, uintptr_t fdt, uintptr_t db)
{
	switch (entry) {
	case E_ANDROID:
		return boot_android(fdt, db);
	case E_IOS:
		return boot_ios(db);
	case E_REBOOT:
		psci(PSCI_SYSTEM_RESET);
		return "reset refused";
	default:
		psci(PSCI_SYSTEM_OFF);
		return "power off refused";
	}
}

int menu_is_container(uintptr_t at)
{
	static const char want[] = "SWEETDB1";
	for (int i = 0; i < 8; i++)
		if (((volatile const char *)at)[i] != want[i])
			return 0;
	return ((const struct dualboot *)at)->version == 1;
}

void menu_main(uintptr_t fdt, uintptr_t db_pa)
{
	const struct dualboot *db = (const struct dualboot *)db_pa;
	int sel = db->default_entry == 1 ? E_IOS : E_ANDROID;
	int keys_ok = keys_init();

	/* Plugged in while off: ABL boots for the charging screen, which is Android's. */
	if (fdt_chosen_contains(fdt, "bootargs", "androidboot.mode=charger")) {
		const char *why = boot_android(fdt, db_pa);
		con_clear(BLACK);
		con_str("ANDROID", why);
		keys_ok = 0;	/* fall through to the menu, which then waits */
	}

	draw_all(sel, keys_ok ? 0 : "keys not readable: default only");
	unsigned timeout = db->timeout_s;
	int counting = timeout != 0;
	uint64_t f = freq(), deadline = ticks() + f * timeout;
	unsigned shown = ~0u;
	/* A key still held from power-on (or from the last menu) does not count until released. */
	int prev = keys_ok ? keys_read() : 0;

	for (;;) {
		if (counting) {
			uint64_t t = ticks();
			if (t >= deadline) {
				counting = 0;
				status("starting...", GREY);
				const char *why = run(sel, fdt, db_pa);
				status(why, RED);
				continue;
			}
			unsigned left = (unsigned)((deadline - t + f - 1) / f);
			if (left != shown) {
				countdown(sel, left);
				shown = left;
			}
		}
		if (!keys_ok) {
			if (!counting)
				for (;;)	/* nothing more to do without keys */
					__asm__ volatile("wfe");
			continue;
		}
		int now = keys_read();
		int pressed = now & ~prev;
		prev = now;
		if (pressed && counting) {
			counting = 0;
			con_bar(ROW_HINT + 1, 0, "", GREY, BLACK);
		}
		if (pressed & KEY_UP) {
			sel = (sel + E_COUNT - 1) % E_COUNT;
			draw_entries(sel);
		} else if (pressed & KEY_DOWN) {
			sel = (sel + 1) % E_COUNT;
			draw_entries(sel);
		} else if (pressed & KEY_POWER) {
			status("starting...", GREY);
			const char *why = run(sel, fdt, db_pa);
			/* Only failures come back: show why and let another entry be picked. */
			draw_all(sel, 0);
			status(why, RED);
		}
		sleep_ms(20);
	}
}
