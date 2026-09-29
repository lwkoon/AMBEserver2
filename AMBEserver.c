/*
 *   Copyright (C) 2014 by Jonathan Naylor G4KLX and John Hays K7VE
 *   Copyright 2016 by Jeremy McDermond (NH6Z)
 *   2026-09-29: robustness + multi-client routing fixes for 9W2LWK (see CHANGES below)
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 *   Adapted by K7VE from G4KLX dv3000d
 *
 * CHANGES 2026-09-29
 *  - Serial reads have a deadline. The old header/payload loops treated read()==0 (VTIME timeout) as progress and
 *    spun forever when the DV3000 stopped mid-packet: the server stopped reading UDP and its socket queue filled up
 *    (found stuck that way after 42 days). A partial packet is now dropped, the port flushed and service continues.
 *  - Start-byte search checked an uninitialised variable (bytes instead of bytesRead).
 *  - Responses go back to the client that sent the matching request (FIFO of pending requests). The old code kept a
 *    single global reply address, so with two clients each could receive the other's audio.
 *  - The AMBE3000 has ONE channel whose rate is set by the client, so interleaving two clients corrupts both.
 *    A client holds the vocoder while active (lease, default 10 s after its last packet); packets from other clients
 *    are dropped (and counted) until it goes idle. -m disables this (old behaviour).
 *  - Optional allow list (-a ip[/bits],ip[/bits],...) so only known users/reflectors can use the vocoder.
 *  - All pending UDP datagrams are drained per wake-up; larger socket buffers; stale pending entries expire.
 *  - Periodic statistics line (every 10 minutes) and a log line when the vocoder lease changes hands.
 *  - Fatal serial errors (e.g. USB stick unplugged) exit(1) so systemd restarts the service.
 *  - -f turns hardware flow control (RTS/CTS) off for adapters that do not wire it; 921600 baud accepted.
 *
 * CHANGES 2026-09-29b (stick hangs / white noise after heavy UDP packet loss)
 *  - Pacing: at most MAX_IN_FLIGHT packets are in the AMBE3000 at once; the rest wait in a server queue. After a network
 *    hiccup clients burst their backlog, and writing it all straight to the chip overran its small UART buffer, which
 *    could desync the chip's own packet parser (it then waits for bytes that never come = "hung, needs a restart").
 *  - Stale audio: if more than TXQ_AUDIO_MAX frames (0.5 s) are queued, the oldest audio frames are dropped instead of
 *    being decoded late (late frames are heard as garble). Control packets are never dropped.
 *  - Strict validation: only well-formed packets reach the chip (type 0/1/2; channel packets must start with CHAND
 *    and carry 1..72 bits; speech packets must start with SPCHD and carry 1..160 samples).
 *  - Chip watchdog: if the chip does not answer for CHIP_TIMEOUT_MS it is reset (RESET -> READY) and the current
 *    client's configuration packets (RATEP/RATET/CHANFMT/SPCHFMT/ECMODE/DCMODE/COMPAND/PARITYMODE) are replayed, so
 *    decoding keeps the right rate instead of producing loud noise. MAX_RESET_FAILS failures in a row -> exit(1)
 *    (systemd restarts the service and reopens the serial port).
 *  - Statistics also count stale drops, invalid packets and chip resets.
 *
 * CHANGES 2026-09-29c (USB adapter lock-ups)
 *  - If the chip's soft reset fails, the USB adapter itself is reset (USBDEVFS_RESET on the USB device that owns the
 *    serial port, found through /sys), the port is reopened (waiting up to 15 s for it to re-appear), the chip is
 *    re-initialised and the client's configuration replayed. Only if that fails MAX_RESET_FAILS times does it exit.
 *    No USB power switching: on a Raspberry Pi 3 that would also cut the Ethernet port.
 *  - Use a stable name such as /dev/serial/by-id/... with -i; it survives the adapter re-appearing as ttyUSB1.
 *  - SIGUSR1: run the USB reset + reopen path now (for testing / manual recovery). SIGUSR2: print statistics now.
 */

#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <termios.h>
#include <string.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <limits.h>
#include <libgen.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/param.h>
#include <sys/time.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#define DV3K_TYPE_CONTROL 0x00
#define DV3K_TYPE_AMBE 0x01
#define DV3K_TYPE_AUDIO 0x02

static const unsigned char DV3K_START_BYTE   = 0x61;

static const unsigned char DV3K_CONTROL_RATEP  = 0x0A;
static const unsigned char DV3K_CONTROL_PRODID = 0x30;
static const unsigned char DV3K_CONTROL_VERSTRING = 0x31;
static const unsigned char DV3K_CONTROL_RESET = 0x33;
static const unsigned char DV3K_CONTROL_READY = 0x39;
static const unsigned char DV3K_CONTROL_CHANFMT = 0x15;

#define dv3k_packet_size(a) (1 + sizeof((a).header) + ntohs((a).header.payload_length))

#pragma pack(push, 1)
struct dv3k_packet {
    unsigned char start_byte;
    struct {
        unsigned short payload_length;
        unsigned char packet_type;
    } header;
    union {
        struct {
            unsigned char field_id;
            union {
                char prodid[16];
                char ratep[12];
                char version[48];
                short chanfmt;
            } data;
        } ctrl;
        struct {
            unsigned char field_id;
            unsigned char num_samples;
            short samples[160];
            unsigned char cmode_field_id;
            short cmode_value;
        } audio;
        struct {
            struct {
                unsigned char field_id;
                unsigned char num_bits;
                unsigned char data[9];
            } data;
            struct {
                unsigned char field_id;
                unsigned short value;
            } cmode;
            struct {
                unsigned char field_id;
                unsigned char tone;
                unsigned char amplitude;
            } tone;
        } ambe;
    } payload;
};
#pragma pack(pop)

