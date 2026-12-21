# Plan pracy — modem-exp (2026-12-21)

## Cel
Własne eksperymenty i notatki, **bez modyfikacji** plików w `modem-port/`,
`samsung-kernel/` ani istniejących dokumentów. Wszystkie efekty, błędy i
wnioski trafiają tuż — oryginały są czyste.

## Stan z piątku 2026-12-21 (waniliowy)

Z `STAN-CPIF-SHM.md` i relacji z sesji:
- CP boota się, wypisuje baner `S5000AP (Feb 18 2021@17:25:53):SIPC`
- CP zapisuje `ISSR[3] = 0x2`, `pda_active = 1`
- Brak przerwań CP→AP (`cp2ap_msg_count = 0`)
- `magic` w IPC nie ustawiony, `ipc_active = 0`
- Stan stabilny od kilku minut, telefon działa normalnie
- Sekwencja jest powtarzalna od zimnego startu (r11)

## Blokery z eksperymentu z sumami kontrolnymi

Test sum kontrolnych regionów przed/po starcie (efs img → telefon → odczyt):

| Obszar | Przed | Po starcie | Wniosek |
|---|---|---|---|
| BOOT | d3c45701 | fcd6bcb5 | Zmienione — CP/ktoś pisze tam |
| MAIN początek | 9a9984e1 | b6d81b36 (1 MB zer) | TZASC zamknął widok proca głównego |
| MAIN środek | 2471d9b9 | b6d81b36 | to samo |
| NV (pusty) | b6d81b36 | b6d81b36 | Brak NV, bez zmian |
| VSS | 06be9e39 | 06be9e39 | Bez zmian |

Wniosek: **NV trzeba wgrywać PRZED verify** — po nim TZASC blokuje
pamięć i procesor główny nie widzi niczego, nie może też wgrać NV.

`nv_data.bin` z EFS: 1 048 576 B = 0x100000 — dokładnie pasuje do tabeli
firmware (offset 0x5600000 w CP, adres CP 0x45600000).

## Eksperymenty (kolejność)

### Eksperyment 01: NV przed verify
Plik: `nv/experiment-01-nv-load-before-verify.md`
Cel: wgrać NV do regionu CP przed secure verify, sprawdzić czy modem
przechodzi dalej po release.

**Status:** Błąd w `s5000ap-ctrl.c` zidentyfikowany i naprawiony — `nv_write`
używało adresu `0xf5600000` (modem_if) zamiast `0xd5600000` (modem_spare/ZMC).
Poprawka została wprowadzona. Kolejność: `cp_init → nv_write → verify → release`.

### Eksperyment 02: handshake mailbox
Plik: `handshake/analysis.md`
Cel: ustalić, czy CP oczekuje komendy po banerze, jakiego kanału i czego
payload. Czytanie źródeł vendorowych (cbd, link_device_shmem, modem_main).

## Eksperymenty odroczone (bez telefonu)

- Handshake demon — wymaga modyfikacji userspace, a nie kernela
- Pełny reset CP — tryb CP_BOOT_RE_INIT (SMC mode 2)
- SBD, NAPI, netdev — wymagają wstępnego NV/handshake

## Zasady
1. Nie touchuję `modem-port/`, `samsung-kernel/`, `CLAUDE-MODEM-HANDOFF.md`,
   `STAN-CPIF-SHM.md`, `MODEM-*` — tylko czytam.
2. Eksperymenty dokumentuję w `results/< Numer >_< data >_< temat >.md`.
3. Wszelkie nowe skrypty testowe trafiają do `results/`.
4. Jeśli coś padnie — to też sadza się w results, nie w oryginalnych plikach.
