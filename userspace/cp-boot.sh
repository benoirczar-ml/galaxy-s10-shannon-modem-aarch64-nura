#!/bin/sh
# cp-boot.sh - pelny start modemu S5000AP (S10, mainline). Uruchamiac jako root.
# Krok po kroku jak cbd start_shannon310_boot + jadro vendora. Log: ~/cp/cp-boot.log
H=/home/user/cp; D=/sys/kernel/debug; C=$D/s5000ap_ctrl; L=$H/cp-boot.log
log(){ echo "[$(date +%T)] $*" >> $L; sync; }
die(){ log "STOP: $*"; exit 1; }
rx(){ sed -n 's/^  //p' $C/udl_rx | head -1; }
waitcmd(){ # waitcmd <hex> <sekundy>
  n=0; while [ $n -lt $(($2*10)) ]; do dmesg | grep -q "CP->AP komenda 0x$1" && return 0; sleep 0.1; n=$((n+1)); done; return 1; }
: > $L
modprobe s5000ap_iodev; modprobe s5000ap_ctrl || die modprobe
log "1 firmware"; python3 $H/fwload.py >> $L 2>&1 || die fwload
grep -q "BLEDOW: 0" $L || die "odczyt zwrotny firmware"
log "2 NV"; dd if=$H/nv_data.bin of=$C/nv_write bs=65536 2>/dev/null
A=$(md5sum $H/nv_data.bin | cut -c1-32); B=$(dd if=/dev/umts_boot0 bs=4096 skip=$((0x5600000/4096)) count=256 2>/dev/null | md5sum | cut -c1-32)
[ "$A" = "$B" ] || die "NV odczyt zwrotny"
log "3 mailbox/cp_init/verify (sys_rev=${SYSREV:-0} cplog=${CPLOG:-0})"; dmesg -c >/dev/null
# ds_det=1: dual SIM (factory.prop simslotcount=2; cbd: ds_detect=2 -> ds_det=ds_detect-1)
echo 1 > $D/s5000ap_cpif/prepare_mailbox; echo "${SYSREV:-0} 1 ${CPLOG:-0}" > $C/ap_status; echo 1 > $C/cp_init
echo "1ff0 262cd40" > $C/verify
dmesg | grep "verify mode" | tail -1 >> $L; dmesg | grep "verify mode" | tail -1 | grep -q -- "-> 0x0 " || die verify
log "4 release"; printf WYPUSC-CP > $C/release
n=0; until grep -q "cp_status=0x1" $C/status; do n=$((n+1)); [ $n -gt 50 ] && die "brak cp_status"; sleep 0.1; done
log "5 dl_start"; printf BOOT > $C/dl_start || die dl_start
log "6 udl 900d"; echo 900d > $C/udl_req; sleep 0.5; R=$(rx); log "  rx: $R"
[ "$R" = "fc d7 08 00 0d a0 00 00" ] || die "zla odpowiedz na 900d"; echo 1 > $C/udl_rx_ack
log "7 udl 9f00"; echo 9f00 > $C/udl_req; sleep 0.5; R=$(rx); log "  rx: $R"
[ "$R" = "fc d7 08 00 00 af 00 00" ] || die "zla odpowiedz na 9f00"; echo 1 > $C/udl_rx_ack
log "8 czekam INIT_START"; waitcmd 0001 15 || die "brak INIT_START"
log "9 SBD + PIF_INIT_DONE"; printf SBD > $C/sbd_cmd || die sbd
log "10 czekam PHONE_START"; waitcmd 0008 10 || die "brak PHONE_START"
log "11 clk_table"; dd if=$H/clk_table.bin of=$C/clk_table bs=4096 2>/dev/null || die clk_table
if [ -n "$ETDAC" ]; then log "11b ETDAC: czytam OTP (jesli to ostatnia linia, odczyt zawiesil SoC)"; printf X > $C/etdac || die etdac; dmesg | grep "etdac raw" | tail -1 >> $L; log "11b ETDAC OK"; fi
log "12 IPC + INIT_END"; printf IPC > $C/sbd_cmd || die ipc
for t in 1 3 10 30; do sleep $t; log "== +$t s"; dmesg | grep -E "komenda" | tail -3 >> $L
  grep -E "lte_active" $C/status >> $L; cat $C/sbd_status | tail -11 >> $L; sync; done
dmesg | grep -q "komenda 0x0009" && log "WYNIK: CP CRASH_EXIT" || log "WYNIK: brak crasha"
log KONIEC
