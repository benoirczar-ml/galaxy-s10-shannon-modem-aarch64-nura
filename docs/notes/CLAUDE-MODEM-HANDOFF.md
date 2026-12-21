# Handoff dla Claude — port modemu S5000AP

## Zakres tej notatki

To jest analiza kodu i plan spięcia warstw. W tej fazie nie wykonujemy żadnych
operacji na telefonie, nie flashujemy bootloadera i nie uruchamiamy CP. Celem
jest przygotowanie portu tak, aby pierwszy test runtime był ograniczony do
`probe`, mapowania pamięci i odczytu statusu.

## Stan kodu

- [modem-port/s5000ap-cpif.c](./modem-port/s5000ap-cpif.c) realizuje stagingowo:
  - mapowanie PMU CP, ISSR, `AP2CP_CFG`, `modem_if`,
  - parser TOC/MEM,
  - cztery IRQ: `CP2AP_WAKEUP`, `DIT_BUS_ERR`, `DIT_RX_DONE`, `DIT_TX_DONE`,
  - debugfs `status` i `prepare_mailbox`.
- [modem-port/test_mem_map.py](./modem-port/test_mem_map.py) potwierdza mapę
  firmware i wyjątek `ZMC` dla `CP_LINEAR_WA`.
- [u-boot/dts/upstream/src/arm64/exynos/exynos9820-common.dtsi](./u-boot/dts/upstream/src/arm64/exynos/exynos9820-common.dtsi)
  zawiera węzeł CPIF; jego `status` jest obecnie `okay` w artefakcie testowym,
  ale nie należy flashować obrazu bez osobnego potwierdzenia.

## Główna różnica API

Vendorowy `modem_v1` nie używa standardowego Linux mailbox API. Wywołuje własne:

```c
mbox_set_value(MCU_CP, id, value)
mbox_update_value(MCU_CP, id, value, mask, pos)
mbox_get_value(MCU_CP, id)
mbox_extract_value(MCU_CP, id, mask, pos)
mbox_set_interrupt(MCU_CP, irq_id)
mbox_request_irq(MCU_CP, irq_id, handler, data)
mbox_enable_irq(MCU_CP, irq_id)
mbox_disable_irq(MCU_CP, irq_id)
```

Obecny `kernel-src/drivers/mailbox/exynos-mailbox.c` obsługuje APM doorbell,
nie ISSR CP pod `0x15920000`. Nie należy go używać jako zamiennika. Potrzebny
jest adapter CPIF, który eksportuje powyższe operacje nad rejestrami ISSR.

## Proponowane nowe API adaptera

Wspólny nagłówek `include/linux/s5000ap-cpif.h` powinien udostępnić:

```c
struct s5000ap_cpif;

u32 s5000ap_cpif_read_issr(struct s5000ap_cpif *, unsigned int id);
void s5000ap_cpif_write_issr(struct s5000ap_cpif *, unsigned int id, u32 val);
u32 s5000ap_cpif_extract(struct s5000ap_cpif *, unsigned int id,
                         u32 mask, unsigned int pos);
void s5000ap_cpif_update(struct s5000ap_cpif *, unsigned int id,
                         u32 value, u32 mask, unsigned int pos);
int s5000ap_cpif_request_irq(struct s5000ap_cpif *, unsigned int id,
                             irq_handler_t handler, void *data);
void __iomem *s5000ap_cpif_region(struct s5000ap_cpif *, enum region);
```

Stagingowa wersja tego kontraktu znajduje się już w
[modem-port/s5000ap-cpif.h](./modem-port/s5000ap-cpif.h), a implementacja w
[modem-port/s5000ap-cpif.c](./modem-port/s5000ap-cpif.c). Eksportuje odczyt/zapis
ISSR, bitfield update/extract, regiony pamięci, singleton CPIF i rejestrację
IRQ. Następny port `SHM_IPC` powinien użyć tego nagłówka zamiast `mcu_ipc.h`.

`modem_v1` nie powinien znać fizycznych adresów ani bezpośrednio używać
`ioremap`. CPIF ma być właścicielem rejestrów i IRQ.

## Port `SHM_IPC`

Źródło referencyjne: [shm_ipc.c](./samsung-kernel/drivers/misc/mcu_ipc/shm_ipc.c).

### Co można przenieść prawie bez zmian

- `struct shm_plat_data`,
- odczyt `modem_if` z `reserved-memory`,
- mapowanie `modem_if`, `cp_ram_logging`, `modem_spare`,
- parser drugiego elementu TOC i tabeli `MEM`,
- eksport regionów:
  - boot/CP,
  - VSS,
  - L2B,
  - IPC,
  - VPA,
  - CP log.

### Co trzeba zmienić

- usunąć zależność od vendorowego `CONFIG_CP_LINEAR_WA` i wyrazić ją jako
  właściwość S5000AP/Exynos9820;
- użyć `devm_platform_ioremap_resource()`/`memremap()` zgodnie z obecnym API;
- przekazać uchwyt do CPIF zamiast duplikować mapowanie PMU/ISSR;
- zachować specjalny adres `ZMC = 0x50000000`, ale nie wymagać ciągłości
  tego segmentu z AP `modem_if`;
- nie uruchamiać secure boot ani `AP2CP_CFG` w probe `SHM_IPC`.

## Port `link_device_shmem` / SIPC5

Źródła referencyjne:

- [link_device_shmem.c](./samsung-kernel/drivers/misc/modem_v1/link_device_shmem.c),
- [link_device_memory.h](./samsung-kernel/drivers/misc/modem_v1/link_device_memory.h),
- [modem_io_device.c](./samsung-kernel/drivers/misc/modem_v1/modem_io_device.c),
- [modem_prj.h](./samsung-kernel/drivers/misc/modem_v1/modem_prj.h).

### Kolejność portu

1. `mem_link_device` tylko z mapami boot/IPC/VSS/VPA.
2. `sipc5_init_io_device()` i same kanały FMT/RFS/RAW.
3. CP→AP IRQ dla wiadomości i statusu przez adapter CPIF.
4. Ring buffers/SBD.
5. NAPI i dummy netdev.
6. DIT/zerocopy/GRO dopiero po stabilnym IPC.

Na początku wyłączyć `CP_ZEROCOPY`, DIT, packet processor, GRO i QoS. Są to
akceleracje, które zwiększają liczbę zależności i utrudniają ustalenie, czy
podstawowy SIPC5 działa.

## `modem_ctrl_s5000ap` — dopiero po SHM/SIPC

Źródło: [modem_ctrl_s5000ap.c](./samsung-kernel/drivers/misc/modem_v1/modem_ctrl_s5000ap.c).

Ten plik zależy od:

- `cal-if`/PMU CP,
- custom mailbox API,
- `modem_notifier`,
- `shm_ipc` security parameters,
- GPIO/hardware revision detection,
- watchdog IRQ i CP active IRQ,
- `SMC_ID = 0x82000700`.

Nie przenosić go jako pierwszego. Najpierw zastąpić wywołania mailbox przez
CPIF adapter i dopiero wtedy odtwarzać state machine:

```text
OFFLINE → AP status/mailbox init → firmware copy/check
        → secure verification → CP status from ISSR
        → ONLINE
```

`AP2CP_CFG=1` jest ostatnim krokiem testu, nie krokiem probe. Wcześniejszy
eksperyment pokazał, że bez SHM/SIPC powoduje hard-lock AP i zanikanie zarówno
USB-Ethernet, jak i Wi-Fi.

## Blokery kompilacji vendorowego kodu

Przy próbie bezpośredniego włączenia `modem_v1` trzeba najpierw zastąpić lub
usunąć:

- `linux/wakelock.h` — przejście na wakeup sources;
- `linux/linkforward.h` — znaleźć funkcję używaną przez snapshot/dump albo
  wyłączyć dump na pierwszym etapie;
- `linux/smc.h` — użyć `linux/arm-smccc.h`;
- `soc/samsung/cal-if.h` — wywołania zastąpić CPIF PMU adapterem;
- `linux/mcu_ipc.h` — zastąpić `s5000ap-cpif.h`;
- `linux/modem_notifier.h` — tymczasowy lokalny notifier chain;
- `linux/exynos-pci-ctrl.h`, ECT i Android-specific dump/QoS — wyłączyć w
  minimalnym profilu.

