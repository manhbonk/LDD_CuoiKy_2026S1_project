obj-m += sbpipe.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

CC      ?= gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -pthread

.PHONY: all buggy test clean

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

buggy:
	$(MAKE) -C $(KDIR) M=$(PWD) EXTRA_CFLAGS="-DSBPIPE_BUG_NOLOCK" modules

test: tests/test_sbpipe

tests/test_sbpipe: tests/test_sbpipe.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f tests/test_sbpipe
