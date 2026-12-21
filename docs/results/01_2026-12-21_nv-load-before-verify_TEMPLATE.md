# Wynik eksperymentu 01 — NV przed verify (2026-12-21)

## Data
2026-12-21

## Cel
Sprawdzić, czy modem przechodzi dalej po banerze, jeśli NV (nv_data.bin)
jest wgrywany do pamięci CP **przed** wywołaniem secure verify.

## Przygotowanie

### Dane
- Plik: `nv_data.bin` (1 048 576 B = 0x100000)
- Źródło: kopia EFS, z [DANE-TOZSAMOSCI-MODEMU.md](../DANE-TOZSAMOSCI-MODEMU.md)
- Adres docelowy CP: `0x45600000` (offset AP: `0x5600000`)

### Środowisko
- Kernel: 7.4.0-rc6-r11
- Moduły: `s5000ap_cpif`, `s5000ap_shm`, `s5000ap_link`, `s5000ap_ctrl`

## Sekwencja testu

```
1. Wgrać NV do offsetu 0x5600000
   (dodać debugfs write w s5000ap-ctrl: echo "nv" > /sys/kernel/debug/s5000ap_ctrl/nv
    lub użyć istniejącego /dev/umts_boot0 z offsetem)
2. cp_init
3. verify "1ff0 262cd40"
4. release WYPUSC-CP
5. Odczytać:
   - /sys/kernel/debug/s5000ap_link/magic
   - /sys/kernel/debug/s5000ap_link/access
   - /sys/kernel/debug/s5000ap_link/ipc_active
   - /sys/kernel/debug/s5000ap_ctrl/status
   - cp2ap_msg_count
   - bootlog (przez /sys/kernel/debug/s5000ap_link/ramlog_head)
```

## Wynik

### Zmienne do wypełnić po teskcie

```
NV wgrywane: TAK / NIE (do wyboru)
Błąd przy wgrywaniu NV: ___

cp_init: OK / FAIL
verify: wynik = 0x___ (CP_NO_ERROR = 0x0 / inny)
release: OK / FAIL / BLOCKED

po release:
magic = 0x___
access = 0x___
ipc_active = ___
cp2ap_msg_count = ___
lte_active = ___
ramlog: ___ bajtów
baner w ramlog: TAK / NIE
```

## Interpretacja

### Jeśli modem rusza (magic != 0, lte_active = 1)
→ NV był głównym problemem. Handshake nie jest potrzebny, lub handshake
  jest osobnym krokiem po NV.

### Jeśli modem nie rusza (magic = 0, cp2ap_msg_count = 0)
→ NV nie był wystarczający, problem leży po stronie handshaker.
  Następny krok: monitor mailbox kanał 0 po starcie.

### Jeśli modem wyszedł z komunikacji (crash, telefon padł)
→ Problem z NV obszarem, TZASC, albo NV content jest uszkodzony.

## Pliki powiązane
- `../nv/experiment-01-nv-load-before-verify.md` — plan
- `../results/02_2026-12-21_mailbox-monitor.md` — kolejny eksperyment (jeśli NV nie pomoże)
- `../handshake/analysis.md` — analiza handshaker