#define	DV3000_VERSION		"2026-09-29c (2015-07-11 + 9W2LWK fixes)"

#define	DEFAULT_PORT		2460
#define DEFAULT_TTY		"/dev/ttyUSB0"
#define DEFAULT_BAUD		230400

#define SERIAL_PACKET_TIMEOUT_MS	200	/* a started packet must complete within this time */
#define PENDING_MAX		256		/* requests in flight (the chip needs ~20 ms per frame) */
#define PENDING_EXPIRE_MS	1500		/* a request with no response after this is forgotten */
#define DEFAULT_LEASE_S		10
#define STATS_INTERVAL_S	600
#define ALLOW_MAX		32
#define MAX_IN_FLIGHT		2		/* packets inside the chip at once (it works one 20 ms frame at a time) */
#define TXQ_MAX			64		/* packets waiting for the chip */
#define TXQ_AUDIO_MAX		25		/* 25 frames = 0.5 s of audio; older frames are dropped as stale */
#define CHIP_TIMEOUT_MS		800		/* no answer this long with work outstanding -> chip reset */
#define MAX_RESET_FAILS		3
#define CFG_MAX			8

static int debug = 0;

// THIS IS A BCM PIN NUMBER, NOT A WIRINGPI PIN NUMBER!
static const unsigned char RESET_PIN = 4;

/* ---- client bookkeeping ---- */
struct pending { struct sockaddr_in addr; long long t_ms; };
static struct pending pend[PENDING_MAX];
static unsigned int pend_head = 0, pend_count = 0;

static struct sockaddr_in owner;		/* client currently holding the vocoder */
static int owner_valid = 0;
static long long owner_last_ms = 0;
static int lease_s = DEFAULT_LEASE_S;		/* 0 = no lease (multi-client, old behaviour) */

static struct { unsigned int net, mask; } allow[ALLOW_MAX];
static int allow_n = 0;

static unsigned long st_req = 0, st_resp = 0, st_busy = 0, st_denied = 0, st_orphan = 0, st_resync = 0, st_expired = 0;
static unsigned long st_stale = 0, st_bad = 0, st_resets = 0;

/* packets waiting to be written to the chip */
struct txitem { struct dv3k_packet pkt; struct sockaddr_in from; };
static struct txitem txq[TXQ_MAX];
static unsigned int txq_head = 0, txq_count = 0;

/* the current client's configuration packets, replayed after a chip reset (keyed by their first field id) */
static struct dv3k_packet cfg[CFG_MAX];
static int cfg_n = 0;

static int serialFdG = -1;
static char g_tty[MAXPATHLEN];
static long g_baud;
static int g_rtscts;
static volatile sig_atomic_t sig_usb_reset = 0, sig_stats = 0;
static unsigned long st_usb_resets = 0;

static void onSignal(int sig)
{
	if (sig == SIGUSR1)
		sig_usb_reset = 1;
	else if (sig == SIGUSR2)
		sig_stats = 1;
}

