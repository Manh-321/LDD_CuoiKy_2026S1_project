obj-m += sbpipe.o

ifdef BUG_NOLOCK
ccflags-y += -DSBPIPE_BUG_NOLOCK
endif

KDIR ?= /lib/modules/$(shell uname -r)/build

CC     ?= gcc
CFLAGS := -O2 -Wall -Wextra -Werror -pthread

.PHONY: all buggy test clean

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

buggy:
	$(MAKE) -C $(KDIR) M=$(CURDIR) BUG_NOLOCK=1 modules

test: tests/test_sbpipe

tests/test_sbpipe: tests/test_sbpipe.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f tests/test_sbpipe
