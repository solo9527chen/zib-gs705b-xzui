#!/bin/sh
busybox telnetd -p 23 -l /bin/sh
if [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi
[ -x /var/upgrade/boot_watchdog.sh ] && /var/upgrade/boot_watchdog.sh
