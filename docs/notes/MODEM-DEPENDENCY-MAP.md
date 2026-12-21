# S5000AP — mapa zależności portu

## Kolejność uruchamiania

```text
DTB / reserved-memory
        ↓
s5000ap-cpif  (PMU + ISSR + IRQ + MEM parser)
        ↓
SHM_IPC      (boot/VSS/IPC/VPA/LOG regions)
        ↓
mailbox adapter (ISSR values, IRQ registration, CP status)
        ↓
link_device_shmem
        ↓
SIPC5 io devices / dummy netdev
        ↓
modem_ctrl_s5000ap
        ↓
secure boot + controlled CP release
        ↓
userspace: oFono / ModemManager / RIL bridge
```

## Co z czym spiąć

| Warstwa | Kod Samsunga | Odpowiednik/stan mainline | Zadanie portu |
|---|---|---|---|
| DT/reserved memory | `modem-s5000ap-sipc-pdata.dtsi`, `exynos9820-rmem_s5000ap.dtsi` | DTB jest w U‑Boot, nie w `kernel-src` | Zachować `modem_if`, `cp_ram_logging`, `modem_spare`; dodać CPIF node |
| PMU/CP control | `cal-if`, `pmucal_cp` | brak CP-specific API | CPIF mapuje rejestry; później wydzielić `cp_power/reset` |
| ISSR mailbox | `mcu_ipc`, `mbox_*` | `CONFIG_EXYNOS_MBOX` obsługuje APM, nie CP | Adapter ISSR: read/write, bitfields, IRQ hooks |
| MEM map | `shm_ipc.c` parser `MEM` | parser w `s5000ap-cpif` | Eksport regionów `boot`, `vss`, `ipc`, `vparam`, `log` |
| SHM | `shm_ipc.c` | `of_reserved_mem`, `ioremap` są dostępne | Przenieść jako osobny platform driver bez vendorowego mailboxa |
| Transport | `link_device_shmem.c`, `link_device_memory_*` | brak | Najpierw SIPC5 basic, bez DIT/zerocopy/NAPI |
| Modem state | `modem_ctrl_s5000ap.c`, `modem_main.c` | brak | Po działającym SHM: state machine, watchdog, reset, boot |
| Userspace | Android ioctl/io devices | brak | Dopiero po CP status + IPC: oFono/ModemManager/RIL |

## Bezpośrednie zależności vendorowego `modem_v1`

`modem_main.c` wymaga m.in.:

- `linux/mcu_ipc.h`, `linux/shm_ipc.h`, `linux/smc.h`, `soc/samsung/cal-if.h`;
- `linux/wakelock.h`, `linux/linkforward.h`, `linux/modem_notifier.h`;
- własnych struktur `modem_prj.h`, `modem_variation.h`, `modem_utils.h`;
- custom API `mbox_set_value`, `mbox_update_value`, `mbox_request_irq`,
  `mbox_set_interrupt`.

`link_device_shmem.c` dodatkowo wymaga:

- `shm_get_*()` dla wszystkich regionów pamięci;
- `sipc5_*()` i definicji kanałów SIPC5;
- `dummy_netdev`, NAPI, flow-control, snapshot/dump i notifierów;
- secure-boot helperów `shm_get_security_param2/3()` oraz SMC.

Nie należy próbować kompilować całego `modem_v1` przed dostarczeniem tych
adapterów. Pierwszy realny target po CPIF to mały `shm_ipc` port, który tylko
mapuje pamięć i publikuje regiony — bez bootowania CP i bez sieci.

## Minimalny kontrakt SHM dla S5000AP

Z `radio-modem.bin` i tabeli `MEM`:

```text
CP DRAM:  0x07800000
VSS:      offset 0x07800000, size 0x00800000
L2B:      offset 0x08000000, size 0x03200000
IPC:      offset 0x0b200000, size 0x00500000
ZMC:      CP linear WA address 0x50000000, size 0x01600000
VPA:      offset 0x0b700000, size 0x00200000
LOG:      offset 0x0b900000, size 0x02000000
```

`ZMC` nie jest ciągły względem AP `modem_if`; tego wyjątku nie wolno traktować
jako uszkodzonej mapy. Jest wymagany przez `CP_LINEAR_WA` dla Exynos 9820.

## Pierwszy test po flashu DTB

1. Boot telefonu z nowym DTB.
2. `modprobe s5000ap_cpif`.
3. Odczyt `/sys/kernel/debug/s5000ap_cpif/status`.
4. Potwierdzenie `mem_map_valid=1` oraz wszystkich sześciu binów.
5. Potwierdzenie, że system i Wi‑Fi pozostają stabilne.
6. Dopiero potem implementacja `SHM_IPC`; nadal bez `prepare_mailbox`, `release`
   i bez SMC startu CP.
