# AMBEserver2 – HOWTO

Step by step: build, run as a service, open it to the network, connect clients, test and troubleshoot.
Written for a Raspberry Pi, but any Linux works (Debian, Ubuntu, Raspberry Pi OS, Arch / Arch ARM).

---

## 1. Hardware check

Plug in the stick and find it:

```bash
lsusb                       # e.g. 1a86:7523 QinHeng HL-340 (CH340), or 0403:6015 FTDI (ThumbDV)
ls -l /dev/serial/by-id/    # stable name -> ../../ttyUSB0
dmesg | tail                # "ch341-uart converter now attached to ttyUSB0" or "FTDI USB Serial Device ..."
```

Use the **`/dev/serial/by-id/...`** name everywhere. If the adapter is reset or re-plugged it can come back as
`ttyUSB1`, but the by-id name always points at the right device.

Most AMBE3000 USB sticks run at **230400** baud; some newer ThumbDV at **460800**. If you are unsure, try 230400
first (step 3 tells you whether the chip answered).

---

## 2. Build

```bash
# Debian / Ubuntu / Raspberry Pi OS
sudo apt install build-essential git
# Arch / Arch ARM
sudo pacman -S base-devel git

git clone https://github.com/lwkoon/AMBEserver2.git
cd AMBEserver2
make                    # produces ./AMBEserver
./AMBEserver -v         # AMBEserver: version 2026-09-29c ...
```

It is a single C file. Without make:  `gcc -std=gnu99 -O2 -Wall -o AMBEserver AMBEserver.c`

---

## 3. First run (foreground)

Stop anything else that uses the stick first (an old AMBEserver, a cron "keep-alive" script, `ambed`).

```bash
sudo ./AMBEserver -s 230400 -i /dev/serial/by-id/usb-XXXX -p 2460
```

A healthy start looks like this:

```
AMBEserver: Starting, version 2026-09-29c (2015-07-11 + 9W2LWK fixes)
AMBEserver: Opened serial port /dev/serial/by-id/usb-XXXX at 230400 bps, flow control RTS/CTS.
AMBEserver: Initialized AMBE3000F version V120.E100.XXXX.C106.G514.R007.A0030608.C0020208.
AMBEserver: Listening on UDP port 2460; one client at a time (lease); open to any client.
```

In a second terminal run the self-test:

```bash
python3 tools/ambe_selftest.py            # local
python3 tools/ambe_selftest.py 1.2.3.4    # remote
python3 tools/ambe_selftest.py 127.0.0.1 2460 --flood
```

Expected: product ID, set DMR rate status 0, encode ~20 ms per frame, decode ~20 ms, and with `--flood` the stick
still answering afterwards. Stop the foreground server with Ctrl-C.

If it says `error receiving response to reset`: wrong baud rate (try `-s 460800`), wrong device, or another program
still has the port open (`fuser -v /dev/ttyUSB0`). If your adapter has no RTS/CTS wires, add `-f`.

---

## 4. Install as a service

```bash
sudo make install          # /usr/local/bin/AMBEserver + /etc/systemd/system/ambeserver.service
sudo nano /etc/systemd/system/ambeserver.service
```

Set `ExecStart` for your stick, for example:

```
ExecStart=/usr/local/bin/AMBEserver -s 230400 -i /dev/serial/by-id/usb-1a86_USB2.0-Serial-if00-port0 -p 2460
```

