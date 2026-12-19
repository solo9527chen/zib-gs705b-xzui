# -*- coding: utf-8 -*-
"""抓取设备屏幕当前显示的画面，保存成 PNG（需要电脑上装有 Pillow）。
用法（在电脑上执行）: python scripts/snapshot.py [输出文件.png] [auto | 0 | 1]
    第二个参数是抓哪个缓冲：auto 表示跟随屏幕当前正在显示的缓冲。
通过 telnet 读取设备帧缓存里的一幅画面（480x800，RGB565），再旋转成横向的 800x480。
设备的 IP 地址用环境变量 ZIB_HOST 设置。"""
import os, re, socket, sys, time

HOST = os.environ.get('ZIB_HOST', '')
if not HOST:
    sys.exit('请先设置环境变量 ZIB_HOST（设备的 IP 地址）。PowerShell 里例如: $env:ZIB_HOST="192.168.1.100"')


def tel(cmd, t=15, host=HOST):
    s = socket.create_connection((host, 23), timeout=8)
    s.settimeout(t)
    time.sleep(0.35)
    try: s.recv(65536)
    except Exception: pass
    s.sendall((cmd + '\r\n').encode())
    b = b''
    t0 = time.time()
    while time.time() - t0 < t:
        try:
            d = s.recv(65536)
            if not d: break
            b += d
        except socket.timeout: break
    s.close()
    return re.sub(rb'\xff[\xfb\xfc\xfd\xfe].', b'', b).decode('utf-8', 'replace')


def snap(host=HOST, which='auto'):
    """返回 (当前显示缓冲的起始行号, 像素值列表)。"""
    need = 480 * 800                      # 一个缓冲的像素数
    if which == 'auto':
        m = re.search(r'(\d+),(\d+)', tel('cat /sys/class/graphics/fb0/pan', host=host))
        yoff = int(m.group(2)) if m else 0       # pan 文件的内容是 "xoffset,yoffset"
    else:
        yoff = int(which) * 800
    s = socket.create_connection((host, 23), timeout=20)
    s.settimeout(3)
    time.sleep(1.0)
    try:
        while s.recv(65536): pass
    except Exception: pass
    s.sendall(('stty -echo 2>/dev/null; dd if=/dev/fb0 bs=768000 count=1 skip=%d 2>/dev/null | hexdump -v; echo SNAP_FINISHED\r\n'
               % (yoff // 800)).encode())
    pat = re.compile(rb'(?m)^[0-9a-f]{7}(?: [0-9a-f]{4}){1,8}\s*$')
    data = b''
    deadline = time.time() + 180
    while time.time() < deadline:
        try:
            d = s.recv(262144)
            if not d: break
            data += d
            if data.count(b'\n') >= need // 8 + 6: break      # 每行 8 个像素，收够一幅就停
        except socket.timeout:
            if data.count(b'\n') >= need // 8: break
            continue
    s.close()
    vals = []
    for line in pat.findall(data):
        vals.extend(int(p, 16) for p in line.split()[1:])
    return yoff, vals[:need]


if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else 'snapshot.png'
    which = sys.argv[2] if len(sys.argv) > 2 else 'auto'
    yoff, vals = snap(which=which)
    print('当前显示缓冲的起始行: %d，读到像素数: %d' % (yoff, len(vals)))
    if len(vals) < 480 * 800:
        print('没有读完整幅画面'); sys.exit(1)
    from PIL import Image
    img = Image.new('RGB', (480, 800))
    img.putdata([(((v >> 11) & 0x1F) * 255 // 31, ((v >> 5) & 0x3F) * 255 // 63, (v & 0x1F) * 255 // 31) for v in vals])
    img.rotate(90, expand=True).save(out)
    print('已保存', out)
