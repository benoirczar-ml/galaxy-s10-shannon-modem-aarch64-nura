# Eksperyment 02 — handshake bootloadera CP — WYNIK (2026-12-21 ~07:05, ctrl r14)

## Zrodlo protokolu
cbd z partycji vendor telefonu (/vendor/bin/cbd, tylko odczyt, kopia lokalna w cbd-re/),
analiza: cbd-re/tools/xref.py (capstone). Sciezka start_shannon310_boot:
1. std_boot_modem_on            (MODEM_ON: mailbox, pda_active, AP2CP_CFG=1)
2. BOOT ON  (ioctl 0x6f22)      czekaj cp_status!=0 w ISSR[3]
3. BOOT START (DL_START)        reset_ipc_map + magic=0x424F4F54 "BOOT"; boot_confirm: ap_status=1 (ISSR[2] mask 0xf pos 1)
4. std_boot_finish_handshake    std_udl_req_resp: 0x900D -> oczekuj 0xA00D, potem 0x9F00 -> oczekuj 0xAF00
5. BOOT OFF                     czekaj na INIT_START/PHONE_START (init_cmpl)

UDL: write(umts_boot0, u32, 4) -> ramka SIPC5 {FC D7 08 00 | u32 LE} do RAW TX, BEZ przerwania.
Odpowiedz CP: ta sama ramka w RAW RX + przerwanie mailbox 0x0083.

## Przebieg na telefonie (bez restartu, CP po release z eksp. 01)
- dl_start  -> bootlog: "Mode=424F4F54", "#mCMSBoot"
- udl 0x900D -> RAW RX "fc d7 08 00 0d a0 00 00" (0xA00D), bootlog "Ready =>"
- udl 0x9F00 -> RAW RX "fc d7 08 00 00 af 00 00" (0xAF00), bootlog "r@Run"
- po ~1 s: lte_active=1, CP wysyla CMD_INIT_START (0x0001, ISSR msg 0x00C1) co ~3.5 s

## Wniosek
Bootloader przechodzi, GLOWNY FIRMWARE MODEMU DZIALA i czeka na odpowiedz AP na INIT_START.
Nastepny krok (vendor cmd_init_start_handler): init_sbd_link + sbd_activate + PIF_INIT_DONE (0x000D),
potem CP wysle PHONE_START -> AP: reset ipc link, magic=0xAA/access=1, INIT_END.
link_attrs 0x7C9 zawiera SBD_IPC -> IPC po bootcie idzie przez SBD, nie przez legacy ringi 4 MiB.

## Aktualizacja 07:45 — SBD, INIT_END, crash
- SBD (10 kanalow, zerocopy 1023 buforow) + PIF_INIT_DONE -> CP wysyla PHONE_START
- clk_table (ECT z lun-sdb, CL0/CL1/MIF/INT) + magic 0xAA/access 1 + INIT_END -> CP po ~320 ms CRASH_EXIT (0x09)
- cbd przed MODEM_ON czyta /efs/factory.prop (ro.multisim.simslotcount=2) i robi
  echo 2 > .../sim/ds_detect -> vendor ds_det = ds_detect-1 = 1. My wysylalismy ds_det=0.
  cp-boot.sh poprawiony na ap_status "0 1 1". Do sprawdzenia, czy to usuwa crash.
