# Stan portu CPIF/SHM — 2026-12-21, etap 1 zamkniety

Wszystko ponizej jest juz w kodzie, zbudowane i sprawdzone na telefonie
(kernel 7.4.0-rc6-r5, U-Boot z DT `boot-cpif-mbox.img`,
sha256 `b44b584bad0c8808d9b9f9d9fc9e422c90b5ba8eb66b34a8869e67f385b867f5`).
CP przez caly czas pozostaje w resecie; nic nie zapisuje `AP2CP_CFG`.

## Co zostalo naprawione wzgledem notatek

1. **Konwencja maska/pozycja** — `s5000ap_cpif_extract()` robi teraz
   `(reg >> pos) & mask`, a `s5000ap_cpif_update()` czysci `mask << pos`
   i zapisuje `(value & mask) << pos`, pod `spin_lock_irqsave` adaptera.
   Test: `prepare_mailbox` ustawia PDA active (mask `0x1`, pos `5`) i
   `ISSR[2]` ma wartosc `0x00000020`, nie `0x00000001`.
2. **ISSR = 64 slowa** — `S5000AP_CPIF_ISSR_COUNT` to 64, czyli pelny zakres
   `0x80..0x17c` zasobu `0x180`. Indeks ISSR, numer kanalu i numer IRQ sa
   trzema osobnymi rzeczami w API.
3. **Parent IRQ 41** — w DT jako piate przerwanie o nazwie `MAILBOX_CP`
   (`<0 41 4>`), osobne od `CP2AP_WAKEUP`/`DIT_*`. IRQ 375 nie jest i nie
   bedzie jego zamiennikiem. W `/proc/interrupts`: `119 GIC-0 73 Level
   s5000ap-mbox`.
4. **Warstwa dispatchu kanalow** — `cpif_mbox_irq()` czyta `INTSR0`, obcina
   do bitow 16..31, odrzuca zamaskowane przez `INTMR0`, kasuje przez
   `INTCR0` pod blokada, a dopiero potem wola callbacki kanalow 0..15 poza
   blokada. API: `request_channel` / `free_channel` / `raise_channel`
   (`raise` pisze do `INTGR1`, bity 0..15 — tak jak vendorowe
   `mbox_set_interrupt()`). Probe maskuje i kasuje wszystkie 16 kanalow
   zanim wezmie IRQ, wiec nie ma ryzyka burzy przerwan.
5. **Typy przerwan w DT** — wszystkie zmienione z `0` (`IRQ_TYPE_NONE`) na
   `4` (`IRQ_TYPE_LEVEL_HIGH`). To byla przyczyna osmiu ostrzezen
   `gic_irq_domain_translate` — mainline wola `WARN(*type == IRQ_TYPE_NONE,
   "HW irq %ld has invalid type")`. Teraz jest ich zero.
6. **Trzy osobne zrodla pamieci** — CPIF mapuje `modem_spare`
   (`0xd0000000/0x1600000`) i `cp_ram_logging` (`0xfb900000/0x2000000`)
   jako wlasne, nazwane zasoby DT, obok `modem_if`. Publiczne API ma
   `S5000AP_CPIF_MEM_{MODEM_IF,SPARE,RAM_LOG}` i zwraca rozmiar. SHM nie
   szuka zadnego siblinga po nazwie.
7. **SHM to warstwa regionow, nie wypis z DT** — osiem obiektow z getterem
   `s5000ap_shm_region(shm, id, &size)`. Kazde umieszczenie przechodzi
   `check_add_overflow(offset, size)` i kontrole `offset + size <=`
   rozmiar zrodla. `boot` to CP + VSS (`0x8000000`), tak jak vendorowe
   `shm_get_boot_region()`. `ZMC` bierze sie z `modem_spare`, a `LOG` z
   `cp_ram_logging` — `log_offset 0x0b900000` to dokladnie koniec
   `modem_if` i celowo nie jest uzywany jako offset. Stan:
   8/8 regionow gotowych.

## Czego swiadomie nie ma

