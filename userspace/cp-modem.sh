#!/bin/sh
# cp-modem.sh start|stop|status|data-up|data-down
# Modem S5000AP (Galaxy S10, mainline) - uruchamiany recznie, bez autostartu.
# Kolejnosc startu: moduly -> demon (musi byc przed CP) -> CP -> ModemManager.
H=/home/user/cp
L=/sys/kernel/debug/s5000ap_link/status

say() { echo "[$(date +%T)] $*"; }
die() { say "BLAD: $*"; exit 1; }
cp_up() { grep -q "sbd_active=1" $L 2>/dev/null; }
mm_modem() { mmcli -L 2>/dev/null | grep -o "Modem/[0-9]*" | cut -d/ -f2 | head -1; }

[ "$(id -u)" = 0 ] || exec sudo sh "$0" "$@"

case "$1" in
start)
    say "1/5 moduly"
    for m in s5000ap_link s5000ap_iodev s5000ap_attty s5000ap_ctrl; do
        modprobe $m || die "modprobe $m"
    done
    [ -e /dev/umts_ipc0 ] && [ -e /dev/sipc-at ] || die "brak /dev/umts_ipc0 lub /dev/sipc-at"

    say "2/5 demon cpmodemd"
    if ! systemctl is-active -q cpmodemd; then
        systemd-run --unit=cpmodemd --collect python3 $H/cp-modemd.py >/dev/null || die "systemd-run"
        sleep 2
    fi
    systemctl is-active -q cpmodemd || die "demon nie dziala (journalctl -u cpmodemd)"

    if cp_up; then
        say "3/5 CP juz dziala - pomijam start"
    else
        say "3/5 start CP (ok. 40 s)"
        : > $H/cp-boot.log
        systemd-run --unit=cpboot --collect --setenv=ETDAC=1 /bin/sh $H/cp-boot.sh >/dev/null
        for i in $(seq 1 30); do sleep 2; grep -q KONIEC $H/cp-boot.log && break; done
        grep "WYNIK" $H/cp-boot.log | tail -1
        cp_up || die "CP nie wystartowal (zob. $H/cp-boot.log)"
    fi

    say "4/5 ModemManager: wykrywanie portu"
    nmcli dev set rmnet0 managed yes 2>/dev/null
    udevadm trigger --action=remove /sys/class/tty/ttySIPC0 /sys/class/net/rmnet0; sleep 2
    udevadm trigger --action=add /sys/class/tty/ttySIPC0 /sys/class/net/rmnet0; sleep 1
    mmcli -S >/dev/null 2>&1
    for i in $(seq 1 30); do M=$(mm_modem); [ -n "$M" ] && break; sleep 2; done
    [ -n "$M" ] || die "ModemManager nie widzi modemu"

    say "5/5 wlaczanie modemu $M"
    mmcli -m $M --enable >/dev/null 2>&1
    for i in $(seq 1 15); do mmcli -m $M | grep -q "state: registered" && break; sleep 2; done
    mmcli -m $M | grep -E "state:|operator name|signal quality"
    say "gotowe (dane komorkowe: $0 data-up)"
    ;;
stop)
    M=$(mm_modem)
    [ -n "$M" ] && mmcli -m $M --disable >/dev/null 2>&1
    udevadm trigger --action=remove /sys/class/tty/ttySIPC0 /sys/class/net/rmnet0
    systemctl stop cpmodemd 2>/dev/null
    say "zatrzymano demona i odlaczono modem od ModemManagera (CP zostaje wlaczony)"
    ;;
data-up)   nmcli con up "$(nmcli -t -f NAME,TYPE con | grep ':gsm$' | head -1 | cut -d: -f1)" ;;
data-down) nmcli con down "$(nmcli -t -f NAME,TYPE con | grep ':gsm$' | head -1 | cut -d: -f1)" ;;
status|"")
    printf "CP: %s | demon: %s | NetworkManager: %s\n" \
        "$(cp_up && echo dziala || echo wylaczony)" \
        "$(systemctl is-active cpmodemd)" "$(systemctl is-active NetworkManager)"
    M=$(mm_modem)
    [ -n "$M" ] && mmcli -m $M | grep -E "state:|operator name|signal quality|registration" \
               || echo "ModemManager: brak modemu"
    ip -br addr show rmnet0 2>/dev/null
    ;;
*) echo "uzycie: $0 start|stop|status|data-up|data-down"; exit 2 ;;
esac
