CC     ?= gcc
CFLAGS ?= -O2 -Wall

u4703: u4703.c lcd.c lcd.h
	$(CC) $(CFLAGS) -o $@ u4703.c lcd.c -lm

clean:
	rm -f u4703

.PHONY: clean
