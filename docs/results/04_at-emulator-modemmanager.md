# 04 – Emulator AT → ModemManager (2026-12-21)

## Wynik
ModemManager 1.25.95 widzi modem: `[SAMSUNG] S5000AP`, state **registered**, registration **home**,
operator **26001 / Plus**, signal ~54–58 %, packet service **attached**.
`mmcli --disable/--enable` działa (CFUN=4/1 → IPC PWR_PHONE_STATE), po enable ponowna rejestracja.

## Elementy
- `s5000ap-attty.ko` (r29): `/dev/ttySIPC0` (dla MM) <-> `/dev/sipc-at` (dla demona).
- `cp/cp-modemd.py` (zastępuje `cp-rfsd.py`): RFS w sandboxie + klient IPC (ipc0) + serwer AT.
  - Polling co 60 s: PWR_PHONE_STATE, NET_REGIST (CS/PS), NET_CURRENT_PLMN, DISP_RSSI_INFO (GET działa, 1 B = -dBm).
  - NET_IDENTITY GET – modem nie odpowiada; nazwa z NOTI przy radio-on, zapas: tabela PLMN PL.
  - GEN_PHONE_RES sukces = 0x8000.
- udev: `/etc/udev/rules.d/78-s5000ap-mm.rules` (ID_MM_DEVICE_PROCESS, AT_PRIMARY, PHYSDEV_UID=s5000ap).

## Uruchamianie (ręcznie, bez autostartu)
1. `cp-boot.sh` / `cp-restart.sh` z działającym `cpmodemd` (demon musi trzymać rfs0/ipc0 przed startem CP).
   Start demona: `sudo systemd-run --unit=cpmodemd --collect python3 ~/cp/cp-modemd.py`
2. `sudo mmcli -S`. Po restarcie demona: `mmcli -m 0 --disable && --enable` (MM nie re-probuje portu).

## Otwarte
- `+CREG` bez LAC/CI/AcT → MM nie pokazuje "access tech".
- SMS (CMGS/CMGL/CMTI ↔ IPC SMS), połączenia (ATD/ATA/CLCC ↔ IPC CALL), audio, dane (rmnet/zerocopy).
- RFS CLOSE_FILE (0x06).
- MM: "could not load SIM identifier" (brak +CCID) – kosmetyka.
