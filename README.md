# UCTRONICS U4703 screen on the Raspberry Pi 5

A small user-space driver for the UCTRONICS U4703 3.5" screen (sold as UC-410: 480 x 320, with a resistive touch
layer) on a **Raspberry Pi 5**. It sends the picture through one of the Pi 5's PIO state machines (on its RP1 chip),
fed by DMA: no kernel module, no device-tree overlay, no root, no library. About 400 lines of C.

This project is not affiliated with, endorsed by or supported by UCTRONICS. "UCTRONICS" only names the board it drives.

## Why it's needed

On a Pi 5 with a stock set-up, the screen's backlight comes on and the picture stays black, whatever goes into
`config.txt`. The board plugs onto the 40-pin header like an SPI screen, but it isn't a plain SPI panel: the Pi's SPI
lines feed three 74HC595 shift registers, which drive an **ILI9488** controller on a 16-bit parallel bus. Every
write is a 24-bit word clocked through the registers and then strobed into the panel (see below).

The usual fixes for 3.5" SPI screens assume the controller sits directly on the SPI bus, so none of them reach this
one. The `piscreen` and `mipi-dbi-spi` overlays leave it lit but black. For the same reason, kernel updates and
switching the desktop from Wayland to X11 don't help: no driver in Raspberry Pi OS speaks this board's protocol.
Commenting out `dtoverlay=vc4-kms-v3d` only turns off the Pi 5's HDMI output, as there is no older framebuffer driver
behind it to fall back on. The vendor's install scripts replace the kernel with a 4.x one for earlier Pis, and don't
support the Pi 5.

What the board needs is something that speaks its shift-register protocol, and on the Pi 5 the natural place for that
is the PIO. That's what this driver does.

## How it works