## Kryteria kolejnego etapu

Claude powinien uznać etap CPIF/SHM za gotowy dopiero, gdy kodowo i testowo
istnieją:

- probe CPIF bez zapisu `AP2CP_CFG`,
- poprawny odczyt wszystkich binów MEM,
- publiczne API ISSR/mailbox dla kolejnych driverów,
- SHM region objects dla IPC/VSS/VPA/LOG,
- SIPC5 basic bez zerocopy/NAPI,
- osobny, jawnie wywoływany krok secure boot/release.

## Dalsze spięcie — analiza kodu bez zmian implementacyjnych

### `SHM_IPC` z CPIF

Vendorowy `shm_ipc.c` nie powinien ponownie mapować fizycznych adresów. Jego
odpowiedzialność po porcie ma być następująca:

```text
platform probe child `s5000ap-shm`
  → s5000ap_cpif_get_default()
  → s5000ap_cpif_region(MODEM_IF)
  → odczyt/validacja TOC + MEM
  → zapis region objects:
      boot = [base, cp_size + vss_size]
      vss  = [base + vss_offset, vss_size]
      ipc  = [base + ipc_offset, ipc_size]
      vpa  = [base + vparam_offset, vparam_size]
      log  = [base + log_offset, log_size]
```

`ZMC` nie powinien być zwykłym regionem AP `modem_if`: przy `CP_LINEAR_WA`
ma adres CP `0x50000000` i trzeba go przechować jako osobny parametr, bez
wykonywania `ioremap` tego adresu w pierwszym etapie.

### `link_device_shmem` — funkcje do zastąpienia

W `link_device_shmem.c` pierwsze adaptery powinny zastąpić:

| Vendor call | Adapter docelowy |
|---|---|
| `shm_get_boot_region()` | `shm->boot.base` |
| `shm_get_boot_size()` | `shm->boot.size` |
| `shm_get_ipc_region()` | `shm->ipc.base` |
| `shm_get_ipc_rgn_size()` | `shm->ipc.size` |
| `shm_get_vss_region()` | `shm->vss.base` |
| `shm_get_vparam_region()` | `shm->vpa.base` |
| `mbox_get_value()` | `s5000ap_cpif_read_issr()` |
| `mbox_extract_value()` | `s5000ap_cpif_extract()` |
| `mbox_set_value()` | `s5000ap_cpif_write_issr()` |
| `mbox_update_value()` | `s5000ap_cpif_update()` |
| `mbox_request_irq()` | `s5000ap_cpif_request_irq()` |

Pierwszy `link_device_shmem` powinien zawierać tylko:

- `recv_cp2ap_irq`, `send_ap2cp_irq`, `recv_cp2ap_status`;
- mapowanie `boot`, `ipc`, `vss`, `vpa`;
- pojedynczy IRQ wiadomości CP→AP;
- SIPC5 FMT/RFS/RAW bez SBD, DIT, zerocopy, NAPI i QoS.

### `modem_main.c` — kolejność inicjalizacji

Vendorowy `modem_main.c` robi kilka rzeczy naraz. W porcie trzeba rozdzielić:

1. parse DT mailbox bitfields;
2. utworzenie `modem_ctl` i `link_device`;
3. utworzenie io-devices SIPC5;
4. rejestrację IRQ/status handlers;
5. dopiero później kontrolę state machine.

Nie wolno przenosić do pierwszego probe:

- `s5000ap_on()` z zapisem `AP2CP_CFG`;
- `security_request()`/SMC;
- watchdog resetu CP;
- `mif_set_snapshot()` i Android dump paths.

### Konkretna kolejność następnych zmian dla Claude’a

1. Dodać `s5000ap-cpif.h` do właściwego `include/linux/` kernela.
2. Włączyć CPIF i SHM child do tego samego `Kconfig/Makefile`.
3. Przenieść `struct s5000ap_shm` z stagingu do właściwego drivera SHM.
4. Zdefiniować region API (`boot`, `vss`, `ipc`, `vpa`, `log`, `zmc`).
5. Dopiero wtedy zacząć portować `link_device_memory.h` i minimalne funkcje
   `link_device_shmem.c`.
6. Na końcu podpiąć `modem_ctrl_s5000ap`, ale z `release` jako osobnym ioctl/
   debugfs testem wymagającym jawnego potwierdzenia.

## Kontrakt `modem_main` / minimalny profil SIPC5

Analiza `modem_main.c` pokazuje, że vendorowy probe wykonuje naraz cztery
operacje: parsuje mailbox DT, tworzy `link_device`, tworzy wszystkie 22
`io_device` i rejestruje urządzenia userspace. W porcie trzeba je rozdzielić.

### Pola mailbox DT, które muszą zostać zachowane

`parse_dt_mbox_pdata()` odczytuje:

- IRQ/AP→CP: `int_ap2cp_msg`, `int_ap2cp_wakeup`, `int_ap2cp_status`,
  `int_ap2cp_active`;
- IRQ/CP→AP: `irq_cp2ap_msg`, `irq_cp2ap_status`, `irq_cp2ap_active`,
  `irq_cp2ap_perf_req_{cpu,mif,int}`, `irq_cp2ap_wakelock`,
  `irq_cp2ap_ratmode`;
- indeksy ISSR: `mbx_ap2cp_msg`, `mbx_cp2ap_msg`, oba united-status,
  trzy DVFS request oraz `mbx_ap2cp_kerneltime`;
- bitfields statusu CP/AP: LTE active, CP status, RAT mode, wakelock,
  PDA active, AP status, crash type i kernel time.

To nie są numery IRQ Linux. To są indeksy kanałów/bitfields CP mailboxa;
adapter CPIF musi je przechowywać osobno od czterech fizycznych IRQ DT.

### Minimalne io-devices do pierwszego SIPC5

Z 22 vendorowych kanałów pierwszy port powinien zachować tylko:

```text
umts_ipc0  → IPC_FMT / misc
umts_ipc1  → IPC_FMT / misc
umts_rfs0  → IPC_RFS / misc
umts_boot0 → IPC_BOOT / misc
```

Kanały `rmnet*`, `multipdp*`, DIT/zerocopy, dump, CIQ i option-region powinny
pozostać wyłączone do czasu, gdy FMT/RFS/BOOT przejdą stabilnie. `modem_main`
tworzy io-device dopiero po `link_device`; dlatego nie wolno portować
`sipc5_init_io_device()` przed minimalnym SHM linkiem.

### Kolejność probe po SHM

```text
CPIF probe
  → SHM child probe + region objects
    → modem_data: tylko mailbox fields + 4 minimal io-devices
      → link_device_shmem init
        → SIPC5 io-device registration
          → CP pozostaje OFFLINE
```

`modem_ctrl_s5000ap` może zostać podłączony dopiero po tym łańcuchu. Jego
`s5000ap_on()` w vendorowym kodzie zapisuje `AP2CP_CFG=1` już podczas
`modem_on()`, więc w porcie trzeba rozdzielić `modem_on` (przygotowanie stanu)
od osobnej funkcji `cp_release`, aby probe i rejestracja urządzeń nie startowały
CP przypadkiem.

## Kontrakt `sipc5_init_io_device()`

Analiza `modem_io_device.c` pokazuje, że SIPC5 nie jest tylko parserem ramek.
Podczas inicjalizacji rejestruje urządzenia userspace:

```text
IODEV_MISC  → misc_register() + misc_io_fops
IODEV_NET   → alloc_netdev_mqs() + register_netdev()
IODEV_DUMMY → misc_register() + sysfs waketime/loopback/txlink
```

Dlatego pierwszy profil nie powinien tworzyć `IODEV_NET`, `IODEV_DUMMY` ani
`rmnet*`. Wystarczą `IODEV_MISC` dla FMT/RFS/BOOT, ale ich `misc_io_fops`
nadal zależy od `io_dev_recv_skb_single_from_link_dev`, stanu `modem_ctl` i
działającego `link_device`.

Minimalny łańcuch userspace:

```text
misc_register(/dev/umts_ipc0, /dev/umts_ipc1, /dev/umts_rfs0, /dev/umts_boot0)
  → open/write/ioctl
    → link_device.send()
      → SIPC5 header
        → SHM IPC ring
```

