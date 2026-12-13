ifneq ($(KERNELRELEASE),)

obj-m += vtemp.o
vtemp-objs := kernel/vtemp_main.o kernel/vtemp_core.o kernel/vtemp_proc.o
ccflags-y := -I$(src)/include

else

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

CC ?= gcc
CFLAGS := -Wall -Wextra -Werror -O2 -std=c11 -Iinclude
LDFLAGS := -pthread

USER_BINS := user/vtemp_cli user/vtemp_stress

.PHONY: all module user clean

all: module user

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

user: $(USER_BINS)

user/vtemp_cli: user/vtemp_cli.c include/vtemp_uapi.h
	$(CC) $(CFLAGS) -o $@ $<

user/vtemp_stress: user/vtemp_stress.c include/vtemp_uapi.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f $(USER_BINS)

endif