Every write to the panel is 24 bits, shifted in MSB first: a control byte (`0x11` for a command, `0x15` for data; its
bit 2 is the ILI9488's D/C line), then the 16-bit value. Then GPIO 7 rises to latch the shift registers onto the
panel's bus, and GPIO 8 pulses low to strobe the panel.

An 8-instruction PIO program does all of that, word after word, at 2 PIO cycles a bit (the clock is a side-set pin).
The program reaches the PIO through `/dev/pio0`, the Raspberry Pi kernel's `rp1-pio` driver, with the ioctls in
`<misc/rp1_pio_if.h>`. The data goes by DMA in 64 KB buffers. The comment at the top of `lcd.c` has the program.

| GPIO | header pin | use |
|---|---|---|
| 7  | 26 | latch (the 595s' storage clock) |
| 8  | 24 | panel write strobe (also the touch chip's chip select) |
| 10 | 19 | data (into the first 595) |
| 11 | 23 | shift clock |

Touch (the board's XPT2046) isn't read.

## Requirements

- A Raspberry Pi 5 (RP1). Earlier Pis have no PIO.
- Raspberry Pi OS with the `rp1-pio` driver, so that `/dev/pio0` exists. Tested on Raspberry Pi OS based on Debian
  13 (trixie), kernel 6.18 (`6.18.60+rpt-rpi-2712`).
- The header `<misc/rp1_pio_if.h>`, from the `linux-libc-dev` package (installed with the usual build tools).
- Your user in group `gpio` (`/dev/pio0` is `root:gpio`, mode 660). The default user already is.
- No screen overlay in `/boot/firmware/config.txt`. SPI doesn't need to be on: the PIO takes the four pins over even
  if `dtparam=spi=on`, and once it has had them, SPI0 can't drive them again until a reboot.
- The PIO's instruction memory free at address 0: `lcd_open` fails if another program using `/dev/pio0` holds it.
  Only one program can drive the screen at a time: while one has it open, `lcd_open` in another fails with `EBUSY`.

Plug the board straight onto the header, or connect it with a 40-pin ribbon, pin 1 to pin 1. If the picture glitches
over a long ribbon, try a slower bit clock (`-d 4`).

## Try it

```sh
make
./u4703              # colour bars, a magenta corner at the top left
./u4703 0xF800       # the whole screen one RGB565 colour (red)
./u4703 bench        # ten full frames, timed
./u4703 scope 10     # a moving waveform for 10 s, sending only what changed
```

Options: `-d DIV` sets the PIO clock divider from RP1's 200 MHz, 1 to 255, with a bit taking 2 cycles (default 3:
33 MHz bits; 2 and 4 also work). `-I` turns display inversion off, for a panel whose colours come out inverted with
the default. `-m MADCTL` sets the ILI9488's memory access control (default `0x28`: landscape, the right way up). The
value must keep bit 5 (`0x20`, rows and columns exchanged) set, so the picture stays 480 x 320; per the ILI9488's
datasheet, bits 7 and 6 then mirror it vertically and horizontally (`0xE8` turns it upside down), and bit 3 chooses
the colour order.

## Use it in a program

```c
#include "lcd.h"

static uint16_t fb[LCD_W * LCD_H];    /* the frame: 480 x 320 RGB565, row by row */

int main(void)
{
	if (lcd_open(3, 1, 0x28) < 0)     /* divider 3, inversion on, landscape */
		return 1;
	/* ... draw into fb ... */
	lcd_frame(fb);                    /* send all of it */
	/* ... change fb ... */
	lcd_update(fb);                   /* send only what changed */
	lcd_close();
	return 0;
}
```

Build it with `lcd.c` (`gcc -O2 -o app app.c lcd.c`). `lcd.h` works from C++ too.

- `lcd_open(div, inverted, madctl)` claims a state machine, loads the program, hands the pins to the PIO, sets up DMA
  and initialises the panel. `div` is 1-255; `madctl` is 0-255 with bit 5 set. Returns 0. It fails with `EBUSY` if
  the screen is already open, in this program or another, and with `EINVAL` for a bad argument. A failure partway
  through frees what was taken.
- `lcd_frame(fb)` sends the whole frame and keeps a copy of it. Returns the number of pixels sent.
- `lcd_update(fb)` compares `fb` with that copy in tiles of 16 x 8 pixels and sends only the tiles that changed (in
  each band of 8 rows, a run of changed tiles goes as one rectangle). It returns the number of pixels sent. The
  first call, and the first after a failed send, sends everything.
- `lcd_rect(fb, x0, y0, x1, y1)` sends one rectangle of `fb` (corners inclusive). The rectangle must lie on the
  screen (`0 <= x0 <= x1 < LCD_W`, `0 <= y0 <= y1 < LCD_H`); otherwise nothing is sent and it fails with `EINVAL`.
  Returns 0.
- `lcd_wait()` waits until everything sent has left the PIO, and returns 0 (-1 with `ETIMEDOUT` if the PIO stopped
  taking data). The send functions return once their data is handed to the DMA.
- `lcd_close()` waits for what was sent, then frees the state machine, its program, the DMA and the lock. It is safe
  to call when the screen isn't open, and `lcd_open` can be called again after it.

GPIO 7, 8, 10 and 11 stay assigned to the PIO after `lcd_close` (or a failed `lcd_open`), as outputs at their idle
levels; the kernel doesn't hand them back. Another use of those pins (SPI0, say) works again after a reboot.

A function that fails returns -1, sets `errno` and prints the reason on stderr. Calling the send functions while the
screen isn't open fails with `EBADF`. Signals are handled: the panel's set-up delays are slept in full, and a
transfer interrupted by a signal resumes where it stopped (the `rp1-pio` driver's transfers are restartable, as in the
Raspberry Pi kernel 6.18 this was tested on). The driver keeps its state in globals: one screen, used from one thread
of the process that opened it. A forked child can't use the screen (`EBADF`), and its `lcd_close` leaves the
parent's screen running; still, a child should end with `_exit` or `exec` rather than run the parent's clean-up.

## Speed

Measured on a Pi 5 (29 Nov 2026):

| bit clock | divider | full frame |
|---|---|---|
| 25 MHz | 4 | 172 ms |
| 33 MHz | 3 (default) | 129 ms |
| 50 MHz | 2 | 86 ms |

All three drew correctly, but 50 MHz is beyond what a 74HC595 is rated for at 3.3 V, so the default is 33 MHz. With
`lcd_update`, a moving waveform on a still background draws at about 39 frames a second.

**Why a full redraw sweeps down the screen.** The panel shows whatever is in its picture memory 60 times a second, and
it has no second buffer to draw into and swap. Every pixel reaches it through the shift registers, 24 bits at a
time, so a whole new frame takes about eight of the panel's refreshes, and you see it fill in from the top. The
ILI9488 itself could take a frame in about 10 ms over its 16-bit bus; the serial link is the limit. Syncing to the
refresh doesn't help either: the board doesn't bring out the panel's tearing signal, and a frame spans eight
refreshes anyway.

What helps is sending less. Keep large areas still (a dark background, frames and headers drawn the same every
time) and let `lcd_update` send only what moves. The time is about proportional to the pixels sent: a change
covering a quarter of the screen takes about a quarter of a full frame.

## License

MIT: see [LICENSE](LICENSE).
