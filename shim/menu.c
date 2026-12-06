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
#include "usb.h"
#include "loader.h"
#include "menu.h"
#include "menu_draw.h"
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
#define FDT_SPARE_PA	0xc4000000UL	/* the FDT, if the kernel would land on it */
/*
 * Where Android's kernel goes: base + its text_offset. Not ABL's own place (this image's 2 MiB base,
 * 0xa0000000): with the shim loaded, writes to 0xa2300000-0xa23fffff freeze the CPU without an
 * exception (probed 2026-12-06; something above EL1 guards that MiB in this boot). The Image header's
 * flags bit 3 lets the kernel sit at any 2 MiB-aligned base.
 */
#define KERNEL_BASE_PA	0xc0000000UL
/* Kept from Linux (FDT /memreserve/): ABL's usual kernel area, which holds the guarded MiB. Boot
 * 2026-12-06 with the kernel at 0xc0080000 and this area free panicked at 34 s (RPMh/AOP timeouts),
 * guessed to be Linux writing into the guarded MiB. */
#define GUARDED_PA	0xa0000000UL
#define GUARDED_SIZE	0x4000000UL
#define PAYLOAD_PA	0xc1000000UL	/* an xnu payload read from UFS */
#define PAYLOAD_MAX	0x20000000UL	/* 512 MiB, below the 0xea000000 pools */

#define PSCI_SYSTEM_OFF		0x84000008UL
#define PSCI_SYSTEM_RESET	0x84000009UL

enum { E_ANDROID, E_IOS, E_RECOVERY, E_FASTBOOT, E_REBOOT, E_OFF, E_COUNT };

/* Reboot reasons, as the kernel's msm-poweroff leaves them for ABL: the PMIC PON soft-reset spare
 * register (reason 1 recovery, 2 bootloader; bits 7:1, or 7:2 on PON subtypes 1-3) and IMEM. */
#define PON_PPID		0x008
#define PON_SUBTYPE		0x05
#define PON_SOFT_RB_SPARE	0x8f
#define IMEM_RESTART_REASON	0x146bf65cUL
#define BAR_LINE		2100	/* the copy-and-jump code's progress bar (start.S: x 140, 800 x 24) */

extern char _head[], chain_tramp[], chain_tramp_end[];
typedef void (*tramp_t)(uint64_t dst, uint64_t src, uint64_t len, uint64_t fdt, uint64_t fb);

#define FLAG_VERBOSE	1	/* Android: show the addresses and wait for power before the jump */

static int keys_ok;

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

static uint64_t rd64(uint64_t a)
{
	return *(volatile uint64_t *)a;
}

/* Wait ms, serving the USB serial port meanwhile. */
static void wait_ms(unsigned ms)
{
	for (unsigned i = 0; i < ms; i++) {
		usb_poll();
		sleep_ms(1);
	}
}

/* ---- Android ---- */

/* Verbose: go on after 2 s (1), or back to the menu (0) when a volume key is pressed meanwhile. */
static int confirm(void)
{
	uint64_t end = ticks() + freq() * 2;
	int prev = keys_ok ? keys_read() : 0;
	while (ticks() < end) {
		if (keys_ok) {
			int now = keys_read(), pressed = now & ~prev;
			prev = now;
			if (pressed & (KEY_UP | KEY_DOWN))
				return 0;
		}
		wait_ms(20);
	}
	return 1;
}

#define ROW_PROBE	30

static void hex_into(char *out, uint64_t v)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < 9; i++)
		out[i] = hex[(v >> (4 * (8 - i))) & 0xf];
	out[9] = 0;
}

/* Touch [at, at+len) a MiB at a time (read, or write zeros), showing the MiB being touched. */
static void probe(const char *what, uint64_t at, uint64_t len, int write)
{
	char line[40];
	int n = 0;
	while (what[n]) {
		line[n] = what[n];
		n++;
	}
	line[n++] = ' ';
	uint64_t sum = 0;
	for (uint64_t off = 0; off < len; off += 0x100000) {
		hex_into(line + n, at + off);
		con_bar(ROW_PROBE, 0, line, WHITE, BLACK);
		uint64_t end = off + 0x100000 < len ? off + 0x100000 : len;
		for (uint64_t a = at + off; a < at + end; a += 8) {
			if (write)
				*(volatile uint64_t *)a = 0;
			else
				sum += *(volatile uint64_t *)a;
		}
	}
	(void)sum;
	hex_into(line + n, at + len);
	con_bar(ROW_PROBE, 0, line, GREY, BLACK);
}

