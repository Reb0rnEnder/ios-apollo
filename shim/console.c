/*
 * Minimal text console on the ABL splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 */
#include "console.h"
#include "font.h"

static int scale = 3;
#define SCALE		scale
#define CH_W		(8 * SCALE)
#define CH_H		(16 * SCALE)
#define MARGIN		24
#define LABEL_COLS	8

volatile uint32_t *con_fb = (volatile uint32_t *)FB_BASE;
static uint32_t con_bg, draw_bg;
uint32_t con_label = YELLOW;	/* the colour of labels (con_str, con_hex, con_hex2) */
static int row;

/* usb.c: the same lines on the serial port. Weak: the host render (host_test) has none. */
void con_mirror(const char *label, const char *text) __attribute__((weak));
static void mirror(const char *label, const char *text)
{
	if (con_mirror)
		con_mirror(label, text);
}

void con_clear(uint32_t bg)
{
	for (int y = 0; y < FB_H; y++) {
		volatile uint32_t *line = con_fb + y * (FB_STRIDE / 4);
		for (int x = 0; x < FB_W; x++)
			line[x] = bg;
	}
	con_bg = draw_bg = bg;
	row = 0;
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	int x0 = MARGIN + col * CH_W, y0 = MARGIN + row * CH_H;
	if (x0 + CH_W > FB_W || y0 + CH_H > FB_H)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : draw_bg;
			for (int sy = 0; sy < SCALE; sy++) {
				volatile uint32_t *p = con_fb + (y0 + gy * SCALE + sy) * (FB_STRIDE / 4)
						       + x0 + gx * SCALE;
				for (int sx = 0; sx < SCALE; sx++)
					p[sx] = c;
			}
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	row++;
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, con_label);
	put_str(LABEL_COLS, s, WHITE);
	row++;
	mirror(label, s);
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9], text[64];
	int n = 0;
	int col = put_str(0, label, con_label);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, con_label);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	for (const char *p = a; *p && n < 20; p++)
		text[n++] = *p;
	for (int i = 0; i < 8; i++)
		text[n++] = buf[i];
	if (b) {
		col = put_str(col + 1, b, con_label);
		text[n++] = ' ';
		for (const char *p = b; *p && n < 40; p++)
			text[n++] = *p;
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
		for (int i = 0; i < 8; i++)
			text[n++] = buf[i];
	}
	text[n] = 0;
	row++;
	mirror(label, text);
}

/* One whole-width band at text row r in colour bg, with s from column col (menu lines). */
void con_bar(int r, int col, const char *s, uint32_t fg, uint32_t bg)
{
	int y0 = MARGIN + r * CH_H;
	if (r < 0 || y0 + CH_H > FB_H)
		return;
	for (int y = y0 - 6; y < y0 + CH_H + 6; y++) {
		volatile uint32_t *line = con_fb + y * (FB_STRIDE / 4);
		for (int x = 0; x < FB_W; x++)
			line[x] = bg;
	}
	int saved = row;
	row = r;
	draw_bg = bg;
	put_str(col, s, fg);
	draw_bg = con_bg;
	row = saved;
}

void con_text(int r, int col, const char *s, uint32_t fg, uint32_t bg)
{
	int saved = row;
	row = r;
	draw_bg = bg;
	put_str(col, s, fg);
	draw_bg = con_bg;
	row = saved;
}

int con_cols(void)
{
	return (FB_W - 2 * MARGIN) / CH_W;
}

/* s centred horizontally, its top at pixel line y, each font pixel scale x scale. */
void con_big(int y, const char *s, int scale, uint32_t fg)
{
	int n = 0;
	while (s[n])
		n++;
	int x0 = (FB_W - n * 8 * scale) / 2;
	if (x0 < 0 || y < 0 || y + 16 * scale > FB_H)
		return;
	for (int i = 0; i < n; i++) {
		char ch = s[i] < 0x20 || s[i] > 0x7e ? '?' : s[i];
		const unsigned char *g = font8x16[ch - 0x20];
		for (int gy = 0; gy < 16; gy++)
			for (int gx = 0; gx < 8; gx++) {
				if (!(g[gy] & (0x80 >> gx)))
					continue;
				for (int sy = 0; sy < scale; sy++) {
					volatile uint32_t *p = con_fb + (y + gy * scale + sy) * (FB_STRIDE / 4)
							       + x0 + (i * 8 + gx) * scale;
					for (int sx = 0; sx < scale; sx++)
						p[sx] = fg;
				}
			}
	}
}

void con_row(int r)
{
	row = r;
}

void con_small(int on)
{
	scale = on ? 2 : 3;
}

void con_rect(int x, int y, int w, int h, uint32_t c)
{
	for (int j = y; j < y + h && j < FB_H; j++)
		for (int i = x; i < x + w && i < FB_W; i++)
			con_fb[j * (FB_STRIDE / 4) + i] = c;
}
