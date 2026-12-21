#!/usr/bin/env python3
# cp-modemd.py - demon modemu S5000AP (Galaxy S10, mainline): RFS (sandbox) +
# klient Samsung IPC + emulator AT na /dev/sipc-at (<-> /dev/ttySIPC0 dla
# ModemManagera). Uruchamiac recznie, jako root, PRZED startem CP:
#   systemd-run --unit=cpmodemd --collect python3 /home/user/cp/cp-modemd.py
#
# RFS: wszystkie operacje plikowe modemu ida WYLACZNIE do ~/cp/efs-sandbox.
import errno
import os
import re
import select
import struct
import time

HOME = "/home/user/cp"
SB = os.path.realpath(os.path.join(HOME, "efs-sandbox"))
LOG = os.path.join(HOME, "modemd.log")
RAW = os.path.join(HOME, "rx")
os.makedirs(RAW, exist_ok=True)
logf = open(LOG, "a", buffering=1)


def log(msg):
    logf.write("%s %s\n" % (time.strftime("%H:%M:%S"), msg))


# ----------------------------------------------------------------- RFS ---
def sb_path(raw):
    p = raw.split(b"\0", 1)[0].decode("utf-8", "replace").lstrip("/")
    full = os.path.realpath(os.path.join(SB, p))
    if full != SB and not full.startswith(SB + "/"):
        return None, p
    return full, p


def rfs_nv_write(msg, mid):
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
        log("RFS NV_WRITE blad %s" % e)
    log("RFS NV_WRITE off=0x%x size=%d ok=%d (sandbox)" % (off, size, ok))
    return struct.pack("<IBBBII", 15, 0x02, mid, ok, off, wrote)


def rfs_unlink(msg, mid):
    plen, = struct.unpack_from("<I", msg, 6)
    full, p = sb_path(msg[10:10 + plen])
    res, err = -1, errno.EACCES
    if full:
        try:
            os.unlink(full)
            res, err = 0, 0
        except OSError as e:
            res, err = -1, e.errno
    log("RFS UNLINK '%s' -> %d/%d" % (p, res, err))
    return struct.pack("<IBBii", 14, 0x0B, mid, res, err)


def rfs_open(msg, mid):
    flags, plen = struct.unpack_from("<II", msg, 6)
    full, p = sb_path(msg[14:14 + plen])
    res, err = -1, errno.EACCES
    if full:
        try:
            res = os.open(full, flags, 0o775)
            err = 0
        except OSError as e:
            res, err = -1, e.errno
    log("RFS OPEN '%s' flags=0x%x -> %d/%d" % (p, flags, res, err))
    return struct.pack("<IBBii", 14, 0x11, mid, res, err)


RFS = {0x02: rfs_nv_write, 0x0B: rfs_unlink, 0x11: rfs_open}


# ----------------------------------------------------------------- IPC ---
EXEC, GET, SET, CFRM, EVENT = 1, 2, 3, 4, 5
INDI, RESP, NOTI = 1, 2, 3


class Modem:
    def __init__(self):
        self.fd = os.open("/dev/umts_ipc0", os.O_RDWR | os.O_NONBLOCK)
        self.mseq = 0x10
        self.pending = {}          # mseq -> (code, callback)
        self.st = {
            "power": None,          # 1 LPM, 2 NORMAL
            "reg": 0, "act": 0,     # NET_REGIST: status, act
            "plmn": "", "name": "",
            "rssi_dbm": None,
            "sim": "READY",
            "imei": "", "imsi": "",
        }
        self.listeners = []         # funkcje(event, dane) - np. URC dla AT
        self.call_hook = None

    def send(self, code, typ, data=b"", cb=None):
        self.mseq = self.mseq + 1 if self.mseq < 0xF0 else 0x10
        msg = struct.pack("<HBBBBB", 7 + len(data), self.mseq, 0,
                          code >> 8, code & 0xFF, typ) + data
        try:
            os.write(self.fd, msg)
        except OSError as e:
            log("IPC -> %04x nieudane: %s (CP nie dziala?)" % (code, e))
            if cb:
                cb("res", 0xFFFF)
            return
        if cb:
            self.pending[self.mseq] = (code, cb)
        log("IPC -> %04x typ=%d mseq=0x%02x %s" % (code, typ, self.mseq, data.hex()))

    def emit(self, ev, val=None):
        for f in self.listeners:
            f(ev, val)

    def on_msg(self, h):
        if len(h) < 7:
            return
        mseq, aseq, code, typ, d = h[2], h[3], h[4] << 8 | h[5], h[6], h[7:]
        if code == 0x8001 and len(d) >= 5:      # GEN_PHONE_RES
            res = struct.unpack_from("<H", d, 3)[0]
            log("IPC RES aseq=0x%02x dla %02x%02x typ=%d res=0x%04x"
                % (aseq, d[0], d[1], d[2], res))
            cb = self.pending.pop(aseq, None)
            if cb:
                cb[1]("res", res)
            return
        if code >> 8 == 0x02 and self.call_hook:    # grupa CALL
            log("IPC CALL <- %04x typ=%d %s" % (code, typ, d.hex()))
            self.call_hook(code, typ, d)
        if code >> 8 == 0x0D:                   # grupa GPRS
            self.emit("gprs", (code, typ, d))
        if code == 0x0C08 and typ == NOTI and len(d) >= 3:   # SS_USSD
            self.emit("ussd", d)
        if code >> 8 == 0x04:                   # grupa SMS: pelny hex (lokalnie)
            log("IPC SMS <- %04x typ=%d mseq=0x%02x aseq=0x%02x %s"
                % (code, typ, mseq, aseq, d.hex()))
            self.emit("sms", (code, typ, mseq, aseq, d))
        if typ == RESP and aseq in self.pending:
            self.pending.pop(aseq)[1]("data", d)
        if code == 0x0107 and d:                # PWR_PHONE_STATE
            self.st["power"] = d[0]
            self.emit("power", d[0])
        elif code == 0x0101:                    # PWR_PHONE_PWR_UP
            self.emit("pwr_up")
        elif code == 0x0805 and len(d) >= 3:    # NET_REGIST
            if d[1] in (0x01, 0x02, 0x03):
                old = (self.st["reg"], self.st["act"])
                if d[2] != 0x01 or d[1] == 0x01:
                    self.st["reg"], self.st["act"] = d[2], d[0]
                if old != (self.st["reg"], self.st["act"]):
                    self.emit("reg")
        elif code == 0x0803:                    # NET_CURRENT_PLMN
            m = re.search(rb"(\d{5,6})", d)
            if m:
                self.st["plmn"] = m.group(1).decode()
                self.emit("plmn")
        elif code == 0x080C:                    # NET_IDENTITY
            txt = re.findall(rb"[ -~]{3,}", d)
            if txt:
                self.st["name"] = txt[0].decode().strip()
        elif code == 0x0706 and d:              # DISP_RSSI_INFO
            # NOTI (>=4 B): d[0] = -RSRP dBm (LTE); RESP na GET (1 B): d[0] = -RSSI dBm
            if 40 <= d[0] <= 140:
                if len(d) >= 4:
                    self.st["rsrp"] = -d[0]
                else:
                    self.st["rssi_dbm"] = -d[0]


