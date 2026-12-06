/* Render the console layout on the host: ./out/host_test && view out/host.ppm */
#include <stdio.h>
#include "console.h"
#include "menu_draw.h"

static uint32_t host_fb[FB_H * FB_STRIDE / 4];

static void save(const char *path)
{
	FILE *f = fopen(path, "wb");
	fprintf(f, "P6 %d %d 255\n", FB_W, FB_H);
	for (int i = 0; i < FB_W * FB_H; i++) {
		unsigned char px[3] = { host_fb[i] >> 16, host_fb[i] >> 8, host_fb[i] };
		fwrite(px, 1, 3, f);
	}
	fclose(f);
}

int main(void)
{
	con_fb = host_fb;
	/* the boot menu (menu_draw.c) as menu.c draws it during a countdown */
	static const char top[3][MD_NAME_LEN] = { "Android", "iOS", "More..." };
	static const char more[5][MD_NAME_LEN] = { "Recovery", "Fastboot", "Reboot", "Power off", "Back" };
	md_screen(top, 3, 0, "dual boot", 0, "off (built without it)");
	md_hint("Android starts in 5 s.");
	save("out/menu.ppm");
	md_screen(more, 5, 4, "more", 0, "off (built without it)");
	save("out/menu-more.ppm");
	con_clear(RED);
	con_str("SHIM", "sweet milestone 2");
	con_hex("MMFR0", 0x0000000000101122ULL);
	con_hex2("PSCI", "ver=", 0x10001, "smccc=", 0x10002);
	con_hex2("CPU7", "ret=", 0, "mpidr=", 0x81000700);
	con_clear(BLUE);
	con_str("PANIC", "sync exception");
	con_hex("ESR", 0x96000010);
	save("out/host.ppm");
	return 0;
}
