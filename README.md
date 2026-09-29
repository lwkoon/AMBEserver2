# AMBEserver2

A robust network server for a **USB AMBE3000 vocoder stick** (ThumbDV, DVstick30, CH340/FTDI AMBE3000 dongles).
It shares the stick over UDP using the standard DV3000 / AMBEServer protocol, so any compatible client can use the
hardware vocoder remotely. Compatible clients include BlueDV (Windows), BlueDV AMBE (Android), DVSwitch Analog_Bridge
and the Peanut room transcoder.

It is a maintained fork of the classic `AMBEserver` (G4KLX `dv3000d` → K7VE → NH6Z, 2014–2016). It keeps the same
command-line options and the same wire protocol, and fixes the problems that made the original hang and produce noise.

Maintained by **9W2LWK** · runs 24/7 as the XLX522 (Malaysia) vocoder server.

---

## Why a fork?

The original works until something goes wrong on the network or on the USB serial line, and then it needs a manual
restart. These were observed in production:

| Problem with the original | What you notice | Fixed in AMBEserver2 |
|---|---|---|
| A reply cut short on the serial line leaves the read loop spinning forever on `read() == 0` | Server "running" but deaf, UDP queue full (found stuck for **42 days**) | Every serial read has a deadline; partial packets are dropped and the port resynchronised |
| One global reply address | With two clients, each can receive the other's audio | Replies are routed to the client that sent the matching request |
| Bursts after packet loss written straight to the chip | **Stick hangs** after heavy UDP loss, needs unplug/restart | Pacing: at most 2 packets in the chip at once, the rest queued |
| Late backlog decoded anyway | Garbled audio / **white noise** after a network hiccup | Audio older than 0.5 s in the queue is dropped as stale |
| Anything with the right start byte and length is forwarded | Garbage packets can derail the chip | Strict validation of packet type, field IDs, sample and bit counts |
| No health monitoring | Manual restarts | Watchdog: soft reset → **USB reset of the adapter** → reopen, re-init and **restore the client's rate** → exit so systemd restarts it |
| Chip interleaves two clients on its single channel | Both clients hear noise | One client at a time (lease), optional `-m` for the old behaviour |
| Open to anyone | Strangers can occupy your vocoder | Optional allow list `-a ip,net/bits` |

The full list is in [CHANGES.md](CHANGES.md), and the source header carries the same notes.

---

## Features

- **Same protocol, same options** as the original (`-d -p -s -i -r -v -x`): a drop-in replacement.
- **Self-healing** without anyone touching it:
  1. chip soft reset (RESET → READY) and replay of the client's configuration (RATEP, RATET, CHANFMT, …);
  2. if that fails, a USB reset of *only* the stick's USB-serial adapter (like unplug/replug), then reopen and re-initialise;
  3. after 3 failed recoveries it exits, and systemd restarts it.
  USB power is never switched: on a Raspberry Pi 3 that would also cut Ethernet.
- **Stable device name**: use `/dev/serial/by-id/...`; after a USB reset the adapter may come back as `ttyUSB1`.
- **Flow control**: RTS/CTS by default, `-f` for adapters without RTS/CTS. Baud 230400, 460800 or 921600.
- **One client at a time**: the vocoder is leased to the active client (default 10 s after its last packet, `-l`).
- **Allow list**: `-a 203.0.113.10,198.51.100.0/24`.
- **Observability**: a log line when the vocoder changes hands, and statistics every 10 minutes (requests, replies,
  busy drops, invalid packets, stale drops, chip and USB resets). `SIGUSR2` prints them now.
- **Manual recovery**: `SIGUSR1` runs the USB reset + reopen path immediately.

---

## Quick start

```bash
sudo apt install build-essential        # Debian / Ubuntu / Raspberry Pi OS  (Arch: pacman -S base-devel)
git clone https://github.com/lwkoon/AMBEserver2.git
cd AMBEserver2
make
ls /dev/serial/by-id/                   # find your stick
sudo ./AMBEserver -s 230400 -i /dev/serial/by-id/usb-XXXX -x      # try it in the foreground (-x = debug dump)
python3 tools/ambe_selftest.py          # in a second terminal
```

To run it permanently as a service, see **[HOWTO.md](HOWTO.md)**.

---

## Usage

```
AMBEserver [-d] [-r] [-s speed] [-p port] [-i tty] [-f] [-a ip[/bits][,...]] [-l lease_s] [-m] [-v] [-x]

  -i tty        serial device of the stick (default /dev/ttyUSB0; prefer /dev/serial/by-id/...)
  -s speed      230400 (default), 460800 or 921600
  -p port       UDP port to listen on (default 2460)
  -f            no hardware flow control (RTS/CTS)
  -a list       only serve these clients (IPv4 addresses or CIDR, comma separated, up to 32)
  -l seconds    a client keeps the vocoder until idle this long (default 10)
  -m            multi-client, no lease (original behaviour; interleaved clients corrupt each other)
  -r            hardware reset via Raspberry Pi GPIO 4 (boards with a RESET line, e.g. DV3000 hat)
  -d            daemonise (not needed under systemd)
  -x            debug: hex-dump every packet
  -v            print version and exit

Signals:  SIGUSR1 = USB reset + reopen now    SIGUSR2 = print statistics now
```

---

## Clients

| Client | Where to set it |
|---|---|
| **BlueDV** (Windows, PA7LIM) | AMBE server: `host`, port `2460` |
| **BlueDV AMBE** (Android, PA7LIM) | AMBE server address and port |
| **DVSwitch Analog_Bridge** | `[DV3000] address = host`, `rxPort = 2460` |
| **Peanut room** | give PA7LIM your server's address and port. The server must then be dedicated to that room: use `-a` with Peanut's address |

Not usable over the network: XLX `ambed` (it needs the stick plugged into the XLX server), and MMDVM hotspots
(the radio does the vocoding).

---

## Files

| File | What it is |
|---|---|
| `AMBEserver.c` | the server (single C file, no dependencies beyond libc and Linux headers) |
| `Makefile` | `make`, `make install`, `make clean` |
| `systemd/ambeserver.service` | service unit with automatic restart |
| `tools/ambe_selftest.py` | end-to-end check: product ID, set rate, encode, decode, optional flood |
| `checkambserver.py` | legacy external watchdog from the previous version. Superseded by the built-in watchdog + systemd; note that it sends a chip RESET, which clears a live client's rate setting |
| `HOWTO.md` | install, service, firewall, testing and troubleshooting |
| `CHANGES.md` | change history |
| `LICENSE` | GNU GPL v2 |

---

## Credits and licence

Original code © 2014 Jonathan Naylor G4KLX and John Hays K7VE, © 2016 Jeremy McDermond NH6Z.
AMBEserver2 changes © 2025–2026 9W2LWK. Licensed under the **GNU General Public License v2 or later**, see [LICENSE](LICENSE).

AMBE is a trademark of Digital Voice Systems, Inc. The AMBE3000 chip does the voice coding; this program only
moves packets between the network and the chip.
