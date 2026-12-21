# Wyniki eksperymentów modem-exp (2026-12-21)

Katalog z wynikami testów, nie modyfikuję oryginalnych plików.

## Eksperymenty planowane

### Eksperyment 01 — NV przed verify
Plik planu: `../nv/experiment-01-nv-load-before-verify.md`

Kolejność:
1. Wgrana NV (nv_data.bin, 1 MB) do offsetu 0x5600000 (adres CP 0x45600000)
   **przed** cp_init
2. cp_init
3. verify (SMC, param2=0x1ff0, param3=0x262cd40)
4. release (AP2CP_CFG=1)
5. Monitoruj:
   - magic/access w IPC
   - cp2ap_msg_count
   - bootlog growth
   - lte_active

Wynik plik: `results/01_2026-12-21_nv-load-before-verify.md`

### Eksperyment 02 — mailbox monitor
Plik planu: `../handshake/analysis.md`

Kolejność (jeśli NV nie pomaga):
1. Rozszerz debugfs w s5000ap-ctrl o mailbox odczyt (ISSR kanały 0..15)
2. Po release monitoruj kanał 0 (irq_cp2ap_msg) i szukaj komend od CP
3. Jeśli CP wysyła — odpowiedz właściwą ramką

Wynik plik: `results/02_2026-12-21_mailbox-monitor.md`

## Co już wiem z czytania źródeł (bez modyfikacji)

### Sekvencja startu (vendorowy model, modem_ctrl_s5000ap.c:302)

```
s5000ap_on():
  1. exynos_cp_init()               — zasilani
  2. init_mailbox_regs(mc)         — konfiguracja mailboxa, 64 słowa ISSR
  3. mbox_update_value(...pda_active=1)  — AP status do CP
  4. if ap2cp_cfg_ioaddr:
       __raw_writel(1, AP2CP_CFG)  — start CP
     else:
       if cal_cp_status(): cal_cp_reset_release()
       else: cal_cp_init()
```

### Sekvencja security_request (link_device_shmem.c:2545)

```
shmem_security_request():
  1. copy_from_user(&msr, ...)     — param z userspace
  2. shm_get_security_param2/3()   — param2/3 z mode
  3. if secure boot && mode==0 && use_cp_memory_map:
       msr.mode |= phys_base       — ORuje bazę CP do mode
  4. if ap2cp_cfg_ioaddr && !cp_init_done:
       if cal_cp_status() == 0: cal_cp_init()
       cp_init_done = 1
  5. exynos_smc(SMC_ID, msr.mode, param2, param3)
  6. while err == CP_CHECK_SIGN_NOT_FINISH: retry z MODE_CP_CHECK_CONTINUE
```

### Co to znaczy dla nas

W mojej implementacji (`s5000ap-ctrl.c`):
- `cp_init` = osobny krok (analogiczny do vendorowego `cal_cp_init()` wewnątrz security_request)
- `verify` = osobny krok (analogiczny do vendorowego `exynos_smc()`)
- `release` = osobny krok (analogiczny do vendorowego zapisu AP2CP_CFG)

Różnica: vendor robi `cal_cp_init()` **wewnątrz** `security_request()`.
Czy to ma znaczenie dla NV? Tak — bo:
- Jeśli NV trzeba mieć przed verify, to też przed `cal_cp_init()`
- W mojej implementacji `cp_init` (PMU) może być osobnym krokiem przed NV

### NV — gdzie jest wgrywane w vendorowym modelu

NV nie jest częścią tabeli MEM (offset = 0, suma kontrolna = 0).
Nie ma wskaźnika NV w `shm_ipc` — nie ma `shm_get_nv_region()`.

Wniosek: **NV jest wgrywane przez userspace** przed startem modemu.
W Androidzie: demon `cbd` wgrywa NV do pamięci CP przed `security_request`.
W postmarketOS: trzeba to zrobić ręcznie.

### Kanały mailboxa (modem_v1.h, modem_prj.h)

| Kanał | ID SIPC5 | Przeznaczenie |
|---|---|---|
| IPC_BOOT | 215 | Boot firmware / handshake |
| IPC_FMT_0 | 235 | Formatted messages |
| IPC_RFS_0 | 245 | RFS messages |
| CMD channel (NV rebuild) | ? | Komendy kontrolne (CMD_NV_REBUILDING = 0x000B) |

Obsługa CMD channela (NV_REBUILDING) jest osobnym mechanizmem od SIPC5 ringa.

### Timing NV — kluczowe ograniczenie

```
TEST: sumy kontrolne przed/po starcie
  BOOT  → zmienione (CP pisze tam)
  MAIN  → zera po starcie (TZASC lock)
  NV    → zero, brak zmian (brak NV)
  VSS   → bez zmian

WNIOSEK: TZASC blokuje pamięć po verify.
  → NV trzeba wgrać PRZED verify.
  → Wgra NV → cp_init → verify → release
  → Alternatywnie: NV → verify → cp_init → release ?
    (trzeba sprawdzić czy cp_init nie blokuje NV obszaru)
```

Najbezpieczniej: **NV → cp_init → verify → release**, gdzie NV jest
wgrywane jako krok 0, przed cp_init.

### Co CP robi po banerze

Stan po release (z `STAN-CPIF-SHM.md`):
- `magic=0`, `access=0`, `ipc_active=0` → IPC ring nie aktywny
- `cp2ap_msg_count=0` → bez wiadomości od CP
- `lte_active=0` → modem nie aktywny
- `ramlog` pusty → log CP nie rośnie

CP wypisał baner, ale nie wykonał dalszej sekvencji. Możliwe przyczyny:
1. Brak NV → CP czeka na NV lub próbuje NV_REBUILDING
2. Brak mailbox handshaker → CP czeka na komendę
3. CP wyszedł z komunikacji → padł (ale bez crashu, bo telefon działa)

Test z sumami kontrolnymi pokazuje, że BOOT się zmienia — więc CP nie padł
całkowicie, robi coś. To sugeruje (1) lub (2), a nie (3).

### Jak testować handshake bez NV

Jeśli NV nie pomaga:
1. Dodam debugfs `mbox_read <kanał>` w `s5000ap-ctrl` — odczytuje ISSR
2. Monitoruję kanał 0 (irq_cp2ap_msg) — jeśli CP wysyła, zobaczę wartość
3. Jeśli CP nie wysyła — zostawiam open question, może CP czeka na NV

### Pliki źródłowe od których zależy kolejność NV

| Plik | Co stwierdziłem |
|---|---|
| `link_device_shmem.c:2545` | `shmem_security_request()` — gdzie SMC jest wołane, kiedy `cal_cp_init()` |
| `modem_ctrl_s5000ap.c:302` | `s5000ap_on()` — kolejność zasilania, mailboxa, AP2CP_CFG |
| `modem_v1.h` | ID kanałów SIPC5 |
| `modem_prj.h` | `STATE_NV_REBUILDING`, `CMD_NV_REBUILDING = 0x000B` |
| `link_device_memory.h` | IPC ring layout, żadnego NV regionu |
| `modem-s5000ap-sipc-pdata.dtsi` | `mif,link_attrs = <0x7C9>`, `XMIT_BTDLR`, `MEM_BOOT` |

## Zastrzeżenia

Wszystkie powyższe wnioski pochodzą z czytania źródeł i z eksperymentów
z telefonem. Żaden z plików w `modem-port/`, `samsung-kernel/` nie był
modyfikowany w trakcie pisania tej analizy.