static long long now_ms(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

static const char *addrstr(const struct sockaddr_in *a)
{
	static char buf[4][64];			/* rotating buffers: two addresses may appear in one log line */
	static int n = 0;
	char *b = buf[n++ & 3];
	snprintf(b, sizeof(buf[0]), "%s:%u", inet_ntoa(a->sin_addr), ntohs(a->sin_port));
	return b;
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

void dump(char *text, struct dv3k_packet *packet, unsigned int length)
{
	unsigned int offset = 0U;
	unsigned int i;
	unsigned char *data = (unsigned char *) packet;

	fprintf(stdout, "Received %s packet with type %d and length %d:\n", text,
		packet->header.packet_type, ntohs(packet->header.payload_length));

	while (length > 0U) {
		unsigned int bytes = (length > 16U) ? 16U : length;

		fprintf(stdout, "%04X:  ", offset);

		for (i = 0U; i < bytes; i++)
			fprintf(stdout, "%02X ", data[offset + i]);

		for (i = bytes; i < 16U; i++)
			fputs("   ", stdout);

		fputs("   *", stdout);

		for (i = 0U; i < bytes; i++) {
			unsigned char c = data[offset + i];

			if (isprint(c))
				fputc(c, stdout);
			else
				fputc('.', stdout);
		}

		fputs("*\n", stdout);

		offset += 16U;

		if (length >= 16U)
			length -= 16U;
		else
			length = 0U;
	}

}

int hardwareReset(void)
{
	char gpioNumber[3];
	char gpioPath[1024];
	int fd;

	snprintf(gpioNumber, sizeof(gpioNumber), "%d", RESET_PIN);

	if((fd = open("/sys/class/gpio/export", O_WRONLY)) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't open GPIO export: %s\n", strerror(errno));
		return 0;
	}

	if(write(fd, gpioNumber, strlen(gpioNumber)) == -1  && errno != EBUSY) {
		fprintf(stderr, "AMBEserver: Couldn't export GPIO pin %d: %s\n", RESET_PIN, strerror(errno));
		close(fd);
		return 0;
	}
	close(fd);

	snprintf(gpioPath, sizeof(gpioPath), "/sys/class/gpio/gpio%d/direction", RESET_PIN);
	if((fd = open(gpioPath, O_WRONLY)) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't open GPIO direction: %s\n", strerror(errno));
		return 0;
	}
	if(write(fd, "out", 3) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't set GPIO direction: %s\n", strerror(errno));
		close(fd);
		return 0;
	}
	close(fd);

	snprintf(gpioPath, sizeof(gpioPath), "/sys/class/gpio/gpio%d/value", RESET_PIN);
	if((fd = open(gpioPath, O_WRONLY)) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't open GPIO value: %s\n", strerror(errno));
		return 0;
	}
	if(write(fd, "0", 1) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't set GPIO low: %s\n", strerror(errno));
		close(fd);
		return 0;
	}
	usleep(10000);
	if(write(fd, "1", 1) == -1) {
		fprintf(stderr, "AMBEserver: Couldn't set GPIO high: %s\n", strerror(errno));
		close(fd);
		return 0;
	}
	close(fd);

	return 1;
}

/* Read exactly len bytes before the deadline. Returns 1 ok, 0 timeout, -1 fatal error. */
static int readFull(int fd, unsigned char *buf, size_t len, long long deadline)
{
	size_t got = 0;

	while (got < len) {
		long long left = deadline - now_ms();
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r;
		ssize_t n;

		if (left <= 0)
			return 0;
		r = poll(&p, 1, (int)left);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return 0;
		if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
			return -1;
		n = read(fd, buf + got, len - got);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -1;
		}
		got += (size_t)n;		/* n == 0: VTIME expiry, loop and re-check the deadline */
	}
	return 1;
}

/* Returns 1 packet read, 0 nothing usable (timeout/garbage, already resynced), -1 fatal serial error. */
int readSerialPacket(int fd, struct dv3k_packet *packet, int timeout_ms)
{
	long long deadline = now_ms() + timeout_ms;
	unsigned int skipped = 0;
	int r;
	size_t plen;

	for (;;) {				/* hunt for the start byte */
		r = readFull(fd, &packet->start_byte, 1, deadline);
		if (r != 1)
			return r;
		if (packet->start_byte == DV3K_START_BYTE)
			break;
		if (++skipped > sizeof(struct dv3k_packet)) {
			fprintf(stderr, "AMBEserver: couldn't find start byte in serial data, flushing\n");
			tcflush(fd, TCIFLUSH);
			st_resync++;
			return 0;
		}
	}

	deadline = now_ms() + SERIAL_PACKET_TIMEOUT_MS;	/* the rest of a started packet must follow quickly */
	r = readFull(fd, (unsigned char *)&packet->header, sizeof(packet->header), deadline);
	if (r != 1) {
		if (r == 0) {
			fprintf(stderr, "AMBEserver: partial serial header, flushing\n");
			tcflush(fd, TCIFLUSH);
			st_resync++;
		}
		return r;
	}

	plen = ntohs(packet->header.payload_length);
	if (plen > sizeof(packet->payload)) {
		fprintf(stderr, "AMBEserver: serial payload exceeds buffer size: %zu, flushing\n", plen);
		tcflush(fd, TCIFLUSH);
		st_resync++;
		return 0;
	}

	r = readFull(fd, (unsigned char *)&packet->payload, plen, deadline);
	if (r != 1) {
		if (r == 0) {
			fprintf(stderr, "AMBEserver: partial serial payload (%zu bytes expected), flushing\n", plen);
			tcflush(fd, TCIFLUSH);
			st_resync++;
		}
		return r;
	}

	return 1;
}

static inline int checkResponse(struct dv3k_packet *responsePacket, unsigned char response)
{
	if(responsePacket->start_byte != DV3K_START_BYTE ||
	   responsePacket->header.packet_type != DV3K_TYPE_CONTROL ||
	   responsePacket->payload.ctrl.field_id != response)
		return 0;

	return 1;
}

static int writeFull(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t done = 0;
	long long deadline = now_ms() + 1000;

	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);
		if (n < 0) {
			if ((errno == EAGAIN || errno == EINTR) && now_ms() < deadline) {
				usleep(1000);
				continue;
			}
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

int initDV3K(int fd, int hwReset)
{
	struct dv3k_packet responsePacket;
	char prodId[17] = { 0 };
	char version[49] = { 0 };

	struct dv3k_packet ctrlPacket = {
        .start_byte = DV3K_START_BYTE,
        .header.packet_type = DV3K_TYPE_CONTROL,
        .header.payload_length = htons(1),
        .payload.ctrl.field_id = DV3K_CONTROL_RESET
    };

	tcflush(fd, TCIOFLUSH);

	if(hwReset == 1) {
		if(hardwareReset() == 0)
			return 0;
	} else {
		if(writeFull(fd, &ctrlPacket, dv3k_packet_size(ctrlPacket)) == -1) {
			fprintf(stderr, "AMBEserver: error writing reset packet: %s\n", strerror(errno));
			return 0;
		}
	}

	if(readSerialPacket(fd, &responsePacket, 2000) != 1) {
		fprintf(stderr, "AMBEserver: error receiving response to reset\n");
		return 0;
	}

	if(checkResponse(&responsePacket, DV3K_CONTROL_READY) == 0) {
	   fprintf(stderr, "AMBEserver: invalid response to reset\n");
	   return 0;
	}

	ctrlPacket.payload.ctrl.field_id = DV3K_CONTROL_PRODID;
	if(writeFull(fd, &ctrlPacket, dv3k_packet_size(ctrlPacket)) == -1) {
		fprintf(stderr, "AMBEserver: error writing product id packet: %s\n", strerror(errno));
		return 0;
	}

	if(readSerialPacket(fd, &responsePacket, 1000) != 1) {
		fprintf(stderr, "AMBEserver: error receiving response to product id request\n");
		return 0;
	}

	if(checkResponse(&responsePacket, DV3K_CONTROL_PRODID) == 0) {
	   fprintf(stderr, "AMBEserver: invalid response to product id query\n");
	   dump("ProdID Response:", &responsePacket, sizeof(responsePacket));
	   return 0;
	}
	strncpy(prodId, responsePacket.payload.ctrl.data.prodid, sizeof(prodId) - 1);

	ctrlPacket.payload.ctrl.field_id = DV3K_CONTROL_VERSTRING;
	if(writeFull(fd, &ctrlPacket, dv3k_packet_size(ctrlPacket)) == -1) {
		fprintf(stderr, "AMBEserver: error writing version packet: %s\n", strerror(errno));
		return 0;
	}

	if(readSerialPacket(fd, &responsePacket, 1000) != 1) {
		fprintf(stderr, "AMBEserver: error receiving response to version request\n");
		return 0;
	}

	if(checkResponse(&responsePacket, DV3K_CONTROL_VERSTRING) == 0) {
	   fprintf(stderr, "AMBEserver: invalid response to version query\n");
	   return 0;
	}
	strncpy(version, responsePacket.payload.ctrl.data.version, sizeof(version) - 1);

	fprintf(stdout, "AMBEserver: Initialized %s version %s.\n", prodId, version);

	return 1;
}

int openSerial(char *ttyname, long baud, int rtscts)
{
	struct termios tty;
	int fd;
	speed_t sp;

	fd = open(ttyname, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		fprintf(stderr, "AMBEserver: error when opening %s: %s\n", ttyname, strerror(errno));
		return fd;
	}

	if (tcgetattr(fd, &tty) != 0) {
		fprintf(stderr, "AMBEserver tcgetattr: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	if(debug)
		fprintf(stderr, "Baud %ld\n", baud);

	switch(baud) {
		case 230400: sp = B230400; break;
		case 460800: sp = B460800; break;
#ifdef B921600
		case 921600: sp = B921600; break;
#endif
		default:
			fprintf(stderr, "AMBEserver: unsupported baud rate %ld\n", baud);
			close(fd);
			return -1;
	}
	cfsetospeed(&tty, sp);
	cfsetispeed(&tty, sp);

	tty.c_lflag    &= ~(ECHO | ECHOE | ICANON | IEXTEN | ISIG);
	tty.c_iflag    &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON | IXOFF | IXANY);
	tty.c_cflag    &= ~(CSIZE | CSTOPB | PARENB | CRTSCTS);
	tty.c_cflag    |= CS8 | CREAD | CLOCAL | (rtscts ? CRTSCTS : 0);
	tty.c_oflag    &= ~(OPOST);
	tty.c_cc[VMIN] = 0;
	tty.c_cc[VTIME] = 1;

	if (tcsetattr(fd, TCSANOW, &tty) != 0) {
		fprintf(stderr, "AMBEserver: tcsetattr: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	if (debug)
		fprintf(stdout, "opened %s %ld\n", ttyname, baud);

	return fd;
}

int openSocket(in_port_t port)
{
	struct sockaddr_in sa = { 0 };
	int fd, sz = 1 << 20;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		fprintf(stderr, "AMBEserver: error when creating the socket: %s\n", strerror(errno));
		return fd;
	}

	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));

	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) < 0) {
		fprintf(stderr, "AMBEserver: error when binding the socket to port %u: %s\n", port, strerror(errno));
		return -1;
	}

	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

	if (debug)
		fprintf(stdout, "opened the UDP socket on port %u\n", port);

	return fd;
}

