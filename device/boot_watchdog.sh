#!/bin/sh
# boot_watchdog.sh - 承载 xzui 延时自启（xwebd 每次开机用模板重写 test.sh，
# 模板里只含 telnetd + xwebd + boot_watchdog.sh &，不含 xzui；而 xwebd 不重写本文件）。
# 所以把 xzui 自启放这里：等 30 秒 launcher/PVR 显示栈稳定后再起，避开开机抢屏。
# 不做删文件回退逻辑（避免误删 sair/xwebd），只负责把界面拉起来。
#
# 界面 xzui：等 30 秒再启动（避开开机时原厂系统初始化屏幕的阶段）。之后 xzui 如果退出了（程序出错，或者被手动结束），等 3 秒再重新启动，
# 最多重新启动 10 次，免得程序一启动就退出时无休止地重复。
# 存在文件 /var/upgrade/xzui_hold 时不重新启动（调试期间手动启动 xzui 用）。
(
  sleep 30
  tries=0
  while [ $tries -lt 10 ]; do
    if [ -x /var/upgrade/xzui ] && [ ! -f /var/upgrade/xzui_hold ]; then
      tries=$((tries + 1))
      echo "xzui start #$tries @ $(cut -d. -f1 /proc/uptime)s" > /tmp/xzui_autostart.log
      cd /var/upgrade && /var/upgrade/xzui >>/tmp/xzui.out 2>&1
      sleep 3
    else
      sleep 5
    fi
  done
) &

# 语音唤醒：小智的本地唤醒引擎启动时要读 /tmp/saveprofile.txt（授权文件）。
# 没有这个文件时，原厂库会到设备的授权分区里取；取不到就向原厂服务器注册，
# 而原厂服务器已经停运，唤醒引擎会初始化失败。所以在小智启动前，把事先
# 保存好的授权文件放过去。没有保存授权文件的设备不做任何事。
# /tmp 是内存盘，每次开机都是空的，所以每次开机都要放一次。
if [ -f /var/upgrade/duilite_profile.txt ] && [ ! -f /tmp/saveprofile.txt ]; then
  cp /var/upgrade/duilite_profile.txt /tmp/saveprofile.txt
fi
