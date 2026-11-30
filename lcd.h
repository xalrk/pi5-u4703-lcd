/* lcd: the UCTRONICS U4703 screen (3.5", 480 x 320, an ILI9488 behind three 74HC595s), driven by one of
 * the Pi 5's PIO state machines (RP1) through /dev/pio0, the bits sent by DMA: no system call per pixel.
 * See lcd.c for the wiring and the protocol. Needs the user in group gpio (no root). */
#ifndef LCD_H_INCLUDED
#define LCD_H_INCLUDED
#include <stdint.h>

#define LCD_W 480
#define LCD_H 320

#ifdef __cplusplus
extern "C" {
#endif

/* Every function that can fail returns -1, sets errno and prints why on stderr. The driver keeps its state in
 * globals: one screen, used from one thread. */

/* Opens the PIO, takes GPIO 7, 8, 10 and 11 and sets up the panel. div: the PIO's clock divider from RP1's
 * 200 MHz, 1-65535; a bit takes two of its cycles (div 3: 33 MHz bits, a full frame in 0.13 s; 2 and 4 work too).
 * inverted: this panel's version needs display inversion on (1). madctl, 0-255: 0x28 is landscape, the right way
 * up. 0 on success; -1 with errno EBUSY if it is already open, or if another program has the screen. A failure
 * partway through undoes what was done. */
int lcd_open(int div, int inverted, int madctl);
/* Stops and frees everything lcd_open took (safe to call when not open). lcd_open can be called again after it. */
void lcd_close(void);

/* Sends the rectangle x0..x1, y0..y1 (inclusive) of fb, a whole 480 x 320 frame of RGB565 pixels. The rectangle
 * must lie on the screen (0 <= x0 <= x1 < LCD_W, 0 <= y0 <= y1 < LCD_H), or nothing is sent (EINVAL). 0 on
 * success. */
int lcd_rect(const uint16_t *fb, int x0, int y0, int x1, int y1);

/* Sends what changed in fb since the last lcd_update / lcd_frame (the whole frame the first time, and after a
 * failed send): tiles of 16 x 8 pixels, a run of changed tiles in a band of 8 rows as one rectangle. Returns the
 * number of pixels sent, or -1 on error. */
int lcd_update(const uint16_t *fb);

/* Sends the whole frame (and remembers it for lcd_update). Returns the number of pixels, or -1 on error. */
int lcd_frame(const uint16_t *fb);

/* Waits until everything sent so far is out of the PIO. */
void lcd_wait(void);

#ifdef __cplusplus
}
#endif

#endif
