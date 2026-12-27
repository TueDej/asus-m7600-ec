PACKAGE_NAME := asus-m7600-ec
PACKAGE_VERSION := 0.1.0
MOD_NAME := asus_m7600_ec

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
PWD := $(shell pwd)

obj-m += $(MOD_NAME).o
ccflags-y := -Wall -Wextra

.PHONY: all clean install-dkms uninstall-dkms

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install-dkms:
	install -d /usr/src/$(PACKAGE_NAME)-$(PACKAGE_VERSION)
	install -m 644 asus_m7600_ec.c Makefile dkms.conf /usr/src/$(PACKAGE_NAME)-$(PACKAGE_VERSION)/
	dkms add -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION) || true
	dkms build -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION) -k $(KVER) --force
	dkms install -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION) -k $(KVER) --force

uninstall-dkms:
	dkms remove -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION) --all || true
	rm -rf /usr/src/$(PACKAGE_NAME)-$(PACKAGE_VERSION)
