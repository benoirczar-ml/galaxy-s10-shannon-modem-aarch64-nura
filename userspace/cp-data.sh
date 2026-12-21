#!/bin/sh
# cp-data.sh up|down|status - dane LTE przez rmnet0 (cid 1 dowiazany do domyslnego
# bearera, APN plus). Recznie, jako root; wymaga dzialajacego cpmodemd.
# Domyslnej trasy NIE zmienia (chyba ze DEFAULT=1) - Wi-Fi zostaje glowne.
H=/home/user/cp
CTL=$H/modemd.ctl
RAW=$H/rx/umts_ipc0.bin
APN=${APN:-plus}
DEV=rmnet0

ipcfg() {  # ostatnie 0x0D09 dla cid 1 od offsetu $1 -> "IP DNS1 DNS2"
python3 - "$1" "$RAW" <<'EOF'
import struct,sys
d=open(sys.argv[2],"rb").read()[int(sys.argv[1]):]; i=0; r=""
while i+12<=len(d):
    t,n=struct.unpack_from("<dI",d,i); b=d[i+12:i+12+n]; i+=12+n
    if len(b)>=22 and b[4]==0x0d and b[5]==0x09 and b[7]==1:
        q=lambda o:".".join(str(x) for x in b[o:o+4]); r="%s %s %s"%(q(10),q(14),q(18))
print(r)
EOF
}

case "$1" in
up)
    S=$(stat -c%s $RAW)
    DEF=$(python3 -c "import sys;a=sys.argv[1].encode();print((bytes([1,1,2])+a.ljust(139,b'\0')).hex())" "$APN")
    ACT=$(python3 -c "print(bytes([1,1,0,0,0,0]).ljust(241,b'\0').hex())")
    echo "0d01 set $DEF" > $CTL; sleep 0.5
    echo "0d04 set $ACT" > $CTL
    for i in 1 2 3 4 5 6 7 8 9 10; do sleep 0.5; C=$(ipcfg $S); [ -n "$C" ] && break; done
    [ -z "$C" ] && { echo "brak IP_CONFIGURATION od modemu"; exit 1; }
    set -- $C; IP=$1; D1=$2; D2=$3
    nmcli dev set $DEV managed no 2>/dev/null
    ip addr flush dev $DEV
    ip addr add $IP/32 dev $DEV
    ip link set $DEV mtu 1500 up
    if [ -n "$DEFAULT" ]; then ip route replace default dev $DEV metric 50; fi
    printf "%s\n%s\n" "$D1" "$D2" > $H/dns-lte.txt
    echo "rmnet0 $IP  DNS $D1 $D2"
    ;;
down)
    ACT=$(python3 -c "print(bytes([0,1,0,0,0,0]).ljust(241,b'\0').hex())")
    ip route del default dev $DEV 2>/dev/null
    ip addr flush dev $DEV; ip link set $DEV down
    echo "0d04 set $ACT" > $CTL
    echo "rmnet0 wylaczony"
    ;;
*)
    ip -br addr show $DEV; ip -s link show $DEV | sed -n '3,6p'
    grep -E "ps_tx|pp_" /sys/kernel/debug/s5000ap_link/ps_dump
    ;;
esac
