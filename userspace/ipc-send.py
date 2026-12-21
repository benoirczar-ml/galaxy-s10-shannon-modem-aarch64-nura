#!/usr/bin/env python3
# ipc-send.py - wysyla jedna wiadomosc Samsung IPC (format FMT) do modemu.
# Uzycie: ipc-send.py [-d umts_ipc0] <kod hex np. 0a03> <typ: exec|get|set|cfrm|event> [dane hex]
# Naglowek (libsamsung-ipc ipc_fmt_header): u16 len | u8 mseq | u8 aseq | u8 grupa | u8 indeks | u8 typ
import os
import random
import struct
import sys

TYPES = {"exec": 1, "get": 2, "set": 3, "cfrm": 4, "event": 5}

args = sys.argv[1:]
dev = "umts_ipc0"
if args[:1] == ["-d"]:
    dev, args = args[1], args[2:]
code = int(args[0], 16)
typ = TYPES[args[1].lower()]
data = bytes.fromhex(args[2]) if len(args) > 2 else b""
mseq = random.randint(0x10, 0xF0)
msg = struct.pack("<HBBBBB", 7 + len(data), mseq, 0, code >> 8, code & 0xFF, typ) + data
fd = os.open("/dev/" + dev, os.O_WRONLY)
n = os.write(fd, msg)
os.close(fd)
print("wyslano %d B na %s: %s (mseq=0x%02x)" % (n, dev, msg.hex(), mseq))
