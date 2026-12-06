#pragma once
/* The boot menu's USB serial port (CDC ACM; usb.c). */

/* 0 = running; otherwise why not (the controller is left alone). */
const char *usb_init(void);
/* Handle pending USB events; call often (every few ms) while waiting. */
void usb_poll(void);
/* 1 when a host has the port open (DTR). */
int usb_connected(void);
/* Queue text for the host ('\n' -> CRLF); dropped when nobody reads. */
void usb_write(const char *s);
/* A complete line typed by the host, or 0. Valid until the next call. */
const char *usb_line(void);
/* Wait up to ms for queued text to go out. */
void usb_flush(unsigned ms);
/* Halt the controller (before another kernel takes our memory over). */
void usb_stop(void);
