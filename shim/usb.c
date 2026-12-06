/*
 * A USB serial port (CDC ACM) for the boot menu, so a PC (or an agent on it)
 * can see the menu's log and choose an entry: Linux makes it /dev/ttyACM0.
 *
 * The controller is the SoC's DWC3 at 0x0a600000. It is used only when its
 * power domain (GCC USB30_PRIM GDSC) and master clock are on, as ABL leaves
 * them after fastboot (xnu 0072's probe on apollo: GDSC 0xf822f000, master
 * CBCR 0x221, DWC3 halted in device mode); an access to a gated block would
 * hang. Only the device controller is restarted, like xnu 0073: soft reset,
 * an event buffer in our memory, endpoint 0, run; the PHY stays as ABL set it
 * up. High speed is forced (DCFG), so the USB 3 side is not used.
 *
 * MMU off: memory is uncached, DMA needs no cache maintenance, only barriers.
 * Polled (usb_poll from the menu's loops), no interrupts. usb_stop() halts
 * the controller before another kernel takes the memory over.
 * Register layout and the control-transfer state machine: Synopsys DWC3 as
 * used by Linux drivers/usb/dwc3 and xnu 0073/0075 (this repo).
 */
#include <stdint.h>
#include "usb.h"

#define GCC_USB30_PRIM_GDSCR	0x0010f004UL	/* bit 31: power on */
#define GCC_USB30_PRIM_MASTER	0x0010f010UL	/* CBCR, bit 31: clock off */
#define GCC_CFG_NOC_USB3_AXI	0x0010f07cUL	/* CBCR (gcc-sm8250.c, from memory: unverified on the phone) */
#define DWC			0x0a600000UL

#define GCTL		0xc110
#define GEVNTADRLO	0xc400
#define GEVNTADRHI	0xc404
#define GEVNTSIZ	0xc408
#define GEVNTCOUNT	0xc40c
#define DCFG		0xc700
#define DCTL		0xc704
#define DEVTEN		0xc708
#define DSTS		0xc70c
#define DALEPENA	0xc720
#define DEPCMDPAR2(n)	(0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)	(0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)	(0xc808 + 0x10 * (n))
#define DEPCMD(n)	(0xc80c + 0x10 * (n))

#define DCTL_RUN_STOP	(1u << 31)
#define DCTL_CSFTRST	(1u << 30)
#define DSTS_HALTED	(1u << 22)

#define CMD_SETEPCONFIG		1
#define CMD_SETTRANSFRESOURCE	2
#define CMD_SETSTALL		4
#define CMD_STARTTRANSFER	6
#define CMD_DEPSTARTCFG		9
#define CMD_ACT			(1u << 10)

#define TRB_HWO		(1u << 0)
#define TRB_LST		(1u << 1)
#define TRB_ISP_IMI	(1u << 10)
#define TRB_IOC		(1u << 11)
#define TRB_NORMAL	(1u << 4)
#define TRB_SETUP	(2u << 4)
#define TRB_STATUS2	(3u << 4)
#define TRB_STATUS3	(4u << 4)
#define TRB_DATA	(5u << 4)

/* physical endpoints: (number << 1) | IN */
#define EP_RX		2	/* 0x01 bulk OUT */
#define EP_TX		3	/* 0x81 bulk IN */
#define EP_INT		5	/* 0x82 interrupt IN (never sent on) */

/* DMA area (in our image; MMU off: its address is the physical one) */
#define D_EVT		0x0000
#define D_EVT_SIZE	0x1000
#define D_TRB_OUT	0x1000
#define D_TRB_IN	0x1010
#define D_TRB_RX	0x1020
#define D_TRB_TX	0x1030
#define D_TRB_INT	0x1040
#define D_SETUP		0x1080
#define D_DATA		0x1100		/* ep0 data, 256 */
#define D_RX		0x1200		/* 512 */
#define D_TX		0x1400		/* 512 */
#define D_SIZE		0x2000

