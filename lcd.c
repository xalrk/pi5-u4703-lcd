/* lcd: the UCTRONICS U4703 / UC-410 screen (3.5", 480 x 320) from user space on a Raspberry Pi 5, by PIO.
 * MIT licence (see LICENSE).
 *
 * The board: three 74HC595s in a chain drive an ILI9488 on a 16-bit parallel bus. Every write to the panel
 * is 24 bits shifted in MSB first, the control byte (0x11 a command, 0x15 data: bit 2 is the ILI9488's D/C)
 * then the 16-bit word, high byte first, on GPIO10 (data) and GPIO11 (shift clock, sampled on its rising
 * edge); GPIO7 low during the shifting, its rising edge latching the 595s onto the bus; then GPIO8 pulsed
 * low and high, the panel's write strobe. (On older Pis this went out as 4 SPI bytes, a 0x00 first that
 * falls out of the chain. GPIO8 is also the select of the board's touch chip, an XPT2046: touch isn't read.)
 *
 * Here one PIO state machine on RP1 does all of it, word after word, fed by DMA from /dev/pio0 (the kernel's
 * rp1-pio driver; its ioctls are in <misc/rp1_pio_if.h>, so no library is needed): a word in the FIFO is
 * ctl << 24 | value << 8. The program, with the shift clock as side-set (high when idle, as SPI mode 3):
 *
 *   0  pull block        side 1      ; wait for a word
 *   1  set pins, 0b10    side 1      ; GPIO7 (latch) low, GPIO8 (strobe) high
 *   2  set x, 23         side 1
 *   3  out pins, 1       side 0      ; a bit onto GPIO10, clock low
 *   4  jmp x--, 3        side 1      ; clock high: the 595s take it
 *   5  set pins, 0b11    side 1 [L]  ; latch high: the 595s' outputs onto the panel's bus
 *   6  set pins, 0b01    side 1 [S]  ; strobe low
 *   7  set pins, 0b11    side 1      ; strobe high: the panel takes the word (and wraps to 0)
 *
 * 2 cycles a bit, 56 a word with the delays L and S. Measured on a Pi 5 (29 Nov 2026), a full frame:
 * divider 4 (25 MHz bits) 172 ms, 3 (33 MHz) 129 ms, 2 (50 MHz) 86 ms; all three drew right (2 is past what a
 * 74HC595 is rated for at 3.3 V, so 3 is the default). Needs no SPI: the PIO takes the pins over from SPI0 if
 * config.txt still enables it, and once it has had them, SPI0 can't drive them again until a reboot.
 */
#include "lcd.h"
#include <errno.h>
#include <fcntl.h>
#include <misc/rp1_pio_if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define P_LATCH 7  /* and P_STROBE = 8: the SET pins */
#define P_DATA 10
#define P_CLK 11
#define CTL_CMD 0x11
#define CTL_DATA 0x15
#define LATCH_DELAY 1
#define STROBE_DELAY 1
#define BAND 8

static int fd = -1, sm = -1;
static pid_t owner;     /* the process that opened it (a forked child must not drive it) */
static int div_;        /* the PIO clock divider */
static int running;     /* the state machine is enabled */
static int failed;      /* a transfer failed since the flag was last cleared (panel_init) */
static uint32_t *buf;   /* words for one transfer */
static size_t cap;      /* its size in words */
static size_t n;        /* words in it */
static uint16_t shadow[LCD_W * LCD_H];
static int have_shadow; /* shadow holds what the panel shows */

static int fail(const char *what)
{
	fprintf(stderr, "lcd: %s: %s\n", what, strerror(errno));
	return -1;
}

static int io(unsigned long req, void *arg, const char *what)
{
	return ioctl(fd, req, arg) < 0 ? fail(what) : 0;
}

