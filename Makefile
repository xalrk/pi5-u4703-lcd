CC     ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -D_FORTIFY_SOURCE=2 -fstack-protector-strong

u4703: u4703.c lcd.c lcd.h
	$(CC) $(CFLAGS) -o $@ u4703.c lcd.c -lm

clean:
	rm -f u4703

.PHONY: clean