Then:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now ambeserver
systemctl status ambeserver
journalctl -u ambeserver -f
```

The service restarts the server automatically whenever it exits: after 3 failed recoveries, or when the stick is
unplugged, it retries every 5 s until the stick is back.

**Remove old keep-alive jobs.** A cron job that restarts AMBEserver "if it is not running" can't see a hang, and it
will start a second copy that fights the service for the stick. Comment it out with `crontab -e`.

On older systemd (e.g. 2018 Arch ARM) `StartLimitIntervalSec` in `[Unit]` is unknown; the provided unit uses
`StartLimitInterval=0` in `[Service]`, which both old and new systemd accept.

---

## 5. Open it to other users

1. **Firewall on the Pi** – allow UDP 2460:
   ```bash
   sudo iptables -I INPUT -p udp --dport 2460 -j ACCEPT        # plus your usual way of saving rules
   # or ufw:  sudo ufw allow 2460/udp
   ```
2. **Home router** – forward **UDP 2460** to the Pi's LAN address (e.g. 192.168.0.246).
3. **Test from outside** (another network, or your router's public address):
   `python3 tools/ambe_selftest.py your.public.hostname`
4. **Dynamic IP?** Use a DDNS name for clients. Note that Peanut expects a fixed address: ask PA7LIM whether a
   hostname is accepted.

**Restrict who may use it** (strongly recommended once you know your users):

```
ExecStart=/usr/local/bin/AMBEserver ... -a 203.0.113.10,198.51.100.0/24
```

Packets from other addresses are dropped and counted (`denied=` in the statistics).

---

## 6. Connect a client

| Client | Setting |
|---|---|
| BlueDV (Windows) | Setup → AMBE server: host, port 2460 |
| BlueDV AMBE (Android) | AMBE server address + port |
| DVSwitch Analog_Bridge | `[DV3000]` `address = host`, `rxPort = 2460`, `useEmulator = false` |
| Peanut room | request the room from PA7LIM with your server's address and port. It must then be dedicated to Peanut, so add `-a <peanut transcoder IP>` |

When a client connects, the log shows `AMBEserver: vocoder now used by <ip>:<port>`.

**Only one client at a time.** The AMBE3000 has a single channel whose rate is set by the client. A second client
gets no answer until the first has been idle for the lease time (default 10 s, `-l`). Do not point a local
bridge at the same server that you offer to other users, or they will lock each other out.

---

## 7. Operating it

```bash
journalctl -u ambeserver --since today            # what happened
sudo kill -USR2 $(pidof AMBEserver)                # print statistics now
sudo kill -USR1 $(pidof AMBEserver)                # USB-reset the stick now (manual recovery)
sudo systemctl restart ambeserver                  # full restart
```

Statistics line (every 10 minutes):

```
AMBEserver: stats: requests=… responses=… busy_dropped=… denied=… invalid=… stale_dropped=… chip_resets=… usb_resets=… orphan=… resync=… expired=… in_flight=… queued=…
```

| Counter | Meaning |
|---|---|
| `busy_dropped` | packets from a second client while the vocoder was leased to someone else |
| `denied` | packets from addresses not in the `-a` allow list |
| `invalid` | malformed packets dropped before the chip |
| `stale_dropped` | audio frames dropped because more than 0.5 s was queued (burst after packet loss) |
| `chip_resets` / `usb_resets` | recoveries run (automatic or SIGUSR1) |
| `resync` | partial or garbled serial packets discarded |
| `orphan` / `expired` | replies without a waiting request / requests that never got a reply |

A recovery in the log looks like:

```
AMBEserver: chip not answering (2 outstanding for >800 ms), resetting it
AMBEserver: chip soft reset failed, resetting the USB adapter
AMBEserver: USB device /dev/bus/usb/001/004 (ttyUSB0) reset
AMBEserver: Initialized AMBE3000F version ...
AMBEserver: serial port reopened, chip initialised, 1 configuration packet(s) replayed
```

---

## 8. Troubleshooting

| Symptom | Check |
|---|---|
| `error receiving response to reset` at start | baud (`-s 230400` / `460800`), device name, another program holding the port (`fuser -v /dev/ttyUSB*`), try `-f` |
| Self-test gets no answer locally | `systemctl status ambeserver`; `ss -lunp \| grep 2460`; another client may hold the lease (wait 10 s) |
| Works locally, not from outside | Pi firewall (UDP 2460), router port forward, the client's own outgoing firewall |
| `busy_dropped` keeps rising | two clients competing: use `-a` to allow only the one that should use it |
| Robotic / noisy audio for one user | client-side packet loss. The server drops stale audio but cannot recreate lost frames; a good client marks lost frames |
| `invalid` rising | a client sends a non-standard packet layout: run with `-x` and look at the dump |
| Stick disappears from `lsusb` | hardware or power problem; USB reset cannot help. Replug, try another port or a powered hub |
| `USB reset: could not find the USB device` | the device is not a USB serial adapter (e.g. a DV3000 hat on the Pi UART), which is fine: recovery then only reopens the port |

---

## 9. Upgrading from the original AMBEserver

1. Stop the old one and remove its keep-alive cron job.
2. Build and install AMBEserver2 (sections 2 and 4). The options are the same, so an existing command line works.
3. Replace `-i /dev/ttyUSB0` with the `/dev/serial/by-id/...` name.
4. Run `tools/ambe_selftest.py`.
