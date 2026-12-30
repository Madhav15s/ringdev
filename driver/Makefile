# Kbuild part: used when the kernel build system includes this file.
obj-m := ringdev.o
ccflags-y := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
	     -Wno-missing-field-initializers

# Command-line part: "make" builds against the running kernel,
# "make KDIR=/path/to/kernel/build" against another one.
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean
