#!/bin/sh
# cp-restart.sh - restart CP bez restartu telefonu (sprawdzone 2026-12-21):
# reset PMU (tryb vendor s5000ap_reset) + mbox_sw_reset + SMC tryb 2 (CP_BOOT_RE_INIT,
# cbd "Request Security : non-secure mode") -> odblokowana pamiec CP, stan TZ jak po zimnym starcie.
# Potem zwykly cp-boot.sh. NIE zapisujemy AP2CP_CFG poza udanym verify (wieszalo SoC).
C=/sys/kernel/debug/s5000ap_ctrl
modprobe s5000ap_iodev; modprobe s5000ap_ctrl
echo 1 > $C/dump_reset || exit 1
echo 1 > $C/mbox_reset || exit 1
echo "2 0 0" > $C/smc_req || exit 1
exec sh /home/user/cp/cp-boot.sh
