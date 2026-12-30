# Convenience targets.  The module itself is built by driver/Makefile (Kbuild).
CC      ?= gcc
SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
CFLAGS  := -std=gnu11 -O1 -g -Wall -Wextra -Werror

.PHONY: all module unit vmtest clean

all: module unit

module:
	$(MAKE) -C driver

# Ring-buffer logic in user space under ASan + UBSan.
unit: build/test_ring
	./build/test_ring

build/test_ring: tests/test_ring.c driver/ring.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/test_ring.c

# Full run: build module + tests, boot a kernel in QEMU, run the suite.
vmtest:
	scripts/vmtest.sh

clean:
	rm -rf build
	-$(MAKE) -C driver clean
