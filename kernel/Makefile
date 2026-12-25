obj-m := rp1fm.o
KDIR ?= /lib/modules/$(shell uname -r)/build

all: rp1fm.dtbo
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

rp1fm.dtbo: rp1fm-overlay.dts
	dtc -@ -I dts -O dtb -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f rp1fm.dtbo

.PHONY: all clean
