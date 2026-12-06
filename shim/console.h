#pragma once
#include <stdint.h>

#define FB_BASE		0x9c000000	/* reserved-memory cont_splash_region */
#define FB_W		1080
#define FB_H		2400
#define FB_STRIDE	(FB_W * 4)	/* a8r8g8b8, matches mainline simplefb */

#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U
#define BLACK	0xff000000U
#define GREY	0xff808080U
#define SELECT	0xff2050c0U

extern volatile uint32_t *con_fb;

void con_clear(uint32_t bg);
void con_skip(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
/* menu drawing: a full-width band at text row r (bg colour), text from column col */
void con_bar(int r, int col, const char *s, uint32_t fg, uint32_t bg);
int con_cols(void);
extern uint32_t con_label;	/* label colour, YELLOW unless changed */
/* centred text at pixel line y, scaled (drawn over the background) */
void con_big(int y, const char *s, int scale, uint32_t fg);
/* the next con_str/con_hex line goes to text row r */
void con_row(int r);
/* 1: a smaller font (scale 2) for the following lines, 0: back to normal */
void con_small(int on);
/* s at text row r from column col, each cell on bg (no full-width band; current scale) */
void con_text(int r, int col, const char *s, uint32_t fg, uint32_t bg);
/* a filled rectangle in pixels */
void con_rect(int x, int y, int w, int h, uint32_t c);
