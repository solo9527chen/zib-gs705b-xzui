#!/bin/sh
# boot_watchdog.sh - 承载 xzui 延时自启（xwebd 每次开机用模板重写 test.sh，
# 模板里只含 telnetd + xwebd + boot_watchdog.sh &，不含 xzui；而 xwebd 不重写本文件）。
# 所以把 xzui 自启放这里：等 30 秒 launcher/PVR 显示栈稳定后再起，避开开机抢屏。
# 不做删文件回退逻辑（避免误删 sair/xwebd），只负责把界面拉起来。
#
# 自启条件：xzui 存在 且 未在运行。延时 30s（本机 PVR/launcher 初始化较慢）。
(
  sleep 30
  if [ -x /var/upgrade/xzui ] && [ -z "$(pidof xzui)" ]; then
    cd /var/upgrade && /var/upgrade/xzui >/tmp/xzui.out 2>&1 &
    echo "xzui autostart @ $(cut -d. -f1 /proc/uptime)s" > /tmp/xzui_autostart.log
  fi
) &

# 语音唤醒：小智的本地唤醒引擎启动时要读 /tmp/saveprofile.txt（授权文件）。
# 没有这个文件时，原厂库会到设备的授权分区里取；取不到就向原厂服务器注册，
# 而原厂服务器已经停运，唤醒引擎会初始化失败。所以在小智启动前，把事先
# 保存好的授权文件放过去。没有保存授权文件的设备不做任何事。
# /tmp 是内存盘，每次开机都是空的，所以每次开机都要放一次。
if [ -f /var/upgrade/duilite_profile.txt ] && [ ! -f /tmp/saveprofile.txt ]; then
  cp /var/upgrade/duilite_profile.txt /tmp/saveprofile.txt
fi