/* The hand-over screen, the same for both systems: a log top left (small font, left on for what
 * follows), the system's name in the middle, an empty progress bar at the bottom. */
#define BAR_X	140
#define BAR_W	800
#define BAR_H	24
static void handover(const char *name)
{
	con_clear(BLACK);
	con_big(1100, name, 8, WHITE);
	con_rect(BAR_X - 6, BAR_LINE - 6, BAR_W + 12, BAR_H + 12, GREY);
	con_rect(BAR_X - 3, BAR_LINE - 3, BAR_W + 6, BAR_H + 6, BLACK);
	con_small(1);
	con_str("boot", name);
}

static void bar(uint64_t done, uint64_t total)
{
	if (total)
		con_rect(BAR_X, BAR_LINE, (int)(BAR_W * (done < total ? done : total) / total), BAR_H, WHITE);
}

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
	if (!(rd64(k + 24) & 8))
		return "Android kernel: must sit at ABL's base (flags)";
	uint64_t dst = KERNEL_BASE_PA + text_offset;
	uint64_t tramp_len = (uint64_t)(chain_tramp_end - chain_tramp);
	/* The copy-and-jump code runs from the container's spare page (0x800 in, before the kernel at 0x2000):
	 * memory ABL loaded for us. Spare RAM such as 0xc0000000 is not safe: boot 2026-12-06 froze there
	 * mid-copy (guess: a device ABL left running, e.g. USB after fastboot boot, writes to it). */
	uint64_t tramp_pa = db->kernel_off >= 0x800 + tramp_len ? db_pa + 0x800 : TRAMP_PA;

	if (overlap(dst, image_size, k, ksize))
		return "Android kernel: its place overlaps the container";
	if (overlap(dst, image_size, r, rsize))
		return "Android ramdisk: inside the kernel's place";
	if (overlap(tramp_pa, tramp_len, dst, image_size) || overlap(tramp_pa, tramp_len, k, ksize))
		return "no room for the trampoline";

	uint32_t fsize = fdt_size(fdt);
	if (!fsize)
		return "no FDT from ABL";
	/* A copy of ABL's FDT, with ABL's kernel area kept from Linux, in spare memory above the kernel. */
	if (overlap(FDT_SPARE_PA, 0x200000, k, ksize) || overlap(FDT_SPARE_PA, 0x200000, r, rsize) ||
	    overlap(FDT_SPARE_PA, 0x200000, dst, image_size) || overlap(FDT_SPARE_PA, 0x200000, fdt, fsize))
		return "no room for the FDT copy";
	uint64_t abl_fdt = fdt;
	fsize = fdt_copy_with_reserve(fdt, FDT_SPARE_PA, GUARDED_PA, GUARDED_SIZE, 0x200000);
	if (!fsize)
		return "FDT: could not add the memory reservation";
	fdt = FDT_SPARE_PA;
	uint64_t old_lo = 0, old_hi = 0;
	fdt_chosen_u64(fdt, "linux,initrd-start", &old_lo);
	fdt_chosen_u64(fdt, "linux,initrd-end", &old_hi);
	if (!fdt_chosen_set_u64(fdt, "linux,initrd-start", r) ||
	    !fdt_chosen_set_u64(fdt, "linux,initrd-end", r + rsize))
		return "FDT: no linux,initrd-start/end to update";

	if (db->flags & FLAG_VERBOSE) {
		uint64_t lo = 0, hi = 0;
		fdt_chosen_u64(fdt, "linux,initrd-start", &lo);
		fdt_chosen_u64(fdt, "linux,initrd-end", &hi);
		con_clear(BLACK);
		con_skip();
		con_skip();
		con_skip();
		con_str("Android", "about to start Linux");
		con_hex("shim at", (uintptr_t)_head);
		con_hex("contain", db_pa);
		con_hex("k src", k);
		con_hex("k size", ksize);
		con_hex("k dst", dst);
		con_hex("txt off", text_offset);
		con_hex("img size", image_size);
		con_hex("rd lo", r);
		con_hex("rd size", rsize);
		con_hex("abl fdt", abl_fdt);
		con_hex("fdt", fdt);
		con_hex2("kept", "at=", GUARDED_PA, "MiB=", GUARDED_SIZE >> 20);
		con_hex("fdt size", fsize);
		con_hex("old rd", old_lo);
		con_hex("old end", old_hi);
		con_hex("new rd", lo);
		con_hex("new end", hi);
		con_hex("tramp", tramp_pa);
		con_hex2("misc", "len=", (uint32_t)tramp_len, "chg=",
			 fdt_chosen_contains(fdt, "bootargs", "androidboot.mode=charger"));
		con_skip();
		con_str("", "volume key within 2 s: back to the menu");
		if (!confirm()) {
			fdt_chosen_set_u64(fdt, "linux,initrd-start", old_lo);
			fdt_chosen_set_u64(fdt, "linux,initrd-end", old_hi);
			return "cancelled";
		}
		/* Read the source, then write the whole destination, a MiB at a time, the address on screen
		 * (2026-12-06: a guarded MiB froze the CPU mid-copy without an exception). */
		probe("READ", k, ksize, 0);
		probe("WRITE", dst, image_size, 1);
	}
	/* The hand-over screen: a log top left, "Android" in the middle, the progress bar (start.S) at the
	 * bottom: white = copied then checked; red = the copy differs; magenta = a fault (ESR/FAR/ELR as
	 * squares above it). */
	handover("Android");
	con_hex("k src", k);
	con_hex("k dst", dst);
	con_hex("k size", ksize);
	con_hex("img size", image_size);
	con_hex("ramdisk", r);
	con_hex("rd size", rsize);
	con_hex("fdt", fdt);
	con_hex2("kept", "at=", GUARDED_PA, "MiB=", GUARDED_SIZE >> 20);
	con_hex("tramp", tramp_pa);
	con_str("mode", fdt_chosen_contains(fdt, "bootargs", "androidboot.mode=charger") ? "charger" : "normal");
	con_str("", "copying the kernel, checking it, starting Linux");
	usb_stop();	/* its DMA area is in this image, which the kernel copy overwrites */
	/* The copy-and-jump code to spare memory, then off we go; this image is overwritten. */
	volatile uint32_t *td = (volatile uint32_t *)tramp_pa;
	for (uint64_t i = 0; i < tramp_len / 4; i++)
		td[i] = ((const uint32_t *)chain_tramp)[i];
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((tramp_t)tramp_pa)(dst, k, (ksize + 7) & ~7UL, fdt, FB_BASE + (uint64_t)BAR_LINE * FB_STRIDE);
	return "kernel returned";
}

