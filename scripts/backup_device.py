# -*- coding: utf-8 -*-
"""把设备 /var/upgrade 里与本项目有关的文件备份到电脑，每个文件都和设备上的 md5 核对。
用法（在电脑上执行）: python scripts/backup_device.py [备份目录]
    不指定目录时保存到 backup/<日期>_device/。
设备的 IP 地址用环境变量 ZIB_HOST 设置。

说明:
  - 设备的 busybox 没有 base64，所以用 hexdump 把文件按十六进制读出来，在电脑上还原成二进制。
  - 备份里有小智的配置文件（含接入点令牌等）、xzui.conf（含 Home Assistant 的令牌）和唤醒引擎的授权文件，
    属于私密内容，不要提交到代码仓库。"""
import datetime, hashlib, os, re, socket, sys, time

HOST = os.environ.get('ZIB_HOST', '')
if not HOST:
    sys.exit('请先设置环境变量 ZIB_HOST（设备的 IP 地址）。PowerShell 里例如: $env:ZIB_HOST="192.168.1.100"')
ROOT = os.environ.get('XZ_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FILES = [
    'xzui', 'videochat.so', 'xwebd', 'sair', 'boot_watchdog.sh', 'test.sh', 'duilite_profile.txt', 'xzui.conf', 'xzui_prefs',
    '.boot_push_disable', '.mcp_endpoint', '.ws_config', '.client_id', '.xiaozhi_sair', '.xiaozhi_version',
]


def pull(path):
    """读出设备上的一个文件，返回 (内容, 设备上算出的 md5)。文件不存在时返回 (b'', '')。"""
    s = socket.create_connection((HOST, 23), timeout=8)
    s.settimeout(5)
    time.sleep(0.5)
    try:
        while s.recv(65536): pass
    except Exception: pass
    s.sendall(('stty -echo 2>/dev/null; echo SZ $(wc -c < %s); hexdump -v %s; echo MD5 $(md5sum %s); echo PULL_END\r\n'
               % (path, path, path)).encode())
    buf = b''
    t0 = time.time()
    while time.time() - t0 < 300:
        try:
            d = s.recv(262144)
            if not d: break
            buf += d
        except socket.timeout:
            continue
        if re.search(rb'(?m)^PULL_END\s*$', buf.replace(b'\r\n', b'\n').replace(b'\r', b'')): break
    s.close()
    lines = buf.replace(b'\r\n', b'\n').decode('ascii', 'replace').split('\n')
    size = None
    remote_md5 = ''
    for l in lines:
        m = re.match(r'\s*SZ (\d+)\s*$', l)
        if m: size = int(m.group(1))
        m = re.match(r'\s*MD5 ([0-9a-f]{32})\s', l)
        if m: remote_md5 = m.group(1)
    data = bytearray()
    for line in lines:
        m = re.match(r'\s*([0-9a-f]{1,8})((?:\s+[0-9a-f]{2,4})+)\s*$', line)
        if not m: continue
        off = int(m.group(1), 16)
        if off != len(data):                 # 偏移对不上（比如混进了别的输出）：从这一行重新对齐
            if off < len(data): continue
            data.extend(b'\0' * (off - len(data)))
        for t in m.group(2).split():
            if len(t) == 4:                 # hexdump 每个字是两个字节，低字节在前
                v = int(t, 16); data.append(v & 0xFF); data.append(v >> 8)
            else:
                data.append(int(t, 16))
    # 文件字节数是奇数时，hexdump 的最后一行会用 0 补齐，多出来的那个字节不是文件内容
    if size is not None and len(data) > size: data = data[:size]
    return bytes(data), remote_md5


if __name__ == '__main__':
    dest = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        ROOT, 'backup', datetime.date.today().strftime('%Y-%m-%d') + '_device')
    os.makedirs(dest, exist_ok=True)
    ok = True
    for f in FILES:
        data, remote_md5 = pull('/var/upgrade/' + f)
        if not data and not remote_md5:       # 设备上没有这个文件（有的是可选项，例如 xzui_prefs）
            print('%-22s 设备上没有，跳过' % f)
            continue
        md5 = hashlib.md5(data).hexdigest()
        good = remote_md5 == md5
        ok = ok and good
        with open(os.path.join(dest, f), 'wb') as fp: fp.write(data)
        print('%-22s %8d 字节  md5 %s  %s' % (f, len(data), md5, '一致' if good else '不一致（设备上是 %s）' % remote_md5))
    print('备份完成' if ok else '备份有误：有文件和设备上的不一致')
    sys.exit(0 if ok else 1)