- `DIT_BUS_ERR`/`DIT_RX_DONE`/`DIT_TX_DONE` sa w DT, ale handlerow nie ma —
  DIT to akcelerator, poza minimalnym profilem.
- Zadne pole `magic`/`access` ani head/tail w regionie IPC nie jest
  zapisywane. Debugfs tylko opisuje adresy.
- Brak `link_device_shmem`, brak io-devices, brak state machine CP.

## Nastepny krok

Kryteria etapu CPIF/SHM z handoffu sa spelnione poza jednym: `SIPC5 basic`.
Czyli nastepne jest `link_device_shmem` w minimalnym profilu — pojedynczy
ring IPC na regionie `ipc`, walidacja magic/access bez zapisu, snapshot
RX/TX, naglowek SIPC5 4/5/6 bajtow i padding do 8, bariery danych przed
podniesieniem kanalu. Bez SBD, DIT, zerocopy, NAPI, netdev, dumpow i QoS.
Profil zamrozony: bez `CONFIG_MODEM_IF_LEGACY_QOS`.

---

# Etap 2 — minimalny link SIPC5 (2026-12-21)

Kernel `7.4.0_rc6-r6`, U-Boot `boot-cpif-link.img`
sha256 `937890c8652731d135386e9d96e1c679bd1f1317982289a3bad7c32d07abee96`.
Nowy modul `s5000ap-link.ko`, lancuch zaleznosci:
`s5000ap_cpif <- s5000ap_shm <- s5000ap_link`.

## Co jest

1. **Mapa IPC 4 MiB, profil zamrozony.** `struct s5000ap_shm_4mb` odtwarza
   vendorowe `shmem_4mb_phys_map` BEZ `CONFIG_MODEM_IF_LEGACY_QOS`, bez PCIe
   i bez SBD: `magic`, `access`, cztery pary head/tail (FMT TX/RX, RAW TX/RX),
   `reserved[4056]`, potem bufory 4096 / 4096 / 2084864 / 2097152.
   Pilnuja tego dwa `BUILD_BUG_ON`: calosc = dokladnie 4 MiB, a
   `fmt_tx_buff` zaczyna sie na offsecie 4096. Oba przeszly kompilacje, wiec
   offsety sa zgodne z vendorem co do bajta.
2. **Walidacja bez zapisu.** `link_ipc_active()` czyta `magic` i `access`
   przez `READ_ONCE` + `dma_rmb()` i zwraca prawde tylko dla
   `magic == 0xAA && access == 1` — odpowiednik vendorowego `ipc_active()`.
   Nic nie jest zapisywane: ani magic, ani access, ani head/tail.
3. **Jeden kanal CP->AP.** `irq_cp2ap_msg` (kanal 0) wziety przez
   `s5000ap_cpif_request_channel()`. Handler tylko czyta `mbx_cp2ap_msg`
   i liczy zdarzenia — zadnej logiki transportu. Potwierdzenie w CPIF:
   `INTMR0=0xfffe0000` (bit 16 odmaskowany, 17..31 nadal zamaskowane),
   `registered=0x0001`.
4. **Konfiguracja mailboxa z DT**, w nowym dziecku `ipc-link`:
   kanaly `int_ap2cp_msg`/`irq_cp2ap_msg`, indeksy ISSR
   `mbx_ap2cp_msg`=0, `mbx_cp2ap_msg`=1, united status 2 i 3, oraz
   bitfieldy `sbi_cp_status`/`sbi_ap_status` jako nieprzesunieta maska `0xf`
   + pozycja `1`. Zakresy sa sprawdzane wzgledem 16 kanalow i 64 slow ISSR.
5. **SIPC5 z samotestem przy probe.** Naglowki 4/5/6-bajtowe, padding do 8
   bajtow (`BITS_PER_LONG / 8` na arm64), klasyfikacja kanalow
   FMT/RFS/BOOT/DUMP. Test sprawdza m.in. ze payload 10 bajtow daje
   `len=14`, `total=16`, ze multi-frame daje naglowek 5 B z polem
   kontrolnym, i ze dlugosc 32-bitowa daje naglowek 6 B. Probe konczy sie
   bledem, gdy cokolwiek sie nie zgadza. Wynik: `samotest OK`.