static void pendingPush(const struct sockaddr_in *a)
{
	unsigned int idx;

	if (pend_count == PENDING_MAX) {		/* overflow: forget the oldest */
		pend_head = (pend_head + 1) % PENDING_MAX;
		pend_count--;
		st_expired++;
	}
	idx = (pend_head + pend_count) % PENDING_MAX;
	pend[idx].addr = *a;
	pend[idx].t_ms = now_ms();
	pend_count++;
}

/* Oldest request that is still fresh; stale ones (no response came) are discarded. */
static int pendingPop(struct sockaddr_in *a)
{
	long long t = now_ms();

	while (pend_count > 0) {
		struct pending *p = &pend[pend_head];
		pend_head = (pend_head + 1) % PENDING_MAX;
		pend_count--;
		if (t - p->t_ms <= PENDING_EXPIRE_MS) {
			*a = p->addr;
			return 1;
		}
		st_expired++;
	}
	return 0;
}

static int allowed(const struct sockaddr_in *a)
{
	int i;
	unsigned int ip = ntohl(a->sin_addr.s_addr);

	if (allow_n == 0)
		return 1;
	for (i = 0; i < allow_n; i++)
		if ((ip & allow[i].mask) == allow[i].net)
			return 1;
	return 0;
}

static int parseAllow(char *list)
{
	char *tok = strtok(list, ",");

	while (tok != NULL) {
		char *slash = strchr(tok, '/');
		int bits = 32;
		struct in_addr ia;

		if (allow_n == ALLOW_MAX) {
			fprintf(stderr, "AMBEserver: too many -a entries (max %d)\n", ALLOW_MAX);
			return 0;
		}
		if (slash != NULL) {
			*slash = 0;
			bits = atoi(slash + 1);
		}
		if (inet_aton(tok, &ia) == 0 || bits < 0 || bits > 32) {
			fprintf(stderr, "AMBEserver: bad -a entry: %s\n", tok);
			return 0;
		}
		allow[allow_n].mask = bits == 0 ? 0 : 0xFFFFFFFFu << (32 - bits);
		allow[allow_n].net = ntohl(ia.s_addr) & allow[allow_n].mask;
		allow_n++;
		tok = strtok(NULL, ",");
	}
	return 1;
}

