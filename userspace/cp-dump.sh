#!/bin/sh
# cp-dump.sh - po CRASH_EXIT, kolejnosc cbd start_shannon310_dump:
# reset CP -> Load BOOT loader -> SMC dump mode -> DUMP START (magic+AP2CP_CFG) -> UDL 0x9D00 na DUMP_0
D=/sys/kernel/debug; C=$D/s5000ap_ctrl; L=/home/user/cp/cp-dump.log
m(){ echo "[$(date +%T)] $*" >> $L; sync; sleep 1; }
: > $L
m "0 start"; grep -E "CP_STATUS|CP_IN|CP_OUT|cp_status" $C/status >> $L
m "1 dump_reset";  echo 1 > $C/dump_reset;  m "1 OK rc=$?"
m "2 mbox_reset";  echo 1 > $C/mbox_reset;  m "2 OK rc=$?"
m "3 ap_status";   echo "0 1 1" > $C/ap_status; m "3 OK rc=$?"
m "4 Load BOOT loader -> IPC+0 (shmem_xmit_boot mode=1)"
python3 - >> $L 2>&1 <<'PY'
import os
r=open("/dev/disk/by-partlabel/radio","rb"); r.seek(0x420); b=r.read(0x1ff0)
p="/sys/kernel/debug/s5000ap_ctrl/ipc_mem"
fd=os.open(p,os.O_WRONLY); os.lseek(fd,0,0); os.write(fd,b); os.close(fd)
fd=os.open(p,os.O_RDONLY); os.lseek(fd,0,0); print("BOOT w IPC:", "ZGODNE" if os.read(fd,len(b))==b else "ROZNE")
PY
m "4 OK"
m "5 dump_sec"; echo 1ff0 > $C/dump_sec; R=$?; dmesg | grep "dump_sec" | tail -1 >> $L; m "5 rc=$R"
if [ $R -ne 0 ]; then m "STOP: dump_sec nieudany, AP2CP_CFG NIE zapisany"; exit 1; fi
m "6 DUMP START (magic + AP2CP_CFG)"; printf DUMPCFG > $C/dl_start; m "6 OK rc=$?"
sleep 2; grep -E "CP_STATUS|CP_IN|cp_status" $C/status >> $L; grep cp2ap $D/s5000ap_link/status >> $L
echo "-- bootlog" >> $L; dd if=$D/s5000ap_link/ipc_head bs=1 skip=3072 count=256 2>/dev/null | hexdump -C | head -12 >> $L; sync
m "7 udl 9d00 dump"; echo "9d00 dump" > $C/udl_req; m "7 OK rc=$?"
sleep 2; cat $C/udl_rx >> $L
echo "-- raw_rx" >> $L; dd if=$C/ipc_mem bs=4096 skip=512 count=1 2>/dev/null | hexdump -C | head -30 >> $L
dmesg | grep -E "s5000ap|komenda" | tail -10 >> $L; m KONIEC