6. **Nadawanie istnieje, ale jest zablokowane.** `s5000ap_link_send_ipc_irq()`
   odrzuca wszystko przy `ipc_active == 0`, a kolejnosc jest poprawna:
   dane -> `dma_wmb()` -> zapis `mbx_ap2cp_msg` -> dzwonek na `INTGR1`.

## Stan odczytany z telefonu

```
ipc_region_size=0x500000 map_size=0x400000
magic=0x00000000 access=0x00000000 ipc_active=0
fmt_tx head=0 tail=0   fmt_rx head=0 tail=0
cp_status=0x0 ap_status=0x0
cp2ap_msg_count=0
```

To jest oczekiwane: CP nigdy nie wystartowal, wiec nie ustawil magic.

## Czego dalej brakuje do pierwszej ramki

Kolejnosc bez zmian: nastepne sa cztery `IODEV_MISC`
(`umts_ipc0`, `umts_ipc1`, `umts_rfs0`, `umts_boot0`) utworzone dopiero po
linku, a na samym koncu `modem_ctrl_s5000ap` ze state machine, gdzie
`AP2CP_CFG`, SMC i reset-release zostaja osobna, jawnie wywolywana faza
poza probe.

---

# Etap 3 — cztery urzadzenia IODEV_MISC (2026-12-21)

Kernel `7.4.0_rc6-r7`. Bez zmian w DT, wiec bez reflashowania U-Boota i bez
restartu — moduly przeladowane w locie. Lancuch:
`s5000ap_cpif <- s5000ap_shm <- s5000ap_link <- s5000ap_iodev`.

## Co jest

1. **Cztery urzadzenia znakowe i nic wiecej.**
   `/dev/umts_boot0` (kanal 215), `/dev/umts_ipc0` (235),
   `/dev/umts_ipc1` (236), `/dev/umts_rfs0` (245).
   Zadnego `IODEV_NET`, `IODEV_DUMMY`, `rmnet*`, `multipdp*`, dumpow, CIQ
   ani sysfs waketime/loopback/txlink.
2. **Kolejnosc wymuszona budowa, nie dyscyplina.** `s5000ap-iodev` nie ma
   wlasnego wezla DT i zalezy od symboli `s5000ap-link`, wiec loader nie jest
   w stanie zarejestrowac misc devices przed istnieniem linku. Konsument
   ramek (`s5000ap_link_set_recv`) jest podpinany dopiero po utworzeniu
   wszystkich czterech kolejek RX.
3. **Pelna sciezka TX.** `write()` -> `s5000ap_link_send()` -> naglowek SIPC5
   (4-bajtowy, 6-bajtowy powyzej 64 KiB) -> padding do 8 -> `circ_put()` do
   `fmt_tx_buff` albo `raw_tx_buff` -> `dma_wmb()` -> aktualizacja head ->
   `dma_wmb()` -> zapis `mbx_ap2cp_msg` -> dzwonek `INTGR1`.
   Wybor ringu odtwarza vendorowe `get_mmap_idx()`: tylko kanaly FMT
   (235..244) ida na ring FMT, cala reszta, RFS wlacznie, na RAW.
4. **Pelna sciezka RX.** Kanal CP->AP sprawdza `INT_VALID`, oddziela komendy
   (`CMD_VALID`) od danych, i dopiero przy `ipc_active` osusza ring:
   odczyt 4 bajtow naglowka, `sipc5_start_valid()`, `sipc5_get_total_len()`,
   kontrola kompletnosci wzgledem `circ_usage()`, `dev_alloc_skb()`,
   `circ_get()`, przesuniecie tail, `dma_wmb()`.
   `read()` daje userspace sam payload — naglowek i padding sa scinane.
5. **Kolejki i limity.** 64 skb na urzadzenie, zapis do 8192 B, `poll()`
   z `EPOLLIN`, `O_NONBLOCK` obslugiwane.
6. **Uszkodzony ring jest wykrywany.** `in`/`out` poza rozmiarem bufora,
   zly `config`, dlugosc spoza zakresu — kazde konczy sie `rx_bad++`,
   komunikatem i porzuceniem reszty zamiast petli.

