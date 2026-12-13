obj-m += sbpipe.o

ccflags-y += $(SBPIPE_CFLAGS)

KDIR ?= /lib/modules/$(shell uname -r)/build

KBUILD_ARGS := M=$(CURDIR)
ifneq ($(ARCH),)
KBUILD_ARGS += ARCH=$(ARCH)
endif
ifneq ($(CROSS_COMPILE),)
KBUILD_ARGS += CROSS_COMPILE=$(CROSS_COMPILE)
endif

.PHONY: all clean fault-nolock

all:
	$(MAKE) -C $(KDIR) $(KBUILD_ARGS) modules

fault-nolock:
	$(MAKE) -C $(KDIR) $(KBUILD_ARGS) SBPIPE_CFLAGS="-DSBPIPE_BUG_NOLOCK" modules

clean:
	$(MAKE) -C $(KDIR) $(KBUILD_ARGS) clean
