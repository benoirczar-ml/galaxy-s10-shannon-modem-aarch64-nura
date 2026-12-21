#!/usr/bin/env python3
# cp-rxlog.py - pasywny rejestrator ramek z modemu (tylko odczyt, nic nie odsyla).
# Rekord: <d czas> <I dlugosc> payload  ->  ~/cp/rx/<urzadzenie>.bin
import os, select, struct, time, sys
OUT = "/home/user/cp/rx"
os.makedirs(OUT, exist_ok=True)
devs = {}
for d in ("umts_ipc0", "umts_ipc1", "umts_rfs0"):
    fd = os.open("/dev/" + d, os.O_RDONLY | os.O_NONBLOCK)
    devs[fd] = (d, open(os.path.join(OUT, d + ".bin"), "wb", buffering=0))
cnt = {d: 0 for d, _ in devs.values()}
print("rxlog: otwarte", [d for d, _ in devs.values()], flush=True)
p = select.poll()
for fd in devs: p.register(fd, select.POLLIN)
while True:
    for fd, ev in p.poll(1000):
        d, f = devs[fd]
        while True:
            try: b = os.read(fd, 65536)
            except BlockingIOError: break
            if not b: break
            f.write(struct.pack("<dI", time.time(), len(b)) + b)
            cnt[d] += 1
    with open(os.path.join(OUT, "count.txt"), "w") as c: c.write(repr(cnt) + "\n")