Nie należy rejestrować misc devices przed utworzeniem linku, bo `send()` będzie
dereferencjonował pusty `ld`.

## SIPC5 — minimalne funkcje do portu

Z `include/sipc5.h` potrzebne na początku są tylko:

- `sipc5_get_hdr_len`, `sipc5_get_frame_len`, `sipc5_get_total_len`;
- `sipc5_start_valid`, `sipc5_get_ch`, `sipc5_ipc_ch`;
- budowanie 4/5/6-bajtowego nagłówka w `sipc5_build_header`;
- padding 8-bajtowy.

`IPC_MULTI_RAW`, multi-frame, zerocopy i DIT należy odłożyć. FMT/RFS/BOOT
używają zwykłego SIPC5 i dadzą pierwszy test wymiany ramki bez uruchamiania
pełnej ścieżki danych LTE.

## Dziennik analizy — 2026-12-21 (read-only)

### Nowe ustalenie: ISSR ma kontrakt 64 pozycji, nie 16

W [mcu_ipc.c](./samsung-kernel/drivers/misc/mcu_ipc/mcu_ipc.c) funkcje
`mbox_get_value()` i `mbox_set_value()` akceptują indeksy `0..63` i adresują
`ISSR0 + 4 * mbx_num`. Definicje w
[regs-mcu_ipc.h](./samsung-kernel/drivers/misc/mcu_ipc/regs-mcu_ipc.h) pokazują
offset bazowy `0x80`, a zakres zasobu ISSR `0x180` wystarcza na 64 słowa.
Pierwotny stagingowy CPIF miał `S5000AP_ISSR_COUNT = 16`, co wystarczało do
podglądu pierwszych rejestrów, ale nie było pełnym kontraktem adaptera. Po
ostatniej zmianie źródło ma już `S5000AP_CPIF_ISSR_COUNT = 64`; poniższy
wniosek pozostaje kontraktem kompatybilności z vendorowym `mcu_ipc`.

DT S5000AP używa obecnie indeksów `0, 1, 2, 3, 5, 6, 7, 9`, więc pierwszy
test może przejść na niskich indeksach, lecz publiczne API nie powinno być
zaprojektowane jako 16-elementowe. Trzeba rozdzielić:

1. zakres fizyczny ISSR (`0x80..0x17c`, 64 słowa),
2. indeks mailboxa (`mbx_*`, np. `mbx_cp2ap_msg = 1`),
3. numer źródła przerwania (`irq_*` / `int_*`, np. `irq_cp2ap_msg = 0`),
4. opis bitfielda (`mask` + `pos`).

Nie wolno utożsamiać indeksu ISSR z numerem IRQ Linux ani z offsetem bajtowym.
`mbox_update_value()` musi zachować atomowy read-modify-write pod blokadą
adaptera, tak jak vendorowy kod robi to przez `mcu_dat[id].lock`.

### SHM: co trzeba zachować przy przepięciu na CPIF

Analiza [shm_ipc.c](./samsung-kernel/drivers/misc/mcu_ipc/shm_ipc.c) pokazuje,
że semantyka vendorowa nie jest prostym zestawem niezależnych `ioremap`:

- `shm_get_boot_region()` obejmuje `CP + VSS`, a nie tylko obraz boot;
- `shm_get_ipc_region()` mapuje `modem_if + ipc_off` o rozmiarze `ipc_size`;
- `VSS` i `VPARAM` są osobnymi regionami względem tej samej bazy CP;
- `ZMC`/`spare` jest wyjątkiem adresowym dla `CONFIG_CP_LINEAR_WA` i nie może
  być wyliczany jako ciąg dalszy `modem_if`;
- mapowania są leniwe, więc `SHM probe` powinien tylko utworzyć i zweryfikować
  deskryptory regionów; pierwsze użycie może dopiero utworzyć mapowanie;
- obecne vendorowe `pdata` jest globalne — w porcie lepiej trzymać stan w
  obiekcie urządzenia CPIF/SHM i zwalniać wszystkie regiony przy remove/error.

Następny port SHM powinien więc używać jednego źródła prawdy z CPIF dla bazy,
rozmiaru i adresu AP każdego regionu, ale zachować osobne uchwyty `boot`,
`vss`, `ipc`, `vparam`, `log` i `zmc`. Nie należy ponownie mapować PMU/ISSR ani
kopiować globalnego `pdata` do link drivera.

### Zalecana kolejność dalszych zmian (bez startu CP)

1. Ustalić w CPIF pełny zakres 64 słów ISSR i API `read/write/extract/update`;
   dodać przechowywanie konfiguracji mailboxa z DT, bez wysyłania IRQ.
2. Uzgodnić deskryptor IRQ: cztery fizyczne IRQ CPIF są osobne od
   `mif,int_*`/`mif,irq_*`, które vendor traktuje jako kanały kontrolera MCU IPC.
   Nie podłączać jeszcze handlerów transportu do IRQ CP→AP.
3. Dokończyć SHM jako warstwę regionów: sprawdzenie przepełnień
   `offset + size`, osobna ścieżka `ZMC`, brak zapisu do CP i brak `release`.
4. Dopiero na gotowych regionach zbudować minimalny `link_device_shmem`:
   pojedynczy ring IPC, FMT/RFS/BOOT, SIPC5 header/padding i pamięciowe
   bariery; bez SBD, DIT, zerocopy, NAPI, netdev, dumpów i QoS.
5. Następnie utworzyć cztery `IODEV_MISC` po utworzeniu linku. Nie rejestrować
   ich wcześniej, bo `send()` zakłada obecność `link_device`.
6. Dopiero po stabilnym linku podłączyć state machine `modem_ctrl_s5000ap`;
   `AP2CP_CFG`, SMC i reset-release muszą pozostać osobną, jawnie wywoływaną
   fazą, poza probe.

### Ważna różnica w przerwaniach

Vendorowy `mcu_ipc` ma własny kontroler kanałów i funkcje
`mbox_request_irq()/mbox_set_interrupt()`. CPIF ma natomiast fizyczne IRQ
opisane w DT (`CP2AP_WAKEUP`, `DIT_*`). Najpierw trzeba zdefiniować adapter,
który jasno mówi, czy dany callback jest wywołany przez fizyczne IRQ CPIF, czy
przez kanał ISSR/MCU-IPC. Bez tego podpięcie `irq_cp2ap_msg` do bezpośredniego
Linux IRQ będzie błędne nawet wtedy, gdy numery w DT wyglądają podobnie.

### Dodatkowe doprecyzowanie: jeden parent IRQ + 16 kanałów wewnętrznych

W [mcu_ipc.c](./samsung-kernel/drivers/misc/mcu_ipc/mcu_ipc.c) probe pobiera
`platform_get_irq(pdev, 0)` i rejestruje jeden handler
`mcu_ipc_handler()`. Handler czyta `INTSR0`, ogranicza wynik do bitów
`16..31`, kasuje je przez `INTCR0`, a następnie dispatchuje kanał `0..15` do
callbacka zarejestrowanego przez `mbox_request_irq()`. Z tego wynika dokładny
podział:

```text
Linux parent IRQ z kontrolera MCU IPC
  → INTSR0/INTCR0 bit 16 + channel 0
  → INTSR0/INTCR0 bit 17 + channel 1
  → ...
  → INTSR0/INTCR0 bit 31 + channel 15
```

`mif,irq_cp2ap_msg = <0>` i `mif,int_ap2cp_msg = <0>` oznaczają kanał
wewnętrznego kontrolera, natomiast nie oznaczają numeru IRQ Linux ani jednego
z fizycznych IRQ `CP2AP_WAKEUP`/`DIT_*` w węźle CPIF. Adapter CPIF musi mieć
osobną warstwę dispatchu kanałów, z maskowaniem, kasowaniem statusu i blokadą
rejestrów; samo `request_irq()` na czterech IRQ CPIF nie zastępuje
`mcu_ipc_handler()`.

### Minimalny zakres `link_device_shmem` — wynik analizy ścieżki

