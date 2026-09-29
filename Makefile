# AMBEserver2 - network server for a USB AMBE3000 vocoder stick
#   make              build ./AMBEserver
#   sudo make install install to $(PREFIX)/bin and the systemd unit to /etc/systemd/system
#   make clean

CFLAGS  ?= -O2 -Wall
PREFIX  ?= /usr/local

AMBEserver: AMBEserver.c
	$(CC) -std=gnu99 $(CFLAGS) -o $@ $<

install: AMBEserver
	install -D -m 755 AMBEserver $(DESTDIR)$(PREFIX)/bin/AMBEserver
	install -D -m 644 systemd/ambeserver.service $(DESTDIR)/etc/systemd/system/ambeserver.service
	@echo "Now edit /etc/systemd/system/ambeserver.service (serial device, baud, allow list), then:"
	@echo "  sudo systemctl daemon-reload && sudo systemctl enable --now ambeserver"

clean:
	rm -f AMBEserver

.PHONY: install clean
