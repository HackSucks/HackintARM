# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests for the Raspberry Pi board backends.  `make -C gatehouse/tests/board`
CC     ?= cc
SRC    := ../../src/board
TREST  := ../../../trestle/include
CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
          -DGH_RPI_HOSTTEST -I. -I$(SRC) -I$(TREST)

TESTS := test_detect test_adt test_sd test_nvme test_hid test_xhci test_rp1 test_msc

.PHONY: all test clean
all test: $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$$t; done

test_detect: test_detect.c $(SRC)/rpi_detect.c
	$(CC) $(CFLAGS) -o $@ $^
test_adt: test_adt.c $(SRC)/adt_cpu.c
	$(CC) $(CFLAGS) -o $@ $^
test_sd: test_sd.c ht_core.c sim_sd.c $(SRC)/sdhci_brcm.c
	$(CC) $(CFLAGS) -o $@ $^
# -no-pie: the simulator treats a host pointer + the inbound offset as a DMA
# address and requires it to fall in the 64 GiB inbound window.
TRESTLE_SRC := ../../../trestle/src
XHCI_SRCS := ht_core.c sim_xhci.c $(SRC)/xhci_poll.c

test_nvme: test_nvme.c ht_core.c sim_nvme.c $(SRC)/nvme_poll.c $(SRC)/brcm_pcie.c
	$(CC) $(CFLAGS) -no-pie -fno-pie -o $@ $^

test_hid: test_hid.c ht_core.c $(SRC)/usb_hid.c $(SRC)/xhci_poll.c
	$(CC) $(CFLAGS) -o $@ $^
test_xhci: test_xhci.c $(XHCI_SRCS) $(SRC)/usb_hid.c \
           $(TRESTLE_SRC)/virtio_input.c $(TRESTLE_SRC)/virtio.c $(TRESTLE_SRC)/pci.c
	$(CC) $(CFLAGS) -Wno-type-limits -no-pie -fno-pie -o $@ $^
test_msc: test_msc.c $(XHCI_SRCS) $(SRC)/usb_msc.c
	$(CC) $(CFLAGS) -no-pie -fno-pie -o $@ $^
test_rp1: test_rp1.c sim_rp1.c $(XHCI_SRCS) $(SRC)/brcm_pcie.c
	$(CC) $(CFLAGS) -no-pie -fno-pie -o $@ $^

clean:
	rm -f $(TESTS)