/*
 * The controller's DMA area (event buffer, TRBs, data): fixed RAM above 4 GiB, as xnu 0073 used (its
 * kernel memory). The shim's own .bss sits near 0xA0080000, where ABL loads it: in the 0xA0000000 area
 * that already misbehaved (CPU writes at 0xA2300000+ froze, Linux needed 64 MiB reserved there), and
 * with the buffer there usb_init froze at "event buffer + endpoint 0" (2026-12-06). Nothing else uses
 * 0x180000000 before the next kernel runs (xnu's phys_base is 0x100000000; usb_stop() comes first).
 * A constant, not a pointer variable: no relocation.
 */
#define USB_DMA_PA	0x180000000UL
#define dma		((uint8_t *)USB_DMA_PA)

static struct {
	int up, configured, tx_busy, dtr;
	uint32_t evt_pos;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	char rx_line[64];
	unsigned rx_len;
	int line_ready;
	char tx[4096];		/* ring: what the host has not been sent yet */
	unsigned tx_head, tx_count;
} u;

static inline uint32_t rd(uintptr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void dw(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(DWC + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t dr(uint32_t off)
{
	return rd(DWC + off);
}

static uint64_t pa(uint32_t off)
{
	return (uint64_t)(uintptr_t)dma + off;
}

static void delay_us(unsigned us)
{
	uint64_t f, t0, t;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
	do
		__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
	while (t - t0 < f / 1000000 * us);
}

void usb_trace(const char *step) __attribute__((weak));
static int epcmd_traced;

static int epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	int t = usb_trace && !epcmd_traced++;	/* the first command, step by step (which access hangs) */
	if (t) usb_trace("epcmd: read DEPCMD(0)");
	if (t) (void)dr(DEPCMD(ep));
	if (t) usb_trace("epcmd: write PAR0");
	dw(DEPCMDPAR0(ep), p0);
	if (t) usb_trace("epcmd: write PAR1, PAR2");
	dw(DEPCMDPAR1(ep), p1);
	dw(DEPCMDPAR2(ep), p2);
	if (t) usb_trace("epcmd: write DEPCMD (start)");
	dw(DEPCMD(ep), cmd | CMD_ACT);
	if (t) usb_trace("epcmd: polling (after 20 ms)");
	/* a command that can finish does so well within this: the first read then does not wait on it */
	delay_us(20000);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = dr(DEPCMD(ep));
		if (!(v & CMD_ACT))
			return (v >> 12) & 0xf ? -1 : 0;
		delay_us(1);
	}
	return -1;
}

static void start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(dma + trb);
	t[0] = (uint32_t)pa(buf);
	t[1] = (uint32_t)(pa(buf) >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	__asm__ volatile("dsb sy" ::: "memory");
	epcmd(ep, CMD_STARTTRANSFER, (uint32_t)(pa(trb) >> 32), (uint32_t)pa(trb), 0);
}

static void ep0_start(unsigned ep, uint32_t len, uint32_t ctl)
{
	start_trb(ep, ep ? D_TRB_IN : D_TRB_OUT, ep ? D_DATA : (ctl == TRB_SETUP ? D_SETUP : D_DATA), len, ctl);
}

static void start_setup(void)
{
	u.state = EP0_SETUP;
	ep0_start(0, 8, TRB_SETUP);
}

/* ---- descriptors (byte arrays: the image has no relocations, so no pointer tables) ---- */

/* VID 0x1209 / PID 0x0001: pid.codes' test ID, as xnu 0073 uses. Class EF/02/01: IAD inside. */
static const uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t cfg_desc[75] = {
	9, 2, 75, 0, 2, 1, 0, 0x80, 250,		/* 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 2, 2, 1, 0,			/* IAD: interfaces 0-1, CDC ACM */
	9, 4, 0, 0, 1, 2, 2, 1, 0,			/* interface 0: communication, ACM, AT */
	5, 0x24, 0x00, 0x10, 0x01,			/* header 1.10 */
	5, 0x24, 0x01, 0x00, 1,				/* call management: data on interface 1 */
	4, 0x24, 0x02, 0x02,				/* ACM: line coding + control line state */
	5, 0x24, 0x06, 0, 1,				/* union: 0 controls 1 */
	7, 5, 0x82, 0x03, 16, 0, 8,			/* ep 0x82 interrupt IN, 16 */
	9, 4, 1, 0, 2, 0x0a, 0, 0, 0,			/* interface 1: data */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,		/* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,		/* ep 0x01 bulk OUT, 512 */
};
static const char strings[4][24] = { "", "project-BadApple", "apollo boot menu", "0001" };
static uint8_t line_coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0, 0, 8 };	/* 115200 8N1 (ignored) */

