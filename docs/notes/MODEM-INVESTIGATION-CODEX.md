# Galaxy S10 modem — notatki Codex

## Stan potwierdzony eksperymentalnie

- Urządzenie: Galaxy S10 / Exynos 9820, CP S5000AP.
- Telefon działa z postmarketOS na kernelu `7.4.0-rc6`.
- Firmware modemu jest obecne w pamięci CP pod `0xf0000000` i zaczyna się od `TOC | BOOT | MAIN`.
- [radio-modem.bin](./radio-modem.bin) ma 50 MiB i odpowiada zawartości CP memory; segmenty z TOC:
  - BOOT: rozmiar `0x1ff0`,
  - MAIN: rozmiar `0x262cd40`.
- Moduł [cp-poc/s10cp.c](./cp-poc/s10cp.c) ładuje się poprawnie i może odczytywać PMU, mailbox oraz pamięć CP.
- `init` ustawia domenę CP:
  - `CP_CONFIGURATION=1`,
  - `CP_STATUS=1`,
  - `CP_CTRL_S=0x8`.
- Przed startem CP mailbox pozostaje pusty, a CP nie zgłasza statusu w `ISSR[3]`.

## Najważniejszy wynik testu

USB-Ethernet nie jest przyczyną problemu. Test przez Wi-Fi wykazał:

1. `mboxw 0x20` — system i Wi-Fi pozostają stabilne.
2. `release` — przestaje odpowiadać zarówno USB, jak i Wi-Fi; telefon zawiesza się na poziomie systemu/SoC.

Wniosek: `AP2CP_CFG=1` zwalnia CP w nieprzygotowanym stanie i powoduje twarde zawieszenie. Modem nie próbuje wtedy „podłączyć się jako urządzenie USB”; reset USB jest skutkiem ubocznym zawieszenia AP/CP.

## Błędy z TrustZone

- `secure 0 0x1ff0 0x262cd40` zwróciło `0x13`, czyli `CP_INVALID_CP_BASE`.
- Po dodaniu bazy `0xf0000000` zwróciło `0x51008`; nie należy tego traktować jako udanego startu, bo mailbox nadal był pusty.

Oryginalny sterownik Samsunga dodaje bazę CP w `shmem_security_request()` i wcześniej wykonuje `init_mailbox_regs()` oraz ustawia bit `PDA active` w `ISSR[2]`.

## Zmiana wprowadzona przez Codex

W [cp-poc/s10cp.c](./cp-poc/s10cp.c) dodano:

- komendę `mboxinit`, która zeruje mailbox i ustawia `ISSR[2] = 0x20`,
- automatyczne dołączanie `CPMEM_BASE` do normalnego `secure`,
- blokadę `release`, jeśli wcześniej nie wykonano `mboxinit`.

To jest zabezpieczenie diagnostyczne, nie pełny sterownik modemu.

## Zalecana ścieżka dalszej pracy

1. Zbudować i zainstalować nowy moduł `s10cp`.
2. Po starcie telefonu wykonać tylko odczyt `status`, `cppeek`, `mboxread`.
3. Wykonać `mboxinit` i sprawdzić, czy system pozostaje stabilny.
4. Nie wykonywać jeszcze `release` bez przygotowania całej sekwencji SIPC.
5. Przenieść z [samsung-kernel/drivers/misc/modem_v1/](./samsung-kernel/drivers/misc/modem_v1/) do obecnego kernela:
   - `init_mailbox_regs()` i konfigurację statusów z Device Tree,
   - `shm_ipc` z mapą `IPC/VSS/VPA/LOG/ZMC`,
   - obsługę `link_device_shmem` i SIPC5,
   - kontroler `S5000AP`, reset, watchdog i przerwania CP→AP,
   - dopiero na końcu userspace/RIL/ModemManager.

Pełna integracja sterownika SHMEM/SIPC jest właściwym kierunkiem; samo ręczne zwolnienie CP przez debugfs jest zbyt niskopoziomowe i może zawieszać cały telefon.

## Mapa minimalnej integracji kernela

Z `samsung-kernel/drivers/misc/modem_v1/Kconfig` wynika, że dla S5000AP minimalny łańcuch to:

```text
MCU_IPC
  └── SHM_IPC
        └── LINK_DEVICE_SHMEM
              └── UMTS_MODEM_S5000AP
                    └── SEC_MODEM_S5000AP
                          └── SEC_SIPC_MODEM_IF
```

Wymagane elementy funkcjonalne dla pierwszego portu:

- `MCU_IPC` — mailbox Exynos, 16 kanałów AP↔CP;
- `SHM_IPC` — mapowanie `modem_if` i parsowanie tabeli pamięci CP;
- `LINK_DEVICE_SHMEM` — transport SIPC5 przez shared memory;
- `UMTS_MODEM_S5000AP` / `SEC_MODEM_S5000AP` — sekwencja zasilania, resetu i bootu CP;
- `CP_SECURE_BOOT` — SMC `0x82000700` i weryfikacja obrazu;
- Device Tree z `modem_if`, `cp_ram_logging`, `modem_spare`, `mif_pdata` oraz węzłem `shmem`.

Na początku portu należy wyłączyć opcjonalne akceleracje (`CP_ZEROCOPY`, DIT, packet processor, GRO) i uruchomić prosty transport SIPC5. Dopiero po uzyskaniu `CP status` w mailboxie można dodawać SBD/NAPI i interfejs sieciowy.

Obecny kernel `kernel-src` nie zawiera tych sterowników ani starych interfejsów mailboxa, dlatego port będzie wymagał warstwy kompatybilności dla API platform-device, mailbox/IRQ i PMU CP — nie jest to proste włączenie kilku opcji w configu.