## Sprawdzone na telefonie

```
/dev/umts_ipc0  write -> ENODEV   read -> EAGAIN
/dev/umts_rfs0  write -> ENODEV   read -> EAGAIN
/dev/umts_boot0 write -> EINVAL   read -> EAGAIN
tx_frames=0 rx_frames=0 rx_dropped=0 rx_bad=0
konsument ramek=podlaczony
```

`ENODEV` to poprawna odpowiedz przy `ipc_active=0` — dokladnie to, co robi
vendorowe `ipc_active()`. `EINVAL` na `umts_boot0` tez jest poprawne:
`sipc5_ipc_ch()` wyklucza kanaly 215..234, bo pobieranie firmware nie leci
ramkami SIPC5 przez ring IPC, tylko osobna sciezka `mem_boot`/`XMIT_BTDLR`
kopiujaca wprost do regionu boot. Wezel urzadzenia istnieje, transportu
boot jeszcze nie ma.

## Co zostalo

Tylko ostatni element: `modem_ctrl_s5000ap`. Tam trzeba rozdzielic
`modem_on` (przygotowanie stanu) od `cp_release` i trzymac `AP2CP_CFG`, SMC
oraz reset-release jako osobna, jawnie wywolywana faze poza probe — bo to
wlasnie zapis `AP2CP_CFG=1` bez gotowego SHM/SIPC zawiesil wczesniej caly
SoC. Teraz SHM i SIPC istnieja, wiec warunek z notatek jest spelniony, ale
sama sekwencja startu to nadal osobna, ostrozna robota: kopia firmware z
partycji RADIO do regionu boot, weryfikacja secure przez SMC, odczyt
`CP_STATUS` z ISSR i dopiero potem release.

---

# Etap 4 — sekwencja startowa CP, wszystko poza release (2026-12-21)

Kernel `7.4.0_rc6-r9`, modul `s5000ap-ctrl.ko`. Bez zmian w DT.
Moduly `s5000ap-ctrl` i `s5000ap-iodev` nie maja wezla DT ani aliasu, wiec
nie laduja sie same po starcie — telefon wstaje z samym cpif+shm+link.

## Wpadka i jej przyczyna

Pierwsza wersja (`r8`) zawiesila SoC przy samym odczycie `status`. Przyczyna:
`readl(AP2CP_CFG)`. Ten rejestr jest TYLKO DO ZAPISU ze strony
niezabezpieczonej — odczyt konczy sie synchronous external abort. To ten sam
blad, ktory wystapil wczesniej w `s10cp.c` i tam zostal usuniety; przy
pisaniu nowego pliku wrocil. Naprawione w `r9`: rejestr nie jest nigdy
czytany, ani w `status`, ani po zapisie w `release`; ostatnia zapisana
wartosc trzymana jest w software. Reset reczny, nic trwalego.

## Cztery osobne kroki w `/sys/kernel/debug/s5000ap_ctrl/`

| plik | co robi |
|---|---|
| `status` | odczyt PMU, CP_CTRL przez SMC, bity statusu z ISSR, stan krokow |
| `cp_init` | sekwencja `pmucal_cp_init` |
| `verify` | SMC security_request, argumenty `"bl_size main_size"` hex |
| `release` | zapis `AP2CP_CFG=1`; wymaga `verify_ok` ORAZ tokenu `WYPUSC-CP` |

## Firmware zaladowane

`/dev/umts_boot0` dostal tryb kopii wprost do regionu boot (write/read/lseek,
bez SIPC5 — bo pobieranie firmware nie leci ramkami). TOC z partycji RADIO
podaje adresy CP z baza `0x40000000`, wiec offset AP = adres CP - 0x40000000:

```
BOOT  file=0x00000420 mem=0x40000000 size=0x00001ff0
MAIN  file=0x00002420 mem=0x40010000 size=0x0262cd40
VSS   file=0x0262f160 mem=0x47800000 size=0x005dfbc0
```