Vendorowy handler wiadomości robi tylko trzy rzeczy, które są potrzebne w
pierwszym profilu: odczytuje `mbx_cp2ap_msg`, tworzy snapshot z ringa IPC i
przekazuje ramki do odbioru; po stronie TX zapisuje maskę do
`mbx_ap2cp_msg` i wywołuje `mbox_set_interrupt()` dla `int_ap2cp_msg`.
Jednocześnie pełny `link_device_shmem` przy probe od razu rejestruje dodatkowe
IRQ dla DVFS, wakelock, RAT mode i flow-control oraz inicjuje PM QoS,
SBD/NAPI, dumpy i zerocopy. Tego nie należy przenosić razem z podstawową
ścieżką.

Pierwszy port powinien mieć osobne, małe etapy:

1. `mailbox config`: tylko pola `mbx_ap2cp_msg`, `mbx_cp2ap_msg`,
   `mbx_cp2ap_status` oraz odpowiadające kanały IRQ;
2. `IPC ring`: jedna mapa `ipc`, walidacja magic/access oraz snapshot RX/TX;
3. `SIPC5`: zwykły nagłówek FMT/RFS/BOOT, padding i kolejka skb;
4. `CP→AP channel`: callback tylko dla `irq_cp2ap_msg`;
5. dopiero po stabilnym kroku 4 — status/flow-control, a jeszcze później
   DVFS, wakelock, RAT, SBD, NAPI i netdev.

Ważne: vendorowa `ipc_active()` odrzuca każdy TX/RX, gdy modem nie jest
`ONLINE` albo magic/access w IPC nie są poprawne. Dlatego SHM/link może być
zainicjalizowany przy stanie `OFFLINE`, ale nie może udawać działającego
transportu ani wysyłać `AP2CP_CFG` podczas probe. Przejście do `ONLINE` musi
pozostać wyłączną odpowiedzialnością późniejszej, jawnie uruchamianej
state-machine CP.

### Konkretna rozbieżność DT: parent IRQ 41

W [modem-s5000ap-sipc-pdata.dtsi](./samsung-kernel/arch/arm64/boot/dts/samsung/modem-s5000ap-sipc-pdata.dtsi)
vendorowy child `mailbox_cp` ma zasób ISSR `0x15920000/0x180` oraz **parent
IRQ 41**. Ten numer jest przekazywany do `platform_get_irq(pdev, 0)` w
`mcu_ipc_probe()` i obsługuje `INTSR0/INTCR0`.

Osobny węzeł `modem_pdata` ma IRQ **375, 68, 67, 66** nazwane
`CP2AP_WAKEUP`/`DIT_*`; są to fizyczne źródła interfejsu modemu, a nie parent
IRQ kontrolera ISSR. Obecny stagingowy węzeł `modem-cpif` w
[exynos9820-common.dtsi](./u-boot/dts/upstream/src/arm64/exynos/exynos9820-common.dtsi)
ma tylko te cztery IRQ, więc nie odtwarza jeszcze IRQ 41.

Przed spięciem `link_device_shmem` trzeba zdecydować, gdzie odtworzyć parent
IRQ 41: jako osobny child `mailbox_cp`/adapter pod CPIF albo jako dodatkowy
zasób IRQ CPIF. Nie wolno użyć 375 jako zamiennika IRQ 41. Bez parent IRQ 41
można mapować i czytać ISSR, ale nie będzie poprawnego dispatchu CP→AP przez
`INTSR0`.

To rozdzielenie jest powtarzalne także w
`modem-s5000ap-dual-sipc-pdata.dtsi`: oba warianty S5000AP definiują osobny
child `mailbox_cp` z tym samym ISSR i IRQ 41. Jest to mocny argument za
modelowaniem mailboxa jako osobnego kontrolera/childa CPIF, a nie za
dopisaniem IRQ 41 do listy `CP2AP_WAKEUP`/`DIT_*`.

### SHM — uwagi do aktualnie tworzonego węzła

W stagingowym [s5000ap-shm.c](./modem-port/s5000ap-shm.c) probe odczytuje
offsety i rozmiary, ale obecnie nie waliduje relacji `offset + size` względem
rozmiaru bazowego `modem_if`. Przed udostępnieniem regionów trzeba odrzucać
przepełnienie arytmetyczne oraz regiony wychodzące poza właściwy zakres.

Najważniejszy wyjątek dotyczy `LOG`: tabela MEM podaje `log_offset = 0x0b900000`,
czyli dokładnie koniec zasobu `modem_if` o rozmiarze `0x0b900000`. `LOG` nie
jest więc regionem `base + log_offset` w bieżącym mapowaniu CPIF. Vendorowy DT
w [exynos9820-rmem_s5000ap.dtsi](./samsung-kernel/arch/arm64/boot/dts/samsung/exynos9820-rmem_s5000ap.dtsi)
ma dla niego osobny reserved-memory `cp_ram_logging` pod adresem
`0xfb900000`, rozmiar `0x02000000`. SHM powinien przechowywać LOG jako osobny
resource/uchwyt, a nie jako zwykły fragment `modem_if`.

Podział mapowania, który należy zachować:

```text
modem_if      → CP/VSS/L2B/IPC/VPARAM (offsety w głównej mapie)
modem_spare   → ZMC / CP_LINEAR_WA, osobna mapa
cp_ram_logging→ LOG, osobny reserved-memory
```

Samo zapisanie `log_offset` i `log_size` w strukturze SHM nie daje jeszcze
poprawnego dostępu do logu. Przed linkiem SIPC trzeba mieć osobne gettery i
jednoznaczny status `mapped/absent` dla każdego z tych trzech obszarów.

W aktualnym stagingowym SHM wartości są jedynie odczytywane z DT i wypisywane
w debugfs; nie istnieją jeszcze obiekty/gettery dla `IPC`, `VSS`, `VPARAM`,
`ZMC` ani `LOG`. API [s5000ap-cpif.h](./modem-port/s5000ap-cpif.h) zwraca
wcześniej tylko cztery regiony CPIF, z których `MODEM_IF` obejmował główną
mapę, ale nie `modem_spare` ani `cp_ram_logging`. Ten opis jest historyczny;
aktualne API ma trzy osobne źródła pamięci, lecz nadal trzeba zweryfikować
własność i lifetime mapowań oraz walidację zakresów. SHM nie jest jeszcze
gotową warstwą linku.

### Konwencja masek bitfieldów w API CPIF

Vendorowy DT podaje pola jako parę `mask` + `pos`, gdzie maska jest
**nieprzesunięta**. Przykład z `modem-s5000ap-sipc-pdata.dtsi`:
`sbi_cp_status_mask = <0xf>; sbi_cp_status_pos = <1>`.
Vendorowe `mbox_extract_value()` wykonuje zatem `(value >> pos) & mask`, a
`mbox_update_value()` czyści `mask << pos` i zapisuje `(value & mask) << pos`.

W aktualnym stagingowym
[s5000ap-cpif.c](./modem-port/s5000ap-cpif.c) `s5000ap_cpif_extract/update()`
używają maski bezpośrednio na rejestrze, mimo że jednocześnie przyjmują
`pos`. To jest niespójne z vendorowym kontraktem: przy przekazaniu wartości z
DT status CP będzie odczytany błędnie, a update może czyścić niewłaściwe bity.
Przed użyciem tych funkcji przez mailbox/link trzeba jednoznacznie ustalić
jedną konwencję (zalecana: nieprzesunięta maska + pozycja) i zabezpieczyć
read-modify-write blokadą CPIF. Samo mapowanie SHM nie powinno jeszcze
wykonywać żadnych update mailboxa.

### Vendorowe atrybuty io-device a profil minimalny

Vendorowe wpisy z [modem-s5000ap-sipc-pdata.dtsi](./samsung-kernel/arch/arm64/boot/dts/samsung/modem-s5000ap-sipc-pdata.dtsi)
mają następujące parametry:

```text
umts_ipc0: id 235, IPC_FMT, attrs 0x82 = ATTR_SBD_IPC | ATTR_SIPC5
umts_ipc1: id 236, IPC_FMT, attrs 0x82 = ATTR_SBD_IPC | ATTR_SIPC5
umts_rfs0: id 245, IPC_RFS, attrs 0x82 = ATTR_SBD_IPC | ATTR_SIPC5
umts_boot0: id 215, IPC_BOOT, attrs 0x02 = ATTR_SIPC5
```

