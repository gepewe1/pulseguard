# PulseGuard — QNX 8.0 Makefile (qcc)
#
# Builds the five PulseGuard processes for the x86_64 QEMU target.
# Verified against QNX SDP 8.0.2 (gcc 12.2.0): the qcc target
# spelling is -Vgcc_ntox86_64.

CC      = qcc
TARGET  = -Vgcc_ntox86_64
CFLAGS  = $(TARGET) -Wall -Wextra -O2 -g
SRC     = src

BINS = pulseguard-sampler pulseguard-monitor pulseguard-resmgr \
       pulseguard-display pulseguard-watchdog

all: $(BINS)

pulseguard-sampler: $(SRC)/sampler.c $(SRC)/pulseguard.h
	$(CC) $(CFLAGS) -o $@ $< -lm

pulseguard-monitor: $(SRC)/monitor.c $(SRC)/pulseguard.h
	$(CC) $(CFLAGS) -o $@ $<

pulseguard-resmgr: $(SRC)/resmgr.c $(SRC)/pulseguard.h
	$(CC) $(CFLAGS) -o $@ $<

pulseguard-display: $(SRC)/display.c $(SRC)/pulseguard.h
	$(CC) $(CFLAGS) -o $@ $<

pulseguard-watchdog: $(SRC)/watchdog.c $(SRC)/pulseguard.h
	$(CC) $(CFLAGS) -o $@ $<

# Stage the binaries + launcher into ./stage for pickup by the
# mkqnximage build file (see README.md).
stage: all
	mkdir -p stage/bin
	cp $(BINS) pulseguard-start stage/bin/
	chmod +x stage/bin/pulseguard-start

clean:
	rm -f $(BINS)
	rm -rf stage

.PHONY: all stage clean