static uint32_t copy_out(uint8_t *to, const uint8_t *from, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		to[i] = from[i];
	return n;
}

static uint32_t string_desc(unsigned idx, uint8_t *out)
{
	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
		return 4;
	}
	if (idx >= 4)
		return 0;
	uint32_t n = 2;
	for (const char *s = strings[idx]; *s; s++) {
		out[n++] = (uint8_t)*s;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

/* ---- bulk ---- */

static void rx_arm(void)
{
	start_trb(EP_RX, D_TRB_RX, D_RX, 512, TRB_NORMAL);
}

static void configure(void)
{
	if (u.configured)
		return;
	if (epcmd(0, CMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    epcmd(EP_RX, CMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    epcmd(EP_RX, CMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(EP_TX, CMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    epcmd(EP_TX, CMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(EP_INT, CMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
		  (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    epcmd(EP_INT, CMD_SETTRANSFRESOURCE, 1, 0, 0))
		return;
	dw(DALEPENA, dr(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	u.configured = 1;
	u.tx_busy = 0;
	rx_arm();
}

static void tx_kick(void)
{
	if (!u.configured || u.tx_busy || !u.tx_count)
		return;
	uint32_t n = u.tx_count < 511 ? u.tx_count : 511;	/* < 512: no zero-length packet needed */
	for (uint32_t i = 0; i < n; i++)
		dma[D_TX + i] = (uint8_t)u.tx[(u.tx_head + i) % sizeof(u.tx)];
	u.tx_head = (u.tx_head + n) % sizeof(u.tx);
	u.tx_count -= n;
	u.tx_busy = 1;
	start_trb(EP_TX, D_TRB_TX, D_TX, n, TRB_NORMAL);
}

static void rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(dma + D_TRB_RX);
	uint32_t len = 512 - (t[2] & 0xffffff);
	for (uint32_t i = 0; i < len && i < 512; i++) {
		char c = (char)dma[D_RX + i];
		if (u.line_ready)
			break;			/* the last line is not taken yet: drop */
		if (c == '\r' || c == '\n') {
			if (u.rx_len) {
				u.rx_line[u.rx_len] = 0;
				u.line_ready = 1;
			}
		} else if (c == 8 || c == 127) {
			if (u.rx_len)
				u.rx_len--;
		} else if (u.rx_len < sizeof(u.rx_line) - 1 && c >= ' ') {
			u.rx_line[u.rx_len++] = c;
		}
	}
	rx_arm();
}

/* ---- endpoint 0 ---- */

static void setup(void)
{
	const volatile uint8_t *st = dma + D_SETUP;
	uint8_t *data = dma + D_DATA;
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | st[3] << 8);
	uint16_t length = (uint16_t)(st[6] | st[7] << 8);
	uint32_t n = 0;
	int ok = 1, data_in = (type & 0x80) != 0;

	if ((type & 0x60) == 0x20) {			/* class (CDC ACM) */
		if (req == 0x20 && !data_in)		/* SET_LINE_CODING: 7 bytes follow, kept as is */
			n = 0;
		else if (req == 0x21 && data_in)	/* GET_LINE_CODING */
			n = copy_out(data, line_coding, 7);
		else if (req == 0x22) {			/* SET_CONTROL_LINE_STATE: bit 0 = DTR (port open) */
			int dtr = value & 1;
			if (dtr && !u.dtr)
				u.line_ready = 0;
			u.dtr = dtr;
		} else if (req == 0x23)			/* SEND_BREAK */
			;
		else
			ok = 0;
	} else if ((type & 0x60) != 0) {
		ok = 0;
	} else if (req == 6) {				/* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1: n = copy_out(data, dev_desc, sizeof(dev_desc)); break;
		case 2: n = copy_out(data, cfg_desc, sizeof(cfg_desc)); break;
		case 3: n = string_desc(value & 0xff, data); ok = n != 0; break;
		default: ok = 0; break;
		}
	} else if (req == 5) {				/* SET_ADDRESS */
		dw(DCFG, (dr(DCFG) & ~(0x7fu << 3)) | ((uint32_t)(value & 0x7f) << 3));
	} else if (req == 9) {				/* SET_CONFIGURATION */
		if (value == 1)
			configure();
	} else if (req == 8) {				/* GET_CONFIGURATION */
		data[0] = (uint8_t)u.configured; n = 1;
	} else if (req == 0) {				/* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 10) {				/* GET_INTERFACE */
		data[0] = 0; n = 1;
	} else if (req == 11 || req == 1 || req == 3) {	/* SET_INTERFACE, CLEAR/SET_FEATURE */
	} else {
		ok = 0;
	}
	if (!ok) {
		epcmd(0, CMD_SETSTALL, 0, 0, 0);
		start_setup();
		return;
	}
	if (length == 0) {
		u.state = EP0_WAIT_STATUS2;
		return;
	}
	u.state = EP0_DATA;
	if (data_in)
		ep0_start(1, n < length ? n : length, TRB_DATA);
	else
		ep0_start(0, 64, TRB_DATA);		/* OUT data (line coding): read and ignored */
}

static void event(uint32_t ev)
{
	if (ev & 1) {					/* device event */
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 1) {			/* bus reset */
			dw(DCFG, dr(DCFG) & ~(0x7fu << 3));
			u.configured = 0;
			u.tx_busy = 0;
			u.dtr = 0;
		} else if (type == 2) {			/* connect done: ep0 max packet 64 */
			epcmd(0, CMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10), 0);
			epcmd(1, CMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10) | (1u << 25), 0);
		} else if (type == 0) {			/* disconnect */
			u.configured = 0;
			u.tx_busy = 0;
			u.dtr = 0;
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f, type = (ev >> 6) & 0xf, status = (ev >> 12) & 0xf;
	if (ep == EP_RX && type == 1) {
		rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		u.tx_busy = 0;
		tx_kick();
		return;
	}
	if (ep > 1)
		return;
	if (type == 1) {				/* XferComplete */
		if (u.state == EP0_SETUP)
			setup();
		else if (u.state == EP0_DATA)
			u.state = EP0_WAIT_STATUS3;
		else if (u.state == EP0_STATUS)
			start_setup();
	} else if (type == 3 && status == 2) {		/* XferNotReady: control status phase */
		if (u.state == EP0_WAIT_STATUS2 || u.state == EP0_WAIT_STATUS3) {
			uint32_t ctl = u.state == EP0_WAIT_STATUS3 ? TRB_STATUS3 : TRB_STATUS2;
			u.state = EP0_STATUS;
			ep0_start(ep, 0, ctl);
		}
	}
}

/* ---- interface ---- */

/* menu.c shows each step when built with MENU_USB_TRACE (which step takes the phone down). Weak: optional. */
static void trace(const char *step)
{
	if (usb_trace)
		usb_trace(step);
}

/* "name xxxxxxxx" pairs into out (the register dump of the trace build) */
static void hexpairs(char *out, const char *const *names, const uint32_t *v, int n)
{
	static const char hx[] = "0123456789abcdef";
	int k = 0;
	for (int i = 0; i < n; i++) {
		for (const char *c = names[i]; *c; c++)
			out[k++] = *c;
		out[k++] = ' ';
		for (int d = 7; d >= 0; d--)
			out[k++] = hx[(v[i] >> (4 * d)) & 0xf];
		out[k++] = ' ';
	}
	out[k ? k - 1 : 0] = 0;
}

/* The registers that say why an access may hang: GCC's USB CBCRs (always readable) and the DWC3 state. */
static void dump(void)
{
	if (!usb_trace)
		return;
	char line[96];
	const char *n1[4], *n2[4], *n3[4], *n4[4];
	uint32_t v[4];
	/* names set at run time (no pointer tables in the image) */
	n1[0] = "f010"; n1[1] = "f014"; n1[2] = "f018"; n1[3] = "f01c";
	for (int i = 0; i < 4; i++) v[i] = rd(0x0010f010UL + 4 * i);
	hexpairs(line, n1, v, 4); trace(line);
	n2[0] = "f04c"; n2[1] = "f050"; n2[2] = "f054"; n2[3] = "f058";
	for (int i = 0; i < 4; i++) v[i] = rd(0x0010f04cUL + 4 * i);
	hexpairs(line, n2, v, 4); trace(line);
	n3[0] = "f05c"; n3[1] = "f07c"; n3[2] = "f080"; n3[3] = "gdsc";
	v[0] = rd(0x0010f05cUL); v[1] = rd(0x0010f07cUL); v[2] = rd(0x0010f080UL); v[3] = rd(GCC_USB30_PRIM_GDSCR);
	hexpairs(line, n3, v, 4); trace(line);
	n4[0] = "id"; n4[1] = "gsts"; n4[2] = "u2phy"; n4[3] = "u3pipe";
	v[0] = dr(0xc120); v[1] = dr(0xc118); v[2] = dr(0xc200); v[3] = dr(0xc2c0);
	hexpairs(line, n4, v, 4); trace(line);
	n4[0] = "dcfg"; n4[1] = "dctl"; n4[2] = "dsts"; n4[3] = "gctl";
	v[0] = dr(DCFG); v[1] = dr(DCTL); v[2] = dr(DSTS); v[3] = dr(GCTL);
	hexpairs(line, n4, v, 4); trace(line);
	n4[0] = "guctl1"; n4[1] = "ver"; n4[2] = "guctl"; n4[3] = "gsbus0";
	v[0] = dr(0xc11c); v[1] = dr(0xc1a0); v[2] = dr(0xc12c); v[3] = dr(0xc100);
	hexpairs(line, n4, v, 4); trace(line);
	n4[0] = "evlo"; n4[1] = "evhi"; n4[2] = "evsz"; n4[3] = "evcnt";
	v[0] = dr(GEVNTADRLO); v[1] = dr(GEVNTADRHI); v[2] = dr(GEVNTSIZ); v[3] = dr(GEVNTCOUNT);
	hexpairs(line, n4, v, 4); trace(line);
}

const char *usb_init(void)
{
	trace("USB: reading power domain + clocks");
	if (!(rd(GCC_USB30_PRIM_GDSCR) & (1u << 31)))
		return "off (power domain down: no fastboot before this boot)";
	if (rd(GCC_USB30_PRIM_MASTER) & (1u << 31))
		return "off (controller clock gated)";
	if (rd(GCC_CFG_NOC_USB3_AXI) & (1u << 31))
		return "off (bus clock 0x10f07c reads gated)";
	trace("USB: reading the controller (GCTL)");
	if ((dr(GCTL) >> 12 & 3) != 2)
		return "off (controller not in device mode)";

	trace("USB: stopping ABL's session");
	dw(DCTL, dr(DCTL) & ~DCTL_RUN_STOP);
	for (int i = 0; i < 100 && !(dr(DSTS) & DSTS_HALTED); i++)
		delay_us(1000);
	int i;
#ifdef USB_SOFT_RESET
	/*
	 * Not by default: on apollo's DWC_usb31 1.80a the first endpoint command after this reset never
	 * completes and reading DEPCMD then stalls the CPU for good (2026-12-06, every clock on, GUCTL1
	 * bit 26 set: no change). The device soft reset also resets the PHY interface there; ABL's
	 * setup (which just ran fastboot) is kept instead and only the device state is replaced.
	 */
	trace("USB: soft reset");
	dw(DCTL, DCTL_CSFTRST);
	for (i = 0; i < 500 && (dr(DCTL) & DCTL_CSFTRST); i++)
		delay_us(1000);
	if (dr(DCTL) & DCTL_CSFTRST)
		return "off (soft reset stuck)";
#else
	trace("USB: no soft reset (ABL's PHY setup kept)");
#endif

	trace("USB: clearing the DMA area at 0x180000000");
	for (unsigned k = 0; k < D_SIZE; k++)
		dma[k] = 0;
	trace("USB: event buffer");
	dw(GEVNTADRLO, (uint32_t)pa(D_EVT));
	dw(GEVNTADRHI, (uint32_t)(pa(D_EVT) >> 32));
	dw(GEVNTSIZ, (1u << 31) | D_EVT_SIZE);		/* interrupt masked: polled */
	dw(GEVNTCOUNT, dr(GEVNTCOUNT) & 0xffff);
	u.evt_pos = 0;
	dw(DCFG, dr(DCFG) & ~(7u | (0x7fu << 3)));	/* high speed, address 0 */
	dw(DEVTEN, 0x7);				/* disconnect, reset, connect done */

	dump();
	/* Databook / Linux dwc3: endpoint commands need the PHY awake: clear the USB2 PHY's suspend and
	 * sleep enables and the USB3 PIPE suspend (as dwc3_send_gadget_ep_cmd / dwc3_phy_setup). */
	trace("USB: PHY suspend off");
	dw(0xc200, dr(0xc200) & ~((1u << 6) | (1u << 8)));
	dw(0xc2c0, dr(0xc2c0) & ~(1u << 17));
	/*
	 * apollo's DWC_usb31 (GSNPSID "3110"; sweet had a DWC3) hung on the first DEPCMD read after a
	 * command started, and GUSB3PIPECTL ignored a write: the USB3 PHY / PIPE clock is down after ABL.
	 * We only run high speed: GUCTL1.DEV_FORCE_20_CLK_FOR_30_CLK clocks the device logic from the USB2
	 * PHY instead (Linux dwc3_core_init sets it when maximum-speed is high/full speed).
	 */
	trace("USB: GUCTL1 force the USB2 clock");
	dw(0xc11c, dr(0xc11c) | (1u << 26));
	dump();
	trace("USB: endpoint 0 commands");
	if (epcmd(0, CMD_DEPSTARTCFG, 0, 0, 0) ||
	    epcmd(0, CMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10), 0) ||
	    epcmd(0, CMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(1, CMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    epcmd(1, CMD_SETTRANSFRESOURCE, 1, 0, 0))
		return "off (endpoint 0 setup failed)";
	dw(DALEPENA, 0x3);
	start_setup();
	trace("USB: run (the PC should see the port now)");
	dw(DCTL, dr(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 100 && (dr(DSTS) & DSTS_HALTED); i++)
		delay_us(1000);
	if (dr(DSTS) & DSTS_HALTED)
		return "off (controller did not start)";
	u.up = 1;
	return 0;
}

void usb_poll(void)
{
	if (!u.up)
		return;
	uint32_t count = dr(GEVNTCOUNT) & 0xffff;
	for (uint32_t done = 0; done < count; done += 4) {
		uint32_t ev = *(volatile uint32_t *)(dma + D_EVT + u.evt_pos);
		u.evt_pos = (u.evt_pos + 4) % D_EVT_SIZE;
		event(ev);
	}
	if (count)
		dw(GEVNTCOUNT, count);
	tx_kick();
}

int usb_connected(void)
{
	return u.up && u.configured && u.dtr;
}

void usb_write(const char *s)
{
	if (!u.up)
		return;
	for (; *s; s++) {
		if (*s == '\n')
			usb_write("\r");
		if (u.tx_count == sizeof(u.tx))
			return;			/* full: nobody reads; dropped */
		u.tx[(u.tx_head + u.tx_count) % sizeof(u.tx)] = *s;
		u.tx_count++;
	}
}

const char *usb_line(void)
{
	if (!u.line_ready)
		return 0;
	u.line_ready = 0;
	u.rx_len = 0;
	return u.rx_line;
}

void usb_flush(unsigned ms)
{
	for (unsigned i = 0; i < ms && u.up && u.configured && (u.tx_count || u.tx_busy); i++) {
		usb_poll();
		delay_us(1000);
	}
}

void usb_stop(void)
{
	if (!u.up)
		return;
	usb_flush(200);
	dw(DCTL, dr(DCTL) & ~DCTL_RUN_STOP);
	for (int i = 0; i < 100 && !(dr(DSTS) & DSTS_HALTED); i++)
		delay_us(1000);
	dw(GEVNTSIZ, (1u << 31));			/* no event buffer: nothing more goes to our memory */
	u.up = 0;
}

/* The console's log lines, also on the serial port (console.c calls this). */
void con_mirror(const char *label, const char *text)
{
	if (!u.up)
		return;
	usb_write(label);
	unsigned l = 0;
	while (label[l])
		l++;
	for (; l < 9; l++)
		usb_write(" ");
	usb_write(text);
	usb_write("\n");
}