To oznacza, że wcześniejsze zalecenie „pierwszy port bez SBD” wymaga
świadomego profilu portowego, a nie mechanicznego skopiowania vendorowego DT.
Jeżeli pierwszy transport ma używać legacy 4-MiB IPC ringa, FMT/RFS nie mogą
dostać `ATTR_SBD_IPC`; wtedy trzeba pominąć również `ul/dl_num_buffers`
charakterystyczne dla SBD i użyć `mld->dev[IPC_MAP_FMT]`/odpowiedniego
legacy RX/TX. Jeśli zamiast tego wybierany jest vendorowy SBD, trzeba najpierw
portować `create_sbd_link_device()` i jego ringi — nie wolno mieszać obu modeli
w jednym profilu.

Adresy w stagingowym U-Boot DT są zgodne z vendorowym reserved-memory:
`modem_if = 0xf0000000/0x0b900000`, `modem_spare = 0xd0000000/0x01600000`
i `cp_ram_logging = 0xfb900000/0x02000000`. Wszystkie trzy są jednak
siblingami w `reserved-memory`, a child `shared-memory` ma dziś dostęp tylko
do `MODEM_IF` przez singleton CPIF. Przed implementacją getterów trzeba
wybrać jeden jawny kontrakt:

- dodać do SHM phandle `memory-region` wskazujące główną mapę, spare i log,
  a w `reserved-memory` nadać tym węzłom etykiety; albo
- pozostawić mapowanie wyłącznie w CPIF i rozszerzyć publiczne API CPIF o
  osobne regiony `SPARE` i `RAM_LOG`.

Nie należy polegać na wyszukiwaniu siblinga po nazwie ani zakładać, że
`log_offset` automatycznie wskaże fizyczny adres logu.

### `reserved-memory` i lifetime urządzenia

Vendorowe `of_reserved_mem_device_init(dev)` w [modem_main.c](./samsung-kernel/drivers/misc/modem_v1/modem_main.c)
jest wywoływane dopiero po utworzeniu io-devices i służy przede wszystkim do
przypisania DMA operations. Nie jest ono samo w sobie getterem wirtualnej
mapy `no-map` pamięci. Dla SHM należy jawnie pobrać zasoby z phandli
`memory-region` (np. przez `of_reserved_mem_region_to_resource_byname()`),
zmapować je z właściwym atrybutem i trzymać lifetime mapowania w obiekcie
urządzenia SHM/CPIF.

`devm_of_reserved_mem_device_init()` można dodać osobno, jeżeli późniejszy
link będzie korzystał z DMA API, ale nie powinno być warunkiem samego
debug/read-only probe. Przy remove/error wszystkie mapy `modem_if`, `spare` i
`cp_ram_logging` muszą być zwalniane przez ten sam właściciel, który je
utworzył; nie należy mieszać singletona CPIF z globalnym `pdata` vendorowego
SHM.

### DT: `shared-memory` nie zastępuje `mif_pdata`

Vendorowy [modem-s5000ap-sipc-pdata.dtsi](./samsung-kernel/arch/arm64/boot/dts/samsung/modem-s5000ap-sipc-pdata.dtsi)
ma osobny węzeł `mif_pdata` kompatybilny z `sec_modem,modem_pdata`. Oprócz
IRQ `CP2AP_WAKEUP`/`DIT_*` zawiera on m.in. `mif,*`, mailbox indexes i
bitfields, `iodevs`, firmware offset oraz zasoby DIT/SYSREG. Stagingowy
`modem-cpif` ma obecnie tylko zasoby CPIF i child `shared-memory` z tabelą
regionów.

Nie należy traktować childa `shared-memory` jako zamiennika całego
`mif_pdata`: SHM ma opisywać mapę pamięci, a przyszły front-end modemu ma
osobno przechowywać konfigurację mailboxa, minimalne io-devices i state
machine. Najczytelniejszy model to CPIF jako właściciel rejestrów i pamięci,
child SHM jako właściciel regionów, oraz osobny modem/link child korzystający
z publicznych API obu warstw. Dzięki temu probe SHM nie odziedziczy
przypadkowo skutków ubocznych `modem_main`.

### Atrybut mapowania SHM i bariery

Vendorowe [shm_ipc.c](./samsung-kernel/drivers/misc/mcu_ipc/shm_ipc.c)
tworzy regiony przez `vmap()` z `pgprot_writecombine(PAGE_KERNEL)`, a nie
przez zwykłe mapowanie cachowane. W [link_device_shmem.c](./samsung-kernel/drivers/misc/modem_v1/link_device_shmem.c)
przy zapisie/odczycie deskryptorów i danych ringa występują jawne
`barrier()`. Stagingowe `devm_memremap(..., MEMREMAP_WC)` jest więc kierunkowo
zgodne, ale przed uznaniem SHM za gotowe trzeba potwierdzić, że wszystkie
gettery zwracają wskaźnik o tym samym atrybucie oraz że warstwa ringa zachowuje
kolejność: dane → barrier → wskaźnik/IRQ, a przy odbiorze odwrotnie.

Nie należy pozwolić, aby przyszły `link_device_shmem` używał zwykłych
wskaźników cachowanych do IPC ani zastępował bariery samym `readl/writel` z
ISSR; ISSR i pamięć danych to dwa różne obszary synchronizacji.

### Minimalny layout IPC przed SIPC5

Z [link_device_memory.h](./samsung-kernel/drivers/misc/modem_v1/link_device_memory.h)
i `remap_4mb_map_to_ipc_dev()` wynika, że pierwsza część regionu `IPC` jest
mapą 4 MiB, a nie dowolnym buforem:

```text
IPC + 0x00000000  magic (0xAA po aktywacji) / access
IPC + 0x00000008  FMT TX/RX head + tail
IPC + ...         opcjonalne RAW head/tail (zależne od konfiguracji)
IPC + reserved    pola sterujące/clock table
IPC + ...         FMT TX 4 KiB, FMT RX 4 KiB
IPC + ...         RAW TX/RX (w profilu bez legacy QoS)
```

Offsety buforów nie mogą być ręcznie skopiowane bez wybrania profilu Kconfig:
`CONFIG_MODEM_IF_LEGACY_QOS` zmienia rozmiar `reserved` i dodaje dwa bufory
RAW high-priority, przesuwając wszystkie kolejne pola. Pierwszy port powinien
zamrozić jeden profil (bez legacy QoS, bez RAW/SBD) i mieć test struktury oraz
rozmiarów przed użyciem wskaźników.

`magic/access` oraz head/tail są polami współdzielonymi. `SHM probe` może je
opisać jako adresy, ale nie powinien ich zerować ani ustawiać `MEM_IPC_MAGIC`
przy probe. Vendor robi `set_access(0)`, resetuje wszystkie head/tail, potem
ustawia `magic=0xAA` i `access=1` dopiero w sekwencji reset/start linku.
Wczesny zapis tych pól przed gotowym CP/SIPC może stworzyć pozornie aktywny
transport i utrudnić diagnostykę.

### Rozdzielenie `boot_base` i `ipc_base`

W vendorowym probe [link_device_shmem.c](./samsung-kernel/drivers/misc/modem_v1/link_device_shmem.c)
nie ma jednego uniwersalnego wskaźnika SHM:

```text
boot_base = modem_if + 0
boot_size = cp_size + vss_size
ipc_base  = modem_if + ipc_offset
ipc_size  = ipc_size
vss_base  = modem_if + vss_offset
```

`boot_base` służy później do kopiowania obrazu CP, a `ipc_base` do layoutu
ringów i `magic/access`; nie wolno używać `ipc_base` jako miejsca na firmware
ani odwrotnie. SHM może przygotować oba deskryptory bez zapisu, ale funkcja
bootująca musi dostać wyłącznie `boot_base` i sprawdzać `m_offset/len` względem
`boot_size`.

Pełny vendorowy `link_device_shmem` wymaga ponadto `shm_get_acpm_region()` i
`ACPM` do tabel/obsługi dumpów. Nie jest to jednak zależność pierwszego
minimalnego profilu FMT/RFS/BOOT: ACPM, DVFS, dump i QoS powinny być osobnymi
opcjonalnymi warstwami, aby brak ich mapy nie blokował walidacji podstawowego
IPC ringa.

