/* u4703: test the UCTRONICS U4703 screen (3.5", 480 x 320) on a Raspberry Pi 5 through lcd.c's PIO driver.
 * MIT licence (see LICENSE).
 *
 *   make   (or: gcc -O2 -Wall -o u4703 u4703.c lcd.c -lm)
 *   ./u4703 [-d DIV] [-I] [-m MADCTL] [bars | COLOR565 | bench | scope [SECONDS]]
 *     -d  the PIO's clock divider from 200 MHz (default 3: 33 MHz bits; 2 and 4 drew right too)
 *     -I  the other panel version (no inversion; ours needs it on)   -m  MADCTL (default 0x28, landscape)
 *   bars   colour bars with a magenta corner top left (the default)
 *   bench  ten full frames, timed
 *   scope  a moving waveform for SECONDS (default 10), sending only what changed
 *
 * Needs the user in group gpio (/dev/pio0).
 */
#include "lcd.h"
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

int main(int argc, char **argv)
{
	int div = 3, inverted = 1, madctl = 0x28, opt;
	while ((opt = getopt(argc, argv, "d:Im:")) != -1) {
		if (opt == 'd') div = atoi(optarg);
		else if (opt == 'I') inverted = 0;
		else if (opt == 'm') madctl = strtol(optarg, 0, 0);
		else { fprintf(stderr, "usage: %s [-d DIV] [-I] [-m MADCTL] [bars | COLOR565 | bench | scope [S]]\n", argv[0]); return 2; }
	}
	const char *what = optind < argc ? argv[optind] : "bars";
	if (div < 1 || div > 65535) { fprintf(stderr, "u4703: -d 1 to 65535\n"); return 2; }

	double t0 = now();
	if (lcd_open(div, inverted, madctl) < 0) return 1;
	printf("set up in %.0f ms (PIO divider %d: %.1f MHz bits)\n", (now() - t0) * 1e3, div, 100.0 / div);

	if (!strcmp(what, "bench")) {
		bars();
		t0 = now();
		for (int i = 0; i < 10; i++) {
			fb[0] = i;  /* every frame different, to be fair */
			lcd_frame(fb);
		}
		lcd_wait();
		double dt = (now() - t0) / 10;
		printf("full frame: %.1f ms (%.1f frames a second, %.2f us a pixel)\n", dt * 1e3, 1 / dt,
		       dt * 1e6 / (LCD_W * LCD_H));
	} else if (!strcmp(what, "scope")) {
		double secs = optind + 1 < argc ? atof(argv[optind + 1]) : 10;
		scope_frame(0);
		lcd_frame(fb);
		lcd_wait();
		long frames = 0, pixels = 0;
		t0 = now();
		while (now() - t0 < secs) {
			scope_frame(now() - t0);
			int k = lcd_update(fb);
			if (k < 0) return 1;
			pixels += k, frames++;
		}
		lcd_wait();
		double dt = now() - t0;
		printf("scope: %ld frames in %.1f s, %.1f a second, %ld pixels a frame on average\n", frames, dt,
		       frames / dt, frames ? pixels / frames : 0);
	} else {
		if (!strcmp(what, "bars")) bars();
		else {
			uint16_t c = strtoul(what, 0, 0);
			for (int i = 0; i < LCD_W * LCD_H; i++) fb[i] = c;
		}
		t0 = now();
		lcd_frame(fb);
		lcd_wait();
		printf("drew %s: %.0f ms\n", what, (now() - t0) * 1e3);
	}
	lcd_close();
	return 0;
}
