/*
 * The boot menu screen (GRUB style). Only the console's drawing calls: shim/host_test.c renders it on
 * the PC. No pointer tables or initialised pointers (the shim has no relocation pass).
 *
 *                 apollo                    big, as "Android"/"iOS" on the hand-over screens
 *                dual boot
 *   ┌───────────────────────────────────────┐   drawn as 3-px lines
 *   │                                       │
 *   │ * Android                             │  highlighted: black on white
 *   │   iOS                                 │
 *   │   ...                                 │
 *   │                                       │
 *   └───────────────────────────────────────┘
 *     The highlighted entry starts in 5 s.
 *     (status)
 *
 *     Vol +/-  move the highlight             key guide at the bottom
 *     Power    start the highlighted entry
 *     USB serial: ...
 */
#include "menu_draw.h"
#include "console.h"

#define LIGHT		0xffc0c0c0U	/* box and normal entries */
#define DIM		0xff707070U	/* guide, serial state */

#define TITLE_Y		280		/* "apollo", scale 8 (as handover()) */
#define TITLE_SCALE	8
#define SUB_Y		440
#define BOX_ROW		12		/* text rows at scale 3: 24 + 48 * row */
#define BOX_COL		1
#define BOX_IN		39		/* inner width in characters */
#define ENTRY_ROW	(BOX_ROW + 2)
#define HINT_Y		(24 + 48 * (ENTRY_ROW + box_n + 2) + 40)	/* under the box of the last md_screen */
#define STATUS_Y	(HINT_Y + 56)
#define GUIDE_Y		1980
#define USB_Y		2200
#define LINE_H		40		/* a centred line at scale 2 (32 px) with room */

static int box_n = 6;	/* entries in the box drawn last */

static int len(const char *s)
{
	int n = 0;
	while (s[n])
		n++;
	return n;
}

/* s centred at pixel line y on a cleared band: scale 2, or 1 when it would not fit */
static void center(int y, const char *s, uint32_t fg)
{
	con_rect(0, y - 4, FB_W, LINE_H, BLACK);
	int sc = len(s) * 16 <= FB_W - 32 ? 2 : 1;
	con_big(y + (sc == 1 ? 8 : 0), s, sc, fg);
}

/* The box as lines, like GRUB's box-drawing characters (the font is ASCII only): through the middle of
 * the character cells of rows top..bottom, columns BOX_COL..BOX_COL + BOX_IN + 1. */
#define BOX_LINE	3
static void box(int top, int bottom)
{
	int x0 = 24 + BOX_COL * 24 + 12 - BOX_LINE / 2, x1 = 24 + (BOX_COL + BOX_IN + 1) * 24 + 12 - BOX_LINE / 2;
	int y0 = 24 + top * 48 + 24 - BOX_LINE / 2, y1 = 24 + bottom * 48 + 24 - BOX_LINE / 2;
	con_rect(x0, y0, x1 - x0 + BOX_LINE, BOX_LINE, LIGHT);
	con_rect(x0, y1, x1 - x0 + BOX_LINE, BOX_LINE, LIGHT);
	con_rect(x0, y0, BOX_LINE, y1 - y0 + BOX_LINE, LIGHT);
	con_rect(x1, y0, BOX_LINE, y1 - y0 + BOX_LINE, LIGHT);
}

void md_entries(const char (*names)[MD_NAME_LEN], int n, int sel)
{
	con_small(0);
	for (int e = 0; e < n; e++) {
		char line[BOX_IN + 1];
		int k = 0;
		line[k++] = ' ';
		line[k++] = e == sel ? '*' : ' ';
		line[k++] = ' ';
		for (const char *c = names[e]; *c && k < BOX_IN; c++)
			line[k++] = *c;
		while (k < BOX_IN)
			line[k++] = ' ';
		line[k] = 0;
		con_text(ENTRY_ROW + e, BOX_COL + 1, line, e == sel ? BLACK : LIGHT, e == sel ? WHITE : BLACK);
	}
}

void md_hint(const char *s)
{
	center(HINT_Y, s, LIGHT);
}

void md_status(const char *s, uint32_t fg)
{
	center(STATUS_Y, s, fg);
}

void md_screen(const char (*names)[MD_NAME_LEN], int n, int sel, const char *subtitle, const char *keys_note,
	       const char *usb_state)
{
	con_small(0);
	con_clear(BLACK);
	box_n = n;
	con_big(TITLE_Y, "apollo", TITLE_SCALE, WHITE);
	con_big(SUB_Y, subtitle, 3, DIM);

	box(BOX_ROW, ENTRY_ROW + n + 1);
	md_entries(names, n, sel);

	if (keys_note) {
		center(GUIDE_Y, keys_note, RED);
	} else {
		center(GUIDE_Y, "Vol +/-   move the highlight        ", DIM);
		center(GUIDE_Y + LINE_H, "Power     select                       ", DIM);
		center(GUIDE_Y + 2 * LINE_H, "any key   stop the countdown         ", DIM);
	}
	char u[72];
	int k = 0;
	for (const char *c = "USB serial: "; *c; c++)
		u[k++] = *c;
	for (const char *c = usb_state ? usb_state : "off"; *c && k < 71; c++)
		u[k++] = *c;
	u[k] = 0;
	center(USB_Y, u, DIM);
}