VSS ladnie trafia na offset `0x7800000` — ten sam, ktory SHM wyliczyl z
tabeli MEM. Zapisane 8176 + 40 029 504 + 6 159 296 bajtow, odczyt zwrotny
zgodny bajt w bajt, zero roznic.

## cp_init — przeszedl

Wszystkie cztery kroki pmucal zadzialaly, rejestry ruszyly dokladnie wedle
tabeli `cp_init[]` z `pmucal_cp_exynos9820.h`:

```
CP_CONFIGURATION  0x00000000 -> 0x00000001
CP_STATUS         0x00000000 -> 0x00000001   (zasilony)
CP_CTRL_S         0x00000000 -> 0x00000008   (bit3, zapis przez TrustZone)
CP_IN             0x0000000c -> 0x00000010   (gotowy)
CP_OUT            0x00000001 -> 0x00001038
```

Zapis `CP_CTRL_S` przez SMC `WRITE_CTRL` z read-modify-write dziala.

## verify — PRZESZEDL

```
verify mode=0xf0000000 bl=0x1ff0 main=0x262cd40 -> 0x0 (CP_NO_ERROR), prob=77
```

TrustZone zweryfikowal podpis firmware modemu po 77 rundach
`MODE_CP_CHECK_CONTINUE`. Wczesniejsza proba zwracala `0x13`
(`CP_INVALID_CP_BASE`) wlasnie dlatego, ze brakowalo `cal_cp_init()` przed
sprawdzeniem podpisu — vendorowy `shmem_security_request()` robi to
warunkowo i to byl brakujacy element.

## Stan koncowy

```
krok cp_init=1 verify=1 verify_ok=1 release=0
cp_status=0x0 lte_active=0 pda_active=0
```

Zostal jeden zapis: `AP2CP_CFG=1`. Wszystkie warunki wstepne sa spelnione —
pamiec zmapowana, mailbox z dispatchem kanalow, SHM z osmioma regionami,
link SIPC5 z ringiem i urzadzeniami, firmware w pamieci i z poprawnym
podpisem. Blokada czeka na swiadoma decyzje.

---

# Etap 5 — release wykonany, CP wystartowal (2026-12-21)

Kernel `7.4.0_rc6-r10`. `AP2CP_CFG=1` zapisane, SoC NIE zawisl.

## Co sie stalo

```
[475.420629] s5000ap-ctrl: AP2CP_CFG <- 1
```

Po zapisie, bez restartu i bez utraty lacznosci:

```
CP_STATUS   = 0x00000001   (zasilony)
CP_IN       0x00000010 -> 0x00000000   (CP przejal rejestr)
ISSR[3]     0x00000000 -> 0x00000002   -> cp_status = 0x1
pda_active  = 1
```

`ISSR[3]` to `mbx_cp2ap_united_status`. AP nigdy do niego nie pisze, wiec
wartosc `0x2` pochodzi od procesora radiowego. To jest pierwszy dowod, ze CP
wykonuje kod.

## Log bootowania CP

W regionie IPC pod offsetem `0xc00` (vendorowe `SHMEM_BOOTLOG_BASE`), z
32-bitowym prefiksem dlugosci `0x27`:

```
\r\nS5000AP (Feb 18 2021@17:25:53):SIPC
```

Bootloader modemu wypisal swoja date kompilacji. Firmware zaladowane z
partycji RADIO, zweryfikowane przez TrustZone, uruchomione pod Linuksem
mainline.

## Gdzie CP stoi teraz

```
magic=0x00000000 access=0x00000000 ipc_active=0
lte_active=0  cp2ap_msg_count=0
ramlog: pusty
```

Bootloader wystartowal i zatrzymal sie po banerze. Glowny binarny nie
wystartowal: `lte_active` zero, zadnego przerwania mailboxa, `magic` w IPC
nie ustawione, log CP nie rosnie. Stan stabilny od kilku minut, telefon
dziala normalnie.

## Czego brakuje — ustalenia

1. **Pola statusu AP w ISSR[2].** Vendorowe `init_mailbox_regs()` ustawia
   `sys_rev` (maska `0xff`, pos 6), `ds_det` (`0x3`, pos 14) i flage logu CP
   (`0x1`, pos 17). My ustawiamy tylko `pda_active` (pos 5), reszta zero.
