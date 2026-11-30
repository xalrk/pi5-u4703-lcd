/* u4703: test the UCTRONICS U4703 screen (3.5", 480 x 320) on a Raspberry Pi 5 through lcd.c's PIO driver.
 * MIT licence (see LICENSE).
 *
 *   make   (or: gcc -O2 -Wall -o u4703 u4703.c lcd.c -lm)
 *   ./u4703 [-d DIV] [-I] [-m MADCTL] [bars | COLOR565 | bench | scope [SECONDS]]
 *     -d  the PIO's clock divider from 200 MHz, 1-255 (default 3: 33 MHz bits; 2 and 4 drew right too)
 *     -I  the other panel version (no inversion; ours needs it on)
 *     -m  MADCTL, with bit 5 set (default 0x28, landscape)
 *   bars   colour bars with a magenta corner top left (the default)
 *   bench  ten full frames, timed
 *   scope  a moving waveform for SECONDS (default 10), sending only what changed
 *
 * Needs the user in group gpio (/dev/pio0).
 */
#include "lcd.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint16_t fb[LCD_W * LCD_H];

static uint16_t rgb(int r, int g, int b) { return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void bars(void)
{
	static const int k[6][3] = { {255,0,0}, {0,255,0}, {0,0,255}, {255,255,255}, {255,255,0}, {0,0,0} };
	for (int y = 0; y < LCD_H; y++)
		for (int x = 0; x < LCD_W; x++) {
			const int *c = k[x * 6 / LCD_W];
			fb[y * LCD_W + x] = (x < LCD_W / 8 && y < LCD_H / 8) ? rgb(255, 0, 255) : rgb(c[0], c[1], c[2]);
		}
}

/* a scope trace: two detuned partials, scrolling, a 3-pixel line in green over a dim grid */
static void scope_frame(double t)
{
	uint16_t bg = rgb(0, 0, 0), grid = rgb(0, 60, 0), ink = rgb(80, 255, 120);
	for (int y = 0; y < LCD_H; y++)
		for (int x = 0; x < LCD_W; x++)
			fb[y * LCD_W + x] = (x % 60 == 0 || y % 40 == 0) ? grid : bg;
	int prev = -1;
	for (int x = 0; x < LCD_W; x++) {
		double p = x / (double)LCD_W * 2 * M_PI * 3;
		double v = 0.6 * sin(p + t * 5) + 0.3 * sin(2.01 * p - t * 3);
		int y = LCD_H / 2 - (int)(v * LCD_H * 0.45);
		int a = prev < 0 ? y : prev, b = y;
		if (a > b) { int s = a; a = b; b = s; }
		for (int yy = a - 1; yy <= b + 1; yy++)
			if (yy >= 0 && yy < LCD_H) fb[yy * LCD_W + x] = ink;
		prev = y;
	}
}

static int usage(const char *prog)
{
	fprintf(stderr, "usage: %s [-d DIV] [-I] [-m MADCTL] [bars | COLOR565 | bench | scope [SECONDS]]\n", prog);
	return 2;
}

/* a whole number from lo to hi (decimal, or 0x... hex) into *v; 0, or -1 with a message */
static int number(const char *s, long lo, long hi, long *v, const char *what)
{
	char *end;
	int hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
	errno = 0;
	long x = strtol(hex ? s + 2 : s, &end, hex ? 16 : 10);
	if (errno || end == s || *end || x < lo || x > hi) {
		fprintf(stderr, "u4703: %s: '%s' isn't a number from %ld to %ld\n", what, s, lo, hi);
		return -1;
	}
	*v = x;
	return 0;
}

int main(int argc, char **argv)
{
	long div = 3, madctl = 0x28, colour = -1;
	int inverted = 1, opt;
	double secs = 10;
	while ((opt = getopt(argc, argv, "d:Im:")) != -1) {
		if (opt == 'd') { if (number(optarg, 1, 255, &div, "-d") < 0) return 2; }
		else if (opt == 'I') inverted = 0;
		else if (opt == 'm') {
			if (number(optarg, 0, 255, &madctl, "-m") < 0) return 2;
			if (!(madctl & 0x20)) {
				fprintf(stderr, "u4703: -m: bit 5 (0x20) must be set, or the picture isn't 480 x 320\n");
				return 2;
			}
		}
		else return usage(argv[0]);
	}
	/* the command, checked before the screen is touched */
	const char *what = optind < argc ? argv[optind] : "bars";
	int extra = argc - optind - 1;
	if (!strcmp(what, "scope")) {
		if (extra > 1) return usage(argv[0]);
		if (extra == 1) {
			char *end;
			errno = 0;
			secs = strtod(argv[optind + 1], &end);
			if (errno || end == argv[optind + 1] || *end || !isfinite(secs) || secs <= 0) {
				fprintf(stderr, "u4703: scope: '%s' isn't a number of seconds\n", argv[optind + 1]);
				return 2;
			}
		}
	} else if (extra > 0) {
		return usage(argv[0]);
	} else if (strcmp(what, "bars") && strcmp(what, "bench")) {
		if (number(what, 0, 0xFFFF, &colour, "COLOR565") < 0) return usage(argv[0]);
	}

	double t0 = now();
	if (lcd_open((int)div, inverted, (int)madctl) < 0) return 1;
	printf("set up in %.0f ms (PIO divider %ld: %.1f MHz bits)\n", (now() - t0) * 1e3, div, 100.0 / div);
	int ok = 1;

	if (!strcmp(what, "bench")) {
		bars();
		t0 = now();
		for (int i = 0; i < 10 && ok; i++) {
			fb[0] = i;  /* every frame different, to be fair */
			ok = lcd_frame(fb) >= 0;
		}
		lcd_wait();
		double dt = (now() - t0) / 10;
		if (ok)
			printf("full frame: %.1f ms (%.1f frames a second, %.2f us a pixel)\n", dt * 1e3, 1 / dt,
			       dt * 1e6 / (LCD_W * LCD_H));
	} else if (!strcmp(what, "scope")) {
		scope_frame(0);
		ok = lcd_frame(fb) >= 0;
		lcd_wait();
		long frames = 0, pixels = 0;
		t0 = now();
		while (ok && now() - t0 < secs) {
			scope_frame(now() - t0);
			int k = lcd_update(fb);
			if (k < 0) ok = 0;
			else pixels += k, frames++;
		}
		lcd_wait();
		double dt = now() - t0;
		if (ok)
			printf("scope: %ld frames in %.1f s, %.1f a second, %ld pixels a frame on average\n", frames, dt,
			       frames / dt, frames ? pixels / frames : 0);
	} else {
		if (colour < 0) bars();
		else
			for (int i = 0; i < LCD_W * LCD_H; i++) fb[i] = (uint16_t)colour;
		t0 = now();
		ok = lcd_frame(fb) >= 0;
		lcd_wait();
		if (ok) printf("drew %s: %.0f ms\n", what, (now() - t0) * 1e3);
	}
	lcd_close();
	return ok ? 0 : 1;
}
