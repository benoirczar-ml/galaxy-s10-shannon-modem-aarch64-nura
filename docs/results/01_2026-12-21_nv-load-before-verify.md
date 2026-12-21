# Eksperyment 01 — NV przed verify — WYNIK (2026-12-21 06:44, kernel modul r12)

## Bledy poprzedniej proby (05:17-05:28)
- `0x51008, prob=0` = w pamieci nie bylo firmware (po restarcie nikt nie wgral BOOT/MAIN/VSS). Nie mialo zwiazku z NV.
- "nv_data.bin" bylo w rzeczywistosci `dd bs=1024 count=1024` z efs.img = 1. MB obrazu ext4, nie plik NV.
- `nv_write` ignorowal *pos: 16 kawalkow po 64 KiB nadpisywalo ten sam adres.

## Poprawka r12
`nv_write` uwzglednia *pos, limit 0x100000, memdup_user + memcpy_toio.

## Przebieg
- fwload.py: BOOT/MAIN/VSS, odczyt zwrotny 0 bledow
- nv_data.bin wyciagniety debugfs `dump /nv_data.bin` z efs.img (md5 52e8b0be...), nv_write, odczyt zwrotny przez umts_boot0 @0x5600000 ZGODNY
- prepare_mailbox -> ap_status "0 0 1" -> cp_init OK -> verify 0x0 CP_NO_ERROR prob=77 -> release (AP2CP_CFG<-1), SoC zyje

## Stan po release (+40 s)
CP_STATUS=1, CP_IN=0, ISSR[3]=0x2, lte_active=0, magic=0, access=0,
cp2ap_msg_count=0, ramlog pusty, bootlog identyczny jak bez NV (dlugosc 0x27, "...:SIPCFe").

## Wniosek
NV nie zmienia zachowania. Bootloader CP zatrzymuje sie w tym samym miejscu.
Uwaga: ISSR[0..15] powtarza sie co 16 slow (ISSR[18]=ISSR[2], [19]=[3]...) - okno ISSR jest aliasowane,
realnych rejestrow jest prawdopodobnie 16.