PLMN_NAMES = {"26001": "Plus", "26002": "T-Mobile", "26003": "Orange",
              "26006": "Play", "26034": "T-Mobile"}

REG_AT = {1: 0, 2: 1, 3: 2, 4: 3, 5: 4, 6: 5}  # IPC status -> 3GPP <stat>


def act_3gpp(act):
    if act >= 0x20:
        return 7            # LTE
    if act in (0x05, 0x06, 0x07, 0x08, 0x09, 0x0A):
        return 2            # UMTS / HSPA
    return 0                # GSM


# ----------------------------------------------------------------- SMS ---
SMS_DB = os.path.join(HOME, "sms.json")
AT_STATE = os.path.join(HOME, "modemd-state.json")
AT_KEYS = ("cscs", "cnmi_mt", "creg", "cgreg", "cereg", "cmee", "cusd_n", "echo")
SMS_MAX = 50


class Sms:
    """Magazyn "ME" po stronie AP + tlumaczenie IPC SMS <-> AT (tryb PDU)."""

    def __init__(self, modem):
        import json
        self.json = json
        self.m = modem
        self.msgs = {}              # idx -> {"stat": 0..3, "pdu": hex z SMSC}
        try:
            for k, v in json.load(open(SMS_DB)).items():
                self.msgs[int(k)] = v
        except (OSError, ValueError):
            pass
        self.smsc = b""             # surowy SMSC (len + TOA + BCD) z SVC_CENTER_ADDR
        self.on_new = None          # callback(idx) -> +CMTI
        self.on_sent = None         # callback(ok, mr)
        modem.listeners.append(self.on_event)

    def save(self):
        fd = os.open(SMS_DB + ".tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            self.json.dump({str(k): v for k, v in self.msgs.items()}, f)
        os.replace(SMS_DB + ".tmp", SMS_DB)

    def store(self, pdu, stat=0):
        for i in range(1, SMS_MAX + 1):
            if i not in self.msgs:
                self.msgs[i] = {"stat": stat, "pdu": pdu.hex(), "t": int(time.time())}
                self.save()
                return i
        return None

    @staticmethod
    def tpdu_len(pdu):
        return len(pdu) - 1 - pdu[0]

    @staticmethod
    def valid_pdu(pdu):
        # SMSC len (0..11) + SMS-DELIVER (MTI=00) / STATUS-REPORT (MTI=10)
        if len(pdu) < 12 or pdu[0] > 11 or len(pdu) <= pdu[0] + 2:
            return False
        fo = pdu[1 + pdu[0]]
        return (fo & 0x03) in (0, 2)

    def parse_incoming(self, d):
        # libsamsung-ipc: msg_type u8, type u8, sim_index u16, id u8, length u8, PDU
        if len(d) >= 6 and len(d) >= 6 + d[5] and self.valid_pdu(d[6:6 + d[5]]):
            return d[1], d[4], d[6:6 + d[5]]
        # zapas: szukamy bajtu dlugosci, ktory konczy sie dokladnie na koncu ramki
        for off in range(1, min(len(d), 16)):
            n = d[off - 1]
            if off + n == len(d) and self.valid_pdu(d[off:]):
                return None, d[4] if len(d) > 4 else 0, d[off:]
        return None, None, None

    def on_event(self, ev, val):
        if ev != "sms":
            return
        code, typ, mseq, aseq, d = val
        if code == 0x0402:                          # SMS_INCOMING_MSG
            kind, mid, pdu = self.parse_incoming(d)
            if pdu is None:
                log("SMS: nie rozpoznano ramki INCOMING (%dB)" % len(d))
                return
            idx = self.store(pdu)
            log("SMS: odebrano -> idx=%s (tpdu %dB, typ=%s id=%s)"
                % (idx, self.tpdu_len(pdu), kind, mid))
            # potwierdzenie do sieci: type=STATUS_REPORT(2), ack=0, id, 0
            ack = 0x0000 if idx else 0x00D3          # D3 = memory capacity exceeded
            self.m.send(0x0406, EXEC, struct.pack("<BHBB", 0x02, ack, mid or 0, 0))
            if idx and self.on_new:
                self.on_new(idx)
        elif code == 0x040A and typ == RESP and d:  # SMS_SVC_CENTER_ADDR
            self.smsc = d
            log("SMS: SMSC %dB" % len(d))
        elif code == 0x0401 and typ == RESP and self.on_sent:   # SMS_SEND_MSG
            ack = struct.unpack_from("<H", d, 1)[0] if len(d) >= 3 else 0xFFFF
            mr = d[3] if len(d) > 3 else 0
            self.on_sent(ack == 0, mr)
            self.on_sent = None

    def smsc_bytes(self):
        """SMSC jako bajty adresu (len,TOA,BCD) - z odpowiedzi 040A."""
        s = self.smsc
        for off in range(0, min(4, len(s))):
            n = s[off]
            if 2 <= n <= 11 and off + 1 + n <= len(s) and s[off + 1] in (0x81, 0x91, 0xA1):
                return s[off:off + 1 + n]
        return b""

    def smsc_text(self):
        b = self.smsc_bytes()
        if not b:
            return None
        digits = "".join(str(n) for x in b[2:] for n in (x & 0xF, x >> 4) if n <= 9)
        return ("+" if b[1] == 0x91 else "") + digits, b[1]

    def send_pdu(self, pdu, done):
        smsc_len = pdu[0]
        tpdu = pdu[1 + smsc_len:]
        smsc = pdu[:1 + smsc_len] if smsc_len else (self.smsc_bytes() or b"\x00")
        body = smsc + tpdu
        hdr = struct.pack("<BBB", 0x02, 0x01, len(body))   # OUTGOING, SINGLE
        self.on_sent = done

        def res(kind, val):
            if kind == "res" and val != 0x8000:
                log("SMS: wysylka odrzucona res=0x%04x" % val)
                if self.on_sent:
                    self.on_sent(False, 0)
                    self.on_sent = None
        self.m.send(0x0401, EXEC, hdr + body, res)


# ---------------------------------------------------------------- USSD ---
def gsm7_pack(s):
    bits = n = 0
    out = bytearray()
    for ch in s.encode("ascii", "replace"):
        bits |= (ch & 0x7F) << n
        n += 7
        while n >= 8:
            out.append(bits & 0xFF)
            bits >>= 8
            n -= 8
    if n:
        out.append(bits & 0xFF)
    return bytes(out)


def gsm7_unpack(b):
    bits = n = 0
    out = []
    for x in b:
        bits |= x << n
        n += 8
        while n >= 7:
            out.append(bits & 0x7F)
            bits >>= 7
            n -= 7
    # podstawowe mapowanie GSM 03.38 dla znakow spoza ASCII
    tab = {0: "@", 2: "$", 0x11: "_", 0x1B: "", 0x0D: "\r"}
    s = "".join(tab.get(c, chr(c)) for c in out)
    return s.rstrip("\r@")


def ussd_decode(dcs, data):
    if dcs & 0x0C == 0x08 or dcs in (0x48, 0x11):
        return data.decode("utf-16-be", "replace")
    if dcs & 0x0C == 0x04:
        return data.decode("latin1")
    return gsm7_unpack(data)



# ---------------------------------------------------------------- DANE ---
class Data:
    """Bearer LTE po IPC (0x0D01/0x0D04/0x0D09/0x0D10) wystawiony jak modem
    Ericsson MBM (*ENAP / *E2NAP / *E2IPCFG), zeby ModemManager sam
    skonfigurowal rmnet0 (cid N -> rmnet(N-1), statyczny IP)."""

    def __init__(self, modem):
        self.m = modem
        self.ctx = {}            # cid -> {"type": "IP", "apn": str}
        self.ip = {}             # cid -> (ip, dns1, dns2)
        self.active = None       # cid aktywny (lub w trakcie)
        self.urc = None
        modem.listeners.append(self.on_event)

    @staticmethod
    def ip_s(b):
        return ".".join(str(x) for x in b)

    def on_event(self, ev, val):
        if ev != "gprs":
            return
        code, typ, d = val
        if code == 0x0D09 and len(d) >= 18:          # IP_CONFIGURATION
            cid = d[0]
            ip = self.ip_s(d[3:7])
            dns = [self.ip_s(d[7:11]), self.ip_s(d[11:15])]
            self.ip[cid] = (ip, dns)
            log("DANE: cid %d IP %s" % (cid, ip))
            if cid == self.active and self.urc:
                self.urc("*E2NAP: 1")
        elif code == 0x0D10 and len(d) >= 3:          # GPRS_CALL_STATUS
            cid, state, cause = d[0], d[1], d[2]
            log("DANE: cid %d stan %d przyczyna 0x%02x" % (cid, state, cause))
            if cid == self.active and state != 1:
                self.ip.pop(cid, None)
                self.active = None
                if self.urc:
                    self.urc("*E2NAP: 0")

    def connected(self):
        return self.active is not None and self.active in self.ip

    def enap_on(self, cid, done):
        c = self.ctx.get(cid, {"type": "IP", "apn": "plus"})
        apn = c["apn"].encode()[:100]
        ptype = 2                                     # IPv4 (inne wymagaja testow)
        define = bytes([1, cid, ptype]) + apn.ljust(139, b"\0")
        act = bytes([1, cid, 0, 0, 0, 0]).ljust(241, b"\0")
        self.active = cid
        self.ip.pop(cid, None)

        def r2(kind, val):
            done(kind == "res" and val == 0x8000)
            if not (kind == "res" and val == 0x8000):
                self.active = None

        def r1(kind, val):
            if kind == "res" and val == 0x8000:
                self.m.send(0x0D04, SET, act, r2)
            else:
                self.active = None
                done(False)
        self.m.send(0x0D01, SET, define, r1)

    def enap_off(self, done):
        cid = self.active
        if cid is None:
            done(True)
            if self.urc:
                self.urc("*E2NAP: 0")
            return
        deact = bytes([0, cid, 0, 0, 0, 0]).ljust(241, b"\0")

        def r(kind, val):
            self.active = None
            self.ip.pop(cid, None)
            done(True)
            if self.urc:
                self.urc("*E2NAP: 0")
        self.m.send(0x0D04, SET, deact, r)

    def e2ipcfg(self):
        if not self.connected():
            return None
        ip, dns = self.ip[self.active]
        o = [int(x) for x in ip.split(".")]
        gw = "%d.%d.%d.%d" % (o[0], o[1], o[2], o[3] ^ 1)   # p2p: dowolny adres z /28
        parts = '(1,"%s")(2,"%s")' % (ip, gw) + "".join('(3,"%s")' % x for x in dns if x != "0.0.0.0")
        return "*E2IPCFG: " + parts


# --------------------------------------------------------------- CALLS ---
# CALL_STATUS (0x0205): u16 typ, u8 id, u8 stan, u8 ?, u8 przyczyna
CS_DIALING, CS_ACTIVE, CS_RELEASED, CS_CONNECTING = 1, 3, 4, 5


class Calls:
    """Stan rozmow wg zgloszen modemu (CALL_STATUS / CALL_INCOMING / CALL_LIST)."""

    def __init__(self, modem):
        self.m = modem
        self.calls = {}             # id_at -> {"dir":0/1, "stat":0..5, "num":str}
        self.urc = None             # callback(tekst) -> URC do AT
        self.last_ring = 0
        self.pending_num = ""
        modem.call_hook = self.on_ipc

    @staticmethod
    def at_id(ipc_id):
        return (ipc_id & 0x7F) + 1

    def parse_list(self, d):
        out = []
        if not d:
            return out
        cnt, p = d[0], 1
        for _ in range(cnt):
            if p + 8 > len(d):
                break
            typ = d[p] | d[p + 1] << 8
            cid, direc, state, mpty, nlen = d[p + 2], d[p + 3], d[p + 4], d[p + 5], d[p + 6]
            num = d[p + 8:p + 8 + nlen].decode("ascii", "replace").strip("\0")
            out.append((cid, direc, state, mpty, num, typ))
            q = p + 8 + nlen
            try:                    # dwa napisy (dlugosc, 1 B, tekst), 2 B, 1 B
                for _s in range(2):
                    q += 2 + d[q]
                q += 3
            except IndexError:
                break
            p = q
        return out

    def refresh_list(self):
        self.m.send(0x0206, GET, b"")

    def on_ipc(self, code, typ, d):
        if code == 0x0205 and len(d) >= 4:          # CALL_STATUS
            cid, st = self.at_id(d[2]), d[3]
            cause = d[5] if len(d) > 5 else 0
            log("CALL status id=%d stan=%d przyczyna=%d" % (cid, st, cause))
            if cid not in self.calls and st != CS_RELEASED:
                self.calls[cid] = {"dir": 0, "stat": 2, "num": self.pending_num}
                self.pending_num = ""
            c = self.calls.get(cid, {})
            if st == CS_DIALING:
                c["stat"] = 2
            elif st == CS_CONNECTING:
                if c.get("dir") == 0:
                    c["stat"] = 3
            elif st == CS_ACTIVE:
                c["stat"] = 0
            elif st == CS_RELEASED:
                self.calls.pop(cid, None)
                if self.urc:
                    self.urc("NO CARRIER" if cause != 17 else "BUSY")
            self.refresh_list()
        elif code == 0x0202:                        # CALL_INCOMING
            log("CALL incoming %s" % d.hex())
            cid = self.at_id(d[2]) if len(d) >= 3 else 1
            self.calls[cid] = {"dir": 1, "stat": 4, "num": ""}
            self.refresh_list()
            self.ring()
        elif code == 0x0206 and typ == RESP:        # CALL_LIST
            lst = self.parse_list(d)
            log("CALL lista %d wpisow" % len(lst))
            seen = set()
            for cid, direc, state, mpty, num, t in lst:
                i = self.at_id(cid)
                seen.add(i)
                c = self.calls.setdefault(i, {"dir": 1 if direc else 0, "stat": 2, "num": ""})
                if num:
                    new = not c["num"]
                    c["num"] = num
                    if new and c["stat"] == 4:
                        self.ring()

    def ring(self):
        inc = [c for c in self.calls.values() if c["stat"] == 4]
        if not inc or not self.urc:
            return
        self.last_ring = time.time()
        self.urc("RING")
        if inc[0]["num"]:
            n = inc[0]["num"]
            self.urc('+CLIP: "%s",%d' % (n, 145 if n.startswith("+") else 129))

    def tick(self):
        if time.time() - self.last_ring > 3:
            self.ring()

    def urc_out(self, s):
        if self.urc:
            self.urc(s)

    def clcc(self):
        lines = []
        for i in sorted(self.calls):
            c = self.calls[i]
            n = c["num"]
            lines.append('+CLCC: %d,%d,%d,0,0,"%s",%d'
                         % (i, c["dir"], c["stat"], n, 145 if n.startswith("+") else 129))
        return lines

    def dial(self, num, done):
        self.pending_num = num
        n = num.encode()
        data = (struct.pack("<H", 0x0100) + bytes([0, len(n), 0x11 if n[:1] == b"+" else 0x21])
                + n.ljust(86, b"\0") + b"\0")

        def res(kind, val):
            done(kind == "res" and val == 0x8000)
        self.m.send(0x0201, EXEC, data, res)

    def simple(self, code, done):
        def res(kind, val):
            done(kind == "res" and val == 0x8000)
        self.m.send(code, EXEC, b"", res)


# ------------------------------------------------------------------ AT ---
class AtServer:
    def __init__(self, modem):
        self.m = modem
        self.fd = os.open("/dev/sipc-at", os.O_RDWR | os.O_NONBLOCK)
        self.buf = b""
        self.echo = False
        self.creg = self.cgreg = self.cereg = 0
        self.cmee = 1
        # domyslnie 1: po restarcie demona MM nie powtarza AT+CNMI, a ma dostac +CMTI
        self.cnmi_mt = 1
        self.cmgs = None            # bufor PDU w trakcie AT+CMGS
        self.sms = None
        self.calls = None
        self.data = None
        self.cscs = "GSM"
        self.cusd_n = 0
        self.ussd_session = False
        self.load_state()
        modem.listeners.append(self.on_event)

    def at_state(self):
        return {k: getattr(self, k) for k in AT_KEYS}

    def load_state(self):
        import json
        try:
            st = json.load(open(AT_STATE))
            for k in AT_KEYS:
                if k in st:
                    setattr(self, k, st[k])
            log("AT: wczytano stan %s" % st)
        except (OSError, ValueError):
            pass
        self._saved = self.at_state()

    def save_state(self):
        import json
        cur = self.at_state()
        if cur != getattr(self, "_saved", None):
            tmp = AT_STATE + ".tmp"
            with open(tmp, "w") as f:
                json.dump(cur, f)
            os.replace(tmp, AT_STATE)
            self._saved = cur

    def cs_encode(self, s):
        return s.encode("utf-16-be").hex().upper() if self.cscs == "UCS2" else s.replace('"', "'")

    def cs_decode(self, s):
        # Po restarcie demona MM moze dalej uzywac UCS2 (ustawil CSCS wczesniej).
        if self.cscs != "UCS2" and re.fullmatch(r"(?:[0-9A-Fa-f]{4})+", s or ""):
            try:
                t = bytes.fromhex(s).decode("utf-16-be")
                if re.fullmatch(r"[0-9A-Za-z*#+ ]+", t):
                    log("CSCS: wykryto UCS2 od klienta")
                    self.cscs = "UCS2"
                    return t
            except ValueError:
                pass
        if self.cscs == "UCS2":
            try:
                return bytes.fromhex(s).decode("utf-16-be")
            except ValueError:
                return s
        return s

    def cusd(self, args):
        m = re.match(r'\s*(\d)\s*(?:,\s*"([^"]*)"\s*(?:,\s*(\d+))?)?', args)
        if not m:
            return self.err()
        n = int(m.group(1))
        if n == 2:
            self.ussd_session = False
            self.cusd_n = 0
            return self.ok()
        self.cusd_n = n
        if m.group(2) is None:
            return self.ok()
        text = self.cs_decode(m.group(2))
        if not re.fullmatch(r"[0-9A-Za-z*#+ ]{1,160}", text):
            return self.err()
        p = gsm7_pack(text)
        state = 2 if self.ussd_session else 1
        data = (bytes([state, 0x0F, len(p)]) + p).ljust(185, b"\0")
        log("USSD -> stan=%d (%d znakow)" % (state, len(text)))

        def res(kind, val, self=self):
            if kind == "res" and val == 0x8000:
                self.ok()
            else:
                log("USSD odrzucone res=0x%04x" % val)
                self.out("\r\n+CME ERROR: 100\r\n")
        self.m.send(0x0C08, EXEC, data, res)

    def on_ussd(self, d):
        state, dcs, ln = d[0], d[1], d[2]
        txt = ussd_decode(dcs, d[3:3 + ln]) if ln else ""
        mode = {1: 0, 2: 1, 3: 2}.get(state, 4)
        self.ussd_session = (mode == 1)
        log("USSD <- stan=%d dcs=0x%02x %d znakow" % (state, dcs, len(txt)))
        if mode == 4 and not txt:
            self.out("\r\n+CUSD: 4\r\n")
        else:
            self.out('\r\n+CUSD: %d,"%s",15\r\n' % (mode, self.cs_encode(txt)))

    def attach_sms(self, sms):
        self.sms = sms
        sms.on_new = lambda idx: self.cnmi_mt and self.out('\r\n+CMTI: "ME",%d\r\n' % idx)

    def cms_err(self, n=500):
        self.out("\r\n+CMS ERROR: %d\r\n" % n)

    def sms_cmd(self, c):
        s = self.sms
        if c == "+CMGF=?":
            return self.ok(["+CMGF: (0)"])
        if c == "+CMGF?":
            return self.ok(["+CMGF: 0"])
        if c.startswith("+CMGF="):
            return self.ok() if c[6:] == "0" else self.err()
        if c == "+CSMS=?":
            return self.ok(["+CSMS: (0)"])
        if c == "+CSMS?":
            return self.ok(["+CSMS: 0,1,1,1"])
        if c.startswith("+CSMS="):
            return self.ok(["+CSMS: 1,1,1"])
        if c == "+CNMI=?":
            return self.ok(["+CNMI: (0-2),(0-1),(0),(0),(0)"])
        if c == "+CNMI?":
            return self.ok(["+CNMI: 2,%d,0,0,0" % self.cnmi_mt])
        if c.startswith("+CNMI="):
            p = c[6:].split(",")
            self.cnmi_mt = 1 if len(p) > 1 and p[1] in ("1", "2", "3") else 0
            return self.ok()
        n = len(s.msgs)
        mem = '%d,%d' % (n, SMS_MAX)
        if c == "+CPMS=?":
            return self.ok(['+CPMS: ("ME"),("ME"),("ME")'])
        if c == "+CPMS?":
            return self.ok(['+CPMS: "ME",%s,"ME",%s,"ME",%s' % (mem, mem, mem)])
        if c.startswith("+CPMS="):
            if any(x.strip('"') not in ("ME", "MT", "SM") for x in c[6:].split(",")):
                return self.cms_err(302)
            return self.ok(["+CPMS: %s,%s,%s" % (mem, mem, mem)])
        if c.startswith("+CMGL"):
            arg = c[6:] if c.startswith("+CMGL=") else "4"
            if arg == "?":
                return self.ok(["+CMGL: (0-4)"])
            want = int(arg) if arg.isdigit() else 4
            lines = []
            for i in sorted(s.msgs):
                m = s.msgs[i]
                if want == 4 or m["stat"] == want:
                    pdu = bytes.fromhex(m["pdu"])
                    lines.append("+CMGL: %d,%d,,%d\r\n%s" % (i, m["stat"], s.tpdu_len(pdu), m["pdu"].upper()))
                    if m["stat"] == 0:
                        m["stat"] = 1
            s.save()
            return self.ok(lines)
        if c.startswith("+CMGR="):
            i = int(c[6:] or 0)
            m = s.msgs.get(i)
            if not m:
                return self.cms_err(321)
            pdu = bytes.fromhex(m["pdu"])
            st = m["stat"]
            if st == 0:
                m["stat"] = 1
                s.save()
            return self.ok(["+CMGR: %d,,%d\r\n%s" % (st, s.tpdu_len(pdu), m["pdu"].upper())])
        if c == "+CMGD=?":
            return self.ok(["+CMGD: (%s),(0-4)" % ",".join(str(i) for i in sorted(s.msgs))])
        if c.startswith("+CMGD="):
            p = c[6:].split(",")
            flag = int(p[1]) if len(p) > 1 and p[1].isdigit() else 0
            if flag == 0:
                s.msgs.pop(int(p[0] or 0), None)
            else:
                keep = {1: (0, 2, 3), 2: (0, 3), 3: (0,), 4: ()}.get(flag, ())
                s.msgs = {k: v for k, v in s.msgs.items() if v["stat"] in keep}
            s.save()
            return self.ok()
        if c == "+CSCA?":
            t = s.smsc_text()
            return self.ok(['+CSCA: "%s",%d' % t]) if t else self.cms_err(330)
        if c.startswith("+CSCA="):
            return self.ok()
        if c.startswith("+CMGS="):
            self.cmgs = (int(c[6:] or 0), b"")
            self.out("\r\n> ")
            return True
        return "NO"

    def out(self, s):
        if any(k in s for k in ("COPS", "CUSD", "CMTI", "RING", "CLIP", "NO CARRIER", "E2NAP", "E2IPCFG", "ENAP")):
            log("AT -> %s" % s.strip().replace("\r\n", " | "))
        os.write(self.fd, s.encode())

    def ok(self, lines=()):
        self.out("".join("\r\n%s\r\n" % l for l in lines) + "\r\nOK\r\n")

    def err(self):
        self.out("\r\n+CME ERROR: 3\r\n" if self.cmee else "\r\nERROR\r\n")

    def reg_line(self, cmd, n, urc=False):
        st = self.m.st
        stat = REG_AT.get(st["reg"], 4)
        if urc:
            return "%s: %d" % (cmd, stat)
        return "%s: %d,%d" % (cmd, n, stat)

    def on_event(self, ev, val=None):
        if ev == "ussd":
            return self.on_ussd(val)
        if ev == "reg":
            for cmd, n in (("+CREG", self.creg), ("+CGREG", self.cgreg),
                           ("+CEREG", self.cereg)):
                if n:
                    self.out("\r\n%s\r\n" % self.reg_line(cmd, n, urc=True))

    def finish_cmgs(self, raw):
        want, _ = self.cmgs
        self.cmgs = None
        try:
            pdu = bytes.fromhex(raw.decode("ascii").strip())
        except ValueError:
            return self.cms_err(304)
        if len(pdu) < 2 or self.sms.tpdu_len(pdu) != want:
            log("CMGS: dlugosc %d != %d" % (self.sms.tpdu_len(pdu) if pdu else -1, want))
            return self.cms_err(304)

        def done(ok, mr, self=self):
            if ok:
                self.ok(["+CMGS: %d" % mr])
            else:
                self.cms_err(500)
        log("CMGS: wysylam tpdu %dB" % want)
        self.sms.send_pdu(pdu, done)

    def feed(self, data):
        if self.cmgs is not None:
            want, acc = self.cmgs
            acc += data
            if b"\x1b" in acc:              # ESC = anuluj
                self.cmgs = None
                self.buf = acc.split(b"\x1b", 1)[1]
                return self.ok()
            if b"\x1a" not in acc:
                self.cmgs = (want, acc)
                return
            raw, rest = acc.split(b"\x1a", 1)
            self.cmgs = (want, b"")
            self.finish_cmgs(raw)
            data, self.buf = rest, b""
        self.buf += data
        while True:
            i = min([x for x in (self.buf.find(b"\r"), self.buf.find(b"\n")) if x >= 0],
                    default=-1)
            if i < 0:
                break
            line, self.buf = self.buf[:i], self.buf[i + 1:]
            line = line.strip().decode("ascii", "replace")
            if not line:
                continue
            if self.echo:
                self.out(line + "\r")
            self.handle(line)
            self.save_state()
            if self.cmgs is not None:       # reszta bufora to juz PDU
                rest, self.buf = self.buf.lstrip(b"\r\n"), b""
                if rest:
                    self.feed(rest)
                return

    def handle(self, line):
        log("AT <- %s" % line)
        u = line.upper()
        if not u.startswith("AT"):
            return self.err()
        c = u[2:]
        st = self.m.st
        if c in ("", "Z", "&F", "V1", "Q0", "X4", "&C1", "&D2", "S0=0", "+CMEE=0"):
            if c == "+CMEE=0":
                self.cmee = 0
            return self.ok()
        dt = self.data
        if c in ("*EMRDY?",):
            return self.ok(["*EMRDY: 1"])
        if c in ("*E2NAP=1", "*E2NAP=0", "*ERINFO=1", "*ERINFO=0", "*EPEE=0", "*EIAD=0",
                 "*E2RESET", "+CGSMS=3", "+CR=0", "+CRC=0", "+CMER=0") or c.startswith("*EIAAUW="):
            return self.ok()
        if c == "*EPIN?":
            return self.ok(["*EPIN: 3, 10, 3, 10"])
        if c == "+CFUN=?":
            return self.ok(["+CFUN: (0,1,4),(0)"])
        if c == "+CGDCONT=?":
            return self.ok(['+CGDCONT: (1-8),"IP",,,(0),(0)'])
        if c == "+CGDCONT?":
            return self.ok(['+CGDCONT: %d,"%s","%s","",0,0' % (k, v["type"], v["apn"])
                            for k, v in sorted(dt.ctx.items())] if dt else [])
        if dt and c.startswith("+CGDCONT="):
            m = re.match(r'\+CGDCONT=(\d+)(?:,"([^"]*)"(?:,"([^"]*)")?)?', line[2:], re.I)
            if not m:
                return self.err()
            cid = int(m.group(1))
            if m.group(2) is None:
                dt.ctx.pop(cid, None)
            else:
                dt.ctx[cid] = {"type": m.group(2).upper() or "IP", "apn": m.group(3) or ""}
            log("DANE: CGDCONT cid %d -> %s" % (cid, dt.ctx.get(cid)))
            return self.ok()
        if dt and c.startswith("*ENAP="):
            p = c[6:].split(",")
            if p[0] == "1":
                cid = int(p[1]) if len(p) > 1 and p[1].isdigit() else 1
                if not 1 <= cid <= 8:
                    return self.err()
                log("DANE: *ENAP=1 cid %d" % cid)
                return dt.enap_on(cid, lambda ok: self.ok() if ok else self.err())
            return dt.enap_off(lambda ok: self.ok())
        if dt and c == "*ENAP?":
            return self.ok(["*ENAP: %d" % (1 if dt.connected() else (2 if dt.active else 0))])
        if dt and c == "*E2IPCFG?":
            r = dt.e2ipcfg()
            return self.ok([r]) if r else self.err()
        if c in ("+CGATT?",):
            return self.ok(["+CGATT: 1"])
        if c.startswith("+CGATT="):
            return self.ok()
        cl = self.calls
        if cl and c.startswith("D") and len(c) > 1:
            num = c[1:].rstrip(";").strip()
            if not re.fullmatch(r"\+?[0-9*#]{1,40}", num):
                return self.err()
            log("AT: wybieram numer (%d cyfr)" % len(num))
            return cl.dial(num, lambda ok: self.ok() if ok else self.out("\r\nNO CARRIER\r\n"))
        if cl and c == "A":
            if not any(x["stat"] == 4 for x in cl.calls.values()):
                return self.err()
            return cl.simple(0x0204, lambda ok: self.ok() if ok else self.err())
        if cl and c in ("H", "H0", "+CHUP"):
            if not cl.calls:
                return self.ok()
            return cl.simple(0x0203, lambda ok: self.ok())
        if cl and c == "+CLCC":
            return self.ok(cl.clcc())
        if c in ("+CLCC=?", "+CHUP=?", "+CLIP=?", "+CRC=?", "+CVHU=?"):
            return self.ok()
        if c.startswith(("+CLIP=", "+CRC=", "+CVHU=", "+COLP=", "+CCWA=", "+CSSN=")):
            return self.ok()
        if c == "+CLIP?":
            return self.ok(["+CLIP: 1,1"])
        if c.startswith("E"):
            self.echo = c.endswith("1")
            return self.ok()
        if c.startswith("+CMEE="):
            self.cmee = int(c[6:] or 0)
            return self.ok()
        if c in ("I", "+GMI", "+CGMI"):
            return self.ok(["SAMSUNG"] if c != "I" else ["SAMSUNG S5000AP (Galaxy S10)"])
        if c in ("+GMM", "+CGMM"):
            return self.ok(["S5000AP"])
        if c in ("+GMR", "+CGMR"):
            return self.ok(["G973F"])
        if c in ("+GSN", "+CGSN", "+CGSN=1"):
            return self.ok([st["imei"]]) if st["imei"] else self.err()
        if c == "+GCAP":
            return self.ok(["+GCAP: +CGSM"])
        if c == "+CIMI":
            return self.ok([st["imsi"]]) if st["imsi"] else self.err()
        if c == "+CPIN?":
            return self.ok(["+CPIN: %s" % st["sim"]])
        if c == "+CFUN?":
            return self.ok(["+CFUN: %d" % (1 if st["power"] == 2 else 4)])
        if c.startswith("+CFUN="):
            want = c[6:].split(",")[0]
            state = b"\x02\x02" if want == "1" else b"\x01\x00"

            def done(kind, val, self=self):
                # IPC_GEN_PHONE_RES_CODE_SUCCESS = 0x8000
                self.ok() if kind == "res" and val == 0x8000 else self.err()
            return self.m.send(0x0107, EXEC, state, done)
        for cmd in ("+CREG", "+CGREG", "+CEREG"):
            if c == cmd + "?":
                n = {"+CREG": self.creg, "+CGREG": self.cgreg, "+CEREG": self.cereg}[cmd]
                return self.ok([self.reg_line(cmd, n)])
            if c.startswith(cmd + "="):
                if c.endswith("?"):
                    return self.ok(["%s: (0-2)" % cmd])
                v = int(c[len(cmd) + 1:] or 0)
                setattr(self, cmd[1:].lower(), min(v, 1))
                return self.ok()
        if c == "+COPS?":
            if st["reg"] in (2, 6) and st["plmn"]:
                fmt = getattr(self, "cops_fmt", 2)
                name = st["name"] or PLMN_NAMES.get(st["plmn"], "")
                val = name if fmt in (0, 1) and name else st["plmn"]
                if val == st["plmn"]:
                    fmt = 2
                return self.ok(['+COPS: 0,%d,"%s",%d' % (fmt, val, act_3gpp(st["act"]))])
            return self.ok(["+COPS: 0"])
        if c.startswith("+COPS="):
            parts = c[6:].split(",")
            if parts[0] == "3" and len(parts) > 1 and parts[1].isdigit():
                self.cops_fmt = int(parts[1])
            return self.ok()
        if c == "+CSQ":
            # Kreski jak w Androidzie (z modemu); CSQ 0..30 -> MM liczy procent z /31.
            r = st.get("rsrp")
            if r is not None:
                # progi Androida dla LTE RSRP -> poziom 0..4 -> CSQ 0..31
                lvl = sum(r >= t for t in (-115, -105, -95, -85))
                v = (2, 9, 16, 23, 31)[lvl]
            else:
                d = st["rssi_dbm"]
                v = 99 if d is None else max(0, min(31, (d + 113) // 2))
            return self.ok(["+CSQ: %d,99" % v])
        if self.sms and (c.startswith("+CMG") or c.startswith("+CPMS") or
                         c.startswith("+CNMI") or c.startswith("+CSMS") or
                         c.startswith("+CSCA")):
            if self.sms_cmd(c) != "NO":
                return
        if c == "+CNUM":
            return self.ok()
        if c == "+CSCS=?":
            return self.ok(['+CSCS: ("IRA","GSM","UCS2")'])
        if c == "+CSCS?":
            return self.ok(['+CSCS: "%s"' % self.cscs])
        if c.startswith("+CSCS="):
            v = c[6:].strip('"')
            if v not in ("IRA", "GSM", "UCS2"):
                return self.err()
            self.cscs = v
            return self.ok()
        if c == "+CUSD=?":
            return self.ok(["+CUSD: (0-2)"])
        if c == "+CUSD?":
            return self.ok(["+CUSD: %d" % self.cusd_n])
        if c.startswith("+CUSD="):
            return self.cusd(line[2:][6:])
        if c == "+WS46=?":
            return self.ok(["+WS46: (12,22,28,29,30,31)"])
        if c == "+WS46?":
            return self.ok(["+WS46: 30"])
        log("AT nieobslugiwane: %s" % line)
        return self.err()


# ---------------------------------------------------------------- main ---
def main():
    rfs = os.open("/dev/umts_rfs0", os.O_RDWR | os.O_NONBLOCK)
    modem = Modem()
    at = AtServer(modem)
    sms = Sms(modem)
    at.attach_sms(sms)
    calls = Calls(modem)
    at.calls = calls
    data = Data(modem)
    at.data = data
    data.urc = lambda s: at.out("\r\n%s\r\n" % s)
    calls.urc = lambda s: at.out("\r\n%s\r\n" % s)
    ctl_path = os.path.join(HOME, "modemd.ctl")
    try:
        os.unlink(ctl_path)
    except OSError:
        pass
    os.mkfifo(ctl_path, 0o600)
    ctl = os.open(ctl_path, os.O_RDWR | os.O_NONBLOCK)
    TYPES = {"exec": EXEC, "get": GET, "set": SET, "cfrm": CFRM, "event": EVENT}
    raw = {n: open(os.path.join(RAW, n + ".bin"), "ab", buffering=0)
           for n in ("umts_ipc0", "umts_rfs0")}
    log("start (sandbox=%s)" % SB)

    def refresh():
        def sn(kind, d):
            if kind == "data" and len(d) > 2:
                s = d[2:2 + d[1]].decode("ascii", "replace")
                modem.st["imei"] = "".join(ch for ch in s if ch.isdigit())[:15]
        modem.send(0x0A03, GET, b"\x01", sn)

        def imsi(kind, d):
            if kind == "data" and len(d) > 1:
                modem.st["imsi"] = "".join(ch for ch in d[1:1 + d[0]].decode("ascii", "replace")
                                           if ch.isdigit())
        modem.send(0x0A02, GET, b"", imsi)
        modem.send(0x040A, GET, b"", None)          # SMS_SVC_CENTER_ADDR
        poll_net()

    def poll_net():
        modem.send(0x0107, GET, b"", None)          # PWR_PHONE_STATE
        modem.send(0x0805, GET, b"\xff\x01", None)  # NET_REGIST (act any, domain CS)
        modem.send(0x0805, GET, b"\xff\x03", None)  # NET_REGIST (domain PS)
        modem.send(0x0803, GET, b"", None)          # NET_CURRENT_PLMN
        modem.send(0x0706, GET, b"", None)          # DISP_RSSI_INFO
        if not modem.st["name"]:
            modem.send(0x080C, GET, b"", None)      # NET_IDENTITY

    p = select.poll()
    for fd in (rfs, modem.fd, at.fd, ctl):
        p.register(fd, select.POLLIN)
    rbuf = b""
    last_refresh = 0
    while True:
        if time.time() - last_refresh > 60 or (not modem.st["imei"] and
                                               time.time() - last_refresh > 15):
            last_refresh = time.time()
            try:
                refresh() if not modem.st["imei"] else poll_net()
            except OSError as e:
                log("refresh: %s" % e)
        calls.tick()
        for fd, _ in p.poll(1000):
            while True:
                try:
                    b = os.read(fd, 65536)
                except BlockingIOError:
                    break
                if not b:
                    break
                if fd == at.fd:
                    at.feed(b)
                    continue
                if fd == ctl:               # "0407 cfrm [hex]" - testy recznie
                    for ln in b.decode("ascii", "replace").splitlines():
                        p_ = ln.split()
                        try:
                            modem.send(int(p_[0], 16), TYPES[p_[1].lower()],
                                       bytes.fromhex(p_[2]) if len(p_) > 2 else b"")
                        except (IndexError, KeyError, ValueError, OSError) as e:
                            log("ctl: zla linia %r (%s)" % (ln, e))
                    continue
                stamp = struct.pack("<dI", time.time(), len(b))
                if fd == modem.fd:
                    raw["umts_ipc0"].write(stamp + b)
                    if len(b) >= 7:
                        log("IPC <- %04x typ=%d %dB" % (b[4] << 8 | b[5], b[6], len(b)))
                    modem.on_msg(b)
                    continue
                raw["umts_rfs0"].write(stamp + b)
                rbuf += b
            while len(rbuf) >= 6:
                ln, = struct.unpack_from("<I", rbuf, 0)
                if ln < 6 or ln > 4 * 1024 * 1024:
                    log("RFS zla dlugosc %d - porzucam" % ln)
                    rbuf = b""
                    break
                if len(rbuf) < ln:
                    break
                msg, rbuf = rbuf[:ln], rbuf[ln:]
                h = RFS.get(msg[4])
                if not h:
                    log("RFS cmd=0x%02x nieobslugiwane: %s" % (msg[4], msg[:32].hex()))
                    continue
                os.write(rfs, h(msg, msg[5]))


if __name__ == "__main__":
    main()
