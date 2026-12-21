# 05 – Dane LTE: ścieżka sterowania i pierwsze testy pakietów (2026-12-21)

## Sterowanie (działa)
- Po attachu LTE modem ma domyślny bearer **cid 0x14 (20)**, APN od sieci `plus.mnc001.mcc260.gprs`.
- `0x0D01` SET DEFINE_PDP_CONTEXT (149 B): `[01][cid][typ: 2=IPv4][APN do ~100 B][zera]`.
- `0x0D04` SET PDP_CONTEXT (248 B): `[akcja 1=on/0=off][cid][flagi u32][user 100 B][pass …][…][auth @0xEE]`.
- APN `internet` na cid 1 → `0x0D10` stan 3 (off), przyczyna 0x41. **APN `plus` na cid 1 → aktywny**,
  modem dowiązuje go do domyślnego bearera, `0x0D09` NOTI z IP i DNS.
- `0x0D09` IP_CONFIGURATION (NOTI): `[cid][flagi][?][IPv4 4B][DNS1 4B][DNS2 4B]…`
  (przykład: 10.0.0.2, DNS 212.2.127.253 / 212.2.96.51). GET nieobsługiwany.
- Aktywacja istniejącego cid (np. 0x14) wymusza ponowne wysłanie `0x0D09`.
- `0x0D1D` (mobile data setting) i `0x0302` (data call established) → błąd 3, nie są potrzebne.
- RIL: ifname = `rmnet(cid-1)`; DT: rmnet0..7 = SIPC ch 10..17 → cid 1 = rmnet0 = ch 10.

## Pakiety (niejasne)
- debugfs `s5000ap_link/ps_tx` (bajt 0 = kanał SIPC, reszta = pakiet IP) i `ps_dump` (moduł link r30).
- UL: ramki SIPC5 `F8 0A len` przyjmowane przez CP zarówno w ringu id8 (ch10 hiprio), jak i id9 (ch11 normal) – `rp` rośnie.
- DL: **nic** – ani ring id8 DL, ani zerocopy id9 DL, ani pktproc (fore/rear=0).
  Testy: DNS do 212.2.96.51 i 8.8.8.8, ICMP, TCP SYN :80 do 1.1.1.1 i 212.2.96.51.
- Najbardziej prawdopodobne: blokada ruchu przez operatora (konto 0,00 PLN, ważność do 29-05-2025).
  Nie wykluczone: format ramek PS / brak jakiegoś sygnału AP→CP. Log CP niedostępny (cplog=0).

## Po doładowaniu
1. `pdp.py plus` (cid 1), `pstest2.py` → czy pojawia się DL i w którym miejscu.
2. Jeśli DL jest: sterownik rmnet0 (netdev) + obsługa w demonie/ModemManagerze.
3. Jeśli nadal brak DL: szukać formatu PS w vendorowym cpif (sbd_pio_tx / pktproc) i sygnałów AP→CP.
