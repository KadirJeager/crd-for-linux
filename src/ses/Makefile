CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -std=c11 -pthread
PKG_CFLAGS := $(shell pkg-config --cflags libpipewire-0.3)
PKG_LIBS := $(shell pkg-config --libs libpipewire-0.3)

.PHONY: all test clean

all: crd-ses-kopru

fifo_yazici.o: fifo_yazici.c fifo_yazici.h
	$(CC) $(CFLAGS) -c -o $@ fifo_yazici.c

crd-ses-kopru.o: crd-ses-kopru.c fifo_yazici.h
	$(CC) $(CFLAGS) $(PKG_CFLAGS) -c -o $@ crd-ses-kopru.c

crd-ses-kopru: crd-ses-kopru.o fifo_yazici.o
	$(CC) $(CFLAGS) -o $@ crd-ses-kopru.o fifo_yazici.o $(PKG_LIBS) -pthread

test_ses_fifo.o: test_ses_fifo.c fifo_yazici.h
	$(CC) $(CFLAGS) -c -o $@ test_ses_fifo.c

test_ses_fifo: test_ses_fifo.o fifo_yazici.o
	$(CC) $(CFLAGS) -o $@ test_ses_fifo.o fifo_yazici.o -pthread

test: test_ses_fifo
	./test_ses_fifo

clean:
	rm -f fifo_yazici.o crd-ses-kopru.o test_ses_fifo.o crd-ses-kopru test_ses_fifo