### `modem_ctrl_s5000ap`: granica między przygotowaniem a startem CP

Analiza [modem_ctrl_s5000ap.c](./samsung-kernel/drivers/misc/modem_v1/modem_ctrl_s5000ap.c)
potwierdza, że vendorowe `s5000ap_on()` jest operacją startową, a nie
bezpiecznym probe. W jednej funkcji wykonuje ono:

1. `exynos_cp_init()` (w konfiguracji bez secure boot),
2. `init_mailbox_regs()` i ustawienie bitu PDA/AP status,
3. zapis `AP2CP_CFG = 1`, albo `cal_cp_init()`/`cal_cp_reset_release()`.

Następnie `s5000ap_boot_on()` uruchamia `ld->boot_on()` i czeka na niezerowy
status CP, a `s5000ap_boot_off()` czeka na `init_cmpl` i dopiero oznacza modem
`ONLINE`. W porcie trzeba rozdzielić to na trzy jawne fazy:

```text
probe: mapy + mailbox config + SIPC objects, CP OFFLINE, zero zapisów startowych
prepare: firmware/boot map + kontrolowane wyzerowanie ringów + AP status
release: AP2CP_CFG / reset-release / secure verification, tylko jawne ioctl/debugfs
```

`modem_on` nie może być automatycznie wywołane przez probe SHM ani rejestrację
misc devices. Dopóki nie istnieje pełny `link_device` z działającym mailboxem,
IPC ringiem i ścieżką CP→AP, nie wolno przenosić `s5000ap_on()` wprost ani
wywoływać `AP2CP_CFG`, SMC i reset-release.

### Minimalne ID kanałów SIPC5

Z [modem_v1.h](./samsung-kernel/drivers/misc/modem_v1/modem_v1.h) wynika, że
minimalne urządzenia nie używają kanałów `0/1`:

```text
IPC_BOOT → SIPC5_CH_ID_BOOT_0 = 215
IPC_FMT  → SIPC5_CH_ID_FMT_0  = 235
IPC_RFS  → SIPC5_CH_ID_RFS_0  = 245
```

`modem_main` przypisuje FMT0 do `modemctl->iod`, a BOOT0 do
`modemctl->bootd`; te role trzeba zachować w minimalnym profilu. Kanał RFS0
pozostaje zwykłym urządzeniem misc. Nie wolno tworzyć profilu z arbitralnymi
ID `0/1`, bo parser i demultiplekser SIPC5 rozpoznają zakresy 215/235/245.

Przy odbiorze trzeba walidować kolejno: bit startu, dostępność minimalnego
headera, długość ramki nie mniejszą od headera, długość nieprzekraczającą
bufora ringa oraz padding 8-bajtowy. Dopiero po tych sprawdzeniach wolno
odczytać kanał i przekazać payload do FMT/RFS/BOOT. `sipc5_get_frame_len()` w
vendorowym nagłówku wykonuje bezpośredni odczyt 16/32-bitowy; port mainline
powinien dodatkowo uwzględnić bezpieczny odczyt little-endian i nie wyrabiać
wskaźników poza `ipc_size`.

`init_mailbox_regs()` jest niebezpieczne jako część samego adaptera:
vendorowa implementacja zeruje pętlą wszystkie **64** wartości ISSR, a dopiero
potem zapisuje do `mbx_ap2cp_united_status` flagi ramdumpu, detekcji SIM,
rewizji sprzętu i typu urządzenia. Analogiczny zapis występuje w ścieżce
`modem_resume()`. Te operacje mogą niszczyć stan CP, jeśli zostaną wykonane po
jego uruchomieniu, dlatego pierwszy CPIF/SHM/SIPC powinien tylko przechowywać
konfigurację i odczytywać mailbox. Inicjalizacja wartości AP musi być osobnym,
jawnie kontrolowanym krokiem po przygotowaniu całego linku.
### `modem_main` ma skutki uboczne jeszcze przed utworzeniem linku

W vendorowym [modem_main.c](./samsung-kernel/drivers/misc/modem_v1/modem_main.c)
`create_modemctl_device()` wywołuje `s5000ap_init_modemctl_device()` zanim
`modem_probe()` utworzy `link_device` i io-devices. Ta funkcja:

- pobiera fizyczny IRQ 0 węzła `modem_pdata` (dla S5000AP jest to IRQ 375,
  nazwane `CP2AP_WAKEUP`) i rejestruje handler `CP_WDT`, choć pozostawia go
  początkowo wyłączonego;
- rejestruje callback `LTE_ACTIVE` przez `mbox_request_irq()` na kanale
  `irq_cp2ap_active` (DT: kanał 3);
- mapuje `AP2CP_CFG` i tworzy sysfs SIM.

W mainline nie należy kopiować tej kolejności bez rozdzielenia obiektu stanu
od aktywnych handlerów. Bezpieczna kolejność to: utworzyć dane kontrolera i
odczytać konfigurację → zbudować CPIF/SHM/link → dopiero przy kontrolowanym
prepare/release podłączyć CP_WDT, LTE_ACTIVE, status i pozostałe callbacki.
Sam fakt, że CP_WDT jest początkowo disabled, nie usuwa skutku ubocznego
`request_irq()` ani ryzyka błędnego podpięcia IRQ 375 jako mailbox parent IRQ.

Vendorowy `mif,link_attrs = <0x7C9>` faktycznie zawiera
`LINK_ATTR_SBD_IPC` oraz atrybuty boot/dump i `DPRAM_MAGIC`. Przy włączonym
SBD `create_sbd_link_device()` nie tylko zmienia ścieżkę wysyłania: buduje
tabele kanałów i deskryptorów, inicjalizuje SBD ringi, a w `CP_LINEAR_WA`
wylicza `shmem_size` z dodatkowym offsetem `0x4900000` prowadzącym do mapy
ZMC. To jest osobny kontrakt pamięci i nie może być domieszany do prostego
legacy `IPC_MAP_FMT`.

Wniosek dla portu: najpierw wybrać i jasno oznaczyć profil legacy bez SBD
(FMT/RFS/BOOT przez 4-MiB mapę), a dopiero po uzyskaniu stabilnej wymiany
SIPC portować SBD wraz z tabelami deskryptorów, ZMC i jego kontrolą granic.
Jeśli celem będzie pełna zgodność z vendorowym `0x7C9`, trzeba przenieść
cały `link_device_memory_sbd.c`/`sbd.h` jako osobny etap, a nie tylko ustawić
bit `ATTR_SBD_IPC` w DT.

### Firmware i secure boot — kolejność operacji

W vendorowym [link_device_shmem.c](./samsung-kernel/drivers/misc/modem_v1/link_device_shmem.c)
`shmem_xmit_boot()` tylko waliduje zakres `m_offset/len` i kopiuje firmware do
`boot_base`; nie jest jeszcze weryfikacją podpisu ani zwolnieniem CP. Dopiero
`shmem_security_request()`:

1. pobiera parametry przez `shm_get_security_param2/3()`;
2. opcjonalnie liczy CRC obrazu;
3. w konfiguracji secure boot może wykonać `cal_cp_init()`;
4. wywołuje SMC i obsługuje `CP_CHECK_SIGN_NOT_FINISH` przez pętlę
   `MODE_CP_CHECK_CONTINUE`.

Bezpieczny port powinien zachować rozdział:

```text
map SHM → parse TOC/MEM → copy firmware do boot_base
→ validate bounds/CRC/parametry → jawny secure verification przez SMC
→ dopiero potem AP2CP_CFG/reset-release → oczekiwanie CP status
```

Nie wolno wykonywać SMC, `cal_cp_init()` ani `AP2CP_CFG` podczas probe SHM,
rejestracji linku lub rejestracji misc devices. W szczególności parametr
`CP_LINEAR_WA` może zmieniać `msr.mode` o fizyczną bazę CP; nie należy
upraszczać tego do zwykłego `mode=0` ani traktować błędu secure jako dowodu,
że sama mapa pamięci jest błędna.

### Diagnostyka kodów SMC

