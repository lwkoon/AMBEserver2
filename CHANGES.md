# Changes

## 2026-09-29c – USB adapter lock-ups
- If the chip's soft reset fails, the USB adapter itself is reset (`USBDEVFS_RESET` on the USB device that owns the
  serial port, found through `/sys`). The port is reopened (waiting up to 15 s for it to reappear), the chip
  re-initialised and the client's configuration replayed. Only after 3 failed recoveries in a row does it exit.
- No USB power switching: on a Raspberry Pi 3 that would also cut the Ethernet port.
- Stable device names (`/dev/serial/by-id/...`) are recommended; after a USB reset the adapter can reappear as `ttyUSB1`.
- `SIGUSR1` runs the USB reset + reopen path now; `SIGUSR2` prints statistics now.
- Fixed: path handling around `dirname()` / `basename()` (in-place modification) while locating the USB device.

## 2026-09-29b – stick hangs and white noise after heavy UDP loss
- Pacing: at most 2 packets inside the AMBE3000 at once, the rest queued in the server. Bursts written straight to
  the chip overran its small UART buffer, which could desync its packet parser ("stick hangs, needs a restart").
- Stale audio: with more than 25 frames (0.5 s) queued, the oldest audio frames are dropped instead of being decoded
  late. Control packets are never dropped.
- Strict validation: packet type 0/1/2 only; channel packets must start with CHAND and carry 1..72 bits; speech packets
  must start with SPCHD and carry 1..160 samples.
- Chip watchdog: no answer for 800 ms → RESET/READY, then replay of the client's configuration packets
  (RATEP, RATET, CHANFMT, SPCHFMT, ECMODE, DCMODE, COMPAND, PARITYMODE) so decoding keeps the right rate.
- Statistics count stale drops, invalid packets and chip resets.

## 2026-09-29 – robustness and multi-client routing
- Serial reads have a deadline. The old loops treated `read() == 0` (VTIME timeout) as progress and spun forever
  when the chip stopped mid-packet, so the UDP socket was never read again (found stuck for 42 days).
- Start-byte search checked an uninitialised variable (`bytes` instead of `bytesRead`).
- Replies are routed to the client that sent the matching request (FIFO), instead of one global address.
- One client at a time: lease of 10 s after the client's last packet (`-l`); `-m` for the old behaviour.
- Allow list `-a ip[/bits],...`.
- All pending UDP datagrams drained per wake-up; 1 MB socket buffers; stale pending entries expire after 1.5 s.
- Input and output baud both set; `CLOCAL | CREAD`; blocking open instead of `O_SYNC`; complete serial writes.
- `-f` disables RTS/CTS; 921600 baud accepted.
- Log line when the vocoder changes hands; statistics every 10 minutes.
- Fatal serial errors exit(1) so systemd restarts the service.

## 2025-03 – payload length check
- Corrupted UDP packets with an invalid payload length are dropped instead of being forwarded to the AMBE3000.

## 2015-07-11 – original
- AMBEserver by K7VE and NH6Z, adapted from G4KLX dv3000d.