/* ---- packet validation ---- */
static int validPacket(struct dv3k_packet *p)
{
	size_t plen = ntohs(p->header.payload_length);
	unsigned char *pl = (unsigned char *)&p->payload;

	if (plen < 1)
		return 0;
	switch (p->header.packet_type) {
		case DV3K_TYPE_CONTROL:
			return 1;
		case DV3K_TYPE_AMBE:	/* CHAND 0x01, number of bits, data */
			if (plen < 2 || pl[0] != 0x01 || pl[1] == 0 || pl[1] > 72)
				return 0;
			return plen >= 2 + (size_t)((pl[1] + 7) / 8);
		case DV3K_TYPE_AUDIO:	/* SPCHD 0x00, number of samples, samples */
			if (plen < 2 || pl[0] != 0x00 || pl[1] == 0 || pl[1] > 160)
				return 0;
			return plen >= 2 + 2 * (size_t)pl[1];
		default:
			return 0;
	}
}

static int isConfigField(unsigned char f)
{
	/* ECMODE DCMODE RATET RATEP CHANFMT SPCHFMT COMPAND PARITYMODE */
	return f == 0x05 || f == 0x06 || f == 0x09 || f == 0x0A || f == 0x15 || f == 0x16 || f == 0x32 || f == 0x3F;
}

static void rememberConfig(struct dv3k_packet *p)
{
	int i;

	if (p->header.packet_type != DV3K_TYPE_CONTROL || !isConfigField(p->payload.ctrl.field_id))
		return;
	for (i = 0; i < cfg_n; i++)
		if (cfg[i].payload.ctrl.field_id == p->payload.ctrl.field_id) {
			cfg[i] = *p;
			return;
		}
	if (cfg_n < CFG_MAX)
		cfg[cfg_n++] = *p;
}

/* ---- queue towards the chip ---- */
static void txqPush(struct dv3k_packet *p, const struct sockaddr_in *from)
{
	/* too much audio waiting (burst after a network hiccup): drop the oldest audio frame, it would only be heard late */
	unsigned int audio = 0, k;

	for (k = 0; k < txq_count; k++)
		if (txq[(txq_head + k) % TXQ_MAX].pkt.header.packet_type != DV3K_TYPE_CONTROL)
			audio++;
	while ((audio >= TXQ_AUDIO_MAX || txq_count == TXQ_MAX) && txq_count > 0) {
		/* find and remove the oldest audio item (keep control packets) */
		for (k = 0; k < txq_count; k++) {
			unsigned int idx = (txq_head + k) % TXQ_MAX;
			if (txq[idx].pkt.header.packet_type != DV3K_TYPE_CONTROL) {
				unsigned int m;
				for (m = k; m > 0; m--)		/* shift the older items one place towards the tail */
					txq[(txq_head + m) % TXQ_MAX] = txq[(txq_head + m - 1) % TXQ_MAX];
				txq_head = (txq_head + 1) % TXQ_MAX;
				txq_count--;
				audio--;
				st_stale++;
				break;
			}
		}
		if (k == txq_count)			/* only control packets left: stop */
			break;
	}
	if (txq_count == TXQ_MAX) {
		st_stale++;
		return;
	}
	txq[(txq_head + txq_count) % TXQ_MAX].pkt = *p;
	txq[(txq_head + txq_count) % TXQ_MAX].from = *from;
	txq_count++;
}

static void txqClear(void)
{
	txq_head = 0;
	txq_count = 0;
}

/* Feed the chip while fewer than MAX_IN_FLIGHT packets are outstanding. Returns 0 on a fatal serial write error. */
static int pump(int serialFd)
{
	if (serialFd < 0)				/* port closed during a recovery: keep the queue until it is back */
		return 1;
	while (txq_count > 0 && pend_count < MAX_IN_FLIGHT) {
		struct txitem *it = &txq[txq_head];

		if (writeFull(serialFd, &it->pkt, dv3k_packet_size(it->pkt)) != 0) {
			fprintf(stderr, "AMBEserver: error when writing to the serial port: %s\n", strerror(errno));
			return 0;
		}
		pendingPush(&it->from);
		st_req++;
		txq_head = (txq_head + 1) % TXQ_MAX;
		txq_count--;
	}
	return 1;
}

