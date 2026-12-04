obj-m += cmp_rebar_shim.o

KDIR ?= /lib/modules/$(shell uname -r)/build
HOSTCC ?= gcc
TEST_CFLAGS ?= -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

# The address packer is pure arithmetic, so it is checked here, off hardware.
# The verify scripts are checked the same way, against a box described by files.
test: tests/test_plan
	./tests/test_plan
	bash tests/test_scripts.sh

tests/test_plan: tests/test_plan.c shim_plan.h
	$(HOSTCC) $(TEST_CFLAGS) -I. $< -o $@

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f tests/test_plan

install: all
	bash ./scripts/install.sh

uninstall:
	bash ./scripts/uninstall.sh

check:
	bash -n scripts/*.sh tests/*.sh
	python3 -m py_compile tools/p2p_test.py

help:
	@echo "targets:"
	@echo "  make            build cmp_rebar_shim.ko for the running kernel"
	@echo "  make test       build and run the address-packer unit tests (host gcc)"
	@echo "  make install    install module + modprobe config + initramfs (root)"
	@echo "  make uninstall  remove the above (root)"
	@echo "  make check      shell syntax + python byte-compile"
	@echo "  make clean      remove build artifacts"

.PHONY: all test clean install uninstall check help