/* ---- iOS ---- */

static const char *boot_ios(uintptr_t db_pa)
{
	const struct dualboot *db = (const struct dualboot *)db_pa;
	if (db->xnu_size) {
		uintptr_t p = db_pa + db->xnu_off;
		handover("iOS");
		con_str("payload", "in this image");
		con_hex("at", p);
		con_hex("size", db->xnu_size);
		bar(1, 1);
		const char *err = loader_boot_at(p, p + db->xnu_size);
		con_small(0);
		return err;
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
	handover("iOS");
	con_str("part", part);
	con_hex("lba", first);
	con_hex("size", size);
	con_hex("to", PAYLOAD_PA);
	con_str("", "reading the kernel, then starting it");
	/* the bar: reading, 4 MiB at a time */
	for (uint32_t b = 1; b < blocks; b += 1024) {
		uint32_t n = blocks - b < 1024 ? blocks - b : 1024;
		if (!ufs_read(first + b, n, (void *)(PAYLOAD_PA + (uint64_t)b * 4096))) {
			con_small(0);
			return "UFS read error";
		}
		bar(b + n, blocks);
	}
	bar(1, 1);
	const char *err = loader_boot_at(PAYLOAD_PA, PAYLOAD_PA + size);
	con_small(0);
	return err;
}

/* ---- menu ---- */


/* Characters, not pointers: the image has no relocation pass (shim/build.sh refuses ABS64). */
static const char names[E_COUNT][MD_NAME_LEN] = { "Android", "iOS", "Recovery", "Fastboot", "Reboot", "Power off" };

static const char *name(int entry)
{
	return names[entry];
}

/*
 * Two screens: the main one (Android, iOS, More...) and More (Recovery, Fastboot, Reboot, Power off,
 * Back). view/pos is what is highlighted; pick() turns it into an entry (or MORE / BACK).
 */
#define TOP_N	3
#define MORE_N	(E_COUNT - 2 + 1)
#define P_MORE	(-1)
#define P_BACK	(-2)
static const char top_names[TOP_N][MD_NAME_LEN] = { "Android", "iOS", "More..." };
static const char more_names[MORE_N][MD_NAME_LEN] = { "Recovery", "Fastboot", "Reboot", "Power off", "Back" };
static int view, pos;

static int view_n(void)
{
	return view ? MORE_N : TOP_N;
}

static int pick(void)
{
	if (!view)
		return pos < 2 ? pos : P_MORE;
	return pos < MORE_N - 1 ? E_RECOVERY + pos : P_BACK;
}

/* highlight entry e (its screen) */
static void show_entry(int e)
{
	view = e >= E_RECOVERY;
	pos = view ? e - E_RECOVERY : e;
}

static void draw_entries(void)
{
	md_entries(view ? more_names : top_names, view_n(), pos);
}

static void status(const char *s, uint32_t fg)
{
	md_status(s, fg);
}

static void countdown(int entry, unsigned s)
{
	char line[64];
	int n = 0;
	for (const char *p = name(entry); *p && n < 20; p++)
		line[n++] = *p;
	for (const char *p = " starts in "; *p; p++)
		line[n++] = *p;
	if (s >= 10)
		line[n++] = '0' + (s / 10) % 10;
	line[n++] = '0' + s % 10;
	for (const char *p = " s."; *p; p++)
		line[n++] = *p;
	line[n] = 0;
	md_hint(line);
}

#ifdef MENU_USB_TRACE
/* usb.c: each step of the USB bring-up on screen, held 0.5 s (a reset then shows where) */
void usb_trace(const char *step)
{
	static int r;		/* lines kept under the box, small font: one photo shows them all */
	con_small(1);
	con_row(29 + r++);
	con_str("usb", step);
	con_small(0);
	sleep_ms(300);
}
#endif

static const char *usb_state;	/* set at run time: an initialised pointer would be an absolute relocation */
static int usb_up;

static void draw_all(const char *why_keys)
{
	md_screen(view ? more_names : top_names, view_n(), pos, view ? "more" : "dual boot", why_keys, usb_state);
}

/* Restart with a reason for ABL (recovery / fastboot), as `reboot recovery|bootloader` does. */
static const char *reboot_to(uint8_t reason, uint32_t imem)
{
	uint8_t sub = 0, old = 0, back = 0;
	if (!keys_ok)
		return "PMIC not reachable: hold a key at power-on instead";
	if (!pmic_read(PON_PPID, PON_SUBTYPE, &sub) || !pmic_read(PON_PPID, PON_SOFT_RB_SPARE, &old))
		return "PON not readable: hold a key at power-on instead";
	int shift = sub >= 1 && sub <= 3 ? 2 : 1;
	uint8_t v = (uint8_t)((old & ((1u << shift) - 1)) | (reason << shift));
	if (!pmic_write(PON_PPID, PON_SOFT_RB_SPARE, v))
		return "PON spare not writable: hold a key at power-on instead";
	if (!pmic_read(PON_PPID, PON_SOFT_RB_SPARE, &back) || back != v)
		return "PON spare read back differs";
	usb_stop();
	*(volatile uint32_t *)IMEM_RESTART_REASON = imem;
	__asm__ volatile("dsb sy" ::: "memory");
	psci(PSCI_SYSTEM_RESET);
	return "reset refused";
}

static const char *run(int entry, uintptr_t fdt, uintptr_t db)
{
	switch (entry) {
	case E_ANDROID:
		return boot_android(fdt, db);
	case E_IOS:
		return boot_ios(db);
	case E_RECOVERY:
		return reboot_to(1, 0x77665502);
	case E_FASTBOOT:
		return reboot_to(2, 0x77665500);
	case E_REBOOT:
		usb_stop();
		psci(PSCI_SYSTEM_RESET);
		return "reset refused";
	default:
		usb_stop();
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

/* ---- the serial port: a line per command ---- */

static char lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* An entry by number (0-5) or by name (case ignored, spaces ignored: "poweroff", "power off", "off"). */
static int entry_of(const char *cmd)
{
	if (cmd[0] >= '0' && cmd[0] < '0' + E_COUNT && !cmd[1])
		return cmd[0] - '0';
	for (int e = 0; e < E_COUNT; e++) {
		const char *a = names[e], *b = cmd;
		for (;;) {
			while (*a == ' ')
				a++;
			while (*b == ' ')
				b++;
			if (!*a || !*b || lower(*a) != lower(*b))
				break;
			a++, b++;
		}
		if (!*a && !*b)
			return e;
	}
	if ((cmd[0] == 'o' || cmd[0] == 'O') && (cmd[1] == 'f' || cmd[1] == 'F') && (cmd[2] == 'f' || cmd[2] == 'F') && !cmd[3])
		return E_OFF;
	return -1;
}

static void serial_list(int sel, int counting, unsigned left)
{
	char line[40];
	usb_write("\napollo dual boot\n");
	for (int e = 0; e < E_COUNT; e++) {
		int n = 0;
		line[n++] = e == sel ? '>' : ' ';
		line[n++] = ' ';
		line[n++] = (char)('0' + e);
		line[n++] = ' ';
		for (const char *c = names[e]; *c; c++)
			line[n++] = *c;
		line[n++] = '\n';
		line[n] = 0;
		usb_write(line);
	}
	if (counting) {
		char t[] = "starting the selected entry in N s (stop: wait)\n";
		for (char *c = t; *c; c++)
			if (*c == 'N')
				*c = (char)('0' + (left > 9 ? 9 : left));
		usb_write(t);
	}
	usb_write("commands: a number or name to start it, stop, list\n> ");
}

void menu_main(uintptr_t fdt, uintptr_t db_pa)
{
	const struct dualboot *db = (const struct dualboot *)db_pa;
	int sel = db->default_entry == 1 ? E_IOS : E_ANDROID;
	show_entry(sel);
	keys_ok = keys_init();
	con_label = GREY;

	/* Plugged in while off: ABL boots for the charging screen, which is Android's. */
	if (fdt_chosen_contains(fdt, "bootargs", "androidboot.mode=charger")) {
		const char *why = boot_android(fdt, db_pa);
		con_small(0);
		con_clear(BLACK);
		con_str("ANDROID", why);
		keys_ok = 0;	/* fall through to the menu, which then waits */
	}

	/* The menu first: if the USB bring-up takes the phone down, the screen still shows how far it got. */
	usb_state = "starting...";
	draw_all(keys_ok ? 0 : "keys not readable: default only");
#ifdef MENU_NO_USB
	usb_state = "off (built without it)";
#else
	const char *uwhy = usb_init();
	usb_up = !uwhy;
	usb_state = uwhy ? uwhy : "on: /dev/ttyACM* on the PC (type list)";
#endif
	int was_connected = 0;

	draw_all(keys_ok ? 0 : "keys not readable: default only");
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
		/* the serial port */
		usb_poll();
		int conn = usb_connected();
		if (conn && counting) {		/* a PC has the port open: it decides, no countdown */
			counting = 0;
			md_hint("serial port open: waiting for a command");
		}
		if (conn && !was_connected)
			serial_list(sel, counting, shown);
		was_connected = conn;
		const char *cmd = usb_line();
		if (cmd) {
			int e = entry_of(cmd);
			if (counting && cmd[0] != 'l') {	/* anything but "list" stops the countdown */
				counting = 0;
				md_hint("");
			}
			if (e >= 0) {
				sel = e;
				show_entry(sel);
				draw_all(0);
				usb_write("starting ");
				usb_write(names[e]);
				usb_write("\n");
				status("starting...", GREY);
				const char *why = run(sel, fdt, db_pa);
				draw_all(0);
				status(why, RED);
				usb_write("failed: ");
				usb_write(why);
				usb_write("\n> ");
			} else {
				if (cmd[0] != 's' && cmd[0] != 'l')
					usb_write("unknown command\n");
				serial_list(sel, 0, 0);
			}
		}
		if (!keys_ok) {
			if (!counting && !usb_up)
				for (;;)
					__asm__ volatile("wfe");
			wait_ms(20);
			continue;
		}
		int now = keys_read();
		int pressed = now & ~prev;
		prev = now;
		if (pressed && counting) {
			counting = 0;
			md_hint("");
		}
		if (pressed & KEY_UP) {
			pos = (pos + view_n() - 1) % view_n();
			draw_entries();
		} else if (pressed & KEY_DOWN) {
			pos = (pos + 1) % view_n();
			draw_entries();
		} else if (pressed & KEY_POWER) {
			int e = pick();
			if (e == P_MORE || e == P_BACK) {
				view = e == P_MORE;
				pos = e == P_MORE ? 0 : TOP_N - 1;
				draw_all(0);
			} else {
				sel = e;
				status("starting...", GREY);
				const char *why = run(sel, fdt, db_pa);
				/* Only failures come back: show why and let another entry be picked. */
				draw_all(0);
				status(why, RED);
			}
		}
		wait_ms(20);
	}
}
