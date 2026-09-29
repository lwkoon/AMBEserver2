#!/usr/bin/env python3
"""
ambe_selftest.py - check an AMBEserver / DV3000 network vocoder end to end.

Usage:
    python3 ambe_selftest.py [host] [port] [--flood]

    host     default 127.0.0.1
    port     default 2460
    --flood  also send 300 frames at once and check the stick still answers afterwards

What it does:
    1. asks for the product ID (harmless; does NOT reset the chip)
    2. sets the DMR / YSF AMBE+2 rate (3600x2450)
    3. encodes 20 frames of a test tone (PCM -> AMBE) and times them
    4. decodes an AMBE frame back to PCM and times it

Note: the server gives the vocoder to one client at a time. If another client is using it, this test gets no
answer until that client has been idle for the lease time (10 s by default).
Works with Python 3.5 and newer.
"""
import math
import socket
import struct
import sys
import time

HOST = '127.0.0.1'
PORT = 2460
args = [a for a in sys.argv[1:] if not a.startswith('--')]
if len(args) > 0:
    HOST = args[0]
if len(args) > 1:
    PORT = int(args[1])
FLOOD = '--flood' in sys.argv

S = (HOST, PORT)
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.settimeout(3)

# DMR / YSF AMBE+2 3600x2450: RATEP 0x0A followed by 6 words
RATEP_DMR = bytes([0x0A, 0x04, 0x31, 0x07, 0x54, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6F, 0x48])


def packet(ptype, payload):
    return b'\x61' + struct.pack('>H', len(payload)) + bytes([ptype]) + payload


def speech(i):
    samples = [int(6000 * math.sin(2 * math.pi * 700 * (n + i * 160) / 8000.0)) for n in range(160)]
    return packet(2, b'\x00' + bytes([160]) + struct.pack('>160h', *samples))


def ask(p):
    sock.sendto(p, S)
    return sock.recv(1024)


def fail(msg):
    print('FAIL: ' + msg)
    sys.exit(1)


print('AMBEserver self-test against %s:%d' % S)
try:
    r = ask(packet(0, b'\x30'))
except socket.timeout:
    fail('no answer to the product ID request (server down, port blocked, or another client holds the vocoder)')
print('  product ID     : %s' % r[5:].split(b'\x00')[0].decode(errors='replace'))

r = ask(packet(0, RATEP_DMR))
print('  set DMR rate   : status %d (0 = OK)' % r[5])

times = []
ambe = None
for i in range(20):
    t = time.time()
    ambe = ask(speech(i))
    times.append((time.time() - t) * 1000)
if ambe[3] != 1:
    fail('encode did not return an AMBE packet (type %d)' % ambe[3])
print('  encode 20      : %d-byte AMBE packets, avg %.1f ms, max %.1f ms' % (len(ambe), sum(times) / len(times), max(times)))

t = time.time()
r = ask(ambe)
if r[3] != 2:
    fail('decode did not return a speech packet (type %d)' % r[3])
print('  decode 1       : %d samples in %.1f ms' % (r[5], (time.time() - t) * 1000))

if FLOOD:
    t = time.time()
    for i in range(300):
        sock.sendto(speech(i), S)
    got = 0
    sock.settimeout(0.6)
    try:
        while True:
            sock.recv(1024)
            got += 1
    except socket.timeout:
        pass
    sock.settimeout(3)
    print('  flood 300      : %d answered in %.1f s (the rest dropped as stale by the server)' % (got, time.time() - t - 0.6))
    try:
        r = ask(packet(0, b'\x30'))
        print('  after flood    : stick still answers (%s)' % r[5:].split(b'\x00')[0].decode(errors='replace'))
    except socket.timeout:
        fail('stick not answering after the flood')

print('OK - frames are 20 ms of speech, so ~20 ms per conversion is real time.')
