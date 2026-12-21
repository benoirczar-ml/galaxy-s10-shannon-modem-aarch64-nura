# Wynik eksperymentu 02 — mailbox monitor (2026-12-21)

## Cel
Po failed NV testu: sprawdzić, czy CP wysyła mailbox komendy po banerze,
i jakie to komendy.

## Teoria

Z `modem_prj.h`: `STATE_NV_REBUILDING` i `CMD_NV_REBUILDING = 0x000B`.
Jeśli CP wykryje brak NV, wysyła komendę NV_REBUILDING do AP przez
mailbox kanał CMD.

Z `link_device_shmem.c:2545` (`shmem_security_request`):
- vendorowy węzeł woła `cal_cp_init()` w środku `shmem_security_request()`
- potem `exynos_smc()` — i to po `cal_cp_init()`

W mojej implementacji:
- NV → cp_init (PMU) → verify (SMC) → release

To znaczy, że NV powinien być już w pamięci, gdy CP się uruchamia.
Jeśli CP go nie widzi — przejdzie do NV_REBUILDING.

## Toolkit

Potrzebuję w `s5000ap-ctrl.c` (lub jako osobny moduł debugfs):
- `mbox_read <kanał>` — odczytu ISSR dla kanału 0..15
- `mbox_status` — INTSR0/INTCR0, maski

To wymaga dodania interfejsu debugfs. Nie modyfikuję oryginalnego `s5000ap-ctrl.c`,
tym razem robię osobny plik eksperymentalny.

## Plan dodania debugfs mailbox

```
/sys/kernel/debug/s5000ap_mbox/
  read  <kanał>    → odczyt ISSR[offset + 4*kanał]
  write <kanał> <val> → zapis ISSR (uwaga: może zepsuć stan CP!)
  status          → INTSR0, INTCR0, INTMR0
```

Implementacja: osobny moduł `s5000ap_mbox_debug.c`, który:
- zależy od `s5000ap_cpif` symboli (`s5000ap_cpif_read_issr`,
  `s5000ap_cpif_write_issr`)
- tworzy debugfs katalog z powyższymi plikami
- nie modyfikuję `s5000ap-ctrl.c`

## Co monitoruję

Po release, w pętli co 1 sekundę:

```
mbox_read 0    → ISSR kanał 0 (irq_cp2ap_msg)
mbox_read 1    → ISSR kanał 1 (mbx_cp2ap_msg?)
mbox_status    → INTSR0, bit 16 (kanał 0), czy jest ustawiony
```

Jeśli kanał 0 ma bit ustawiony w INTSR0 — CP wysłał komendę.
Wtedy czytam zawartość kanału 0 przez `mbox_read 0`.

## Interpretacja

| Wartość kanał 0 | Wniosek |
|---|---|
| `CMD_NV_REBUILDING (0x000B)` | CP pyta o NV — NV nie był poprawnie wgrywany |
| Inna wartość > 0 | CP wysyła inną komendę — trzeba rozszyfrować |
| 0 przez 60 sekund | CP nie wysyła nic — handshaker nie jest potrzebny, problem inny |

## Ewentualna odpowiedź AP na NV_REBUILDING

Jeśli CP wysyła NV_REBUILDING:
- AP musi dostarczyć NV dane przez odpowiedni kanał
- W vendorowym modelu: cbd odczytuje NV z EFS i wysyła do CP
- W naszym modelu: można odpowiedzieć ręcznie przez `mbox_write`

To wymaga zrozumienia protokołu NV_REBUILDING — czy to jedna ramka,
czy wymiana wielo-krokowa.

## Zastrzeżenia
Żaden z plików `modem-port/` nie jest modyfikowany.
Implementacja `s5000ap_mbox_debug.c` trafia do `modem-exp/`.
