#pragma once
#include <stdint.h>

/* The boot menu screen, GRUB style: "apollo" big (as the hand-over screens' names), an ASCII box of
 * entries, the countdown/status under it, the key guide and the USB serial state at the bottom. */
#define MD_NAME_LEN	12

/* everything; keys_note replaces the key guide when the keys cannot be read */
void md_screen(const char (*names)[MD_NAME_LEN], int n, int sel, const char *subtitle, const char *keys_note,
	       const char *usb_state);
/* the entries again (selection moved) */
void md_entries(const char (*names)[MD_NAME_LEN], int n, int sel);
/* the line under the box (countdown, "serial port open"); "" clears it */
void md_hint(const char *s);
/* the line under that (starting..., why an entry failed) */
void md_status(const char *s, uint32_t fg);
