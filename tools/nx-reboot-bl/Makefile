CC ?= aarch64-linux-gnu-gcc
CFLAGS ?= -O2 -Wall -Wextra -static

all: nx-reboot-bl

nx-reboot-bl: rb_bl.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f nx-reboot-bl