/* Write one control packet and wait for its answer (used during recovery; the answer is not sent to any client). */
static int ctrlExchange(int fd, struct dv3k_packet *p, unsigned char expect, int timeout_ms)
{
	struct dv3k_packet r;
	long long deadline = now_ms() + timeout_ms;

	if (writeFull(fd, p, dv3k_packet_size(*p)) != 0)
		return -1;
	while (now_ms() < deadline) {
		int rc = readSerialPacket(fd, &r, (int)(deadline - now_ms()));
		if (rc < 0)
			return -1;
		if (rc == 1 && r.header.packet_type == DV3K_TYPE_CONTROL && (expect == 0 || r.payload.ctrl.field_id == expect))
			return 1;
	}
	return 0;
}

/* Reset the USB device that owns the given serial port (like unplugging and re-plugging it). Returns 1 on success. */
static int usbResetTty(const char *ttypath)
{
	char real[PATH_MAX], sys[PATH_MAX], dir[PATH_MAX], f[PATH_MAX + 16], dev[64], name[64];
	int level, bus = -1, num = -1, fd;
	FILE *fp;

	if (realpath(ttypath, real) == NULL) {
		fprintf(stderr, "AMBEserver: USB reset: cannot resolve %s: %s\n", ttypath, strerror(errno));
		return 0;
	}
	{
		char tmp[PATH_MAX];					/* basename() may modify its argument */
		snprintf(tmp, sizeof(tmp), "%s", real);
		snprintf(name, sizeof(name), "%s", basename(tmp));		/* e.g. ttyUSB0 */
	}
	snprintf(sys, sizeof(sys), "/sys/class/tty/%s/device", name);
	if (realpath(sys, dir) == NULL) {
		fprintf(stderr, "AMBEserver: USB reset: %s is not a USB serial device\n", name);
		return 0;
	}
	for (level = 0; level < 6; level++) {					/* walk up to the USB device (has busnum/devnum) */
		snprintf(f, sizeof(f), "%s/busnum", dir);
		if ((fp = fopen(f, "r")) != NULL) {
			if (fscanf(fp, "%d", &bus) != 1) bus = -1;
			fclose(fp);
			snprintf(f, sizeof(f), "%s/devnum", dir);
			if ((fp = fopen(f, "r")) != NULL) {
				if (fscanf(fp, "%d", &num) != 1) num = -1;
				fclose(fp);
			}
			break;
		}
		{								/* dirname() works in place: use a copy */
			char up[PATH_MAX];
			snprintf(up, sizeof(up), "%s", dir);
			snprintf(dir, sizeof(dir), "%s", dirname(up));
		}
	}
	if (bus < 0 || num < 0) {
		fprintf(stderr, "AMBEserver: USB reset: could not find the USB device for %s\n", name);
		return 0;
	}
	snprintf(dev, sizeof(dev), "/dev/bus/usb/%03d/%03d", bus, num);
	if ((fd = open(dev, O_WRONLY)) < 0) {
		fprintf(stderr, "AMBEserver: USB reset: cannot open %s: %s\n", dev, strerror(errno));
		return 0;
	}
	if (ioctl(fd, USBDEVFS_RESET, 0) < 0) {
		fprintf(stderr, "AMBEserver: USB reset of %s failed: %s\n", dev, strerror(errno));
		close(fd);
		return 0;
	}
	close(fd);
	st_usb_resets++;
	fprintf(stdout, "AMBEserver: USB device %s (%s) reset\n", dev, name);
	return 1;
}

/* Close and reopen the serial port (waiting for it to re-appear), initialise the chip, replay the configuration. */
static int reopenAndInit(void)
{
	long long deadline = now_ms() + 15000;
	int fd = -1, i;

	if (serialFdG >= 0) {
		close(serialFdG);
		serialFdG = -1;
	}
	while (now_ms() < deadline) {
		if (access(g_tty, F_OK) == 0 && (fd = openSerial(g_tty, g_baud, g_rtscts)) >= 0)
			break;
		usleep(500000);
	}
	if (fd < 0) {
		fprintf(stderr, "AMBEserver: %s did not come back within 15 s\n", g_tty);
		return 0;
	}
	serialFdG = fd;
	if (initDV3K(fd, 0) == 0)
		return 0;
	for (i = 0; i < cfg_n; i++)
		if (ctrlExchange(fd, &cfg[i], 0, 1000) != 1)
			return 0;
	fprintf(stdout, "AMBEserver: serial port reopened, chip initialised, %d configuration packet(s) replayed\n", cfg_n);
	return 1;
}

