# 06 – Stabilizacja i dane LTE działają (2026-12-21)

## Dane LTE – DZIAŁAJĄ (link r31)
- Format wg źródeł S10 (CruelKernel/samsung-exynos9820, drivers/misc/modem_v1):
  rmnet ma `ATTR_SBD_IPC | ATTR_NO_LINK_HEADER` (0x180) → **surowe IP, bez nagłówka SIPC5**.
- UL: ring SBD QOS_NORMAL (ch 11), `size_v = len | (sipc_ch << 16)`, dzwonek SBD_SEND_DATA.
- DL: **pktproc** (desc 24 B @spare+0x100: data_addr, info, r1, r2, filter, length, ch, r3, r4;
  dane @spare+0x100000, adres CP 0x5010xxxx); ewentualnie ring ch10 (raw IP, ch w size_v>>16).
- `rmnet0..7` (ARPHRD_RAWIP) w module link; `cp-data.sh up` = cid 1 + APN plus + adres z 0x0D09.
- Test: `curl --interface rmnet0` HTTP 200, HTTPS OK, publiczny IP Plusa. Ping ICMP nie wraca (do zbadania).

## Poprawki demona
- Błąd zapisu IPC przy wyłączonym CP nie zabija demona (ERROR dla AT).
- Stan AT trwały: `~/cp/modemd-state.json` (cscs, cnmi, creg…). Wykrywanie UCS2 po treści.
- `+CNMI` domyślnie włączone – SMS nie utkną po restarcie.
- Zasięg: NOTI 0x0706 d[0] = −RSRP (LTE), RESP na GET (1 B) = −RSSI. CSQ z progów Androida
  (−115/−105/−95/−85).
- Logowane odpowiedzi URC (CUSD/CMTI/RING/CLIP/NO CARRIER).

## NetworkManager
- Padał (SEGV, pętla restartów → Wi-Fi znika) przy autoconnect „Połączenie GSM 1” na modemie bez
  obsługi danych w MM. Autoconnect wyłączony. Dane nadal poza NM.

## Start/stop
`~/cp/cp-modem.sh start|stop|status|data-up|data-down` – moduły → demon → CP (jeśli nie działa)
→ udev/ModemManager → enable. Bez autostartu.

## Otwarte
- Integracja danych z NM/GNOME (przełącznik danych komórkowych, DNS).
- Dźwięk rozmów, DTMF; ping ICMP; sprzątanie debugfs w link.

## Dane w GNOME / NetworkManager (2026-12-21, wieczór)
- Demon emuluje modem **Ericsson MBM**: `*EMRDY?`, `+CFUN=?`, `+CGDCONT`, `*ENAP=1,cid` → IPC 0x0D01+0x0D04,
  `*E2NAP: 1` po 0x0D09, `*E2IPCFG: (1,IP)(2,GW)(3,DNS)(3,DNS)` (GW = IP^1, /28), `*ENAP=0`.
- udev `/etc/udev/rules.d/78-s5000ap-mm.rules`: `ID_MM_ERICSSON_MBM` na ttySIPC0 i rmnet0 (wspólny
  PHYSDEV_UID), rmnet1-7 ignorowane → ModemManager: plugin `ericsson-mbm`, porty rmnet0 (net) + ttySIPC0 (at).
- NM „Połączenie GSM 1”: APN plus, tylko IPv4, `ipv4.route-table 254`, metryka 700 (Wi-Fi 600 ma
  pierwszeństwo), `connection.dnssec no` (DNS Plusa nie obsługuje DNSSEC), autoconnect yes.
  pmOS `50-wwan-policy.conf` wkłada trasy WWAN do tabeli 1430 (ochrona przed wyciekiem IPv6, issue 1430);
  wtedy NM nie przekazuje DNS do resolved – nadpisane per połączenie.
- Test: stop/start modemu przy autoconnect – NM bez awarii, LTE wraca samo, Wi-Fi zostaje domyślne.
- `cp-data.sh` niepotrzebny (zostaje do testów ręcznych).
