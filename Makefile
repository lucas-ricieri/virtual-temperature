#
# Funcionalidade: compila o módulo do kernel vtemp (vtemp.ko) e os
#                 programas de usuário vtemp_cli e vtemp_stress.
# Autor(es):      Victor Hugo Brito Silva
#                 Lucas Ricieri Siquinelli Pereira
# Data:           14/12/2026
#
# Compilar: make            (módulo e programas)
#           make module     (só o módulo)
#           make user       (só os programas)
#           make clean
#

# O sistema de build do kernel (Kbuild) lê este arquivo duas vezes. A
# primeira parte roda quando o Kbuild volta para este diretório e lista
# os objetos que formam o vtemp.ko.
ifneq ($(KERNELRELEASE),)

obj-m += vtemp.o
vtemp-objs := kernel/vtemp_main.o kernel/vtemp_core.o kernel/vtemp_proc.o
ccflags-y := -I$(src)/include

else

# A segunda parte roda quando o usuário digita make neste diretório.

# Headers do kernel em execução. Use make KDIR=caminho para trocar.
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

CC ?= gcc
CFLAGS := -Wall -Wextra -Werror -O2 -std=c11 -Iinclude
LDFLAGS := -pthread

USER_BINS := user/vtemp_cli user/vtemp_stress

.PHONY: all module user clean

all: module user

# Pede ao sistema de build do kernel para compilar o módulo neste diretório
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