Enum `smc_error_flag` w [link_device_shmem.c](./samsung-kernel/drivers/misc/modem_v1/link_device_shmem.c)
ustala, że `0x13` (decimal 19) oznacza dokładnie `CP_INVALID_CP_BASE`.
Sąsiednie kody rozróżniają m.in. `CP_WRONG_BL_SIZE` (5),
`CP_MEM_OUT_OF_RANGE` (6), `CP_NOT_WORKING` (11), `CP_NOT_VALID_MAGIC` (14),
`CP_CORRUPTED_CP_MEM_INFO` (20) i błędy stanu weryfikacji podpisu. Przy
diagnostyce trzeba więc najpierw sprawdzić tryb, bazę i parametry SMC, a osobno
TOC/MEM, zakres obrazu i stan mailboxa. Wartość `0x51008` nie ma odpowiednika
w tym enumie i nie powinna być bez dodatkowego logu przypisywana do konkretnej
przyczyny z tej tabeli.

### Parametry SMC — nie są zwykłymi offsetami

Z `shm_get_security_param2/3()` wynika następująca semantyka argumentów:

| tryb | `param2` | `param3` |
|---|---|---|
| normal `0` | rozmiar bootloadera | rozmiar main binary |
| dump `1` | rozmiar bootloadera | fizyczna baza CP albo `CP + ipc_off` zależnie od secure/nonsecure |
| re-init `2` | `0` | `0` |
| manual `7` | fizyczna baza CP + rozmiar bootloadera | rozmiar main binary |

Przy aktywnym `use_cp_memory_map` vendor dodatkowo ORuje fizyczną bazę CP do
`msr.mode` dla trybu normalnego. Dlatego wcześniejsze ręczne próby z samym
`mode=0` albo z bazą `0xf0000000` nie są równoważne pełnej sekwencji: wymagane
są poprawne rozmiary z TOC, właściwy tryb, flaga mapy CP i oczekiwany adres
przez TrustZone. Adapter SHM powinien najpierw zweryfikować te parametry
arytmetycznie i nie udostępniać SMC, dopóki nie ma kompletnego obrazu oraz
jednoznacznego mapowania CP/AP.

### Lifecycle CPIF → child SHM

Aktualny stagingowy [s5000ap-cpif.c](./modem-port/s5000ap-cpif.c) zapisuje
`s5000ap_cpif_default` przed `devm_of_platform_populate()`, a jego
`s5000ap_cpif_remove()` usuwa debugfs, lecz nie zeruje singletona. Child SHM
wyszukuje rodzica przez `s5000ap_cpif_get_default()`, więc po unload/reprobe
może otrzymać nieaktualny wskaźnik albo wejść w konflikt z kolejną instancją.

Przed uznaniem SHM za gotowe trzeba ustalić własność rodzica przez standardowy
`dev_get_drvdata(dev->parent)`/regmap albo przynajmniej wyczyścić singleton
atomowo w remove i przy błędzie populate. Child powinien być usunięty przed
zwolnieniem CPIF, a API regionów nie może zwracać obiektu po rozpoczęciu
teardownu.

### Korekta stanu DT po ostatniej zmianie

Powyższa uwaga o brakujących zasobach dotyczyła stanu przed ostatnią zmianą.
Aktualny [exynos9820-common.dtsi](./u-boot/dts/upstream/src/arm64/exynos/exynos9820-common.dtsi)
ma już sześć zasobów CPIF (`modem-if`, `modem-spare`, `cp-ram-log`) oraz pięć
IRQ, w tym `MAILBOX_CP = 41`. Dzięki temu nowy CPIF może mapować wszystkie
trzy źródła pamięci i zarejestrować parent IRQ mailboxa.

Nadal niespójny jest stagingowy fragment
[exynos9820-beyond1lte-s5000ap-cpif.dtsi](./modem-port/exynos9820-beyond1lte-s5000ap-cpif.dtsi),
który zawiera tylko cztery zasoby i cztery IRQ oraz ma `status = "disabled"`.
Przed użyciem tego fragmentu trzeba zsynchronizować go z aktualnym DT albo
jednoznacznie ustalić, że źródłem testowego DT jest wyłącznie
`exynos9820-common.dtsi`. Nie wolno testować jednego wariantu i diagnozować
drugiego.

Występuje także różnica w kodowaniu triggerów IRQ: aktualny
`exynos9820-common.dtsi` opisuje `MAILBOX_CP`, `CP2AP_WAKEUP` i `DIT_*` jako
`<0 irq 4>`, natomiast stagingowy fragment
`exynos9820-beyond1lte-s5000ap-cpif.dtsi` nadal ma stare cztery wpisy z flagą
`0`. Przed testem trzeba użyć jednego źródła DT i potwierdzić, że typ triggera
jest zgodny z kontrolerem GIC oraz vendorowym `mailbox_cp`; inaczej wynik
braku/przerywania CP→AP może wynikać wyłącznie z różnicy DT.

### Code-review nowej implementacji SHM/CPIF

W aktualnym [s5000ap-shm.c](./modem-port/s5000ap-shm.c) warto doprecyzować
status probe przed podłączeniem linku:

1. `shm_place()` zwraca błędy, ale probe ignoruje wszystkie kody zwrotne.
   W efekcie może zwrócić sukces z niegotowymi `BOOT`, `IPC` albo `VSS`.
   Regiony wymagane przez minimalny link powinny powodować błąd probe, a
   opcjonalne `LOG`/`ZMC` powinny mieć jawny stan `absent`.
2. `cp_size + vss_size` powinno być sprawdzane przez
   `check_add_overflow()` przed przekazaniem do `shm_place()`.
3. `LOG` jest mapowany przez `min(log_size, log_region_size)`. Ciche
   skrócenie zmienia kontrakt regionu; przy różnicy rozmiarów lepiej oznaczyć
   LOG jako niezgodny/niegotowy i wypisać oba rozmiary.
4. `log_offset` jest odczytywany z DT, ale celowo nieużywany. Należy przynajmniej
   zweryfikować, że odpowiada końcowi `modem_if`, aby wykryć niespójny obraz
   MEM/DT.

W nowym [s5000ap-cpif.c](./modem-port/s5000ap-cpif.c) parser MEM nie wykonuje
już wcześniejszej walidacji ciągłości kolejnych binów ani specjalnego wyjątku
`CMZ/ZMC`. Przywrócenie tej walidacji jest potrzebne, aby `map_valid=1` nie
oznaczało tylko poprawnego tagu `MEM`, lecz również poprawne granice tabeli.
Trzeba też zabezpieczyć odejmowanie `cp_size - 0xa0 - sizeof(map)` przed
underflow dla uszkodzonej/krótkiej mapy.

### Re-audyt 2026-12-21

Ponowny odczyt plików po ostatnich zmianach pokazuje, że powyższe punkty są
nadal otwarte: wszystkie wywołania `shm_place()` w probe ignorują wynik,
`LOG` nadal używa `min_t()`, a parser CPIF nadal nie sprawdza ciągłości,
przepełnienia offsetu/rozmiaru każdego binu ani bezpiecznego odejmowania przed
porównaniem `boot_offset`. Nie traktować tego jako zweryfikowanej gotowości
SHM — debugfs może pokazać częściową mapę, ale link nie powinien jeszcze
uzyskać dostępu do regionów na podstawie samego `probe == 0`.

### Historyczna rozbieżność CPIF API ↔ DT (stan sprzed korekty)

Poniższy opis dotyczy stanu sprzed ostatniej korekty DT. Po rozszerzeniu
stagingowego CPIF o `s5000ap_cpif_memory()` i parent mailboxa
driver oczekuje w probe zasobów nazwanych `modem-spare`, `cp-ram-log` oraz IRQ
`MAILBOX_CP`. Obecny węzeł CPIF w
[exynos9820-common.dtsi](./u-boot/dts/upstream/src/arm64/exynos/exynos9820-common.dtsi)
ma nadal tylko cztery zasoby pamięci (`pmu`, `issr`, `ap2cp-cfg`, `modem-if`)
i IRQ `CP2AP_WAKEUP`, `DIT_BUS_ERR`, `DIT_RX_DONE`, `DIT_TX_DONE`.

Skutek bieżącego stanu:

- `modem_if` mapuje się poprawnie;
- `modem_spare` i `cp_ram_logging` pozostają niedostępne dla CPIF, więc SHM
  nie utworzy poprawnych regionów `ZMC`/`LOG`;
