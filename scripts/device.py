# -*- coding: utf-8 -*-
"""通过 telnet 在设备上执行一条命令，并打印输出。
用法（在电脑上执行）: python scripts/device.py "<命令>" [超时秒数，默认 20]
设备的 IP 地址用环境变量 ZIB_HOST 设置。设备需要已经开启 telnet（见 README.md）。"""
import os, re, socket, sys, time

HOST = os.environ.get('ZIB_HOST', '')
if not HOST:
    sys.exit('请先设置环境变量 ZIB_HOST（设备的 IP 地址）。PowerShell 里例如: $env:ZIB_HOST="192.168.1.100"')


def tel(cmd, t=20, host=HOST):
    """执行命令并返回输出。会去掉 telnet 协商字节和命令本身的回显。"""
    s = socket.create_connection((host, 23), timeout=5)
    s.settimeout(t)
    time.sleep(0.35)
    try: s.recv(65536)
    except Exception: pass
    s.sendall((cmd + '\r\necho ENDX\r\n').encode())
    b = b''
    t0 = time.time()
    while time.time() - t0 < t:
        try:
            d = s.recv(65536)
            if not d: break
            b += d
        except socket.timeout: break
        if b.count(b'ENDX') >= 2: break
    s.close()
    txt = re.sub(rb'\xff[\xfb\xfc\xfd\xfe].', b'', b).decode('utf-8', 'replace')
    txt = txt.replace('\r\n', '\n').replace('\r', '')
    first = cmd.split(';')[0].strip()
    return '\n'.join(l for l in txt.split('\n') if 'ENDX' not in l and first not in l).strip('\n')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    cmd = sys.argv[1]
    t = float(sys.argv[2]) if len(sys.argv) > 2 else 20
    print(tel(cmd, t))
