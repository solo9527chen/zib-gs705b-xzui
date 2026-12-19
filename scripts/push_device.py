# -*- coding: utf-8 -*-
"""通过 telnet 把电脑上的一个小文件写到设备上，并核对 md5。
用法（在电脑上执行）: python scripts/push_device.py <本地文件> <设备上的路径> [权限，例如 755]
设备的 IP 地址用环境变量 ZIB_HOST 设置。

只适合脚本、配置这类小文件（上限 64 KB）。程序文件请放到文件服务目录，
再在设备上用 wget 下载。设备的 busybox 没有 base64 和 xxd，所以这里把内容
按字节转成八进制转义，用 printf 分块写到 <目标>.new，md5 一致后才改成目标文件名。
.sh 文件会自动把换行统一成 LF。"""
import hashlib, os, re, socket, sys, time

HOST = os.environ.get('ZIB_HOST', '')
if not HOST:
    sys.exit('请先设置环境变量 ZIB_HOST（设备的 IP 地址）。PowerShell 里例如: $env:ZIB_HOST="192.168.1.100"')
MAX_SIZE = 64 * 1024
CHUNK = 88          # 每块的字节数。telnet 单行命令超过约 500 字符会被截断，88 字节转义后是 352 字符


def tel(cmd, t=20, host=HOST):
    """执行一条命令并返回输出（与 device.py 相同）。"""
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
    return '\n'.join(l for l in txt.split('\n') if 'ENDX' not in l).strip('\n')


def push(src, dst, mode=None, host=HOST):
    data = open(src, 'rb').read()
    if dst.endswith('.sh') and b'\r\n' in data:
        data = data.replace(b'\r\n', b'\n')
    if len(data) > MAX_SIZE:
        raise SystemExit('文件超过 %d 字节，请改用文件服务加 wget' % MAX_SIZE)
    if b'\0' in data:
        raise SystemExit('文件里含有 0 字节，这个办法只适用于文本文件')
    tmp = dst + '.new'
    tel('rm -f ' + tmp, host=host)
    for i in range(0, len(data), CHUNK):
        esc = ''.join('\\%03o' % b for b in data[i:i + CHUNK])
        tel("printf '" + esc + "' >> " + tmp, host=host)
    want = hashlib.md5(data).hexdigest()
    got = tel('md5sum ' + tmp, host=host)
    if want not in got:
        tel('rm -f ' + tmp, host=host)
        raise SystemExit('md5 不一致，%s 没有写入。设备上是：%s 应为：%s' % (dst, got.strip() or '(空)', want))
    cmd = 'mv ' + tmp + ' ' + dst + ' && sync'
    if mode: cmd += ' && chmod ' + mode + ' ' + dst
    out = tel(cmd + ' && md5sum ' + dst, host=host)
    return '\n'.join(l.strip() for l in out.split('\n') if want in l) or out


if __name__ == '__main__':
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    print(push(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None))