- Pozostali kandydaci: ETDAC OTP (odczyt 0x1000A038/A03C, ryzyko SError), sys_rev z GPIO.
- UWAGA: /sys/kernel/debug/pinctrl/*/pinconf-pins na mainline 9820 robi oops w samsung_pinconf_rw - NIE czytac.

## Aktualizacja 08:06 — wykluczone przyczyny crasha po INIT_END
Wszystkie z tym samym wynikiem: CRASH_EXIT (0x09) ~290-320 ms po INIT_END, zero ruchu na SBD przed crashem.
- ds_det=1 (dual SIM, jak cbd)            -> crash
- sys_rev=0xAA (piny hw_rev)               -> crash
- zerocopy 1023 buforow ZMB w multipdp DL   -> crash
- clk_table z ECT                           -> crash
- ETDAC OTP (odczyt 0x1000a038/a03c bezpieczny! raw 0x00000a27 0xe5e00000 -> 0x0a27e5e0) -> crash
Wniosek: AP robi juz wszystko, co vendor przed INIT_END. Potrzebny powod crasha od CP.
cbd pobiera go przez procedure dumpu (shannon_dump_boot: DUMP_START, std_udl na kanale dump,
"REASON std_ul_rx_frame", pliki cpcrash_*). Nastepny etap: odtworzyc pobranie samego REASON.
Uruchamianie: sudo systemd-run --unit=cpboot --collect [--setenv=ETDAC=1] [--setenv=SYSREV=aa] sh ~/cp/cp-boot.sh

## Aktualizacja 08:46 — watchdog, proby dumpu, restart CP bez restartu telefonu
- Watchdog: systemd RuntimeWatchdogSec=30s (/etc/systemd/system.conf.d/90-watchdog.conf). To softdog,
  nie sprzetowy (DT 9820 bez wezla watchdoga). Dwa zawieszenia AP2CP_CFG po resecie: telefon wrocil sam (~90 s).
- Dump wg cbd start_shannon310_dump: Reset CP -> Load BOOT loader -> SMC mode 1 (dump, bl_size, IPC phys
  0xFB200000) -> DUMP START (magic DUMP + AP2CP_CFG=1) -> 0x9D00 na DUMP_0 -> info(12B) -> REASON.
  * zapis AP2CP_CFG bez udanego SMC = zawieszenie SoC (2x). Teraz za bramka.
  * bez RE_INIT: BOOT nie da sie nadpisac (TZ lock), SMC mode 1 -> 0x51002 (CP sam zmienia obszar BOOT w trakcie pracy)
  * z RE_INIT: BOOT wgrany OK, ale SMC mode 1 -> 0xb CP_NOT_WORKING (RE_INIT zeruje stan TZ)
  -> dump jeszcze nierozwiazany.
- PRZELOM praktyczny: SMC mode 2 (RE_INIT) na crashnietym CP = 0x0 i pelny cp-boot.sh przechodzi
  BEZ restartu telefonu (verify 0x0, handshake, SBD, INIT_END). Skrypt: ~/cp/cp-restart.sh

## Aktualizacja 08:55 — POWOD CRASHA ODCZYTANY (dump dziala)
Klucz: w trybie dumpu shmem_xmit_boot (mf.mode=1) kladzie BOOT na poczatek regionu IPC (mld->base),
a SMC mode 1 (bl_size, IPC phys 0xFB200000) bierze go stamtad. Bez RE_INIT. Skrypt: ~/cp/cp-dump.sh
Kolejnosc: dump_reset -> mbox_reset -> ap_status -> BOOT do IPC+0 -> SMC mode1 = 0x0 -> magic DUMP + AP2CP_CFG=1
-> UDL 0x9D00 na ch 225.
Bootlog CP: "Mode=44554D50 ... #L-1&2CmCM@rTR Crash"
Odpowiedz RAW RX: fc e1 2e 00 | 00 ad 00 00 (0xAD00) | dump_size=0 num_steps=0 reason_len=0x1a |
"N/A\r\nRooT_DATA ABORT(BTL)"
=> CP (zadanie Root) Data Abort ~300 ms po INIT_END: dostep do pamieci, ktorej nie skonfigurowalismy/nie otwarto.
Podejrzani: ZMB/spare (CP 0x50000000, LINEAR_WA, pktproc desc na poczatku spare), vparam, ACPM, okna BAAW (el3_mon).
Log CP (cp_ram_logging): przy starcie i crashu nie zmienia sie zadna strona -> sciezka odrzucona.

## Aktualizacja 09:10 — CRASH ROZWIAZANY: modem dziala
PRZYCZYNA: flaga cplog=1 (ext_backtrace, ISSR[2] bit17) wysylana od pierwszego testu.
CP z cplog=1 probuje logowac do RAM-u, do ktorego nie ma dostepu -> "RooT_DATA ABORT(BTL)".
Stock: shm_get_cplog_flag() domyslnie 0. cp-boot.sh ma teraz CPLOG=0 domyslnie.
Wykluczone po drodze: ds_det, sys_rev, zerocopy, clk_table, ETDAC, pktproc gdesc, clk/pd/regulator_ignore_unused.
(Wszystkie te elementy zostaja w sekwencji, bo vendor je robi.)

Po INIT_END z cplog=0: brak CRASH_EXIT, CP nadaje przez SBD:
- umts_ipc0 (ch 235): 1 ramka FMT (SIPC5 f8 eb 1d 00, IPC len 0x19, tekst "...AST_POWERON")
- umts_rfs0 (ch 245): 91 ramek RFS (pierwsza krotka z "DELETE_ALL_VIS", potem wieloramkowe 0x7fc B)
  -> CP chce rozmawiac z demonem RFS (pliki NV/EFS). NIE obslugiwac zapisow do EFS bez zabezpieczen.
size_v w SBD = (ch << 16) | len.
Nastepny etap: RX z SBD do /dev/umts_*, demon RFS (tylko odczyt / kopia EFS), potem IPC do ModemManager/oFono.
