# -*- coding: utf-8 -*-
"""取出唤醒引擎的授权文件，保存为 device/duilite_profile.txt，并放到设备上。
用法（在电脑上、仓库根目录下执行，二选一）:
    python scripts/wake_profile.py from-device            设备的授权分区里还有授权时用
    python scripts/wake_profile.py from-image <备份文件>   授权分区里已经没有授权时，从以前的整盘备份里找
设备的 IP 地址用环境变量 ZIB_HOST 设置。

背景：小智的语音唤醒用的是原厂固件自带的离线唤醒引擎。这个引擎启动时需要一份授权文件，
设备出厂时它保存在设备的授权分区里，名字是 sbcAI。授权分区里没有授权时，原厂库会去原厂
服务器申请，而原厂服务器已经停运，唤醒引擎就启动失败（小智日志里是 asr_engine_init失败）。

本脚本取出授权文件的内容（256 个字符）。device/boot_watchdog.sh 会在每次开机时把它放到
引擎要读取的 /tmp/saveprofile.txt，重启设备后生效。

授权文件属于设备的私密资料，不要公开，也不要提交到代码仓库（.gitignore 已经排除）。"""
import os, re, sys

HOST = os.environ.get('ZIB_HOST', '')
if not HOST:
    sys.exit('请先设置环境变量 ZIB_HOST（设备的 IP 地址）。PowerShell 里例如: $env:ZIB_HOST="192.168.1.100"')
ROOT = os.environ.get('XZ_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'device', 'duilite_profile.txt')
REMOTE = '/var/upgrade/duilite_profile.txt'
PROFILE_LEN = 256
PAT = re.compile(rb'"deviceid"\s*:\s*"([A-Za-z0-9+/=\\]+)"')


def profile_in(data):
    """从一段内容里找出授权文件。找到时返回 256 个字符的文本，找不到返回 None。"""
    m = PAT.search(data)
    if not m: return None
    return m.group(1).replace(b'\\/', b'/').decode('ascii')      # 授权文件里的斜杠写成了 \/


def from_device():
    """让设备把授权分区里的授权导出到 /tmp/sbcAI.json，再读出来。"""
    from device import tel
    return profile_in(tel('upgtool -r sbcAI /tmp/sbcAI.json; cat /tmp/sbcAI.json', host=HOST).encode())


def from_image(path):
    """在备份文件里找授权文件。备份可能很大，分段查找。"""
    tail = b''
    with open(path, 'rb') as f:
        while True:
            buf = f.read(4 << 20)
            if not buf: return None
            p = profile_in(tail + buf)
            if p: return p
            tail = (tail + buf)[-1024:]          # 留一段，防止授权文件正好跨在两段的分界上


if __name__ == '__main__':
    mode = sys.argv[1] if len(sys.argv) > 1 else ''
    if mode == 'from-device': profile = from_device()
    elif mode == 'from-image' and len(sys.argv) > 2: profile = from_image(sys.argv[2])
    else:
        print(__doc__)
        sys.exit(1)
    if not profile:
        sys.exit('没有找到授权文件。请确认设备或备份文件来自同一台设备。')
    if len(profile) != PROFILE_LEN:
        sys.exit('找到的授权文件长度是 %d 个字符，和预期的 %d 个不一致，没有使用。' % (len(profile), PROFILE_LEN))
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, 'w', newline='') as fp:
        fp.write(profile)
    print('已保存 %s（%d 个字符）' % (os.path.relpath(OUT, ROOT), len(profile)))
    try:
        from push_device import push
        push(OUT, REMOTE, host=HOST)
    except Exception as e:
        sys.exit('没有放到设备上（%s）。可以稍后执行: python scripts/push_device.py device/duilite_profile.txt %s' % (e, REMOTE))
    print('已放到设备的 %s，重启设备后生效。' % REMOTE)