- `MAILBOX_CP` nie zostaje pobrany, więc `INTSR0` nie ma parent IRQ i kanały
  CP→AP nie będą dispatchowane.

Wniosek pozostaje przydatny jako warunek weryfikacyjny: nie wolno uznać samego
komunikatu `SHM gotowe` za pełną gotowość, jeśli status pokazuje brak
`modem-spare`, `cp-ram-log` lub `MAILBOX_CP`. Aktualny stan opisuje sekcja
„Korekta stanu DT po ostatniej zmianie” powyżej.

### SHM API musi rozróżniać adres AP i adres CP

Nowy [s5000ap-shm.c](./modem-port/s5000ap-shm.c) przechowuje
`zmc_cp_addr = 0x50000000`, ale publiczne `s5000ap_shm_region()` zwraca tylko
wskaźnik AP oraz rozmiar. Dla ZMC są to dwie różne przestrzenie:

```text
AP mapping: 0xd0000000
CP_LINEAR_WA: 0x50000000
```

Przyszły SBD, secure boot i ewentualne deskryptory muszą dostać jawny
deskryptor zawierający co najmniej `ap_virt/ap_phys`, `cp_addr`, `size` i
atrybut mapowania. Sam wskaźnik AP nie wystarcza do wyliczenia adresu, który ma
zobaczyć CP; nie należy też zakładać, że `virt_to_phys()` na `devm_memremap()`
odtworzy adres CP_LINEAR_WA.

### Accessory dla pamięci write-combine

Nowe API `s5000ap_shm_region()` zwraca zwykły `void *`, podczas gdy vendorowy
legacy ring korzysta z `ioread32/iowrite32` dla head/tail oraz z kopiowania
danych przez wskaźnik write-combine. Przed portem linku trzeba ustalić jeden
kontrakt accessorów:

- head/tail/magic/access przez jawne funkcje odczytu/zapisu 32-bitowego;
- payload przez funkcje kopiujące do/z regionu WC;
- `barrier()`/`smp_mb()` w tych samych miejscach co vendorowy ring.

Nie należy mieszać bezpośrednich dereferencji `void *`, `ioread32`, `readl`
i `writel` bez opisania, który region jest `__iomem`, a który pochodzi z
`memremap(MEMREMAP_WC)`. Inaczej można uzyskać poprawny debugfs odczyt, ale
niespójne head/tail podczas pierwszej wymiany SIPC.

### Wyłączna własność ISSR i IRQ 41

Nowy CPIF podczas probe sam zapisuje `INTMR0`/`INTCR0` i rejestruje parent IRQ
`MAILBOX_CP`. Musi więc być jedynym właścicielem zasobu ISSR oraz IRQ 41.
Nie wolno równolegle wiązać tego samego węzła z vendorowym `mcu_ipc`, ponieważ
oba sterowniki mogłyby czytać i kasować `INTSR0/INTCR0`, zmieniać maski i
odbierać kanały nawzajem. W docelowym mainline należy wybrać jeden adapter
MCU-IPC/CP mailbox; CPIF nie powinien udawać dodatkowego klienta istniejącego
kontrolera.

### Aktualna kolejność następnych zmian

Na podstawie bieżącego kodu i DT następne zmiany powinny iść w tej kolejności:

1. **Ustalić jedno DT źródłowe** — zsynchronizować stagingowy fragment z
   `exynos9820-common.dtsi`, w tym sześć zasobów pamięci, `MAILBOX_CP = 41`
   i kodowanie triggerów IRQ.
2. **Domknąć CPIF/SHM read-only** — propagować błędy `shm_place()`, wymusić
   poprawne `BOOT/IPC/VSS`, odrzucać niezgodny LOG, dodać overflow/bounds oraz
   przywrócić ciągłość MEM z wyjątkiem ZMC.
3. **Ustalić lifetime/API** — zastąpić globalne singletony relacją parent/child
   albo zabezpieczyć je atomowo; eksportować deskryptor AP/CP dla ZMC i jawne
   accessors dla pamięci WC.
4. **Wyczyścić artefakty Kbuild** — po zmianach źródeł zbudować oba moduły w
   jednym wywołaniu Kbuild i zweryfikować nowe symbole/depends; starych `.ko`,
   `Module.symvers` i `*.mod.c` nie używać.
5. **Dopiero potem portować transport** — wybrać jawnie legacy 4-MiB IPC albo
   pełny SBD; nie ustawiać `ATTR_SBD_IPC` bez portu deskryptorów/ZMC.
6. **Na końcu modem control/secure boot** — mailbox callbacks, firmware copy,
   parametry SMC, `AP2CP_CFG` i reset-release pozostają osobną fazą z jawnym
   uruchomieniem.

### Zakres obecnych testów i dokumentacji

`modem-port/test_mem_map.py` sprawdza tag TOC/MEM, liczbę binów i ciągłość
zwykłych binów z wyjątkiem ZMC, ale nie pokrywa jeszcze:

- bounds/overflow względem `modem_if` i `cp_ram_logging`;
- bezpiecznego `boot_offset` dla krótkiego/uszkodzonego obrazu;
- zgodności rozmiarów LOG z reserved-memory;
- rozdzielenia adresu AP/CP dla ZMC;
- parent IRQ 41 i dispatchu kanałów mailboxa.

To jest test parsera firmware, nie test gotowości SHM/CPIF. Dodatkowo
[README.md](./modem-port/README.md) nadal opisuje stary kontrakt czterech
zasobów i brak parent mailboxa. Przed przekazaniem etapu jako gotowego trzeba
albo zaktualizować dokumentację, albo jasno oznaczyć ją jako historyczny opis
stagingu.

Poza README także [MODEM-INVESTIGATION-CODEX.md](./MODEM-INVESTIGATION-CODEX.md)
ma historyczne założenia: opisuje cztery zasoby CPIF, `status = "disabled"`
oraz tylko IRQ 375. Nie należy używać tych fragmentów jako bieżącego opisu
DT; aktualnym źródłem ustaleń jest ten handoff oraz rzeczywisty
`exynos9820-common.dtsi`.

README ma również nieaktualny opis granicy bezpieczeństwa: przykładowy node
jest tam `status = "disabled"`, ma cztery zasoby i tylko `CP2AP_WAKEUP`,
podczas gdy aktualny główny DT zawiera aktywny node z sześcioma zasobami,
`MAILBOX_CP` i dodatkowymi IRQ. Dopóki README nie zostanie zsynchronizowane,
nie może służyć jako instrukcja wyboru obrazu DT ani jako dowód, że node nie
zostanie zbindowany podczas bootu.

Statyczny diff symboli jest jednoznaczny: aktualny CPIF eksportuje
`s5000ap_cpif_mmio`, `s5000ap_cpif_memory`, `s5000ap_cpif_request_channel`,
`s5000ap_cpif_free_channel` i `s5000ap_cpif_raise_channel`, natomiast stare
`Module.symvers` zawiera `s5000ap_cpif_region` oraz `s5000ap_cpif_request_irq`.
Stary `s5000ap-shm.mod.c` wymaga `s5000ap_cpif_region`, więc nie opisuje
bieżącego źródła [s5000ap-shm.c](./modem-port/s5000ap-shm.c). To jest tylko
stale Kbuild output; nie należy na jego podstawie wnioskować o błędzie API
źródeł ani próbować ładować tych artefaktów jako aktualnej pary modułów.

### Artefakty Kbuild są nieaktualne względem źródeł

`modem-port/Makefile` poprawnie deklaruje oba moduły (`s5000ap-cpif` i
`s5000ap-shm`), a SHM ma zależność od CPIF. Jednak wygenerowane artefakty
`*.mod.c`, `Module.symvers` i istniejące obiekty nadal zawierają poprzedni
symbol `s5000ap_cpif_region`, podczas gdy aktualne źródła używają
`s5000ap_cpif_memory`. W związku z tym obecne `.ko`/symvers nie są dowodem,
że bieżący kod się składa ani że eksporty API są zgodne. Po zakończeniu zmian
Claude powinien wykonać czysty Kbuild obu modułów i dopiero wtedy sprawdzić
`modinfo`/zależności; do tego czasu artefakty traktować jako stale.