/* sleeps t ms, all of it: a signal doesn't cut it short (the panel needs its delays) */
static void ms(int t)
{
	struct timespec ts = { t / 1000, (t % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* the queue: words gathered in buf, sent by DMA when it fills or on flush */
static int flush(void)
{
	if (!n) return 0;
	struct rp1_pio_sm_xfer_data32_args x = { .sm = sm, .dir = RP1_PIO_DIR_TO_SM,
	                                         .data_bytes = n * 4, .data = buf };
	n = 0;
	/* a signal can interrupt the transfer: the kernel then leaves its progress in x, and the same call resumes */
	int r;
	while ((r = ioctl(fd, PIO_IOC_SM_XFER_DATA32, &x)) < 0 && errno == EINTR)
		;
	if (r < 0) {
		failed = 1;
		return fail("DMA transfer");
	}
	return 0;
}

/* a word into the queue (a failed send is recorded in failed) */
static void put(uint8_t ctl, uint16_t v)
{
	buf[n++] = (uint32_t)ctl << 24 | (uint32_t)v << 8;
	if (n == cap) flush();
}

static void cmd(uint8_t c) { put(CTL_CMD, c); }
static void dat(uint16_t d) { put(CTL_DATA, d); }

/* the screen is open, by this process */
static int usable(void)
{
	if (running && getpid() == owner) return 1;
	errno = EBADF;
	fail("the screen isn't open (lcd_open) in this process");
	return 0;
}

int lcd_wait(void)
{
	if (!running || getpid() != owner) return 0;
	if (flush() < 0) return -1;
	/* The DMA may still hold its buffers after the transfer's ioctl returns: wait for the FIFO to stay empty for
	 * three polls (600 us), which is also longer than the last word takes to go out (56 PIO cycles: at most 71 us,
	 * at divider 255). If the queue doesn't drain in the time it should take (four DMA buffers and the FIFO at
	 * this divider, and a margin), the state machine has stopped: give up. */
	double limit = now() + (4.0 * cap + 8) * 56 * div_ / 200e6 + 0.5;
	struct rp1_pio_sm_fifo_state_args f = { .sm = sm, .tx = 1 };
	for (int quiet = 0; quiet < 3;) {
		if (ioctl(fd, PIO_IOC_SM_FIFO_STATE, &f) < 0) {
			if (errno == EINTR) continue;
			failed = 1;
			return fail("FIFO state");
		}
		quiet = f.empty ? quiet + 1 : 0;
		if (!f.empty && now() > limit) {
			failed = 1;
			errno = ETIMEDOUT;
			return fail("the PIO stopped taking data");
		}
		struct timespec t = { 0, 200000 };
		while (nanosleep(&t, &t) < 0 && errno == EINTR)
			;
	}
	return 0;
}

static void cmdv(uint8_t c, int k, const uint8_t *p)
{
	cmd(c);
	for (int i = 0; i < k; i++) dat(p[i]);
}
#define CMD(c, ...) do { static const uint8_t p_[] = { __VA_ARGS__ }; cmdv(c, sizeof p_, p_); } while (0)
#define PAUSE(t) do { lcd_wait(); ms(t); } while (0)

/* The ILI9488's setup: the chip's common vendor sequence (gamma curves, frame rate, power, VCOM), the same
 * values as in other ILI9488 drivers (TFT_eSPI's, for one). */
static int panel_init(int inverted, int madctl)
{
	failed = 0;
	cmd(0x01); PAUSE(120);                          /* software reset */
	CMD(0xE0, 0x00, 0x03, 0x09, 0x08, 0x16, 0x0A, 0x3F, 0x78, 0x4C, 0x09, 0x0A, 0x08, 0x16, 0x1A, 0x0F);
	CMD(0xE1, 0x00, 0x16, 0x19, 0x03, 0x0F, 0x05, 0x32, 0x45, 0x46, 0x04, 0x0E, 0x0D, 0x35, 0x37, 0x0F);
	CMD(0xB1, 0xA0);                                /* frame rate */
	CMD(0xB4, 0x02);                                /* inversion: 2-dot */
	CMD(0xC0, 0x04, 0x04);                          /* power control 1 */
	CMD(0xC1, 0x41);                                /* power control 2 */
	CMD(0xC5, 0x00, 0x48, 0x80);                    /* VCOM */
	CMD(0xB6, 0x02);                                /* display function */
	cmdv(0x36, 1, (uint8_t[]){ madctl });            /* memory access control */
	CMD(0x3A, 0x55);                                /* 16 bits a pixel */
	CMD(0x53, 0x2C);                                /* CTRL display */
	CMD(0x55, 0x80);                                /* adaptive brightness */
	CMD(0x56, 0x80);
	CMD(0xE9, 0x00);
	CMD(0xF7, 0xA9, 0x51, 0x2C, 0x82);              /* adjust control 3 */
	cmd(0x11); PAUSE(120);                          /* sleep out */
	if (inverted) {                                 /* this board's glass needs inversion on (u4703 -I: off) */
		cmd(0x21);
	} else {
		CMD(0xC0, 0x17, 0x15);
		CMD(0xC1, 0x41);
		CMD(0xC5, 0x00, 0x0A, 0x80);
	}
	PAUSE(250);
	cmd(0x29); PAUSE(20);                           /* display on */
	return failed ? -1 : 0;
}

/* (11 words: they only queue, lcd_rect's first flush sends them) */
static void window(int x0, int y0, int x1, int y1)
{
	cmd(0x2B); dat(y0 >> 8); dat(y0 & 0xff); dat(y1 >> 8); dat(y1 & 0xff);
	cmd(0x2A); dat(x0 >> 8); dat(x0 & 0xff); dat(x1 >> 8); dat(x1 & 0xff);
	cmd(0x2C);
}

int lcd_rect(const uint16_t *fb, int x0, int y0, int x1, int y1)
{
	if (!usable()) return -1;
	if (!fb || x0 < 0 || y0 < 0 || x0 > x1 || y0 > y1 || x1 >= LCD_W || y1 >= LCD_H) {
		errno = EINVAL;
		return fail("lcd_rect: no frame, or a rectangle not inside the screen");
	}
	window(x0, y0, x1, y1);
	for (int y = y0; y <= y1; y++) {
		const uint16_t *row = fb + y * LCD_W;
		for (int x = x0; x <= x1; x++) {
			buf[n++] = (uint32_t)CTL_DATA << 24 | (uint32_t)row[x] << 8;
			if (n == cap && flush() < 0) goto bad;
		}
		if (have_shadow) memcpy(shadow + y * LCD_W + x0, row + x0, (size_t)(x1 - x0 + 1) * 2);
	}
	if (flush() < 0) goto bad;
	return 0;
bad:
	/* the panel may now hold part of this rectangle: the next lcd_update sends the whole frame */
	have_shadow = 0;
	return -1;
}

int lcd_frame(const uint16_t *fb)
{
	have_shadow = 0;   /* (lcd_rect needn't copy the rows: the whole frame is copied below) */
	if (lcd_rect(fb, 0, 0, LCD_W - 1, LCD_H - 1) < 0) return -1;
	memcpy(shadow, fb, sizeof shadow);
	have_shadow = 1;
	return LCD_W * LCD_H;
}

int lcd_update(const uint16_t *fb)
{
	if (!usable()) return -1;
	if (!fb) {
		errno = EINVAL;
		return fail("lcd_update: no frame");
	}
	if (!have_shadow) return lcd_frame(fb);
	/* tiles of TILE columns by BAND rows; in each band, runs of changed tiles are sent as one rectangle,
	 * bridging gaps of up to GAP clean tiles (a rectangle's window costs 11 words, a tile 64) */
	enum { TILE = 16, NT = LCD_W / TILE, GAP = 0 };
	int sent = 0;
	for (int b = 0; b < LCD_H; b += BAND) {
		char dirty[NT] = { 0 };
		for (int y = b; y < b + BAND; y++) {
			const uint16_t *r = fb + y * LCD_W, *s = shadow + y * LCD_W;
			for (int t = 0; t < NT; t++)
				if (!dirty[t] && memcmp(r + t * TILE, s + t * TILE, TILE * 2)) dirty[t] = 1;
		}
		for (int t = 0; t < NT;) {
			if (!dirty[t]) { t++; continue; }
			int e = t;
			for (int k = t + 1; k < NT && k <= e + 1 + GAP; k++)
				if (dirty[k]) e = k;
			if (lcd_rect(fb, t * TILE, b, e * TILE + TILE - 1, b + BAND - 1) < 0) return -1;
			sent += (e - t + 1) * TILE * BAND;
			t = e + 1;
		}
	}
	return sent;
}

static uint16_t ins_pins(int v, int delay) { return 0xF000 | delay << 8 | v; }  /* set pins, v  side 1 */

int lcd_open(int div, int inverted, int madctl)
{
	if (fd >= 0) {
		errno = EBUSY;
		return fail("lcd_open: already open");
	}
	/* madctl must keep bit 5 (MV, rows and columns exchanged): the windows are laid out for 480 x 320 */
	if (div < 1 || div > 255 || madctl < 0 || madctl > 255 || !(madctl & 0x20)) {
		errno = EINVAL;
		return fail("lcd_open: div must be 1-255, and madctl 0-255 with bit 5 (0x20) set");
	}
	fd = open("/dev/pio0", O_RDWR | O_CLOEXEC);
	if (fd < 0) return fail("/dev/pio0");
	/* one user of the screen at a time: a second program loading the same PIO program would get it shared,
	 * and two state machines would fight over the pins. Only this driver takes the lock. */
	if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
		if (errno == EWOULDBLOCK) {
			errno = EBUSY;
			fail("the screen is in use by another program");
		} else
			fail("locking /dev/pio0");
		goto bad;
	}
	owner = getpid();
	div_ = div;

	/* a state machine, and the program at address 0 (so its jmp needs no relocating) */
	for (int i = 0; i < RP1_PIO_SM_COUNT && sm < 0; i++) {
		struct rp1_pio_sm_claim_args c = { .mask = 1u << i };
		if (ioctl(fd, PIO_IOC_SM_CLAIM, &c) >= 0) sm = i;
	}
	if (sm < 0) {
		fail("no free PIO state machine");
		goto bad;
	}
	struct rp1_pio_add_program_args p = { .num_instrs = 8, .origin = 0, .instrs = {
		0x90A0,                        /* pull block        side 1 */
		ins_pins(0b10, 0),             /* set pins, 0b10    side 1 */
		0xF037,                        /* set x, 23         side 1 */
		0x6001,                        /* out pins, 1       side 0 */
		0x1043,                        /* jmp x--, 3        side 1 */
		ins_pins(0b11, LATCH_DELAY),   /* set pins, 0b11    side 1 [L] */
		ins_pins(0b01, STROBE_DELAY),  /* set pins, 0b01    side 1 [S] */
		ins_pins(0b11, 0),             /* set pins, 0b11    side 1 */
	} };
	int at = ioctl(fd, PIO_IOC_ADD_PROGRAM, &p);
	if (at < 0) {
		fail("loading the PIO program at 0 (is another one there?)");
		goto bad;
	}
	if (at != 0) {
		errno = EBUSY;
		fail("the PIO program didn't land at 0");
		goto bad;
	}

	static const int pins[] = { P_LATCH, P_LATCH + 1, P_DATA, P_CLK };
	for (int i = 0; i < 4; i++) {
		struct rp1_gpio_init_args g = { .gpio = pins[i] };
		struct rp1_gpio_set_function_args f = { .gpio = pins[i], .fn = RP1_GPIO_FUNC_PIO };
		/* init alone leaves the pin on RIO (function a6): it's the function that hands it to the PIO */
		if (io(PIO_IOC_GPIO_INIT, &g, "GPIO init") < 0 || io(PIO_IOC_GPIO_SET_FUNCTION, &f, "GPIO to PIO") < 0)
			goto bad;
	}
	uint32_t mask = 1u << P_LATCH | 1u << (P_LATCH + 1) | 1u << P_DATA | 1u << P_CLK;
	struct rp1_pio_sm_set_pins_args sp = { .sm = sm, .values = mask & ~(1u << P_DATA), .mask = mask };
	struct rp1_pio_sm_set_pindirs_args sd = { .sm = sm, .dirs = mask, .mask = mask };
	if (io(PIO_IOC_SM_SET_PINS, &sp, "pin levels") < 0 || io(PIO_IOC_SM_SET_PINDIRS, &sd, "pin directions") < 0)
		goto bad;

	struct rp1_pio_sm_init_args in = { .sm = sm, .initial_pc = 0, .config = {
		.clkdiv = (uint32_t)div << 16,
		.execctrl = 7u << 12 | 0u << 7,                    /* wrap 7 -> 0, side-set not optional */
		.shiftctrl = 1u << 30,                             /* TX FIFO 8 deep; shift left; pull at 32 */
		.pinctrl = 1u << 29 | 2u << 26 | 1u << 20          /* side-set 1 pin, set 2, out 1 */
		         | P_CLK << 10 | P_LATCH << 5 | P_DATA,
	} };
	if (io(PIO_IOC_SM_INIT, &in, "state machine setup") < 0) goto bad;

	enum { CAP = 16384 };  /* words: 64 KB a DMA buffer */
	struct rp1_pio_sm_config_xfer32_args cx = { .sm = sm, .dir = RP1_PIO_DIR_TO_SM,
	                                            .buf_size = CAP * 4, .buf_count = 4 };
	if (io(PIO_IOC_SM_CONFIG_XFER32, &cx, "DMA setup") < 0) goto bad;
	buf = malloc(CAP * 4);
	if (!buf) {
		fail("memory");
		goto bad;
	}
	cap = CAP;
	n = 0;

	struct rp1_pio_sm_set_enabled_args en = { .mask = 1u << sm, .enable = 1 };
	if (io(PIO_IOC_SM_SET_ENABLED, &en, "starting the state machine") < 0) goto bad;
	running = 1;

	if (panel_init(inverted, madctl) < 0) {
		fail("setting up the panel");
		goto bad;
	}
	return 0;
bad: {
	/* undo what was done: closing the file frees the state machine, the program and the DMA (the pins stay on
	 * the PIO); errno still says why it failed */
	int e = errno;
	lcd_close();
	errno = e;
	return -1;
}
}

void lcd_close(void)
{
	if (fd < 0) return;
	lcd_wait();   /* (in a forked child, nothing: the screen is the parent's) */
	/* Closing the file stops and frees the state machine, its program and the DMA, and drops the lock, once no
	 * process has it open any more: a forked child closing its copy doesn't stop the parent's screen. The four
	 * pins stay on the PIO, at their idle levels. */
	close(fd);
	fd = -1, sm = -1;
	running = 0;
	free(buf), buf = 0;
	cap = 0, n = 0;
	have_shadow = 0;
}
