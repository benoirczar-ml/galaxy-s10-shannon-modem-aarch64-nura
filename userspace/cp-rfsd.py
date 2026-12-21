#!/usr/bin/env python3
# cp-rfsd.py - demon RFS dla modemu S5000AP (Galaxy S10, mainline), tryb SANDBOX.
#
# Wszystkie operacje plikowe modemu trafiaja WYLACZNIE do kopii EFS w
# ~/cp/efs-sandbox. Prawdziwa partycja EFS nie jest nigdy otwierana.
#
# Format (z libsec-ril.so, Nv::Process*):
#   naglowek zadania: u32 dlugosc | u8 komenda | u8 id | ...
#   0x02 NV_WRITE_ITEM: u32 offset @6, u32 size @10, dane @14
#        odp. 15 B: u32 15 | u8 2 | u8 id | u8 ok | u32 offset | u32 zapisano
#   0x0B UNLINK_FILE:   u32 path_len @6, sciezka @10
#        odp. 14 B: u32 14 | u8 0x0B | u8 id | s32 wynik | s32 errno
#   0x11 OPEN_FILE:     u32 flags @6, u32 path_len @10, sciezka @14
#        odp. 14 B: u32 14 | u8 0x11 | u8 id | s32 uchwyt | s32 errno
# Nieznane komendy: tylko log, bez odpowiedzi.
import errno
import os
import select
import struct
import sys
import time

HOME = "/home/user/cp"
SB = os.path.realpath(os.path.join(HOME, "efs-sandbox"))
LOG = os.path.join(HOME, "rfsd.log")
RAW = os.path.join(HOME, "rx")
NAMES = {
    0x01: "NV_READ_ITEM", 0x02: "NV_WRITE_ITEM", 0x03: "READ_FILE",
    0x04: "WRITE_FILE", 0x05: "LSEEK_FILE", 0x06: "CLOSE_FILE",
    0x07: "PUT_FILE", 0x08: "GET_FILE", 0x09: "RENAME_FILE",
    0x0A: "GET_FILE_INFO", 0x0B: "UNLINK_FILE", 0x0C: "MAKE_DIR",
    0x0D: "REMOVE_DIR", 0x0E: "OPEN_DIR", 0x0F: "READ_DIR",
    0x10: "CLOSE_DIR", 0x11: "OPEN_FILE", 0x12: "FTRUNCATE_FILE",
    0x13: "GET_HANDLE_INFO", 0x14: "CREATE_FILE",
}

os.makedirs(RAW, exist_ok=True)
logf = open(LOG, "a", buffering=1)


def log(msg):
    logf.write("%.3f %s\n" % (time.time(), msg))


def sb_path(raw):
    """Sciezka modemu -> sciezka w sandboxie; None, jesli wychodzi poza niego."""
    p = raw.split(b"\0", 1)[0].decode("utf-8", "replace").lstrip("/")
    full = os.path.realpath(os.path.join(SB, p))
    if full != SB and not full.startswith(SB + "/"):
        return None, p
    return full, p


def h_nv_write(msg, mid):
    off, size = struct.unpack_from("<II", msg, 6)
    data = msg[14:14 + size]
    ok, wrote = 0, 0
    try:
        fd = os.open(os.path.join(SB, "nv_data.bin"), os.O_WRONLY)
        try:
            wrote = os.pwrite(fd, data, off)
            os.fsync(fd)
            ok = 1 if wrote == size else 0
        finally:
            os.close(fd)
    except OSError as e:
        log("  NV_WRITE blad %s" % e)
    log("  NV_WRITE off=0x%x size=%d zapisano=%d ok=%d (sandbox)" % (off, size, wrote, ok))
    return struct.pack("<IBBBII", 15, 0x02, mid, ok, off, wrote)


def h_unlink(msg, mid):
    plen, = struct.unpack_from("<I", msg, 6)
    full, p = sb_path(msg[10:10 + plen])
    res, err = -1, errno.EACCES
    if full:
        try:
            os.unlink(full)
            res, err = 0, 0
        except OSError as e:
            res, err = -1, e.errno
    log("  UNLINK '%s' -> %d errno=%d" % (p, res, err))
    return struct.pack("<IBBii", 14, 0x0B, mid, res, err)


def h_open(msg, mid):
    flags, plen = struct.unpack_from("<II", msg, 6)
    full, p = sb_path(msg[14:14 + plen])
    res, err = -1, errno.EACCES
    if full:
        try:
            res = os.open(full, flags, 0o775)
            err = 0
        except OSError as e:
            res, err = -1, e.errno
    log("  OPEN '%s' flags=0x%x -> %d errno=%d" % (p, flags, res, err))
    return struct.pack("<IBBii", 14, 0x11, mid, res, err)


HANDLERS = {0x02: h_nv_write, 0x0B: h_unlink, 0x11: h_open}


def main():
    rfs = os.open("/dev/umts_rfs0", os.O_RDWR | os.O_NONBLOCK)
    side = {}
    for d in ("umts_ipc0", "umts_ipc1"):
        side[os.open("/dev/" + d, os.O_RDONLY | os.O_NONBLOCK)] = (
            d, open(os.path.join(RAW, d + ".bin"), "ab", buffering=0))
    rawrfs = open(os.path.join(RAW, "umts_rfs0.bin"), "ab", buffering=0)
    log("start: sandbox=%s" % SB)
    p = select.poll()
    p.register(rfs, select.POLLIN)
    for fd in side:
        p.register(fd, select.POLLIN)
    buf = b""
    while True:
        for fd, _ in p.poll(1000):
            while True:
                try:
                    b = os.read(fd, 65536)
                except BlockingIOError:
                    break
                if not b:
                    break
                stamp = struct.pack("<dI", time.time(), len(b))
                if fd == rfs:
                    rawrfs.write(stamp + b)
                    buf += b
                else:
                    name, f = side[fd]
                    f.write(stamp + b)
                    log("%s: %d B %s" % (name, len(b), b[:32].hex()))
            while len(buf) >= 6:
                ln, = struct.unpack_from("<I", buf, 0)
                if ln < 6 or ln > 4 * 1024 * 1024:
                    log("RFS: zla dlugosc %d, porzucam bufor %d B" % (ln, len(buf)))
                    buf = b""
                    break
                if len(buf) < ln:
                    break
                msg, buf = buf[:ln], buf[ln:]
                cmd, mid = msg[4], msg[5]
                log("RFS cmd=0x%02x %s id=%d len=%d" % (cmd, NAMES.get(cmd, "?"), mid, ln))
                h = HANDLERS.get(cmd)
                if not h:
                    log("  nieobslugiwane, bez odpowiedzi: %s" % msg[:48].hex())
                    continue
                resp = h(msg, mid)
                try:
                    n = os.write(rfs, resp)
                    log("  odpowiedz %d B wyslana (%d)" % (len(resp), n))
                except OSError as e:
                    log("  odpowiedz NIE wyslana: %s" % e)


if __name__ == "__main__":
    sys.exit(main())