## Wynik pierwszego porównania z obecnym upstreamem

`kernel-src` ma `CONFIG_EXYNOS_MBOX` i `drivers/mailbox/exynos-mailbox.c`, ale ten sterownik obsługuje wyłącznie mailbox APM (`google,gs101-mbox` / `samsung,exynos850-mbox`) i kanały doorbell. Nie jest to CP mailbox S5000AP z bazą `0x15920000` oraz rejestrami ISSR.

Dlatego port powinien zacząć się od małej warstwy `s5000ap-cpif`:

1. `platform_driver` dla węzła `sec_modem,modem_pdata`;
2. `devm_ioremap_resource()` dla PMU CP, mailboxa i `AP2CP_CFG`;
3. osobny kontroler ISSR z odczytem/zapisem 16 rejestrów;
4. IRQ CP→AP z Device Tree (`CP2AP_WAKEUP`, `DIT_*`);
5. parser mapy pamięci `MEM` z firmware;
6. dopiero potem właściwy `link_device_shmem` i SIPC5.

Nie należy na tym etapie używać generycznego `CONFIG_EXYNOS_MBOX` jako zamiennika ISSR — ma inny model sprzętowy i nie zapewni komunikacji z S5000AP.

## Stagingowy kod portu

Pierwszy kod tej warstwy znajduje się w [modem-port/s5000ap-cpif.c](./modem-port/s5000ap-cpif.c), z kontraktem Device Tree opisanym w [modem-port/README.md](./modem-port/README.md). Sterownik:

- mapuje cztery zasoby: PMU, ISSR, `AP2CP_CFG` i `modem_if`;
- parsuje TOC oraz tabelę `MEM` z firmware;
- rejestruje obserwację IRQ `CP2AP_WAKEUP`;
- udostępnia bezpieczny odczyt debugfs `s5000ap_cpif/status`;
- nie zapisuje `AP2CP_CFG` i nie uruchamia CP.

Przed włączeniem `SHM_IPC` trzeba dodać do Device Tree właściwe cztery zasoby i wszystkie IRQ CP. Dopiero gdy ten stagingowy driver poprawnie sonduje i raportuje mapę `IPC/VSS/L2B/VPA/LOG`, można dołączać transport SIPC5.

## Walidacja builda

- Fragment DTB `exynos9820-beyond1lte` kompiluje się przez `dtc`; węzeł
  `modem-cpif` jest obecny i ma `status = "disabled"`.
- Pełny kernel w tymczasowym worktree z konfiguracją postmarketOS wygenerował
  `Module.symvers`.
- Stagingowy moduł został zlinkowany przez `modpost` jako
  [s5000ap-cpif.ko](./modem-port/s5000ap-cpif.ko).
- `modinfo` potwierdza alias OF:
  `samsung,exynos9820-s5000ap-cpif`.

Pierwszy moduł z testowego worktree miał vermagic z hashem lokalnego checkoutu
i został odrzucony przez `module_layout`. Po przeniesieniu źródła do procesu
`pmbootstrap` powstał pakietowy moduł z dokładnym vermagic `7.4.0-rc6`.

## Aktualny stan integracji testowej

- Driver `s5000ap-cpif` został dodany do pakietu kernela budowanego przez
  `pmbootstrap`; APK zawiera `s5000ap-cpif.ko.zst` z vermagic `7.4.0-rc6`.
- APK został zainstalowany na telefonie i `modprobe s5000ap_cpif` kończy się
  sukcesem. Brak debugfs po załadowaniu jest obecnie oczekiwany, ponieważ
  telefon nadal bootuje poprzedni DTB z węzłem CPIF wyłączonym.
- U‑Boot został przebudowany z węzłem CPIF aktywnym. Binaria testowe są w
  [u-boot/u-boot.bin](./u-boot/u-boot.bin) i [u-boot/u-boot.dtb](./u-boot/u-boot.dtb);
  `fdtdump` potwierdza `status = "okay"` oraz cztery zasoby i IRQ 375.
- Nowego bootloadera nie flashowano automatycznie. Po jego uruchomieniu
  pierwszym testem będzie wyłącznie `probe`, odczyt debugfs/status i parser
  `MEM`; nie będzie `release`, SMC startu ani zapisu AP2CP_CFG.
- Przygotowano testowy obraz [boot-cpif-test.img](./u-boot/boot-cpif-test.img)
  zawierający nowy U‑Boot/DTB. Jest gotowy do ręcznego flashowania na partycję
  `boot`, ale operacja zapisu nie została wykonana automatycznie.
- Przygotowano również [flash-boot-cpif-test.sh](./flash-boot-cpif-test.sh).
  Skrypt wymaga `CONFIRM_BOOT_FLASH=YES` oraz dodatkowego wpisania `FLASH`,
  sprawdza urządzenie blokowe i dopiero wtedy zapisuje obraz.

## Walidacja mapy MEM

Skrypt [test_mem_map.py](./modem-port/test_mem_map.py) potwierdza obraz
`radio-modem.bin`:

```text
VSS  0x07800000 / 0x00800000
L2B  0x08000000 / 0x03200000
IPC  0x0b200000 / 0x00500000
ZMC  0x50000000 / 0x01600000
VPA  0x0b700000 / 0x00200000
LOG  0x0b900000 / 0x02000000
```

`ZMC` jest wyjątkiem wynikającym z `CP_LINEAR_WA`; parser nie wymaga dla niego
ciągłości adresów. Ta sama reguła została dodana do drivera CPIF.