/* The chip stopped answering (or SIGUSR1): soft reset first, then a USB reset + reopen. Returns 0 if it is dead. */
static int chipRecover(int forceUsb)
{
	static int fails = 0;
	struct dv3k_packet rst = {
		.start_byte = DV3K_START_BYTE,
		.header.packet_type = DV3K_TYPE_CONTROL,
		.header.payload_length = htons(1),
		.payload.ctrl.field_id = DV3K_CONTROL_RESET
	};
	int i, ok = 0;

	st_resets++;
	if (forceUsb)
		fprintf(stdout, "AMBEserver: manual recovery requested (SIGUSR1)\n");
	else
		fprintf(stderr, "AMBEserver: chip not answering (%u outstanding for >%d ms), resetting it\n", pend_count, CHIP_TIMEOUT_MS);
	pend_head = pend_count = 0;			/* those requests will never be answered */
	txqClear();					/* queued audio is stale by now */

	if (!forceUsb && serialFdG >= 0) {		/* step 1: the chip's own reset command */
		tcflush(serialFdG, TCIOFLUSH);
		ok = ctrlExchange(serialFdG, &rst, DV3K_CONTROL_READY, 2000) == 1;
		for (i = 0; ok && i < cfg_n; i++)
			if (ctrlExchange(serialFdG, &cfg[i], 0, 1000) != 1)
				ok = 0;
		if (ok)
			fprintf(stdout, "AMBEserver: chip soft reset OK, %d configuration packet(s) replayed\n", cfg_n);
		else
			fprintf(stderr, "AMBEserver: chip soft reset failed, resetting the USB adapter\n");
	}

	if (!ok) {					/* step 2: reset the USB adapter, reopen, re-initialise */
		usbResetTty(g_tty);			/* even if this fails, try reopening */
		usleep(1500000);			/* let the adapter re-enumerate */
		ok = reopenAndInit();
	}

	if (ok) {
		fails = 0;
		return 1;
	}
	if (++fails >= MAX_RESET_FAILS) {
		fprintf(stderr, "AMBEserver: recovery failed %d times in a row, exiting so the service is restarted\n", fails);
		return 0;
	}
	fprintf(stderr, "AMBEserver: recovery failed (%d/%d)\n", fails, MAX_RESET_FAILS);
	return 1;
}

int processSerial(int sockFd, int serialFd)
{
	struct dv3k_packet packet;
	struct sockaddr_in to;
	int r;

	r = readSerialPacket(serialFd, &packet, SERIAL_PACKET_TIMEOUT_MS);
	if (r < 0) {
		fprintf(stderr, "AMBEserver: serial port error: %s\n", strerror(errno));
		return 0;
	}
	if (r == 0)
		return 1;			/* nothing usable, already resynced */

	if (debug)
		dump("Serial data", &packet, dv3k_packet_size(packet));

	if (!pendingPop(&to)) {
		st_orphan++;			/* e.g. an unsolicited READY, or the requester's entry expired */
		return pump(serialFd);
	}

	if (sendto(sockFd, &packet, dv3k_packet_size(packet), 0, (struct sockaddr *)&to, sizeof(to)) != dv3k_packet_size(packet))
		fprintf(stderr, "AMBEserver: error when writing to the socket (%s): %s\n", addrstr(&to), strerror(errno));
	else
		st_resp++;

	return pump(serialFd);
}

/* Drain every datagram waiting on the socket into the chip queue. Returns 0 on a fatal serial write error. */
int processSocket(int sockFd, int serialFd)
{
	for (;;) {
		struct sockaddr_in from;
		socklen_t addrLen = sizeof(from);
		struct dv3k_packet packet;
		ssize_t bytesRead;
		long long t;

		bytesRead = recvfrom(sockFd, &packet, sizeof(packet), 0, (struct sockaddr *) &from, &addrLen);
		if (bytesRead < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				return pump(serialFd);
			fprintf(stderr, "AMBEserver: error when reading from the socket: %s\n", strerror(errno));
			return pump(serialFd);
		}

		if (debug)
			dump("Socket data", &packet, bytesRead);

		if (!allowed(&from)) {
			if (st_denied++ % 1000 == 0)
				fprintf(stderr, "AMBEserver: dropping packets from %s (not in the -a allow list)\n", addrstr(&from));
			continue;
		}

		if (bytesRead < 4 || packet.start_byte != DV3K_START_BYTE || bytesRead != dv3k_packet_size(packet) || !validPacket(&packet)) {
			if (st_bad++ % 100 == 0)
				fprintf(stderr, "AMBEserver: dropping invalid packet from %s (%zd bytes, type %u)\n", addrstr(&from), bytesRead,
					bytesRead >= 4 ? packet.header.packet_type : 255);
			continue;
		}

		t = now_ms();
		if (lease_s > 0) {
			if (owner_valid && !same_addr(&owner, &from) && t - owner_last_ms < lease_s * 1000LL) {
				if (st_busy++ % 500 == 0)
					fprintf(stdout, "AMBEserver: vocoder busy with %s, dropping packets from %s\n", addrstr(&owner), addrstr(&from));
				continue;
			}
			if (!owner_valid || !same_addr(&owner, &from)) {
				fprintf(stdout, "AMBEserver: vocoder now used by %s\n", addrstr(&from));
				owner = from;
				owner_valid = 1;
				cfg_n = 0;		/* the new client sends its own configuration */
			}
			owner_last_ms = t;
		}

		rememberConfig(&packet);
		txqPush(&packet, &from);
	}
}

void usage() {
	fprintf(stderr, "Usage: AMBEserver [-d] [-r] [-s speed] [-p port] [-i tty] [-f] [-a ip[/bits][,...]] [-l lease_s] [-m] [-v] [-x]\n"
		"  -f            no hardware flow control (RTS/CTS)\n"
		"  -a list       only serve these clients (IPv4 or CIDR, comma separated)\n"
		"  -l seconds    a client keeps the vocoder until idle this long (default %d)\n"
		"  -m            multi-client: no lease (old behaviour; interleaved clients corrupt each other)\n", DEFAULT_LEASE_S);
	exit(1);
}

