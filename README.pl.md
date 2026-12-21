# Samsung Galaxy S10 (SM-G973F) – modem S5000AP na mainline Linux

English version: [README.md](README.md)

Eksperymentalny port modemu Shannon (S5000AP) w Exynos 9820 pod Nura (dawniej postmarketOS) / mainline
(jądro 7.4-rc). Bez kodu ani binariów Samsunga: protokoły odtworzone z zachowania modemu,
z publicznych źródeł jądra S10 i z libsamsung-ipc.

## Co działa
- Start CP (bootloader UDL, SBD, PIF_INIT_DONE / INIT_END), restart CP bez restartu telefonu,
  zrzut stanu po awarii.
- RFS (NV, pliki EFS) obsługiwane **wyłącznie w kopii sandbox** – prawdziwa partycja EFS nie jest zapisywana.
- Samsung IPC: rejestracja w sieci (LTE), siła sygnału, SIM, IMEI.
- ModemManager przez emulowany port AT (`/dev/ttySIPC0`) – wtyczka `ericsson-mbm`:
  SMS (odbiór/wysyłka, PDU), USSD, sterowanie rozmowami (bez dźwięku), dane LTE na `rmnet0`
  (statyczny IP z modemu), integracja z NetworkManager / GNOME.

## Czego nie ma
- Dźwięku (wymaga sterownika ABOX – zob. `docs/results/07_audio-rozpoznanie.md`).
- Autostartu – wszystko uruchamiane ręcznie (`userspace/cp-modem.sh`).

## Struktura
| katalog | zawartość |
|---|---|
| `kernel/` | moduły: `s5000ap-cpif` (mailbox), `-shm` (pamięć), `-ctrl` (boot/SBD/debugfs), `-link` (SIPC5/SBD, pktproc, `rmnet0-7`), `-iodev` (`/dev/umts_*`), `-attty` (`ttySIPC0` ↔ `/dev/sipc-at`), fragment DT |
| `userspace/` | `cp-modemd.py` (RFS-sandbox + klient IPC + serwer AT), `cp-modem.sh` (start/stop/status), `cp-boot.sh`, reguła udev |
| `tools/re/` | narzędzia do analizy (capstone, ECT) |
| `tools/experiments/` | jednorazowe testy (PDP, pakiety, USSD, połączenia) |
| `pmaports/` | APKBUILD pakietu jądra z modułami (odniesienie) |
| `docs/` | plan, wyniki kolejnych etapów, notatki techniczne |

## Wymagane pliki (nie są w repozytorium)
Firmware modemu (obraz `radio` z własnego telefonu), `nv_data.bin` z własnej kopii EFS,
tablica zegarów z ECT bootloadera (`tools/re/mkclk.py`). Każdy musi wyciągnąć je ze swojego
urządzenia. Nie wysyłaj ich do repozytorium – zawierają dane identyfikujące urządzenie.

## Uwaga
Kod eksperymentalny. Błędne zapisy do rejestrów modemu potrafią zawiesić SoC
(warto mieć włączony watchdog). Moduły jądra: GPL-2.0.
