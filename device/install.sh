#!/bin/sh
# 在设备上运行，把需要的文件从电脑的文件服务下载到 /var/upgrade。
# 用法: sh install.sh <电脑的局域网 IP 地址>
#
# 运行之前，在电脑上的仓库根目录执行: python -m http.server 8099   （保持这个窗口开着）
# 要安装的文件都已经在仓库的 prebuilt 和 device 目录里。
# 其中 xzstub（替身程序）和 manager（开机包装脚本）用来让 xzui 顶替原厂桌面：重启后所有界面都由 xzui 绘制。
[ -z "$1" ] && { echo "用法: sh install.sh <电脑的 IP 地址>"; exit 1; }
cd /var/upgrade || { echo "找不到 /var/upgrade 目录"; exit 1; }
for f in prebuilt/xzui prebuilt/videochat.so prebuilt/xwebd prebuilt/sair prebuilt/xzstub device/manager device/test.sh device/boot_watchdog.sh; do
    name=$(basename "$f")
    # 先下载成临时文件，成功后再改名，下载失败时不会破坏设备上已有的文件
    wget -q -O "$name.new" "http://$1:8099/$f" && mv "$name.new" "$name" || { echo "下载失败: $f"; rm -f "$name.new"; exit 1; }
done
chmod 755 xzui videochat.so xwebd sair xzstub manager test.sh boot_watchdog.sh
sync
ls -l xzui videochat.so xwebd sair xzstub manager test.sh boot_watchdog.sh
echo "安装完成。执行 reboot 重启设备。"
echo "重启后界面由 xzui 绘制，原厂桌面被替身程序顶替。"
echo "想回到原厂界面: 在设备上执行 touch /var/upgrade/DISABLE_STUB ，然后重启。"