int main(int argc, char **argv)
{
	in_port_t port = DEFAULT_PORT;
	long baud = DEFAULT_BAUD;
	char dv3000tty[MAXPATHLEN] = DEFAULT_TTY;

	fd_set fds;
	int serialFd;
	int sockFd;
	int topFd;
	int rtscts = 1;
	long long last_stats;

	int c;

	char reset = 0;
	char daemon = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IOLBF, 0);

	while ((c = getopt(argc, argv, "dp:s:i:vxrhfa:l:m")) != -1) {
		switch (c) {
			case 'd':
				daemon = 1;
				break;
			case 'p':
				errno = 0;
				port = strtol(optarg, NULL, 10);
				if(errno != 0 || port == 0) {
					fprintf(stderr, "Invalid port number: %s\n", optarg);
					usage();
				}
				break;
			case 's':
				errno = 0;
				baud = strtol(optarg, NULL, 10);
				if(errno != 0 || baud == 0) {
					fprintf(stderr, "Invalid baud rate: %s\n", optarg);
					usage();
				}
				break;
			case 'i':
				strncpy(dv3000tty, optarg, sizeof(dv3000tty) - 1);
				break;
			case 'f':
				rtscts = 0;
				break;
			case 'a':
				if (!parseAllow(optarg))
					usage();
				break;
			case 'l':
				lease_s = atoi(optarg);
				if (lease_s < 1)
					usage();
				break;
			case 'm':
				lease_s = 0;
				break;
			case 'v':
				fprintf(stdout, "AMBEserver: version " DV3000_VERSION "\n");
				return 0;
			case 'x':
				debug = 1;
				break;
			case 'r':
				reset = 1;
				break;
			case 'h':
			default:
				usage();
				break;
		}
	}

	if (strlen(dv3000tty) < 1) {
		fprintf(stderr, "An input tty filename (-i /dev/ttyXXX) must be set.\n");
		return 1;
	}

	if (daemon) {
		pid_t pid = fork();

		if (pid < 0) {
			fprintf(stderr, "AMBEserver: error in fork(), exiting\n");
			exit(1);
		}

		// If this is the parent, exit
		if (pid > 0)
			exit(0);

		// We are the child from here onwards
		setsid();

		umask(0);
	}

	fprintf(stdout, "AMBEserver: Starting, version " DV3000_VERSION "\n");

	snprintf(g_tty, sizeof(g_tty), "%s", dv3000tty);
	g_baud = baud;
	g_rtscts = rtscts;
	signal(SIGUSR1, onSignal);
	signal(SIGUSR2, onSignal);

	serialFd = openSerial(dv3000tty, baud, rtscts);
	if (serialFd < 0)
		exit(1);

	fprintf(stdout, "AMBEserver: Opened serial port %s at %ld bps, flow control %s.\n", dv3000tty, baud, rtscts ? "RTS/CTS" : "off");

	if(initDV3K(serialFd, reset) == 0) {
		fprintf(stderr, "AMBEserver: Could not initialize the DV3K!\n");
		exit(1);
	}

	sockFd = openSocket(port);
	if (sockFd < 0)
		exit(1);

	fprintf(stdout, "AMBEserver: Listening on UDP port %d; %s; %s.\n", port,
		lease_s > 0 ? "one client at a time (lease)" : "multi-client (no lease)",
		allow_n > 0 ? "allow list active" : "open to any client");

	topFd = (sockFd > serialFd ? sockFd : serialFd ) + 1;
	last_stats = now_ms();
	serialFdG = serialFd;

	for (;;) {
		struct timeval tv = { 0, 200000 };	/* 0.2 s: watchdog and lease checks */
		int r;

		serialFd = serialFdG;			/* may change after a USB reset */
		topFd = (sockFd > serialFd ? sockFd : serialFd) + 1;
		FD_ZERO(&fds);
		FD_SET(sockFd, &fds);
		if (serialFd >= 0)
			FD_SET(serialFd, &fds);

		r = select(topFd, &fds, NULL, NULL, &tv);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "AMBEserver: error from select: %s\n", strerror(errno));
			exit(1);
		}

		if(r > 0 && serialFd >= 0 && FD_ISSET(serialFd, &fds))
			if (!processSerial(sockFd, serialFd))
				exit(1);

		if(r > 0 && FD_ISSET(sockFd, &fds))
			if (!processSocket(sockFd, serialFd))
				exit(1);

		/* chip watchdog: work outstanding but no answer for too long */
		if (sig_usb_reset) {
			sig_usb_reset = 0;
			if (!chipRecover(1))
				exit(1);
		} else if (serialFdG < 0 || (pend_count > 0 && now_ms() - pend[pend_head].t_ms > CHIP_TIMEOUT_MS)) {
			if (!chipRecover(0))
				exit(1);
		}
		if (serialFdG >= 0 && !pump(serialFdG))
			exit(1);

		if (lease_s > 0 && owner_valid && now_ms() - owner_last_ms >= lease_s * 1000LL) {
			fprintf(stdout, "AMBEserver: %s idle for %d s, vocoder free\n", addrstr(&owner), lease_s);
			owner_valid = 0;
		}

		if (sig_stats || now_ms() - last_stats >= STATS_INTERVAL_S * 1000LL) {
			sig_stats = 0;
			fprintf(stdout, "AMBEserver: stats: requests=%lu responses=%lu busy_dropped=%lu denied=%lu invalid=%lu stale_dropped=%lu chip_resets=%lu usb_resets=%lu orphan=%lu resync=%lu expired=%lu in_flight=%u queued=%u\n",
				st_req, st_resp, st_busy, st_denied, st_bad, st_stale, st_resets, st_usb_resets, st_orphan, st_resync, st_expired, pend_count, txq_count);
			last_stats = now_ms();
		}
	}

	exit(0);
}
