obj-m += voip_dev.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

.PHONY: all clean load unload reload node

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

load: all
	sudo insmod voip_dev.ko || true
	sudo chmod 666 /dev/voip_ring

unload:
	sudo rmmod voip_dev || true

reload: unload load
