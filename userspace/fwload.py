import os, struct, sys

CP_BASE = 0x40000000
RADIO   = "/dev/disk/by-partlabel/radio"
BOOTDEV = "/dev/umts_boot0"
WANT    = ("BOOT", "MAIN", "VSS")
CHUNK   = 1 << 20

d = open(RADIO, "rb").read(32 * 12)
items = []
for i in range(12):
    e = d[i*32:(i+1)*32]
    name = e[:12].split(b"\x00")[0].decode(errors="replace").strip()
    fo, mo, sz, crc, _ = struct.unpack("<5I", e[12:32])
    if name in WANT and sz and fo:
        items.append((name, fo, mo - CP_BASE, sz))

src = open(RADIO, "rb")
dst = os.open(BOOTDEV, os.O_RDWR)
for name, fo, off, sz in items:
    src.seek(fo)
    os.lseek(dst, off, os.SEEK_SET)
    left = sz
    while left:
        b = src.read(min(CHUNK, left))
        if not b:
            print("%s: koniec pliku, brakuje %d B" % (name, left)); sys.exit(1)
        n = 0
        while n < len(b):
            n += os.write(dst, b[n:])
        left -= len(b)
    print("%-5s -> offset 0x%08x, %d B zapisane" % (name, off, sz))

# weryfikacja: odczyt zwrotny i porownanie bajt w bajt
bad = 0
for name, fo, off, sz in items:
    src.seek(fo)
    os.lseek(dst, off, os.SEEK_SET)
    left = sz
    while left:
        a = src.read(min(CHUNK, left))
        b = b""
        while len(b) < len(a):
            r = os.read(dst, len(a) - len(b))
            if not r: break
            b += r
        if a != b:
            print("%s: ROZNICA przy pozostalych %d B" % (name, left)); bad += 1; break
        left -= len(a)
    else:
        print("%-5s: odczyt zwrotny zgodny" % name)
os.close(dst)
print("BLEDOW:", bad)
