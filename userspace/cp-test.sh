#!/bin/sh
# cp-test.sh - jeden cykl: restart CP (bez restartu telefonu) -> start -> przy CRASH_EXIT dump powodu
H=/home/user/cp
sh $H/cp-restart.sh
if grep -q "WYNIK: CP CRASH_EXIT" $H/cp-boot.log; then sleep 2; sh $H/cp-dump.sh; fi