2. **hw_rev nie da sie teraz odczytac wiarygodnie.** Vendor sklada go z
   osmiu GPIO: `gpg3[4,3,2,1]` (CP_REV0..3) i `gpg1[5,4,3,2]` (HW_REV0..3).
   Odczyt dal `0xaa`, czyli idealnie naprzemienne `10101010` na obu bankach.
   To wyglada na piny pozostawione bez konfiguracji wejscia, a nie na
   prawdziwa rewizje plyty. Nie wpisuje tego do mailboxa na slepo, bo
   `sys_rev` steruje doborem kalibracji RF. Trzeba najpierw dodac pinctrl
   dla tych pinow albo znalezc rewizje inna droga.
3. **Handshake bootu.** `mif,link_attrs = <0x7C9>` zawiera `XMIT_BTDLR`
   i `MEM_BOOT`, czyli vendorowy demon `cbd` prowadzi z CP wymiane komend
   przez mailbox w trakcie bootu. Naszego odpowiednika jeszcze nie ma —
   `cp2ap_msg_count=0` znaczy, ze CP nie zadzwonil ani razu, a my nie
   wyslalismy mu nic poza `pda_active`.

## Dodane narzedzia

`/sys/kernel/debug/s5000ap_link/ipc_head` i `ramlog_head` — podglad surowej
pamieci tylko do odczytu, po 4 KiB. To przez nie wyszedl log bootowania.

---

# Etap 6 — powtarzalny start i wynik eksperymentu z flaga logu (2026-12-21)

Kernel `7.4.0_rc6-r11`. Dodane: `cp_reset`, `ap_status`.

## Sekwencja jest powtarzalna od zimnego startu

Po restarcie telefonu, zaladowaniu modulow i wgraniu firmware caly ciag
przechodzi identycznie:

```
prepare_mailbox            (zerowanie 64 slow ISSR + pda_active)
ap_status "0 0 1"          (sys_rev=0, ds_det=0, log CP=1)
cp_init                    -> OK
verify "1ff0 262cd40"      -> 0x0 CP_NO_ERROR
release WYPUSC-CP          -> AP2CP_CFG=1
```

Wynik za kazdym razem ten sam: `cp_status=0x1`, baner w logu bootu,
telefon stabilny. To juz nie jest jednorazowy traf.

## Flaga logu CP nie zmienila nic — wynik negatywny, ale uzyteczny

Z `cplog=1` (`ISSR[2]=0x00020020`) log CP jest bajt w bajt taki sam:
jeden baner dlugosci `0x27` i nic wiecej. `cp_ram_logging` nadal pusty,
`magic` nieustawione, `cp2ap_msg_count=0`.

Wniosek: **pola statusu AP nie sa tym, na co CP czeka.** To zamyka watek
`sys_rev` i tych osmiu GPIO — nie leza na sciezce krytycznej, wiec nie ma
sensu teraz grzebac w pinctrl. Oszczedzona robota.

## Reset CP jest niepelny

`cp_reset` gasi blok od strony PMU (`CP_STATUS` wraca na 0), ale TrustZone
dalej uwaza, ze CP pracuje: powtorzone `verify` zwraca `0xc`
(`CP_ALREADY_WORKING`). Blokada `release` zadzialala i nie puscila startu po
nieudanej weryfikacji. Pelny restart wymaga albo trybu `CP_BOOT_RE_INIT`
(SMC mode 2, param2=0, param3=0), albo po prostu restartu telefonu, ktory
na razie wystarcza.

## Co dalej

Zostaje handshake bootu: CP wypisuje baner i czeka na rozmowe przez mailbox.
`mif,link_attrs = <0x7C9>` zawiera `XMIT_BTDLR` i `MEM_BOOT`, wiec vendorowy
`cbd` prowadzi z CP wymiane komend w trakcie startu. Trzeba odtworzyc, kto
odzywa sie pierwszy i czego CP oczekuje w regionie boot poza samym obrazem
firmware.
